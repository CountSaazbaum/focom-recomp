/*
 * Force Commander - hand-written shims.
 *
 * Two kinds live here:
 *   1. `sub_XXXXXXXX` bodies for functions in HOST_SHIM (run_lift.py) that are
 *      better implemented than lifted.
 *   2. Real bodies for the USER32/GDI32 imports the splash dialog uses, so the
 *      game's own paint code draws through the host's real Win32.
 *
 * Handles are the interesting part. The lifted code is 32-bit and holds HWND,
 * HDC and HBITMAP as uint32; on a 64-bit host those are 64-bit pointers. So
 * every handle crossing the boundary goes through a table and the lifted side
 * only ever sees a small integer. Casting a HANDLE down to 32 bits and back
 * happens to work on current Windows -- user and GDI handles are allocated low
 * -- and that is exactly the kind of thing that works until it does not.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <windowsx.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "recomp_types.h"
#include "imports.h"
#include "host_output.h"
#include "wide_display.h"

uint32_t crt_alloc(uint32_t n);   /* crt_shims.c */
void crt_release(uint32_t p);
extern int g_shim_trace;   /* --trace */

/* The machine lock, defined with the thread support further down. Declared
 * here because the blocking USER32 shims come first in this file. */
void mach_enter(void);
void mach_leave(void);
void mach_yield(uint32_t sleep_ms);
int  mach_depth(void);
#define BLOCKING(expr) do { mach_leave(); (expr); mach_enter(); } while (0)

/* ---------------------------------------------------------- handle table */

#define HT_MAX 256u
static struct { HANDLE value; uint32_t generation; } ht[HT_MAX];
static unsigned ht_n = 1;                  /* 0 stays NULL */
static SRWLOCK handle_lock = SRWLOCK_INIT;

/* Guest calls are serialized by g_mach. Check before operations that create
 * a running thread or truncate a file and cannot be undone by closing it. */
int handle_slot_available(void) {
    AcquireSRWLockShared(&handle_lock);
    int available = ht_n < HT_MAX;
    for (unsigned i = 1; !available && i < ht_n; ++i)
        available = !ht[i].value;
    ReleaseSRWLockShared(&handle_lock);
    return available;
}

uint32_t h2i(HANDLE h) {
    if (!h) return 0;
    AcquireSRWLockExclusive(&handle_lock);
    unsigned slot = ht_n;
    for (unsigned i = 1; i < ht_n; ++i) {
        if (ht[i].value == h) { slot = i; break; }
        if (!ht[i].value && slot == ht_n) slot = i;
    }
    if (slot == HT_MAX) {
        ReleaseSRWLockExclusive(&handle_lock);
        fprintf(stderr, "[shim] handle table full\n");
        return 0;
    }
    if (slot == ht_n) ++ht_n;
    ht[slot].value = h;
    uint32_t id = ht[slot].generation | slot;
    ReleaseSRWLockExclusive(&handle_lock);
    return id;
}

HANDLE i2h(uint32_t id) {
    unsigned slot = id % HT_MAX;
    AcquireSRWLockShared(&handle_lock);
    HANDLE value = ht[slot].generation == id - slot ? ht[slot].value : NULL;
    ReleaseSRWLockShared(&handle_lock);
    return value;
}

/* Preserve the top bit for predefined registry keys and drive searches.
 * A recycled slot must not turn a closed guest ID into another live handle. */
void forget_handle(uint32_t id) {
    unsigned slot = id % HT_MAX;
    AcquireSRWLockExclusive(&handle_lock);
    if (ht[slot].value && ht[slot].generation == id - slot) {
        ht[slot].value = NULL;
        ht[slot].generation = (ht[slot].generation + HT_MAX) & 0x7FFFFFFFu;
    }
    ReleaseSRWLockExclusive(&handle_lock);
}

/* ------------------------------------------------------------ __chkstk */

/*
 * MSVC _alloca_probe. The original walks the requested frame touching a dword
 * per page so the guard page faults in order, then relocates the return address
 * to the new stack top and returns through it. The host stack is ordinary
 * committed memory, so the probing is unnecessary; what the caller depends on is
 * the net effect, which is "esp drops by EAX and the return still works".
 *
 * On entry g_esp points at the dummy return address RECOMP_CALL pushed.
 */
void sub_0056EB30(void) {
    g_cur_func = 0x0056EB30u;
#ifdef RECOMP_TRACE
    recomp_trace_enter(g_cur_func);
#endif
    g_esp += 4;                 /* consume the dummy return address */
    g_esp -= g_eax;             /* allocate the frame */
}

/* ------------------------------------------- calling into lifted code */

/* stdcall with 4 args: the callee's `ret 0x10` pops the dummy + 4 slots. */
uint32_t call_lifted_stdcall4(recomp_func_t f, uint32_t a, uint32_t b,
                              uint32_t c, uint32_t d) {
    PUSH32(g_esp, d);
    PUSH32(g_esp, c);
    PUSH32(g_esp, b);
    PUSH32(g_esp, a);
    PUSH32(g_esp, RECOMP_RETADDR);
    f();
    return g_eax;
}

/* ------------------------------------------------------- USER32 / GDI32 */

/*
 * LoadBitmapA(hInstance, id). The resources live in our mapped copy of
 * Focom.exe, not in a real loaded module, so FindResource cannot be used --
 * the image was mapped by image_loader.c, which maps sections, not a module.
 * Walk the PE resource directory in the mapped image instead and hand the
 * BITMAPINFOHEADER to CreateDIBitmap.
 *
 * A RT_BITMAP resource has no BITMAPFILEHEADER: the loader knows where the
 * pixels start so the file does not say. And its biClrUsed is 0, meaning "as
 * many entries as the bit depth allows" -- 256 here -- so the palette size has
 * to be computed, not read.
 */
#define IMAGE_BASE 0x00400000u
#define RT_BITMAP_ID 2

static const uint8_t* find_resource(uint32_t type, uint32_t name, uint32_t* size) {
    const uint8_t* img = (const uint8_t*)(uintptr_t)IMAGE_BASE;
    uint32_t pe = *(const uint32_t*)(img + 0x3C);
    const uint8_t* nt = img + pe;
    uint16_t optsz = *(const uint16_t*)(nt + 0x14);
    const uint8_t* opt = nt + 0x18;
    uint16_t magic = *(const uint16_t*)opt;
    const uint8_t* dd = opt + (magic == 0x10B ? 96 : 112);
    uint32_t rsrc_rva = *(const uint32_t*)(dd + 2 * 8);
    if (!rsrc_rva) return NULL;
    const uint8_t* root = img + rsrc_rva;
    (void)optsz;

    /* Three levels: type -> name -> language. Each is a directory of entries. */
    const uint8_t* lvl = root;
    uint32_t want[3] = {type, name, 0};
    for (int depth = 0; depth < 3; depth++) {
        uint16_t nnamed = *(const uint16_t*)(lvl + 12);
        uint16_t nid    = *(const uint16_t*)(lvl + 14);
        const uint8_t* ent = lvl + 16;
        const uint8_t* hit = NULL;
        for (int i = 0; i < nnamed + nid; i++, ent += 8) {
            uint32_t id  = *(const uint32_t*)(ent + 0);
            uint32_t off = *(const uint32_t*)(ent + 4);
            if (id & 0x80000000u) continue;                 /* named, skip */
            if (depth < 2 && id != want[depth]) continue;   /* wrong type/name */
            hit = root + (off & 0x7FFFFFFFu);
            if (depth == 2 || !(off & 0x80000000u)) {
                if (depth == 2 || depth == 1) {
                    /* leaf: a data entry, not a directory */
                    if (!(off & 0x80000000u)) {
                        const uint8_t* de = root + off;
                        *size = *(const uint32_t*)(de + 4);
                        return img + *(const uint32_t*)(de + 0);
                    }
                }
            }
            break;
        }
        if (!hit) return NULL;
        lvl = hit;
    }
    return NULL;
}

static void imp_LoadBitmapA(void) {
    uint32_t id = ARG(1);
    uint32_t sz = 0;
    const uint8_t* res = find_resource(RT_BITMAP_ID, id, &sz);
    if (!res) {
        fprintf(stderr, "[shim] LoadBitmapA(%u): resource not found\n", id);
        RET(0); STDRET(2); return;
    }
    const BITMAPINFOHEADER* bih = (const BITMAPINFOHEADER*)res;
    uint32_t ncolors = bih->biClrUsed ? bih->biClrUsed
                     : (bih->biBitCount <= 8 ? (1u << bih->biBitCount) : 0);
    const uint8_t* bits = res + bih->biSize + ncolors * 4;

    HDC screen = GetDC(NULL);
    HBITMAP bmp = CreateDIBitmap(screen, bih, CBM_INIT, bits,
                                 (const BITMAPINFO*)bih, DIB_RGB_COLORS);
    ReleaseDC(NULL, screen);
    fprintf(stderr, "[shim] LoadBitmapA(%u): %ldx%ld %ubpp, %u colors, %u bytes -> %p\n",
            id, bih->biWidth, bih->biHeight, bih->biBitCount, ncolors, sz, (void*)bmp);
    uint32_t handle = h2i(bmp);
    if (bmp && !handle) DeleteObject(bmp);
    RET(handle);
    STDRET(2);
}

/* Straight pass-throughs. Handles in, handles out, through the table. */

static void imp_GetUpdateRect(void) {
    RECT* r = ARGP(1, RECT);
    BOOL ok = GetUpdateRect((HWND)i2h(ARG(0)), r, (BOOL)ARG(2));
    RET(ok); STDRET(3);
}

/* The 32-bit PAINTSTRUCT starts with a guest handle. The remaining fields
 * have the same layout on both sides, excluding host tail padding. */
enum { PAINT_DATA_BYTES = sizeof(BOOL) * 3 + sizeof(RECT) + 32 };

static uint32_t win_target_proc(HWND h);

/* Dialog 101 draws bitmap 102 and its title in the same coordinate system.
 * Move both together, keeping the real window on the selected monitor. */
static RECT splash_view(RECT client) {
    return host_fit_viewport(client, 640, 480);
}

