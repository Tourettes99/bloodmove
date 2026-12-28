// BloodMove thin Win32 platform, hardware probe, aligned/async file IO,
// Winsock2, font atlas, and window blit shim.
// All application logic, vein physics/textures, Discord-like UI layout,
// transfer scheduling, integrity hashing, and LAN protocol live in Blood (src/*.blood).

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#include <windows.h>
#include <winioctl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <commdlg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

// ---------------------------------------------------------------------------
// ABI Structs (shared with Blood via @repr(C))
// ---------------------------------------------------------------------------

typedef struct BmEvent {
    int32_t kind;     // 0=none,1=move,2=down,3=up,4=wheel,5=key,6=char,7=resize,8=close,9=drop
    int32_t x;
    int32_t y;
    int32_t a;        // button / delta / vk / codepoint / w
    int32_t b;        // modifiers / h / drop_index
    int32_t c;
} BmEvent;

typedef struct BmHwInfo {
    uint32_t drive_kind;       // 0=Unknown,1=NVMe,2=SATA_SSD,3=HDD,4=USB,5=Network,6=RAM
    uint32_t bus_type;         // STORAGE_BUS_TYPE
    uint32_t seek_penalty;     // 1=HDD spinning, 0=SSD/Flash, 2=Unknown
    uint32_t logical_sector;   // e.g. 512
    uint32_t physical_sector;  // e.g. 512 or 4096
    uint32_t disk_number;      // physical disk index (0xFFFFFFFF if unknown)
    uint32_t removable;        // 1 if removable
    uint32_t flags;            // bit0=ok, bit1=ssd_detected, bit2=geom_ok
    uint64_t total_bytes;
    uint64_t free_bytes;
} BmHwInfo;

typedef struct BmDirEntry {
    uint64_t size;
    uint64_t mtime_100ns;
    uint32_t is_dir;
    uint32_t attrs;
} BmDirEntry;

// ---------------------------------------------------------------------------
// UTF-8 <-> UTF-16 helpers
// ---------------------------------------------------------------------------

static uint32_t g_last_fs_err = 0;

static int utf8_to_wide(const uint8_t *src, size_t len, wchar_t *dst, int cap) {
    if (!dst || cap <= 0) return 0;
    if (!src || len == 0) {
        dst[0] = L'\0';
        return 0;
    }
    int n = MultiByteToWideChar(CP_UTF8, 0, (const char *)src, (int)len, dst, cap - 1);
    if (n < 0) n = 0;
    dst[n] = L'\0';
    return n;
}

// Convert UTF-8 path -> normalized Windows UTF-16 path (with \\?\ prefix for long paths > 248 chars)
static int utf8_to_wide_path(const uint8_t *src, size_t len, wchar_t *dst, int cap) {
    wchar_t raw[1024];
    int n = utf8_to_wide(src, len, raw, 1024);
    if (n <= 0) {
        dst[0] = L'\0';
        return 0;
    }
    for (int i = 0; i < n; i++) {
        if (raw[i] == L'/') raw[i] = L'\\';
    }
    while (n > 3 && raw[n - 1] == L'\\') {
        raw[--n] = L'\0';
    }
    if (raw[0] == L'\\' && raw[1] == L'\\' && (raw[2] == L'?' || raw[2] == L'.')) {
        wcsncpy(dst, raw, (size_t)(cap - 1));
        dst[cap - 1] = L'\0';
        return (int)wcslen(dst);
    }
    if (n >= 248 && n + 5 < cap && raw[1] == L':' && raw[2] == L'\\') {
        dst[0] = L'\\'; dst[1] = L'\\'; dst[2] = L'?'; dst[3] = L'\\';
        wcsncpy(dst + 4, raw, (size_t)(cap - 5));
        dst[cap - 1] = L'\0';
        return (int)wcslen(dst);
    }
    wcsncpy(dst, raw, (size_t)(cap - 1));
    dst[cap - 1] = L'\0';
    return (int)wcslen(dst);
}

uint32_t bm_fs_last_error(void) {
    return g_last_fs_err;
}

uint32_t bm_platform_id(void) {
    return 0; // Windows
}

int32_t bm_fs_same_volume(const uint8_t *a_utf8, size_t a_len, const uint8_t *b_utf8, size_t b_len) {
    wchar_t wa[1024], wb[1024];
    utf8_to_wide_path(a_utf8, a_len, wa, 1024);
    utf8_to_wide_path(b_utf8, b_len, wb, 1024);
    const wchar_t *pa = wa;
    const wchar_t *pb = wb;
    if (pa[0] == L'\\' && pa[1] == L'\\' && pa[2] == L'?' && pa[3] == L'\\') pa += 4;
    if (pb[0] == L'\\' && pb[1] == L'\\' && pb[2] == L'?' && pb[3] == L'\\') pb += 4;
    if (pa[0] && pa[1] == L':' && pb[0] && pb[1] == L':') {
        wchar_t ca = (pa[0] >= L'A' && pa[0] <= L'Z') ? (pa[0] + 32) : pa[0];
        wchar_t cb = (pb[0] >= L'A' && pb[0] <= L'Z') ? (pb[0] + 32) : pb[0];
        return (ca == cb) ? 1 : 0;
    }
    return 0;
}

static size_t wide_to_utf8(const wchar_t *src, uint8_t *dst, size_t cap) {
    if (!dst || cap == 0) return 0;
    if (!src || src[0] == L'\0') return 0;
    int n = WideCharToMultiByte(CP_UTF8, 0, src, -1, (char *)dst, (int)cap, NULL, NULL);
    if (n <= 0) return 0;
    return (size_t)(n - 1);
}

// ---------------------------------------------------------------------------
// High-resolution monotonic clock & sleep
// ---------------------------------------------------------------------------

static LARGE_INTEGER g_qpc_freq;
static int g_qpc_init = 0;

static void ensure_qpc(void) {
    if (!g_qpc_init) {
        QueryPerformanceFrequency(&g_qpc_freq);
        g_qpc_init = 1;
    }
}

uint64_t bm_now_ns(void) {
    ensure_qpc();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    double ns = ((double)c.QuadPart * 1000000000.0) / (double)g_qpc_freq.QuadPart;
    return (uint64_t)ns;
}

void bm_sleep_ms(uint32_t ms) {
    Sleep((DWORD)ms);
}

uint32_t bm_cpu_count(void) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return si.dwNumberOfProcessors > 0 ? (uint32_t)si.dwNumberOfProcessors : 1;
}

uint64_t bm_total_ram_bytes(void) {
    MEMORYSTATUSEX ms;
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) {
        return (uint64_t)ms.ullTotalPhys;
    }
    return 8ULL * 1024ULL * 1024ULL * 1024ULL;
}

// ---------------------------------------------------------------------------
// Windowing + Event Queue + Drag & Drop
// ---------------------------------------------------------------------------

#define BM_MAX_EVENTS 256
#define BM_MAX_DROPS  64

static HWND g_hwnd = NULL;
static HDC g_hdc = NULL;
static BmEvent g_events[BM_MAX_EVENTS];
static int g_ev_head = 0;
static int g_ev_tail = 0;
static int g_win_w = 1280;
static int g_win_h = 800;
static int g_should_close = 0;
static wchar_t g_drops[BM_MAX_DROPS][1024];
static int g_drop_count = 0;
static int g_dpi = 96;
static int g_cursor_hand = 0;
static HCURSOR g_cur_arrow = NULL;
static HCURSOR g_cur_hand = NULL;

static void push_event(BmEvent ev) {
    int next = (g_ev_head + 1) % BM_MAX_EVENTS;
    if (next == g_ev_tail) {
        g_ev_tail = (g_ev_tail + 1) % BM_MAX_EVENTS;
    }
    g_events[g_ev_head] = ev;
    g_ev_head = next;
}

static int32_t cur_mods(void) {
    int32_t m = 0;
    if (GetKeyState(VK_SHIFT) & 0x8000) m |= 1;
    if (GetKeyState(VK_CONTROL) & 0x8000) m |= 2;
    if (GetKeyState(VK_MENU) & 0x8000) m |= 4;
    return m;
}

