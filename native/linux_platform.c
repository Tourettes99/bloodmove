// BloodMove Linux platform shim (X11 + XDND + POSIX + /sys/block HW probe +
// O_DIRECT / posix_fallocate / copy_file_range / sendfile + UDP LAN discovery).
// Implements the exact same C ABI declared in native/bm_platform.h.

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "bm_platform.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysinfo.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <X11/keysym.h>
#include <X11/cursorfont.h>

static uint32_t g_last_fs_err = 0;

uint32_t bm_platform_id(void) {
    return 1; // Linux
}

// ---------------------------------------------------------------------------
// Path helper
// ---------------------------------------------------------------------------

static void copy_path(const uint8_t *src, size_t len, char *dst, size_t cap) {
    if (!dst || cap == 0) return;
    if (!src || len == 0) {
        dst[0] = '\0';
        return;
    }
    size_t n = len < cap - 1 ? len : cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
    for (size_t i = 0; i < n; i++) {
        if (dst[i] == '\\') dst[i] = '/';
    }
    while (n > 1 && dst[n - 1] == '/') {
        dst[--n] = '\0';
    }
}

static size_t copy_out_str(const char *src, uint8_t *dst, size_t cap) {
    if (!src || !dst || cap == 0) return 0;
    size_t n = strlen(src);
    if (n > cap) n = cap;
    memcpy(dst, src, n);
    return n;
}

uint32_t bm_fs_last_error(void) {
    return g_last_fs_err;
}

// ---------------------------------------------------------------------------
// Timing / System
// ---------------------------------------------------------------------------

uint64_t bm_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

void bm_sleep_ms(uint32_t ms) {
    struct timespec req;
    req.tv_sec = (time_t)(ms / 1000U);
    req.tv_nsec = (long)(ms % 1000U) * 1000000L;
    nanosleep(&req, NULL);
}

uint32_t bm_cpu_count(void) {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (uint32_t)n : 1U;
}

uint64_t bm_total_ram_bytes(void) {
    struct sysinfo si;
    if (sysinfo(&si) == 0) {
        return (uint64_t)si.totalram * (uint64_t)si.mem_unit;
    }
    return 8ULL * 1024ULL * 1024ULL * 1024ULL;
}

size_t bm_get_hostname(uint8_t *out, size_t cap) {
    char buf[128];
    if (gethostname(buf, sizeof(buf) - 1) != 0) {
        strcpy(buf, "LINUX-NODE");
    }
    buf[127] = '\0';
    return copy_out_str(buf, out, cap);
}

size_t bm_get_cwd(uint8_t *out, size_t cap) {
    char buf[1024];
    if (!getcwd(buf, sizeof(buf))) return 0;
    return copy_out_str(buf, out, cap);
}

// ---------------------------------------------------------------------------
// X11 Windowing + Event Queue + XDND Drop
// ---------------------------------------------------------------------------

#define BM_MAX_EVENTS 256
#define BM_MAX_DROPS  64

static Display *g_dpy = NULL;
static int g_screen = 0;
static Window g_win = 0;
static GC g_gc = 0;
static XImage *g_ximg = NULL;
static Atom g_wm_delete = None;
static Atom g_xdnd_aware = None;
static Cursor g_cur_arrow = 0;
static Cursor g_cur_hand = 0;
static int g_cursor_hand = 0;
static int g_win_w = 1280;
static int g_win_h = 760;
static int g_should_close = 0;
static BmEvent g_events[BM_MAX_EVENTS];
static int g_ev_head = 0;
static int g_ev_tail = 0;
static char g_drops[BM_MAX_DROPS][1024];
static int g_drop_count = 0;
static uint32_t *g_scale_buf = NULL;
static size_t g_scale_cap = 0;

static void push_event(BmEvent ev) {
    int next = (g_ev_head + 1) % BM_MAX_EVENTS;
    if (next == g_ev_tail) {
        g_ev_tail = (g_ev_tail + 1) % BM_MAX_EVENTS;
    }
    g_events[g_ev_head] = ev;
    g_ev_head = next;
}

static int32_t map_keysym_to_vk(KeySym ks) {
    if (ks >= '0' && ks <= '9') return (int32_t)ks;
    if (ks >= 'a' && ks <= 'z') return (int32_t)(ks - 'a' + 'A');
    if (ks >= 'A' && ks <= 'Z') return (int32_t)ks;
    if (ks == XK_Return || ks == XK_KP_Enter) return 13;
    if (ks == XK_Escape) return 27;
    if (ks == XK_space) return 32;
    return 0;
}

