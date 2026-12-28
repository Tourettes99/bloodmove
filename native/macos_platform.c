// BloodMove macOS platform shim (pure C via objc/message + CoreGraphics + CoreText +
// AppKit NSWindow + NSOpenPanel + APFS clonefile() + F_NOCACHE + F_PREALLOCATE +
// macOS sendfile() + BSD sockets + UDP LAN discovery).
// Implements the exact same C ABI declared in native/bm_platform.h.

#include "bm_platform.h"

#include <arpa/inet.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <CoreText/CoreText.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/clonefile.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

typedef struct BmCGPoint { double x; double y; } BmCGPoint;
typedef struct BmCGSize  { double width; double height; } BmCGSize;
typedef struct BmCGRect  { BmCGPoint origin; BmCGSize size; } BmCGRect;

// Typed objc_msgSend helpers for ARM64 / x86_64 Apple ABI correctness
static id (*bm_msg_id)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
static id (*bm_msg_id_id)(id, SEL, id) = (id (*)(id, SEL, id))objc_msgSend;
static id (*bm_msg_id_cstr)(id, SEL, const char *) = (id (*)(id, SEL, const char *))objc_msgSend;
static id (*bm_msg_id_rect_u64_u64_b)(id, SEL, BmCGRect, uint64_t, uint64_t, signed char) =
    (id (*)(id, SEL, BmCGRect, uint64_t, uint64_t, signed char))objc_msgSend;
static id (*bm_msg_id_rect)(id, SEL, BmCGRect) = (id (*)(id, SEL, BmCGRect))objc_msgSend;
static id (*bm_msg_id_u64_id_id_b)(id, SEL, uint64_t, id, id, signed char) =
    (id (*)(id, SEL, uint64_t, id, id, signed char))objc_msgSend;
static void (*bm_msg_v)(id, SEL) = (void (*)(id, SEL))objc_msgSend;
static void (*bm_msg_v_b)(id, SEL, signed char) = (void (*)(id, SEL, signed char))objc_msgSend;
static void (*bm_msg_v_id)(id, SEL, id) = (void (*)(id, SEL, id))objc_msgSend;
static void (*bm_msg_v_i64)(id, SEL, int64_t) = (void (*)(id, SEL, int64_t))objc_msgSend;
static uint64_t (*bm_msg_u64)(id, SEL) = (uint64_t (*)(id, SEL))objc_msgSend;
static int64_t (*bm_msg_i64)(id, SEL) = (int64_t (*)(id, SEL))objc_msgSend;
static const char *(*bm_msg_cstr)(id, SEL) = (const char *(*)(id, SEL))objc_msgSend;
static BmCGPoint (*bm_msg_pt)(id, SEL) = (BmCGPoint (*)(id, SEL))objc_msgSend;
static BmCGRect (*bm_msg_rect)(id, SEL) = (BmCGRect (*)(id, SEL))objc_msgSend;
static uint16_t (*bm_msg_u16)(id, SEL) = (uint16_t (*)(id, SEL))objc_msgSend;

static uint32_t g_last_fs_err = 0;

uint32_t bm_platform_id(void) {
    return 2; // macOS
}

static void copy_path(const uint8_t *src, size_t len, char *dst, size_t cap) {
    if (!dst || cap == 0) return;
    if (!src || len == 0) { dst[0] = '\0'; return; }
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
    int n = 1;
    size_t len = sizeof(n);
    if (sysctlbyname("hw.logicalcpu", &n, &len, NULL, 0) == 0 && n > 0) {
        return (uint32_t)n;
    }
    return 1U;
}

uint64_t bm_total_ram_bytes(void) {
    uint64_t mem = 0;
    size_t len = sizeof(mem);
    if (sysctlbyname("hw.memsize", &mem, &len, NULL, 0) == 0 && mem > 0) {
        return mem;
    }
    return 8ULL * 1024ULL * 1024ULL * 1024ULL;
}

size_t bm_get_hostname(uint8_t *out, size_t cap) {
    char buf[128];
    if (gethostname(buf, sizeof(buf) - 1) != 0) strcpy(buf, "MAC-NODE");
    buf[127] = '\0';
    return copy_out_str(buf, out, cap);
}

size_t bm_get_cwd(uint8_t *out, size_t cap) {
    char buf[1024];
    if (!getcwd(buf, sizeof(buf))) return 0;
    return copy_out_str(buf, out, cap);
}

