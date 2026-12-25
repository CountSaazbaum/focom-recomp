/*
 * Star Wars: Force Commander - static recompilation host runtime.
 *
 * Owns the recomp machine state, maps the original image, resolves dispatch,
 * and puts a window on screen. Built as a 64-bit host: the target's 32-bit VAs
 * are formed through (uintptr_t) casts, so the original image is mapped 1:1 at
 * its real base and g_mem_base stays 0.
 *
 * The host executable MUST be linked at a high image base (see CMakeLists.txt)
 * so the 0x00400000..0x00C00000 range the target wants is free.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <GL/gl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>

#include "recomp_types.h"
#include "recomp_trace.h"
#include "imports.h"
#include "iat.h"
#include "command_points.h"
#include "image_loader.h"
#include "host_output.h"
#include "../renderer.h"

uint32_t crt_alloc(uint32_t n);   /* crt_shims.c */
void crt_set_game_path(const char* exe, size_t directory_length);
void crt_select_local_disc2(void);
void stl_init_data_imports(void);  /* stl_shims.c */
int ddraw_audio_view_position(float position[3]);
static int g_trace_spatial_sound;
static int g_trace_sound_environment;
static int g_camera_sound_listener;
static int g_unlimited_cp;
#define FOCOM_DISPLAY_IMPLEMENTATION
#include "wide_display.h"
static int g_screen_size = -1;
#define READ_SETTING_DWORD 0x00504800u
#define WRITE_SETTING_DWORD 0x00504870u
static uint32_t g_guest_sound_listener;
#define POSITIONAL_SOUND 0x006AE1F0u
#define SET_SOUND_LISTENER 0x0067E070u
#define MILES_SOUND_VTABLE 0x007D2C58u

/* ---------------------------------------------------------------- machine */

int focom_full_trace, focom_check_camera;
#ifdef FOCOM_THREAD_CPU
__declspec(thread) FocomCpu focom_cpu = {.r_g_fpu_cw = 0x037F, .r_g_mxcsr = 0x1F80};
__declspec(thread) xmm_t g_xmm[8];
#else
uint32_t  g_eax = 0, g_ecx = 0, g_edx = 0, g_esp = 0;
uint32_t  g_ebx = 0, g_esi = 0, g_edi = 0, g_ebp = 0;
double    g_st[8] = {0};
int       g_fp_top = 0;
uint16_t  g_fpu_cw = 0x037F;
uint64_t  g_mm[8] = {0};
uint16_t  g_seg_cs = 0, g_seg_ds = 0, g_seg_es = 0;
uint16_t  g_seg_fs = 0, g_seg_gs = 0, g_seg_ss = 0;
uint32_t  g_fs_base = 0, g_gs_base = 0;
uint32_t  g_cur_func = 0;
#endif
ptrdiff_t g_mem_base = 0;

uint32_t  g_icall_trace[ICALL_TRACE_SIZE] = {0};
uint32_t  g_icall_from[ICALL_TRACE_SIZE] = {0};
uint32_t  g_icall_trace_idx = 0;
uint32_t  g_icall_count = 0;
/* The generic bring-up diagnostics -- --calltrace, --firsthit, --argtrace,
 * --watch, --poison, --poke -- live in the toolkit now (recomp_trace.c), so
 * the next target gets them without writing them again. What stays here is
 * what only makes sense for this binary. */
/*
 * --scripttrace: one line per executed script line, naming the function.
 *
 * sub_00512170 is GamePPVisBase's "run one line". Its second argument is the
 * compiled line record, [line+4] is the GamePPSysLibraryObj that implements
 * it, and [[line+4]] is that object's vtable -- which analysis/rtti.json maps
 * to a class name, so the trace reads as GamePPGlobalSysWaitForever rather
 * than as an address. --argtrace on the subsystem lookup says which subsystem
 * a line calls; this says which function.
 */
void ddraw_set_dumpframe(const char* path);   /* ddraw_shims.c */
void *focom_alloc_texture_heap(void *base, size_t bytes);
void ddraw_set_present_every(unsigned n);     /* ddraw_shims.c */
void ddraw_set_uimap(void);                   /* ddraw_shims.c */
void ddraw_set_vtxdump(void);                 /* ddraw_shims.c */
int ddraw_add_drawprobe(int x, int y);        /* ddraw_shims.c */
void ddraw_set_depth_fog(void);               /* ddraw_shims.c */

/* Target memory layout, from pe_analyze on Focom.exe. */
#define FOCOM_IMAGE_BASE  0x00400000u
#define FOCOM_STACK_BASE  0x00200000u
#define FOCOM_STACK_SIZE  0x00100000u        /* 1 MB */
#define FOCOM_STACK_TOP   (FOCOM_STACK_BASE + FOCOM_STACK_SIZE)
#define FOCOM_HEAP_BASE   0x10000000u
/* 1 GB. The game allocates 513,718 times just loading its object templates,
 * and crt_alloc never reuses a byte -- 128 MB ran out mid-load, after which
 * every buf_new failed, every string came back empty, and the game reported
 * "Duplicated object template found" because all its keys compared equal. The
 * target's address space runs to 0x80000000 before the host's own image, so
 * there is room; MEM_RESERVE without MEM_COMMIT keeps the pages until touched.
 * ponytail: a bump allocator with a bigger bump. Write a real free list if a
 * whole mission needs more than this. */
#define FOCOM_HEAP_SIZE   0x40000000u        /* 1 GB */

/* Is this plausibly a readable target address?
 *
 * A script probe walks structures the script builds, and not every field it
 * reaches is a pointer -- [line+8] is an argument block for one thunk shape and
 * an immediate for another. ">= 0x200000" was the guard and it is not enough:
 * a string of text passes it (0x696E4900 is a fragment of "Init") and the probe faulted
 * inside the interpreter, which then reads as a game bug that is not there.
 * The mapped world is the image at 0x00400000 and the heap through
 * 0x50000000. */
#define T_OK(a) ((a) >= 0x00200000u && (a) < 0x50000000u)

#define GET_LIBRARY  0x0052C300u
#define VIS_RUN_LINE 0x00512170u
#define VIS_STEP      0x005127E0u
static int g_scripttrace;
/*
 * --nolib: the same GetLibrary report as --scripttrace, on its own.
 *
 * A script line that names a subsystem the exe never registered gets NULL
 * back and does nothing, silently -- which is the shape of a front-end item
 * that runs its whole Case and changes nothing. That report is worth having
 * without the per-line flood, which is hundreds of megabytes a run.
 */
static int g_nolibtrace;

/*
 * --scripttracefrom MS [--scripttracefor MS]: a window, not a whole run.
 *
 * The script trace is one line per executed script line per frame, which is
 * hundreds of megabytes a minute -- unreadable, and slow enough to change
 * what the game does. What a question about a click needs is the twenty
 * seconds around the click, so a host thread turns the trace on at one time
 * and off at another.
 */
static DWORD g_st_from, g_st_for;
static HANDLE g_replay_start;

/*
 * --varpoke SLOT VALUE: pin one script variable.
 *
 * A script variable lives in the block's own table and its address is
 * different every run, so --poison and --poke cannot reach it: the address is
 * only known from inside the trace that computed it. The slot NUMBER is
 * stable, because it is compiled into the bytecode.
 *
 * This is the "force the gate open" experiment. The front end's page
 * transition spins in a While that never exits; writing the slot its
 * condition reads says whether that loop is the gate or a symptom.
 *
 * ponytail: written on every read of that slot, with no restore, for the
 * whole run. It is a diagnostic, not a fix.
 */
/*
 * --nodedump LINE: the raw argument block of one script line.
 *
 * GamePPGlobalSysWhile::Execute is sub_005D2D30, and it says exactly where a
 * control-flow line keeps its parts:
 *
 *     ecx = [args];  ecx = (ecx >> 16) & 0x3F;  ecx -= 3     ; operand count
 *     evaluate(ctx, args + 0xC, count) -> result
 *     if (!result) jump to [args + 8]                        ; the target
 *
 * So the CONDITION is a list of operand nodes starting at args+0xC, and the
 * `op` this trace prints for a control-flow line -- [args+8] -- is its jump
 * target and not a variable slot at all. Dumping the block is how the operand
 * layout gets read rather than guessed.
 */
/*
 * --nocond LINES LINE: make one control-flow line's condition false.
 *
 * GamePPGlobalSysWhile::Execute (sub_005D2D30) is:
 *
 *     result = 0                                 ; on its own stack
 *     n = (([args] >> 16) & 0x3F) - 3            ; operand count
 *     evaluate(ctx, args + 0xC, n, &result)
 *     if (!decide(result)) jump to [args + 8]
 *
 * and the result is initialised to ZERO before the call. So an operand count
 * of nothing leaves it zero and the condition is false -- which means the
 * condition of any While, If or Wait If can be forced false by writing 3 into
 * that six-bit field, without touching a single operand or knowing the
 * operand grammar.
 *
 * Which is what this is for. The front end's "For CD" thread spins in a While
 * whose first operand is the variable "Min CD Number"; the disc IS present
 * and the check fails for reasons that are ours, so skipping the wait is how
 * to find out what is behind it.
 *
 * ponytail: a diagnostic, and it says so. One line, patched once, no restore,
 * identified by its block's line count and its own line number -- which is
 * how a script line is named when its address is different every run.
 */
#define NOCOND_MAX 8
static struct { int lines, line, slot, done; } g_nocond[NOCOND_MAX];
static unsigned g_nocond_n;

/*
 * --jumpto LINES LINE SLOT TARGET: send one control-flow line somewhere else.
 *
 * --nocond can force a condition FALSE, which is enough when the false path
 * is the one you want. It is not enough for an If whose TRUE branch is the
 * one that proceeds -- the player page's forward arrow is exactly that: the
 * name check fails, the Else draws "No Name Selected", and forcing the
 * condition false only draws the error more reliably.
 *
 * But [args+8] is the line's jump target, the line it goes to when the
 * condition is false. Point that at the first line of the TRUE branch and a
 * failing check runs the proceeding path anyway. Which is a cheat, and says
 * so; what it buys is seeing what is behind the gate.
 */
/*
 * --varat LINES LINE SLOT VALUE: write one variable at one line.
 *
 * --varpoke pins a slot wherever any block reads it, which is far too broad
 * for a slot the whole front end shares: pinning slot 12 -- the result of
 * "Check That Name Exists" -- segfaulted the game in sixty-three writes. The
 * useful form is surgical, at the one line that reads the result and nowhere
 * else, so the check can be answered without changing what the check itself
 * does.
 *
 * ponytail: written every time that line runs, no restore. It is a cheat for
 * finding out what is behind a gate.
 */
#define VARAT_MAX 8
static struct { int lines, line, slot; uint32_t val; } g_varat[VARAT_MAX];
static unsigned g_varat_n;

#define JUMPTO_MAX 8
static struct { int lines, line, slot, target, done; } g_jumpto[JUMPTO_MAX];
static unsigned g_jumpto_n;

static int      g_nodedump = -1;

/*
 * --varxref SLOT MS: every script line that references one variable slot.
 *
 * The trace says which lines RAN. When the answer is "a condition reads slot
 * 83 and nothing ever assigns it", the useful question is the other one: which
 * lines mention slot 83 at all, and which of those never ran?
 *
 * The script is all in the heap and its shapes are known, so one pass finds
 * them. A compiled line record is 32 bytes whose first dword is one of the
 * five per-line thunks in sub_00512060..sub_005121E0 and whose +8 is its
 * argument block; the argument block's operand count is
 * (([args] >> 16) & 0x3F) - 3 and its operands are 12 bytes each from
 * args+0xC, each `[word][0][slot]` with a kind of 1 in the word's top nibble
 * for a variable.
 *
 * Line records of one block are contiguous, so walking back while the first
 * dword is still a thunk finds the block's line array, and a second pass finds
 * the block whose [+0x18] is that array.
 *
 * ponytail: no lock. It reads target memory while the target runs, so a
 * report can in principle be torn; it is a diagnostic, and taking the machine
 * lock from a thread with no saved state is the more dangerous option.
 */
#define VX_BASES 64

static uint32_t g_vx_slot;
static DWORD    g_vx_ms;
static int      g_vx_on;

uint32_t crt_heap_top(void);            /* crt_shims.c */

static int vx_is_thunk(uint32_t v) {
    return v >= 0x00512000u && v < 0x00512300u;
}

/*
 * --threadlist MS: every script thread, by name, with its state.
 *
 * --varxref found the shape by accident and it is the most useful shape in
 * the heap. A thread record is
 *
 *     +00 name (char*)   +0C container   +10 code block
 *     +14 0   +18 0      +1C index       +20 running context, or -1
 *
 * and a code block is recognisable by its GamePPVisCodeBlock vtable at +0 with
 * its line array at +0x18 and line count at +0x1C. So one pass over the heap
 * names every thread the front end has, says how many lines it is, and says
 * whether it is running -- which is the map of the whole front end, and the
 * way to see which page's thread should have started and did not.
 */
#define VIS_CODEBLOCK_VTBL 0x007C5990u

/*
 * T_OK is not enough for a heap SCAN.
 *
 * It answers "could this be a target pointer", which is the right question
 * for a probe following a chain the target built. A scan follows dwords that
 * are not pointers at all, and the heap is 1 GB RESERVED with pages committed
 * on touch -- so a plausible-looking dword into the uncommitted part reads as
 * a host segfault. Dereference only what is known to be mapped: the image,
 * the stack, or the heap up to the bump pointer.
 */
/*
 * ...and a range check is still not enough.
 *
 * The heap is 1 GB RESERVED with pages committed as the bump allocator
 * touches them, so "below the bump pointer" does not mean "mapped": a large
 * allocation's interior can be untouched, and a scan reading it faults. Ask
 * the operating system, and cache the answer, because a scan asks about the
 * same page thousands of times in a row.
 *
 * ponytail: one-entry cache, no invalidation. The target only ever commits
 * more, never less, so a stale "committed" cannot become wrong -- and a stale
 * "not committed" costs one skipped dword on a page that has just appeared.
 */
static int vx_committed(uint32_t a, uint32_t n) {
    static uintptr_t lo, hi;
    uintptr_t p0 = (uintptr_t)ADDR(a), p1 = p0 + n;
    if (p0 >= lo && p1 <= hi) return 1;
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery((void*)p0, &mbi, sizeof mbi)) return 0;
    if (mbi.State != MEM_COMMIT) return 0;
    lo = (uintptr_t)mbi.BaseAddress;
    hi = lo + mbi.RegionSize;
    return p1 <= hi;
}

static int vx_mapped(uint32_t a, uint32_t n, uint32_t heap_top) {
    /* The overflow check comes FIRST and covers every branch. Without it
     * 0xFFFFFFFF + 0x20 wraps to 0x1F, which is <= the end of the image, so a
     * dword of 0xFFFFFFFF read as a pointer passed the image test and the
     * scan faulted reading target address 0xFFFFFFFF. */
    if (n == 0 || a + n < a) return 0;
    if (a >= FOCOM_HEAP_BASE && a + n <= heap_top) return 1;
    if (a >= FOCOM_IMAGE_BASE && a + n <= FOCOM_IMAGE_BASE + 0x00800000u)
        return 1;
    if (a >= FOCOM_STACK_BASE && a + n <= FOCOM_STACK_TOP) return 1;
    return 0;
}

/* The range test and the commit test together, which is what a scan needs. */
static int vx_readable(uint32_t a, uint32_t n, uint32_t heap_top) {
    return vx_mapped(a, n, heap_top) && vx_committed(a, n);
}

/*
 * --windows MS: every top-level window this process owns, once.
 *
 * "There are two windows" is a report about what is on screen, and the only
 * way to answer it is to ask Windows rather than to reason about which
 * ShowWindow calls were made. The game makes two of its own -- a
 * CreateDialogParamA(101) loading panel and its real CreateWindowExA one --
 * and the host makes a third, so which are visible and how big they are is
 * the whole question.
 */
static DWORD g_wl_ms;
static int   g_wl_on;
static HWND  g_hwnd;                 /* the host's own window, made below */

static RECT g_output_rect;
static int g_display_number = 2;
static int g_manual_display;
static int g_fit_game_window;
static int g_show_fps;

static BOOL CALLBACK find_output(HMONITOR monitor, HDC dc, LPRECT rect, LPARAM result) {
    (void)dc;
    (void)rect;
    MONITORINFOEXA info = {0};
    info.cbSize = sizeof(info);
    char device[CCHDEVICENAME];
    snprintf(device, sizeof(device), "\\\\.\\DISPLAY%d", g_display_number);
    if (GetMonitorInfoA(monitor, (LPMONITORINFO)&info) &&
        lstrcmpiA(info.szDevice, device) == 0 &&
        (g_manual_display || !(info.dwFlags & MONITORINFOF_PRIMARY))) {
        *(RECT*)result = info.rcMonitor;
        return FALSE;
    }
    return TRUE;
}

static int select_output(RECT* result) {
    *result = (RECT){0};
    EnumDisplayMonitors(NULL, NULL, find_output, (LPARAM)result);
    return result->right > result->left && result->bottom > result->top;
}

const RECT* host_output_rect(void) { return &g_output_rect; }
int host_fit_game_window(void) { return g_fit_game_window; }

RECT host_fit_viewport(RECT area, int width, int height) {
    int available_w = area.right - area.left, available_h = area.bottom - area.top;
    if (available_w <= 0 || available_h <= 0 || width <= 0 || height <= 0) return area;
    int fitted_w = available_w, fitted_h = available_h;
    if ((int64_t)available_w * height > (int64_t)available_h * width)
        fitted_w = max(1, (int)((int64_t)available_h * width / height));
    else
        fitted_h = max(1, (int)((int64_t)available_w * height / width));
    LONG left = area.left + (available_w - fitted_w) / 2;
    LONG top = area.top + (available_h - fitted_h) / 2;
    return (RECT){left, top, left + fitted_w, top + fitted_h};
}