int32_t bm_win_open(const uint8_t *title_utf8, size_t title_len, int32_t w, int32_t h) {
    g_dpy = XOpenDisplay(NULL);
    if (!g_dpy) return 0;

    g_screen = DefaultScreen(g_dpy);
    Window root = RootWindow(g_dpy, g_screen);
    g_win_w = w;
    g_win_h = h;
    g_should_close = 0;

    g_win = XCreateSimpleWindow(
        g_dpy, root, 0, 0, (unsigned int)w, (unsigned int)h, 0,
        BlackPixel(g_dpy, g_screen), BlackPixel(g_dpy, g_screen)
    );
    if (!g_win) {
        XCloseDisplay(g_dpy);
        g_dpy = NULL;
        return 0;
    }

    char title[256];
    size_t tl = title_len < 255 ? title_len : 255;
    if (title_utf8 && tl > 0) memcpy(title, title_utf8, tl);
    title[tl] = '\0';
    XStoreName(g_dpy, g_win, title);

    g_wm_delete = XInternAtom(g_dpy, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(g_dpy, g_win, &g_wm_delete, 1);

    // Advertise basic XDND awareness
    g_xdnd_aware = XInternAtom(g_dpy, "XdndAware", False);
    Atom xdnd_ver = 5;
    XChangeProperty(g_dpy, g_win, g_xdnd_aware, XA_ATOM, 32, PropModeReplace, (unsigned char *)&xdnd_ver, 1);

    XSelectInput(g_dpy, g_win,
        ExposureMask | KeyPressMask | ButtonPressMask | ButtonReleaseMask |
        PointerMotionMask | StructureNotifyMask
    );

    g_cur_arrow = XCreateFontCursor(g_dpy, XC_left_ptr);
    g_cur_hand = XCreateFontCursor(g_dpy, XC_hand2);
    XDefineCursor(g_dpy, g_win, g_cur_arrow);

    g_gc = XCreateGC(g_dpy, g_win, 0, NULL);
    XMapRaised(g_dpy, g_win);
    XFlush(g_dpy);
    return 1;
}

void bm_win_close(void) {
    if (g_ximg) {
        g_ximg->data = NULL;
        XDestroyImage(g_ximg);
        g_ximg = NULL;
    }
    if (g_scale_buf) {
        free(g_scale_buf);
        g_scale_buf = NULL;
        g_scale_cap = 0;
    }
    if (g_dpy) {
        if (g_cur_arrow) XFreeCursor(g_dpy, g_cur_arrow);
        if (g_cur_hand) XFreeCursor(g_dpy, g_cur_hand);
        if (g_gc) XFreeGC(g_dpy, g_gc);
        if (g_win) XDestroyWindow(g_dpy, g_win);
        XCloseDisplay(g_dpy);
        g_dpy = NULL;
        g_win = 0;
        g_gc = 0;
    }
}

void bm_win_set_cursor_hand(int32_t is_hand) {
    if (!g_dpy || !g_win) return;
    int want = is_hand ? 1 : 0;
    if (want != g_cursor_hand) {
        g_cursor_hand = want;
        XDefineCursor(g_dpy, g_win, want ? g_cur_hand : g_cur_arrow);
        XFlush(g_dpy);
    }
}

void bm_win_flush_events(void) {
    if (g_dpy) {
        XEvent xev;
        while (XPending(g_dpy) > 0) {
            XNextEvent(g_dpy, &xev);
        }
    }
    g_ev_head = 0;
    g_ev_tail = 0;
}

int32_t bm_win_poll(BmEvent *out, int32_t max_count) {
    if (g_dpy) {
        while (XPending(g_dpy) > 0) {
            XEvent xev;
            XNextEvent(g_dpy, &xev);
            BmEvent ev;
            memset(&ev, 0, sizeof(ev));
            switch (xev.type) {
            case ClientMessage:
                if ((Atom)xev.xclient.data.l[0] == g_wm_delete) {
                    g_should_close = 1;
                    ev.kind = 8;
                    push_event(ev);
                }
                break;
            case ConfigureNotify:
                if (xev.xconfigure.width > 0 && xev.xconfigure.height > 0) {
                    g_win_w = xev.xconfigure.width;
                    g_win_h = xev.xconfigure.height;
                    ev.kind = 7;
                    ev.x = g_win_w;
                    ev.y = g_win_h;
                    ev.a = g_win_w;
                    ev.b = g_win_h;
                    push_event(ev);
                }
                break;
            case MotionNotify:
                ev.kind = 1;
                ev.x = xev.xmotion.x;
                ev.y = xev.xmotion.y;
                push_event(ev);
                break;
            case ButtonPress:
                if (xev.xbutton.button == Button1 || xev.xbutton.button == Button3) {
                    ev.kind = 2;
                    ev.x = xev.xbutton.x;
                    ev.y = xev.xbutton.y;
                    ev.a = (xev.xbutton.button == Button1) ? 1 : 2;
                    push_event(ev);
                } else if (xev.xbutton.button == Button4 || xev.xbutton.button == Button5) {
                    ev.kind = 4;
                    ev.x = xev.xbutton.x;
                    ev.y = xev.xbutton.y;
                    ev.a = (xev.xbutton.button == Button4) ? 120 : -120;
                    push_event(ev);
                }
                break;
            case ButtonRelease:
                if (xev.xbutton.button == Button1 || xev.xbutton.button == Button3) {
                    ev.kind = 3;
                    ev.x = xev.xbutton.x;
                    ev.y = xev.xbutton.y;
                    ev.a = (xev.xbutton.button == Button1) ? 1 : 2;
                    push_event(ev);
                }
                break;
            case KeyPress: {
                KeySym ks = XLookupKeysym(&xev.xkey, 0);
                int32_t vk = map_keysym_to_vk(ks);
                if (vk != 0) {
                    ev.kind = 5;
                    ev.a = vk;
                    push_event(ev);
                }
                break;
            }
            default:
                break;
            }
        }
    }
    int32_t n = 0;
    while (n < max_count && g_ev_tail != g_ev_head) {
        out[n++] = g_events[g_ev_tail];
        g_ev_tail = (g_ev_tail + 1) % BM_MAX_EVENTS;
    }
    return n;
}

void bm_win_present(const uint32_t *pixels_bgra, int32_t w, int32_t h) {
    if (!g_dpy || !g_win || !g_gc || !pixels_bgra || w <= 0 || h <= 0) return;

    int dw = g_win_w > 0 ? g_win_w : w;
    int dh = g_win_h > 0 ? g_win_h : h;
    const uint32_t *src_ptr = pixels_bgra;

    if (dw != w || dh != h) {
        size_t need = (size_t)dw * (size_t)dh;
        if (need > g_scale_cap) {
            uint32_t *nb = (uint32_t *)realloc(g_scale_buf, need * 4);
            if (!nb) return;
            g_scale_buf = nb;
            g_scale_cap = need;
        }
        for (int y = 0; y < dh; y++) {
            int sy = (y * h) / dh;
            const uint32_t *srow = pixels_bgra + (size_t)sy * (size_t)w;
            uint32_t *drow = g_scale_buf + (size_t)y * (size_t)dw;
            for (int x = 0; x < dw; x++) {
                drow[x] = srow[(x * w) / dw];
            }
        }
        src_ptr = g_scale_buf;
    }

    if (!g_ximg || g_ximg->width != dw || g_ximg->height != dh) {
        if (g_ximg) {
            g_ximg->data = NULL;
            XDestroyImage(g_ximg);
        }
        Visual *vis = DefaultVisual(g_dpy, g_screen);
        int depth = DefaultDepth(g_dpy, g_screen);
        g_ximg = XCreateImage(g_dpy, vis, (unsigned int)depth, ZPixmap, 0,
                              (char *)src_ptr, (unsigned int)dw, (unsigned int)dh, 32, dw * 4);
        if (!g_ximg) return;
    } else {
        g_ximg->data = (char *)src_ptr;
    }

    XPutImage(g_dpy, g_win, g_gc, g_ximg, 0, 0, 0, 0, (unsigned int)dw, (unsigned int)dh);
    XFlush(g_dpy);
}

int32_t bm_win_width(void) { return g_win_w; }
int32_t bm_win_height(void) { return g_win_h; }
int32_t bm_win_should_close(void) { return g_should_close; }

size_t bm_win_get_drop(int32_t index, uint8_t *out, size_t cap) {
    if (index < 0 || index >= g_drop_count) return 0;
    return copy_out_str(g_drops[index], out, cap);
}

// ---------------------------------------------------------------------------
// Native Dialogs (zenity / kdialog) & Clipboard (xclip / wl-paste)
// ---------------------------------------------------------------------------

static size_t run_picker_cmd(const char *cmd, uint8_t *out, size_t cap) {
    FILE *fp = popen(cmd, "r");
    if (!fp) return 0;
    char buf[1024];
    buf[0] = '\0';
    if (fgets(buf, sizeof(buf), fp)) {
        size_t l = strlen(buf);
        while (l > 0 && (buf[l - 1] == '\n' || buf[l - 1] == '\r')) buf[--l] = '\0';
    }
    int rc = pclose(fp);
    bm_win_flush_events();
    if (rc != 0 || buf[0] == '\0') return 0;
    return copy_out_str(buf, out, cap);
}

size_t bm_pick_file(uint8_t *out, size_t cap) {
    size_t n = run_picker_cmd("zenity --file-selection --title='Select File for BloodMove' 2>/dev/null", out, cap);
    if (n > 0) return n;
    return run_picker_cmd("kdialog --getopenfilename . 2>/dev/null", out, cap);
}

size_t bm_pick_folder(uint8_t *out, size_t cap) {
    size_t n = run_picker_cmd("zenity --file-selection --directory --title='Select Folder for BloodMove' 2>/dev/null", out, cap);
    if (n > 0) return n;
    return run_picker_cmd("kdialog --getexistingdirectory . 2>/dev/null", out, cap);
}

size_t bm_get_clipboard(uint8_t *out, size_t cap) {
    size_t n = run_picker_cmd("wl-paste -n 2>/dev/null", out, cap);
    if (n > 0) return n;
    n = run_picker_cmd("xclip -o -selection clipboard 2>/dev/null", out, cap);
    if (n > 0) return n;
    return run_picker_cmd("xsel -ob 2>/dev/null", out, cap);
}

// ---------------------------------------------------------------------------
// Font Atlas: X11 Core Font Pixmap Rasterizer + crisp 5x7 headless fallback
// ---------------------------------------------------------------------------

static const uint8_t BM_FONT_5X7[95][5] = {
    {0x00,0x00,0x00,0x00,0x00},{0x00,0x00,0x5f,0x00,0x00},{0x00,0x07,0x00,0x07,0x00},{0x14,0x7f,0x14,0x7f,0x14},
    {0x24,0x2a,0x7f,0x2a,0x12},{0x23,0x13,0x08,0x64,0x62},{0x36,0x49,0x55,0x22,0x50},{0x00,0x05,0x03,0x00,0x00},
    {0x00,0x1c,0x22,0x41,0x00},{0x00,0x41,0x22,0x1c,0x00},{0x14,0x08,0x3e,0x08,0x14},{0x08,0x08,0x3e,0x08,0x08},
    {0x00,0x50,0x30,0x00,0x00},{0x08,0x08,0x08,0x08,0x08},{0x00,0x60,0x60,0x00,0x00},{0x20,0x10,0x08,0x04,0x02},
    {0x3e,0x51,0x49,0x45,0x3e},{0x00,0x42,0x7f,0x40,0x00},{0x42,0x61,0x51,0x49,0x46},{0x21,0x41,0x45,0x4b,0x31},
    {0x18,0x14,0x12,0x7f,0x10},{0x27,0x45,0x45,0x45,0x39},{0x3c,0x4a,0x49,0x49,0x30},{0x01,0x71,0x09,0x05,0x03},
    {0x36,0x49,0x49,0x49,0x36},{0x06,0x49,0x49,0x29,0x1e},{0x00,0x36,0x36,0x00,0x00},{0x00,0x56,0x36,0x00,0x00},
    {0x08,0x14,0x22,0x41,0x00},{0x14,0x14,0x14,0x14,0x14},{0x00,0x41,0x22,0x14,0x08},{0x02,0x01,0x51,0x09,0x06},
    {0x32,0x49,0x79,0x41,0x3e},{0x7e,0x11,0x11,0x11,0x7e},{0x7f,0x49,0x49,0x49,0x36},{0x3e,0x41,0x41,0x41,0x22},
    {0x7f,0x41,0x41,0x22,0x1c},{0x7f,0x49,0x49,0x49,0x41},{0x7f,0x09,0x09,0x09,0x01},{0x3e,0x41,0x49,0x49,0x7a},
    {0x7f,0x08,0x08,0x08,0x7f},{0x00,0x41,0x7f,0x41,0x00},{0x20,0x40,0x41,0x3f,0x01},{0x7f,0x08,0x14,0x22,0x41},
    {0x7f,0x40,0x40,0x40,0x40},{0x7f,0x02,0x0c,0x02,0x7f},{0x7f,0x04,0x08,0x10,0x7f},{0x3e,0x41,0x41,0x41,0x3e},
    {0x7f,0x09,0x09,0x09,0x06},{0x3e,0x41,0x51,0x21,0x5e},{0x7f,0x09,0x19,0x29,0x46},{0x46,0x49,0x49,0x49,0x31},
    {0x01,0x01,0x7f,0x01,0x01},{0x3f,0x40,0x40,0x40,0x3f},{0x1f,0x20,0x40,0x20,0x1f},{0x3f,0x40,0x38,0x40,0x3f},
    {0x63,0x14,0x08,0x14,0x63},{0x07,0x08,0x70,0x08,0x07},{0x61,0x51,0x49,0x45,0x43},{0x00,0x7f,0x41,0x41,0x00},
    {0x02,0x04,0x08,0x10,0x20},{0x00,0x41,0x41,0x7f,0x00},{0x04,0x02,0x01,0x02,0x04},{0x40,0x40,0x40,0x40,0x40},
    {0x00,0x01,0x02,0x04,0x00},{0x20,0x54,0x54,0x54,0x78},{0x7f,0x48,0x44,0x44,0x38},{0x38,0x44,0x44,0x44,0x20},
    {0x38,0x44,0x44,0x48,0x7f},{0x38,0x54,0x54,0x54,0x18},{0x08,0x7e,0x09,0x01,0x02},{0x0c,0x52,0x52,0x52,0x3e},
    {0x7f,0x08,0x04,0x04,0x78},{0x00,0x44,0x7d,0x40,0x00},{0x20,0x40,0x44,0x3d,0x00},{0x7f,0x10,0x28,0x44,0x00},
    {0x00,0x41,0x7f,0x40,0x00},{0x7c,0x04,0x18,0x04,0x78},{0x7c,0x08,0x04,0x04,0x78},{0x38,0x44,0x44,0x44,0x38},
    {0x7c,0x14,0x14,0x14,0x08},{0x08,0x14,0x14,0x18,0x7c},{0x7c,0x08,0x04,0x04,0x08},{0x48,0x54,0x54,0x54,0x20},
    {0x04,0x3f,0x44,0x40,0x20},{0x3c,0x40,0x40,0x20,0x7c},{0x1c,0x20,0x40,0x20,0x1c},{0x3c,0x40,0x30,0x40,0x3c},
    {0x44,0x28,0x10,0x28,0x44},{0x0c,0x50,0x50,0x50,0x3c},{0x44,0x64,0x54,0x4c,0x44},{0x00,0x08,0x36,0x41,0x00},
    {0x00,0x00,0x7f,0x00,0x00},{0x00,0x41,0x36,0x08,0x00},{0x10,0x08,0x08,0x10,0x08}
};

int32_t bm_build_font_atlas(
    const uint8_t *face_utf8, size_t face_len,
    int32_t px_size, int32_t bold,
    uint8_t *out_alpha, int32_t atlas_w, int32_t atlas_h,
    int32_t *out_metrics, int32_t *out_line_h
) {
    (void)face_utf8; (void)face_len;
    memset(out_alpha, 0, (size_t)atlas_w * (size_t)atlas_h);

    // If an X11 display is open, try rendering real X11 system font cleanly
    if (g_dpy && g_win) {
        const char *pattern = bold
            ? (px_size >= 18 ? "-*-helvetica-bold-r-*-*-18-*-*-*-*-*-*-*" : "-*-helvetica-bold-r-*-*-14-*-*-*-*-*-*-*")
            : (px_size <= 12 ? "-*-helvetica-medium-r-*-*-12-*-*-*-*-*-*-*" : "-*-helvetica-medium-r-*-*-14-*-*-*-*-*-*-*");
        XFontStruct *fs = XLoadQueryFont(g_dpy, pattern);
        if (!fs) fs = XLoadQueryFont(g_dpy, "fixed");
        if (fs) {
            int lh = fs->ascent + fs->descent;
            if (lh < 8) lh = 12;
            if (out_line_h) *out_line_h = lh;
            Pixmap pm = XCreatePixmap(g_dpy, g_win, (unsigned int)atlas_w, (unsigned int)atlas_h,
                                      (unsigned int)DefaultDepth(g_dpy, g_screen));
            GC gc = XCreateGC(g_dpy, pm, 0, NULL);
            XSetForeground(g_dpy, gc, BlackPixel(g_dpy, g_screen));
            XFillRectangle(g_dpy, pm, gc, 0, 0, (unsigned int)atlas_w, (unsigned int)atlas_h);
            XSetForeground(g_dpy, gc, WhitePixel(g_dpy, g_screen));
            XSetFont(g_dpy, gc, fs->fid);

            int pen_x = 2, pen_y = 2;
            int row_h = lh + 4;
            for (int ch = 32; ch <= 126; ch++) {
                char c = (char)ch;
                int gw = XTextWidth(fs, &c, 1);
                if (gw < 1) gw = 1;
                if (pen_x + gw + 4 >= atlas_w) {
                    pen_x = 2;
                    pen_y += row_h;
                }
                if (pen_y + lh + 2 >= atlas_h) break;
                XDrawString(g_dpy, pm, gc, pen_x, pen_y + fs->ascent, &c, 1);
                int idx = (ch - 32) * 6;
                out_metrics[idx + 0] = pen_x;
                out_metrics[idx + 1] = pen_y;
                out_metrics[idx + 2] = gw;
                out_metrics[idx + 3] = lh;
                out_metrics[idx + 4] = gw;
                out_metrics[idx + 5] = 0;
                pen_x += gw + 4;
            }
            XImage *img = XGetImage(g_dpy, pm, 0, 0, (unsigned int)atlas_w, (unsigned int)atlas_h, AllPlanes, ZPixmap);
            if (img) {
                for (int y = 0; y < atlas_h; y++) {
                    for (int x = 0; x < atlas_w; x++) {
                        unsigned long p = XGetPixel(img, x, y);
                        uint32_t r = (uint32_t)((p >> 16) & 0xFF);
                        uint32_t g = (uint32_t)((p >> 8) & 0xFF);
                        uint32_t b = (uint32_t)(p & 0xFF);
                        out_alpha[(size_t)y * (size_t)atlas_w + (size_t)x] = (uint8_t)((r + g + b) / 3U);
                    }
                }
                XDestroyImage(img);
            }
            XFreeGC(g_dpy, gc);
            XFreePixmap(g_dpy, pm);
            XFreeFont(g_dpy, fs);
            return 1;
        }
    }

    // Headless / fallback crisp scaled 5x7 font atlas
    int scale = px_size >= 18 ? 2 : 1;
    int gw = 5 * scale + (bold ? 1 : 0);
    int gh = 7 * scale + 2;
    if (out_line_h) *out_line_h = gh + 2;
    int pen_x = 2, pen_y = 2;
    for (int ch = 32; ch <= 126; ch++) {
        if (pen_x + gw + 4 >= atlas_w) {
            pen_x = 2;
            pen_y += gh + 4;
        }
        if (pen_y + gh + 2 >= atlas_h) break;
        const uint8_t *cols = BM_FONT_5X7[ch - 32];
        for (int cx = 0; cx < 5; cx++) {
            for (int cy = 0; cy < 7; cy++) {
                if ((cols[cx] >> cy) & 1) {
                    for (int sy = 0; sy < scale; sy++) {
                        for (int sx = 0; sx < scale + (bold ? 1 : 0); sx++) {
                            out_alpha[(size_t)(pen_y + cy * scale + sy) * (size_t)atlas_w + (size_t)(pen_x + cx * scale + sx)] = 255;
                        }
                    }
                }
            }
        }
        int idx = (ch - 32) * 6;
        out_metrics[idx + 0] = pen_x;
        out_metrics[idx + 1] = pen_y;
        out_metrics[idx + 2] = gw;
        out_metrics[idx + 3] = gh;
        out_metrics[idx + 4] = gw + scale;
        out_metrics[idx + 5] = 0;
        pen_x += gw + 4;
    }
    return 1;
}

// ---------------------------------------------------------------------------
// Linux Hardware Probe via /sys/block + /proc/mounts + statvfs
// ---------------------------------------------------------------------------

static int read_sysfs_str(const char *path, char *out, size_t cap) {
    FILE *fp = fopen(path, "r");
    if (!fp) return 0;
    out[0] = '\0';
    if (!fgets(out, (int)cap, fp)) { fclose(fp); return 0; }
    fclose(fp);
    size_t l = strlen(out);
    while (l > 0 && (out[l - 1] == '\n' || out[l - 1] == '\r' || out[l - 1] == ' ')) out[--l] = '\0';
    return 1;
}

static void strip_partition_suffix(const char *dev_name, char *base, size_t cap) {
    strncpy(base, dev_name, cap - 1);
    base[cap - 1] = '\0';
    size_t l = strlen(base);
    if (strncmp(base, "nvme", 4) == 0 || strncmp(base, "mmcblk", 6) == 0) {
        char *p = strrchr(base, 'p');
        if (p && isdigit((unsigned char)p[1])) *p = '\0';
    } else {
        while (l > 0 && isdigit((unsigned char)base[l - 1])) base[--l] = '\0';
    }
}

int32_t bm_hw_probe(const uint8_t *path_utf8, size_t path_len, BmHwInfo *out, uint8_t *out_model, size_t model_cap, size_t *out_model_len) {
    memset(out, 0, sizeof(*out));
    out->logical_sector = 512;
    out->physical_sector = 4096;
    out->disk_number = 0xFFFFFFFFu;
    out->seek_penalty = 2;
    if (out_model_len) *out_model_len = 0;

    char path[1024];
    copy_path(path_utf8, path_len, path, sizeof(path));
    if (path[0] == '\0') strcpy(path, "/");

    struct statvfs vfs;
    if (statvfs(path, &vfs) == 0) {
        out->total_bytes = (uint64_t)vfs.f_blocks * (uint64_t)vfs.f_frsize;
        out->free_bytes = (uint64_t)vfs.f_bavail * (uint64_t)vfs.f_frsize;
        out->flags |= 1;
    }

    // Find best matching mount point in /proc/mounts
    char best_dev[256] = "";
    char best_fs[64] = "";
    size_t best_len = 0;
    FILE *mf = fopen("/proc/mounts", "r");
    if (mf) {
        char line[1024];
        while (fgets(line, sizeof(line), mf)) {
            char dev[256], mnt[512], fst[64];
            if (sscanf(line, "%255s %511s %63s", dev, mnt, fst) == 3) {
                size_t ml = strlen(mnt);
                if (strncmp(path, mnt, ml) == 0 && (ml == 1 || path[ml] == '/' || path[ml] == '\0')) {
                    if (ml > best_len) {
                        best_len = ml;
                        strncpy(best_dev, dev, sizeof(best_dev) - 1);
                        strncpy(best_fs, fst, sizeof(best_fs) - 1);
                    }
                }
            }
        }
        fclose(mf);
    }

    if (strcmp(best_fs, "tmpfs") == 0 || strcmp(best_fs, "ramfs") == 0) {
        out->drive_kind = 6; // RAM disk
        out->seek_penalty = 0;
    } else if (strcmp(best_fs, "nfs") == 0 || strcmp(best_fs, "nfs4") == 0 || strcmp(best_fs, "cifs") == 0) {
        out->drive_kind = 5; // Network share
    } else if (strncmp(best_dev, "/dev/", 5) == 0) {
        char base[128];
        strip_partition_suffix(best_dev + 5, base, sizeof(base));
        char sp[256], val[256];

        snprintf(sp, sizeof(sp), "/sys/block/%s/queue/rotational", base);
        if (read_sysfs_str(sp, val, sizeof(val))) {
            out->seek_penalty = (val[0] == '0') ? 0u : 1u;
            out->flags |= 2;
        }
        snprintf(sp, sizeof(sp), "/sys/block/%s/queue/logical_block_size", base);
        if (read_sysfs_str(sp, val, sizeof(val))) {
            uint32_t v = (uint32_t)atoi(val);
            if (v >= 512) out->logical_sector = v;
        }
        snprintf(sp, sizeof(sp), "/sys/block/%s/queue/physical_block_size", base);
        if (read_sysfs_str(sp, val, sizeof(val))) {
            uint32_t v = (uint32_t)atoi(val);
            if (v >= 512) out->physical_sector = v;
            out->flags |= 4;
        }
        snprintf(sp, sizeof(sp), "/sys/block/%s/removable", base);
        if (read_sysfs_str(sp, val, sizeof(val)) && val[0] == '1') {
            out->removable = 1;
        }
        snprintf(sp, sizeof(sp), "/sys/block/%s/device/model", base);
        if (read_sysfs_str(sp, val, sizeof(val)) && out_model && model_cap > 0) {
            size_t ml = strlen(val);
            if (ml > model_cap) ml = model_cap;
            memcpy(out_model, val, ml);
            if (out_model_len) *out_model_len = ml;
        }
        // Hash base device name for stable same-disk index
        uint32_t h = 2166136261u;
        for (const char *p = base; *p; p++) h = (h ^ (uint8_t)*p) * 16777619u;
        out->disk_number = h;

        if (strncmp(base, "nvme", 4) == 0) {
            out->drive_kind = 1;
            out->bus_type = 17; // NVMe
            out->seek_penalty = 0;
        } else if (out->removable) {
            out->drive_kind = 4;
            out->bus_type = 7; // USB
        } else if (out->seek_penalty == 0) {
            out->drive_kind = 2;
            out->bus_type = 11; // SATA SSD
        } else if (out->seek_penalty == 1) {
            out->drive_kind = 3;
            out->bus_type = 11; // HDD
        } else {
            out->drive_kind = 2;
        }
    } else {
        out->drive_kind = 2;
    }

    if (out_model_len && *out_model_len == 0 && out_model && model_cap > 0) {
        const char *fb =
            out->drive_kind == 1 ? "Linux NVMe SSD" :
            out->drive_kind == 2 ? "Linux Solid State Drive" :
            out->drive_kind == 3 ? "Linux Hard Disk (HDD)" :
            out->drive_kind == 4 ? "USB Removable Storage" :
            out->drive_kind == 5 ? "Network Filesystem" :
            out->drive_kind == 6 ? "tmpfs / RAM Disk" : "Linux Storage Volume";
        size_t fl = strlen(fb);
        if (fl > model_cap) fl = model_cap;
        memcpy(out_model, fb, fl);
        *out_model_len = fl;
    }
    return 1;
}

// ---------------------------------------------------------------------------
// High-Speed Linux File I/O (O_DIRECT / posix_fallocate / copy_file_range)
// ---------------------------------------------------------------------------

uint64_t bm_fs_open(const uint8_t *path_utf8, size_t path_len, uint32_t flags, uint64_t prealloc_bytes) {
    char path[1024];
    copy_path(path_utf8, path_len, path, sizeof(path));
    int of = (flags & 1u) ? (O_RDWR | O_CREAT | O_TRUNC) : O_RDONLY;
#ifdef O_DIRECT
    if (flags & 2u) of |= O_DIRECT;
#endif
    if (flags & 4u) of |= O_SYNC;
    int fd = open(path, of, 0644);
#ifdef O_DIRECT
    if (fd < 0 && (flags & 2u)) {
        of &= ~O_DIRECT;
        fd = open(path, of, 0644);
    }
#endif
    if (fd < 0) {
        g_last_fs_err = (uint32_t)errno;
        return 0;
    }
    if (flags & 8u) {
        posix_fadvise(fd, 0, 0, POSIX_FADV_SEQUENTIAL);
    }
    if ((flags & 1u) && prealloc_bytes > 0) {
        (void)posix_fallocate(fd, 0, (off_t)prealloc_bytes);
    }
    return (uint64_t)(fd + 1);
}

uint64_t bm_fs_open_rw_existing(const uint8_t *path_utf8, size_t path_len) {
    char path[1024];
    copy_path(path_utf8, path_len, path, sizeof(path));
    int fd = open(path, O_RDWR);
    if (fd < 0) { g_last_fs_err = (uint32_t)errno; return 0; }
    return (uint64_t)(fd + 1);
}

int32_t bm_fs_set_eof(uint64_t handle, uint64_t size_bytes) {
    if (!handle) return 0;
    return ftruncate((int)(handle - 1), (off_t)size_bytes) == 0 ? 1 : 0;
}

void bm_fs_close(uint64_t handle) {
    if (handle) close((int)(handle - 1));
}

int64_t bm_fs_read_raw(uint64_t handle, uint8_t *buf, uint32_t len) {
    if (!handle || !buf || len == 0) return 0;
    ssize_t n = read((int)(handle - 1), buf, (size_t)len);
    if (n < 0) { g_last_fs_err = (uint32_t)errno; return -1; }
    return (int64_t)n;
}

int64_t bm_fs_write_raw(uint64_t handle, const uint8_t *buf, uint32_t len) {
    if (!handle || !buf || len == 0) return 0;
    size_t written = 0;
    while (written < len) {
        ssize_t n = write((int)(handle - 1), buf + written, (size_t)(len - written));
        if (n <= 0) { g_last_fs_err = (uint32_t)errno; return -1; }
        written += (size_t)n;
    }
    return (int64_t)written;
}

int32_t bm_fs_flush(uint64_t handle) {
    if (!handle) return 0;
    return fsync((int)(handle - 1)) == 0 ? 1 : 0;
}

int32_t bm_fs_seek(uint64_t handle, uint64_t offset) {
    if (!handle) return 0;
    return lseek((int)(handle - 1), (off_t)offset, SEEK_SET) >= 0 ? 1 : 0;
}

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
    (void)queue_depth;
    if (out_bytes) *out_bytes = 0;
    if (out_hash) *out_hash = 0;

    char src[1024], dst[1024];
    copy_path(src_utf8, src_len, src, sizeof(src));
    copy_path(dst_utf8, dst_len, dst, sizeof(dst));

    struct stat st;
    if (stat(src, &st) != 0) { g_last_fs_err = (uint32_t)errno; return -1; }
    uint64_t file_size = (uint64_t)st.st_size;

    if (file_size == 0) {
        int fd0 = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd0 < 0) { g_last_fs_err = (uint32_t)errno; return -2; }
        close(fd0);
        if (out_hash) *out_hash = 14695981039346656037ULL;
        if (mode_flags & 16u) unlink(src);
        return 0;
    }

    int compute_hash = (mode_flags & 32u) ? 1 : 0;
    int use_direct = ((mode_flags & 1u) && file_size >= (uint64_t)sector_align * 16ULL) ? 1 : 0;

    if (sector_align < 512) sector_align = 4096;
    if (chunk_bytes < sector_align) chunk_bytes = sector_align;
    chunk_bytes = (chunk_bytes + sector_align - 1) & ~(sector_align - 1);

    int sf_flags = O_RDONLY;
    int df_flags = O_RDWR | O_CREAT | O_TRUNC;