// ---------------------------------------------------------------------------
// Cocoa / AppKit Windowing in Pure C (objc_msgSend + CGContextDrawImage)
// ---------------------------------------------------------------------------

#define BM_MAX_EVENTS 256
#define BM_MAX_DROPS  64

static id g_app = NULL;
static id g_win = NULL;
static id g_view = NULL;
static id g_distant_past = NULL;
static const uint32_t *g_fb_ptr = NULL;
static int32_t g_fb_w = 0;
static int32_t g_fb_h = 0;
static uint32_t *g_rgba_buf = NULL;
static size_t g_rgba_cap = 0;
static int g_win_w = 1280;
static int g_win_h = 760;
static int g_should_close = 0;
static int g_cursor_hand = 0;
static BmEvent g_events[BM_MAX_EVENTS];
static int g_ev_head = 0;
static int g_ev_tail = 0;
static char g_drops[BM_MAX_DROPS][1024];
static int g_drop_count = 0;

static void push_event(BmEvent ev) {
    int next = (g_ev_head + 1) % BM_MAX_EVENTS;
    if (next == g_ev_tail) {
        g_ev_tail = (g_ev_tail + 1) % BM_MAX_EVENTS;
    }
    g_events[g_ev_head] = ev;
    g_ev_head = next;
}

static id ns_string(const char *s) {
    return bm_msg_id_cstr((id)objc_getClass("NSString"), sel_registerName("stringWithUTF8String:"), s ? s : "");
}

static signed char bm_view_is_flipped(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    return 1; // top-down coordinate system!
}

static void bm_view_draw_rect(id self, SEL _cmd, BmCGRect dirty) {
    (void)self; (void)_cmd; (void)dirty;
    if (!g_fb_ptr || g_fb_w <= 0 || g_fb_h <= 0) return;

    size_t n = (size_t)g_fb_w * (size_t)g_fb_h;
    if (n > g_rgba_cap) {
        uint32_t *nb = (uint32_t *)realloc(g_rgba_buf, n * 4);
        if (!nb) return;
        g_rgba_buf = nb;
        g_rgba_cap = n;
    }
    // Blood renders 0xAARRGGBB (BGRA bytes on little-endian); CoreGraphics expects RGBA or byteOrder32Little + noneSkipFirst.
    memcpy(g_rgba_buf, g_fb_ptr, n * 4);

    id gctx = bm_msg_id((id)objc_getClass("NSGraphicsContext"), sel_registerName("currentContext"));
    if (!gctx) return;
    CGContextRef cg = (CGContextRef)bm_msg_id(gctx, sel_registerName("CGContext"));
    if (!cg) return;

    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGDataProviderRef prov = CGDataProviderCreateWithData(NULL, g_rgba_buf, n * 4, NULL);
    CGBitmapInfo bi = (CGBitmapInfo)(kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little);
    CGImageRef img = CGImageCreate(
        (size_t)g_fb_w, (size_t)g_fb_h, 8, 32, (size_t)g_fb_w * 4,
        cs, bi, prov, NULL, false, kCGRenderingIntentDefault
    );
    if (img) {
        BmCGRect bounds = bm_msg_rect(self, sel_registerName("bounds"));
        CGContextSaveGState(cg);
        // Compensate for flipped view coordinates so top-down DIB draws upright
        CGContextTranslateCTM(cg, 0.0, bounds.size.height);
        CGContextScaleCTM(cg, 1.0, -1.0);
        CGRect dst = CGRectMake(0.0, 0.0, bounds.size.width, bounds.size.height);
        CGContextDrawImage(cg, dst, img);
        CGContextRestoreGState(cg);
        CGImageRelease(img);
    }
    CGDataProviderRelease(prov);
    CGColorSpaceRelease(cs);
}

static signed char bm_win_should_close_cb(id self, SEL _cmd, id sender) {
    (void)self; (void)_cmd; (void)sender;
    g_should_close = 1;
    BmEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.kind = 8;
    push_event(ev);
    return 1;
}