void host_clear_bars(HDC dc, RECT c, RECT view) {
    int view_w = view.right - view.left;
    if (view.left || view.right < c.right) {
        PatBlt(dc, 0, 0, view.left, c.bottom, BLACKNESS);
        PatBlt(dc, view.right, 0, c.right - view.right, c.bottom, BLACKNESS);
    }
    if (view.top || view.bottom < c.bottom) {
        PatBlt(dc, view.left, 0, view_w, view.top, BLACKNESS);
        PatBlt(dc, view.left, view.bottom, view_w, c.bottom - view.bottom, BLACKNESS);
    }
}

void host_check_display_change(void) {
    RECT current;
    if (!select_output(&current) || !EqualRect(&current, &g_output_rect)) {
        fprintf(stderr, "[output] DISPLAY%d changed. Stopping video output.\n", g_display_number);
        ExitProcess(4);
    }
}

void host_center_output(int* x, int* y, int* width, int* height) {
    int available_width = g_output_rect.right - g_output_rect.left;
    int available_height = g_output_rect.bottom - g_output_rect.top;
    if (*width > available_width) *width = available_width;
    if (*height > available_height) *height = available_height;
    *x = g_output_rect.left + (available_width - *width) / 2;
    *y = g_output_rect.top + (available_height - *height) / 2;
}

void host_limit_output(HWND window, WINDOWPOS* placement) {
    if (GetWindowLongPtrA(window, GWL_STYLE) & WS_CHILD) return;
    RECT current = {0};
    GetWindowRect(window, &current);
    int x = (placement->flags & SWP_NOMOVE) ? current.left : placement->x;
    int y = (placement->flags & SWP_NOMOVE) ? current.top : placement->y;
    int width = (placement->flags & SWP_NOSIZE) ? current.right - current.left : placement->cx;
    int height = (placement->flags & SWP_NOSIZE) ? current.bottom - current.top : placement->cy;
    int max_width = g_output_rect.right - g_output_rect.left;
    int max_height = g_output_rect.bottom - g_output_rect.top;
    if (width > max_width) {
        width = max_width;
        placement->flags &= ~SWP_NOSIZE;
    }
    if (height > max_height) {
        height = max_height;
        placement->flags &= ~SWP_NOSIZE;
    }
    int limited_x = max(g_output_rect.left, min(x, g_output_rect.right - width));
    int limited_y = max(g_output_rect.top, min(y, g_output_rect.bottom - height));
    if (limited_x != x || limited_y != y) placement->flags &= ~SWP_NOMOVE;
    placement->x = limited_x;
    placement->y = limited_y;
    placement->cx = width;
    placement->cy = height;
}

static BOOL CALLBACK window_row(HWND h, LPARAM unused) {
    (void)unused;
    if (!h) return TRUE;
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid != GetCurrentProcessId()) return TRUE;
    /* No GetWindowTextA. It SENDS WM_GETTEXT to the window own thread, and
     * every window here belongs to a thread that may never pump -- the
     * loading panel and the host window both belong to the main thread,
     * which is inside lifted code from the entry point until the game exits.
     * The first version of this report hung on its first row. GetClassNameA,
     * GetWindowRect and IsWindowVisible all read shared state instead. */
    char cls[64] = {0};
    GetClassNameA(h, cls, sizeof cls);
    RECT r = {0, 0, 0, 0};
    GetWindowRect(h, &r);
    fprintf(stderr, "[window] %p %s class=\"%s\" at %ld,%ld %ldx%ld\n",
            (void*)h, IsWindowVisible(h) ? "VISIBLE" : "hidden ", cls,
            r.left, r.top, r.right - r.left, r.bottom - r.top);
    return TRUE;
}

static DWORD WINAPI windowlist(LPVOID unused) {
    (void)unused;
    Sleep(g_wl_ms);
    fprintf(stderr, "[window] --- windows at %lu ms\n", g_wl_ms);
    /* The three by name first, because EnumWindows came back empty for this
     * process and a report that says nothing is worse than no report. */
    extern void* g_panel_hwnd;                   /* shims_impl.c */
    void* win_main_hwnd(void);                   /* shims_impl.c */
    window_row((HWND)g_panel_hwnd, 0);
    window_row((HWND)win_main_hwnd(), 0);
    window_row(g_hwnd, 0);
    fprintf(stderr, "[window] --- and every top-level window\n");
    EnumWindows(window_row, 0);
    return 0;
}

static DWORD    g_tl_ms;
static int      g_tl_on;

/*
 * --threadwatch MS N: the same census, N times, running threads only.
 *
 * "Which page am I on" is a question the thread records answer better than
 * the screen does, because the screen's text is not legible and the records
 * have names. A thread with a compiled block and a context is live, so a
 * snapshot every few seconds through a click chain is a timeline of the front
 * end's state -- Opening Screen, then whatever New Player starts, then
 * whatever Play starts.
 */
static DWORD g_tw_every;
static unsigned g_tw_count;

static void threadlist_once(int running_only) {
    uint32_t top = crt_heap_top();
    unsigned n = 0;
    /* A megabyte at a time with a yield between slices. Run flat out, the
     * scan holds a core for ten seconds and the game's own threads -- which
     * share one cooperative machine -- reorder enough to expose a race that
     * faults in its renderer. The scan is read-only; the starvation was the
     * problem. */
    for (uint32_t a = FOCOM_HEAP_BASE; a + 0x24 <= top; a += 4) {
        if ((a & 0xFFFFFu) == 0) Sleep(1);
        if (!vx_readable(a, 0x24, top)) continue;
        uint32_t blk = MEM32(a + 0x10);
        if (!vx_readable(blk, 0x20, top) || MEM32(blk) != VIS_CODEBLOCK_VTBL)
            continue;
        uint32_t nm = MEM32(a);
        if (!vx_readable(nm, 33, top)) continue;
        char buf[33];
        int j = 0;
        for (; j < 32; j++) {
            uint8_t c = MEM8(nm + (uint32_t)j);
            if (c == 0) break;
            if (c < 0x20 || c > 0x7E) { j = -1; break; }
            buf[j] = (char)c;
        }
        if (j < 1) continue;
        buf[j] = 0;
        uint32_t lines = MEM32(blk + 0x1C), ctx = MEM32(a + 0x20);
        if (running_only && (ctx == 0xFFFFFFFFu || lines == 0)) continue;
        fprintf(stderr, "[thread] %-32s block=%08X lines=%-5u container=%08X"
                        " index=%-5u ctx=%08X\n",
                buf, blk, lines, MEM32(a + 0xC),
                MEM32(a + 0x1C), ctx);
        n++;
    }
    fprintf(stderr, "[thread] %u script threads (heap to %08X)\n", n, top);
}

static DWORD WINAPI threadlist(LPVOID unused) {
    (void)unused;
    Sleep(g_tl_ms);
    threadlist_once(0);
    return 0;
}

static DWORD WINAPI threadwatch(LPVOID unused) {
    (void)unused;
    for (unsigned k = 0; k < g_tw_count; k++) {
        Sleep(g_tw_every);
        fprintf(stderr, "[thread] --- snapshot %u at %lu ms\n",
                k + 1, (unsigned long)g_tw_every * (k + 1));
        threadlist_once(1);
    }
    return 0;
}

static DWORD WINAPI varxref(LPVOID unused) {
    (void)unused;
    Sleep(g_vx_ms);
    uint32_t top = crt_heap_top();
    uint32_t bases[VX_BASES];
    unsigned nbases = 0, hits = 0;

    for (uint32_t a = FOCOM_HEAP_BASE; a + 32 <= top; a += 4) {
        if (!vx_readable(a, 32, top)) continue;
        uint32_t fn = MEM32(a);
        if (!vx_is_thunk(fn)) continue;
        uint32_t args = MEM32(a + 8);
        if (!vx_readable(args, 0x60, top)) continue;
        int n = (int)((MEM32(args) >> 16) & 0x3Fu) - 3;
        /*
         * A line with no operand LIST keeps its single node in the argument
         * block itself: the word at args+0 and the slot at args+8, which is
         * what sub_00506000 reads. Those are the simple lines -- a Set, a
         * plain read -- and leaving them out of this scan is how the first
         * version reported four references when there were more.
         */
        /*
         * args+0 is the line's OWN node and args+8 its slot -- the
         * DESTINATION for a line that assigns -- whether or not the line also
         * carries an operand list. Checking it only when the list was empty
         * was a hole: it is how a search for slot 83 came back with three
         * readers and no writer.
         */
        {
            if ((MEM32(args) & 0xF000u) == 0x1000u
                && MEM32(args + 8) == g_vx_slot) {
                uint32_t obj = MEM32(a + 4);
                uint32_t inner = T_OK(obj) ? MEM32(obj + 0x20) : 0;
                uint32_t base = a;
                while (base >= FOCOM_HEAP_BASE + 32
                       && vx_is_thunk(MEM32(base - 32)))
                    base -= 32;
                unsigned b;
                for (b = 0; b < nbases; b++) if (bases[b] == base) break;
                if (b == nbases && nbases < VX_BASES) bases[nbases++] = base;
                fprintf(stderr, "[varxref] slot %u at line %08X: thunk %08X"
                                " ivt=%08X DEST sub=%u array %08X"
                                " index %u\n",
                        g_vx_slot, a, fn, T_OK(inner) ? MEM32(inner) : 0,
                        MEM32(args) & 0xFFFu, base, (a - base) / 32);
                hits++;
            }
        }
        if (n <= 0 || n > 24) continue;
        for (int i = 0; i < n; i++) {
            uint32_t node = args + 0xC + (uint32_t)i * 12;
            if (!T_OK(node + 8)) break;
            if ((MEM32(node) & 0xF000u) != 0x1000u) continue;
            if (MEM32(node + 8) != g_vx_slot) continue;

            uint32_t base = a;
            while (base >= FOCOM_HEAP_BASE + 32 && vx_is_thunk(MEM32(base - 32)))
                base -= 32;
            unsigned b;
            for (b = 0; b < nbases; b++) if (bases[b] == base) break;
            if (b == nbases && nbases < VX_BASES) bases[nbases++] = base;
            /* [line+4] is the GamePPVisLibrary wrapper and the object that
             * implements this particular script function is at wrapper+0x20,
             * whose vtable analysis/rtti.json names -- so the hit says WHICH
             * script function mentions the slot, not just where. */
            uint32_t obj = MEM32(a + 4);
            uint32_t inner = T_OK(obj) ? MEM32(obj + 0x20) : 0;
            fprintf(stderr, "[varxref] slot %u at line %08X: thunk %08X"
                            " ivt=%08X operand %d/%d sub=%u array %08X"
                            " index %u\n",
                    g_vx_slot, a, fn,
                    T_OK(inner) ? MEM32(inner) : 0,
                    i, n, MEM32(node) & 0xFFFu, base, (a - base) / 32);
            hits++;
            break;
        }
    }

    uint32_t blocks[VX_BASES];
    unsigned nblocks = 0;

    /* Second pass: name the blocks those line arrays belong to. */
    for (uint32_t a = FOCOM_HEAP_BASE; a + 0x20 <= top; a += 4) {
        if (!vx_readable(a, 0x40, top)) continue;
        uint32_t arr = MEM32(a + 0x18), cnt = MEM32(a + 0x1C);
        if (!T_OK(arr) || cnt == 0 || cnt > 4096) continue;
        for (unsigned b = 0; b < nbases; b++)
            if (bases[b] == arr) {
                fprintf(stderr, "[varxref]   array %08X is block %08X"
                                " with %u lines, header:", arr, a, cnt);
                for (int k = 0; k < 0x40; k += 4)
                    fprintf(stderr, " %08X", MEM32(a + k));
                fprintf(stderr, "\n");
                if (nblocks < VX_BASES) blocks[nblocks++] = a;
            }
    }
    /*
     * Third pass: who points AT those blocks.
     *
     * A block only steps when something calls the container step with an
     * execution context, so a block that exists and never runs is one nobody
     * invokes. Every dword in the heap equal to the block's address is a
     * candidate holder -- an event-function object, a thread, a page -- and
     * its neighbours say which.
     */
    for (uint32_t a = FOCOM_HEAP_BASE; a + 4 <= top; a += 4) {
        uint32_t v = MEM32(a);
        for (unsigned b = 0; b < nblocks; b++) {
            if (v != blocks[b]) continue;
            fprintf(stderr, "[varxref]   block %08X held at %08X, around:",
                    v, a);
            for (int k = -0x10; k < 0x14; k += 4)
                fprintf(stderr, " %08X", MEM32((uint32_t)((int32_t)a + k)));
            /* The holder records seen so far start with a name pointer four
             * dwords back, so print anything there that reads as text. */
            for (int k = -0x10; k < 0x14; k += 4) {
                uint32_t sp = MEM32((uint32_t)((int32_t)a + k));
                if (!T_OK(sp)) continue;
                char nm[33];
                int j = 0;
                for (; j < 32; j++) {
                    uint8_t c = MEM8(sp + (uint32_t)j);
                    if (c == 0) break;
                    if (c < 0x20 || c > 0x7E) { j = -1; break; }
                    nm[j] = (char)c;
                }
                if (j >= 3) { nm[j] = 0; fprintf(stderr, "  [%+d]=\"%s\"", k, nm); }
            }
            fprintf(stderr, "\n");
        }
    }

    fprintf(stderr, "[varxref] %u lines reference slot %u,"
                    " in %u blocks (heap to %08X)\n",
            hits, g_vx_slot, nbases, top);
    return 0;
}

static int      g_varpoke_on;
static uint32_t g_varpoke_slot, g_varpoke_val;

static DWORD WINAPI scripttrace_window(LPVOID unused) {
    (void)unused;
    if (g_replay_start && WaitForSingleObject(g_replay_start, INFINITE) != WAIT_OBJECT_0)
        return 1;
    Sleep(g_st_from);
    g_scripttrace = 1;
    fprintf(stderr, "[scripttrace] on after %lu ms%s\n", g_st_from,
            g_replay_start ? " from replay start" : "");
    if (g_st_for) {
        Sleep(g_st_for);
        g_scripttrace = 0;
        fprintf(stderr, "[scripttrace] off after %lu ms\n", g_st_for);
    }
    return 0;
}

/*
 * sub_005127E0 is GamePPSysCodeContainer's "run the current line":
 *
 *     if ([ctx+0x2C] >= [this+0x1C]) return 0;        // past the last line
 *     entry = [this+0x18] + [ctx+0x2C] * 32;
 *     return entry->fn(ctx, entry);
 *
 * so ecx is the code block, [ecx+0x18] its 32-byte line array and [ecx+0x1C]
 * its line count, and the first argument is the execution context whose
 * lineNumber_ is at +0x2C. Logging the pair says which line a block stopped
 * on and whether it ran out or jumped away -- which no amount of reading the
 * bytecode settles, because the loop opcodes are resolved to line numbers at
 * compile time.
 *
 * sub_00512170 is one of the per-line thunks; [line+4] is the
 * GamePPSysLibraryObj that implements it and [[line+4]] its vtable, which
 * analysis/rtti.json maps to a class name.
 */
static void trace_spatial_sound(void) {
    uint32_t point = MEM32(g_esp + 8);
    uint32_t sample = MEM32(g_esp + 4);
    uint32_t top = crt_heap_top();
    if (!vx_readable(point, 12, top) || !vx_readable(g_ecx, 0x30, top)) return;
    float origin[3], listener[4], camera[3];
    memcpy(origin, (const void*)(uintptr_t)ADDR(point), sizeof origin);
    memcpy(listener, (const void*)(uintptr_t)ADDR(g_ecx + 0x20), sizeof listener);
    double distance2 = 0;
    for (unsigned i = 0; i < 3; ++i) {
        double delta = (double)origin[i] - listener[i + 1];
        distance2 += delta * delta;
    }
    fprintf(stderr, "[spatial] sample=%08X origin=(%.3f %.3f %.3f) listener=(%.3f %.3f %.3f)"
                    " distance=%.3f radius=%.3f",
            sample, origin[0], origin[1], origin[2], listener[1], listener[2], listener[3],
            sqrt(distance2), listener[0]);
    if (ddraw_audio_view_position(camera))
        fprintf(stderr, " camera=(%.3f %.3f %.3f)", camera[0], camera[1], camera[2]);
    fputc('\n', stderr);
}

#define SKY_DOME_SCRIPT 0x005F2470u
#define SKY_DOME_BUILD  0x005F0B20u
unsigned ddraw_present_count(void);

static void restore_sky_dimensions(void) {
    /* Reload can repeat Init Sky Dome on a fresh object with two empty
     * operands. Only reuse the immediately preceding valid dimensions
     * within this frame. A zero radius would divide by zero in the builder. */
    static unsigned frame;
    static uint32_t previous_segments, previous_script;
    static float previous[2];
    unsigned current = ddraw_present_count();
    uint32_t segments = MEM32(g_esp + 4);
    float dimensions[2];
    void* args = (void*)(uintptr_t)ADDR(g_esp + 8);
    memcpy(dimensions, args, sizeof dimensions);
    if (segments >= 2 && isfinite(dimensions[0]) && isfinite(dimensions[1]) &&
        dimensions[0] > 0 && dimensions[1] > 0) {
        frame = current;
        previous_segments = segments;
        previous_script = g_edi;
        memcpy(previous, dimensions, sizeof previous);
        return;
    }
    if (previous_segments && segments == previous_segments && frame == current &&
        dimensions[0] == 0 && dimensions[1] == 0) {
        memcpy(args, previous, sizeof previous);
        fprintf(stderr, "[sky] Restored height=%g radius=%g segments=%u frame=%u scripts=%08X,%08X\n",
                previous[0], previous[1], segments, current, previous_script, g_edi);
    }
    previous_segments = 0;
}

/* Sound Environment (script subsystem 911). The handlers registered at
 * 005B7A10 build separate effects and voice tables, then 0069BB50 indexes
 * each table. Observe both phases before any resource or Miles call. */