static void imp_BeginPaint(void) {
    PAINTSTRUCT ps = {0};
    HWND h = (HWND)i2h(ARG(0));
    uint32_t out = ARG(1);
    if (!h || !out) { RET(0); STDRET(2); return; }
    HDC dc = BeginPaint(h, &ps);
    uint32_t id = h2i(dc);
    if (dc && !id) EndPaint(h, &ps);
    RECT client;
    if (id && win_target_proc(h) == FOCOM_SPLASH_DLGPROC && GetClientRect(h, &client)) {
        RECT view = splash_view(client);
        host_clear_bars(dc, client, view);
        SetViewportOrgEx(dc, view.left, view.top, NULL);
    }
    MEM32(out) = id;
    memcpy((void*)(uintptr_t)ADDR(out + 4), (const BYTE*)&ps + offsetof(PAINTSTRUCT, fErase),
           PAINT_DATA_BYTES);
    RET(id); STDRET(2);
}

static void imp_EndPaint(void) {
    HWND h = (HWND)i2h(ARG(0));
    uint32_t in = ARG(1);
    if (!h || !in) { RET(0); STDRET(2); return; }
    uint32_t id = MEM32(in);
    PAINTSTRUCT ps = {0};
    ps.hdc = (HDC)i2h(id);
    memcpy((BYTE*)&ps + offsetof(PAINTSTRUCT, fErase), (const void*)(uintptr_t)ADDR(in + 4),
           PAINT_DATA_BYTES);
    BOOL ok = ps.hdc && EndPaint(h, &ps);
    if (ok) forget_handle(id);
    RET(ok); STDRET(2);
}

/* The guest uses right/bottom directly as width/height. Keep the logical
 * origin at zero and let the paint DC apply the splash offset once. */
static void imp_GetWindowRect(void) {
    HWND h = (HWND)i2h(ARG(0));
    RECT* r = ARGP(1, RECT);
    BOOL ok = GetClientRect(h, r);
    if (ok && win_target_proc(h) == FOCOM_SPLASH_DLGPROC) {
        RECT view = splash_view(*r);
        SetRect(r, 0, 0, view.right - view.left, view.bottom - view.top);
    }
    RET(ok); STDRET(2);
}

static void imp_GetWindowTextA(void) {
    RET(GetWindowTextA((HWND)i2h(ARG(0)), ARGP(1, char), (int)ARG(2)));
    STDRET(3);
}

static void imp_CreateCompatibleDC(void) {
    HDC dc = CreateCompatibleDC((HDC)i2h(ARG(0)));
    uint32_t id = h2i(dc);
    if (dc && !id) DeleteDC(dc);
    RET(id); STDRET(1);
}

static void imp_SelectObject(void) {
    RET(h2i(SelectObject((HDC)i2h(ARG(0)), i2h(ARG(1))))); STDRET(2);
}

static void imp_DeleteDC(void) {
    uint32_t id = ARG(0);
    BOOL ok = DeleteDC((HDC)i2h(id));
    if (ok) forget_handle(id);
    RET(ok); STDRET(1);
}
static void imp_DeleteObject(void) {
    uint32_t id = ARG(0);
    BOOL ok = DeleteObject(i2h(id));
    if (ok) forget_handle(id);
    RET(ok); STDRET(1);
}

static void imp_StretchBlt(void) {
    BOOL ok = StretchBlt((HDC)i2h(ARG(0)), (int)ARG(1), (int)ARG(2),
                         (int)ARG(3), (int)ARG(4),
                         (HDC)i2h(ARG(5)), (int)ARG(6), (int)ARG(7),
                         (int)ARG(8), (int)ARG(9), (DWORD)ARG(10));
    fprintf(stderr, "[shim] StretchBlt dst=%d,%d %dx%d src=%d,%d %dx%d rop=%08X -> %d\n",
            (int)ARG(1), (int)ARG(2), (int)ARG(3), (int)ARG(4),
            (int)ARG(6), (int)ARG(7), (int)ARG(8), (int)ARG(9),
            (unsigned)ARG(10), ok);
    RET(ok); STDRET(11);
}

static void imp_CreateFontA(void) {
    HFONT f = CreateFontA((int)ARG(0), (int)ARG(1), (int)ARG(2), (int)ARG(3),
                          (int)ARG(4), (DWORD)ARG(5), (DWORD)ARG(6), (DWORD)ARG(7),
                          (DWORD)ARG(8), (DWORD)ARG(9), (DWORD)ARG(10),
                          (DWORD)ARG(11), (DWORD)ARG(12), ARGP(13, char));
    uint32_t id = h2i(f);
    if (f && !id) DeleteObject(f);
    RET(id); STDRET(14);
}

static void imp_SetBkMode(void) {
    RET(SetBkMode((HDC)i2h(ARG(0)), (int)ARG(1))); STDRET(2);
}

static void imp_SetTextColor(void) {
    RET(SetTextColor((HDC)i2h(ARG(0)), (COLORREF)ARG(1))); STDRET(2);
}

static void imp_GetTextExtentPoint32A(void) {
    SIZE* s = ARGP(3, SIZE);
    RET(GetTextExtentPoint32A((HDC)i2h(ARG(0)), ARGP(1, char), (int)ARG(2), s));
    STDRET(4);
}

static void imp_TextOutA(void) {
    BOOL ok = TextOutA((HDC)i2h(ARG(0)), (int)ARG(1), (int)ARG(2),
                       ARGP(3, char), (int)ARG(4));
    RET(ok); STDRET(5);
}

/* The bridge consults this before the generated table, so these win. */
/* ------------------------------------------------- USER32 windows and messages

 * The game creates its own window class and window, pumps its own message loop
 * and shows its own loading dialog. All of that has to be real, because the
 * window procedure it registers is LIFTED CODE: a target VA that the host has
 * to call back into whenever Windows delivers a message.
 *
 * The bridge is win_trampoline(): one real WNDPROC registered for every class
 * the game creates, which looks the target procedure up per window and calls it
 * through the simulated stack. GWLP_USERDATA is not usable for that -- the game
 * uses it itself -- so the mapping lives in a small table.
 *
 * 32-bit struct layouts that matter here (the host's differ, so none of these
 * can be memcpy'd):
 *   WNDCLASSA    style, lpfnWndProc, cbClsExtra, cbWndExtra, hInstance, hIcon,
 *                hCursor, hbrBackground, lpszMenuName, lpszClassName   = 40
 *   WNDCLASSEXA  cbSize first, hIconSm last                            = 48
 *   MSG          hwnd, message, wParam, lParam, time, pt.x, pt.y       = 28
 */
#define MSG32_SIZE 28

/*
 * Per window: the lifted procedure, and the style the GAME asked for.
 *
 * The host window is deliberately not created with that style -- a WS_POPUP
 * full-screen window sits at the origin on top of everything, which is not
 * what anyone wants out of a bring-up. But the game reads its own style back
 * with GetWindowLongA(GWL_STYLE) and branches on it, and handing it the
 * windowed style we substituted sent it down a path that dereferenced 0.
 *
 * So it is told what it asked for. This is the same bargain imp_GetWindowRect
 * already makes: the window the game believes it has is full-screen at the
 * origin, and the one on screen is an ordinary titled window.
 */
static struct { HWND h; uint32_t proc, style, ex_style; } g_winproc[64];
static unsigned g_winproc_n = 0;

static uint32_t win_target_proc(HWND h) {
    for (unsigned i = 0; i < g_winproc_n; i++)
        if (g_winproc[i].h == h) return g_winproc[i].proc;
    return 0;
}
static void win_bind(HWND h, uint32_t proc) {
    for (unsigned i = 0; i < g_winproc_n; i++)
        if (g_winproc[i].h == h) { g_winproc[i].proc = proc; return; }
    if (g_winproc_n < 64) { g_winproc[g_winproc_n].h = h;
                            g_winproc[g_winproc_n++].proc = proc; }
}

static void win_bind_style(HWND h, uint32_t style, uint32_t ex_style) {
    for (unsigned i = 0; i < g_winproc_n; i++)
        if (g_winproc[i].h == h) {
            g_winproc[i].style = style;
            g_winproc[i].ex_style = ex_style;
            return;
        }
}
/* The style the game set, or 0 if this window is not one of its own. */
static uint32_t win_style(HWND h, int ex) {
    for (unsigned i = 0; i < g_winproc_n; i++)
        if (g_winproc[i].h == h)
            return ex ? g_winproc[i].ex_style : g_winproc[i].style;
    return 0;
}

/* The class name -> target procedure map, filled by RegisterClass(Ex)A and read
 * by CreateWindowExA, because a window's procedure comes from its class. */
static struct { char name[64]; uint32_t proc; } g_class[32];
static unsigned g_class_n = 0;

static void class_bind(const char* name, uint32_t proc) {
    for (unsigned i = 0; i < g_class_n; i++)
        if (!strcmp(g_class[i].name, name)) { g_class[i].proc = proc; return; }
    if (g_class_n < 32) {
        snprintf(g_class[g_class_n].name, sizeof(g_class[0].name), "%s", name);
        g_class[g_class_n++].proc = proc;
    }
}
static uint32_t class_proc(const char* name) {
    for (unsigned i = 0; i < g_class_n; i++)
        if (!strcmp(g_class[i].name, name)) return g_class[i].proc;
    return 0;
}

/*
 * Messages whose lParam is a POINTER cannot be passed through.
 *
 * WM_NCCREATE and WM_CREATE carry a CREATESTRUCTA*, and it is a HOST pointer --
 * truncating it to 32 bits and handing it to the game gave its window procedure
 * 0x953FD330 to dereference. Nothing from the host address space may be visible
 * to the target; this is the same rule that WIN32_FIND_DATAA broke.
 *
 * CREATESTRUCTA in the 32-bit ABI is twelve dwords:
 *   +00 lpCreateParams  +04 hInstance  +08 hMenu    +0C hwndParent
 *   +10 cy              +14 cx         +18 y        +1C x
 *   +20 style           +24 lpszName   +28 lpszClass +2C dwExStyle
 *
 * The two string fields are the interesting part: the game passed those
 * pointers INTO CreateWindowExA as target addresses, so the originals are what
 * belong here, not the host copies Windows echoes back. They are kept aside at
 * the call.
 */
static struct {
    uint32_t name, cls, params, style, ex_style;
} g_pending_create;

/*
 * The translation has to work in BOTH directions. A window procedure normally
 * ends by handing the message to DefWindowProcA unchanged -- including the
 * lParam it was given, which is now the target CREATESTRUCT. Passing that on
 * had USER32 dereference 0xFFFFFFFF903FD710, our own buffer address
 * sign-extended. So the pairing is remembered for the duration of the message
 * and undone on the way back out.
 */
static LPARAM   g_msg_host_lp;
static uint32_t g_msg_target_lp;