static LRESULT CALLBACK bm_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    BmEvent ev;
    memset(&ev, 0, sizeof(ev));

    switch (msg) {
    case WM_CLOSE:
        g_should_close = 1;
        ev.kind = 8;
        push_event(ev);
        return 0;

    case WM_DESTROY:
        g_should_close = 1;
        return 0;

    case WM_SIZE: {
        RECT cr;
        if (GetClientRect(hwnd, &cr)) {
            int w = cr.right - cr.left;
            int h = cr.bottom - cr.top;
            if (w > 0 && h > 0) {
                g_win_w = w;
                g_win_h = h;
                ev.kind = 7;
                ev.x = w;
                ev.y = h;
                ev.a = w;
                ev.b = h;
                push_event(ev);
            }
        }
        return 0;
    }

    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) {
            SetCursor(g_cursor_hand ? g_cur_hand : g_cur_arrow);
            return TRUE;
        }
        break;

    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(hwnd, &ps);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_MOUSEMOVE:
        ev.kind = 1;
        ev.x = (int16_t)LOWORD(lp);
        ev.y = (int16_t)HIWORD(lp);
        ev.b = cur_mods();
        push_event(ev);
        return 0;

    case WM_LBUTTONDOWN:
        SetFocus(hwnd);
        ev.kind = 2;
        ev.x = (int16_t)LOWORD(lp);
        ev.y = (int16_t)HIWORD(lp);
        ev.a = 1;
        ev.b = cur_mods();
        push_event(ev);
        return 0;

    case WM_RBUTTONDOWN:
        ev.kind = 2;
        ev.x = (int16_t)LOWORD(lp);
        ev.y = (int16_t)HIWORD(lp);
        ev.a = 2;
        ev.b = cur_mods();
        push_event(ev);
        return 0;

    case WM_LBUTTONUP:
        ev.kind = 3;
        ev.x = (int16_t)LOWORD(lp);
        ev.y = (int16_t)HIWORD(lp);
        ev.a = 1;
        ev.b = cur_mods();
        push_event(ev);
        return 0;

    case WM_RBUTTONUP:
        ev.kind = 3;
        ev.x = (int16_t)LOWORD(lp);
        ev.y = (int16_t)HIWORD(lp);
        ev.a = 2;
        ev.b = cur_mods();
        push_event(ev);
        return 0;

    case WM_MOUSEWHEEL: {
        POINT pt;
        pt.x = (int16_t)LOWORD(lp);
        pt.y = (int16_t)HIWORD(lp);
        ScreenToClient(hwnd, &pt);
        ev.kind = 4;
        ev.x = pt.x;
        ev.y = pt.y;
        ev.a = (int16_t)HIWORD(wp);
        ev.b = cur_mods();
        push_event(ev);
        return 0;
    }

    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        ev.kind = 5;
        ev.a = (int32_t)wp;
        ev.b = cur_mods();
        push_event(ev);
        return 0;

    case WM_CHAR:
        if (wp >= 32 && wp < 127) {
            ev.kind = 6;
            ev.a = (int32_t)wp;
            ev.b = cur_mods();
            push_event(ev);
        }
        return 0;

    case WM_DROPFILES: {
        HDROP hd = (HDROP)wp;
        POINT pt;
        DragQueryPoint(hd, &pt);
        UINT count = DragQueryFileW(hd, 0xFFFFFFFF, NULL, 0);
        g_drop_count = 0;
        for (UINT i = 0; i < count && i < BM_MAX_DROPS; i++) {
            UINT n = DragQueryFileW(hd, i, g_drops[i], 1024);
            if (n > 0) g_drop_count++;
        }
        DragFinish(hd);
        if (g_drop_count > 0) {
            ev.kind = 9;
            ev.x = pt.x;
            ev.y = pt.y;
            ev.a = g_drop_count;
            push_event(ev);
        }
        return 0;
    }

    case WM_ERASEBKGND:
        return 1;
    }

    return DefWindowProcW(hwnd, msg, wp, lp);
}

int32_t bm_win_open(const uint8_t *title_utf8, size_t title_len, int32_t w, int32_t h) {
    SetProcessDPIAware();
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);

    HINSTANCE inst = GetModuleHandleW(NULL);
    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_OWNDC;
    wc.lpfnWndProc = bm_wndproc;
    wc.hInstance = inst;
    g_cur_arrow = LoadCursor(NULL, IDC_ARROW);
    g_cur_hand = LoadCursor(NULL, IDC_HAND);
    wc.hCursor = g_cur_arrow;
    wc.hbrBackground = NULL;
    wc.lpszClassName = L"BloodMoveWindowClass";
    RegisterClassExW(&wc);

    wchar_t wtitle[256];
    utf8_to_wide(title_utf8, title_len, wtitle, 256);

    RECT rc = {0, 0, w, h};
    DWORD style = WS_OVERLAPPEDWINDOW | WS_VISIBLE;
    AdjustWindowRect(&rc, style, FALSE);

    int sw = GetSystemMetrics(SM_CXSCREEN);
    int sh = GetSystemMetrics(SM_CYSCREEN);
    int ww = rc.right - rc.left;
    int wh = rc.bottom - rc.top;
    int px = (sw - ww) / 2;
    int py = (sh - wh) / 2;
    if (px < 0) px = 0;
    if (py < 0) py = 0;

    g_hwnd = CreateWindowExW(
        WS_EX_ACCEPTFILES,
        L"BloodMoveWindowClass",
        wtitle,
        style,
        px, py, ww, wh,
        NULL, NULL, inst, NULL
    );
    if (!g_hwnd) return 0;

    // Try enabling dark immersive titlebar on Windows 10/11 (attr 20).
    typedef HRESULT (WINAPI *DwmSetWindowAttributeFn)(HWND, DWORD, LPCVOID, DWORD);
    HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
    if (dwm) {
        DwmSetWindowAttributeFn fn = (DwmSetWindowAttributeFn)GetProcAddress(dwm, "DwmSetWindowAttribute");
        if (fn) {
            BOOL dark = TRUE;
            fn(g_hwnd, 20, &dark, sizeof(dark));
            // Crimson-tinted border & caption (Windows 11)
            COLORREF caption = RGB(18, 6, 9);
            COLORREF textc = RGB(242, 224, 228);
            COLORREF border = RGB(115, 18, 30);
            fn(g_hwnd, 35, &caption, sizeof(caption));
            fn(g_hwnd, 36, &textc, sizeof(textc));
            fn(g_hwnd, 34, &border, sizeof(border));
        }
        FreeLibrary(dwm);
    }

    g_hdc = GetDC(g_hwnd);
    RECT cr;
    if (GetClientRect(g_hwnd, &cr) && cr.right > 0 && cr.bottom > 0) {
        g_win_w = cr.right - cr.left;
        g_win_h = cr.bottom - cr.top;
    } else {
        g_win_w = w;
        g_win_h = h;
    }
    g_should_close = 0;
    DragAcceptFiles(g_hwnd, TRUE);
    ShowWindow(g_hwnd, SW_SHOW);
    SetForegroundWindow(g_hwnd);
    SetFocus(g_hwnd);
    UpdateWindow(g_hwnd);
    return 1;
}

void bm_win_set_cursor_hand(int32_t is_hand) {
    int want = is_hand ? 1 : 0;
    if (want != g_cursor_hand) {
        g_cursor_hand = want;
        if (g_hwnd) {
            SetCursor(want ? g_cur_hand : g_cur_arrow);
        }
    }
}

void bm_win_flush_events(void) {
    MSG msg;
    while (PeekMessageW(&msg, NULL, WM_MOUSEFIRST, WM_MOUSELAST, PM_REMOVE)) {
        // drop stale mouse clicks captured during modal dialogs
    }
    g_ev_head = 0;
    g_ev_tail = 0;
}

void bm_win_close(void) {
    if (g_hwnd) {
        if (g_hdc) {
            ReleaseDC(g_hwnd, g_hdc);
            g_hdc = NULL;
        }
        DestroyWindow(g_hwnd);
        g_hwnd = NULL;
    }
    CoUninitialize();
}