static void trace_sound_environment(uint32_t va) {
    const char* event;
    switch (va) {
    case 0x005B7BF0: event = "init-effects"; break;
    case 0x005B7C00: event = "init-voice"; break;
    case 0x005B8000: event = "process-effects"; break;
    case 0x005B8010: event = "process-voice"; break;
    case 0x005B8140: event = "play-voice"; break;
    case 0x005B8230: event = "play-voice-delay"; break;
    case 0x0069BB50: {
        uint32_t bank = MEM32(g_esp + 4);
        if (bank < 2 && T_OK(g_ecx))
            fprintf(stderr, "[sound-env] index bank=%u entries=%u object=%08X\n",
                    bank, MEM32(g_ecx + 0x14 + bank * 4), g_ecx);
        return;
    }
    default: return;
    }
    fprintf(stderr, "[sound-env] %s manager=%08X context=%08X\n",
            event, MEM32(g_esp + 4), MEM32(g_esp + 12));
}

static void focom_trace_extra(uint32_t va) {
    if (va == SKY_DOME_BUILD) restore_sky_dimensions();
    if (g_trace_spatial_sound && va == POSITIONAL_SOUND) trace_spatial_sound();
    if (g_trace_sound_environment) trace_sound_environment(va);
    if (!g_scripttrace && !g_nolibtrace && !g_varpoke_on
        && g_nodedump < 0 && !g_nocond_n && !g_jumpto_n
        && !g_varat_n) return;
    /*
     * GamePPVisLibraryManager::GetLibrary(id) is a bounds check and one load
     * from a 1024-entry table at [this+8] -- see sub_0052C300. A script line
     * that names a subsystem the exe never registered therefore gets NULL
     * back, silently, and whatever the line was going to do does not happen.
     * Reading the same slot here says which ids are missing, which no static
     * pass can: the registration is 8,662 call sites of a two-hop pattern.
     */
    if (va == GET_LIBRARY) {
        uint32_t id = MEM32(g_esp + 4);
        uint32_t tab = g_ecx >= 0x00200000u ? MEM32(g_ecx + 8) : 0;
        uint32_t lib = (tab >= 0x00200000u && id < 1024) ? MEM32(tab + id * 4) : 0;
        /* Once per id: the same missing subsystem is asked for every frame. */
        static uint8_t said[1024];
        if (!lib && id < 1024 && !said[id]) {
            said[id] = 1;
            fprintf(stderr, "[nolib] t%lu GetLibrary(%u) -> NULL\n",
                    GetCurrentThreadId(), id);
        }
        return;
    }
    if (!g_scripttrace && !g_varpoke_on && g_nodedump < 0
        && !g_nocond_n && !g_jumpto_n && !g_varat_n) return;
    if (va == VIS_STEP) {
        uint32_t ctx = MEM32(g_esp + 4);
        uint32_t n = (g_ecx >= 0x00200000u) ? MEM32(g_ecx + 0x1C) : 0;
        uint32_t ln = (ctx >= 0x00200000u) ? MEM32(ctx + 0x2C) : 0xFFFFFFFFu;
        /* The line record is 32 bytes; [entry+4] is the library object that
         * implements it and [[entry+4]] its vtable, which names the class. */
        uint32_t entry = (g_ecx >= 0x00200000u && (int)ln >= 0 && ln < n)
                       ? MEM32(g_ecx + 0x18) + ln * 32 : 0;
        uint32_t obj = entry ? MEM32(entry + 4) : 0;
        uint32_t vt = T_OK(obj) ? MEM32(obj) : 0;
        /* [entry+4] is always the GamePPVisLibrary WRAPPER, whose vtable is the
         * same for every line and therefore says nothing. The object that
         * implements this particular script function is at wrapper+0x20 -- see
         * sub_00517FA0, which is nothing but a forward to it -- and ITS vtable
         * is a class per script function, which rtti.json names. */
        uint32_t inner = T_OK(obj) ? MEM32(obj + 0x20) : 0;
        uint32_t ivt = T_OK(inner) ? MEM32(inner) : 0;
        /* [entry+8] is the line's argument block and [args+8] the opcode the
         * subsystem switches on -- GamePPGlobalThread's Execute is a 44-way
         * jump table on exactly this value, so it says which thread operation
         * a line is. */
        uint32_t args = entry ? MEM32(entry + 8) : 0;
        uint32_t op = T_OK(args) ? MEM32(args + 8) : 0xFFFFFFFFu;
        /*
         * And the argument NODE, which is what says where a condition reads
         * from. sub_00655280 -- the handler [line+4] points at for the
         * sub_005120D0 and sub_00512060 thunks -- takes (ctx, args, ...),
         * reads the 16-bit word at args+0 and dispatches on its top nibble
         * through a four-entry table at 0x007C45D8:
         *
         *   0  a script function call produces the value (sub_00506150)
         *   1  a VARIABLE: [[ctx+0x14]+0x18] + [args+8]*4   (sub_00506000)
         *   2  an immediate: [args+8]                       (sub_00506020)
         *   3  inline data at args+4                        (sub_00506030)
         *
         * So for type 1 the slot address and its current value are both
         * computable here, and a condition that never changes says which
         * dword in the target never changes -- which --poison can then watch
         * and --poke can force.
         */
        /* The WHOLE word. Its low twelve bits are the subsystem id and its
         * top nibble the access kind, but the high half is the declaration
         * INDEX into the script's own table -- which is the only part that
         * names the variable. tools/gtxvars.py resolves it. */
        uint32_t node = T_OK(args) ? MEM32(args) : 0;
        uint32_t vaddr = 0, vval = 0;
        if (((node & 0xF000u) >> 12) == 1 && T_OK(ctx)) {
            uint32_t owner = MEM32(ctx + 0x14);
            uint32_t arr = T_OK(owner) ? MEM32(owner + 0x18) : 0;
            if (T_OK(arr)) {
                vaddr = arr + (op & 0xFFFFu) * 4;
                vval = T_OK(vaddr) ? MEM32(vaddr) : 0;
            }
        }
        /* Line count and line number alone are not an identity: this front
         * end has several 25-line blocks and the first one reached got the
         * patch. Operand 0's slot pins it -- for the "For CD" While that is
         * variable 83, "Min CD Number". A slot of -1 means "any". Repeatable,
         * because a flow can have more than one gate in it. */
        for (unsigned q = 0; q < g_varat_n && T_OK(ctx); q++) {
            if ((int)n != g_varat[q].lines || (int)ln != g_varat[q].line)
                continue;
            uint32_t owner = MEM32(ctx + 0x14);
            uint32_t arr = T_OK(owner) ? MEM32(owner + 0x18) : 0;
            if (!T_OK(arr)) continue;
            uint32_t va2 = arr + (uint32_t)g_varat[q].slot * 4;
            if (!T_OK(va2) || MEM32(va2) == g_varat[q].val) continue;
            { static unsigned m;
              if (m++ < 8)
                  fprintf(stderr, "[varat] block %08X line %d of %u:"
                                  " slot %d at %08X %08X -> %08X\n",
                          g_ecx, (int)ln, n, g_varat[q].slot, va2,
                          MEM32(va2), g_varat[q].val); }
            MEM32(va2) = g_varat[q].val;
        }
        for (unsigned q = 0; q < g_jumpto_n && T_OK(args); q++) {
            if (g_jumpto[q].done) continue;
            if ((int)n != g_jumpto[q].lines || (int)ln != g_jumpto[q].line)
                continue;
            if (g_jumpto[q].slot >= 0) {
                uint32_t op0 = args + 0xC;
                if (!T_OK(op0 + 8)) continue;
                if ((MEM32(op0) & 0xF000u) != 0x1000u) continue;
                if ((int)MEM32(op0 + 8) != g_jumpto[q].slot) continue;
            }
            uint32_t was = MEM32(args + 8);
            MEM32(args + 8) = (uint32_t)g_jumpto[q].target;
            g_jumpto[q].done = 1;
            fprintf(stderr, "[jumpto] block %08X line %d of %u:"
                            " target %u -> %d\n",
                    g_ecx, (int)ln, n, was, g_jumpto[q].target);
            break;
        }
        for (unsigned q = 0; q < g_nocond_n && T_OK(args); q++) {
            if (g_nocond[q].done) continue;
            if ((int)n != g_nocond[q].lines || (int)ln != g_nocond[q].line)
                continue;
            if (g_nocond[q].slot >= 0) {
                uint32_t op0 = args + 0xC;
                if ((int)((MEM32(args) >> 16) & 0x3Fu) - 3 <= 0) continue;
                if (!T_OK(op0 + 8)) continue;
                if ((MEM32(op0) & 0xF000u) != 0x1000u) continue;
                if ((int)MEM32(op0 + 8) != g_nocond[q].slot) continue;
            }
            uint32_t was = MEM32(args);
            MEM32(args) = (was & ~0x003F0000u) | (3u << 16);
            g_nocond[q].done = 1;
            fprintf(stderr, "[nocond] block %08X line %d of %u:"
                            " header %08X -> %08X, %d operands -> 0\n",
                    g_ecx, (int)ln, n, was, MEM32(args),
                    (int)((was >> 16) & 0x3Fu) - 3);
            break;
        }
        if (g_nodedump >= 0 && (int)ln == g_nodedump && T_OK(args)) {
            /* [entry+0x18] and not [entry+8]: While::Execute takes three
             * arguments and it is the THIRD -- the line's extra field -- whose
             * [0] carries the operand count, [8] the jump target and +0xC the
             * operand list. [entry+8] is the argument block the non-control
             * lines use. Both are dumped because only one of them was ever
             * the right one. */
            /* The whole 32-byte line record first: +0 thunk, +4 the object
             * or handler, +8 the argument block, +0xC the line delta, +0x10
             * and +0x14 the jump targets, +0x18 extra, +0x1C a flag byte. An
             * If is a line whose thunk (sub_00512060) branches on its
             * handler's RESULT, so its targets live here and not in args. */
            fprintf(stderr, "[line] block=%08X line=%d of %u record:",
                    g_ecx, (int)ln, n);
            for (int k = 0; k < 0x20; k += 4)
                fprintf(stderr, " %08X", MEM32(entry + k));
            fprintf(stderr, "\n");
            uint32_t extra = MEM32(entry + 0x18);
            fprintf(stderr, "[node] block=%08X line=%d of %u"
                            " args=%08X extra=%08X count=%d:",
                    g_ecx, (int)ln, n, args, extra,
                    T_OK(extra) ? (int)(((MEM32(extra) >> 16) & 0x3Fu)) - 3 : -99);
            /* 0xC + 24 operands * 12 bytes covers the widest line seen.
             * Each operand is [word][0][slot] and the word is
             * [decl index:16][kind:4][subsystem id:12] -- the decl index is
             * what tools/gtxvars.py turns into a name. */
            int cnt = T_OK(extra) ? (int)((MEM32(extra) >> 16) & 0x3Fu) - 3 : 0;
            (void)cnt;
            for (int k = 0; k < 0x60; k += 4)
                fprintf(stderr, " %08X", MEM32(args + k));
            fprintf(stderr, " |");
            for (int k = 0; T_OK(extra) && k < 0x30; k += 4)
                fprintf(stderr, " %08X", MEM32(extra + k));
            fprintf(stderr, "\n");
        }
        /*
         * Pin the slot wherever this line mentions it, which is two different
         * places. A simple line keeps its slot at args+8 -- that is `op` --
         * and a line with an operand LIST keeps one per operand at
         * args+0xC+12i+8. The first version only looked at `op`, so
         * --varpoke 83 wrote nothing at all: every reference to slot 83 in
         * this front end is an operand, and for the While that matters most
         * `op` is the jump target.
         */
        if (g_varpoke_on && T_OK(ctx)) {
            uint32_t owner = MEM32(ctx + 0x14);
            uint32_t arr = T_OK(owner) ? MEM32(owner + 0x18) : 0;
            int cnt = T_OK(args) ? (int)((MEM32(args) >> 16) & 0x3Fu) - 3 : 0;
            if (T_OK(arr)) {
                uint32_t slots[25];
                unsigned ns = 0;
                if (cnt <= 0) {
                    if (T_OK(args) && (MEM32(args) & 0xF000u) == 0x1000u)
                        slots[ns++] = MEM32(args + 8);
                } else if (cnt <= 24) {
                    for (int k = 0; k < cnt; k++) {
                        uint32_t nd = args + 0xC + (uint32_t)k * 12;
                        if (T_OK(nd + 8) && (MEM32(nd) & 0xF000u) == 0x1000u)
                            slots[ns++] = MEM32(nd + 8);
                    }
                }
                for (unsigned k = 0; k < ns; k++) {
                    if ((slots[k] & 0xFFFFu) != g_varpoke_slot) continue;
                    uint32_t va2 = arr + (slots[k] & 0xFFFFu) * 4;
                    if (!T_OK(va2) || MEM32(va2) == g_varpoke_val) continue;
                    fprintf(stderr, "[varpoke] slot %u at %08X: %08X -> %08X"
                                    " (block %08X line %d of %u)\n",
                            g_varpoke_slot, va2, MEM32(va2), g_varpoke_val,
                            g_ecx, (int)ln, n);
                    MEM32(va2) = g_varpoke_val;
                    if (va2 == vaddr) vval = g_varpoke_val;
                }
            }
        }
        if (!g_scripttrace) return;
        fprintf(stderr, "[step] t%lu block=%08X line=%d of %u"
                        " fn=%08X vt=%08X ivt=%08X op=%d node=%04X"
                        " decl=%u var=%08X=%08X\n",
                GetCurrentThreadId(), g_ecx, (int)ln, n,
                entry ? MEM32(entry) : 0, vt, ivt, (int)op, node,
                node >> 16, vaddr, vval);
        return;
    }
    if (va != VIS_RUN_LINE) return;
    uint32_t line = MEM32(g_esp + 8);
    uint32_t obj = line >= 0x00200000u ? MEM32(line + 4) : 0;
    uint32_t vt = T_OK(obj) ? MEM32(obj) : 0;
    fprintf(stderr, "[line] t%lu vt=%08X obj=%08X\n",
            GetCurrentThreadId(), vt, obj);
}

int g_list_stubs = 0;
extern int g_no_threads;
extern int g_threadtrace;
extern int g_shim_trace;
extern unsigned g_wait_scale;
extern uint32_t g_stlwatch;
void mach_init(void);
void mach_enter(void);
void mach_leave(void);


/* ---------------------------------------------------------------- dispatch */

/* Most lifted entries have their own 16-byte block. Build the index before
 * starting worker threads and keep the sorted table for shared blocks. */
#define DISPATCH_BLOCKS (1u << 18)
static uint32_t dispatch_index[DISPATCH_BLOCKS];

static void index_dispatch(void) {
    for (uint32_t i = 0; i < recomp_dispatch_count; ++i) {
        uint32_t block = (recomp_dispatch_table[i].address - FOCOM_IMAGE_BASE) >> 4;
        if (block < DISPATCH_BLOCKS) dispatch_index[block] = i;
    }
}

recomp_func_t recomp_lookup(uint32_t va) {
    uint32_t block = (va - FOCOM_IMAGE_BASE) >> 4;
    if (block < DISPATCH_BLOCKS && recomp_dispatch_count) {
        const recomp_dispatch_entry_t* entry = &recomp_dispatch_table[dispatch_index[block]];
        if (entry->address == va) return entry->func;
    }
    if (!recomp_dispatch_count || va < recomp_dispatch_table[0].address ||
        va > recomp_dispatch_table[recomp_dispatch_count - 1].address) return NULL;
    /* The generated table is sorted by VA. */
    uint32_t lo = 0, hi = recomp_dispatch_count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        uint32_t m = recomp_dispatch_table[mid].address;
        if (m == va) return recomp_dispatch_table[mid].func;
        if (m < va) lo = mid + 1; else hi = mid;
    }
    return NULL;
}

/*
 * The hook that makes COM work. A DirectDraw vtable slot holds a synthetic VA
 * in a reserved range that contains no code; this turns it back into a host
 * function, so RECOMP_ICALL through a vtable lands in C. It was an unused stub
 * returning NULL until there was an object model to dispatch.
 */
import_fn_t ddraw_lookup_method(uint32_t va);

/*
 * --nowait: answer GamePPGlobalSysWaitIf's condition with "no".
 *
 * The boot script ends with one context on Wait Forever and one on a Wait If
 * that never clears, and the section then retires with nothing ever presented.
 * Whether the wait is the whole story or merely the last symptom cannot be read
 * off the code -- the condition is a compiled script expression. So this
 * replaces sub_005D4350 (WaitIf::Execute, vtable 0x007D1408 slot 20) with a
 * "condition false" stub and lets the script run on.
 *
 * It is a probe, not a fix: a real game skips the intro on a keypress, it does
 * not stop evaluating its conditions. `ret 0xc` is three arguments, hence
 * STDRET(4).
 */
/*
 * --switchtrace: what GamePPGlobalSysSwitch is dispatching on, and what its
 * Cases compare against.
 *
 * sub_005D0990 evaluates the switch expression and stores it at [ctx+0x80],
 * where sub_005D0520 (Case) compares it; both take (library, ctx, line), so
 * the context is the SECOND stack argument and the line record the third. The
 * current line is [ctx+0x2C] and has to be read before calling through,
 * because Execute ends by advancing it. [ctx+0x24] is the code container and
 * [container+0x1C] its line count, which is the only way here to tell one
 * script block from another.
 *
 * What it found in the front end: the 309-line page controller switches on
 * the CURRENT page id, which is 7, at lines 63, 89 and 212, and its Cases
 * compare against 5, 11, 19 and 20. So "it takes the default" is not a
 * failure -- page 7 simply has no special case. That corrected an earlier
 * reading of exactly the same trace, which is why the probe is worth keeping.
 */
/*
 * --switchtrace also reports the Cases, because "none of them matched" is only
 * half an answer. sub_005D0520 takes (library, ctx, line) like the Switch, and
 * the case's constant is an expression node at line+0x10 -- so the node's
 * words go in the report and the switch value comes from [ctx+0x80].
 */