#ifdef O_DIRECT
    if (use_direct) { sf_flags |= O_DIRECT; df_flags |= O_DIRECT; }
#endif
    if (mode_flags & 2u) df_flags |= O_SYNC;

    int hs = open(src, sf_flags);
    if (hs < 0 && use_direct) {
        use_direct = 0;
#ifdef O_DIRECT
        sf_flags &= ~O_DIRECT;
        df_flags &= ~O_DIRECT;
#endif
        hs = open(src, sf_flags);
    }
    if (hs < 0) { g_last_fs_err = (uint32_t)errno; return -1; }

    int hd = open(dst, df_flags, 0644);
    if (hd < 0 && use_direct) {
        use_direct = 0;
#ifdef O_DIRECT
        df_flags &= ~O_DIRECT;
#endif
        hd = open(dst, df_flags, 0644);
    }
    if (hd < 0) { g_last_fs_err = (uint32_t)errno; close(hs); return -2; }

    if (mode_flags & 4u) {
        posix_fadvise(hs, 0, 0, POSIX_FADV_SEQUENTIAL);
        posix_fadvise(hd, 0, 0, POSIX_FADV_SEQUENTIAL);
    }

    uint64_t alloc_size = use_direct ? ((file_size + sector_align - 1) & ~((uint64_t)sector_align - 1)) : file_size;
    (void)posix_fallocate(hd, 0, (off_t)alloc_size);

    uint64_t total_copied = 0;
    uint64_t hash = 14695981039346656037ULL;
    const uint64_t fnv_prime = 1099511628211ULL;
    int32_t err = 0;

    // Zero-copy kernel copy_file_range fast path when buffered & no hash requested
    if (!compute_hash && !use_direct) {
        while (total_copied < file_size) {
            size_t rem = (size_t)(file_size - total_copied);
            size_t step = rem > chunk_bytes ? chunk_bytes : rem;
            ssize_t n = copy_file_range(hs, NULL, hd, NULL, step, 0);
            if (n <= 0) break;
            total_copied += (uint64_t)n;
            if (progress_atomic) __atomic_fetch_add(progress_atomic, (uint64_t)n, __ATOMIC_RELAXED);
        }
    }

    if (total_copied < file_size) {
        uint8_t *buf = NULL;
        if (posix_memalign((void **)&buf, (size_t)sector_align, (size_t)chunk_bytes) != 0 || !buf) {
            close(hs); close(hd);
            return -3;
        }
        uint64_t offset = total_copied;
        if (offset > 0) {
            lseek(hs, (off_t)offset, SEEK_SET);
            lseek(hd, (off_t)offset, SEEK_SET);
        }
        while (offset < file_size) {
            uint64_t rem = file_size - offset;
            size_t to_read = rem > chunk_bytes ? chunk_bytes : (size_t)rem;
            if (use_direct) to_read = (to_read + sector_align - 1) & ~((size_t)sector_align - 1);
            ssize_t got = read(hs, buf, to_read);
            if (got <= 0) {
                if (got < 0) err = -4;
                break;
            }
            size_t valid = (uint64_t)got > rem ? (size_t)rem : (size_t)got;
            if (compute_hash) {
                for (size_t i = 0; i < valid; i++) {
                    hash ^= (uint64_t)buf[i];
                    hash *= fnv_prime;
                }
            }
            size_t to_write = use_direct ? ((valid + sector_align - 1) & ~((size_t)sector_align - 1)) : valid;
            size_t woff = 0;
            while (woff < to_write) {
                ssize_t w = write(hd, buf + woff, to_write - woff);
                if (w <= 0) { err = -5; break; }
                woff += (size_t)w;
            }
            if (err != 0) break;
            offset += valid;
            total_copied += valid;
            if (progress_atomic) __atomic_fetch_add(progress_atomic, (uint64_t)valid, __ATOMIC_RELAXED);
        }
        free(buf);
    }

    if (err == 0 && (mode_flags & 8u)) fsync(hd);
    if (err == 0 && use_direct && alloc_size != file_size) (void)ftruncate(hd, (off_t)file_size);
    close(hs);
    close(hd);

    if (err == 0) {
        if (out_bytes) *out_bytes = total_copied;
        if (out_hash) *out_hash = hash;
        if (mode_flags & 16u) {
            if (unlink(src) != 0) {
                chmod(src, 0644);
                unlink(src);
            }
        }
    } else {
        g_last_fs_err = (uint32_t)errno;
        unlink(dst);
    }
    return err;
}