static void register_bm_classes(void) {
    if (!objc_getClass("BMBloodView")) {
        Class vc = objc_allocateClassPair(objc_getClass("NSView"), "BMBloodView", 0);
        class_addMethod(vc, sel_registerName("drawRect:"), (IMP)bm_view_draw_rect, "v@:{CGRect={CGPoint=dd}{CGSize=dd}}");
        class_addMethod(vc, sel_registerName("isFlipped"), (IMP)bm_view_is_flipped, "B@:");
        objc_registerClassPair(vc);
    }
    if (!objc_getClass("BMWinDelegate")) {
        Class dc = objc_allocateClassPair(objc_getClass("NSObject"), "BMWinDelegate", 0);
        class_addMethod(dc, sel_registerName("windowShouldClose:"), (IMP)bm_win_should_close_cb, "B@:@");
        objc_registerClassPair(dc);
    }
}

int32_t bm_win_open(const uint8_t *title_utf8, size_t title_len, int32_t w, int32_t h) {
    register_bm_classes();
    g_app = bm_msg_id((id)objc_getClass("NSApplication"), sel_registerName("sharedApplication"));
    if (!g_app) return 0;
    // NSApplicationActivationPolicyRegular = 0
    bm_msg_v_i64(g_app, sel_registerName("setActivationPolicy:"), 0);
    g_distant_past = bm_msg_id((id)objc_getClass("NSDate"), sel_registerName("distantPast"));

    BmCGRect frame = {{0.0, 0.0}, {(double)w, (double)h}};
    // Titled | Closable | Miniaturizable | Resizable = 1|2|4|8 = 15
    id alloc_w = bm_msg_id((id)objc_getClass("NSWindow"), sel_registerName("alloc"));
    g_win = bm_msg_id_rect_u64_u64_b(alloc_w, sel_registerName("initWithContentRect:styleMask:backing:defer:"), frame, 15ULL, 2ULL, 0);
    if (!g_win) return 0;

    char title[256];
    size_t tl = title_len < 255 ? title_len : 255;
    if (title_utf8 && tl > 0) memcpy(title, title_utf8, tl);
    title[tl] = '\0';
    bm_msg_v_id(g_win, sel_registerName("setTitle:"), ns_string(title));
    bm_msg_v_b(g_win, sel_registerName("setAcceptsMouseMovedEvents:"), 1);

    // Dark Aqua titlebar appearance
    id dark_app = bm_msg_id_id((id)objc_getClass("NSAppearance"), sel_registerName("appearanceNamed:"), ns_string("NSAppearanceNameDarkAqua"));
    if (dark_app) {
        bm_msg_v_id(g_win, sel_registerName("setAppearance:"), dark_app);
    }

    id del = bm_msg_id(bm_msg_id((id)objc_getClass("BMWinDelegate"), sel_registerName("alloc")), sel_registerName("init"));
    bm_msg_v_id(g_win, sel_registerName("setDelegate:"), del);

    id alloc_v = bm_msg_id((id)objc_getClass("BMBloodView"), sel_registerName("alloc"));
    g_view = bm_msg_id_rect(alloc_v, sel_registerName("initWithFrame:"), frame);
    bm_msg_v_id(g_win, sel_registerName("setContentView:"), g_view);

    bm_msg_v(g_win, sel_registerName("center"));
    bm_msg_v_id(g_win, sel_registerName("makeKeyAndOrderFront:"), NULL);
    bm_msg_v_b(g_app, sel_registerName("activateIgnoringOtherApps:"), 1);
    bm_msg_v(g_app, sel_registerName("finishLaunching"));

    g_win_w = w;
    g_win_h = h;
    g_should_close = 0;
    return 1;
}

void bm_win_close(void) {
    if (g_win) {
        bm_msg_v(g_win, sel_registerName("close"));
        g_win = NULL;
    }
    if (g_rgba_buf) {
        free(g_rgba_buf);
        g_rgba_buf = NULL;
        g_rgba_cap = 0;
    }
}

void bm_win_set_cursor_hand(int32_t is_hand) {
    if (!g_app) return;
    int want = is_hand ? 1 : 0;
    if (want != g_cursor_hand) {
        g_cursor_hand = want;
        id cur = bm_msg_id((id)objc_getClass("NSCursor"),
                           sel_registerName(want ? "pointingHandCursor" : "arrowCursor"));
        if (cur) bm_msg_v(cur, sel_registerName("set"));
    }
}

void bm_win_flush_events(void) {
    g_ev_head = 0;
    g_ev_tail = 0;
}