#define CASE_EXEC 0x005D0520u

static void focom_case_probe(void) {
    uint32_t ctx = MEM32(g_esp + 8), line = MEM32(g_esp + 0xC);
    int ln = T_OK(ctx) ? (int)MEM32(ctx + 0x2C) : -1;
    uint32_t val = T_OK(ctx) ? MEM32(ctx + 0x80) : 0;
    recomp_func_t real = recomp_lookup(CASE_EXEC);
    if (!real) { RET(0); STDRET(4); return; }
    real();
    /* [ctx+0x24] is the code container and [container+0x1C] its line count,
     * which is the only way to tell one script block from another here: the
     * front end's page controller is the 309-line one. */
    uint32_t blk = T_OK(ctx) ? MEM32(ctx + 0x24) : 0;
    uint32_t cnt = T_OK(blk) ? MEM32(blk + 0x1C) : 0;
    if (cnt == 309 && T_OK(line))
        fprintf(stderr, "[case] 309:line=%d switchval=%d node=%08X %08X %08X"
                        " -> line %d\n",
                ln, (int)val, MEM32(line + 0x10), MEM32(line + 0x14),
                MEM32(line + 0x18), T_OK(ctx) ? (int)MEM32(ctx + 0x2C) : -1);
}

#define SWITCH_EXEC 0x005D0990u
int g_switchtrace = 0;

static void focom_switch_probe(void) {
    /* sub_005D0990 reads its context from [esp+0x10] AFTER two pushes, which
     * is the SECOND stack argument, and the line record from the third. */
    uint32_t ctx = MEM32(g_esp + 8), arg1 = MEM32(g_esp + 0xC);
    /* The line has to be read BEFORE: Switch::Execute ends in sub_00507050,
     * which advances it. */
    int line = T_OK(ctx) ? (int)MEM32(ctx + 0x2C) : -1;
    recomp_func_t real = recomp_lookup(SWITCH_EXEC);
    if (!real) { RET(0); STDRET(4); return; }
    real();
    uint32_t blk = T_OK(ctx) ? MEM32(ctx + 0x24) : 0;
    uint32_t cnt = T_OK(blk) ? MEM32(blk + 0x1C) : 0;
    if (T_OK(ctx) && cnt == 309)
        fprintf(stderr, "[switch] 309:line=%d value=%d\n",
                line, (int)MEM32(ctx + 0x80));
    (void)arg1;
}

#define WAITIF_EXEC 0x005D4350u
int g_nowait = 0;
int g_waittrace = 0;

static void focom_waitif_false(void) { RET(0); STDRET(4); }

/*
 * --waittrace: call the real WaitIf and say what it decided.
 *
 * The interesting number is ctx->flags at +0x30 before and after: bit 2 set
 * means "waiting", and the line at +0x2C is where it will resume. A Wait If
 * that is evaluated ONCE and never again is the shape of an event-driven wait
 * -- sub_00506EC0 registers against a queue rather than polling -- so the
 * question a poll-shaped reading would ask ("why is the condition still true")
 * is the wrong one; the question is which post never happens.
 *
 * recomp_lookup goes to the generated dispatch table, which this override is
 * not in, so it returns the real body.
 */
static void focom_waitif_probe(void) {
    uint32_t ctx = MEM32(g_esp + 8);
    uint32_t ln = ctx >= 0x00200000u ? MEM32(ctx + 0x2C) : 0;
    uint32_t before = ctx >= 0x00200000u ? MEM32(ctx + 0x30) : 0;
    recomp_func_t real = recomp_lookup(WAITIF_EXEC);
    if (!real) { RET(0); STDRET(4); return; }
    real();
    uint32_t after = ctx >= 0x00200000u ? MEM32(ctx + 0x30) : 0;
    fprintf(stderr, "[waitif] ctx=%08X line=%u flags %08X -> %08X resume=%u%s\n",
            ctx, ln, before, after,
            ctx >= 0x00200000u ? MEM32(ctx + 0x2C) : 0,
            (after & 4) ? "  WAITING" : "");
}

/*
 * sub_00506EC0 is what WaitIf asks. Its first argument is not a value but an
 * OBJECT -- the condition expression evaluates to a reference, and the wait is
 * registered against it (the body calls [obj vtable + 0x78] and then walks the
 * context's event queue at [ctx+0x24]). So the vtable of that object names the
 * thing the boot script is waiting for, which is the whole question.
 */
#define WAIT_DECIDE 0x00506EC0u

static void focom_waitdecide_probe(void) {
    uint32_t obj = MEM32(g_esp + 4), cond = MEM32(g_esp + 8);
    fprintf(stderr, "[waiton] obj=%08X vt=%08X cond=%u ctx=%08X\n",
            obj, obj >= 0x00200000u ? MEM32(obj) : 0, cond, g_ecx);
    recomp_func_t real = recomp_lookup(WAIT_DECIDE);
    if (!real) { RET(0); STDRET(3); return; }
    real();
    fprintf(stderr, "[waiton] -> %u\n", g_eax & 0xFFu);
}

static void focom_set_sound_listener(void) {
    /* Even an explicit update to (0,0,0) belongs to the game. Both audio
     * methods are dispatched indirectly in the supported executable. */
    g_guest_sound_listener = g_ecx;
    recomp_lookup(SET_SOUND_LISTENER)();
}

static void focom_positional_sound(void) {
    recomp_func_t real = recomp_lookup(POSITIONAL_SOUND);
    uint32_t manager = g_ecx;
    float position[3];
    if (!real) { RET(0); STDRET(7); return; }
    if (manager == g_guest_sound_listener || !vx_readable(manager, 0x30, crt_heap_top()) ||
        MEM32(manager) != MILES_SOUND_VTABLE || MEM32(manager + 0x24) ||
        MEM32(manager + 0x28) || MEM32(manager + 0x2C) || !ddraw_audio_view_position(position)) {
        real();
        return;
    }

    /* Supply the last perspective view only while this call evaluates the
     * distance. Original listener updates take precedence. */
    void* listener = (void*)(uintptr_t)ADDR(manager + 0x24);
    memcpy(listener, position, sizeof position);
    real();
    if (manager != g_guest_sound_listener && vx_readable(manager, 0x30, crt_heap_top()) &&
        MEM32(manager) == MILES_SOUND_VTABLE && !memcmp(listener, position, sizeof position))
        memset(listener, 0, sizeof position);
}

static int is_screen_size_setting(void) {
    uint32_t section = MEM32(g_esp + 4), name = MEM32(g_esp + 8);
    uint32_t top = crt_heap_top();
    return vx_readable(section, sizeof "Settings\\Screen", top) &&
           vx_readable(name, sizeof "Size", top) &&
           !memcmp((const void*)(uintptr_t)ADDR(section), "Settings\\Screen", sizeof "Settings\\Screen") &&
           !memcmp((const void*)(uintptr_t)ADDR(name), "Size", sizeof "Size");
}

static void focom_read_setting_dword(void) {
    if (is_screen_size_setting()) {
        RET((uint32_t)g_screen_size);
        STDRET(3);
        return;
    }
    recomp_lookup(READ_SETTING_DWORD)();
}

static void focom_write_setting_dword(void) {
    if (is_screen_size_setting()) {
        STDRET(3);
        return;
    }
    recomp_lookup(WRITE_SETTING_DWORD)();
}

static void focom_sky_dome_script(void) {
    /* The script dispatch is indirect, but the mesh builder is a direct
     * guest call. Only enable the entry hook while this script executes. */
    void (*previous)(uint32_t) = recomp_trace_extra;
    recomp_trace_extra = focom_trace_extra;
    recomp_lookup(SKY_DOME_SCRIPT)();
    recomp_trace_extra = previous;
}

/* During voice registration the guest scans thousands of dataset names
 * for each line without calling timeGetTime. Service the timer between
 * searches while leaving the guest's comparisons and result untouched. */
#define FIND_DATASET_NAME 0x0052E8D0u
void mm_timer_yield_pending(void);
static void focom_find_dataset_name(void) {
    mm_timer_yield_pending();
    recomp_lookup(FIND_DATASET_NAME)();
}

/* GamePP Wait counts script ticks at 8 Hz. In the DE Fade Out Plate
 * script the 40-tick hold follows the load request and runs alongside
 * room setup. Shorten only this timer. Keep WaitIf, fade completion,
 * dialogue and the room-specific initialization barriers untouched. */
#define GAMEPP_WAIT 0x005D4690u
static void shorten_room_hold(uint32_t ctx, uint32_t args) {
    if (!T_OK(args) || MEM32(args) != 0x00451000u || MEM32(args + 4) != 140 ||
        MEM32(args + 8) != 0x02083020u || MEM32(args + 12) != 40 ||
        !T_OK(ctx) || MEM32(ctx + 0x2c) != 3 || (MEM32(ctx + 0x30) & 1)) return;
    uint32_t elapsed = MEM32(ctx + 0x7c);
    if (elapsed != 7 && elapsed != 15) return;
    uint32_t owner = MEM32(ctx + 20), top = crt_heap_top();
    if (!vx_readable(owner, 44, top) || MEM32(owner) != 0x007C5DF8u ||
        MEM32(owner + 40) != 260) return;
    uint32_t vars = MEM32(owner + 24);
    if (!vx_readable(vars, 260 * 4, top)) return;

    /* Plate Enabler saves the selected plate in slot 23.
     * 0/1 and 9/10 are briefings, 2/3 are hangars. */
    uint32_t plate = MEM32(vars + 23*4);
    int briefing = plate <= 1 || plate == 9 || plate == 10;
    int hangar = plate == 2 || plate == 3;
    if ((briefing && elapsed == 7) || (hangar && elapsed == 15)) {
        /* The original call increments the counter and performs the
         * normal resume on the final tick. Never mutate a shared wait. */
        MEM32(ctx + 0x7c) = 39;
        fprintf(stderr, "[room] plate=%u hold=%u/40 ticks\n", plate, elapsed+1);
    }
}

static void focom_room_wait(void) {
    shorten_room_hold(MEM32(g_esp + 8), MEM32(g_esp + 12));
    recomp_lookup(GAMEPP_WAIT)();
}

/* Let GamePPGlobalSysArrayTypeDef resolve the element (including its bounds
 * check) before applying the optional test rule. No per-frame heap scan
 * or script tracing is needed, even with the launcher debugger disabled. */
#define GAMEPP_ARRAY_ACCESS 0x0065B950u
static void focom_command_points(void) {
    static FocomPointsMode mode;
    uint32_t operand = MEM32(g_esp + 12), ctx = MEM32(g_esp + 16);
    recomp_lookup(GAMEPP_ARRAY_ACCESS)();
    if (!g_eax || !T_OK(operand) || !T_OK(ctx)) return;
    uint32_t node = MEM32(operand);
    if (node != CP_PLAYER_IS_HUMAN && node != CP_SHUFFLED_SLOTS
        && node != CP_HANGAR_BAY && node != CP_COMMAND_PTS)
        return;

    uint32_t top = crt_heap_top();
    /* A synchronous message can keep its context on a guest worker stack. */
    if (!vx_committed(ctx, 24)) return;
    uint32_t owner = MEM32(ctx + 20);
    if (!vx_readable(owner, 44, top) || MEM32(owner) != 0x007C5DF8u) return;
    uint32_t vars = MEM32(owner + 24), words = MEM32(owner + 40);
    if (words > CP_OPENING_WORDS || !vx_readable(vars, words * 4, top) ||
        g_eax < vars || g_eax - vars >= words * 4 || ((g_eax - vars) & 3)) return;

    uint32_t *v = (uint32_t *)ADDR(vars);
    uint32_t slot = (g_eax - vars) / 4;
    float before;
    memcpy(&before, &v[slot], sizeof before);
    FocomPointsTarget previous = mode.target;
    int changed = focom_refill_points(&mode, node, v, words, slot);
    const char *name = mode.target == CP_SKIRMISH ? "skirmish" : "scenario";
    if (mode.target != CP_INACTIVE && previous != mode.target)
        fprintf(stderr, "[command-points] offline %s detected\n", name);
    if (changed)
        fprintf(stderr, "[command-points] %s team=%u %.1f -> 9999\n", name,
                v[CP_PLAYER_TEAM], (double)before);
}

static recomp_func_t dispatch_override(uint32_t va) {
    if (va == GAMEPP_WAIT) return focom_room_wait;
    if (va == GAMEPP_ARRAY_ACCESS && g_unlimited_cp) return focom_command_points;
    if (va == FIND_DATASET_NAME) return focom_find_dataset_name;
    if (va == SKY_DOME_SCRIPT) return focom_sky_dome_script;
    if (g_screen_size >= 0 && va == READ_SETTING_DWORD) return focom_read_setting_dword;
    if (g_screen_size >= 0 && va == WRITE_SETTING_DWORD) return focom_write_setting_dword;
    if (g_camera_sound_listener) {
        if (va == POSITIONAL_SOUND) return focom_positional_sound;
        if (va == SET_SOUND_LISTENER) return focom_set_sound_listener;
    }
    if (g_nowait && va == WAITIF_EXEC) return (recomp_func_t)focom_waitif_false;
    if (g_waittrace && va == WAITIF_EXEC)
        return (recomp_func_t)focom_waitif_probe;
    if (g_waittrace && va == WAIT_DECIDE)
        return (recomp_func_t)focom_waitdecide_probe;
    if (g_switchtrace && va == SWITCH_EXEC)
        return (recomp_func_t)focom_switch_probe;
    if (g_switchtrace && va == CASE_EXEC)
        return (recomp_func_t)focom_case_probe;
    return (recomp_func_t)ddraw_lookup_method(va);
}

/* Most virtual calls target 16-byte aligned game routines. Fold the
 * session's immutable overrides into their entries. Keep recomp_lookup
 * unchanged so an override can still invoke the original guest body.
 * Imports and synthetic COM methods always retain their live lookup. */
static recomp_func_t aligned_calls[DISPATCH_BLOCKS];
static int aligned_ready;
#include "indirect_host.h"

static void prepare_indirect_calls(void) {
    for (uint32_t i = 0; i < recomp_dispatch_count; ++i) {
        const recomp_dispatch_entry_t *entry = &recomp_dispatch_table[i];
        uint32_t offset = entry->address - FOCOM_IMAGE_BASE;
        if (offset >= DISPATCH_BLOCKS * 16u || (offset & 15u)) continue;
        recomp_func_t special = dispatch_override(entry->address);
        aligned_calls[offset >> 4] = special ? special : recomp_lookup(entry->address);
    }
    aligned_ready = 1;
    focom_publish_calls();
}

recomp_func_t recomp_lookup_manual(uint32_t va) {
    uint32_t offset = va - FOCOM_IMAGE_BASE;
    if (aligned_ready && offset < DISPATCH_BLOCKS * 16u && !(offset & 15u)) {
        recomp_func_t fn = aligned_calls[offset >> 4];
        if (fn) return fn;
    }
    return dispatch_override(va);
}

/* A hand-written shim (shims_impl.c) beats the generated stub. Resolved once
 * per IAT slot and cached, because this is on the indirect-call path. */
import_fn_t shim_real_import(const char* qualified_name);

static import_fn_t g_resolved[512];
static unsigned g_import_index[512];
static int g_resolved_done = 0;

static void resolve_imports(void) {
    unsigned real = 0;
    for (unsigned i = 0; i < g_import_count && i < 512; i++) {
        import_fn_t f = shim_real_import(g_imports[i].name);
        g_resolved[i] = f ? f : g_imports[i].fn;
        g_import_index[(g_imports[i].iat_va >> 2) & 511] = i;
        if (f) real++;
    }
    g_resolved_done = 1;
    printf("  real shims installed:         %u of %u\n", real, g_import_count);
    /* Which imports are still generated stubs. A stub is not neutral -- it
     * returns without filling its out parameters, so the caller reads whatever
     * was on the stack. Listing them up front beats discovering each one as a
     * fault. */
    if (g_list_stubs) {
        for (unsigned i = 0; i < g_import_count && i < 512; i++)
            if (!shim_real_import(g_imports[i].name))
                printf("    stub: %s\n", g_imports[i].name);
    }
}

/* The name of the import the machine is inside. A fault in a host DLL means a
 * shim handed Windows a bad pointer, and without this the only evidence is an
 * address in msvcrt.dll that names neither the shim nor the caller. */

recomp_func_t recomp_lookup_import(uint32_t va) {
    if (!g_resolved_done) resolve_imports();
    unsigned slot = g_import_index[(va >> 2) & 511];
    if (slot < g_import_count && g_imports[slot].iat_va == va) {
        g_cur_import = g_imports[slot].name;
        return g_resolved[slot];
    }
    for (unsigned i = 0; i < g_import_count; i++)
        if (g_imports[i].iat_va == va) {
            g_cur_import = g_imports[i].name;
            return (i < 512) ? g_resolved[i] : g_imports[i].fn;
        }
    return NULL;
}

/*
 * A function the catalog knows but the current closure did not lift. Naming it
 * and stopping is the point: it says exactly which VA to add next, which a bare
 * "unresolved VA" cannot. See run_lift.py.
 */
void recomp_not_lifted(uint32_t va) {
    fprintf(stderr,
        "\n[not-lifted] sub_%08X  (called from 0x%08X)\n"
        "  Widen the closure:  py -3 run_lift.py --roots 0x%08X\n"
        "  or raise --max, or --all.\n", va, g_cur_func, va);
    exit(2);
}

/* ---------------------------------------------------------------- display */

/* g_hwnd is declared up with --windows, which reports it. */
static HDC     g_memdc;
static HBITMAP g_dib;
static void*   g_dibbits;
static int     g_w = 640, g_h = 480;
static const char* g_loading_screenshot;

/*
 * The splash screen is a dialog, and its whole appearance lives in the game's
 * own dialog procedure at 0x00401770: WM_INITDIALOG loads BITMAP 102,
 * WM_PAINT StretchBlts it and draws the window title over it twice for a drop
 * shadow. So the host provides the window and forwards messages into the
 * lifted procedure -- the pixels are the game's code, not ours.
 */