int32_t bm_win_poll(BmEvent *out, int32_t max_count) {
    MSG msg;
    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) {
            g_should_close = 1;
            break;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    int32_t n = 0;
    while (n < max_count && g_ev_tail != g_ev_head) {
        out[n++] = g_events[g_ev_tail];
        g_ev_tail = (g_ev_tail + 1) % BM_MAX_EVENTS;
    }
    return n;
}

void bm_win_present(const uint32_t *pixels_bgra, int32_t w, int32_t h) {
    if (!g_hwnd || !g_hdc || !pixels_bgra || w <= 0 || h <= 0) return;
    RECT cr;
    if (GetClientRect(g_hwnd, &cr) && cr.right > 0 && cr.bottom > 0) {
        g_win_w = cr.right - cr.left;
        g_win_h = cr.bottom - cr.top;
    }
    BITMAPINFO bmi;
    memset(&bmi, 0, sizeof(bmi));
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h; // top-down DIB
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    SetStretchBltMode(g_hdc, COLORONCOLOR);
    StretchDIBits(g_hdc, 0, 0, g_win_w, g_win_h, 0, 0, w, h, pixels_bgra, &bmi, DIB_RGB_COLORS, SRCCOPY);
}

int32_t bm_win_width(void) { return g_win_w; }
int32_t bm_win_height(void) { return g_win_h; }
int32_t bm_win_should_close(void) { return g_should_close; }

size_t bm_win_get_drop(int32_t index, uint8_t *out, size_t cap) {
    if (index < 0 || index >= g_drop_count) return 0;
    return wide_to_utf8(g_drops[index], out, cap);
}

// ---------------------------------------------------------------------------
// Native Windows File / Folder Pickers & Clipboard
// ---------------------------------------------------------------------------