int32_t bm_win_poll(BmEvent *out, int32_t max_count) {
    if (g_app && g_win) {
        BmCGRect cr = bm_msg_rect(g_view, sel_registerName("bounds"));
        if (cr.size.width > 0 && cr.size.height > 0) {
            g_win_w = (int)cr.size.width;
            g_win_h = (int)cr.size.height;
        }
        for (;;) {
            id ev = bm_msg_id_u64_id_id_b(
                g_app,
                sel_registerName("nextEventMatchingMask:untilDate:inMode:dequeue:"),
                0xFFFFFFFFFFFFFFFFULL,
                g_distant_past,
                ns_string("kCFRunLoopDefaultMode"),
                1
            );
            if (!ev) break;
            uint64_t type = bm_msg_u64(ev, sel_registerName("type"));
            BmEvent bev;
            memset(&bev, 0, sizeof(bev));

            // AppKit event types: 1=LDown, 2=LUp, 3=RDown, 4=RUp, 5=Moved, 6=LDragged, 10=KeyDown
            if (type == 5 || type == 6 || type == 1 || type == 2 || type == 3 || type == 4) {
                BmCGPoint pt = bm_msg_pt(ev, sel_registerName("locationInWindow"));
                int px = (int)pt.x;
                int py = g_win_h - (int)pt.y; // Flip Y to top-down canvas
                if (type == 5 || type == 6) {
                    bev.kind = 1; bev.x = px; bev.y = py;
                    push_event(bev);
                } else if (type == 1 || type == 3) {
                    bev.kind = 2; bev.x = px; bev.y = py; bev.a = (type == 1) ? 1 : 2;
                    push_event(bev);
                } else {
                    bev.kind = 3; bev.x = px; bev.y = py; bev.a = (type == 2) ? 1 : 2;
                    push_event(bev);
                }
            } else if (type == 10) {
                id chars = bm_msg_id(ev, sel_registerName("charactersIgnoringModifiers"));
                if (chars) {
                    const char *cs = bm_msg_cstr(chars, sel_registerName("UTF8String"));
                    if (cs && cs[0] != '\0') {
                        int ch = (int)(unsigned char)cs[0];
                        if (ch >= 'a' && ch <= 'z') ch -= 32;
                        bev.kind = 5;
                        bev.a = ch;
                        push_event(bev);
                    }
                }
            }
            bm_msg_v_id(g_app, sel_registerName("sendEvent:"), ev);
        }
        bm_msg_v(g_app, sel_registerName("updateWindows"));
    }

    int32_t n = 0;
    while (n < max_count && g_ev_tail != g_ev_head) {
        out[n++] = g_events[g_ev_tail];
        g_ev_tail = (g_ev_tail + 1) % BM_MAX_EVENTS;
    }
    return n;
}

void bm_win_present(const uint32_t *pixels_bgra, int32_t w, int32_t h) {
    if (!g_view || !pixels_bgra || w <= 0 || h <= 0) return;
    g_fb_ptr = pixels_bgra;
    g_fb_w = w;
    g_fb_h = h;
    bm_msg_v_b(g_view, sel_registerName("setNeedsDisplay:"), 1);
    bm_msg_v(g_view, sel_registerName("displayIfNeeded"));
}

int32_t bm_win_width(void) { return g_win_w; }
int32_t bm_win_height(void) { return g_win_h; }
int32_t bm_win_should_close(void) { return g_should_close; }

size_t bm_win_get_drop(int32_t index, uint8_t *out, size_t cap) {
    if (index < 0 || index >= g_drop_count) return 0;
    return copy_out_str(g_drops[index], out, cap);
}

// ---------------------------------------------------------------------------
// Native macOS File/Folder Pickers (NSOpenPanel) & Clipboard (NSPasteboard)
// ---------------------------------------------------------------------------

static size_t open_panel(int pick_dir, uint8_t *out, size_t cap) {
    if (!objc_getClass("NSOpenPanel")) return 0;
    id panel = bm_msg_id((id)objc_getClass("NSOpenPanel"), sel_registerName("openPanel"));
    if (!panel) return 0;
    bm_msg_v_b(panel, sel_registerName("setCanChooseFiles:"), pick_dir ? 0 : 1);
    bm_msg_v_b(panel, sel_registerName("setCanChooseDirectories:"), pick_dir ? 1 : 0);
    bm_msg_v_b(panel, sel_registerName("setAllowsMultipleSelection:"), 0);
    int64_t resp = bm_msg_i64(panel, sel_registerName("runModal"));
    bm_win_flush_events();
    if (resp != 1) return 0; // NSModalResponseOK == 1
    id url = bm_msg_id(panel, sel_registerName("URL"));
    if (!url) return 0;
    id pstr = bm_msg_id(url, sel_registerName("path"));
    if (!pstr) return 0;
    const char *cs = bm_msg_cstr(pstr, sel_registerName("UTF8String"));
    return copy_out_str(cs, out, cap);
}