int32_t bm_fs_move_fast(const uint8_t *src_utf8, size_t src_len, const uint8_t *dst_utf8, size_t dst_len) {
    char src[1024], dst[1024];
    copy_path(src_utf8, src_len, src, sizeof(src));
    copy_path(dst_utf8, dst_len, dst, sizeof(dst));
    if (rename(src, dst) == 0) { g_last_fs_err = 0; return 1; }
    g_last_fs_err = (uint32_t)errno;
    return 0;
}

int32_t bm_fs_delete(const uint8_t *path_utf8, size_t path_len) {
    char path[1024];
    copy_path(path_utf8, path_len, path, sizeof(path));
    if (unlink(path) == 0) return 1;
    chmod(path, 0644);
    if (unlink(path) == 0) return 1;
    g_last_fs_err = (uint32_t)errno;
    return 0;
}

int32_t bm_fs_rmdir(const uint8_t *path_utf8, size_t path_len) {
    char path[1024];
    copy_path(path_utf8, path_len, path, sizeof(path));
    if (rmdir(path) == 0) return 1;
    g_last_fs_err = (uint32_t)errno;
    return 0;
}

int32_t bm_fs_mkdir_all(const uint8_t *path_utf8, size_t path_len) {
    char path[1024];
    copy_path(path_utf8, path_len, path, sizeof(path));
    if (path[0] == '\0') return 0;
    size_t len = strlen(path);
    for (size_t i = 1; i < len; i++) {
        if (path[i] == '/') {
            path[i] = '\0';
            mkdir(path, 0755);
            path[i] = '/';
        }
    }
    if (mkdir(path, 0755) == 0 || errno == EEXIST) { g_last_fs_err = 0; return 1; }
    g_last_fs_err = (uint32_t)errno;
    return 0;
}