size_t bm_pick_file(uint8_t *out, size_t cap) {
    ReleaseCapture();
    wchar_t buf[1024];
    buf[0] = L'\0';
    OPENFILENAMEW ofn;
    memset(&ofn, 0, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_hwnd;
    ofn.lpstrFilter = L"All Files (*.*)\0*.*\0";
    ofn.lpstrFile = buf;
    ofn.nMaxFile = 1024;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    BOOL ok = GetOpenFileNameW(&ofn);
    bm_win_flush_events();
    if (!ok) return 0;
    return wide_to_utf8(buf, out, cap);
}

size_t bm_pick_folder(uint8_t *out, size_t cap) {
    ReleaseCapture();
    size_t written = 0;
    IFileOpenDialog *dlg = NULL;
    HRESULT hr = CoCreateInstance(&CLSID_FileOpenDialog, NULL, CLSCTX_INPROC_SERVER, &IID_IFileOpenDialog, (void **)&dlg);
    if (SUCCEEDED(hr) && dlg) {
        DWORD opts = 0;
        dlg->lpVtbl->GetOptions(dlg, &opts);
        dlg->lpVtbl->SetOptions(dlg, opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR);
        dlg->lpVtbl->SetTitle(dlg, L"Select Folder for BloodMove");
        if (SUCCEEDED(dlg->lpVtbl->Show(dlg, g_hwnd))) {
            IShellItem *item = NULL;
            if (SUCCEEDED(dlg->lpVtbl->GetResult(dlg, &item)) && item) {
                PWSTR path = NULL;
                if (SUCCEEDED(item->lpVtbl->GetDisplayName(item, SIGDN_FILESYSPATH, &path)) && path) {
                    written = wide_to_utf8(path, out, cap);
                    CoTaskMemFree(path);
                }
                item->lpVtbl->Release(item);
            }
        }
        dlg->lpVtbl->Release(dlg);
        bm_win_flush_events();
        return written;
    }

    // Fallback: SHBrowseForFolderW
    wchar_t buf[1024];
    buf[0] = L'\0';
    BROWSEINFOW bi;
    memset(&bi, 0, sizeof(bi));
    bi.hwndOwner = g_hwnd;
    bi.pszDisplayName = buf;
    bi.lpszTitle = L"Select folder for BloodMove";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE | BIF_USENEWUI;
    PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
    bm_win_flush_events();
    if (!pidl) return 0;
    BOOL ok = SHGetPathFromIDListW(pidl, buf);
    CoTaskMemFree(pidl);
    if (!ok) return 0;
    return wide_to_utf8(buf, out, cap);
}

size_t bm_get_clipboard(uint8_t *out, size_t cap) {
    if (!OpenClipboard(g_hwnd)) return 0;
    HANDLE h = GetClipboardData(CF_UNICODETEXT);
    size_t n = 0;
    if (h) {
        const wchar_t *p = (const wchar_t *)GlobalLock(h);
        if (p) {
            n = wide_to_utf8(p, out, cap);
            GlobalUnlock(h);
        }
    }
    CloseClipboard();
    return n;
}

// ---------------------------------------------------------------------------
// Crisp GDI Font Glyph Rasterizer (Segoe UI / Consolas -> Alpha bitmap)
// ---------------------------------------------------------------------------
// Renders ASCII 32..126 into a caller-provided alpha atlas buffer.
// Metrics per glyph (6 int32s): x, y, w, h, advance, yoff.

int32_t bm_build_font_atlas(
    const uint8_t *face_utf8,
    size_t face_len,
    int32_t px_size,
    int32_t bold,
    uint8_t *out_alpha,
    int32_t atlas_w,
    int32_t atlas_h,
    int32_t *out_metrics,
    int32_t *out_line_h
) {
    wchar_t face[128];
    utf8_to_wide(face_utf8, face_len, face, 128);

    HDC hdc = CreateCompatibleDC(NULL);
    if (!hdc) return 0;

    BITMAPINFO bmi;
    memset(&bmi, 0, sizeof(bmi));
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = atlas_w;
    bmi.bmiHeader.biHeight = -atlas_h;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void *bits = NULL;
    HBITMAP bmp = CreateDIBSection(hdc, &bmi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (!bmp || !bits) {
        if (bmp) DeleteObject(bmp);
        DeleteDC(hdc);
        return 0;
    }

    HGDIOBJ old_bmp = SelectObject(hdc, bmp);
    HFONT font = CreateFontW(
        -px_size, 0, 0, 0,
        bold ? FW_SEMIBOLD : FW_NORMAL,
        FALSE, FALSE, FALSE,
        DEFAULT_CHARSET,
        OUT_TT_PRECIS,
        CLIP_DEFAULT_PRECIS,
        ANTIALIASED_QUALITY,
        DEFAULT_PITCH | FF_DONTCARE,
        face
    );
    HGDIOBJ old_font = SelectObject(hdc, font);

    memset(bits, 0, (size_t)atlas_w * (size_t)atlas_h * 4);
    SetBkMode(hdc, OPAQUE);
    SetBkColor(hdc, RGB(0, 0, 0));
    SetTextColor(hdc, RGB(255, 255, 255));

    TEXTMETRICW tm;
    GetTextMetricsW(hdc, &tm);
    if (out_line_h) *out_line_h = (int32_t)tm.tmHeight;

    int pen_x = 2;
    int pen_y = 2;
    int row_h = (int)tm.tmHeight + 4;

    for (int ch = 32; ch <= 126; ch++) {
        wchar_t wc = (wchar_t)ch;
        SIZE sz;
        GetTextExtentPoint32W(hdc, &wc, 1, &sz);
        int gw = (int)sz.cx;
        int gh = (int)tm.tmHeight;
        if (gw < 1) gw = 1;

        if (pen_x + gw + 4 >= atlas_w) {
            pen_x = 2;
            pen_y += row_h;
        }
        if (pen_y + gh + 2 >= atlas_h) {
            break;
        }

        TextOutW(hdc, pen_x, pen_y, &wc, 1);

        int idx = (ch - 32) * 6;
        out_metrics[idx + 0] = pen_x;
        out_metrics[idx + 1] = pen_y;
        out_metrics[idx + 2] = gw;
        out_metrics[idx + 3] = gh;
        out_metrics[idx + 4] = gw;
        out_metrics[idx + 5] = 0;

        pen_x += gw + 4;
    }

    GdiFlush();
    const uint32_t *px = (const uint32_t *)bits;
    size_t total = (size_t)atlas_w * (size_t)atlas_h;
    for (size_t i = 0; i < total; i++) {
        uint32_t c = px[i];
        uint32_t r = (c >> 16) & 0xFF;
        uint32_t g = (c >> 8) & 0xFF;
        uint32_t b = c & 0xFF;
        uint32_t lum = (r * 3 + g * 4 + b) >> 3;
        out_alpha[i] = (uint8_t)lum;
    }

    SelectObject(hdc, old_font);
    SelectObject(hdc, old_bmp);
    DeleteObject(font);
    DeleteObject(bmp);
    DeleteDC(hdc);
    return 1;
}

// ---------------------------------------------------------------------------
// Hardware Probe (SSD vs HDD, BusType NVMe/SATA/USB, Sector Alignment, Disk#)
// Uses dwDesiredAccess = 0 so it works WITHOUT Administrator privileges!
// ---------------------------------------------------------------------------

int32_t bm_hw_probe(const uint8_t *path_utf8, size_t path_len, BmHwInfo *out, uint8_t *out_model, size_t model_cap, size_t *out_model_len) {
    memset(out, 0, sizeof(*out));
    out->logical_sector = 512;
    out->physical_sector = 4096;
    out->disk_number = 0xFFFFFFFFu;
    out->seek_penalty = 2;
    if (out_model_len) *out_model_len = 0;

    wchar_t wpath[1024];
    utf8_to_wide(path_utf8, path_len, wpath, 1024);

    wchar_t root[16];
    if (wpath[0] && wpath[1] == L':') {
        root[0] = wpath[0];
        root[1] = L':';
        root[2] = L'\\';
        root[3] = L'\0';
    } else if (wpath[0] == L'\\' && wpath[1] == L'\\') {
        out->drive_kind = 5; // Network UNC
        out->flags = 1;
        if (out_model && model_cap > 0) {
            const char *m = "Network Share (SMB/UNC)";
            size_t ml = strlen(m);
            if (ml > model_cap) ml = model_cap;
            memcpy(out_model, m, ml);
            if (out_model_len) *out_model_len = ml;
        }
        return 1;
    } else {
        GetCurrentDirectoryW(1024, wpath);
        root[0] = wpath[0];
        root[1] = L':';
        root[2] = L'\\';
        root[3] = L'\0';
    }

    UINT dtype = GetDriveTypeW(root);
    if (dtype == DRIVE_REMOTE) {
        out->drive_kind = 5;
        out->flags = 1;
    } else if (dtype == DRIVE_REMOVABLE) {
        out->removable = 1;
    } else if (dtype == DRIVE_RAMDISK) {
        out->drive_kind = 6;
    }

    ULARGE_INTEGER avail, total, free_b;
    if (GetDiskFreeSpaceExW(root, &avail, &total, &free_b)) {
        out->total_bytes = (uint64_t)total.QuadPart;
        out->free_bytes = (uint64_t)avail.QuadPart;
    }

    DWORD spc = 0, bps = 0, nfc = 0, tnc = 0;
    if (GetDiskFreeSpaceW(root, &spc, &bps, &nfc, &tnc) && bps >= 512) {
        out->logical_sector = (uint32_t)bps;
        if (out->physical_sector < out->logical_sector) {
            out->physical_sector = out->logical_sector;
        }
    }

    wchar_t vol[16];
    swprintf(vol, 16, L"\\\\.\\%c:", root[0]);

    HANDLE hv = CreateFileW(vol, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (hv != INVALID_HANDLE_VALUE) {
        out->flags |= 1;

        // 1. Seek penalty -> HDD vs SSD
        STORAGE_PROPERTY_QUERY q;
        memset(&q, 0, sizeof(q));
        q.PropertyId = StorageDeviceSeekPenaltyProperty;
        q.QueryType = PropertyStandardQuery;
        DEVICE_SEEK_PENALTY_DESCRIPTOR spd;
        DWORD br = 0;
        if (DeviceIoControl(hv, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), &spd, sizeof(spd), &br, NULL)) {
            out->seek_penalty = spd.IncursSeekPenalty ? 1u : 0u;
            out->flags |= 2;
        }

        // 2. Access alignment -> physical sector size
        memset(&q, 0, sizeof(q));
        q.PropertyId = StorageAccessAlignmentProperty;
        q.QueryType = PropertyStandardQuery;
        STORAGE_ACCESS_ALIGNMENT_DESCRIPTOR aad;
        if (DeviceIoControl(hv, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), &aad, sizeof(aad), &br, NULL)) {
            if (aad.BytesPerLogicalSector >= 512) out->logical_sector = aad.BytesPerLogicalSector;
            if (aad.BytesPerPhysicalSector >= 512) out->physical_sector = aad.BytesPerPhysicalSector;
            out->flags |= 4;
        }

        // 3. Volume disk extents -> physical disk number (to detect same-HDD contention)
        uint8_t ext_buf[256];
        memset(ext_buf, 0, sizeof(ext_buf));
        if (DeviceIoControl(hv, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, NULL, 0, ext_buf, sizeof(ext_buf), &br, NULL)) {
            VOLUME_DISK_EXTENTS *vde = (VOLUME_DISK_EXTENTS *)ext_buf;
            if (vde->NumberOfDiskExtents > 0) {
                out->disk_number = (uint32_t)vde->Extents[0].DiskNumber;
            }
        }

        // 4. Device descriptor -> BusType & Vendor/Product model string
        memset(&q, 0, sizeof(q));
        q.PropertyId = StorageDeviceProperty;
        q.QueryType = PropertyStandardQuery;
        uint8_t dev_buf[1024];
        memset(dev_buf, 0, sizeof(dev_buf));
        if (DeviceIoControl(hv, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), dev_buf, sizeof(dev_buf), &br, NULL)) {
            STORAGE_DEVICE_DESCRIPTOR *sdd = (STORAGE_DEVICE_DESCRIPTOR *)dev_buf;
            out->bus_type = (uint32_t)sdd->BusType;
            if (sdd->RemovableMedia) out->removable = 1;

            char model[256];
            model[0] = '\0';
            if (sdd->VendorIdOffset && sdd->VendorIdOffset < br) {
                const char *v = (const char *)(dev_buf + sdd->VendorIdOffset);
                strncat(model, v, 100);
                // trim trailing spaces
                size_t ml = strlen(model);
                while (ml > 0 && model[ml - 1] == ' ') model[--ml] = '\0';
            }
            if (sdd->ProductIdOffset && sdd->ProductIdOffset < br) {
                const char *p = (const char *)(dev_buf + sdd->ProductIdOffset);
                if (model[0]) strncat(model, " ", 2);
                strncat(model, p, 120);
                size_t ml = strlen(model);
                while (ml > 0 && model[ml - 1] == ' ') model[--ml] = '\0';
            }
            if (model[0] && out_model && model_cap > 0) {
                size_t ml = strlen(model);
                if (ml > model_cap) ml = model_cap;
                memcpy(out_model, model, ml);
                if (out_model_len) *out_model_len = ml;
            }
        }
        CloseHandle(hv);
    }

    // Classify drive_kind
    if (out->drive_kind == 0) {
        if (out->bus_type == BusTypeNvme) {
            out->drive_kind = 1; // NVMe SSD
        } else if (out->bus_type == BusTypeUsb || out->removable) {
            out->drive_kind = 4; // USB / Removable
        } else if (out->seek_penalty == 0) {
            out->drive_kind = 2; // SATA / SAS SSD
        } else if (out->seek_penalty == 1) {
            out->drive_kind = 3; // Spinning HDD
        } else if (out->bus_type == BusTypeSata || out->bus_type == BusTypeSas) {
            out->drive_kind = 2; // Default conservative SSD if unknown
        } else {
            out->drive_kind = 2;
        }
    }

    if (out_model_len && *out_model_len == 0 && out_model && model_cap > 0) {
        const char *fallback =
            out->drive_kind == 1 ? "NVMe Solid State Drive" :
            out->drive_kind == 2 ? "SATA Solid State Drive" :
            out->drive_kind == 3 ? "Spinning Hard Disk (HDD)" :
            out->drive_kind == 4 ? "USB Removable Storage" :
            out->drive_kind == 5 ? "Network Share" :
            out->drive_kind == 6 ? "RAM Disk" : "Local Storage Volume";
        size_t fl = strlen(fallback);
        if (fl > model_cap) fl = model_cap;
        memcpy(out_model, fallback, fl);
        *out_model_len = fl;
    }

    return 1;
}