size_t bm_pick_file(uint8_t *out, size_t cap) { return open_panel(0, out, cap); }
size_t bm_pick_folder(uint8_t *out, size_t cap) { return open_panel(1, out, cap); }

size_t bm_get_clipboard(uint8_t *out, size_t cap) {
    id pb = bm_msg_id((id)objc_getClass("NSPasteboard"), sel_registerName("generalPasteboard"));
    if (!pb) return 0;
    id str = bm_msg_id_id(pb, sel_registerName("stringForType:"), ns_string("public.utf8-plain-text"));
    if (!str) return 0;
    const char *cs = bm_msg_cstr(str, sel_registerName("UTF8String"));
    return copy_out_str(cs, out, cap);
}

// ---------------------------------------------------------------------------
// CoreText Antialiased Font Atlas (SF / Helvetica Neue / Menlo)
// ---------------------------------------------------------------------------

int32_t bm_build_font_atlas(
    const uint8_t *face_utf8, size_t face_len,
    int32_t px_size, int32_t bold,
    uint8_t *out_alpha, int32_t atlas_w, int32_t atlas_h,
    int32_t *out_metrics, int32_t *out_line_h
) {
    memset(out_alpha, 0, (size_t)atlas_w * (size_t)atlas_h);
    char face[128];
    size_t fl = face_len < 127 ? face_len : 127;
    if (face_utf8 && fl > 0) memcpy(face, face_utf8, fl);
    face[fl] = '\0';

    const char *use_face = (strstr(face, "Consolas") != NULL || strstr(face, "Mono") != NULL)
        ? "Menlo"
        : (bold ? "HelveticaNeue-Medium" : "HelveticaNeue");

    CFStringRef cf_name = CFStringCreateWithCString(NULL, use_face, kCFStringEncodingUTF8);
    CTFontRef font = CTFontCreateWithName(cf_name, (CGFloat)px_size, NULL);
    CFRelease(cf_name);
    if (!font) {
        font = CTFontCreateWithName(CFSTR("Helvetica"), (CGFloat)px_size, NULL);
    }

    CGColorSpaceRef cs = CGColorSpaceCreateDeviceGray();
    CGContextRef ctx = CGBitmapContextCreate(out_alpha, (size_t)atlas_w, (size_t)atlas_h, 8, (size_t)atlas_w, cs, kCGImageAlphaNone);
    CGColorSpaceRelease(cs);
    if (!ctx) {
        if (font) CFRelease(font);
        return 0;
    }

    CGContextSetGrayFillColor(ctx, 0.0, 1.0);
    CGContextFillRect(ctx, CGRectMake(0, 0, (CGFloat)atlas_w, (CGFloat)atlas_h));
    CGContextSetGrayFillColor(ctx, 1.0, 1.0);
    CGContextSetAllowsAntialiasing(ctx, true);
    CGContextSetShouldAntialias(ctx, true);

    CGFloat ascent = CTFontGetAscent(font);
    CGFloat descent = CTFontGetDescent(font);
    int lh = (int)(ascent + descent + 1.0);
    if (lh < 8) lh = px_size;
    if (out_line_h) *out_line_h = lh;

    int pen_x = 2;
    int pen_y = 2;
    int row_h = lh + 4;

    for (int ch = 32; ch <= 126; ch++) {
        UniChar uc = (UniChar)ch;
        CGGlyph glyph = 0;
        CTFontGetGlyphsForCharacters(font, &uc, &glyph, 1);
        CGSize adv = {0, 0};
        CTFontGetAdvancesForGlyphs(font, kCTFontOrientationHorizontal, &glyph, &adv, 1);
        int gw = (int)(adv.width + 0.99);
        if (gw < 1) gw = 1;

        if (pen_x + gw + 4 >= atlas_w) {
            pen_x = 2;
            pen_y += row_h;
        }
        if (pen_y + lh + 2 >= atlas_h) break;

        // CGBitmapContext origin is bottom-left; flip y relative to atlas_h
        CGPoint pos = CGPointMake((CGFloat)pen_x, (CGFloat)(atlas_h - pen_y - ascent));
        CTFontDrawGlyphs(font, &glyph, &pos, 1, ctx);

        int idx = (ch - 32) * 6;
        out_metrics[idx + 0] = pen_x;
        out_metrics[idx + 1] = pen_y;
        out_metrics[idx + 2] = gw;
        out_metrics[idx + 3] = lh;
        out_metrics[idx + 4] = gw;
        out_metrics[idx + 5] = 0;
        pen_x += gw + 4;
    }

    CGContextRelease(ctx);
    CFRelease(font);
    return 1;
}