uint32_t h2i(HANDLE h);
uint32_t call_lifted_stdcall4(recomp_func_t f, uint32_t a, uint32_t b,
                              uint32_t c, uint32_t d);

static int g_use_lifted_paint = 0;

uint32_t win_main(uint32_t* target_hwnd);   /* shims_impl.c */

static int forward_to_lifted(HWND h, UINT m, WPARAM w, LPARAM l, uint32_t* out) {
    if (!g_use_lifted_paint) return 0;
    recomp_func_t f = recomp_lookup(FOCOM_SPLASH_DLGPROC);
    if (!f) return 0;
    uint32_t save_esp = g_esp;
    *out = call_lifted_stdcall4(f, h2i(h), m, (uint32_t)w, (uint32_t)l);
    if (g_esp != save_esp) {
        fprintf(stderr, "[stack] dlgproc msg 0x%04X left esp at 0x%08X, "
                        "expected 0x%08X\n", m, g_esp, save_esp);
        g_esp = save_esp;
    }
    return 1;
}

/*
 * Forward input to the game's own window procedure.
 *
 * The host window has the pixels; the game's window has the procedure. See
 * win_main() in shims_impl.c for why they are not the same window. Mouse and
 * key messages that arrive here are handed to the game's procedure with the
 * game's own HWND substituted, which is what its code compares against.
 *
 * lParam for the mouse messages is already a packed pair of client
 * coordinates, and both windows have a client area of the same size, so it
 * passes through unchanged.
 *
 * This is a leftover path now, and harmless. The host window is hidden as
 * soon as the game's exists (see host_present), so Windows delivers input
 * straight to the game's own window on the thread that pumps it, which is
 * what should happen. It stays for the window that exists BEFORE the game
 * makes its own -- and because nothing pumps the host queue anyway, the main
 * thread being inside lifted code for the whole run.
 *
 * ponytail: mouse and keys only. No WM_SETFOCUS, no WM_ACTIVATE, no capture,
 * no WM_CHAR translation -- add them when something is observed to want one.
 */
static int host_input(UINT m, WPARAM w, LPARAM l) {
    uint32_t proc, thwnd;
    switch (m) {
    case WM_MOUSEMOVE: case WM_LBUTTONDOWN: case WM_LBUTTONUP:
    case WM_LBUTTONDBLCLK: case WM_RBUTTONDOWN: case WM_RBUTTONUP:
    case WM_MBUTTONDOWN: case WM_MBUTTONUP: case WM_MOUSEWHEEL:
    case WM_KEYDOWN: case WM_KEYUP: case WM_SYSKEYDOWN: case WM_SYSKEYUP:
        break;
    default:
        return 0;
    }
    proc = win_main(&thwnd);
    recomp_func_t f = proc ? recomp_lookup(proc) : NULL;
    if (!proc || !thwnd || !f) return 0;
    uint32_t save_esp = g_esp;
    call_lifted_stdcall4(f, thwnd, m, (uint32_t)w, (uint32_t)l);
    if (g_esp != save_esp) {
        fprintf(stderr, "[stack] wndproc msg 0x%04X left esp at 0x%08X, "
                        "expected 0x%08X\n", m, g_esp, save_esp);
        g_esp = save_esp;
    }
    return 1;
}

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_DISPLAYCHANGE) host_check_display_change();
    if (m == WM_WINDOWPOSCHANGING) {
        LRESULT result = DefWindowProcA(h, m, w, l);
        host_limit_output(h, (WINDOWPOS*)l);
        return result;
    }
    uint32_t r = 0;
    if (host_input(m, w, l)) return 0;
    switch (m) {
    case WM_CLOSE: PostQuitMessage(0); return 0;
    case WM_PAINT:
        if (forward_to_lifted(h, m, w, l, &r)) return 0;
        {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(h, &ps);
            if (g_memdc) BitBlt(dc, 0, 0, g_w, g_h, g_memdc, 0, 0, SRCCOPY);
            EndPaint(h, &ps);
        }
        return 0;
    default: break;
    }
    return DefWindowProcA(h, m, w, l);
}

/* Create the host window and an 8bpp-into-32bpp backing surface. The game's
 * own renderer has a memory path (RE3D's CDD7MemRenderer), so what it wants
 * from us first is a lockable surface, not Direct3D. */
uint32_t host_create_window(const char* title, int show) {
    WNDCLASSA wc = {0};
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = "FocomRecomp";
    wc.hCursor = LoadCursorA(NULL, (LPCSTR)IDC_ARROW);
    RegisterClassA(&wc);

    /*
     * An ordinary titled window, centred. The splash paint code does:
     *
     *     GetWindowRect(hwnd, &rc);
     *     StretchBlt(dst, 0, 0, rc.right, rc.bottom, src, 0, 0, 640, 480, SRCCOPY);
     *
     * -- it passes right/bottom straight in as the destination width and
     * height, which is only true for a window whose rect starts at (0,0), and
     * the game's own setup guarantees that by positioning the splash
     * full-screen at the origin (GetSystemMetrics + SetWindowPos). Left alone,
     * a window at any other position makes right/bottom screen coordinates and
     * the blit overstretches: the first render asked for 812x675 of a 640x480
     * bitmap and came out zoomed into its top-left corner.
     *
     * The fix is not to move the window to the origin -- that gives a
     * borderless thing sitting on top of everything. It is to make the
     * GetWindowRect shim answer with the rect the game assumes it has, which is
     * the client area at the origin. See imp_GetWindowRect in shims_impl.c.
     */
    RECT r = {0, 0, g_w, g_h};
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    int ww = r.right - r.left, wh = r.bottom - r.top;
    int sx, sy;
    host_center_output(&sx, &sy, &ww, &wh);
    g_hwnd = CreateWindowExA(0, wc.lpszClassName, title ? title : "Force Commander (recomp)",
                             WS_OVERLAPPEDWINDOW, sx, sy,
                             ww, wh, NULL, NULL, wc.hInstance, NULL);
    if (!g_hwnd) return 0;

    BITMAPINFO bi = {0};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = g_w;
    bi.bmiHeader.biHeight = -g_h;          /* top-down */
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    HDC dc = GetDC(g_hwnd);
    g_memdc = CreateCompatibleDC(dc);
    g_dib = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &g_dibbits, NULL, 0);
    SelectObject(g_memdc, g_dib);
    ReleaseDC(g_hwnd, dc);

    /* Shown only when it is the window the user will look at. Running the
     * game, it is not: the game makes its own, Windows delivers input there,
     * and host_present blits the frames there. Two windows -- one fullscreen
     * and white with the game's loading panel, one small with the actual
     * frames -- was what the split looked like from outside. */
    if (show) ShowWindow(g_hwnd, SW_SHOWNOACTIVATE);
    return (uint32_t)(uintptr_t)g_hwnd;
}

/*
 * Blit straight to the window, rather than invalidating and calling
 * UpdateWindow.
 *
 * UpdateWindow sends WM_PAINT, and SendMessage to a window owned by ANOTHER
 * thread blocks until that thread pumps. The game's renderer runs on a Ronin
 * worker and the window belongs to the main thread, which at that moment is
 * inside its own wait -- so the first Flip the game ever issued hung the
 * process, and the watchdog reported "no lifted call for 90 s" with
 * CDD7FSScreen::Present at the top of the entry trace.
 *
 * GetDC/BitBlt/ReleaseDC on another thread's window is allowed and does not
 * wait for anybody. WM_PAINT still repaints from the same DIB on expose.
 *
 * ponytail: no lock around g_memdc, so a WM_PAINT on the main thread can blit
 * from it while a worker blits from it too. Both are reads of the same bits
 * and the worst case is one torn frame. Add a critical section if tearing ever
 * matters more than the frame rate.
 */
/*
 * One window, and it is the game's.
 *
 * There were two, and they were visibly two: a fullscreen white one with
 * "Force Commander" in yellow at the bottom -- the game's own window, with its
 * GDI loading panel -- and a smaller one beside it with the actual rendered
 * frames. The host makes the second because something has to exist before the
 * game calls CreateWindowExA, and the frames were going there while every
 * mouse and key message Windows delivered went to the game's.
 *
 * So the moment the game's window exists, that is where the frames go, and
 * running the game no longer shows the host's window at all. Presenting is a
 * GetDC/BitBlt/ReleaseDC from whichever thread flipped, which is allowed
 * cross-thread and waits for nobody -- unlike UpdateWindow, which hung the
 * first Flip the game ever issued, because SendMessage to another thread's
 * window blocks until that thread pumps.
 *
 * Hiding the host window from here was tried and is the same trap by another
 * door: ShowWindow SENDS WM_SHOWWINDOW, the host window belongs to the main
 * thread, and the main thread is inside lifted code from the entry point
 * until the game exits. It hung on the first present, with
 * CDD7FSScreen::Present at the top of the entry trace. So the host window is
 * simply never shown when the game is going to make its own -- see the `show`
 * argument to host_create_window.
 *
 * StretchBlt rather than BitBlt: the game's window is sized for the exclusive
 * fullscreen mode it asked for, and the rendered surface is 640x480, so the
 * two are only the same size by accident. StretchBlt with an equal source and
 * destination is a BitBlt.
 */
void* win_main_hwnd(void);               /* shims_impl.c */

static void draw_frame_rate(HDC dc, RECT box) {
    static ULONGLONG start;
    static unsigned frames;
    static char label[32] = " FPS ... ";
    ULONGLONG now = GetTickCount64();
    if (!start || now - start > 3000) {
        start = now;
        frames = 0;
        strcpy(label, " FPS ... ");
    } else {
        ++frames;
    }
    if (now - start >= 500) {
        snprintf(label, sizeof label, " %.1f FPS ", frames * 1000.0 / (now - start));
        frames = 0;
        start = now;
    }
    HGDIOBJ font = SelectObject(dc, GetStockObject(DEFAULT_GUI_FONT));
    int mode = SetBkMode(dc, OPAQUE);
    COLORREF bg = SetBkColor(dc, RGB(12,16,20));
    COLORREF fg = SetTextColor(dc, RGB(255,222,128));
    static int reported;
    if (ExtTextOutA(dc, box.left+3, box.top+3, ETO_OPAQUE | ETO_CLIPPED, &box,
                    label, (UINT)strlen(label), NULL) &&
        !reported && label[1] >= '0' && label[1] <= '9') {
        fprintf(stderr, "[output] FPS overlay:%s\n", label);
        reported = 1;
    }
    SetTextColor(dc, fg);
    SetBkColor(dc, bg);
    SetBkMode(dc, mode);
    SelectObject(dc, font);
}

static HWND drawable;
static int direct_visible;
static LRESULT CALLBACK drawable_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_NCHITTEST) return HTTRANSPARENT;
    if (m == WM_ERASEBKGND) return 1;
    return DefWindowProcW(h,m,w,l);
}

void host_create_drawable(HWND parent) {
    if (!getenv("FOCOM_GL_PRESENT_FROM") || getenv("FOCOM_GDI_PRESENT")) return;
    WNDCLASSW cls = {0};
    cls.style = CS_OWNDC;
    cls.lpszClassName = L"FocomRenderView";
    cls.hInstance = GetModuleHandleW(NULL);
    cls.lpfnWndProc = drawable_proc;
    if (!RegisterClassW(&cls) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return;
    RECT c;
    if (!GetClientRect(parent,&c)) return;
    drawable = CreateWindowExW(WS_EX_NOPARENTNOTIFY | WS_EX_NOACTIVATE,cls.lpszClassName,L"",
        WS_CHILD | WS_DISABLED,0,0,c.right,c.bottom,parent,NULL,cls.hInstance,NULL);
    direct_visible = 0;
}

void host_direct_visible(int visible) {
    if (drawable && direct_visible != visible) {
        ShowWindowAsync(drawable,visible ? SW_SHOWNOACTIVATE : SW_HIDE);
        direct_visible = visible;
    }
}

/* The SMUSH worker draws into the parent DC. The window owner can spend
 * the entire film inside a guest wait, so a queued SW_HIDE alone leaves
 * the last GL frame covering the movie. */
static volatile LONG movie_workers;

void host_begin_movie_worker(void) {
    InterlockedIncrement(&movie_workers);
    HWND parent = (HWND)win_main_hwnd();
    DWORD owner = parent ? GetWindowThreadProcessId(parent, NULL) : 0;
    fprintf(stderr, "[smush] Window owner=%lu launcher=%lu direct=%d\n",
            owner, GetCurrentThreadId(), direct_visible);
    if (drawable && direct_visible && owner == GetCurrentThreadId() && getenv("FOCOM_MOVIE_GDI")) {
        ShowWindow(drawable, SW_HIDE);
        direct_visible = 0;
    }
}

/* Only the movie worker uses this compatibility context. The game keeps
 * its core profile, framebuffer bindings and texture cache untouched. */
static __declspec(thread) HGLRC movie_context;
static __declspec(thread) int movie_gl_failed;

void host_end_movie_worker(void) {
    if (movie_context) {
        wglDeleteContext(movie_context);
        movie_context = NULL;
    }
    InterlockedDecrement(&movie_workers);
}

DWORD host_wait_for_worker(HANDLE handle, DWORD timeout) {
    HWND window;
    if (!movie_workers || timeout < 50 || !(window = (HWND)win_main_hwnd()) ||
        GetWindowThreadProcessId(window, NULL) != GetCurrentThreadId())
        return WaitForSingleObject(handle, timeout);
    ULONGLONG start = GetTickCount64();
    DWORD remaining = timeout;
    while (movie_workers && remaining > 50) {
        DWORD result = WaitForSingleObject(handle, 50);
        if (result != WAIT_TIMEOUT) return result;
        /* Service sent messages without consuming the game's input queue. */
        MSG msg;
        PeekMessageW(&msg, NULL, 0, 0, PM_NOREMOVE | PM_NOYIELD);
        if (timeout != INFINITE) {
            ULONGLONG elapsed = GetTickCount64() - start;
            remaining = elapsed < timeout ? timeout - (DWORD)elapsed : 0;
        }
    }
    return WaitForSingleObject(handle, remaining);
}

int host_direct_view(focom_display* out) {
    RECT c, old;
    HWND parent = (HWND)win_main_hwnd();
    if (!drawable || !parent || GetParent(drawable) != parent || !IsWindowVisible(parent) ||
        !GetClientRect(parent,&c) || !GetClientRect(drawable,&old) || c.right <= 0 || c.bottom <= 0) return 0;
    if (old.right != c.right || old.bottom != c.bottom) {
        SetWindowPos(drawable,NULL,0,0,c.right,c.bottom,
                     SWP_ASYNCWINDOWPOS|SWP_NOACTIVATE|SWP_NOZORDER);
        return 0;
    }
    RECT view = g_fit_game_window ? host_fit_viewport(c,g_w,g_h) : c;
    *out = (focom_display){drawable,c.right,c.bottom,view.left,view.top,
                          view.right-view.left,view.bottom-view.top};
    if (g_show_fps) {
        static HDC overlay;
        static void* pixels;
        if (!overlay) {
            BITMAPINFO info = {0};
            info.bmiHeader = (BITMAPINFOHEADER){sizeof(BITMAPINFOHEADER),82,-20,1,32,BI_RGB};
            overlay = CreateCompatibleDC(NULL);
            HBITMAP image = CreateDIBSection(overlay,&info,DIB_RGB_COLORS,&pixels,NULL,0);
            if (!overlay || !image || !SelectObject(overlay,image)) {
                if (image) DeleteObject(image);
                if (overlay) DeleteDC(overlay);
                overlay = NULL;
                return 0;
            }
        }
        draw_frame_rate(overlay,(RECT){0,0,82,20});
        GdiFlush();
        out->overlay = pixels;
        out->overlay_width = 82;
        out->overlay_height = 20;
    }
    return 1;
}

static int host_blit_frame(const void* pixels, int width, int height, int movie) {
    host_direct_visible(0);
    static HWND reported_window;
    static RECT reported_view, reported_client;
    HWND target = (HWND)win_main_hwnd();
    if (!target) target = g_hwnd;
    if (!target) return 0;
    HDC dc = GetDC(target);
    if (!dc) return 0;
    RECT c;
    if (!GetClientRect(target, &c) || c.right <= 0 || c.bottom <= 0) {
        c.left = c.top = 0; c.right = g_w; c.bottom = g_h;
    }
    RECT view = movie ? host_fit_viewport(c, width, height) :
                g_fit_game_window ? host_fit_viewport(c, g_w, g_h) : c;
    int view_w = view.right - view.left, view_h = view.bottom - view.top;
    host_clear_bars(dc, c, view);
    /* GDI defaults to BLACKONWHITE, which bitwise-ANDs adjacent colors
     * when shrinking (e.g. 1280x1024 into a 1096x877 client viewport). */
    /* Preserve whole texels at native game scale. Only supersampled buffers
     * need the much slower averaging filter. */
    int filter = pixels && !movie && (width > g_w || height > g_h);
    RECT box = {view.left+8, view.top+8, view.left+90, view.top+28};
    int overlay = g_show_fps && !movie;
    int saved = overlay ? SaveDC(dc) : 0;
    if (saved) ExcludeClipRect(dc, box.left, box.top, box.right, box.bottom);
    int old_mode = SetStretchBltMode(dc, filter ? HALFTONE : COLORONCOLOR);
    POINT origin = {0};
    if (filter) SetBrushOrgEx(dc, 0, 0, &origin);
    int displayed;
    if (pixels) {
        BITMAPINFO info = {0};
        info.bmiHeader.biSize = sizeof info.bmiHeader;
        info.bmiHeader.biWidth = width;
        info.bmiHeader.biHeight = -height;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        int lines = StretchDIBits(dc, view.left, view.top, view_w, view_h, 0, 0, width, height,
                                  pixels, &info, DIB_RGB_COLORS, SRCCOPY);
        displayed = lines != 0 && lines != GDI_ERROR;
    } else if (view_w == g_w && view_h == g_h) {
        displayed = BitBlt(dc, view.left, view.top, g_w, g_h, g_memdc, 0, 0, SRCCOPY);
    } else {
        displayed = StretchBlt(dc, view.left, view.top, view_w, view_h,
                   g_memdc, 0, 0, g_w, g_h, SRCCOPY);
    }
    if (filter) SetBrushOrgEx(dc, origin.x, origin.y, NULL);
    if (old_mode) SetStretchBltMode(dc, old_mode);
    if (saved) RestoreDC(dc, saved);
    if (displayed && overlay) draw_frame_rate(dc, box);
    ReleaseDC(target, dc);
    if (g_fit_game_window && IsWindowVisible(target) &&
        (target != reported_window || !EqualRect(&view, &reported_view) || !EqualRect(&c, &reported_client))) {
        fprintf(stderr, "[output] fitted client %ldx%ld, viewport %d,%d %dx%d, guest %dx%d\n",
                c.right, c.bottom, (int)view.left, (int)view.top, view_w, view_h, g_w, g_h);
        reported_view = view;
        reported_client = c;
    }
    if (target != reported_window && IsWindowVisible(target)) {
        window_row(target, 0);
        reported_window = target;
    }
    return displayed;
}

void host_present(void) {
    host_blit_frame(NULL, 0, 0, 0);
}

int host_present_image(const void* pixels, int width, int height) {
    return host_blit_frame(pixels, width, height, 0);
}

/* Keep swapping the same visible surface during a campaign movie.
 * GDI on the parent can remain hidden by a fullscreen driver's last swap. */
static int movie_swap(const void *pixels, int width, int height) {
    RECT client;
    if (!GetClientRect(drawable, &client) || IsRectEmpty(&client)) return 0;
    HDC dc = GetDC(drawable);
    if (!dc) return 0;
    HDC previous_dc = wglGetCurrentDC();
    HGLRC previous = wglGetCurrentContext();
    int first = !movie_context, ok = 0;
    static __declspec(thread) int texture_width, texture_height;
    int resize = first || width != texture_width || height != texture_height;
    if (first) movie_context = wglCreateContext(dc);
    if (movie_context && wglMakeCurrent(dc, movie_context)) {
        RECT view = host_fit_viewport(client, width, height);
        glViewport(view.left, client.bottom-view.bottom, view.right-view.left, view.bottom-view.top);
        glClear(GL_COLOR_BUFFER_BIT);
        if (first) {
            glEnable(GL_TEXTURE_2D);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        }
        if (resize) {
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, width, height, 0, GL_BGRA_EXT, GL_UNSIGNED_BYTE, NULL);
            texture_width = width;
            texture_height = height;
        }
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, GL_BGRA_EXT, GL_UNSIGNED_BYTE, pixels);
        glBegin(GL_QUADS);
        glTexCoord2f(0, 0); glVertex2f(-1,  1);
        glTexCoord2f(0, 1); glVertex2f(-1, -1);
        glTexCoord2f(1, 1); glVertex2f( 1, -1);
        glTexCoord2f(1, 0); glVertex2f( 1,  1);
        glEnd();
        ok = glGetError() == GL_NO_ERROR && SwapBuffers(dc);
        if (!wglMakeCurrent(previous_dc, previous)) wglMakeCurrent(NULL, NULL);
        if (resize && ok)
            fprintf(stderr, "[smush] OpenGL movie %ldx%ld on %ldx%ld\n",
                    view.right-view.left, view.bottom-view.top, client.right, client.bottom);
    }
    ReleaseDC(drawable, dc);
    return ok;
}