// ---------------------------------------------------------------------------
// Hardware-Tuned File I/O & Aligned Buffers
// ---------------------------------------------------------------------------

uint8_t *bm_alloc_aligned(size_t bytes) {
    if (bytes == 0) bytes = 4096;
    return (uint8_t *)VirtualAlloc(NULL, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
}

void bm_free_aligned(uint8_t *ptr) {
    if (ptr) VirtualFree(ptr, 0, MEM_RELEASE);
}

// flags:
//   bit0: write (else read)
//   bit1: NO_BUFFERING
//   bit2: WRITE_THROUGH
//   bit3: SEQUENTIAL_SCAN
//   bit4: OVERLAPPED
uint64_t bm_fs_open(const uint8_t *path_utf8, size_t path_len, uint32_t flags, uint64_t prealloc_bytes) {
    wchar_t wpath[1024];
    utf8_to_wide_path(path_utf8, path_len, wpath, 1024);

    DWORD access = (flags & 1u) ? (GENERIC_WRITE | GENERIC_READ) : GENERIC_READ;
    DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE;
    DWORD disp = (flags & 1u) ? CREATE_ALWAYS : OPEN_EXISTING;
    DWORD attr = FILE_ATTRIBUTE_NORMAL;
    if (flags & 2u) attr |= FILE_FLAG_NO_BUFFERING;
    if (flags & 4u) attr |= FILE_FLAG_WRITE_THROUGH;
    if (flags & 8u) attr |= FILE_FLAG_SEQUENTIAL_SCAN;
    if (flags & 16u) attr |= FILE_FLAG_OVERLAPPED;

    HANDLE h = CreateFileW(wpath, access, share, NULL, disp, attr, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;

    if ((flags & 1u) && prealloc_bytes > 0) {
        FILE_END_OF_FILE_INFO eof;
        eof.EndOfFile.QuadPart = (LONGLONG)prealloc_bytes;
        SetFileInformationByHandle(h, FileEndOfFileInfo, &eof, sizeof(eof));
        FILE_ALLOCATION_INFO alloc;
        alloc.AllocationSize.QuadPart = (LONGLONG)prealloc_bytes;
        SetFileInformationByHandle(h, FileAllocationInfo, &alloc, sizeof(alloc));
    }

    return (uint64_t)(uintptr_t)h;
}

uint64_t bm_fs_open_rw_existing(const uint8_t *path_utf8, size_t path_len) {
    wchar_t wpath[1024];
    utf8_to_wide(path_utf8, path_len, wpath, 1024);
    HANDLE h = CreateFileW(wpath, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    return (uint64_t)(uintptr_t)h;
}

int32_t bm_fs_set_eof(uint64_t handle, uint64_t size_bytes) {
    if (!handle) return 0;
    HANDLE h = (HANDLE)(uintptr_t)handle;
    FILE_END_OF_FILE_INFO eof;
    eof.EndOfFile.QuadPart = (LONGLONG)size_bytes;
    return SetFileInformationByHandle(h, FileEndOfFileInfo, &eof, sizeof(eof)) ? 1 : 0;
}

void bm_fs_close(uint64_t handle) {
    if (handle) CloseHandle((HANDLE)(uintptr_t)handle);
}

int64_t bm_fs_read_raw(uint64_t handle, uint8_t *buf, uint32_t len) {
    if (!handle || !buf || len == 0) return 0;
    DWORD got = 0;
    if (!ReadFile((HANDLE)(uintptr_t)handle, buf, (DWORD)len, &got, NULL)) {
        DWORD err = GetLastError();
        if (err == ERROR_HANDLE_EOF) return 0;
        return -1;
    }
    return (int64_t)got;
}

int64_t bm_fs_write_raw(uint64_t handle, const uint8_t *buf, uint32_t len) {
    if (!handle || !buf || len == 0) return 0;
    DWORD wrote = 0;
    if (!WriteFile((HANDLE)(uintptr_t)handle, buf, (DWORD)len, &wrote, NULL)) {
        return -1;
    }
    return (int64_t)wrote;
}

int32_t bm_fs_flush(uint64_t handle) {
    if (!handle) return 0;
    return FlushFileBuffers((HANDLE)(uintptr_t)handle) ? 1 : 0;
}

int32_t bm_fs_seek(uint64_t handle, uint64_t offset) {
    if (!handle) return 0;
    LARGE_INTEGER li;
    li.QuadPart = (LONGLONG)offset;
    return SetFilePointerEx((HANDLE)(uintptr_t)handle, li, NULL, FILE_BEGIN) ? 1 : 0;
}

// High-speed overlapped (double-buffered) file copy executed with VirtualAlloc
// aligned buffers and real Win32 async ReadFile / WriteFile so NVMe & SATA SSDs
// overlap read I/O with write I/O inside the kernel simultaneously!
// mode_flags:
//   bit0: use NO_BUFFERING on src+dst (when size >= threshold)
//   bit1: use WRITE_THROUGH
//   bit2: use SEQUENTIAL_SCAN
//   bit3: flush before close
//   bit4: unlink src after success (cross-volume MOVE)
//   bit5: compute fast FNV-1a 64-bit checksum
int32_t bm_fs_copy_pipeline(
    const uint8_t *src_utf8, size_t src_len,
    const uint8_t *dst_utf8, size_t dst_len,
    uint32_t chunk_bytes,
    uint32_t sector_align,
    uint32_t queue_depth,
    uint32_t mode_flags,
    uint64_t *out_bytes,
    uint64_t *out_hash,
    uint64_t *progress_atomic
) {
    if (out_bytes) *out_bytes = 0;
    if (out_hash) *out_hash = 0;

    wchar_t wsrc[1024], wdst[1024];
    utf8_to_wide_path(src_utf8, src_len, wsrc, 1024);
    utf8_to_wide_path(dst_utf8, dst_len, wdst, 1024);

    if (sector_align < 512) sector_align = 4096;
    if (chunk_bytes < sector_align) chunk_bytes = sector_align;
    chunk_bytes = (chunk_bytes + sector_align - 1) & ~(sector_align - 1);
    if (queue_depth < 1) queue_depth = 1;
    if (queue_depth > 4) queue_depth = 4;

    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(wsrc, GetFileExInfoStandard, &fad)) {
        return -1;
    }
    uint64_t file_size = ((uint64_t)fad.nFileSizeHigh << 32) | (uint64_t)fad.nFileSizeLow;

    // Fast path for 0-byte files
    if (file_size == 0) {
        HANDLE hd0 = CreateFileW(wdst, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (hd0 == INVALID_HANDLE_VALUE) return -2;
        CloseHandle(hd0);
        if (out_hash) *out_hash = 14695981039346656037ULL;
        if (mode_flags & 16u) DeleteFileW(wsrc);
        return 0;
    }

    int use_nobuf = ((mode_flags & 1u) && file_size >= (uint64_t)sector_align * 16ULL) ? 1 : 0;
    int use_overlapped = (queue_depth >= 2 && file_size >= (uint64_t)chunk_bytes) ? 1 : 0;

    DWORD src_attr = FILE_ATTRIBUTE_NORMAL;
    DWORD dst_attr = FILE_ATTRIBUTE_NORMAL;
    if (use_nobuf) {
        src_attr |= FILE_FLAG_NO_BUFFERING;
        dst_attr |= FILE_FLAG_NO_BUFFERING;
    }
    if (mode_flags & 2u) dst_attr |= FILE_FLAG_WRITE_THROUGH;
    if (mode_flags & 4u) {
        src_attr |= FILE_FLAG_SEQUENTIAL_SCAN;
        dst_attr |= FILE_FLAG_SEQUENTIAL_SCAN;
    }
    if (use_overlapped) {
        src_attr |= FILE_FLAG_OVERLAPPED;
        dst_attr |= FILE_FLAG_OVERLAPPED;
    }

    HANDLE hs = CreateFileW(wsrc, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, src_attr, NULL);
    if (hs == INVALID_HANDLE_VALUE && use_nobuf) {
        // Fallback cleanly if filesystem rejects unbuffered (e.g. compressed/encrypted/RAM)
        use_nobuf = 0;
        src_attr &= ~(DWORD)FILE_FLAG_NO_BUFFERING;
        dst_attr &= ~(DWORD)FILE_FLAG_NO_BUFFERING;
        hs = CreateFileW(wsrc, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, src_attr, NULL);
    }
    if (hs == INVALID_HANDLE_VALUE) return -1;

    HANDLE hd = CreateFileW(wdst, GENERIC_WRITE | GENERIC_READ, FILE_SHARE_READ, NULL, CREATE_ALWAYS, dst_attr, NULL);
    if (hd == INVALID_HANDLE_VALUE && use_nobuf) {
        use_nobuf = 0;
        dst_attr &= ~(DWORD)FILE_FLAG_NO_BUFFERING;
        hd = CreateFileW(wdst, GENERIC_WRITE | GENERIC_READ, FILE_SHARE_READ, NULL, CREATE_ALWAYS, dst_attr, NULL);
    }
    if (hd == INVALID_HANDLE_VALUE) {
        CloseHandle(hs);
        return -2;
    }

    // Pre-allocate destination file extents to eliminate NTFS cluster fragmentation & metadata stalls!
    uint64_t alloc_size = use_nobuf ? ((file_size + sector_align - 1) & ~((uint64_t)sector_align - 1)) : file_size;
    FILE_END_OF_FILE_INFO eof;
    eof.EndOfFile.QuadPart = (LONGLONG)alloc_size;
    SetFileInformationByHandle(hd, FileEndOfFileInfo, &eof, sizeof(eof));
    FILE_ALLOCATION_INFO al;
    al.AllocationSize.QuadPart = (LONGLONG)alloc_size;
    SetFileInformationByHandle(hd, FileAllocationInfo, &al, sizeof(al));

    uint64_t hash = 14695981039346656037ULL;
    const uint64_t fnv_prime = 1099511628211ULL;
    int compute_hash = (mode_flags & 32u) ? 1 : 0;
    uint64_t total_copied = 0;
    int32_t err = 0;

    if (!use_overlapped) {
        uint8_t *buf = bm_alloc_aligned(chunk_bytes);
        if (!buf) { CloseHandle(hs); CloseHandle(hd); return -3; }

        uint64_t offset = 0;
        while (offset < file_size) {
            uint64_t rem = file_size - offset;
            DWORD to_read = (rem > chunk_bytes) ? chunk_bytes : (DWORD)rem;
            if (use_nobuf) {
                to_read = (to_read + sector_align - 1) & ~(sector_align - 1);
            }
            DWORD got = 0;
            if (!ReadFile(hs, buf, to_read, &got, NULL) || got == 0) {
                DWORD gle = GetLastError();
                if (gle == ERROR_HANDLE_EOF && offset >= file_size) break;
                err = -4;
                break;
            }
            DWORD valid = (uint64_t)got > rem ? (DWORD)rem : got;
            if (compute_hash) {
                for (DWORD i = 0; i < valid; i++) {
                    hash ^= (uint64_t)buf[i];
                    hash *= fnv_prime;
                }
            }
            DWORD to_write = use_nobuf ? ((valid + sector_align - 1) & ~(sector_align - 1)) : valid;
            DWORD wrote = 0;
            if (!WriteFile(hd, buf, to_write, &wrote, NULL) || wrote != to_write) {
                err = -5;
                break;
            }
            offset += valid;
            total_copied += valid;
            if (progress_atomic) {
                InterlockedExchangeAdd64((volatile LONG64 *)progress_atomic, (LONG64)valid);
            }
        }
        bm_free_aligned(buf);
    } else {
        // Double-buffered overlapped pipeline: READ slot[cur] while WRITE slot[prev] is in flight!
        uint8_t *bufs[2] = { bm_alloc_aligned(chunk_bytes), bm_alloc_aligned(chunk_bytes) };
        if (!bufs[0] || !bufs[1]) {
            if (bufs[0]) bm_free_aligned(bufs[0]);
            if (bufs[1]) bm_free_aligned(bufs[1]);
            CloseHandle(hs); CloseHandle(hd);
            return -3;
        }
        OVERLAPPED ov_r[2], ov_w;
        memset(ov_r, 0, sizeof(ov_r));
        memset(&ov_w, 0, sizeof(ov_w));
        ov_r[0].hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
        ov_r[1].hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
        ov_w.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);

        uint64_t read_off = 0;
        int cur = 0;
        int write_pending = 0;
        DWORD pending_valid = 0;
        DWORD cur_valid[2] = {0, 0};

        // Prime first read
        DWORD first_to_read = (file_size > chunk_bytes) ? chunk_bytes : (DWORD)file_size;
        DWORD first_req = use_nobuf ? ((first_to_read + sector_align - 1) & ~(sector_align - 1)) : first_to_read;
        ov_r[0].Offset = 0;
        ov_r[0].OffsetHigh = 0;
        DWORD got0 = 0;
        BOOL ok_r0 = ReadFile(hs, bufs[0], first_req, &got0, &ov_r[0]);
        if (!ok_r0 && GetLastError() != ERROR_IO_PENDING) {
            err = -4;
        }
        cur_valid[0] = first_to_read;
        read_off += first_to_read;

        uint64_t write_off = 0;
        while (err == 0) {
            // Wait for current read to finish
            DWORD got = 0;
            if (!GetOverlappedResult(hs, &ov_r[cur], &got, TRUE)) {
                err = -4;
                break;
            }
            DWORD valid = cur_valid[cur];
            if (got < valid) valid = got;

            int next = cur ^ 1;
            int next_started = 0;

            // Kick off NEXT read immediately on slot[next] ONLY after previous write on slot[next] completes!
            if (write_pending) {
                DWORD pw = 0;
                if (!GetOverlappedResult(hd, &ov_w, &pw, TRUE)) {
                    err = -5;
                    break;
                }
                write_pending = 0;
                total_copied += pending_valid;
                if (progress_atomic) {
                    InterlockedExchangeAdd64((volatile LONG64 *)progress_atomic, (LONG64)pending_valid);
                }
            }

            if (read_off < file_size) {
                uint64_t rem = file_size - read_off;
                DWORD n_valid = (rem > chunk_bytes) ? chunk_bytes : (DWORD)rem;
                DWORD n_req = use_nobuf ? ((n_valid + sector_align - 1) & ~(sector_align - 1)) : n_valid;
                ResetEvent(ov_r[next].hEvent);
                ov_r[next].Offset = (DWORD)(read_off & 0xFFFFFFFFULL);
                ov_r[next].OffsetHigh = (DWORD)(read_off >> 32);
                DWORD ng = 0;
                BOOL ok_rn = ReadFile(hs, bufs[next], n_req, &ng, &ov_r[next]);
                if (!ok_rn && GetLastError() != ERROR_IO_PENDING) {
                    err = -4;
                    break;
                }
                cur_valid[next] = n_valid;
                read_off += n_valid;
                next_started = 1;
            }

            if (compute_hash) {
                for (DWORD i = 0; i < valid; i++) {
                    hash ^= (uint64_t)bufs[cur][i];
                    hash *= fnv_prime;
                }
            }

            // Kick off WRITE of slot[cur] concurrently with next read on slot[next]!
            DWORD w_req = use_nobuf ? ((valid + sector_align - 1) & ~(sector_align - 1)) : valid;
            ResetEvent(ov_w.hEvent);
            ov_w.Offset = (DWORD)(write_off & 0xFFFFFFFFULL);
            ov_w.OffsetHigh = (DWORD)(write_off >> 32);
            DWORD nw = 0;
            BOOL ok_w = WriteFile(hd, bufs[cur], w_req, &nw, &ov_w);
            if (!ok_w && GetLastError() != ERROR_IO_PENDING) {
                err = -5;
                break;
            }
            write_pending = 1;
            pending_valid = valid;
            write_off += valid;

            if (!next_started) break;
            cur = next;
        }

        if (write_pending) {
            DWORD pw = 0;
            if (GetOverlappedResult(hd, &ov_w, &pw, TRUE)) {
                total_copied += pending_valid;
                if (progress_atomic) {
                    InterlockedExchangeAdd64((volatile LONG64 *)progress_atomic, (LONG64)pending_valid);
                }
            } else if (err == 0) {
                err = -5;
            }
        }

        CloseHandle(ov_r[0].hEvent);
        CloseHandle(ov_r[1].hEvent);
        CloseHandle(ov_w.hEvent);
        bm_free_aligned(bufs[0]);
        bm_free_aligned(bufs[1]);
    }

    if (err == 0 && (mode_flags & 8u)) {
        FlushFileBuffers(hd);
    }

    CloseHandle(hs);
    CloseHandle(hd);

    // Trim padded unbuffered tail back to exact file_size!
    if (err == 0 && use_nobuf && alloc_size != file_size) {
        HANDLE ht = CreateFileW(wdst, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (ht != INVALID_HANDLE_VALUE) {
            FILE_END_OF_FILE_INFO eof2;
            eof2.EndOfFile.QuadPart = (LONGLONG)file_size;
            SetFileInformationByHandle(ht, FileEndOfFileInfo, &eof2, sizeof(eof2));
            CloseHandle(ht);
        }
    }

    if (err == 0) {
        if (out_bytes) *out_bytes = total_copied;
        if (out_hash) *out_hash = hash;
        if (mode_flags & 16u) {
            if (!DeleteFileW(wsrc)) {
                DWORD attrs = GetFileAttributesW(wsrc);
                if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_READONLY)) {
                    SetFileAttributesW(wsrc, attrs & ~FILE_ATTRIBUTE_READONLY);
                    DeleteFileW(wsrc);
                }
            }
        }
    } else {
        g_last_fs_err = GetLastError();
        DeleteFileW(wdst);
    }
    return err;
}

int32_t bm_fs_move_fast(const uint8_t *src_utf8, size_t src_len, const uint8_t *dst_utf8, size_t dst_len) {
    wchar_t wsrc[1024], wdst[1024];
    utf8_to_wide_path(src_utf8, src_len, wsrc, 1024);
    utf8_to_wide_path(dst_utf8, dst_len, wdst, 1024);
    // Do NOT pass MOVEFILE_COPY_ALLOWED so we know if it was a true O(1) same-volume atomic rename!
    if (MoveFileExW(wsrc, wdst, MOVEFILE_REPLACE_EXISTING)) {
        g_last_fs_err = 0;
        return 1;
    }
    g_last_fs_err = GetLastError();
    return 0;
}

int32_t bm_fs_delete(const uint8_t *path_utf8, size_t path_len) {
    wchar_t wpath[1024];
    utf8_to_wide_path(path_utf8, path_len, wpath, 1024);
    if (DeleteFileW(wpath)) return 1;
    DWORD attrs = GetFileAttributesW(wpath);
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_READONLY)) {
        SetFileAttributesW(wpath, attrs & ~FILE_ATTRIBUTE_READONLY);
        if (DeleteFileW(wpath)) return 1;
    }
    g_last_fs_err = GetLastError();
    return 0;
}