// ---------------------------------------------------------------------------
// macOS Hardware Probe (statfs + sysctl Apple Silicon / NVMe / APFS)
// ---------------------------------------------------------------------------

int32_t bm_hw_probe(const uint8_t *path_utf8, size_t path_len, BmHwInfo *out, uint8_t *out_model, size_t model_cap, size_t *out_model_len) {
    memset(out, 0, sizeof(*out));
    out->logical_sector = 4096;
    out->physical_sector = 4096;
    out->disk_number = 0;
    out->seek_penalty = 0;
    if (out_model_len) *out_model_len = 0;

    char path[1024];
    copy_path(path_utf8, path_len, path, sizeof(path));
    if (path[0] == '\0') strcpy(path, "/");

    struct statfs sfs;
    if (statfs(path, &sfs) == 0) {
        out->total_bytes = (uint64_t)sfs.f_blocks * (uint64_t)sfs.f_bsize;
        out->free_bytes = (uint64_t)sfs.f_bavail * (uint64_t)sfs.f_bsize;
        out->flags |= 1 | 2 | 4;
        if (strcmp(sfs.f_fstypename, "smbfs") == 0 || strcmp(sfs.f_fstypename, "nfs") == 0 || strcmp(sfs.f_fstypename, "afpfs") == 0) {
            out->drive_kind = 5; // Network
        } else {
            out->drive_kind = 1; // Apple NVMe / APFS Flash default
            out->bus_type = 17;  // NVMe PCIe
        }
    } else {
        out->drive_kind = 1;
        out->bus_type = 17;
    }

    char hwmodel[128] = "Apple Fabric NVMe SSD";
    size_t ml = sizeof(hwmodel) - 1;
    if (sysctlbyname("hw.model", hwmodel, &ml, NULL, 0) == 0 && ml > 0) {
        char buf[160];
        snprintf(buf, sizeof(buf), "%s Internal SSD", hwmodel);
        if (out_model && model_cap > 0) {
            size_t cl = strlen(buf);
            if (cl > model_cap) cl = model_cap;
            memcpy(out_model, buf, cl);
            if (out_model_len) *out_model_len = cl;
        }
    } else if (out_model && model_cap > 0) {
        size_t cl = strlen(hwmodel);
        if (cl > model_cap) cl = model_cap;
        memcpy(out_model, hwmodel, cl);
        if (out_model_len) *out_model_len = cl;
    }
    return 1;
}

// ---------------------------------------------------------------------------
// High-Speed macOS File I/O (APFS clonefile() + F_NOCACHE + F_PREALLOCATE)
// ---------------------------------------------------------------------------