int32_t bm_fs_stat(const uint8_t *path_utf8, size_t path_len, BmDirEntry *out) {
    memset(out, 0, sizeof(*out));
    char path[1024];
    copy_path(path_utf8, path_len, path, sizeof(path));
    struct stat st;
    if (stat(path, &st) != 0) { g_last_fs_err = (uint32_t)errno; return 0; }
    g_last_fs_err = 0;
    out->size = (uint64_t)st.st_size;
    out->is_dir = S_ISDIR(st.st_mode) ? 1u : 0u;
    out->attrs = (uint32_t)st.st_mode;
    out->mtime_100ns = (uint64_t)st.st_mtime * 10000000ULL;
    return 1;
}

int32_t bm_fs_same_volume(const uint8_t *a_utf8, size_t a_len, const uint8_t *b_utf8, size_t b_len) {
    char a[1024], b[1024];
    copy_path(a_utf8, a_len, a, sizeof(a));
    copy_path(b_utf8, b_len, b, sizeof(b));
    struct stat sa, sb;
    if (stat(a, &sa) != 0) return 0;
    if (stat(b, &sb) != 0) {
        // Walk up to parent directory for non-existent destination path
        char *slash = strrchr(b, '/');
        if (!slash) return 0;
        if (slash == b) { b[1] = '\0'; } else { *slash = '\0'; }
        if (stat(b, &sb) != 0) return 0;
    }
    return sa.st_dev == sb.st_dev ? 1 : 0;
}