int host_width(void);            /* recomp_runtime.c */
int host_height(void);
int host_uses_scripted_input(void);
void* win_main_hwnd(void);
void ddraw_mouse_client(long x, long y, long wheel, unsigned buttons);
void ddraw_mouse_client_release(void);

/* Only the interactive main window may confine the desktop pointer. */
static HWND cursor_owner;
static RECT cursor_bounds;

static void win_release_cursor(HWND h) {
    if (cursor_owner != h) return;
    RECT active;
    if (GetClipCursor(&active) && EqualRect(&active, &cursor_bounds))
        ClipCursor(NULL);
    cursor_owner = NULL;
    fprintf(stderr, "[mouse] fullscreen clip released\n");
}

static void win_update_cursor(HWND h, UINT m, WPARAM w) {
    if (!focom_mode.fullscreen) return;
    switch (m) {
    case WM_KILLFOCUS: case WM_CANCELMODE: case WM_CLOSE:
    case WM_DESTROY: case WM_NCDESTROY:
        win_release_cursor(h);
        return;
    case WM_ACTIVATEAPP: case WM_SHOWWINDOW:
        if (!w) { win_release_cursor(h); return; }
        break;
    case WM_ACTIVATE:
        if (LOWORD(w) == WA_INACTIVE) { win_release_cursor(h); return; }
        break;
    case WM_MOUSEMOVE:
        if (cursor_owner == h) return;
        break;
    case WM_SETFOCUS: case WM_WINDOWPOSCHANGED: case WM_SIZE: case WM_DISPLAYCHANGE:
        break;
    default:
        return;
    }
    RECT rect;
    if (GetForegroundWindow() != h || GetFocus() != h || IsIconic(h) ||
        !IsWindowVisible(h) || !GetClientRect(h, &rect) || IsRectEmpty(&rect)) {
        win_release_cursor(h);
        return;
    }
    /* Constrain to the presented image, excluding any letterbox bars. */
    int width = focom_mode.width ? focom_mode.width : host_width();
    int height = focom_mode.height ? focom_mode.height : host_height();
    rect = host_fit_viewport(rect, width, height);
    POINT origin = {0, 0};
    if (!ClientToScreen(h, &origin)) { win_release_cursor(h); return; }
    OffsetRect(&rect, origin.x, origin.y);
    if (!IntersectRect(&rect, &rect, host_output_rect())) { win_release_cursor(h); return; }
    if (cursor_owner == h && EqualRect(&cursor_bounds, &rect)) return;
    if (ClipCursor(&rect)) {
        cursor_bounds = rect;
        cursor_owner = h;
        fprintf(stderr, "[mouse] fullscreen clip %ld,%ld..%ld,%ld\n",
                rect.left, rect.top, rect.right, rect.bottom);
    }
}

static void win_client_mouse(HWND h, UINT message, WPARAM w, LPARAM l) {
    static int tracking_leave;
    switch (message) {
    case WM_MOUSELEAVE:
        tracking_leave = 0;
        ddraw_mouse_client_release();
        return;
    case WM_CANCELMODE:
    case WM_CAPTURECHANGED:
    case WM_KILLFOCUS:
    case WM_NCDESTROY:
        if (tracking_leave) {
            TRACKMOUSEEVENT tracking = {sizeof(tracking), TME_CANCEL | TME_LEAVE, h, 0};
            TrackMouseEvent(&tracking);
            tracking_leave = 0;
        }
        ddraw_mouse_client_release();
        return;
    case WM_MOUSEMOVE:
    case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_LBUTTONDBLCLK:
    case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_RBUTTONDBLCLK:
    case WM_MBUTTONDOWN: case WM_MBUTTONUP: case WM_MBUTTONDBLCLK:
    case WM_XBUTTONDOWN: case WM_XBUTTONUP: case WM_XBUTTONDBLCLK:
    case WM_MOUSEWHEEL:
        break;
    default:
        return;
    }

    if (GetForegroundWindow() != h) return;
    RECT client;
    if (!GetClientRect(h, &client) || IsRectEmpty(&client)) return;
    if (host_fit_game_window()) client = host_fit_viewport(client, host_width(), host_height());
    POINT point = {GET_X_LPARAM(l), GET_Y_LPARAM(l)};
    long wheel = 0;
    if (message == WM_MOUSEWHEEL) {
        if (!ScreenToClient(h, &point)) return;
        wheel = GET_WHEEL_DELTA_WPARAM(w);
    }
    RECT canvas = client;
    if (focom_mode.horizontal > 1.0f) {
        canvas = host_fit_viewport(client, 4, 3);
        if (!focom_world_input()) client = canvas;
    }
    if (!PtInRect(&client, point)) {
        ddraw_mouse_client_release();
        return;
    }
    if (!tracking_leave) {
        TRACKMOUSEEVENT tracking = {sizeof(tracking), TME_LEAVE, h, 0};
        tracking_leave = TrackMouseEvent(&tracking) != FALSE;
    }

    /* The game scales DirectInput motion from its 640x480 reference space
     * to the selected render size. Map the client back to those device units. */
    long x = MulDiv(point.x - canvas.left, 5 * 640,
                    4 * (canvas.right - canvas.left));
    long y = MulDiv(point.y - client.top, 5 * 480,
                    4 * (client.bottom - client.top));
    unsigned buttons = 0;
    if (w & MK_LBUTTON) buttons |= 1u;
    if (w & MK_RBUTTON) buttons |= 2u;
    if (w & MK_MBUTTON) buttons |= 4u;
    if (w & MK_XBUTTON1) buttons |= 8u;
    ddraw_mouse_client(x, y, wheel, buttons);
}

static uint32_t create_struct_to_target(const CREATESTRUCTA* cs) {
    static uint32_t buf;                 /* one window at a time is created */
    if (!buf) buf = crt_alloc(0x30);
    if (!buf) return 0;
    MEM32(buf + 0x00) = g_pending_create.params;
    MEM32(buf + 0x04) = 0x00400000u;                  /* hInstance: the image */
    MEM32(buf + 0x08) = h2i(cs->hMenu);
    MEM32(buf + 0x0C) = h2i(cs->hwndParent);
    MEM32(buf + 0x10) = (uint32_t)cs->cy;
    MEM32(buf + 0x14) = (uint32_t)cs->cx;
    MEM32(buf + 0x18) = (uint32_t)cs->y;
    MEM32(buf + 0x1C) = (uint32_t)cs->x;
    MEM32(buf + 0x20) = g_pending_create.style;
    MEM32(buf + 0x24) = g_pending_create.name;
    MEM32(buf + 0x28) = g_pending_create.cls;
    MEM32(buf + 0x2C) = g_pending_create.ex_style;
    return buf;
}

static LRESULT CALLBACK win_trampoline(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_DISPLAYCHANGE) host_check_display_change();
    if (m == WM_WINDOWPOSCHANGING) {
        LRESULT result = DefWindowProcA(h, m, w, l);
        host_limit_output(h, (WINDOWPOS*)l);
        return result;
    }
    if (h == (HWND)win_main_hwnd() && !host_uses_scripted_input()) {
        win_update_cursor(h, m, w);
        if (m == WM_SETCURSOR && LOWORD(l) == HTCLIENT && GetForegroundWindow() == h) {
            SetCursor(NULL);
            return TRUE;
        }
        win_client_mouse(h, m, w, l);
    }
    uint32_t va = win_target_proc(h);
    if (!va && m == WM_NCCREATE) {
        /* The binding cannot exist before CreateWindowEx returns, so the first
         * few messages arrive unbound; fall back to the class of the window
         * being created. */
        char cn[64] = {0};
        GetClassNameA(h, cn, sizeof(cn));
        va = class_proc(cn);
        if (va) win_bind(h, va);
    }
    if (m == WM_MOUSEMOVE || m == WM_LBUTTONDOWN || m == WM_LBUTTONUP) {
        static unsigned n;
        if (n++ < 12)
            fprintf(stderr, "[wp] msg 0x%04X l=%08X hwnd=%p va=0x%08X\n",
                    m, (uint32_t)l, (void*)h, va);
    }
    recomp_func_t f = va ? recomp_lookup(va) : NULL;
    if (!f) return DefWindowProcA(h, m, w, l);

    /* Windows can call this back while the machine is released (a message
     * dispatched from inside GetMessageA, or host_pump after the entry point
     * returned), so the trampoline claims it. Nested claims are free. */
    mach_enter();
    uint32_t lp = (uint32_t)l;
    if ((m == WM_NCCREATE || m == WM_CREATE) && l)
        lp = create_struct_to_target((const CREATESTRUCTA*)l);
    LPARAM   save_host_lp = g_msg_host_lp;
    uint32_t save_target_lp = g_msg_target_lp;
    g_msg_host_lp = l;
    g_msg_target_lp = lp;
    uint32_t save_esp = g_esp, save_fn = g_cur_func;
    uint32_t r = call_lifted_stdcall4(f, h2i(h), m, (uint32_t)w, lp);
    g_cur_func = save_fn;
    if (g_esp != save_esp) {
        fprintf(stderr, "[user32] wndproc 0x%08X msg 0x%04X left esp at "
                        "0x%08X, expected 0x%08X\n", va, m, g_esp, save_esp);
        g_esp = save_esp;
    }
    g_msg_host_lp = save_host_lp;
    g_msg_target_lp = save_target_lp;
    mach_leave();
    return (LRESULT)(int32_t)r;
}

/*
 * The game's main window, and why the host has to know about it.
 *
 * There are two windows. The host makes one at startup, because something has
 * to exist before the game does anything, and the game then makes its own
 * through CreateWindowExA -- bound here to its real window procedure through
 * win_trampoline. Windows delivers WM_MOUSEMOVE and WM_LBUTTONDOWN to whatever
 * window the pointer is over, and that is the host's, whose procedure does not
 * know the game exists. Pixels went to one window and input to the other.
 *
 * Presenting into the game's window instead was tried and is much worse: the
 * window belongs to the thread that created it, cross-thread GDI to it dropped
 * the frame rate from 3,000 presents a run to 39, and the ShowWindow needed to
 * make it visible SENDS a message and blocks on that thread's pump.
 *
 * So the host window keeps the pixels and forwards the input. This is the
 * handle pair it needs.
 */
static HWND     g_win_main;
static uint32_t g_win_main_proc;

static void win_main_set(HWND h, uint32_t proc) {
    g_win_main = h;
    g_win_main_proc = proc;
    extern void host_create_drawable(HWND);
    host_create_drawable(h);
}

void* win_main_hwnd(void) { return (void*)g_win_main; }