int host_present_movie(const void* pixels, int width, int height) {
    if (direct_visible && drawable && !movie_gl_failed && !getenv("FOCOM_MOVIE_GDI")) {
        if (movie_swap(pixels, width, height)) return 1;
        movie_gl_failed = 1;
        fprintf(stderr, "[smush] OpenGL movie failed, falling back to GDI\n");
    }
    static unsigned samples;
    if ((samples++ % 75) == 0) {
        HWND target = (HWND)win_main_hwnd();
        fprintf(stderr, "[smush] Presentation visible=%d gl_visible=%d hung=%d\n",
                IsWindowVisible(target), drawable && IsWindowVisible(drawable), IsHungAppWindow(target));
    }
    return host_blit_frame(pixels, width, height, 1);
}

int host_pump(void) {
    MSG msg;
    while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) return 0;
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    return 1;
}

/*
 * The backing DIB belongs to the host. Normal play presents it in the guest
 * window; resizing the hidden host window would synchronously message its owner.
 */
int host_resize(int w, int h) {
    if (w <= 0 || h <= 0 || !g_memdc) return 0;
    if (w == g_w && h == g_h) return g_dibbits != NULL;
    BITMAPINFO bi = {0};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = NULL;
    HBITMAP replacement = CreateDIBSection(NULL, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (!replacement) return 0;
    HGDIOBJ selected = SelectObject(g_memdc, replacement);
    if (!selected || selected == HGDI_ERROR) {
        DeleteObject(replacement);
        return 0;
    }
    if (g_dib) DeleteObject(g_dib);
    g_dib = replacement;
    g_dibbits = bits;
    g_w = w;
    g_h = h;
    if (IsWindowVisible(g_hwnd)) {
        RECT r = {0, 0, w, h};
        AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
        SetWindowPos(g_hwnd, NULL, 0, 0, r.right - r.left, r.bottom - r.top,
                     SWP_NOMOVE | SWP_NOZORDER);
    }
    fprintf(stderr, "[output] backing surface %dx%d\n", w, h);
    return 1;
}

void* host_surface(void) { return g_dibbits; }
int   host_width(void)   { return g_w; }
int   host_height(void)  { return g_h; }

/* Grab the window's client area to a BMP, so a render can be checked without
 * a person watching. The reference to compare against is BITMAP 102 pulled
 * straight out of the exe by tools/pe/rsrc.py. */
static void host_screenshot(HWND window, const char* path) {
    RECT client;
    if (!window || !path || !GetClientRect(window, &client) ||
        client.right <= 0 || client.bottom <= 0) return;
    HDC win = GetDC(window);
    if (!win) return;
    HDC mem = CreateCompatibleDC(win);
    BITMAPINFO bi = {0};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = client.right;
    bi.bmiHeader.biHeight = -client.bottom;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = NULL;
    HBITMAP bm = CreateDIBSection(win, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    HGDIOBJ old = mem && bm ? SelectObject(mem, bm) : NULL;
    BOOL captured = old && BitBlt(mem, 0, 0, client.right, client.bottom, win, 0, 0, SRCCOPY);
    if (old) SelectObject(mem, old);

    uint32_t px = (uint32_t)client.right * (uint32_t)client.bottom * 4;
    uint8_t fh[14] = {'B', 'M'};
    uint32_t fsz = 14 + 40 + px, off = 14 + 40;
    memcpy(fh + 2, &fsz, 4);
    memcpy(fh + 10, &off, 4);
    FILE* f = captured ? fopen(path, "wb") : NULL;
    if (f) {
        fwrite(fh, 1, 14, f);
        fwrite(&bi.bmiHeader, 1, 40, f);
        fwrite(bits, 1, px, f);
        fclose(f);
        printf("  screenshot -> %s (%ldx%ld)\n", path, client.right, client.bottom);
    }
    if (bm) DeleteObject(bm);
    if (mem) DeleteDC(mem);
    ReleaseDC(window, win);
}

void host_capture_loading_window(HWND window) {
    if (!g_loading_screenshot) return;
    host_screenshot(window, g_loading_screenshot);
    g_loading_screenshot = NULL;
}

void host_capture_movie_frame(const char* path) {
    host_screenshot(direct_visible && drawable ? drawable : (HWND)win_main_hwnd(), path);
}

/* ---------------------------------------------------------------- crash */

/* --watchdog SECONDS: a host thread that reports where the machine is and stops
 * the process. A hang leaves no fault to catch, and the entry-trace ring only
 * moves while calls are being made -- a spin loop inside one function makes no
 * calls at all, so the ring stops and looks like a crash that never came. The
 * thread only READS the machine state, so it does not race it meaningfully. */
static DWORD g_watchdog_s = 0;
/*
 * --click and --key in ARGV ORDER, as one list.
 *
 * They used to be two lists, all the clicks and then all the keys, and a
 * front-end flow does not work like that: Single Player, then New Player,
 * then type a name, then the forward arrow. The order on the command line is
 * the order of the actions.
 */
#define CLICK_MAX 64
enum { ACT_CLICK = 1, ACT_KEY, ACT_DRAG, ACT_WAIT, ACT_GAP, ACT_TRACE, ACT_MOVE, ACT_FRAME_CLICK, ACT_EVENT, ACT_WHEEL, ACT_FACE_CENTER, ACT_ADVANCE_CENTER };
static struct {
    int kind, x, y;
    unsigned buttons;
    DWORD delay_ms;
    const char* frame_prefix;
    const char* event_name;
} g_click[CLICK_MAX];
static unsigned g_click_n;
int host_uses_scripted_input(void) { return g_click_n != 0; }
static DWORD g_click_ms = 20000;                 /* --clickat MS */
static DWORD g_click_gap = 2500;                 /* --clickgap MS */
static double g_click_scale = 1.0;               /* --mousescale N */

static unsigned g_click_taps = 1;                /* --taps N */
static DWORD    g_click_hold = 300;              /* --hold MS */
static const DWORD click_poll_timeout_ms = 8000;
/* A click can start a level load, during which the mouse stops polling. */
static const DWORD load_poll_timeout_ms = 25000;
int ddraw_wait_mouse_delta(long dx, long dy, long dz, DWORD timeout_ms);
static int ddraw_wait_mouse_move(long dx, long dy, DWORD timeout_ms) {
    return ddraw_wait_mouse_delta(dx, dy, 0, timeout_ms);
}
int ddraw_wait_mouse_press(long dx, long dy, unsigned buttons, DWORD timeout_ms);
int ddraw_wait_mouse_buttons(unsigned buttons, DWORD timeout_ms); /* ddraw_shims.c */
int ddraw_capture_replay_frame(const char* path, DWORD timeout_ms); /* ddraw_shims.c */
void ddraw_key(unsigned scancode, int down);     /* ddraw_shims.c */
void host_key_state(unsigned vk, int down);       /* crt_shims.c */
void ddraw_uimap_reset(void);                    /* ddraw_shims.c */

/* The smoke runner can choose a client point from a newly rendered frame. */
static int replay_point(const char* prefix, unsigned action, int* x, int* y) {
    char prior[512], bitmap[512], response[512];
    int prior_len = snprintf(prior, sizeof prior, "%s.aim-%u-prior.bmp", prefix, action);
    int bitmap_len = snprintf(bitmap, sizeof bitmap, "%s.aim-%u.bmp", prefix, action);
    int response_len = snprintf(response, sizeof response, "%s.aim-%u.point", prefix, action);
    if (prior_len < 0 || (size_t)prior_len >= sizeof prior ||
        bitmap_len < 0 || (size_t)bitmap_len >= sizeof bitmap ||
        response_len < 0 || (size_t)response_len >= sizeof response ||
        !ddraw_capture_replay_frame(prior, load_poll_timeout_ms) ||
        !ddraw_capture_replay_frame(bitmap, load_poll_timeout_ms)) return -1;
    fprintf(stderr, "[aim] #%u frame ready\n", action);
    ULONGLONG deadline = GetTickCount64() + click_poll_timeout_ms;
    while (GetTickCount64() < deadline) {
        FILE* file = fopen(response, "rb");
        if (file) {
            int32_t point[2];
            int valid = fread(point, sizeof point, 1, file) == 1 && fgetc(file) == EOF && !ferror(file);
            fclose(file);
            if (!valid) return -1;
            if (point[0] == -1 && point[1] == -1) return 0;
            if (point[0] < 0 || point[0] >= host_width() ||
                point[1] < 0 || point[1] >= host_height()) return -1;
            *x = point[0];
            *y = point[1];
            return 1;
        }
        Sleep(10);
    }
    return -1;
}

static void post_replay_key(HWND window, unsigned vk, int down) {
    UINT scan = MapVirtualKeyA(vk, MAPVK_VK_TO_VSC);
    ddraw_key(scan, down);
    host_key_state(vk, down);
    PostMessageA(window, down ? WM_KEYDOWN : WM_KEYUP, vk,
                 (LPARAM)(1u | (scan << 16) | (down ? 0u : 0xC0000000u)));
}

/*
 * --click X Y: press the left button at a client position, once.
 *
 * The DirectInput state drives the guest cursor and buttons. Window messages
 * also go to the guest window for comparison with the device trace. Move
 * first so the menu can update its hover target before the button is pressed.
 */
static DWORD WINAPI clicker(LPVOID unused) {
    (void)unused;
    void* win_main_hwnd(void);           /* shims_impl.c */
    if (g_replay_start) {
        if (WaitForSingleObject(g_replay_start, INFINITE) != WAIT_OBJECT_0) {
            fprintf(stderr, "[click] replay start wait failed (%lu)\n", GetLastError());
            return 1;
        }
        fprintf(stderr, "[click] replay start signaled\n");
    } else {
        Sleep(g_click_ms);
    }
    /* The GAME's window, not the host's. Posting to the host window put the
     * messages in the main thread's queue, and the main thread is inside
     * lifted code for the whole run -- nobody pumps it, so they sat there.
     * The game's window belongs to the Ronin worker that created it, and that
     * worker's own step function pumps every frame (sub_00550F60), so a
     * message posted there is delivered to the game's procedure through
     * win_trampoline within a frame. */
    HWND h = (HWND)win_main_hwnd();
    if (!h) { fprintf(stderr, "[click] no game window\n"); return 0; }
    int mouse_homed = 0;
    long mouse_x = 0, mouse_y = 0;
    DWORD gap_ms = g_click_gap;
    for (unsigned k = 0; k < g_click_n; k++) {
        if (g_click[k].kind == ACT_EVENT) {
            HANDLE ready = OpenEventA(SYNCHRONIZE, FALSE, g_click[k].event_name);
            DWORD result = ready ? WaitForSingleObject(ready, 120000) : WAIT_FAILED;
            DWORD error = result == WAIT_FAILED ? GetLastError() : 0;
            if (ready) CloseHandle(ready);
            if (result != WAIT_OBJECT_0) {
                fprintf(stderr, "[click] #%u event wait failed (%lu, error %lu); stopping replay\n",
                        k + 1, result, error);
                return 1;
            }
            fprintf(stderr, "[click] #%u event signaled\n", k + 1);
            continue;
        }
        if (g_click[k].kind == ACT_WAIT) {
            Sleep(g_click[k].delay_ms);
            continue;
        }
        if (g_click[k].kind == ACT_GAP) {
            gap_ms = g_click[k].delay_ms;
            continue;
        }
        if (g_click[k].kind == ACT_TRACE) {
            g_scripttrace = g_click[k].delay_ms != 0;
            continue;
        }
        if (g_click[k].kind == ACT_ADVANCE_CENTER) {
            extern int ddraw_camera_lateral(void);
            fprintf(stderr,"[view-test] advancing\n");
            post_replay_key(h, 'W', 1);
            Sleep(2600);
            post_replay_key(h, 'W', 0);
            Sleep(750);
            /* Moving forward magnifies a small yaw error. Slide the camera
             * sideways until the projected path passes near the origin. */
            int offset = ddraw_camera_lateral();
            if (abs(offset) > 40) {
                unsigned vk = offset > 0 ? 'A' : 'D';
                ULONGLONG deadline = GetTickCount64()+3500;
                fprintf(stderr,"[view-test] lateral=%d key=%c\n",offset,(int)vk);
                post_replay_key(h, vk, 1);
                while (GetTickCount64() < deadline) {
                    int remaining = ddraw_camera_lateral();
                    if (offset > 0 ? remaining <= 32 : remaining >= -32) break;
                    Sleep(4);
                }
                post_replay_key(h, vk, 0);
            }
            fprintf(stderr,"[view-test] advanced\n");
            Sleep(gap_ms);
            continue;
        }
        if (g_click[k].kind == ACT_FACE_CENTER) {
            extern int ddraw_release_turn(void);
            ULONGLONG deadline = GetTickCount64()+6000;
            fprintf(stderr,"[view-test] turning\n");
            post_replay_key(h, 'Q', 1);
            while (!ddraw_release_turn() && GetTickCount64() < deadline) Sleep(4);
            post_replay_key(h, 'Q', 0);
            if (!ddraw_release_turn()) {
                fprintf(stderr,"[view-test] turn failed\n");
                return 1;
            }
            fprintf(stderr,"[view-test] centered\n");
            Sleep(gap_ms);
            continue;
        }
        if (g_click[k].kind == ACT_KEY) {
            unsigned vk = (unsigned)g_click[k].x;
            ddraw_uimap_reset();
            /* Keep device and virtual-key state in step with the messages.
             * The window's message pump translates WM_KEYDOWN to WM_CHAR. */
            int shift = g_click[k].y;
            fprintf(stderr, "[key] vk 0x%02X scan 0x%02X%s\n", vk,
                    MapVirtualKeyA(vk, MAPVK_VK_TO_VSC), shift ? " with Shift" : "");
            if (shift) post_replay_key(h, VK_SHIFT, 1);
            post_replay_key(h, vk, 1);
            Sleep(g_click[k].delay_ms ? g_click[k].delay_ms : g_click_hold);
            post_replay_key(h, vk, 0);
            if (shift) post_replay_key(h, VK_SHIFT, 0);
            if (g_click[k].delay_ms) fprintf(stderr,"[view-test] released %c\n",(int)vk);
            Sleep(gap_ms);
            continue;
        }
        if (!mouse_homed) {
            /* Tell the game it is active first. A window that never got
             * WM_ACTIVATEAPP is one a 1999 title is entitled to assume is in
             * the background, and background input is exactly what a
             * DirectInput foreground-exclusive device is supposed to drop. */
            PostMessageA(h, WM_ACTIVATEAPP, TRUE, 0);
            PostMessageA(h, WM_ACTIVATE, WA_ACTIVE, 0);
            PostMessageA(h, WM_SETFOCUS, 0, 0);
            PostMessageA(h, WM_NCACTIVATE, TRUE, 0);
            Sleep(500);
            /* A large relative move clamps the guest cursor into the corner. */
            if (!ddraw_wait_mouse_move(-120000, -120000, click_poll_timeout_ms)) {
                fprintf(stderr, "[click] home not sampled within %lu ms; stopping replay\n",
                        click_poll_timeout_ms);
                return 1;
            }
            fprintf(stderr, "[click] home sampled\n");
            mouse_homed = 1;
        }
        ddraw_uimap_reset();
        if (g_click[k].kind == ACT_WHEEL) {
            if (!ddraw_wait_mouse_delta(0, 0, g_click[k].x, click_poll_timeout_ms)) {
                fprintf(stderr, "[wheel] #%u not sampled, stopping replay\n", k + 1);
                return 1;
            }
            Sleep(gap_ms);
            continue;
        }
        if (g_click[k].kind == ACT_DRAG) {
            unsigned buttons = g_click[k].buttons;
            long dx = (long)(g_click[k].x * g_click_scale);
            long dy = (long)(g_click[k].y * g_click_scale);
            int pressed = ddraw_wait_mouse_buttons(buttons, click_poll_timeout_ms);
            int moved = pressed;
            const long steps = 4;
            long sent_x = 0, sent_y = 0;
            /* The device can drain several samples within a game update.
             * Keep the buttons down across updates as a real drag does. */
            for (long step = 1; step <= steps && moved; step++) {
                Sleep(g_click_hold / steps);
                long next_x = (long)((int64_t)dx * step / steps);
                long next_y = (long)((int64_t)dy * step / steps);
                moved = ddraw_wait_mouse_move(next_x - sent_x, next_y - sent_y,
                                              click_poll_timeout_ms);
                sent_x = next_x;
                sent_y = next_y;
            }
            if (moved) Sleep(g_click_hold / steps);
            int released = ddraw_wait_mouse_buttons(0, click_poll_timeout_ms);
            if (!pressed || !moved || !released) {
                fprintf(stderr, "[drag] #%u was not fully sampled\n", k + 1);
                return 1;
            }
            mouse_x += dx;
            mouse_y += dy;
            fprintf(stderr, "[drag] #%u buttons 0x%X delta %ld,%ld sampled\n",
                    k + 1, buttons, dx, dy);
            Sleep(gap_ms);
            continue;
        }
        int x = g_click[k].x, y = g_click[k].y;
        if (g_click[k].kind == ACT_FRAME_CLICK) {
            int found = replay_point(g_click[k].frame_prefix, k + 1, &x, &y);
            if (found < 0) {
                fprintf(stderr, "[click] #%u could not resolve frame coordinates; stopping replay\n", k + 1);
                return 1;
            }
            if (!found) {
                fprintf(stderr, "[click] #%u frame target skipped\n", k + 1);
                continue;
            }
        }
        LPARAM pos = MAKELPARAM(x, y);
        fprintf(stderr, "[click] #%u at %d,%d (window %p)\n",
                k + 1, x, y, (void*)h);
        /* Window messages too: the procedure ignores the mouse ones, but
         * costing nothing and being the real path if that ever changes. */
        PostMessageA(h, WM_MOUSEMOVE, 0, pos);
        /* And the device, which is what the game actually reads. Relative, so
         * move from wherever the last click left it. */
        long target_x = (long)(x * g_click_scale);
        long target_y = (long)(y * g_click_scale);
        long dx = target_x - mouse_x, dy = target_y - mouse_y;
        int frame_click = g_click[k].kind == ACT_FRAME_CLICK;
        if (!frame_click) {
            if (!ddraw_wait_mouse_move(dx, dy, load_poll_timeout_ms)) {
                fprintf(stderr, "[click] #%u aim not sampled within %lu ms; stopping replay\n",
                        k + 1, load_poll_timeout_ms);
                return 1;
            }
            fprintf(stderr, "[click] #%u aim sampled\n", k + 1);
        }
        mouse_x = target_x;
        mouse_y = target_y;
        if (g_click[k].kind == ACT_MOVE) {
            Sleep(gap_ms);
            continue;
        }
        if (!frame_click) Sleep(400);
        /* A press and a release, g_click_taps times. One selects the item and
         * shows its description; whether one also activates it has not been
         * settled, so this is adjustable rather than assumed. */
        unsigned button = g_click[k].buttons;
        UINT down_message = button == MK_RBUTTON ? WM_RBUTTONDOWN : WM_LBUTTONDOWN;
        UINT up_message = button == MK_RBUTTON ? WM_RBUTTONUP : WM_LBUTTONUP;
        for (unsigned tap = 0; tap < g_click_taps; tap++) {
            PostMessageA(h, down_message, button, pos);
            int pressed = frame_click && !tap
                ? ddraw_wait_mouse_press(dx, dy, button, click_poll_timeout_ms)
                : ddraw_wait_mouse_buttons(button, click_poll_timeout_ms);
            int captured_press = 1;
            if (pressed) {
                fprintf(stderr, "[click] #%u tap %u down sampled\n", k + 1, tap + 1);
                if (frame_click && !tap) {
                    ULONGLONG release_at = GetTickCount64() + g_click_hold;
                    char path[512];
                    int len = snprintf(path, sizeof path, "%s.aim-%u-press.bmp",
                                       g_click[k].frame_prefix, k + 1);
                    captured_press = len >= 0 && (size_t)len < sizeof path &&
                        ddraw_capture_replay_frame(path, click_poll_timeout_ms);
                    ULONGLONG now = GetTickCount64();
                    if (now < release_at) Sleep((DWORD)(release_at - now));
                } else {
                    Sleep(g_click_hold);
                }
            }
            PostMessageA(h, up_message, 0, pos);
            if (!pressed || !ddraw_wait_mouse_buttons(0, load_poll_timeout_ms)) {
                fprintf(stderr, "[click] #%u tap %u %s not sampled within %lu ms; stopping replay\n",
                        k + 1, tap + 1, pressed ? "up" : "down",
                        pressed ? load_poll_timeout_ms : click_poll_timeout_ms);
                return 1;
            }
            fprintf(stderr, "[click] #%u tap %u up sampled\n", k + 1, tap + 1);
            if (!captured_press) {
                fprintf(stderr, "[click] #%u could not capture sampled press; stopping replay\n", k + 1);
                return 1;
            }
            if (tap + 1 < g_click_taps) Sleep(g_click_hold);
        }
        Sleep(gap_ms);
    }
    fprintf(stderr, "[click] done\n");
    return 0;
}

/* Watch the main guest thread through its original TLS addresses. */
static volatile uint32_t *watched[9];
static DWORD WINAPI watchdog(LPVOID unused) {
    (void)unused;
    uint32_t last = 0;
    unsigned quiet = 0;
    for (;;) {
        Sleep(1000);
        if (g_enter_idx == last) quiet++; else quiet = 0;
        last = g_enter_idx;
        if (quiet < g_watchdog_s) continue;
        fprintf(stderr, "\n=== watchdog: no lifted call for %u s ===\n", quiet);
        fprintf(stderr, "spinning in: 0x%08X\n", *watched[0]);
        fprintf(stderr, "eax=%08X ecx=%08X edx=%08X ebx=%08X\n",
                *watched[1], *watched[2], *watched[3], *watched[4]);
        fprintf(stderr, "esp=%08X ebp=%08X esi=%08X edi=%08X\n",
                *watched[5], *watched[6], *watched[7], *watched[8]);
        fprintf(stderr, "last import entered: %s\n", g_cur_import);
        recomp_dump_trace("watchdog");
        fflush(stderr);
        _exit(3);
    }
}

static LONG CALLBACK veh(EXCEPTION_POINTERS* ep) {
    EXCEPTION_RECORD* r = ep->ExceptionRecord;
    /* The host is linked at 0x140000000 with /FIXED:NO, so also print the
     * address addr2line wants: the faulting rip rebased onto the link base.
     * Every generated line carries its target VA in a comment, so this turns
     * "somewhere in 10 million lines of C" into one instruction. */
    uintptr_t hostbase = (uintptr_t)GetModuleHandleA(NULL);
    fprintf(stderr, "\n=== fault 0x%08lX at host rip %p (addr2line 0x%llX) ===\n",
            r->ExceptionCode, r->ExceptionAddress,
            (unsigned long long)(0x140000000ull +
                ((uintptr_t)r->ExceptionAddress - hostbase)));

    /*
     * For an access violation ExceptionInformation[0] is read/write/execute and
     * [1] is the address touched. Without it every one of these looks the same
     * and the only way forward is guessing; with it the address usually says
     * which pointer was wrong, and whether it was in the image, the heap, the
     * stack, or nowhere.
     */
    if (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION &&
        r->NumberParameters >= 2) {
        uintptr_t at = r->ExceptionInformation[1];
        static const char* what[] = {"read", "write", "execute"};
        ULONG_PTR op = r->ExceptionInformation[0];
        const char* where = "outside every known region";
        if (at >= FOCOM_IMAGE_BASE && at < FOCOM_IMAGE_BASE + 0x00800000u)
            where = "inside the mapped image";
        else if (at >= FOCOM_STACK_BASE && at < FOCOM_STACK_TOP)
            where = "inside the simulated stack";
        else if (at >= FOCOM_HEAP_BASE && at < FOCOM_HEAP_BASE + FOCOM_HEAP_SIZE)
            where = "inside the simulated heap";
        else if (at < 0x10000)
            where = "a null/low pointer";
        fprintf(stderr, "  %s of 0x%016llX -- %s\n",
                op < 3 ? what[op] : "?", (unsigned long long)at, where);
    }
    /* When the fault is not in our own image the address means nothing on its
     * own -- it is a host DLL, which says the shim layer handed a bad pointer
     * to a real Windows function rather than the lifted code going wrong. */
    HMODULE fm = NULL;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)r->ExceptionAddress, &fm) && fm) {
        char mn[MAX_PATH] = {0};
        GetModuleFileNameA(fm, mn, sizeof(mn));
        fprintf(stderr, "  faulting module: %s +0x%llX\n", mn,
                (unsigned long long)((uintptr_t)r->ExceptionAddress - (uintptr_t)fm));
    }
    recomp_trace_flush();
    fprintf(stderr, "current lifted function: 0x%08X\n", g_cur_func);
    fprintf(stderr, "last import entered: %s\n", g_cur_import);
    fprintf(stderr, "eax=%08X ecx=%08X edx=%08X ebx=%08X\n", g_eax, g_ecx, g_edx, g_ebx);
    fprintf(stderr, "esp=%08X ebp=%08X esi=%08X edi=%08X\n", g_esp, g_ebp, g_esi, g_edi);
    fprintf(stderr, "last %d indirect calls (target <- caller):\n",
            ICALL_TRACE_SIZE);
    for (int i = ICALL_TRACE_SIZE; i > 0; i--) {
        uint32_t idx = (g_icall_trace_idx - i) & (ICALL_TRACE_SIZE - 1);
        if (g_icall_trace[idx])
            fprintf(stderr, "  0x%08X <- 0x%08X\n",
                    g_icall_trace[idx], g_icall_from[idx]);
    }
    recomp_dump_trace("fault");
    fflush(stderr);
    return EXCEPTION_CONTINUE_SEARCH;
}