uint32_t bm_fs_get_drive_mask(void) {
    return 0; // POSIX uses cwd/root mount probe
}

typedef struct BmFindCtx {
    DIR *dir;
    char base[1024];
} BmFindCtx;

static int fill_find_entry(BmFindCtx *ctx, struct dirent *ent, uint8_t *out_name, size_t name_cap, size_t *out_name_len, BmDirEntry *out_entry) {
    if (out_name_len) *out_name_len = copy_out_str(ent->d_name, out_name, name_cap);
    if (out_entry) {
        memset(out_entry, 0, sizeof(*out_entry));
        char full[2048];
        snprintf(full, sizeof(full), "%s/%s", ctx->base, ent->d_name);
        struct stat st;
        if (stat(full, &st) == 0) {
            out_entry->size = (uint64_t)st.st_size;
            out_entry->is_dir = S_ISDIR(st.st_mode) ? 1u : 0u;
            out_entry->attrs = (uint32_t)st.st_mode;
            out_entry->mtime_100ns = (uint64_t)st.st_mtime * 10000000ULL;
        }
    }
    return 1;
}

uint64_t bm_fs_find_first(const uint8_t *pattern_utf8, size_t pattern_len, uint8_t *out_name, size_t name_cap, size_t *out_name_len, BmDirEntry *out_entry) {
    char pat[1024];
    copy_path(pattern_utf8, pattern_len, pat, sizeof(pat));
    size_t l = strlen(pat);
    if (l >= 2 && pat[l - 1] == '*' && pat[l - 2] == '/') {
        pat[l - 2] = '\0';
        if (pat[0] == '\0') strcpy(pat, "/");
    }
    DIR *d = opendir(pat);
    if (!d) { g_last_fs_err = (uint32_t)errno; return 0; }
    struct dirent *ent = readdir(d);
    if (!ent) { closedir(d); return 0; }
    BmFindCtx *ctx = (BmFindCtx *)malloc(sizeof(BmFindCtx));
    if (!ctx) { closedir(d); return 0; }
    ctx->dir = d;
    strncpy(ctx->base, pat, sizeof(ctx->base) - 1);
    ctx->base[sizeof(ctx->base) - 1] = '\0';
    fill_find_entry(ctx, ent, out_name, name_cap, out_name_len, out_entry);
    return (uint64_t)(uintptr_t)ctx;
}