uint32_t win_main(uint32_t* target_hwnd) {
    if (target_hwnd) *target_hwnd = g_win_main ? h2i(g_win_main) : 0;
    return g_win_main_proc;
}

static void u32_RegisterClassA(void) {
    uint32_t c = ARG(0);
    if (!c) { RET(0); STDRET(1); return; }
    uint32_t nameva = MEM32(c + 36);
    const char* name = nameva ? (const char*)(uintptr_t)ADDR(nameva) : "";
    class_bind(name, MEM32(c + 4));
    WNDCLASSA wc;
    memset(&wc, 0, sizeof(wc));
    wc.style = MEM32(c + 0);
    wc.lpfnWndProc = win_trampoline;
    wc.cbClsExtra = (int)MEM32(c + 8);
    wc.cbWndExtra = (int)MEM32(c + 12);
    wc.hInstance = GetModuleHandleA(NULL);
    wc.hCursor = LoadCursorA(NULL, (LPCSTR)IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = name;
    if (g_shim_trace)
        fprintf(stderr, "[user32] RegisterClassA(\"%s\") proc=0x%08X\n",
            name, MEM32(c + 4));
    RET((uint32_t)RegisterClassA(&wc)); STDRET(1);
}
static void u32_RegisterClassExA(void) {
    uint32_t c = ARG(0);
    if (!c) { RET(0); STDRET(1); return; }
    uint32_t nameva = MEM32(c + 40);
    const char* name = nameva ? (const char*)(uintptr_t)ADDR(nameva) : "";
    class_bind(name, MEM32(c + 8));
    WNDCLASSEXA wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.style = MEM32(c + 4);
    wc.lpfnWndProc = win_trampoline;
    wc.cbClsExtra = (int)MEM32(c + 12);
    wc.cbWndExtra = (int)MEM32(c + 16);
    wc.hInstance = GetModuleHandleA(NULL);
    wc.hCursor = LoadCursorA(NULL, (LPCSTR)IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = name;
    fprintf(stderr, "[user32] RegisterClassExA(\"%s\") proc=0x%08X\n",
            name, MEM32(c + 8));
    RET((uint32_t)RegisterClassExA(&wc)); STDRET(1);
}
static void u32_CreateWindowExA(void) {
    const char* cls = ARG(1) ? (const char*)(uintptr_t)ADDR(ARG(1)) : "";
    const char* title = ARG(2) ? (const char*)(uintptr_t)ADDR(ARG(2)) : "";
    /* WS_POPUP full-screen windows land at the origin on top of everything, so
     * the style is forced to an ordinary titled window, the same decision
     * host_create_window() already made for the splash. */
    int main_window = !ARG(8) && !strcmp(cls, "GamePPSysBaseWindowClass");
    int fullscreen = main_window && focom_mode.fullscreen;
    DWORD style = fullscreen ? (WS_POPUP | WS_CLIPCHILDREN | (ARG(3) & WS_VISIBLE))
                             : (ARG(3) & ~(DWORD)WS_POPUP) | WS_OVERLAPPEDWINDOW;
    /* Kept for the CREATESTRUCT the game's own procedure is about to be
     * handed: these are target addresses, and Windows would echo back host
     * copies of the strings. */
    g_pending_create.ex_style = ARG(0);
    g_pending_create.cls = ARG(1);
    g_pending_create.name = ARG(2);
    g_pending_create.style = ARG(3);
    g_pending_create.params = ARG(11);
    /*
     * And the size is corrected, for the same reason the style is.
     *
     * The game sizes this window for the exclusive full-screen mode it is
     * about to set -- measured at 1355x656 on this display -- and then renders
     * 640x480 into it, so windowed the frames come out stretched across a
     * window twice their size. A top-level window therefore gets a client
     * area of exactly the render surface, which is what the mode asked for,
     * and AdjustWindowRect turns that into the outer size an ordinary titled
     * style needs. Centred, like host_create_window does.
     *
     * Child windows are left alone: their coordinates mean something to the
     * parent.
     */
    int px = (int)ARG(4), py = (int)ARG(5);
    int pw = (int)ARG(6), ph = (int)ARG(7);
    if (fullscreen) {
        const RECT *monitor = host_output_rect();
        px = monitor->left; py = monitor->top;
        pw = monitor->right - px; ph = monitor->bottom - py;
    } else if (!ARG(8)) {
        RECT want = {0, 0, host_width(), host_height()};
        if (main_window && focom_mode.width) {
            want.right = focom_mode.width;
            want.bottom = focom_mode.height;
        }
        if (main_window && host_fit_game_window()) {
            RECT chrome = {0};
            AdjustWindowRectEx(&chrome, style, FALSE, ARG(0));
            const RECT* monitor = host_output_rect();
            RECT available = {0, 0, monitor->right - monitor->left - (chrome.right - chrome.left),
                              monitor->bottom - monitor->top - (chrome.bottom - chrome.top)};
            RECT fit = host_fit_viewport(available, want.right, want.bottom);
            want.right = fit.right - fit.left;
            want.bottom = fit.bottom - fit.top;
        }
        AdjustWindowRectEx(&want, style, FALSE, ARG(0));
        pw = want.right - want.left;
        ph = want.bottom - want.top;
        host_center_output(&px, &py, &pw, &ph);
    }
    HWND h = CreateWindowExA(ARG(0), cls, title, style,
                             px, py, pw, ph,
                             ARG(8) ? i2h(ARG(8)) : NULL, NULL,
                             GetModuleHandleA(NULL), NULL);
    fprintf(stderr, "[user32] CreateWindowExA(\"%s\", \"%s\") -> %p\n",
            cls, title, (void*)h);
    if (!h) { RET(0); STDRET(12); return; }
    uint32_t proc = class_proc(cls);
    if (proc) win_bind(h, proc);
    else win_bind(h, 0);                 /* still record it, for the style */
    win_bind_style(h, ARG(3), ARG(0));
    /* Remember the game's main window so the host's own window can forward
     * input to its procedure. See win_main() and host_input(). */
    if (proc && !ARG(8)) win_main_set(h, proc);
    if (main_window) {
        RECT actual;
        GetWindowRect(h, &actual);
        fprintf(stderr, "[display] %s window=%ld,%ld %ldx%ld\n",
                fullscreen ? "borderless" : "windowed", actual.left, actual.top,
                actual.right-actual.left, actual.bottom-actual.top);
    }
    RET(h2i(h)); STDRET(12);
}
static void u32_DefWindowProcA(void) {
    /* Hand back the host pointer if this is the lParam we translated on the
     * way in; anything else is the game's own value and passes through. */
    LPARAM lp = (ARG(3) && ARG(3) == g_msg_target_lp) ? g_msg_host_lp
                                                      : (LPARAM)(int32_t)ARG(3);
    RET((uint32_t)(int32_t)DefWindowProcA(i2h(ARG(0)), ARG(1),
                                          (WPARAM)ARG(2), lp));
    STDRET(4);
}
/*
 * Both logged unconditionally, and there are only a handful of calls. The
 * game makes TWO windows -- a fullscreen CreateDialogParamA(101) loading
 * panel and then its real CreateWindowExA one -- and which of them gets
 * hidden, and when, is the difference between one window on screen and two.
 *
 * ShowWindow SENDS WM_SHOWWINDOW, so calling it on a window owned by another
 * thread blocks until that thread pumps. The panel belongs to the main
 * thread, which is inside lifted code from the entry point until the game
 * exits -- so a hide arriving from a Ronin worker would deadlock, and
 * ShowWindowAsync is the only safe form for one.
 */
static void u32_DestroyWindow(void) {
    fprintf(stderr, "[user32] DestroyWindow(%p) t%lu\n",
            (void*)i2h(ARG(0)), GetCurrentThreadId());
    RET(DestroyWindow(i2h(ARG(0))) ? 1 : 0); STDRET(1);
}
static void u32_ShowWindow(void) {
    HWND h = i2h(ARG(0));
    DWORD owner = GetWindowThreadProcessId(h, NULL);
    int cross = owner && owner != GetCurrentThreadId();
    fprintf(stderr, "[user32] ShowWindow(%p, %u) t%lu owner t%lu%s\n",
            (void*)h, ARG(1), GetCurrentThreadId(), owner,
            cross ? " CROSS-THREAD, posted" : "");
    /* Posted rather than sent when it is someone else's window: the send
     * would wait for a pump that may never come. */
    RET((cross ? ShowWindowAsync(h, (int)ARG(1))
               : ShowWindow(h, (int)ARG(1))) ? 1 : 0);
    STDRET(2);
}
static void u32_UpdateWindow(void)  { RET(UpdateWindow(i2h(ARG(0))) ? 1 : 0); STDRET(1); }
static void u32_IsWindow(void)      { RET(IsWindow(i2h(ARG(0))) ? 1 : 0); STDRET(1); }
static void u32_IsIconic(void)      { RET(IsIconic(i2h(ARG(0))) ? 1 : 0); STDRET(1); }
static void u32_IsWindowVisible(void){ RET(IsWindowVisible(i2h(ARG(0))) ? 1 : 0); STDRET(1); }
static void u32_GetParent(void)     { RET(h2i(GetParent(i2h(ARG(0))))); STDRET(1); }
static void u32_SetParent(void)     { RET(h2i(SetParent(i2h(ARG(0)), i2h(ARG(1))))); STDRET(2); }
static void u32_SetWindowTextA(void) {
    const char* t = ARG(1) ? (const char*)(uintptr_t)ADDR(ARG(1)) : "";
    RET(SetWindowTextA(i2h(ARG(0)), t) ? 1 : 0); STDRET(2);
}
static void u32_SetWindowPos(void) {
    HWND window = i2h(ARG(0));
    int x = (int)ARG(2), y = (int)ARG(3);
    if (!(ARG(6) & SWP_NOMOVE) && !(GetWindowLongPtrA(window, GWL_STYLE) & WS_CHILD)) {
        const RECT* output = host_output_rect();
        x += output->left;
        y += output->top;
    }
    RET(SetWindowPos(window, ARG(1) ? i2h(ARG(1)) : NULL,
                     x, y, (int)ARG(4), (int)ARG(5), ARG(6)) ? 1 : 0);
    STDRET(7);
}
/*
 * GWLP_WNDPROC and GWLP_HINSTANCE are the two indices that must not pass
 * through: the real answers are win_trampoline and the host module, neither of
 * which the game may see. It gets its OWN procedure VA and its own image base,
 * which is what it put there.
 *
 * SetWindowLongA(GWLP_WNDPROC) is subclassing: rebind the window to the new
 * target procedure and leave the host trampoline installed, then report the
 * previous target VA so a subclass chain still works.
 */
static void u32_GetWindowLongA(void) {
    int idx = (int)ARG(1);
    HWND h = i2h(ARG(0));
    if (idx == GWLP_WNDPROC)   { RET(win_target_proc(h)); STDRET(2); return; }
    if (idx == GWLP_HINSTANCE) { RET(0x00400000u);        STDRET(2); return; }
    if (idx == GWL_STYLE || idx == GWL_EXSTYLE) {
        uint32_t s = win_style(h, idx == GWL_EXSTYLE);
        if (s) { RET(s); STDRET(2); return; }
    }
    uint32_t v = (uint32_t)GetWindowLongA(h, idx);
    RET(v); STDRET(2);
}
static void u32_SetWindowLongA(void) {
    int idx = (int)ARG(1);
    HWND h = i2h(ARG(0));
    if (idx == GWLP_WNDPROC) {
        uint32_t prev = win_target_proc(h);
        win_bind(h, ARG(2));
        RET(prev); STDRET(3); return;
    }
    if (idx == GWLP_HINSTANCE) { RET(0x00400000u); STDRET(3); return; }
    if (idx == GWL_STYLE || idx == GWL_EXSTYLE) {
        /* Record it and report the old one; the host window keeps the style
         * that keeps it on screen as a window. */
        uint32_t prev = win_style(h, idx == GWL_EXSTYLE);
        if (idx == GWL_STYLE) win_bind_style(h, ARG(2), win_style(h, 1));
        else                  win_bind_style(h, win_style(h, 0), ARG(2));
        RET(prev); STDRET(3); return;
    }
    RET((uint32_t)SetWindowLongA(h, idx, (LONG)ARG(2))); STDRET(3);
}
static void u32_GetClientRect(void) {
    RECT r = {0, 0, 0, 0};
    GetClientRect(i2h(ARG(0)), &r);
    if (ARG(1)) { uint32_t o = ARG(1);
        MEM32(o) = (uint32_t)r.left; MEM32(o + 4) = (uint32_t)r.top;
        MEM32(o + 8) = (uint32_t)r.right; MEM32(o + 12) = (uint32_t)r.bottom; }
    RET(1); STDRET(2);
}
static void u32_ClientToScreen(void) {
    POINT p = {0, 0};
    if (ARG(1)) { p.x = (LONG)MEM32(ARG(1)); p.y = (LONG)MEM32(ARG(1) + 4); }
    ClientToScreen(i2h(ARG(0)), &p);
    if (ARG(1)) { MEM32(ARG(1)) = (uint32_t)p.x; MEM32(ARG(1) + 4) = (uint32_t)p.y; }
    RET(1); STDRET(2);
}
/* The window supplies pointer input to the guest device. The guest mouse
 * manager's SetCursorPos would move the desktop pointer and feed that move
 * back into the device. Its own cursor position is already updated. */
static void u32_SetCursorPos(void) { RET(1); STDRET(2); }
static LPCSTR window_property_name(uint32_t name) {
    return name <= UINT16_MAX ? (LPCSTR)(uintptr_t)name : (LPCSTR)(uintptr_t)ADDR(name);
}
static void u32_GetPropA(void) {
    RET((uint32_t)(uintptr_t)GetPropA(i2h(ARG(0)), window_property_name(ARG(1))));
    STDRET(2);
}
static void u32_SetPropA(void) {
    /* Property data is opaque to Windows and can be a guest object pointer. */
    RET(SetPropA(i2h(ARG(0)), window_property_name(ARG(1)),
                 (HANDLE)(uintptr_t)ARG(2)) ? 1 : 0);
    STDRET(3);
}
/* WINDOWPLACEMENT has no pointers; length, flags, showCmd, 2 POINTs, 1 RECT. */
static void u32_GetWindowPlacement(void) {
    WINDOWPLACEMENT wp;
    memset(&wp, 0, sizeof(wp));
    wp.length = sizeof(wp);
    BOOL ok = GetWindowPlacement(i2h(ARG(0)), &wp);
    if (ARG(1)) memcpy((void*)(uintptr_t)ADDR(ARG(1)), &wp, sizeof(wp));
    RET(ok ? 1 : 0); STDRET(2);
}
static void u32_SetWindowPlacement(void) {
    WINDOWPLACEMENT wp;
    memset(&wp, 0, sizeof(wp));
    if (ARG(1)) memcpy(&wp, (void*)(uintptr_t)ADDR(ARG(1)), sizeof(wp));
    wp.length = sizeof(wp);
    RET(SetWindowPlacement(i2h(ARG(0)), &wp) ? 1 : 0); STDRET(2);
}

/* --- the message loop. MSG is 28 bytes in the target, not the host's 48. --- */
static void msg_out(uint32_t va, const MSG* m) {
    if (!va) return;
    MEM32(va + 0)  = h2i(m->hwnd);
    MEM32(va + 4)  = m->message;
    MEM32(va + 8)  = (uint32_t)m->wParam;
    MEM32(va + 12) = (uint32_t)m->lParam;
    MEM32(va + 16) = m->time;
    MEM32(va + 20) = (uint32_t)m->pt.x;
    MEM32(va + 24) = (uint32_t)m->pt.y;
}
static void msg_in(uint32_t va, MSG* m) {
    memset(m, 0, sizeof(*m));
    if (!va) return;
    m->hwnd = i2h(MEM32(va + 0));
    m->message = MEM32(va + 4);
    m->wParam = (WPARAM)MEM32(va + 8);
    m->lParam = (LPARAM)(int32_t)MEM32(va + 12);
    m->time = MEM32(va + 16);
    m->pt.x = (LONG)MEM32(va + 20);
    m->pt.y = (LONG)MEM32(va + 24);
}
static void u32_GetMessageA(void) {
    MSG m;
    BOOL r = 0;      /* blocks until a message arrives */
    HWND hw = ARG(1) ? i2h(ARG(1)) : NULL;      /* sampled before releasing */
    uint32_t lo = ARG(2), hi = ARG(3);
    BLOCKING(r = GetMessageA(&m, hw, lo, hi));
    { static unsigned n; if (n++ < 4) fprintf(stderr, "[user32] GetMessageA #%u -> %d\n", n, r); }
    if (r > 0) msg_out(ARG(0), &m);
    RET((uint32_t)r); STDRET(4);
}
static void u32_PeekMessageA(void) {
    MSG m;
    BOOL r = PeekMessageA(&m, ARG(1) ? i2h(ARG(1)) : NULL, ARG(2), ARG(3), ARG(4));
    { static unsigned n; if (n++ < 4) fprintf(stderr, "[user32] PeekMessageA #%u -> %d\n", n, r); }
    if (r) msg_out(ARG(0), &m);
    RET(r ? 1 : 0); STDRET(5);
}
static void u32_TranslateMessage(void) {
    MSG m; msg_in(ARG(0), &m);
    RET(TranslateMessage(&m) ? 1 : 0); STDRET(1);
}
static void u32_DispatchMessageA(void) {
    MSG m; msg_in(ARG(0), &m);
    RET((uint32_t)(int32_t)DispatchMessageA(&m)); STDRET(1);
    /* Every KEY message, as well as the first four of anything. Whether a
     * posted WM_KEYDOWN actually reaches the pump is the difference between
     * "the game discards it" and "it never arrived", and those need opposite
     * fixes. */
    { static unsigned n, k;
      if (n++ < 4)
          fprintf(stderr, "[user32] DispatchMessageA #%u msg 0x%04X\n",
                  n, m.message);
      if (m.message >= 0x100 && m.message <= 0x112 && (host_uses_scripted_input() || k++ < 40))
          fprintf(stderr, "[user32] key msg 0x%04X wp=%08X lp=%08X hwnd=%p\n",
                  m.message, (unsigned)m.wParam, (unsigned)m.lParam,
                  (void*)m.hwnd); }
}
extern unsigned g_wait_scale;      /* --waitscale, crt_shims.c */

/*
 * MsgWaitForMultipleObjects, and the reason the game's first section ended.
 *
 * This used to pass nCount = 0 and no handle array -- "with no real worker
 * threads there is nothing else to wait on" -- and to read the timeout from
 * ARG(2), which is bWaitAll, not dwMilliseconds. Both were wrong, and the
 * first one wrong in the worst possible way, because the return value is a
 * position in the handle array:
 *
 *     WAIT_OBJECT_0 + n   a message arrived
 *     WAIT_OBJECT_0 + i   handle i signalled
 *     WAIT_TIMEOUT        neither
 *
 * With nCount = 0 "a message arrived" comes back as WAIT_OBJECT_0 + 0, which
 * is exactly what "handle 0 signalled" looks like. And handle 0, for every
 * Ronin thread, is its stop event: sub_00550F60 ticks the thread on
 * WAIT_TIMEOUT, pumps messages on anything else non-zero, and on plain zero
 * returns false, which its caller answers by clearing [thread+0xC] and
 * retiring the thread -- and a boot process lives exactly as long as its boot
 * thread. So the first stray mouse move ended the section, and the number of
 * frames it survived first (61, 68, 164 in different runs) was just how long it
 * took one message to arrive.
 *
 * Arguments are sampled before the machine is released -- see BLOCKING -- and
 * the handle array is copied, because MEM32 reads target memory that another
 * thread may be inside.
 */
static void u32_MsgWaitForMultipleObjects(void) {
    uint32_t n = ARG(0), pv = ARG(1), all = ARG(2), ms = ARG(3), flags = ARG(4);
    HANDLE h[MAXIMUM_WAIT_OBJECTS];
    if (n > MAXIMUM_WAIT_OBJECTS) n = MAXIMUM_WAIT_OBJECTS;
    for (uint32_t i = 0; i < n; i++) h[i] = i2h(MEM32(pv + i * 4));
    if (ms != INFINITE) {
        uint64_t scaled = (uint64_t)ms * g_wait_scale;
        ms = scaled > 0x7FFFFFFFu ? 0x7FFFFFFFu : (uint32_t)scaled;
    }
    uint32_t r = 0;
    BLOCKING(r = (uint32_t)MsgWaitForMultipleObjects(n, n ? h : NULL,
                                                    (BOOL)all, ms, flags));
    RET(r); STDRET(5);
}
static void u32_PostThreadMessageA(void) {
    RET(PostThreadMessageA(ARG(0), ARG(1), (WPARAM)ARG(2),
                           (LPARAM)(int32_t)ARG(3)) ? 1 : 0);
    STDRET(4);
}
/*
 * CreateDialogParamA. `ShowLoadingPanel` is the first directive that needs it,
 * and the dialog procedure is lifted code, so it goes through the same
 * trampoline. The template lives in our mapped copy of Focom.exe rather than in
 * a loaded module, so CreateDialogIndirectParam is the only form that can be
 * used -- see imp_LoadBitmapA for the same problem with bitmaps.
 */
void* g_panel_hwnd;              /* the loading panel, for --windows */

struct dialog_init {
    uint32_t proc;
    uint32_t param;
};

static INT_PTR CALLBACK dialog_trampoline(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_INITDIALOG) {
        const struct dialog_init* init = (const struct dialog_init*)l;
        win_bind(h, init->proc);
        l = (LPARAM)(int32_t)init->param;
    } else if (m != WM_WINDOWPOSCHANGING && !win_target_proc(h)) {
        return FALSE;
    }
    INT_PTR result = (INT_PTR)win_trampoline(h, m, w, l);
    if (m == WM_PAINT && h == g_panel_hwnd && IsWindowVisible(h))
        host_capture_loading_window(h);
    return result;
}

static void u32_CreateDialogParamA(void) {
    uint32_t tmpl = ARG(1), proc = ARG(3);
    uint32_t rsz = 0;
    const uint8_t* res = find_resource(5 /* RT_DIALOG */, tmpl, &rsz);
    if (!res) {
        fprintf(stderr, "[user32] CreateDialogParamA: no DIALOG resource %u\n", tmpl);
        RET(0); STDRET(5); return;
    }
    /* A visible template can show before CreateDialogIndirectParamA returns. */
    size_t style_offset = rsz >= 4 && res[2] == 0xFF && res[3] == 0xFF ? 12 : 0;
    if (rsz < style_offset + sizeof(DWORD)) { RET(0); STDRET(5); return; }
    DWORD dialog_style;
    memcpy(&dialog_style, res + style_offset, sizeof(dialog_style));
    BOOL show_after_placement = (dialog_style & WS_VISIBLE) && !(dialog_style & WS_CHILD);
    uint8_t* hidden_template = NULL;
    if (show_after_placement) {
        hidden_template = malloc(rsz);
        if (!hidden_template) { RET(0); STDRET(5); return; }
        memcpy(hidden_template, res, rsz);
        DWORD hidden_style = dialog_style & ~WS_VISIBLE;
        memcpy(hidden_template + style_offset, &hidden_style, sizeof(hidden_style));
        res = hidden_template;
    }
    /* Windows sends WM_INITDIALOG before returning the HWND. Bind the lifted
     * procedure in that callback so the original code can load the bitmap. */
    const struct dialog_init init = {proc, ARG(4)};
    HWND h = CreateDialogIndirectParamA(GetModuleHandleA(NULL),
                                        (LPCDLGTEMPLATE)res,
                                        ARG(2) ? i2h(ARG(2)) : NULL,
                                        dialog_trampoline, (LPARAM)&init);
    free(hidden_template);
    fprintf(stderr, "[user32] CreateDialogParamA(%u) proc=0x%08X -> %p\n",
            tmpl, proc, (void*)h);
    if (!h) { RET(0); STDRET(5); return; }
    /* Kept so --windows can say whether the loading panel is still up. It is
     * the first of the two windows the game makes and the one the ini's
     * HideLoadingPanel directive is supposed to take down. */
    g_panel_hwnd = h;
    if (show_after_placement) {
        RECT rect = {0};
        GetWindowRect(h, &rect);
        int x, y, width = rect.right - rect.left, height = rect.bottom - rect.top;
        host_center_output(&x, &y, &width, &height);
        SetWindowPos(h, NULL, x, y, width, height, SWP_NOZORDER | SWP_NOACTIVATE);
        ShowWindow(h, SW_SHOWNOACTIVATE);
    }
    RET(h2i(h)); STDRET(5);
}

/* ------------------------------------------------------------- threads

 * The game's startup creates a worker thread and then polls for it: acquire a
 * mutex, check a queue, release, WaitForSingleObject(..., 100), repeat. With the
 * thread not running, that loop never ends, and it is the last thing between
 * here and content being loaded.
 *
 * MSVC uses native per-thread registers, including flags and x87 shadows.
 * g_mach still protects shared guest objects, callbacks and the process-wide
 * trace ring. Nested callbacks stay on their owner and change only depth.
 * The compatibility build swaps registers only on the outermost transition.
 * A blocking wait must release every nested claim before another guest runs.
 */
#define MACH_STACK_BASE 0x08000000u      /* below the heap, above the image */
#define MACH_STACK_SIZE 0x00100000u      /* 1 MB each, as the main one is */
/* 32, not 8. The region runs to the heap at 0x10000000, which is room for
 * 128. Eight was enough until the install had its music: with Resource\Music
 * populated the streamer wants threads of its own, and the run died with
 * "CreateThread -- NOT run (too many threads)" before it drew a frame. */
#define MACH_MAX_THREADS 32

typedef struct {
    uint32_t eax, ecx, edx, ebx, esi, edi, ebp, esp;
    double   st[8];
    int64_t  st_i64[8];
    int      fp_top;
    uint16_t fpu_cw;
    uint32_t cur_func;
    int      depth;        /* nested claims: only the outermost swaps state */
    LARGE_INTEGER released_at;
    LONGLONG outside_ticks, lock_ticks;
    unsigned releases, yields, nested;
    int timer;
    LONGLONG entered_at;
    uint32_t fs_base;      /* each thread needs its OWN TIB: fs:[0] is the head
                            * of the SEH chain, and MSVC's prologues splice
                            * onto it. Sharing one means each thread unwinds
                            * through the other's frames. */
} mstate;

static CRITICAL_SECTION g_mach;
static volatile long    g_mach_waiters;   /* threads blocked in mach_enter */
static DWORD  g_mach_tls = TLS_OUT_OF_INDEXES;
static unsigned char g_stack_used[MACH_MAX_THREADS]; /* protected by g_mach */
static int g_measure_machine;
/* Protected by the outer guest claim. Attribute completed turns to the
 * frame in which they finish. Waiting by different threads can overlap. */
static DWORD g_presenter;
typedef struct {
    unsigned entries;
    LONGLONG held, max_wait;
} guest_turns;
static guest_turns g_background[2]; /* non-presenting guest threads, timers */
int           g_no_threads;              /* --nothreads: the old behaviour */

#ifdef FOCOM_THREAD_CPU
/* Native TLS persists through nested callbacks and blocking waits. Only the
 * first claim of a new worker needs the assigned guest stack and TIB. */
static void mach_save(mstate* m) { (void)m; }
static void mach_load(mstate* m) {
    if (!m->esp) return;
    g_esp = m->esp;
    g_fs_base = m->fs_base;
    g_fpu_cw = m->fpu_cw;
    m->esp = 0; /* Marks this stack as initialized. */
}
#else
static void mach_save(mstate* m) {
    m->eax = g_eax; m->ecx = g_ecx; m->edx = g_edx; m->ebx = g_ebx;
    m->esi = g_esi; m->edi = g_edi; m->ebp = g_ebp; m->esp = g_esp;
    memcpy(m->st, g_st, sizeof m->st);
    memcpy(m->st_i64, g_st_i64, sizeof m->st_i64);
    m->fp_top = g_fp_top; m->fpu_cw = g_fpu_cw; m->cur_func = g_cur_func;
    m->fs_base = g_fs_base;
}
static void mach_load(const mstate* m) {
    g_eax = m->eax; g_ecx = m->ecx; g_edx = m->edx; g_ebx = m->ebx;
    g_esi = m->esi; g_edi = m->edi; g_ebp = m->ebp; g_esp = m->esp;
    memcpy(g_st, m->st, sizeof g_st);
    memcpy(g_st_i64, m->st_i64, sizeof m->st_i64);
    g_fp_top = m->fp_top; g_fpu_cw = m->fpu_cw; g_cur_func = m->cur_func;
    g_fs_base = m->fs_base;
}

#endif

void mach_init(void) {
    InitializeCriticalSection(&g_mach);
    g_mach_tls = TlsAlloc();
    g_measure_machine = getenv("FOCOM_FRAME_TIMES") != NULL;
}

void mach_report_frame(unsigned frame, double ms_per_tick, int report) {
    if (!g_measure_machine || g_mach_tls == TLS_OUT_OF_INDEXES) return;
    mstate* m = (mstate*)TlsGetValue(g_mach_tls);
    if (!m) return;
    if (report)
        fprintf(stderr, "[machine-time] frame=%u thread=%lu releases=%u yields=%u outside=%.3f lock=%.3f ms\n",
                frame, GetCurrentThreadId(), m->releases, m->yields,
                m->outside_ticks * ms_per_tick, m->lock_ticks * ms_per_tick);
    if (report && g_presenter == GetCurrentThreadId())
        fprintf(stderr, "[guest-schedule] frame=%u nested=%u workers=%u worker_held_ms=%.4f worker_max_wait_ms=%.4f timers=%u timer_held_ms=%.4f timer_max_wait_ms=%.4f\n",
                frame, m->nested, g_background[0].entries, g_background[0].held * ms_per_tick,
                g_background[0].max_wait * ms_per_tick, g_background[1].entries,
                g_background[1].held * ms_per_tick, g_background[1].max_wait * ms_per_tick);
    memset(g_background, 0, sizeof g_background);
    g_presenter = GetCurrentThreadId();
    m->nested = 0;
    m->outside_ticks = m->lock_ticks = 0;
    m->releases = m->yields = 0;
}

/* Claim the machine for this thread, allocating its saved slot on first use. */
/*
 * Claims can NEST. Lifted code calls DispatchMessageA, Windows calls back into
 * win_trampoline, and the trampoline runs more lifted code -- all on one thread
 * that already owns the machine. A CRITICAL_SECTION lets that through, but
 * reloading the saved state on the inner claim would throw away the live
 * registers, so only the outermost claim swaps.
 */
int mach_depth(void) {
    if (g_mach_tls == TLS_OUT_OF_INDEXES) return -1;
    mstate* m = (mstate*)TlsGetValue(g_mach_tls);
    return m ? m->depth : -1;
}

void mach_enter(void) {
    if (g_mach_tls == TLS_OUT_OF_INDEXES) return;
    mstate* m = (mstate*)TlsGetValue(g_mach_tls);
    if (m && m->depth > 0) {
        ++m->depth;
        if (g_measure_machine) ++m->nested;
        return;
    }
    LARGE_INTEGER requested;
    if (g_measure_machine) QueryPerformanceCounter(&requested);
    InterlockedIncrement(&g_mach_waiters);
    EnterCriticalSection(&g_mach);
    InterlockedDecrement(&g_mach_waiters);
    if (!m) {
        /* First claim by this thread -- the main one, whose state is whatever
         * the runtime already set up. CAPTURE it rather than load: without a
         * slot of its own nothing restored the main thread's registers after a
         * worker ran, and it resumed on the worker's esp. */
        m = (mstate*)calloc(1, sizeof *m);
        if (!m) abort();
        mach_save(m);
        m->depth = 1;
        if (!TlsSetValue(g_mach_tls, m)) abort();
        return;
    }
    if (m->depth++ == 0) {
        if (g_measure_machine) {
            LARGE_INTEGER acquired;
            QueryPerformanceCounter(&acquired);
            LONGLONG wait = acquired.QuadPart - requested.QuadPart;
            if (m->released_at.QuadPart) {
                m->outside_ticks += requested.QuadPart - m->released_at.QuadPart;
                m->lock_ticks += wait;
                ++m->releases;
                m->released_at.QuadPart = 0;
            }
            if (g_presenter && GetCurrentThreadId() != g_presenter) {
                guest_turns *stats = &g_background[m->timer];
                ++stats->entries;
                if (wait > stats->max_wait) stats->max_wait = wait;
                m->entered_at = acquired.QuadPart;
            }
        }
        mach_load(m);
    }
}

/* Release it around a real block, saving what this thread was doing. */
void mach_leave(void) {
    if (g_mach_tls == TLS_OUT_OF_INDEXES) return;
    mstate* m = (mstate*)TlsGetValue(g_mach_tls);
    if (!m || m->depth <= 0) abort();
    if (--m->depth != 0) return;
    mach_save(m);
    if (g_measure_machine) {
        QueryPerformanceCounter(&m->released_at);
        if (m->entered_at) {
            g_background[m->timer].held += m->released_at.QuadPart - m->entered_at;
            m->entered_at = 0;
        }
    }
    LeaveCriticalSection(&g_mach);
}

/*
 * Hand the machine over, then take it back.
 *
 * Releasing the lock is not enough. A CRITICAL_SECTION makes no fairness
 * promise, so a thread that leaves and immediately re-enters can win it back
 * before the thread already blocked on it is even scheduled. The game's loading
 * loop calls Sleep(0) once per iteration while the mission process runs on
 * another thread, and that thread starved: the manager reaped it as finished
 * and the game exited having run one frame. Attaching a --calltrace made it go
 * away, which is the signature of a scheduling race.
 *
 * So if anyone was waiting, spin (yielding) until the waiter count drops --
 * proof that one of them got in -- before asking for it back. Bounded, because
 * a waiter that dies or never runs must not hang the yielder.
 */
void mach_yield(uint32_t sleep_ms) {
    if (g_measure_machine && g_mach_tls != TLS_OUT_OF_INDEXES) {
        mstate* m = (mstate*)TlsGetValue(g_mach_tls);
        if (m && m->depth == 1) ++m->yields;
    }
    long before = g_mach_waiters;
    mach_leave();
    if (sleep_ms) Sleep(sleep_ms);
    for (int spin = 0; before > 0 && g_mach_waiters >= before && spin < 200; spin++)
        if (!SwitchToThread()) Sleep(1);
    mach_enter();
}



typedef struct {
    recomp_func_t fn;
    uint32_t      param;
    uint32_t      stack_top;
    uint32_t      tib;
    int           movie;
} thread_arg;

int g_threadtrace = 0;   /* --threadtrace */

/* Timer stacks live for the lifetime of their slots. A worker owns its stack
 * only until its last guest instruction and register save have finished. */
static void release_worker_stack(const thread_arg* a) {
    uint32_t base = a->stack_top + 0x100 - MACH_STACK_SIZE;
    unsigned slot = (base - MACH_STACK_BASE) / MACH_STACK_SIZE;
    if (a->movie) host_end_movie_worker();
    crt_release(a->tib);
    if (VirtualFree((void*)(uintptr_t)base, 0, MEM_RELEASE))
        g_stack_used[slot] = 0;
}

static DWORD WINAPI lifted_thread(LPVOID p) {
    thread_arg* a = (thread_arg*)p;
    mstate state = {0};
    state.esp = a->stack_top;
    state.fpu_cw = 0x037F;
    state.fs_base = a->tib;
    if (!TlsSetValue(g_mach_tls, &state)) {
        EnterCriticalSection(&g_mach);
        release_worker_stack(a);
        LeaveCriticalSection(&g_mach);
        free(a);
        return 1;
    }

    mach_enter();                        /* loads m, so esp is this stack */
    PUSH32(g_esp, a->param);
    PUSH32(g_esp, RECOMP_RETADDR);
    a->fn();
    uint32_t rc = g_eax;
    fprintf(stderr, "[k32] thread %lu routine RETURNED (rc=%u)\n", GetCurrentThreadId(), rc);
    /* The interesting call path is the one that let the routine finish, and it
     * is gone by the time the process is reaped, so dump the ring here. */
    if (g_threadtrace) recomp_dump_trace("thread routine returned");
    mach_leave();

    TlsSetValue(g_mach_tls, NULL);
    EnterCriticalSection(&g_mach);
    release_worker_stack(a);
    LeaveCriticalSection(&g_mach);
    free(a);
    return rc;
}

/*
 * The multimedia timer, delivered.
 *
 * timeSetEvent used to return an id and never call anything back, with the
 * note that the callback is lifted code and the single machine state rules
 * out running it on a host thread. That was wrong: it is exactly what
 * CreateThread already does. A host thread with its own target stack, its own
 * TIB and its own saved machine state claims the machine, runs lifted code
 * and releases it, and the global lock serialises it against every other
 * thread the same way.
 *
 * It matters because iMUSE runs on this timer -- the exe carries the string
 * "iMUSE timer bug encountered, if you get sound this time, please note it in
 * the bug db." next to its timeSetEvent error paths -- so with no tick, the
 * music script never advances. Measured before this: the front end's story
 * and music state word at 0x00883CA8 never changed from STATE_NULL in a whole
 * run, through the opening screen and a click, and every one of its 63 states
 * is named in the exe.
 *
 * TimeProc is stdcall with five dwords: (uID, uMsg, dwUser, dw1, dw2).
 *
 * The period is the timeout on the cancellation event. It is measured from
 * the end of the last callback and is subject to host scheduler granularity.
 */
#include "audio_profile.h"
#define MM_TIMER_MAX 8

typedef struct {
    recomp_func_t fn;
    uint32_t id, user, period, proc;
    int      periodic;
    HANDLE stop;
    mstate state;
} mm_timer;

static mm_timer* g_mm_timer[MM_TIMER_MAX];
static volatile LONG g_mm_timer_waiters;

void mm_timer_yield_pending(void) {
    /* iMUSE polls timeGetTime while waiting for a tick. Give a due timer a
     * turn on the guest machine before this polling thread reads the clock. */
    if (g_mm_timer_waiters > 0 && mach_depth() == 1) mach_yield(0);
}

/* One target stack and TIB, laid out the way k32_CreateThread lays out its
 * own. Returns 0 if there is no room left. */
static uint32_t mach_stack_new(uint32_t* tib_out) {
    unsigned n = 0;
    while (n < MACH_MAX_THREADS && g_stack_used[n]) ++n;
    if (n >= MACH_MAX_THREADS) return 0;
    uint32_t base = MACH_STACK_BASE + (uint32_t)n * MACH_STACK_SIZE;
    if (!VirtualAlloc((void*)(uintptr_t)base, MACH_STACK_SIZE,
                      MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE))
        return 0;
    uint32_t tib = crt_alloc(0x1000);
    if (!tib) {
        VirtualFree((void*)(uintptr_t)base, 0, MEM_RELEASE);
        return 0;
    }
    g_stack_used[n] = 1;
    memset((void*)(uintptr_t)ADDR(tib), 0, 0x1000);
    MEM32(tib + 0x00) = 0xFFFFFFFFu;                 /* SEH: end of chain */
    MEM32(tib + 0x04) = base + MACH_STACK_SIZE;      /* stack base */
    MEM32(tib + 0x08) = base;                        /* stack limit */
    MEM32(tib + 0x18) = tib;
    *tib_out = tib;
    return base + MACH_STACK_SIZE - 0x100;
}

static DWORD WINAPI mm_timer_thread(LPVOID p) {
    mm_timer* t = (mm_timer*)p;
    BOOL has_state = TlsSetValue(g_mach_tls, &t->state);
    int measure = getenv("FOCOM_TRACE_MUSIC") != NULL;
    while (has_state && WaitForSingleObject(t->stop, t->period) == WAIT_TIMEOUT) {
        DWORD due = measure ? GetTickCount() : 0;
        InterlockedIncrement(&g_mm_timer_waiters);
        mach_enter();
        InterlockedDecrement(&g_mm_timer_waiters);
        if (measure) {
            DWORD waited = GetTickCount() - due;
            if (waited >= 100)
                fprintf(stderr, "[music-wait] thread=%lu timer=%u waited=%lu ms\n",
                        GetCurrentThreadId(), t->id, waited);
        }
        if (WaitForSingleObject(t->stop, 0) != WAIT_TIMEOUT) {
            mach_leave();
            break;
        }
        PUSH32(g_esp, 0);            /* dw2 */
        PUSH32(g_esp, 0);            /* dw1 */
        PUSH32(g_esp, t->user);      /* dwUser */
        PUSH32(g_esp, 0);            /* uMsg */
        PUSH32(g_esp, t->id);        /* uID */
        PUSH32(g_esp, RECOMP_RETADDR);
        /* Only the known DE iMUSE callback, excluding the wait for mach_enter. */
        LONGLONG began = t->proc == 0x006B4AF0u ? audio_begin() : 0;
        t->fn();
        audio_end(&audio_stats.music, began);
        mach_leave();
        if (!t->periodic) break;
    }

    if (has_state) TlsSetValue(g_mach_tls, NULL);
    /* A cancelled callback can still be unwinding on its guest stack.
     * Publish the slot for reuse only after the worker leaves that stack. */
    EnterCriticalSection(&g_mach);
    g_mm_timer[t->id - 1] = NULL;
    LeaveCriticalSection(&g_mach);
    CloseHandle(t->stop);
    free(t);
    return 0;
}

/* timeSetEvent(uDelay, uResolution, lpTimeProc, dwUser, fuEvent). fuEvent bit
 * 0 is TIME_PERIODIC; the callback-kind bits (2..5) are all
 * TIME_CALLBACK_FUNCTION here, which is the only kind this handles. */
uint32_t mm_timer_create(uint32_t delay, uint32_t proc, uint32_t user,
                         uint32_t flags) {
    if (g_mach_tls == TLS_OUT_OF_INDEXES) return 0;
    recomp_func_t fn = recomp_lookup(proc);
    unsigned slot;
    for (slot = 0; slot < MM_TIMER_MAX; slot++) if (!g_mm_timer[slot]) break;
    if (!fn || g_no_threads || slot == MM_TIMER_MAX) {
        fprintf(stderr, "[mm] timeSetEvent(%u ms, proc=0x%08X) -- NOT run"
                        " (%s)\n", delay, proc,
                !fn ? "not lifted" : g_no_threads ? "--nothreads" : "no slot");
        return 0;
    }
    /* One stack per SLOT, not per timer. The game creates and kills this
     * timer four times during audio startup; a stack each leaked four of the
     * machine's thread slots and starved the ones the game wanted. */
    static uint32_t slot_stack[MM_TIMER_MAX], slot_tib[MM_TIMER_MAX];
    if (!slot_stack[slot]) {
        slot_stack[slot] = mach_stack_new(&slot_tib[slot]);
        if (!slot_stack[slot]) return 0;
    }
    mm_timer* t = (mm_timer*)calloc(1, sizeof *t);
    if (!t) return 0;
    t->stop = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!t->stop) { free(t); return 0; }
    t->state.timer = 1;
    t->state.esp = slot_stack[slot];
    t->state.fs_base = slot_tib[slot];
    t->state.fpu_cw = 0x037F;
    t->fn = fn;
    t->proc = proc;
    t->id = slot + 1;
    t->user = user;
    t->period = delay ? delay : 1;
    t->periodic = (flags & 1u) != 0;
    g_mm_timer[slot] = t;
    HANDLE th = CreateThread(NULL, 0, mm_timer_thread, t, 0, NULL);
    if (!th) {
        g_mm_timer[slot] = NULL;
        CloseHandle(t->stop);
        free(t);
        return 0;
    }
    CloseHandle(th);
    fprintf(stderr, "[mm] timeSetEvent(%u ms, proc=0x%08X, user=0x%08X,"
                    " %s) -> id %u\n",
            delay, proc, user, t->periodic ? "periodic" : "one-shot", t->id);
    return t->id;
}