int32_t bm_fs_rmdir(const uint8_t *path_utf8, size_t path_len) {
    wchar_t wpath[1024];
    utf8_to_wide_path(path_utf8, path_len, wpath, 1024);
    if (RemoveDirectoryW(wpath)) return 1;
    g_last_fs_err = GetLastError();
    return 0;
}

int32_t bm_fs_mkdir_all(const uint8_t *path_utf8, size_t path_len) {
    wchar_t wpath[1024];
    utf8_to_wide_path(path_utf8, path_len, wpath, 1024);
    if (wpath[0] == L'\0') return 0;
    wchar_t tmp[1024];
    size_t len = wcslen(wpath);
    if (len >= 1024) return 0;
    wcscpy(tmp, wpath);
    size_t start = 1;
    if (tmp[0] == L'\\' && tmp[1] == L'\\' && tmp[2] == L'?' && tmp[3] == L'\\') start = 7;
    for (size_t i = start; i < len; i++) {
        if (tmp[i] == L'\\' && tmp[i - 1] != L':') {
            tmp[i] = L'\0';
            CreateDirectoryW(tmp, NULL);
            tmp[i] = L'\\';
        }
    }
    if (CreateDirectoryW(tmp, NULL) || GetLastError() == ERROR_ALREADY_EXISTS) {
        g_last_fs_err = 0;
        return 1;
    }
    g_last_fs_err = GetLastError();
    return 0;
}