int32_t bm_fs_find_next(uint64_t find_handle, uint8_t *out_name, size_t name_cap, size_t *out_name_len, BmDirEntry *out_entry) {
    if (!find_handle) return 0;
    BmFindCtx *ctx = (BmFindCtx *)(uintptr_t)find_handle;
    struct dirent *ent = readdir(ctx->dir);
    if (!ent) return 0;
    return fill_find_entry(ctx, ent, out_name, name_cap, out_name_len, out_entry);
}

void bm_fs_find_close(uint64_t find_handle) {
    if (!find_handle) return;
    BmFindCtx *ctx = (BmFindCtx *)(uintptr_t)find_handle;
    if (ctx->dir) closedir(ctx->dir);
    free(ctx);
}

// ---------------------------------------------------------------------------
// POSIX TCP/UDP Networking (TCP_NODELAY, 4MB buffers, zero-copy sendfile)
// ---------------------------------------------------------------------------

int32_t bm_net_init(void) { return 1; }

static void tune_tcp_socket(int s, int32_t buf_bytes) {
    int nodelay = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
    int bsz = buf_bytes > 0 ? (int)buf_bytes : (4 * 1024 * 1024);
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, &bsz, sizeof(bsz));
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, &bsz, sizeof(bsz));
}

uint64_t bm_net_tcp_listen(uint16_t port, int32_t buf_bytes) {
    int s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s < 0) return 0;
    int reuse = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    tune_tcp_socket(s, buf_bytes);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(port);
    if (bind(s, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(s, 32) != 0) {
        close(s);
        return 0;
    }
    int fl = fcntl(s, F_GETFL, 0);
    fcntl(s, F_SETFL, fl | O_NONBLOCK);
    return (uint64_t)(s + 1);
}