void mm_timer_kill(uint32_t id) {
    if (id == 0 || id > MM_TIMER_MAX) return;
    mm_timer* t = g_mm_timer[id - 1];
    if (!t) return;
    SetEvent(t->stop);
}

static void k32_CreateThread(void) {
    if (!handle_slot_available()) {
        SetLastError(ERROR_TOO_MANY_OPEN_FILES);
        RET(0); STDRET(6); return;
    }
    uint32_t start = ARG(2), param = ARG(3);
    recomp_func_t fn = recomp_lookup(start);
    if (!fn || g_no_threads) {
        fprintf(stderr, "[k32] CreateThread(start=0x%08X) -- NOT run (%s)\n",
                start, !fn ? "not lifted" : "--nothreads");
        if (ARG(5)) MEM32(ARG(5)) = 1;
        HANDLE h = CreateEventA(NULL, TRUE, TRUE, NULL);   /* signalled */
        RET(h ? h2i(h) : 0); STDRET(6); return;
    }

    thread_arg* a = (thread_arg*)calloc(1, sizeof *a);
    if (!a) { RET(0); STDRET(6); return; }
    a->fn = fn;
    a->param = param;
    a->stack_top = mach_stack_new(&a->tib);
    if (!a->stack_top) {
        fprintf(stderr, "[k32] CreateThread: no target stack left\n");
        free(a);
        RET(0); STDRET(6); return;
    }

    /*
     * CREATE_SUSPENDED has to be honoured. The game creates this thread
     * suspended, finishes building the object the routine works on, and only
     * then resumes it -- started early, the routine runs against a half-built
     * object and faults writing through a member not yet assigned.
     *
     * The real host thread handle is what comes back, so WaitForSingleObject
     * on it signals when the routine returns, the way a thread handle does,
     * and ResumeThread has something to resume.
     */
    DWORD tid = 0;
    DWORD flags = ARG(4) & CREATE_SUSPENDED;
    a->movie = start == 0x0068D190u;
    if (a->movie) host_begin_movie_worker();
    HANDLE th = CreateThread(NULL, 0, lifted_thread, a, flags, &tid);
    if (!th) {
        release_worker_stack(a);
        free(a);
        RET(0); STDRET(6); return;
    }
    fprintf(stderr, "[k32] CreateThread(start=0x%08X, param=0x%08X)%s"
                    " -> thread %lu, target stack top 0x%08X\n",
            start, param, flags ? " suspended" : "", tid, a->stack_top);
    if (ARG(5)) MEM32(ARG(5)) = (uint32_t)tid;
    RET(th ? h2i(th) : 0); STDRET(6);
}
static void k32_ResumeThread(void) {
    HANDLE h = i2h(ARG(0));
    DWORD prev = h ? ResumeThread(h) : 0xFFFFFFFFu;
    fprintf(stderr, "[k32] ResumeThread(h=%u) -> %ld\n", ARG(0), (long)prev);
    RET((uint32_t)prev); STDRET(1);
}