int32_t bm_fs_stat(const uint8_t *path_utf8, size_t path_len, BmDirEntry *out) {
    memset(out, 0, sizeof(*out));
    wchar_t wpath[1024];
    utf8_to_wide_path(path_utf8, path_len, wpath, 1024);
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(wpath, GetFileExInfoStandard, &fad)) {
        g_last_fs_err = GetLastError();
        return 0;
    }
    g_last_fs_err = 0;
    out->attrs = (uint32_t)fad.dwFileAttributes;
    out->is_dir = (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? 1u : 0u;
    out->size = ((uint64_t)fad.nFileSizeHigh << 32) | (uint64_t)fad.nFileSizeLow;
    out->mtime_100ns = ((uint64_t)fad.ftLastWriteTime.dwHighDateTime << 32) | (uint64_t)fad.ftLastWriteTime.dwLowDateTime;
    return 1;
}

uint32_t bm_fs_get_drive_mask(void) {
    return (uint32_t)GetLogicalDrives();
}

uint64_t bm_fs_find_first(const uint8_t *pattern_utf8, size_t pattern_len, uint8_t *out_name, size_t name_cap, size_t *out_name_len, BmDirEntry *out_entry) {
    wchar_t wpat[1024];
    utf8_to_wide_path(pattern_utf8, pattern_len, wpat, 1024);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(wpat, &fd);
    if (h == INVALID_HANDLE_VALUE) {
        g_last_fs_err = GetLastError();
        return 0;
    }
    g_last_fs_err = 0;
    if (out_name_len) *out_name_len = wide_to_utf8(fd.cFileName, out_name, name_cap);
    if (out_entry) {
        out_entry->attrs = (uint32_t)fd.dwFileAttributes;
        out_entry->is_dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? 1u : 0u;
        out_entry->size = ((uint64_t)fd.nFileSizeHigh << 32) | (uint64_t)fd.nFileSizeLow;
        out_entry->mtime_100ns = ((uint64_t)fd.ftLastWriteTime.dwHighDateTime << 32) | (uint64_t)fd.ftLastWriteTime.dwLowDateTime;
    }
    return (uint64_t)(uintptr_t)h;
}

int32_t bm_fs_find_next(uint64_t find_handle, uint8_t *out_name, size_t name_cap, size_t *out_name_len, BmDirEntry *out_entry) {
    if (!find_handle) return 0;
    WIN32_FIND_DATAW fd;
    if (!FindNextFileW((HANDLE)(uintptr_t)find_handle, &fd)) return 0;
    if (out_name_len) *out_name_len = wide_to_utf8(fd.cFileName, out_name, name_cap);
    if (out_entry) {
        out_entry->attrs = (uint32_t)fd.dwFileAttributes;
        out_entry->is_dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? 1u : 0u;
        out_entry->size = ((uint64_t)fd.nFileSizeHigh << 32) | (uint64_t)fd.nFileSizeLow;
        out_entry->mtime_100ns = ((uint64_t)fd.ftLastWriteTime.dwHighDateTime << 32) | (uint64_t)fd.ftLastWriteTime.dwLowDateTime;
    }
    return 1;
}

void bm_fs_find_close(uint64_t find_handle) {
    if (find_handle) FindClose((HANDLE)(uintptr_t)find_handle);
}

// ---------------------------------------------------------------------------
// Thin Winsock2 Network Layer (TCP tuned + TransmitFile + UDP LAN beacon)
// ---------------------------------------------------------------------------