uint64_t bm_fs_open(const uint8_t *path_utf8, size_t path_len, uint32_t flags, uint64_t prealloc_bytes) {
    char path[1024];
    copy_path(path_utf8, path_len, path, sizeof(path));
    int of = (flags & 1u) ? (O_RDWR | O_CREAT | O_TRUNC) : O_RDONLY;
    int fd = open(path, of, 0644);
    if (fd < 0) { g_last_fs_err = (uint32_t)errno; return 0; }
    if (flags & 2u) (void)fcntl(fd, F_NOCACHE, 1);
    if (flags & 8u) (void)fcntl(fd, F_RDAHEAD, 1);
    if ((flags & 1u) && prealloc_bytes > 0) {
        fstore_t store = {F_ALLOCATECONTIG, F_PEOFPOSMODE, 0, (off_t)prealloc_bytes, 0};
        if (fcntl(fd, F_PREALLOCATE, &store) != 0) {
            store.fst_flags = F_ALLOCATEALL;
            (void)fcntl(fd, F_PREALLOCATE, &store);
        }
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
    int compute_hash = (mode_flags & 32u) ? 1 : 0;

    if (file_size == 0) {
        int fd0 = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd0 < 0) { g_last_fs_err = (uint32_t)errno; return -2; }
        close(fd0);
        if (out_hash) *out_hash = 14695981039346656037ULL;
        if (mode_flags & 16u) unlink(src);
        return 0;
    }

    // APFS instant Copy-on-Write fast path when no checksum is requested!
    if (!compute_hash && !(mode_flags & 1u) && !(mode_flags & 2u)) {
        unlink(dst);
        if (clonefile(src, dst, 0) == 0) {
            if (out_bytes) *out_bytes = file_size;
            if (mode_flags & 16u) unlink(src);
            if (progress_atomic) __atomic_fetch_add(progress_atomic, file_size, __ATOMIC_RELAXED);
            return 0;
        }
    }

    if (sector_align < 512) sector_align = 4096;
    if (chunk_bytes < sector_align) chunk_bytes = sector_align;

    int hs = open(src, O_RDONLY);
    if (hs < 0) { g_last_fs_err = (uint32_t)errno; return -1; }
    int hd = open(dst, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (hd < 0) { g_last_fs_err = (uint32_t)errno; close(hs); return -2; }

    if (mode_flags & 1u) {
        (void)fcntl(hs, F_NOCACHE, 1);
        (void)fcntl(hd, F_NOCACHE, 1);
    }
    if (mode_flags & 4u) {
        (void)fcntl(hs, F_RDAHEAD, 1);
    }
    fstore_t store = {F_ALLOCATECONTIG, F_PEOFPOSMODE, 0, (off_t)file_size, 0};
    if (fcntl(hd, F_PREALLOCATE, &store) != 0) {
        store.fst_flags = F_ALLOCATEALL;
        (void)fcntl(hd, F_PREALLOCATE, &store);
    }

    uint8_t *buf = NULL;
    if (posix_memalign((void **)&buf, (size_t)sector_align, (size_t)chunk_bytes) != 0 || !buf) {
        close(hs); close(hd);
        return -3;
    }

    uint64_t total_copied = 0;
    uint64_t hash = 14695981039346656037ULL;
    const uint64_t fnv_prime = 1099511628211ULL;
    int32_t err = 0;

    while (total_copied < file_size) {
        ssize_t got = read(hs, buf, (size_t)chunk_bytes);
        if (got <= 0) { if (got < 0) err = -4; break; }
        size_t valid = (size_t)got;
        if (compute_hash) {
            for (size_t i = 0; i < valid; i++) {
                hash ^= (uint64_t)buf[i];
                hash *= fnv_prime;
            }
        }
        size_t woff = 0;
        while (woff < valid) {
            ssize_t w = write(hd, buf + woff, valid - woff);
            if (w <= 0) { err = -5; break; }
            woff += (size_t)w;
        }
        if (err != 0) break;
        total_copied += valid;
        if (progress_atomic) __atomic_fetch_add(progress_atomic, (uint64_t)valid, __ATOMIC_RELAXED);
    }

    free(buf);
    if (err == 0 && (mode_flags & 8u)) fsync(hd);
    close(hs);
    close(hd);

    if (err == 0) {
        if (out_bytes) *out_bytes = total_copied;
        if (out_hash) *out_hash = hash;
        if (mode_flags & 16u) {
            if (unlink(src) != 0) { chmod(src, 0644); unlink(src); }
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
        char *slash = strrchr(b, '/');
        if (!slash) return 0;
        if (slash == b) { b[1] = '\0'; } else { *slash = '\0'; }
        if (stat(b, &sb) != 0) return 0;
    }
    return sa.st_dev == sb.st_dev ? 1 : 0;
}

uint32_t bm_fs_get_drive_mask(void) { return 0; }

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
// BSD TCP/UDP Networking (SO_NOSIGPIPE, TCP_NODELAY, macOS sendfile)
// ---------------------------------------------------------------------------

int32_t bm_net_init(void) { return 1; }

static void tune_tcp_socket(int s, int32_t buf_bytes) {
    int nodelay = 1, nosig = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
    setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &nosig, sizeof(nosig));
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
        ssize_t n = send(s, buf + sent, (size_t)(len - sent), 0);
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
    off_t len = (off_t)len_bytes;
    if (sendfile(fd, s, off, &len, NULL, 0) != 0) {
        return 0;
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