static const struct { const char* name; import_fn_t fn; } g_real[] = {
    { "USER32.dll!LoadBitmapA",            imp_LoadBitmapA },
    { "USER32.dll!RegisterClassA",             u32_RegisterClassA },
    { "USER32.dll!RegisterClassExA",           u32_RegisterClassExA },
    { "USER32.dll!CreateWindowExA",            u32_CreateWindowExA },
    { "USER32.dll!DefWindowProcA",             u32_DefWindowProcA },
    { "USER32.dll!DestroyWindow",              u32_DestroyWindow },
    { "USER32.dll!ShowWindow",                 u32_ShowWindow },
    { "USER32.dll!UpdateWindow",               u32_UpdateWindow },
    { "USER32.dll!IsWindow",                   u32_IsWindow },
    { "USER32.dll!IsIconic",                   u32_IsIconic },
    { "USER32.dll!IsWindowVisible",            u32_IsWindowVisible },
    { "USER32.dll!GetParent",                  u32_GetParent },
    { "USER32.dll!SetParent",                  u32_SetParent },
    { "USER32.dll!SetWindowTextA",             u32_SetWindowTextA },
    { "USER32.dll!SetWindowPos",               u32_SetWindowPos },
    { "USER32.dll!GetWindowLongA",             u32_GetWindowLongA },
    { "USER32.dll!SetWindowLongA",             u32_SetWindowLongA },
    { "USER32.dll!GetClientRect",              u32_GetClientRect },
    { "USER32.dll!ClientToScreen",             u32_ClientToScreen },
    { "USER32.dll!SetCursorPos",               u32_SetCursorPos },
    { "USER32.dll!GetPropA",                   u32_GetPropA },
    { "USER32.dll!SetPropA",                   u32_SetPropA },
    { "USER32.dll!GetWindowPlacement",         u32_GetWindowPlacement },
    { "USER32.dll!SetWindowPlacement",         u32_SetWindowPlacement },
    { "USER32.dll!GetMessageA",                u32_GetMessageA },
    { "USER32.dll!PeekMessageA",               u32_PeekMessageA },
    { "USER32.dll!TranslateMessage",           u32_TranslateMessage },
    { "USER32.dll!DispatchMessageA",           u32_DispatchMessageA },
    { "USER32.dll!MsgWaitForMultipleObjects",  u32_MsgWaitForMultipleObjects },
    { "USER32.dll!PostThreadMessageA",         u32_PostThreadMessageA },
    { "USER32.dll!CreateDialogParamA",         u32_CreateDialogParamA },
    { "KERNEL32.dll!CreateThread",             k32_CreateThread },
    { "KERNEL32.dll!ResumeThread",             k32_ResumeThread },
    { "USER32.dll!GetUpdateRect",          imp_GetUpdateRect },
    { "USER32.dll!BeginPaint",             imp_BeginPaint },
    { "USER32.dll!EndPaint",               imp_EndPaint },
    { "USER32.dll!GetWindowRect",          imp_GetWindowRect },
    { "USER32.dll!GetWindowTextA",         imp_GetWindowTextA },
    { "GDI32.dll!CreateCompatibleDC",      imp_CreateCompatibleDC },
    { "GDI32.dll!SelectObject",            imp_SelectObject },
    { "GDI32.dll!DeleteDC",                imp_DeleteDC },
    { "GDI32.dll!DeleteObject",            imp_DeleteObject },
    { "GDI32.dll!StretchBlt",              imp_StretchBlt },
    { "GDI32.dll!CreateFontA",             imp_CreateFontA },
    { "GDI32.dll!SetBkMode",               imp_SetBkMode },
    { "GDI32.dll!SetTextColor",            imp_SetTextColor },
    { "GDI32.dll!GetTextExtentPoint32A",   imp_GetTextExtentPoint32A },
    { "GDI32.dll!TextOutA",                imp_TextOutA },
};

/* crt_shims.c owns the CRT and KERNEL32 half. */
extern const struct { const char* name; import_fn_t fn; } g_crt_shims[];
extern const unsigned g_crt_shim_count;
/* stl_shims.c owns basic_string and the iostream no-ops. */
extern const struct { const char* name; import_fn_t fn; } g_stl_shims[];
extern const unsigned g_stl_shim_count;

import_fn_t ddraw_static_import(const char* qualified);  /* ddraw_shims.c */

import_fn_t shim_real_import(const char* qualified_name) {
    for (unsigned i = 0; i < sizeof(g_real) / sizeof(g_real[0]); i++)
        if (!strcmp(g_real[i].name, qualified_name)) return g_real[i].fn;
    {   /* the DirectX entry points the game imports statically */
        import_fn_t f = ddraw_static_import(qualified_name);
        if (f) return f;
    }
    for (unsigned i = 0; i < g_crt_shim_count; i++)
        if (!strcmp(g_crt_shims[i].name, qualified_name)) return g_crt_shims[i].fn;
    for (unsigned i = 0; i < g_stl_shim_count; i++)
        if (!strcmp(g_stl_shims[i].name, qualified_name)) return g_stl_shims[i].fn;
    return NULL;
}