static int g_wsa_init = 0;

int32_t bm_net_init(void) {
    if (g_wsa_init) return 1;
    WSADATA wd;
    if (WSAStartup(MAKEWORD(2, 2), &wd) != 0) return 0;
    g_wsa_init = 1;
    return 1;
}

static void tune_tcp_socket(SOCKET s, int32_t buf_bytes) {
    int nodelay = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&nodelay, sizeof(nodelay));
    int bsz = buf_bytes > 0 ? (int)buf_bytes : (4 * 1024 * 1024);
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, (const char *)&bsz, sizeof(bsz));
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char *)&bsz, sizeof(bsz));
}

uint64_t bm_net_tcp_listen(uint16_t port, int32_t buf_bytes) {
    if (!bm_net_init()) return 0;
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return 0;
    int reuse = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char *)&reuse, sizeof(reuse));
    tune_tcp_socket(s, buf_bytes);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(port);

    if (bind(s, (struct sockaddr *)&addr, sizeof(addr)) == SOCKET_ERROR) {
        closesocket(s);
        return 0;
    }
    if (listen(s, 32) == SOCKET_ERROR) {
        closesocket(s);
        return 0;
    }
    // Non-blocking listen socket so UI/server loop never blocks
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    return (uint64_t)(uintptr_t)s + 1ULL; // +1 so 0 always means invalid
}

uint64_t bm_net_tcp_accept(uint64_t listen_h, uint32_t *out_ip_be, int32_t buf_bytes) {
    if (!listen_h) return 0;
    SOCKET ls = (SOCKET)(uintptr_t)(listen_h - 1ULL);
    struct sockaddr_in cli;
    int clen = sizeof(cli);
    SOCKET cs = accept(ls, (struct sockaddr *)&cli, &clen);
    if (cs == INVALID_SOCKET) return 0;
    u_long nb = 0;
    ioctlsocket(cs, FIONBIO, &nb);
    tune_tcp_socket(cs, buf_bytes);
    DWORD rto = 15000;
    setsockopt(cs, SOL_SOCKET, SO_RCVTIMEO, (const char *)&rto, sizeof(rto));
    setsockopt(cs, SOL_SOCKET, SO_SNDTIMEO, (const char *)&rto, sizeof(rto));
    if (out_ip_be) *out_ip_be = (uint32_t)cli.sin_addr.s_addr;
    return (uint64_t)(uintptr_t)cs + 1ULL;
}

uint64_t bm_net_tcp_connect(const uint8_t *host_utf8, size_t host_len, uint16_t port, int32_t buf_bytes) {
    if (!bm_net_init()) return 0;
    char host[256];
    if (host_len >= 256) host_len = 255;
    memcpy(host, host_utf8, host_len);
    host[host_len] = '\0';

    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return 0;
    tune_tcp_socket(s, buf_bytes);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) {
        struct addrinfo hints, *res = NULL;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res) {
            closesocket(s);
            return 0;
        }
        addr.sin_addr = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
        freeaddrinfo(res);
    }

    if (connect(s, (struct sockaddr *)&addr, sizeof(addr)) == SOCKET_ERROR) {
        closesocket(s);
        return 0;
    }
    DWORD rto = 15000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&rto, sizeof(rto));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&rto, sizeof(rto));
    return (uint64_t)(uintptr_t)s + 1ULL;
}

int32_t bm_net_send_all(uint64_t sock_h, const uint8_t *buf, uint32_t len) {
    if (!sock_h) return -1;
    SOCKET s = (SOCKET)(uintptr_t)(sock_h - 1ULL);
    uint32_t sent = 0;
    while (sent < len) {
        int n = send(s, (const char *)(buf + sent), (int)(len - sent), 0);
        if (n <= 0) return -1;
        sent += (uint32_t)n;
    }
    return (int32_t)sent;
}

int32_t bm_net_recv_all(uint64_t sock_h, uint8_t *buf, uint32_t len) {
    if (!sock_h) return -1;
    SOCKET s = (SOCKET)(uintptr_t)(sock_h - 1ULL);
    uint32_t got = 0;
    while (got < len) {
        int n = recv(s, (char *)(buf + got), (int)(len - got), 0);
        if (n <= 0) return -1;
        got += (uint32_t)n;
    }
    return (int32_t)got;
}

int32_t bm_net_recv_some(uint64_t sock_h, uint8_t *buf, uint32_t cap) {
    if (!sock_h) return -1;
    SOCKET s = (SOCKET)(uintptr_t)(sock_h - 1ULL);
    int n = recv(s, (char *)buf, (int)cap, 0);
    if (n <= 0) return -1;
    return (int32_t)n;
}

// Zero-copy kernel disk->socket file send using Winsock2 TransmitFile!
int32_t bm_net_transmit_file(uint64_t sock_h, uint64_t file_h, uint64_t len_bytes) {
    if (!sock_h || !file_h) return 0;
    SOCKET s = (SOCKET)(uintptr_t)(sock_h - 1ULL);
    HANDLE fh = (HANDLE)(uintptr_t)file_h;
    uint64_t rem = len_bytes;
    while (rem > 0) {
        DWORD chunk = (rem > 0x40000000ULL) ? 0x40000000UL : (DWORD)rem;
        if (!TransmitFile(s, fh, chunk, 1024 * 1024, NULL, NULL, 0)) {
            return 0;
        }
        rem -= (uint64_t)chunk;
    }
    return 1;
}

void bm_net_close(uint64_t sock_h) {
    if (!sock_h) return;
    SOCKET s = (SOCKET)(uintptr_t)(sock_h - 1ULL);
    closesocket(s);
}

// UDP broadcast socket for LAN peer auto-discovery
uint64_t bm_net_udp_open(uint16_t bind_port) {
    if (!bm_net_init()) return 0;
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return 0;
    int reuse = 1;
    int bcast = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char *)&reuse, sizeof(reuse));
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, (const char *)&bcast, sizeof(bcast));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(bind_port);
    if (bind(s, (struct sockaddr *)&addr, sizeof(addr)) == SOCKET_ERROR) {
        closesocket(s);
        return 0;
    }
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    return (uint64_t)(uintptr_t)s + 1ULL;
}

int32_t bm_net_udp_bcast(uint64_t udp_h, uint16_t port, const uint8_t *buf, uint32_t len) {
    if (!udp_h) return -1;
    SOCKET s = (SOCKET)(uintptr_t)(udp_h - 1ULL);
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_addr.s_addr = INADDR_BROADCAST;
    dst.sin_port = htons(port);
    return (int32_t)sendto(s, (const char *)buf, (int)len, 0, (struct sockaddr *)&dst, sizeof(dst));
}

int32_t bm_net_udp_recv(uint64_t udp_h, uint8_t *buf, uint32_t cap, uint32_t *out_ip_be) {
    if (!udp_h) return 0;
    SOCKET s = (SOCKET)(uintptr_t)(udp_h - 1ULL);
    struct sockaddr_in src;
    int slen = sizeof(src);
    int n = recvfrom(s, (char *)buf, (int)cap, 0, (struct sockaddr *)&src, &slen);
    if (n <= 0) return 0;
    if (out_ip_be) *out_ip_be = (uint32_t)src.sin_addr.s_addr;
    return (int32_t)n;
}

size_t bm_get_hostname(uint8_t *out, size_t cap) {
    if (!bm_net_init()) return 0;
    char buf[128];
    if (gethostname(buf, sizeof(buf) - 1) != 0) {
        const char *fb = "WINDOWS-NODE";
        size_t fl = strlen(fb);
        if (fl > cap) fl = cap;
        memcpy(out, fb, fl);
        return fl;
    }
    buf[127] = '\0';
    size_t l = strlen(buf);
    if (l > cap) l = cap;
    memcpy(out, buf, l);
    return l;
}

size_t bm_get_cwd(uint8_t *out, size_t cap) {
    wchar_t wbuf[1024];
    DWORD n = GetCurrentDirectoryW(1024, wbuf);
    if (n == 0) return 0;
    return wide_to_utf8(wbuf, out, cap);
}