/* ---------------------------------------------------------------- main */

int main(int argc, char** argv) {
    int check_display = 0;
    const char* requested_exe = (argc > 1 && argv[1][0] != '-') ? argv[1] : "game/Focom.exe";
    char exe[MAX_PATH], *filename = NULL;
    DWORD path_length = GetFullPathNameA(requested_exe, sizeof(exe), exe, &filename);
    if (!path_length || path_length >= sizeof(exe) || !filename || !*filename) {
        fprintf(stderr, "Cannot resolve game executable: %s\n", requested_exe);
        return 1;
    }
    crt_set_game_path(exe, (size_t)(filename - exe));
    int run = 0, splash = 0, shot = 0;
    int replay_enables_scripttrace = 0;
    focom_check_camera = getenv("FOCOM_CHECK_CAMERA") != NULL;
    focom_full_trace = getenv("FOCOM_FULL_TRACE") != NULL;
    const char* shot_path = NULL;
    for (int i = 1; i < argc; i++) {
        int n = recomp_trace_arg(argc, argv, i);   /* the toolkit ones */
        if (n) { focom_full_trace = 1; i += n - 1; continue; }
        if (!strcmp(argv[i], "--waitscale") && i + 1 < argc)
            g_wait_scale = (unsigned)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--trace")) g_shim_trace = 1;
        else if (!strcmp(argv[i], "--watchdog") && i + 1 < argc)
            g_watchdog_s = (DWORD)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--dumpframe") && i + 1 < argc)
            ddraw_set_dumpframe(argv[++i]);
        else if (!strcmp(argv[i], "--present-every")) {
            if (i + 1 >= argc) {
                fprintf(stderr, "--present-every: expected an interval from 1 to 50\n");
                return 2;
            }
            const char* value = argv[++i];
            char* end;
            unsigned long every = strtoul(value, &end, 10);
            if (*value < '0' || *value > '9' || *end || every < 1 || every > 50) {
                fprintf(stderr, "--present-every: expected an interval from 1 to 50\n");
                return 2;
            }
            ddraw_set_present_every((unsigned)every);
        }
        else if ((!strcmp(argv[i], "--click") || !strcmp(argv[i], "--right-click") ||
                  !strcmp(argv[i], "--input-move")) && i + 2 < argc
                 && g_click_n < CLICK_MAX) {
            g_click[g_click_n].x = (int)strtol(argv[i + 1], NULL, 0);
            g_click[g_click_n].y = (int)strtol(argv[i + 2], NULL, 0);
            g_click[g_click_n].kind = !strcmp(argv[i], "--input-move") ? ACT_MOVE : ACT_CLICK;
            g_click[g_click_n].buttons = !strcmp(argv[i], "--right-click") ? MK_RBUTTON : MK_LBUTTON;
            g_click_n++;
            i += 2;
        }
        else if (!strcmp(argv[i], "--right-click-from-frame") ||
                 !strcmp(argv[i], "--left-click-from-frame")) {
            if (i + 1 >= argc || g_click_n >= CLICK_MAX) {
                fprintf(stderr, "%s: expected a frame prefix and an available replay slot\n", argv[i]);
                return 2;
            }
            g_click[g_click_n].kind = ACT_FRAME_CLICK;
            g_click[g_click_n].buttons = !strcmp(argv[i], "--left-click-from-frame") ? MK_LBUTTON : MK_RBUTTON;
            g_click[g_click_n++].frame_prefix = argv[++i];
        }
        else if (!strcmp(argv[i], "--sample-view") && g_click_n < CLICK_MAX) {
            g_click[g_click_n].kind = ACT_WHEEL;
            g_click[g_click_n++].x = 0;
        }
        else if (!strcmp(argv[i], "--wheel") && i + 1 < argc && g_click_n < CLICK_MAX) {
            char *end;
            long steps = strtol(argv[++i], &end, 10);
            if (*end || !steps || steps < -100 || steps > 100) {
                fprintf(stderr, "--wheel: expected 1 to 100 signed wheel steps\n");
                return 1;
            }
            g_click[g_click_n].kind = ACT_WHEEL;
            g_click[g_click_n++].x = (int)steps * WHEEL_DELTA;
        }
        else if (!strcmp(argv[i], "--drag") && i + 3 < argc && g_click_n < CLICK_MAX) {
            unsigned buttons = (unsigned)strtoul(argv[i + 1], NULL, 0);
            if (buttons < 1 || buttons > 3) {
                fprintf(stderr, "--drag: expected button mask 1, 2 or 3\n");
                return 2;
            }
            g_click[g_click_n].kind = ACT_DRAG;
            g_click[g_click_n].buttons = buttons;
            g_click[g_click_n].x = (int)strtol(argv[i + 2], NULL, 0);
            g_click[g_click_n].y = (int)strtol(argv[i + 3], NULL, 0);
            g_click_n++;
            i += 3;
        }
        else if (!strcmp(argv[i], "--input-event") && i + 1 < argc && g_click_n < CLICK_MAX) {
            g_click[g_click_n].kind = ACT_EVENT;
            g_click[g_click_n++].event_name = argv[++i];
        }
        else if ((!strcmp(argv[i], "--input-wait") || !strcmp(argv[i], "--input-gap") ||
                  !strcmp(argv[i], "--input-scripttrace")) && i + 1 < argc && g_click_n < CLICK_MAX) {
            int kind = ACT_WAIT;
            if (!strcmp(argv[i], "--input-gap")) kind = ACT_GAP;
            if (!strcmp(argv[i], "--input-scripttrace")) kind = ACT_TRACE;
            const char* value = argv[++i];
            char* end;
            unsigned long delay = strtoul(value, &end, 10);
            if (*value < '0' || *value > '9' || *end || delay == INFINITE ||
                (kind == ACT_TRACE && delay > 1)) {
                fprintf(stderr, "%s: invalid value %s\n", argv[i - 1], value);
                return 2;
            }
            g_click[g_click_n].kind = kind;
            g_click[g_click_n].delay_ms = (DWORD)delay;
            g_click_n++;
            if (kind == ACT_TRACE && delay) replay_enables_scripttrace = 1;
        }
        else if (!strcmp(argv[i], "--clickat") && i + 1 < argc)
            g_click_ms = (DWORD)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--click-start-event") && i + 1 < argc) {
            if (g_replay_start) CloseHandle(g_replay_start);
            g_replay_start = OpenEventA(SYNCHRONIZE, FALSE, argv[++i]);
            if (!g_replay_start) {
                fprintf(stderr, "[click] could not open replay start event (%lu)\n", GetLastError());
                return 1;
            }
        }
        else if (!strcmp(argv[i], "--uimap")) ddraw_set_uimap();
        else if (!strcmp(argv[i], "--depth-fog")) ddraw_set_depth_fog();
        else if (!strcmp(argv[i], "--vtxdump")) ddraw_set_vtxdump();
        else if (!strcmp(argv[i], "--drawprobe")) {
            if (i + 2 >= argc) {
                fprintf(stderr, "--drawprobe: expected X Y\n");
                return 2;
            }
            char *x_end, *y_end;
            const char *x = argv[++i], *y = argv[++i];
            long px = strtol(x, &x_end, 10), py = strtol(y, &y_end, 10);
            if (x == x_end || y == y_end || *x_end || *y_end ||
                !ddraw_add_drawprobe((int)px, (int)py)) {
                fprintf(stderr, "--drawprobe: expected up to four pairs of nonnegative coordinates\n");
                return 2;
            }
        }
        else if (!strcmp(argv[i], "--clickgap") && i + 1 < argc)
            g_click_gap = (DWORD)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--mousescale") && i + 1 < argc)
            g_click_scale = strtod(argv[++i], NULL);
        else if (!strcmp(argv[i], "--advance-center") && g_click_n < CLICK_MAX) {
            g_click[g_click_n++].kind = ACT_ADVANCE_CENTER;
        }
        else if (!strcmp(argv[i], "--face-center") && g_click_n < CLICK_MAX) {
            g_click[g_click_n++].kind = ACT_FACE_CENTER;
        }
        else if (!strcmp(argv[i], "--hold-key") && i+2 < argc && g_click_n < CLICK_MAX) {
            unsigned vk = (unsigned)strtoul(argv[++i],NULL,0);
            unsigned duration = (unsigned)strtoul(argv[++i],NULL,0);
            if (!vk || vk > 255 || !duration || duration > 10000) return 2;
            g_click[g_click_n].kind = ACT_KEY;
            g_click[g_click_n].x = (int)vk;
            g_click[g_click_n++].delay_ms = duration;
        }
        else if ((!strcmp(argv[i], "--key") || !strcmp(argv[i], "--shift-key")) && i + 1 < argc
                 && g_click_n < CLICK_MAX) {
            g_click[g_click_n].kind = ACT_KEY;
            g_click[g_click_n].y = !strcmp(argv[i], "--shift-key");
            g_click[g_click_n].x = (int)strtol(argv[++i], NULL, 0);
            g_click_n++;
        }
        else if (!strcmp(argv[i], "--taps") && i + 1 < argc)
            g_click_taps = (unsigned)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--hold") && i + 1 < argc)
            g_click_hold = (DWORD)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--nowait")) g_nowait = 1;
        else if (!strcmp(argv[i], "--waittrace")) g_waittrace = 1;
        else if (!strcmp(argv[i], "--switchtrace")) g_switchtrace = 1;
        else if (!strcmp(argv[i], "--nothreads")) g_no_threads = 1;
        else if (!strcmp(argv[i], "--stubs")) g_list_stubs = 1;
        else if (!strcmp(argv[i], "--threadtrace")) g_threadtrace = 1;
        else if (!strcmp(argv[i], "--scripttrace")) g_scripttrace = 1;
        else if (!strcmp(argv[i], "--nolib")) g_nolibtrace = 1;
        else if (!strcmp(argv[i], "--windows") && i + 1 < argc) {
            g_wl_on = 1;
            g_wl_ms = (DWORD)strtoul(argv[++i], NULL, 0);
        }
        else if (!strcmp(argv[i], "--threadwatch") && i + 2 < argc) {
            g_tw_every = (DWORD)strtoul(argv[++i], NULL, 0);
            g_tw_count = (unsigned)strtoul(argv[++i], NULL, 0);
        }
        else if (!strcmp(argv[i], "--threadlist") && i + 1 < argc) {
            g_tl_on = 1;
            g_tl_ms = (DWORD)strtoul(argv[++i], NULL, 0);
        }
        else if (!strcmp(argv[i], "--varxref") && i + 2 < argc) {
            g_vx_on = 1;
            g_vx_slot = (uint32_t)strtoul(argv[++i], NULL, 0);
            g_vx_ms = (DWORD)strtoul(argv[++i], NULL, 0);
        }
        else if (!strcmp(argv[i], "--varat") && i + 4 < argc
                 && g_varat_n < VARAT_MAX) {
            g_varat[g_varat_n].lines = (int)strtol(argv[++i], NULL, 0);
            g_varat[g_varat_n].line = (int)strtol(argv[++i], NULL, 0);
            g_varat[g_varat_n].slot = (int)strtol(argv[++i], NULL, 0);
            g_varat[g_varat_n].val = (uint32_t)strtoul(argv[++i], NULL, 0);
            g_varat_n++;
        }
        else if (!strcmp(argv[i], "--jumpto") && i + 4 < argc
                 && g_jumpto_n < JUMPTO_MAX) {
            g_jumpto[g_jumpto_n].lines = (int)strtol(argv[++i], NULL, 0);
            g_jumpto[g_jumpto_n].line = (int)strtol(argv[++i], NULL, 0);
            g_jumpto[g_jumpto_n].slot = (int)strtol(argv[++i], NULL, 0);
            g_jumpto[g_jumpto_n].target = (int)strtol(argv[++i], NULL, 0);
            g_jumpto_n++;
        }
        else if (!strcmp(argv[i], "--nocond") && i + 3 < argc
                 && g_nocond_n < NOCOND_MAX) {
            g_nocond[g_nocond_n].lines = (int)strtol(argv[++i], NULL, 0);
            g_nocond[g_nocond_n].line = (int)strtol(argv[++i], NULL, 0);
            g_nocond[g_nocond_n].slot = (int)strtol(argv[++i], NULL, 0);
            g_nocond_n++;
        }
        else if (!strcmp(argv[i], "--nodedump") && i + 1 < argc)
            g_nodedump = (int)strtol(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--varpoke") && i + 2 < argc) {
            g_varpoke_on = 1;
            g_varpoke_slot = (uint32_t)strtoul(argv[++i], NULL, 0);
            g_varpoke_val = (uint32_t)strtoul(argv[++i], NULL, 0);
        }
        else if (!strcmp(argv[i], "--scripttracefrom") && i + 1 < argc)
            g_st_from = (DWORD)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--scripttracefor") && i + 1 < argc)
            g_st_for = (DWORD)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--stlwatch") && i + 1 < argc)
            g_stlwatch = (uint32_t)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--run")) run = 1;
        else if (!strncmp(argv[i], "--manual-display", sizeof("--manual-display")-1)) {
            const char *id = argv[i] + sizeof("--manual-display")-1;
            char *end;
            unsigned long number = strtoul(id, &end, 10);
            if (*id < '1' || *id > '9' || *end || number > 0x7ffffffful) return 4;
            g_display_number = (int)number;
            g_manual_display = 1;
        }
        else if (!strcmp(argv[i], "--check-display")) check_display = 1;
        else if (!strcmp(argv[i], "--local-disc2")) crt_select_local_disc2();
        else if (!strcmp(argv[i], "--splash")) splash = 1;
        else if (!strcmp(argv[i], "--screenshot") && i + 1 < argc) {
            shot = 1; shot_path = argv[++i];
        }
    }

    if (run && !splash) g_loading_screenshot = shot_path;
    if (run || splash || check_display) {
        const char* fit_window = getenv("FOCOM_FIT_WINDOW");
        const char *fullscreen = getenv("FOCOM_FULLSCREEN");
        focom_mode.fullscreen = fullscreen && !strcmp(fullscreen, "1");
        g_fit_game_window = focom_mode.fullscreen || (fit_window && !strcmp(fit_window, "1"));
        const char* fps = getenv("FOCOM_SHOW_FPS");
        g_show_fps = fps && !strcmp(fps, "1");
        if (!select_output(&g_output_rect)) {
            fprintf(stderr, "[output] DISPLAY%d is unavailable.\n", g_display_number);
            return 4;
        }
        fprintf(stderr, "[output] DISPLAY%d at %ld,%ld %ldx%ld\n", g_display_number,
                g_output_rect.left, g_output_rect.top,
                g_output_rect.right - g_output_rect.left,
                g_output_rect.bottom - g_output_rect.top);
        if (check_display) return 0;
    }
    index_dispatch();
    AddVectoredExceptionHandler(1, veh);
    mach_init();