uint64_t bm_net_tcp_accept(uint64_t listen_h, uint32_t *out_ip_be, int32_t buf_bytes) {
    if (!listen_h) return 0;
    int ls = (int)(listen_h - 1);
    struct sockaddr_in cli;
    socklen_t clen = sizeof(cli);
    int cs = accept(ls, (struct sockaddr *)&cli, &clen);
    if (cs < 0) return 0;
    int fl = fcntl(cs, F_GETFL, 0);
    fcntl(cs, F_SETFL, fl & ~O_NONBLOCK);
    tune_tcp_socket(cs, buf_bytes);
    struct timeval tv = {15, 0};
    setsockopt(cs, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(cs, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    if (out_ip_be) *out_ip_be = (uint32_t)cli.sin_addr.s_addr;
    return (uint64_t)(cs + 1);
}

uint64_t bm_net_tcp_connect(const uint8_t *host_utf8, size_t host_len, uint16_t port, int32_t buf_bytes) {
    char host[256];
    if (host_len >= 256) host_len = 255;
    memcpy(host, host_utf8, host_len);
    host[host_len] = '\0';

    int s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s < 0) return 0;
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
            close(s);
            return 0;
        }
        addr.sin_addr = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
        freeaddrinfo(res);
    }
    if (connect(s, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(s);
        return 0;
    }
    struct timeval tv = {15, 0};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    return (uint64_t)(s + 1);
}

int32_t bm_net_send_all(uint64_t sock_h, const uint8_t *buf, uint32_t len) {
    if (!sock_h) return -1;
    int s = (int)(sock_h - 1);
    uint32_t sent = 0;
    while (sent < len) {
        ssize_t n = send(s, buf + sent, (size_t)(len - sent), MSG_NOSIGNAL);
        if (n <= 0) return -1;
        sent += (uint32_t)n;
    }
    return (int32_t)sent;
}

int32_t bm_net_recv_all(uint64_t sock_h, uint8_t *buf, uint32_t len) {
    if (!sock_h) return -1;
    int s = (int)(sock_h - 1);
    uint32_t got = 0;
    while (got < len) {
        ssize_t n = recv(s, buf + got, (size_t)(len - got), 0);
        if (n <= 0) return -1;
        got += (uint32_t)n;
    }
    return (int32_t)got;
}

int32_t bm_net_recv_some(uint64_t sock_h, uint8_t *buf, uint32_t cap) {
    if (!sock_h) return -1;
    int s = (int)(sock_h - 1);
    ssize_t n = recv(s, buf, (size_t)cap, 0);
    return n <= 0 ? -1 : (int32_t)n;
}

int32_t bm_net_transmit_file(uint64_t sock_h, uint64_t file_h, uint64_t len_bytes) {
    if (!sock_h || !file_h) return 0;
    int s = (int)(sock_h - 1);
    int fd = (int)(file_h - 1);
    off_t off = 0;
    uint64_t rem = len_bytes;
    while (rem > 0) {
        size_t chunk = rem > 0x40000000ULL ? 0x40000000UL : (size_t)rem;
        ssize_t sent = sendfile(s, fd, &off, chunk);
        if (sent <= 0) return 0;
        rem -= (uint64_t)sent;
    }
    return 1;
}

void bm_net_close(uint64_t sock_h) {
    if (sock_h) close((int)(sock_h - 1));
}

uint64_t bm_net_udp_open(uint16_t bind_port) {
    int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s < 0) return 0;
    int reuse = 1, bcast = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, &bcast, sizeof(bcast));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(bind_port);
    if (bind(s, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(s);
        return 0;
    }
    int fl = fcntl(s, F_GETFL, 0);
    fcntl(s, F_SETFL, fl | O_NONBLOCK);
    return (uint64_t)(s + 1);
}

int32_t bm_net_udp_bcast(uint64_t udp_h, uint16_t port, const uint8_t *buf, uint32_t len) {
    if (!udp_h) return -1;
    int s = (int)(udp_h - 1);
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_addr.s_addr = INADDR_BROADCAST;
    dst.sin_port = htons(port);
    return (int32_t)sendto(s, buf, (size_t)len, 0, (struct sockaddr *)&dst, sizeof(dst));
}

int32_t bm_net_udp_recv(uint64_t udp_h, uint8_t *buf, uint32_t cap, uint32_t *out_ip_be) {
    if (!udp_h) return 0;
    int s = (int)(udp_h - 1);
    struct sockaddr_in src;
    socklen_t slen = sizeof(src);
    ssize_t n = recvfrom(s, buf, (size_t)cap, 0, (struct sockaddr *)&src, &slen);
    if (n <= 0) return 0;
    if (out_ip_be) *out_ip_be = (uint32_t)src.sin_addr.s_addr;
    return (int32_t)n;
}