#ifdef FOCOM_THREAD_CPU
    fprintf(stderr, "[cpu] registers=tls trace=%s\n", focom_full_trace ? "full" : "filtered");
#endif
    const int timed_scripttrace = g_st_from || (g_replay_start && g_st_for);
    const int script_hook_needed = g_scripttrace || timed_scripttrace || replay_enables_scripttrace
                                 || g_nolibtrace || g_varpoke_on || g_nodedump >= 0
                                 || g_nocond_n || g_jumpto_n || g_varat_n;
    if (g_watchdog_s) {
        watched[0] = &g_cur_func;
        watched[1] = &g_eax;
        watched[2] = &g_ecx;
        watched[3] = &g_edx;
        watched[4] = &g_ebx;
        watched[5] = &g_esp;
        watched[6] = &g_ebp;
        watched[7] = &g_esi;
        watched[8] = &g_edi;
    }
    if (g_watchdog_s) CloseHandle(CreateThread(NULL, 0, watchdog, NULL, 0, NULL));
    if (g_click_n)
        CloseHandle(CreateThread(NULL, 0, clicker, NULL, 0, NULL));
    if (g_vx_on) CloseHandle(CreateThread(NULL, 0, varxref, NULL, 0, NULL));
        if (g_tl_on)
            CloseHandle(CreateThread(NULL, 0, threadlist, NULL, 0, NULL));
        if (g_tw_count)
            CloseHandle(CreateThread(NULL, 0, threadwatch, NULL, 0, NULL));
        if (g_wl_on)
            CloseHandle(CreateThread(NULL, 0, windowlist, NULL, 0, NULL));
        if (timed_scripttrace) CloseHandle(CreateThread(NULL, 0,
                scripttrace_window, NULL, 0, NULL));

    printf("Force Commander recomp host\n");
    printf("  lifted functions in dispatch: %u\n", recomp_dispatch_count);
    printf("  import bridges:               %u\n", g_import_count);

    uint32_t span = recomp_load_image(exe, FOCOM_IMAGE_BASE);
    if (!span) { fprintf(stderr, "failed to map %s at 0x%08X\n", exe, FOCOM_IMAGE_BASE); return 1; }
    printf("  mapped %s: 0x%08X + %u bytes\n", exe, FOCOM_IMAGE_BASE, span);

    /* Stack and a simple bump heap, both inside the target's address space. */
    if (!VirtualAlloc((void*)(uintptr_t)FOCOM_STACK_BASE, FOCOM_STACK_SIZE,
                      MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE)) {
        fprintf(stderr, "stack alloc at 0x%08X failed (%lu)\n", FOCOM_STACK_BASE, GetLastError());
        return 1;
    }
    if (!focom_alloc_texture_heap((void*)(uintptr_t)FOCOM_HEAP_BASE, FOCOM_HEAP_SIZE)) {
        fprintf(stderr, "heap alloc at 0x%08X failed (%lu)\n", FOCOM_HEAP_BASE, GetLastError());
        return 1;
    }
    g_esp = FOCOM_STACK_TOP - 0x100;
    printf("  stack 0x%08X heap 0x%08X\n", g_esp, FOCOM_HEAP_BASE);

    /*
     * Populate the IAT. The lifter turns `call dword ptr [0x7C3408]` into
     * RECOMP_ICALL(MEM32(0x7C3408)) -- it calls the slot's *contents*, which is
     * what the instruction does. No Windows loader ran over this image, so
     * those slots still hold their on-disk values (hint/name-table RVAs), and
     * calling one lands on a meaningless address.
     *
     * Writing each slot's own VA into itself makes the contents and the
     * address the same number, so recomp_lookup_import resolves either way.
     */
    if (!focom_init_iat(FOCOM_IMAGE_BASE, span, g_imports, g_import_count)) {
        fputs("Invalid import slots for the mapped game image.\n", stderr);
        return 1;
    }
    printf("  IAT slots self-patched:       %u\n", g_import_count);

    /*
     * Data imports are the exception, and getting them wrong is subtle.
     * MSVCRT's `_adjust_fdiv` is an int, not a function: the CRT startup does
     *
     *     mov eax, [_adjust_fdiv_slot]   ; load the pointer
     *     mov eax, [eax]                 ; read the int
     *
     * With the slot pointing at itself that reads back the slot's own address,
     * which is non-zero -- and non-zero means "this CPU has the Pentium FDIV
     * bug", which routes every floating-point divide through MSVC's software
     * workaround. Fury3 hit the same flag from the other direction and its
     * note is blunt about the result: NaN across all FP math.
     *
     * Several need a specific value rather than merely a non-self-referential
     * one, which is why stl_shims.c owns this: std::basic_string::npos must
     * read 0xFFFFFFFF, and _Nullstr must be a real NUL byte, because it is what
     * an empty string's _Ptr points at.
     */
    unsigned ndata = 0;
    for (unsigned i = 0; i < g_import_count; i++)
        if (g_imports[i].conv && !strcmp(g_imports[i].conv, "data")) ndata++;
    printf("  data imports:                 %u\n", ndata);
    stl_init_data_imports();
    void ddraw_init(void);
    ddraw_init();

    /*
     * A simulated TIB. The very first thing the CRT entry does is
     * `mov eax, fs:[0]` -- the head of the SEH chain -- and then writes its own
     * frame back to it. The lifter emits fs: accesses as FS_BASE + offset, so
     * the runtime has to point FS_BASE somewhere writable or the entry point
     * faults on its third instruction.
     *
     * Only fs:[0] is touched on this path. A 4 KB block, with the SEH chain
     * head set to the end-of-chain marker, is enough; a real TIB has stack
     * limits at +4/+8 and the TLS array at +0x2C, which is what to fill in next
     * if something reads them.
     */
    uint32_t tib = crt_alloc(0x1000);
    memset((void*)(uintptr_t)ADDR(tib), 0, 0x1000);
    MEM32(tib + 0x00) = 0xFFFFFFFFu;      /* SEH chain: end of chain */
    MEM32(tib + 0x04) = FOCOM_STACK_TOP;  /* stack base */
    MEM32(tib + 0x08) = FOCOM_STACK_BASE; /* stack limit */
    MEM32(tib + 0x18) = tib;              /* linear address of the TIB itself */
    g_fs_base = tib;
    printf("  simulated TIB at 0x%08X\n", tib);

    if (splash) {
        /*
         * Drive the game's own splash dialog procedure, which is the smallest
         * thing in this binary that produces a picture: the host owns the
         * window, the lifted code at 0x00401770 owns every pixel in it.
         */
        recomp_func_t dp = recomp_lookup(FOCOM_SPLASH_DLGPROC);
        if (!dp) {
            fprintf(stderr, "0x%08X is not in the dispatch table -- lift it first:\n"
                    "  py -3 run_lift.py --catalog analysis/splash_catalog.json "
                    "--roots 0x%08X\n", FOCOM_SPLASH_DLGPROC, FOCOM_SPLASH_DLGPROC);
            return 2;
        }
        /* The window title is what the dialog proc draws over the bitmap. */
        host_create_window("STAR WARS: Force Commander", 1);
        g_use_lifted_paint = 1;

        printf("\n  WM_INITDIALOG -> lifted 0x%08X\n", FOCOM_SPLASH_DLGPROC);
        fflush(stdout);
        uint32_t r = 0;
        forward_to_lifted(g_hwnd, WM_INITDIALOG, 0, 0, &r);
        printf("  returned %u\n", r);

        host_present();
        for (int i = 0; i < 120 && host_pump(); i++) Sleep(16);
        if (shot) host_screenshot(g_hwnd, shot_path);
        while (host_pump()) Sleep(16);
        return 0;
    }

    if (!run) {
        printf("\n(dry run: image mapped, machine initialised, nothing executed)\n"
               "pass --run to execute the entry point, or --splash to drive the\n"
               "game's own splash dialog procedure\n");
        return 0;
    }

    g_trace_spatial_sound = getenv("FOCOM_TRACE_SPATIAL_SOUND") != NULL;
    const char *cp = getenv("FOCOM_UNLIMITED_CP");
    g_unlimited_cp = cp && !strcmp(cp, "1");
    if (g_unlimited_cp) fprintf(stderr, "[command-points] enabled for offline skirmishes and scenarios\n");
    g_camera_sound_listener = getenv("FOCOM_CAMERA_SOUND_LISTENER") != NULL;
    const char* resolution = getenv("FOCOM_GAME_RESOLUTION");
    if (resolution) {
        g_screen_size = focom_select_resolution(resolution);
        if (g_screen_size < 0) {
            fputs("Unsupported FOCOM_GAME_RESOLUTION.\n", stderr);
            return 2;
        }
    }
    prepare_indirect_calls();
    g_trace_sound_environment = getenv("FOCOM_TRACE_VOICE_READS") != NULL;
    if (script_hook_needed || g_trace_spatial_sound || g_trace_sound_environment)
        recomp_trace_extra = focom_trace_extra;
    host_create_window("Force Commander (recomp)", 0);

    /* Entry point from the PE header, resolved through the dispatch table. */
    extern uint32_t focom_entry_va;   /* generated into recomp_dispatch.c's unit */
    recomp_func_t fn = recomp_lookup(focom_entry_va);
    if (!fn) {
        fprintf(stderr, "entry 0x%08X is not in the dispatch table -- "
                        "it is outside the lifted closure\n", focom_entry_va);
        return 2;
    }
    printf("  entering 0x%08X\n\n", focom_entry_va);
    fflush(stdout);
    /* The main thread owns the machine until it blocks. Without this claim it
     * has no saved slot, and the first window-procedure callback creates one
     * from whatever the registers held at that moment -- every later callback
     * then LOADS that snapshot over the live state. */
    mach_enter();
    fn();
    mach_leave();

    printf("\nentry returned; pumping the window\n");
    while (host_pump()) Sleep(16);
    return 0;
}
