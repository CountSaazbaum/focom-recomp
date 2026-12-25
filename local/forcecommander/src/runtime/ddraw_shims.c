/*
 * Force Commander - a DirectDraw the recompiled game can actually talk to.
 *
 * The game reaches its renderer through LoadLibrary("DDRAW.DLL") +
 * GetProcAddress("DirectDrawCreate"), then works entirely through COM
 * interface pointers. So this is not an import shim: it has to be an *object
 * model* that lives in the target's address space, because the lifted code
 * loads a vtable pointer out of the object and calls through it.
 *
 * Three pieces make that work:
 *
 *   1. Objects are allocated from the target heap, so `this` is a 32-bit VA the
 *      lifted code can dereference with MEM32.
 *   2. Vtables are arrays of *synthetic* VAs in a reserved range. Nothing is
 *      there; they exist only to be looked up.
 *   3. recomp_lookup_manual() -- a hook the runtime already had and never
 *      used -- maps those synthetic VAs back to host functions. That is the
 *      whole trick, and it is why RECOMP_ICALL through a vtable slot lands in C.
 *
 * COM methods are __stdcall with `this` as the first *stack* argument, so
 * ARG(0) is this and ARG(1) onwards are the declared parameters.
 *
 * Only the surface path is real. RE3D has three renderers and the one being
 * targeted is the software one -- docs/RECON.md found CDD7MemRenderer and
 * CDD7WinScreen, which render into a memory surface and present it in a
 * window -- so what the game needs from DirectDraw is a lockable buffer and a
 * blit, not Direct3D. Everything else answers DD_OK and does nothing.
 */
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
/* For D3DDEVICEDESC7 and the device GUIDs. The struct carries no pointers, so
 * its 32- and 64-bit layouts are identical (236 bytes, checked against the
 * header with offsetof) and a host-built one copies straight into target
 * memory. Filling 60 fields by hand offset would be the alternative. */
#define DIRECT3D_VERSION 0x0700
#include <d3d.h>
#include <mmsystem.h>
#include <dsound.h>

#include "recomp_types.h"
#include "imports.h"

uint32_t crt_alloc(uint32_t n);
void crt_release(uint32_t p);
void crt_report_heap(unsigned frame);
HANDLE i2h(uint32_t id);
void*    host_surface(void);
int      host_width(void);
int      host_height(void);
#include "raster.h"
#include "texture_upload.h"
#include "guest_draw.h"
#include "mouse_queue.h"
#include "wide_display.h"
#include "wgl_context.h"
#include <GL/gl.h>

void     host_present(void);
void     mach_report_frame(unsigned frame, double ms_per_tick, int report);
void     mm_timer_yield_pending(void);
void     mach_leave(void);
void     mach_enter(void);
int      mach_depth(void);
int      host_present_image(const void* pixels, int width, int height);
int      host_resize(int w, int h);

#define DD_OK             0
#define DDERR_UNSUPPORTED 0x80004001u
#define DDERR_NOTFOUND    0x887600FFu   /* MAKE_DDHRESULT(255) */
#define E_NOINTERFACE     0x80004002u

/* ---------------------------------------------- synthetic method addresses */

/*
 * A reserved VA range that holds no code. A vtable slot contains one of these,
 * the lifted code calls it, and recomp_lookup_manual turns it back into the C
 * function below. 0x7E000000 is above the image, the heap and the stub module
 * range, and below the 0x7F000000 LoadLibrary hands out.
 */
#define METHOD_BASE  0x7E000000u
#define METHOD_MAX   512

static import_fn_t g_methods[METHOD_MAX];
static const char* g_method_names[METHOD_MAX];
static unsigned    g_method_n;

static uint32_t method(import_fn_t fn, const char* name) {
    if (g_method_n >= METHOD_MAX) return 0;
    g_methods[g_method_n] = fn;
    g_method_names[g_method_n] = name;
    return METHOD_BASE + (g_method_n++) * 4;
}

static int g_trace;      /* FOCOM_TRACE_DD */
static int g_trace_menu_uv;  /* FOCOM_TRACE_MENU_UV */

/*
 * Called from recomp_lookup_manual, on the indirect-call path.
 *
 * The trace is the whole debugging story for this layer: a COM call sequence
 * says which method returned something the game could not use, and nothing
 * else does. Each name is printed once unless FOCOM_TRACE_DD asks for all of
 * them, so a normal run shows the shape of initialisation without drowning in
 * per-frame Lock/Unlock.
 */
import_fn_t ddraw_lookup_method(uint32_t va) {
    if (va < METHOD_BASE || va >= METHOD_BASE + METHOD_MAX * 4) return NULL;
    uint32_t i = (va - METHOD_BASE) / 4;
    if (i >= g_method_n) return NULL;
    static unsigned char seen[METHOD_MAX];
    if (g_trace || !seen[i]) {
        seen[i] = 1;
        /* g_cur_func is the lifted function that made the call: a shim is not
         * lifted and never overwrites it, so it still names the caller. That
         * is the one fact needed to go and read the decision being made. */
        fprintf(stderr, "[com] %-38s <- 0x%08X\n",
                g_method_names[i], g_cur_func);
    }
    return g_methods[i];
}

const char* ddraw_method_name(uint32_t va) {
    if (va < METHOD_BASE || va >= METHOD_BASE + METHOD_MAX * 4) return NULL;
    uint32_t i = (va - METHOD_BASE) / 4;
    return (i < g_method_n) ? g_method_names[i] : NULL;
}

/* ------------------------------------------------------------- objects */

/*
 * Object layout in target memory. +0 is the vtable pointer because that is
 * what the compiler emitted on the other side; the rest is ours.
 *
 *   +0x00  vtable VA
 *   +0x04  refcount
 *   +0x08  kind (1 = IDirectDraw, 2 = surface)
 *   +0x0C  width
 *   +0x10  height
 *   +0x14  bpp
 *   +0x18  pitch
 *   +0x1C  pixel buffer VA
 *   +0x20  caps (DDSCAPS_PRIMARYSURFACE etc.)
 *   +0x24  back-buffer VA (for a flipping chain)
 *   +0x28  the IDirectDraw this surface was created from
 *   +0x2C  an explicitly attached surface (the Z buffer)
 */
#define O_VTBL(o)   MEM32((o) + 0x00)
#define O_REF(o)    MEM32((o) + 0x04)
#define O_KIND(o)   MEM32((o) + 0x08)
#define O_W(o)      MEM32((o) + 0x0C)
#define O_H(o)      MEM32((o) + 0x10)
#define O_BPP(o)    MEM32((o) + 0x14)
#define O_PITCH(o)  MEM32((o) + 0x18)
#define O_BITS(o)   MEM32((o) + 0x1C)
#define O_CAPS(o)   MEM32((o) + 0x20)
#define O_BACK(o)   MEM32((o) + 0x24)
#define O_OWNER(o)  MEM32((o) + 0x28)
#define O_ATTACH(o) MEM32((o) + 0x2C)
#define O_PF(o)     MEM32((o) + 0x30)   /* RPF_*, from the DDPIXELFORMAT */
#define O_DDPF(o)   ((o) + 0x34)        /* Original guest DDPIXELFORMAT */
#define O_SIZE      0x54

static void copy_surface_format(uint32_t dst, uint32_t src) {
    O_PF(dst) = O_PF(src);
    memcpy((void*)(uintptr_t)ADDR(O_DDPF(dst)), (const void*)(uintptr_t)ADDR(O_DDPF(src)), 32);
}

#define KIND_DD      1
#define KIND_SURFACE 2

#define DDSCAPS_PRIMARYSURFACE 0x00000200u
#define DDSCAPS_BACKBUFFER     0x00000004u
#define DDSCAPS_FLIP           0x00000010u
#define DDSCAPS_ZBUFFER        0x00020000u
#define DDSCAPS_MIPMAP         0x00400000u
#define DDSCAPS_TEXTURE        0x00001000u

static uint32_t g_vtbl_dd, g_vtbl_surf;
uint32_t ddraw_d3d_vtable(void);   /* defined near the Direct3D block */
static uint32_t g_primary;             /* the surface presented to the window */
static uint32_t g_d3d_rt;              /* the Direct3D render target */
uint32_t g_d3d_prims;                  /* primitives accepted */
uint32_t g_d3d_pixels;                 /* pixels rasterised */
static int      g_mode_w = 640, g_mode_h = 480, g_mode_bpp = 16;

static uint32_t obj_new(uint32_t vtbl, uint32_t kind) {
    uint32_t o = crt_alloc(O_SIZE);
    if (!o) return 0;
    for (uint32_t i = 0; i < O_SIZE; i += 4) MEM32(o + i) = 0;
    O_VTBL(o) = vtbl;
    O_REF(o) = 1;
    O_KIND(o) = kind;
    return o;
}

/* ------------------------------------------------------------- present */

/*
 * Copy a surface into the host's 32bpp DIB. The game renders at 16bpp 565 in
 * the software path, which is what the era and RE3D's Bl16 chunk both say, so
 * the conversion lives here rather than asking the game to change format.
 */
/* --dumpframe PATH: write the first DUMP_PRESENTS frames the game presents to
 * PATH.N.bmp. See ddraw_dump_surface. */
static int g_vtxdump;
void ddraw_set_vtxdump(void) { g_vtxdump = 1; }
static int g_uimap;
void ddraw_set_uimap(void) { g_uimap = 1; }
/*
 * --drawprobe X Y: sample the clear colour, draws that change this pixel,
 * and its final colour at reported presents.
 */
#define DRAW_PROBE_LIMIT 4
static struct { int x, y; } g_probes[DRAW_PROBE_LIMIT];
static unsigned g_probe_count;
static int g_depth_fog;
void ddraw_set_depth_fog(void) { g_depth_fog = 1; }
int ddraw_add_drawprobe(int x, int y) {
    if (g_probe_count == DRAW_PROBE_LIMIT || x < 0 || y < 0) return 0;
    g_probes[g_probe_count].x = x;
    g_probes[g_probe_count++].y = y;
    return 1;
}
static unsigned g_uimap_epoch;
void ddraw_uimap_reset(void) { g_uimap_epoch++; }
#define DUMP_PRESENTS 5
static const char* g_dump_path;
static unsigned g_presents;
unsigned ddraw_present_count(void) { return g_presents; }
static int g_capture_spatial_view;
static unsigned g_present_every = 1;
static unsigned g_gl_capture_frame;
static unsigned g_gl_capture_count = 1;
static unsigned g_gl_capture_scale = 1;
static unsigned g_gl_window_scale = 1;
static unsigned g_gl_present_from;
#include "frame_profile.h"
static void texture_report(unsigned frame, unsigned frames);
#include "audio_profile.h"
AudioStats audio_stats;
int audio_profiling;
static focom_frame_metrics current_frame;
static void log_camera(unsigned frame, const char* event);
static volatile LONG camera_release_turn, camera_lateral;
int ddraw_camera_lateral(void) {
    return InterlockedCompareExchange(&camera_lateral,0,0);
}
static int profile_views;
static LONGLONG draw_ticks;
static void vertex_report(unsigned frame, unsigned frames, double ms);
static uint64_t draw_vertices;
int ddraw_release_turn(void) {
    return InterlockedCompareExchange(&camera_release_turn,0,0) != 0;
}
static unsigned g_camera_frame;
static float g_camera_forward[3];
static LARGE_INTEGER g_frame_frequency;
static int g_log_fps, g_trace_frames;
static unsigned frame_batches(void);

/* Keep the playtest log small and avoid instrumenting every machine lock. */
static void report_fps(unsigned frame, unsigned batches, int gpu, double before, double finish,
                       double prepare, double window) {
    static double elapsed, peak, draw_time;
    static uint64_t vertices;
    double draw_ms = draw_ticks * 1000.0 / g_frame_frequency.QuadPart;
    draw_time += draw_ms;
    vertices += draw_vertices;
    static double wall[4], submit, gpu_time, color, depth, swap;
    static unsigned samples;
    static uint64_t cpu, process;
    static unsigned draws, buffers, textures;
    if (!cpu) { cpu = profile_cpu_ticks(0); process = profile_cpu_ticks(1); }
    wall[0] += before; wall[1] += finish; wall[2] += prepare; wall[3] += window;
    submit += current_frame.submit_ms;
    gpu_time += current_frame.gpu_ms;
    samples += current_frame.gpu_samples;
    swap += current_frame.swap_ms;
    color += current_frame.color_ms;
    depth += current_frame.depth_ms;
    draws += current_frame.draws;
    buffers += current_frame.buffer_uploads;
    textures += current_frame.uploads;
    static unsigned count, worst, gpu_count, max_batches;
    gpu_count += gpu != 0;
    if (batches > max_batches) max_batches = batches;
    double total = before + finish + prepare + window;
    elapsed += total;
    ++count;
    static focom_frame_metrics peak_metrics;
    static double peak_before, peak_finish, peak_draw;
    if (total > peak) {
        peak = total; worst = frame;
        peak_metrics = current_frame;
        peak_before = before;
        peak_finish = finish;
        peak_draw = draw_ms;
    }
    if (profile_views) log_camera(frame,"test");
    if (elapsed < 1000 && total < 100) return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    if (total >= 100)
        fprintf(stderr, "[slow-frame] %02u:%02u:%02u.%03u frame=%u total_ms=%.2f before_ms=%.2f finish_ms=%.2f prepare_ms=%.2f window_ms=%.2f batches=%u gpu=%d draw_ms=%.3f vertices=%llu\n",
                t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, frame, total,
                before, finish, prepare, window, batches, gpu, draw_ms, (unsigned long long)draw_vertices);
    if (!profile_views) log_camera(frame,total >= 100 ? "slow" : "periodic");
    if (elapsed >= 1000) {
        fprintf(stderr, "[fps] %02u:%02u:%02u.%03u frame=%u fps=%.2f frames=%u elapsed_ms=%.2f max_ms=%.2f worst_frame=%u gpu_frames=%u max_batches=%u\n",
                t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, frame,
                count * 1000.0 / elapsed, count, elapsed, peak, worst, gpu_count, max_batches);
        uint64_t c = profile_cpu_ticks(0), p = profile_cpu_ticks(1);
        fprintf(stderr, "[profile] frame=%u frames=%u thread_ms=%.3f process_ms=%.3f before_ms=%.3f finish_ms=%.3f prepare_ms=%.3f window_ms=%.3f submit_ms=%.3f gpu_ms=%.3f color_ms=%.3f depth_ms=%.3f swap_ms=%.3f gpu_samples=%u draws=%u buffers=%u textures=%u draw_ms=%.3f vertices=%llu\n",
                frame, count, (c-cpu)/10000.0/count, (p-process)/10000.0/count,
                wall[0]/count, wall[1]/count, wall[2]/count, wall[3]/count,
                submit/count, samples ? gpu_time/samples : 0, color/count, depth/count,
                swap/count, samples, draws, buffers, textures,
                draw_time/count, (unsigned long long)vertices);
        /* GPU timer queries arrive asynchronously. Attribute only synchronous
         * CPU timings to this particular frame, including time in SwapBuffers. */
        if (peak >= 25.0)
            fprintf(stderr, "[peak] frame=%u total_ms=%.3f before_ms=%.3f draw_ms=%.3f finish_ms=%.3f submit_ms=%.3f swap_ms=%.3f color_ms=%.3f depth_ms=%.3f draws=%u uploads=%u\n",
                    worst, peak, peak_before, peak_draw, peak_finish, peak_metrics.submit_ms,
                    peak_metrics.swap_ms, peak_metrics.color_ms, peak_metrics.depth_ms,
                    peak_metrics.draws, peak_metrics.uploads);
        texture_report(frame, count);
        draw_time = 0;
        vertices = 0;
        audio_report(frame, count, 1000.0 / g_frame_frequency.QuadPart);
        vertex_report(frame, count, 1000.0 / g_frame_frequency.QuadPart);
        crt_report_heap(frame);
        cpu = c; process = p;
        memset(wall, 0, sizeof wall);
        submit = gpu_time = color = depth = 0;
        swap = 0;
        samples = draws = buffers = textures = 0;
        elapsed = peak = 0;
        count = gpu_count = max_batches = 0;
    }
}
static uint32_t g_gl_depth_target;
static uint32_t g_gl_capture_clear, g_gl_capture_target;
static double g_gl_capture_depth = 1.0;
static unsigned g_gl_capture_skipped;
static int g_gl_capture_full_clear;
static const focom_renderer_api* backend;
static focom_renderer* replay;
static unsigned g_gl_deferred_draws;
static int finish_gl_frame(uint32_t surface, uint32_t* display, int pitch, uint8_t** window_image);
static void flush_gl_deferred(void);
static int gl_frame_has_draws(void);

static int capturing_gl_frame(unsigned present) {
    return g_gl_capture_frame && present >= g_gl_capture_frame &&
           present - g_gl_capture_frame < g_gl_capture_count;
}
static int presenting_gl_frame(unsigned present) {
    return g_gl_present_from && present >= g_gl_present_from;
}

static int tracking_gl_frame(unsigned present) {
    return capturing_gl_frame(present) || presenting_gl_frame(present);
}

static int updating_window(unsigned present) {
    return present <= DUMP_PRESENTS || present % 50 == 0 || present % g_present_every == 0;
}

/* Flip exchanges the backing addresses, not the COM surface identities.
 * Retain both images until a complete clear/release, or materialize the
 * requested plane before a CPU reader, partial writer or software draw. */
typedef struct { uint32_t color, depth; int w, h; } retained_image;
static retained_image retained[2];
static int direct_frame, direct_failed, wide_scene;
extern int host_direct_view(focom_display* out);
extern void host_direct_visible(int visible);

static void sync_plane(uint32_t surface, int discard) {
    if (!surface) return;
    uint32_t bits = O_BITS(surface);
    if (!bits) return;
    for (unsigned i=0; i<2; ++i) {
        retained_image* image = retained+i;
        int color = image->color == bits;
        if (!color && image->depth != bits) continue;
        if (!discard) {
            uint16_t* dst = (uint16_t*)(uintptr_t)ADDR(bits);
            size_t count = (size_t)image->w * image->h;
            uint32_t* bgra = color ? malloc(count * sizeof *bgra) : NULL;
            if ((color && !bgra) || !backend->read(replay,i,image->w,image->h,bgra,color ? NULL : dst)) {
                fprintf(stderr,"[render] Failed to synchronize surface %08X slot %u\n",surface,i);
                free(bgra);
                direct_failed = 1;
                return;
            }
            if (color) {
                for (size_t p=0; p<count; ++p) {
                    uint32_t c=bgra[p];
                    dst[p]=(uint16_t)(((c>>8)&0xf800)|((c>>5)&0x7e0)|((c>>3)&31));
                }
                free(bgra);
            }
            static unsigned reads;
            if (++reads <= 5 || !(reads % 100))
                fprintf(stderr,"[render] Sync %s #%u before frame %u caller=%08X\n",
                        color ? "color" : "depth",reads,g_presents+1,g_cur_func);
        }
        if (color) image->color=0;
        else image->depth=0;
    }
}

static void invalidate_gl_surface(uint32_t surface) {
    sync_plane(surface,0);
    if (surface && g_gl_deferred_draws &&
        (surface == g_gl_capture_target || surface == g_gl_depth_target)) {
        flush_gl_deferred();
        ++g_gl_capture_skipped;
    }
}
static unsigned g_window_updates;
static SRWLOCK g_replay_capture_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE g_replay_capture_ready = CONDITION_VARIABLE_INIT;
static const char* g_replay_capture_path;
static int g_replay_capture_ok;
void ddraw_set_dumpframe(const char* p) { g_dump_path = p; }
void ddraw_set_present_every(unsigned n) { g_present_every = n; }
uint32_t ddraw_dump_surface(uint32_t s, const char* path);
static uint32_t dump_surface(uint32_t s, const char* path, unsigned frame);
static void rs_from_surface(rsurf_t* out, uint32_t surface);

int ddraw_capture_replay_frame(const char* path, DWORD timeout_ms) {
    AcquireSRWLockExclusive(&g_replay_capture_lock);
    g_replay_capture_path = path;
    g_replay_capture_ok = 0;
    ULONGLONG deadline = GetTickCount64() + timeout_ms;
    while (g_replay_capture_path) {
        ULONGLONG now = GetTickCount64();
        if (now >= deadline ||
            !SleepConditionVariableSRW(&g_replay_capture_ready, &g_replay_capture_lock,
                                      (DWORD)(deadline - now), 0)) break;
    }
    g_replay_capture_path = NULL;
    int captured = g_replay_capture_ok;
    ReleaseSRWLockExclusive(&g_replay_capture_lock);
    return captured;
}

static void present_surface(uint32_t s) {
    if (!s || !O_BITS(s)) return;
    static LARGE_INTEGER previous_end;
    LARGE_INTEGER start, rendered, prepared, end;
    int measure = g_frame_frequency.QuadPart != 0;
    if (measure) QueryPerformanceCounter(&start);
    AcquireSRWLockExclusive(&g_replay_capture_lock);
    if (g_replay_capture_path) {
        g_replay_capture_ok = ddraw_dump_surface(s, g_replay_capture_path) != UINT32_MAX;
        g_replay_capture_path = NULL;
        WakeConditionVariable(&g_replay_capture_ready);
    }
    ReleaseSRWLockExclusive(&g_replay_capture_lock);
    uint32_t* dst = (uint32_t*)host_surface();
    if (!dst) return;
    unsigned np = ++g_presents;
    if (focom_mode.horizontal > 1.0f) {
        if (wide_scene != focom_world_input())
            fprintf(stderr, "[display] frame=%u input=%s\n", np, wide_scene ? "world" : "canvas");
        focom_present_world(wide_scene);
        wide_scene = 0;
    }
    extern void focom_load_frame(unsigned frame);
    focom_load_frame(np);
    if (g_log_fps) {
        profile_begin_frame(np);
        current_frame = (focom_frame_metrics){0};
    }
    int report = np <= DUMP_PRESENTS || np % 50 == 0;
    int update = updating_window(np);
    int w = (int)O_W(s), h = (int)O_H(s);
    int hw = host_width(), hh = host_height();
    int gpu = 0;
    direct_frame = 0;
    unsigned batches = g_log_fps ? frame_batches() : 0;
    uint8_t* window_image = NULL;
    if (tracking_gl_frame(np))
        gpu = finish_gl_frame(s, update && w == hw && h == hh ? dst : NULL, hw, &window_image);
    if (!update) {
        if (measure) mach_report_frame(np, 0, 0);
        previous_end.QuadPart = 0;
        return;
    }
    if (measure) QueryPerformanceCounter(&rendered);
    ++g_window_updates;
    if (w > hw) w = hw;
    if (h > hh) h = hh;

    if (!gpu) sync_plane(s,0);
    if (!gpu && O_BPP(s) == 16) {
        for (int y = 0; y < h; y++) {
            const uint16_t* src =
                (const uint16_t*)(uintptr_t)ADDR(O_BITS(s) + (uint32_t)y * O_PITCH(s));
            uint32_t* d = dst + (size_t)y * hw;
            for (int x = 0; x < w; x++) {
                uint16_t p = src[x];
                unsigned r = (p >> 11) & 0x1F, g = (p >> 5) & 0x3F, b = p & 0x1F;
                d[x] = (uint32_t)(((r * 255 + 15) / 31) << 16 |
                                  ((g * 255 + 31) / 63) << 8 |
                                  ((b * 255 + 15) / 31));
            }
        }
    } else if (!gpu && O_BPP(s) == 32) {
        for (int y = 0; y < h; y++) {
            const uint32_t* src =
                (const uint32_t*)(uintptr_t)ADDR(O_BITS(s) + (uint32_t)y * O_PITCH(s));
            memcpy(dst + (size_t)y * hw, src, (size_t)w * 4);
        }
    } else if (!gpu && O_BPP(s) == 8) {
        /* No palette plumbing yet: show intensity so something is visible
         * rather than nothing. ponytail: wire SetPalette when a 8bpp mode
         * actually gets used. */
        for (int y = 0; y < h; y++) {
            const uint8_t* src =
                (const uint8_t*)(uintptr_t)ADDR(O_BITS(s) + (uint32_t)y * O_PITCH(s));
            uint32_t* d = dst + (size_t)y * hw;
            for (int x = 0; x < w; x++)
                d[x] = (uint32_t)(src[x] * 0x010101u);
        }
    }
    /* The first few presents say whether the frame has anything in it. A black
     * window and no window at all look the same from a log. */
    /* The first frames are the clear colour before the UI has anything to
     * draw, so sample early AND every 50th. np counts every present, not just
     * the reported ones -- gating the increment on the report is how the log
     * stopped dead at five. */
    if (report && direct_frame && !g_dump_path) {
        fprintf(stderr, "[present] #%u surface 0x%08X %dx%d: direct GPU display\n",np,s,w,h);
    } else if (report) {
        for (unsigned i = 0; i < g_probe_count; i++) {
            int x = g_probes[i].x, y = g_probes[i].y;
            if (x >= w || y >= h) continue;
            uint32_t pixel = dst[(size_t)y * hw + x];
            fprintf(stderr, "[probe] present#%u %06X at (%d,%d) surface=%08X\n",
                    np, pixel & 0xFFFFFFu, x, y, s);
        }
        uint32_t nz = 0;
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
                if (dst[(size_t)y * hw + x] & 0xFFFFFFu) nz++;
        fprintf(stderr, "[present] #%u surface 0x%08X %dx%d: %u of %d pixels"
                        " non-black, %u rasterised in %u prims\n",
                np, s, w, h, nz, w * h, g_d3d_pixels, g_d3d_prims);
        if (g_present_every > 1)
            fprintf(stderr, "[present] #%u requested window updates: %u\n", np, g_window_updates);
        if (g_dump_path) {
            char path[512];
            snprintf(path, sizeof path, "%s.%u.bmp", g_dump_path, np);
            dump_surface(s, path, np);
        }
    }
    if (measure) QueryPerformanceCounter(&prepared);
    if (direct_frame) {
        host_direct_visible(1);
    } else if (window_image && host_present_image(window_image, w * (int)g_gl_window_scale,
                                           h * (int)g_gl_window_scale)) {
        static unsigned scaled_frames;
        ++scaled_frames;
        if (scaled_frames == 1 || report)
            fprintf(stderr, "[gl40] Frame %u window image %ux%u: %u scaled GPU frames shown\n",
                    np, w * g_gl_window_scale, h * g_gl_window_scale, scaled_frames);
    } else {
        host_present();
    }
    free(window_image);
    if (measure) {
        double ms = 1000.0 / g_frame_frequency.QuadPart;
        QueryPerformanceCounter(&end);
        if (g_log_fps && previous_end.QuadPart)
            report_fps(np, batches, gpu, (start.QuadPart - previous_end.QuadPart) * ms,
                       (rendered.QuadPart - start.QuadPart) * ms,
                       (prepared.QuadPart - rendered.QuadPart) * ms,
                       (end.QuadPart - prepared.QuadPart) * ms);
        if (g_trace_frames) mach_report_frame(np, ms, previous_end.QuadPart != 0);
        if (g_trace_frames && previous_end.QuadPart) {
            fprintf(stderr, "[frame-time] frame=%u gpu=%d before=%.3f finish=%.3f prepare=%.3f window=%.3f total=%.3f ms\n",
                    np, gpu, (start.QuadPart - previous_end.QuadPart) * ms,
                    (rendered.QuadPart - start.QuadPart) * ms,
                    (prepared.QuadPart - rendered.QuadPart) * ms,
                    (end.QuadPart - prepared.QuadPart) * ms,
                    (end.QuadPart - previous_end.QuadPart) * ms);
        }
        draw_ticks = 0;
        draw_vertices = 0;
        previous_end = end;
    }
}

/* ------------------------------------------------------ IUnknown, shared */

/*
 * QueryInterface has to read the GUID, and answering yes to everything is the
 * trap. RECON.md found GUIDs for DirectDraw 2/4/7 and Direct3D 2/3 in .rdata,
 * so the game probes for a hardware renderer; accepting IID_IDirect3D hands it
 * an object whose vtable has surface methods at Direct3D slots, and the first
 * call goes somewhere arbitrary.
 *
 * Refusing Direct3D is not a limitation, it is the point. RE3D falls back
 * through Direct3D hardware, Direct3D RGB, then DirectDraw memory-lock, and the
 * memory-lock renderer (CDD7MemRenderer) is the one implemented here. A clean
 * E_NOINTERFACE is how the game is told to take it.
 *
 * The first dword of the GUID identifies each one uniquely, so that is all that
 * is compared.
 */
static void m_QueryInterface(void) {
    uint32_t o = ARG(0), riid = ARG(1), ppv = ARG(2);
    uint32_t g = riid ? MEM32(riid) : 0;

    int is_dd = (g == 0x6C14DB80u ||   /* IID_IDirectDraw  */
                 g == 0xB3A6F3E0u ||   /* IID_IDirectDraw2 */
                 g == 0x9C59509Au ||   /* IID_IDirectDraw4 */
                 g == 0x15E65EC0u);    /* IID_IDirectDraw7 */
    int is_surf = (g == 0x6C14DB81u || /* IID_IDirectDrawSurface  */
                   g == 0x57805885u || /* ...Surface2 */
                   g == 0xDA044E00u || /* ...Surface3 */
                   g == 0x0B2B8630u || /* ...Surface4 */
                   g == 0x06675A80u);  /* ...Surface7 */
    int is_d3d = (g == 0x3BBA0080u ||  /* IID_IDirect3D  */
                  g == 0x6AAE1EC1u ||  /* IID_IDirect3D2 */
                  g == 0xBB223240u ||  /* IID_IDirect3D3 */
                  g == 0xF5049E77u);   /* IID_IDirect3D7 */

    if (is_d3d) {
        uint32_t vt = ddraw_d3d_vtable();
        uint32_t d = obj_new(vt, KIND_DD);
        if (ppv) MEM32(ppv) = d;
        fprintf(stderr, "[com] QueryInterface {%08X-...} -> IDirect3D7 "
                        "0x%08X\n", g, d);
        RET(d ? DD_OK : E_NOINTERFACE); STDRET(3);
        return;
    }
    if (!is_dd && !is_surf) {
        if (ppv) MEM32(ppv) = 0;
        fprintf(stderr, "[com] QueryInterface {%08X-...} -> E_NOINTERFACE%s\n",
                g, is_d3d ? "  (Direct3D refused: use the software path)" : "");
        RET(E_NOINTERFACE); STDRET(3);
        return;
    }
    /* The version differences are appended methods, and the vtables below are
     * padded through v7, so one object serves every version of its interface. */
    fprintf(stderr, "[com] QueryInterface {%08X-...} -> accepted (%s)\n",
            g, is_dd ? "IDirectDraw" : "Surface");
    if (ppv) MEM32(ppv) = o;
    O_REF(o)++;
    RET(DD_OK); STDRET(3);
}
static void m_AddRef(void)  { O_REF(ARG(0))++; RET(O_REF(ARG(0))); STDRET(1); }
static void m_Release(void) {
    uint32_t o = ARG(0);
    if (O_REF(o)) O_REF(o)--;
    RET(O_REF(o)); STDRET(1);
}

static uint32_t surface_release(uint32_t surface) {
    if (!surface || !O_REF(surface)) return 0;
    uint32_t refs = --O_REF(surface);
    if (!refs) {
        sync_plane(surface,1);
        invalidate_gl_surface(surface);
        if (g_primary == surface) g_primary = 0;
        surface_release(O_BACK(surface));
        surface_release(O_ATTACH(surface));
        crt_release(O_BITS(surface));
        crt_release(surface);
    }
    return refs;
}

static void surface_bind(volatile uint32_t* slot, uint32_t surface) {
    uint32_t old = *slot;
    if (surface == old) return;
    if (surface) O_REF(surface)++;
    *slot = surface;
    surface_release(old);
}

static void sf_Release(void) {
    RET(surface_release(ARG(0))); STDRET(1);
}

/* --------------------------------------------------------- IDirectDraw */

static void dd_SetCooperativeLevel(void) {
    if (g_trace) fprintf(stderr, "[dd] SetCooperativeLevel(flags=0x%X)\n", ARG(2));
    RET(DD_OK); STDRET(3);
}

/*
 * SetDisplayMode(w, h, bpp, refresh, flags) -- FIVE arguments.
 *
 * IDirectDraw v1 took three, and the shim purged for three. The game holds an
 * IDirectDraw7 (it came from DirectDrawCreateEx, and it calls GetAvailableVidMem
 * which only exists from DD2 on), so eight bytes of refresh rate and flags were
 * left on the target stack. The caller then popped its saved registers off the
 * wrong slots: CUtilityDevice::SelectRenderer came back from creating the
 * screen with `this` == 0 and faulted writing this+0x48. Two registers of
 * collateral from one wrong purge count, a long way from the shim.
 */
static void dd_SetDisplayMode(void) {
    int w = (int)ARG(1), h = (int)ARG(2), bpp = (int)ARG(3);
    fprintf(stderr, "[dd] SetDisplayMode %dx%d %dbpp refresh=%u flags=0x%X\n",
            w, h, bpp, ARG(4), ARG(5));
    if (w <= 0 || h <= 0) { RET(DDERR_INVALIDPARAMS); STDRET(6); return; }
    if (!host_resize(w, h)) { RET(DDERR_OUTOFMEMORY); STDRET(6); return; }
    g_mode_w = w;
    g_mode_h = h;
    g_mode_bpp = bpp;
    RET(DD_OK); STDRET(6);
}

static void dd_RestoreDisplayMode(void) { RET(DD_OK); STDRET(1); }
static void dd_Compact(void)            { RET(DD_OK); STDRET(1); }
static void dd_FlipToGDISurface(void)   { RET(DD_OK); STDRET(1); }
static void dd_WaitForVB(void)          { RET(DD_OK); STDRET(3); }

static void dd_GetDisplayMode(void) {
    /* DDSURFACEDESC: dwSize, dwFlags, dwHeight, dwWidth, lPitch, ... and the
     * DDPIXELFORMAT at +0x48. */
    uint32_t d = ARG(1);
    if (d) {
        MEM32(d + 0x08) = (uint32_t)g_mode_h;
        MEM32(d + 0x0C) = (uint32_t)g_mode_w;
        MEM32(d + 0x10) = (uint32_t)(g_mode_w * (g_mode_bpp / 8));
        MEM32(d + 0x48) = 32;                 /* DDPIXELFORMAT.dwSize */
        MEM32(d + 0x4C) = 0x40;               /* DDPF_RGB */
        MEM32(d + 0x54) = (uint32_t)g_mode_bpp;
        if (g_mode_bpp == 16) {
            MEM32(d + 0x58) = 0xF800; MEM32(d + 0x5C) = 0x07E0;
            MEM32(d + 0x60) = 0x001F;
        } else {
            MEM32(d + 0x58) = 0x00FF0000; MEM32(d + 0x5C) = 0x0000FF00;
            MEM32(d + 0x60) = 0x000000FF;
        }
    }
    RET(DD_OK); STDRET(2);
}

/*
 * GetCaps, filled in properly. The near-empty version was reporting
 * dwVidMemTotal = 0 and dwVidMemFree = 0, and a device with no video memory is
 * a device the game cannot allocate a surface on -- so it discarded the
 * enumerated device and exited.
 *
 * DDCAPS offsets, from ddraw.h's DDCAPS_DX7: dwSize 0x00, dwCaps 0x04,
 * dwCaps2 0x08, dwCKeyCaps 0x0C, dwFXCaps 0x10, then bit-depth fields, and
 * dwVidMemTotal/dwVidMemFree at 0x3C/0x40 -- NOT at 0x54, which is where a
 * reading of the older DDCAPS puts them.
 *
 * DDCAPS_3D is deliberately not claimed. Claiming it invites the Direct3D
 * calls that QueryInterface refuses, and the software renderer is the target.
 */
#define DDCAPS_BLT            0x00000040u
#define DDCAPS_BLTQUEUE       0x00000080u
#define DDCAPS_BLTFOURCC      0x00000100u
#define DDCAPS_BLTSTRETCH     0x00000200u
#define DDCAPS_GDI            0x00000400u
#define DDCAPS_CANBLTSYSMEM   0x00000800u
#define DDCAPS_COLORKEY       0x00000008u
#define DDCAPS_CANCLIP        0x00000010u
#define DDCAPS_CANCLIPSTRETCHED 0x00000020u
#define DDCAPS_PALETTE        0x00004000u
#define DDCAPS_BLTCOLORFILL   0x04000000u
#define DDCAPS2_CANRENDERWINDOWED 0x00080000u
#define DDCAPS2_WIDESURFACES      0x00001000u

/* Allow the guest to budget both colour buffers and depth at the requested
 * raster. Keep the legacy report for modes that fit in its original budget.
 * This is the emulated DirectDraw device, backed by the 1 GiB guest heap. */
static uint32_t dd_video_memory(void) {
    uint32_t bytes = 64u << 20;
    uint32_t required = (uint32_t)focom_mode.width * focom_mode.height * 6u + (16u << 20);
    while (bytes < required && bytes < (256u << 20)) bytes *= 2;
    return bytes;
}

static void fill_caps(uint32_t c) {
    if (!c) return;
    for (uint32_t i = 0; i < 380; i += 4) MEM32(c + i) = 0;
    MEM32(c + 0x00) = 380;
    MEM32(c + 0x04) = 0x00000001u /* DDCAPS_3D: worth 0x200 of the mask the
                                     acceptance check at 0x007318C0 builds */ |
                      DDCAPS_BLT | DDCAPS_BLTQUEUE | DDCAPS_BLTFOURCC |
                      DDCAPS_BLTSTRETCH | DDCAPS_GDI | DDCAPS_CANBLTSYSMEM |
                      DDCAPS_COLORKEY | DDCAPS_CANCLIP |
                      DDCAPS_CANCLIPSTRETCHED | DDCAPS_PALETTE |
                      DDCAPS_BLTCOLORFILL;
    MEM32(c + 0x08) = DDCAPS2_CANRENDERWINDOWED | DDCAPS2_WIDESURFACES;
    MEM32(c + 0x0C) = 0x00000001u;      /* DDCKEYCAPS_DESTBLT */
    MEM32(c + 0x18) = 0x00000001u;      /* DDPCAPS_8BIT */
    MEM32(c + 0x3C) = dd_video_memory();        /* dwVidMemTotal */
    MEM32(c + 0x40) = dd_video_memory();        /* dwVidMemFree  */
}

static void dd_GetCaps(void) {
    fill_caps(ARG(1));                   /* driver caps */
    fill_caps(ARG(2));                   /* HEL caps    */
    fprintf(stderr, "[dd] GetCaps -> blt/stretch/gdi, %u MiB video memory\n", dd_video_memory() >> 20);
    RET(DD_OK); STDRET(3);
}

static void dd_GetMonitorFrequency(void) {
    if (ARG(1)) MEM32(ARG(1)) = 60;
    RET(DD_OK); STDRET(2);
}
static void dd_GetScanLine(void) {
    if (ARG(1)) MEM32(ARG(1)) = 0;
    RET(DD_OK); STDRET(2);
}
static void dd_GetVBStatus(void) {
    if (ARG(1)) MEM32(ARG(1)) = 0;
    RET(DD_OK); STDRET(2);
}

static uint32_t make_surface(uint32_t w, uint32_t h, uint32_t bpp, uint32_t caps) {
    if (!bpp) bpp = (uint32_t)g_mode_bpp;
    uint64_t stride = ((uint64_t)w * (bpp / 8) + 3u) & ~UINT64_C(3);
    if (!stride || !h || stride > (INT32_MAX - 16u) / h) return 0;
    uint32_t pitch = (uint32_t)stride;
    uint32_t s = obj_new(g_vtbl_surf, KIND_SURFACE);
    if (!s) return 0;
    O_W(s) = w; O_H(s) = h; O_BPP(s) = bpp;
    O_PITCH(s) = pitch;
    O_BITS(s) = crt_alloc(pitch * h + 16);
    if (!O_BITS(s)) { crt_release(s); return 0; }
    O_CAPS(s) = caps;
    memset((void*)(uintptr_t)ADDR(O_BITS(s)), 0, pitch * h);
    return s;
}

static void dd_CreateSurface(void) {
    /* Texture batches can span several music buffer revolutions. */
    mm_timer_yield_pending();
    uint32_t desc = ARG(1), pps = ARG(2);
    if (!pps) { RET(DDERR_INVALIDPARAMS); STDRET(4); return; }
    MEM32(pps) = 0;
    uint32_t flags = desc ? MEM32(desc + 0x04) : 0;
    uint32_t h = desc ? MEM32(desc + 0x08) : 0;
    uint32_t w = desc ? MEM32(desc + 0x0C) : 0;
    uint32_t caps = desc ? MEM32(desc + 0x68) : 0;   /* DDSURFACEDESC.ddsCaps */
    uint32_t backs = desc ? MEM32(desc + 0x14) : 0;  /* dwBackBufferCount */

    if (!w || !h) { w = (uint32_t)g_mode_w; h = (uint32_t)g_mode_h; }

    uint32_t bpp = 0;
    if (desc && MEM32(desc + 0x48)) bpp = MEM32(desc + 0x54);

    uint32_t s = make_surface(w, h, bpp, caps);
    if (!s) { RET(E_OUTOFMEMORY); STDRET(4); return; }

    /* A bit depth is not a pixel format. DDPIXELFORMAT sits at desc+0x48 and
     * its masks are the only thing that distinguishes 565 from 1555 from 4444,
     * or XRGB8888 from ARGB8888. Decoding the font atlas as 565 when it is
     * 1555 is what put a solid red panel over the game's own title. */
    if (desc && MEM32(desc + 0x48)) {
        uint32_t rm = MEM32(desc + 0x58), am = MEM32(desc + 0x64);
        memcpy((void*)(uintptr_t)ADDR(O_DDPF(s)), (const void*)(uintptr_t)ADDR(desc + 0x48), 32);
        if (O_BPP(s) == 16)
            O_PF(s) = (am == 0x8000u) ? RPF_ARGB1555
                    : (am == 0xF000u) ? RPF_ARGB4444
                    : (rm == 0x7C00u) ? RPF_ARGB1555 : RPF_RGB565;
        else if (O_BPP(s) == 32)
            O_PF(s) = am ? RPF_ARGB8888 : RPF_XRGB8888;
    }

    if (caps & DDSCAPS_PRIMARYSURFACE) {
        /* A flipping primary gets a back buffer, and the game renders there. */
        if (backs || (caps & DDSCAPS_FLIP)) {
            uint32_t b = make_surface(w, h, O_BPP(s), DDSCAPS_BACKBUFFER);
            if (!b) { surface_release(s); RET(E_OUTOFMEMORY); STDRET(4); return; }
            O_BACK(s) = b;
            O_OWNER(b) = ARG(0);
            copy_surface_format(b, s);
        }
        g_primary = s;
    }
    O_OWNER(s) = ARG(0);
    MEM32(pps) = s;
    if (g_trace || (caps & DDSCAPS_PRIMARYSURFACE)) {
        fprintf(stderr, "[dd] CreateSurface %ux%u %ubpp caps=0x%X flags=0x%X -> "
                        "0x%08X data=0x%08X%s\n", w, h, O_BPP(s), caps, flags, s, O_BITS(s),
                (caps & DDSCAPS_PRIMARYSURFACE) ? " (primary)" : "");
        /* DDPIXELFORMAT starts at desc+0x48: size, flags, fourcc, bitcount, then
         * the R/G/B/alpha masks. A 16-bit texture is 565, 1555 or 4444 and only
         * these say which. */
        if (desc && MEM32(desc + 0x48))
            fprintf(stderr, "[dd]   pf flags=0x%X bits=%u R=%08X G=%08X B=%08X"
                            " A=%08X\n",
                    MEM32(desc + 0x4C), MEM32(desc + 0x54), MEM32(desc + 0x58),
                    MEM32(desc + 0x5C), MEM32(desc + 0x60), MEM32(desc + 0x64));
    }
    RET(DD_OK); STDRET(4);
}

static void dd_CreateClipper(void) {
    /* A clipper the game can hold and call Release on. Clipping is the
     * window's job here, so it does nothing else. */
    uint32_t c = obj_new(g_vtbl_surf, KIND_SURFACE);
    if (ARG(2)) MEM32(ARG(2)) = c;
    RET(DD_OK); STDRET(4);
}
static void dd_CreatePalette(void) {
    uint32_t p = obj_new(g_vtbl_surf, KIND_SURFACE);
    if (ARG(3)) MEM32(ARG(3)) = p;
    RET(DD_OK); STDRET(5);
}
static void dd_DuplicateSurface(void) {
    uint32_t src = ARG(1), out = ARG(2);
    if (!src || !out) { RET(DDERR_INVALIDPARAMS); STDRET(3); return; }
    MEM32(out) = 0;
    uint32_t s = make_surface(O_W(src), O_H(src), O_BPP(src), 0);
    if (!s) { RET(E_OUTOFMEMORY); STDRET(3); return; }
    copy_surface_format(s, src);
    MEM32(out) = s;
    RET(DD_OK); STDRET(3);
}
static void dd_GetGDISurface(void) {
    if (!ARG(1)) { RET(DDERR_INVALIDPARAMS); STDRET(2); return; }
    MEM32(ARG(1)) = g_primary;
    if (g_primary) O_REF(g_primary)++;
    RET(DD_OK); STDRET(2);
}
static void dd_GetFourCC(void) {
    if (ARG(1)) MEM32(ARG(1)) = 0;
    RET(DD_OK); STDRET(3);
}
static void dd_Initialize(void)  { RET(DD_OK); STDRET(2); }

static void dd_GetAvailableVidMem(void) {
    /* Reporting zero makes the game decide it cannot allocate
     * surfaces and give up before it draws anything. */
    if (ARG(2)) MEM32(ARG(2)) = dd_video_memory();
    if (ARG(3)) MEM32(ARG(3)) = dd_video_memory();
    RET(DD_OK); STDRET(4);
}

/*
 * EnumDisplayModes has to call back INTO lifted code, which is the other
 * direction across the boundary.
 *
 * The descriptor is a DDSURFACEDESC2, because the game reached this through
 * IDirectDraw7. In the 32-bit ABI that is 124 bytes -- NOT the 108 this used to
 * report, which is DDSURFACEDESC version 1. (The header's sizeof is 136 on a
 * 64-bit build: lpSurface is a pointer, so the 64-bit layout is 8 bytes longer
 * and every field after +0x24 moves. The offsets below are the 32-bit ones and
 * are what the original shim already used -- only the size and the flags were
 * from the wrong version.)
 *
 * A LIST of modes is offered rather than one. The game picks a mode from what
 * it is given and configures its renderer around it; offered a single mode that
 * happens not to match what it wants, it has nothing to choose.
 */
#define DDSD_SIZE  0x6C
#define DDSD2_SIZE 0x7C

static void dd_mode_desc(uint32_t d, uint32_t w, uint32_t h, uint32_t bpp) {
    for (uint32_t i = 0; i < DDSD2_SIZE; i += 4) MEM32(d + i) = 0;
    MEM32(d + 0x00) = DDSD2_SIZE;
    /* CAPS|HEIGHT|WIDTH|PITCH|PIXELFORMAT|REFRESHRATE */
    MEM32(d + 0x04) = 0x1 | 0x2 | 0x4 | 0x8 | 0x1000 | 0x40000;
    MEM32(d + 0x08) = h;
    MEM32(d + 0x0C) = w;
    MEM32(d + 0x10) = w * (bpp / 8);          /* lPitch */
    MEM32(d + 0x18) = 60;                     /* dwRefreshRate */
    MEM32(d + 0x48) = 32;                     /* ddpfPixelFormat.dwSize */
    MEM32(d + 0x4C) = 0x40;                   /* DDPF_RGB */
    MEM32(d + 0x54) = bpp;                    /* dwRGBBitCount */
    if (bpp == 16) {
        MEM32(d + 0x58) = 0xF800;             /* 5-6-5 */
        MEM32(d + 0x5C) = 0x07E0;
        MEM32(d + 0x60) = 0x001F;
    } else {
        MEM32(d + 0x58) = 0x00FF0000;         /* 8-8-8 */
        MEM32(d + 0x5C) = 0x0000FF00;
        MEM32(d + 0x60) = 0x000000FF;
    }
    MEM32(d + 0x68) = 0x00000200;             /* ddsCaps: DDSCAPS_PRIMARYSURFACE */
}

static void dd_EnumDisplayModes(void) {
    static const struct { uint32_t w, h; } modes[] = {
        {640, 480}, {800, 600}, {1024, 768}, {1280, 1024},
    };
    static const uint32_t depths[] = {16, 32};
    uint32_t ctx = ARG(3), cb = ARG(4);
    recomp_func_t f = cb ? recomp_lookup(cb) : NULL;
    if (!f) {
        if (cb) fprintf(stderr, "[dd] EnumDisplayModes: callback 0x%08X is not "
                                "in the dispatch table\n", cb);
        RET(DD_OK); STDRET(5); return;
    }
    uint32_t d = crt_alloc(DDSD2_SIZE);
    unsigned offered = 0;
    for (unsigned m = 0; m < sizeof modes / sizeof modes[0]; m++) {
        for (unsigned b = 0; b < 2; b++) {
            int custom = m == 3 && focom_mode.horizontal > 1.0f;
            dd_mode_desc(d, custom ? focom_mode.width : modes[m].w,
                         custom ? focom_mode.height : modes[m].h, depths[b]);
            uint32_t save = g_esp, save_fn = g_cur_func;
            PUSH32(g_esp, ctx);
            PUSH32(g_esp, d);
            PUSH32(g_esp, RECOMP_RETADDR);
            f();                      /* the callback's `ret 8` balances it */
            g_cur_func = save_fn;
            if (g_esp != save) g_esp = save;
            offered++;
            if (g_eax == 0) {         /* DDENUMRET_CANCEL: it has seen enough */
                fprintf(stderr, "[dd] EnumDisplayModes -> %u modes, cancelled\n",
                        offered);
                RET(DD_OK); STDRET(5); return;
            }
        }
    }
    fprintf(stderr, "[dd] EnumDisplayModes -> %u modes offered\n", offered);
    RET(DD_OK); STDRET(5);
}
static void dd_EnumSurfaces(void) { RET(DD_OK); STDRET(5); }

/* ------------------------------------------------ IDirectDrawSurface */

static void surface_pixel_format(uint32_t s, uint32_t format) {
    if (MEM32(O_DDPF(s))) {
        memcpy((void*)(uintptr_t)ADDR(format), (const void*)(uintptr_t)ADDR(O_DDPF(s)), 32);
        return;
    }
    uint32_t bpp = O_BPP(s);
    MEM32(format + 0x00) = 32;
    MEM32(format + 0x04) = DDPF_RGB;
    MEM32(format + 0x08) = 0;
    MEM32(format + 0x0C) = bpp;
    MEM32(format + 0x10) = bpp == 16 ? 0xF800 : 0x00FF0000;
    MEM32(format + 0x14) = bpp == 16 ? 0x07E0 : 0x0000FF00;
    MEM32(format + 0x18) = bpp == 16 ? 0x001F : 0x000000FF;
    MEM32(format + 0x1C) = 0;
}

static HRESULT surface_description(uint32_t s, uint32_t desc, uint32_t bits) {
    if (!desc) return DDERR_INVALIDPARAMS;
    /* The same shim serves Surface and Surface7 callers. Their 32-bit
     * descriptors have common fields but different-sized caps structures. */
    uint32_t size = MEM32(desc);
    if (size != DDSD_SIZE && size != DDSD2_SIZE) return DDERR_INVALIDPARAMS;
    for (uint32_t i = 4; i < size; i += 4) MEM32(desc + i) = 0;
    MEM32(desc + 0x04) = 0x0000100F;
    MEM32(desc + 0x08) = O_H(s);
    MEM32(desc + 0x0C) = O_W(s);
    MEM32(desc + 0x10) = O_PITCH(s);
    MEM32(desc + 0x24) = bits;
    surface_pixel_format(s, desc + 0x48);
    MEM32(desc + 0x68) = O_CAPS(s);
    return DD_OK;
}

static void sf_Lock(void) {
    uint32_t s = ARG(0), rect = ARG(1), desc = ARG(2);
    uint64_t bits = O_BITS(s);
    if (rect) {
        int32_t left = (int32_t)MEM32(rect), top = (int32_t)MEM32(rect + 4);
        int32_t right = (int32_t)MEM32(rect + 8), bottom = (int32_t)MEM32(rect + 12);
        if (left < 0 || top < 0 || right < left || bottom < top ||
            (uint32_t)right > O_W(s) || (uint32_t)bottom > O_H(s)) {
            RET(DDERR_INVALIDPARAMS); STDRET(5); return;
        }
        bits += (uint64_t)(uint32_t)top * O_PITCH(s) + (uint64_t)(uint32_t)left * (O_BPP(s) / 8);
        if (bits > UINT32_MAX) { RET(DDERR_INVALIDPARAMS); STDRET(5); return; }
    }
    /* Who locks a 256x256 32-bit surface? The font sheets are the ones that
     * come out bottom-up, and the lifted function that fills them is the one
     * place a fix belongs. */
    { static unsigned n;
      if (s && O_W(s) == 256 && O_H(s) == 256 && O_BPP(s) == 32 && n++ < 10)
          fprintf(stderr, "[dd] Lock 256x256x32 0x%08X from lifted 0x%08X\n",
                  s, g_cur_func); }
    HRESULT hr = surface_description(s, desc, (uint32_t)bits);
    if (SUCCEEDED(hr)) invalidate_gl_surface(s);
    RET(hr); STDRET(5);
}

static void sf_Unlock(void) {
    uint32_t s = ARG(0);
    if (s == g_primary || O_CAPS(s) & DDSCAPS_PRIMARYSURFACE) present_surface(s);
    RET(DD_OK); STDRET(2);
}

/*
 * --dumpframe PATH: write the render target to a BMP, from whichever lifted
 * thread is running.
 *
 * The game sets a mode, creates a flipping primary with a back buffer and a
 * Z buffer, creates a Direct3D device against the back buffer, uploads
 * textures and sets render state -- and never calls Flip, because
 * CDD7FSScreen::Present (sub_007363B0) is never reached. That leaves one
 * question that reading code cannot answer: is there an image sitting in that
 * surface, or is nothing being drawn into it?
 *
 * A host thread that presented on a timer was tried first and never ticked:
 * present_surface ends in UpdateWindow, which waits on the window owner's
 * message pump, and stderr from a second thread under redirection is its own
 * hazard. A file needs neither. The non-black pixel count goes in the log, so
 * a run answers the question without anyone opening the image.
 *
 * This is a diagnostic, not a fix. The real present has to come from the game.
 */
uint32_t ddraw_dump_target(const char* path) {
    return ddraw_dump_surface(g_d3d_rt ? g_d3d_rt : g_primary, path);
}

static int write_render_bmp(const char* path, uint32_t w, uint32_t h, const void* out) {
    uint32_t px = w * h * 4, fsz = 14 + 40 + px, off = 14 + 40;
    uint8_t fh[14] = {'B', 'M'};
    memcpy(fh + 2, &fsz, 4);
    memcpy(fh + 10, &off, 4);
    uint8_t ih[40] = {0};
    uint32_t v40 = 40, planes_bits = (1u) | (32u << 16), zero = 0;
    int32_t negh = -(int32_t)h;
    memcpy(ih + 0, &v40, 4);
    memcpy(ih + 4, &w, 4);
    memcpy(ih + 8, &negh, 4);          /* top-down */
    memcpy(ih + 12, &planes_bits, 4);
    memcpy(ih + 16, &zero, 4);         /* BI_RGB */
    memcpy(ih + 20, &px, 4);

    FILE* f = fopen(path, "wb");
    int written = 0;
    if (f) {
        written = fwrite(fh, 1, 14, f) == 14 && fwrite(ih, 1, 40, f) == 40 &&
                  fwrite(out, 1, px, f) == px;
        if (fclose(f) != 0) written = 0;
    }
    return written;
}

typedef struct {
    const char* path;
    uint32_t *pixels;
    uint32_t surface, width, height, bpp, nonblack;
} frame_dump;

static volatile LONG dump_busy;

static int save_dump(const frame_dump* job) {
    int ok = write_render_bmp(job->path, job->width, job->height, job->pixels);
    fprintf(stderr, "[dump] %s: surface 0x%08X %ux%u %ubpp, %u of %u pixels non-black\n",
            ok ? job->path : "(write failed)", job->surface, job->width, job->height,
            job->bpp, job->nonblack, job->width * job->height);
    free(job->pixels);
    return ok;
}

static DWORD WINAPI save_frame_worker(void* data) {
    save_dump(data);
    free(data);
    InterlockedExchange(&dump_busy, 0);
    return 0;
}

uint32_t ddraw_dump_surface(uint32_t s, const char* path) {
    return dump_surface(s, path, 0);
}

static uint32_t dump_surface(uint32_t s, const char* path, unsigned frame) {
    invalidate_gl_surface(s);
    if (!s || !O_BITS(s)) {
        fprintf(stderr, "[dump] nothing to dump (rt=0x%08X primary=0x%08X)\n",
                g_d3d_rt, g_primary);
        return 0xFFFFFFFFu;
    }
    uint32_t w = O_W(s), h = O_H(s), bpp = O_BPP(s), pitch = O_PITCH(s);
    rsurf_t surface;
    rs_from_surface(&surface, s);
    uint32_t* out = (uint32_t*)malloc((size_t)w * h * 4);
    if (!out) return 0xFFFFFFFFu;

    uint32_t nz = 0;
    for (uint32_t y = 0; y < h; y++) {
        uint32_t* d = out + (size_t)y * w;
        if (bpp == 16) {
            for (uint32_t x = 0; x < w; x++) {
                d[x] = raster_peek(&surface, (int)x, (int)y) & 0xFFFFFFu;
                if (d[x]) nz++;
            }
        } else if (bpp == 32) {
            const uint32_t* r = (const uint32_t*)(surface.bits + (size_t)y * pitch);
            for (uint32_t x = 0; x < w; x++) {
                d[x] = r[x];
                if (r[x] & 0xFFFFFFu) nz++;
            }
        } else {
            memset(d, 0, (size_t)w * 4);
        }
    }

    frame_dump job = {path, out, s, w, h, bpp, nz};
    if (!frame) return save_dump(&job) ? nz : UINT32_MAX;

    /* Timestamp replay events at capture, but publish completion only after
     * fclose. The worker owns a copy of every byte it needs. Keep at most
     * one outstanding bitmap, falling back to inline I/O under pressure. */
    fprintf(stderr, "[snapshot] frame=%u\n", frame);
    if (!getenv("FOCOM_SYNC_FRAME_DUMPS") &&
        InterlockedCompareExchange(&dump_busy, 1, 0) == 0) {
        size_t length = strlen(path) + 1;
        frame_dump* copy = malloc(sizeof *copy + length);
        if (copy) {
            *copy = job;
            copy->path = memcpy(copy + 1, path, length);
            if (QueueUserWorkItem(save_frame_worker, copy, WT_EXECUTEDEFAULT)) return nz;
            free(copy);
        }
        InterlockedExchange(&dump_busy, 0);
    }
    /* Only the private pixel copy and the presenter's stack path are
     * needed here. A slow disk must not stall the iMUSE timer. */
    int release = mach_depth() == 1;
    if (release) mach_leave();
    int saved = save_dump(&job);
    if (release) mach_enter();
    return saved ? nz : UINT32_MAX;
}

static void sf_Flip(void) {
    uint32_t s = ARG(0);
    uint32_t b = O_BACK(s);
    /* Present what the game drew, then swap the buffers so the next frame
     * renders into the one just shown. */
    present_surface(b ? b : s);
    if (b) {
        uint32_t bits = O_BITS(s);
        O_BITS(s) = O_BITS(b);
        O_BITS(b) = bits;
    }
    RET(DD_OK); STDRET(3);
}

/*
 * Blt's mirror, which is how a BMP gets turned the right way up.
 *
 * The SDK mirror flags are DDBLTFX_MIRRORUPDOWN (0x4) and
 * DDBLTFX_MIRRORLEFTRIGHT (0x2), in DDBLTFX.dwDDFX at offset 4.
 *
 * ponytail: mirror only, no stretch, no ROP, no colour key. Blt's other
 * thirty flags have not been observed; the sizes always match.
 */
typedef struct { int64_t first, end; } blit_span_t;

static blit_span_t blit_span(int64_t dst, uint32_t dst_size, int64_t src,
                            uint32_t src_size, int64_t size, int flip) {
    int64_t src_first = flip ? src + size - src_size : -src;
    int64_t src_end = flip ? src + size : src_size - src;
    int64_t dst_end = dst_size - dst;
    int64_t first = -dst > src_first ? -dst : src_first;
    int64_t end = dst_end < src_end ? dst_end : src_end;
    return (blit_span_t){first > 0 ? first : 0, end < size ? end : size};
}

static HRESULT blit_fx(uint32_t dst, int64_t dx, int64_t dy, uint32_t src,
                       int64_t sx, int64_t sy, int64_t w, int64_t h, int flip_v, int flip_h) {
    if (!dst || !src || !O_BITS(dst) || !O_BITS(src)) return DD_OK;
    if (O_BPP(dst) != O_BPP(src)) return DD_OK;
    uint32_t bpp = O_BPP(dst) / 8;
    blit_span_t cols = blit_span(dx, O_W(dst), sx, O_W(src), w, flip_h);
    blit_span_t rows = blit_span(dy, O_H(dst), sy, O_H(src), h, flip_v);
    if (cols.first >= cols.end || rows.first >= rows.end) return DD_OK;
    invalidate_gl_surface(src);
    invalidate_gl_surface(dst);

    uint32_t src_x = (uint32_t)(sx + (flip_h ? w - cols.end : cols.first));
    uint32_t dst_x = (uint32_t)(dx + cols.first);
    size_t width = (size_t)(cols.end - cols.first);
    size_t height = (size_t)(rows.end - rows.first), row_bytes = width * bpp;
    int same_data = O_BITS(src) == O_BITS(dst);
    const uint8_t* source = (const uint8_t*)(uintptr_t)ADDR(O_BITS(src));
    uint8_t* target = (uint8_t*)(uintptr_t)ADDR(O_BITS(dst));
    size_t src_pitch = O_PITCH(src), dst_pitch = O_PITCH(dst);
    size_t src_y = (size_t)(sy + (flip_v ? h - rows.end : rows.first));
    size_t dst_y = (size_t)(dy + rows.first);
    source += src_y * src_pitch + (size_t)src_x * bpp;
    target += dst_y * dst_pitch + (size_t)dst_x * bpp;

    /* A mirrored copy can overwrite rows or pixels it still needs. */
    uint8_t* snapshot = NULL;
    if (same_data && (flip_h || flip_v)) {
        snapshot = malloc(row_bytes * height);
        if (!snapshot) return DDERR_OUTOFMEMORY;
        for (size_t row = 0; row < height; row++)
            memcpy(snapshot + row * row_bytes, source + row * src_pitch, row_bytes);
        source = snapshot;
        src_pitch = row_bytes;
    }
    int reverse_rows = same_data && !snapshot && dst_y > src_y;
    for (size_t row = 0; row < height; row++) {
        size_t y = reverse_rows ? height - 1 - row : row;
        uint8_t* d = target + y * dst_pitch;
        const uint8_t* s = source + (flip_v ? height - 1 - y : y) * src_pitch;
        if (!flip_h) {
            memmove(d, s, row_bytes);
        } else {
            for (size_t x = 0; x < width; x++)
                memcpy(d + x * bpp, s + (width - 1 - x) * bpp, bpp);
        }
    }
    free(snapshot);
    return DD_OK;
}

static HRESULT blit(uint32_t dst, int64_t dx, int64_t dy, uint32_t src,
                    int64_t sx, int64_t sy, int64_t w, int64_t h) {
    return blit_fx(dst, dx, dy, src, sx, sy, w, h, 0, 0);
}

static void sf_Blt(void) {
    uint32_t dst = ARG(0), dr = ARG(1), src = ARG(2), sr = ARG(3);
    int64_t dx = 0, dy = 0, sx = 0, sy = 0;
    int64_t w = O_W(dst), h = O_H(dst);
    if (dr) { dx = (int)MEM32(dr); dy = (int)MEM32(dr + 4);
              w = (int)MEM32(dr + 8) - dx; h = (int)MEM32(dr + 12) - dy; }
    if (sr) { sx = (int)MEM32(sr); sy = (int)MEM32(sr + 4);
              int64_t sw = (int)MEM32(sr + 8) - sx, sh = (int)MEM32(sr + 12) - sy;
              if (sw < w) w = sw;
              if (sh < h) h = sh; }
    uint32_t flags = ARG(4), fx = ARG(5);
    uint32_t ddfx = ((flags & DDBLT_DDFX) && fx)
                  ? MEM32(fx + offsetof(DDBLTFX, dwDDFX)) : 0;
    int flip_v = (ddfx & DDBLTFX_MIRRORUPDOWN) != 0;
    int flip_h = (ddfx & DDBLTFX_MIRRORLEFTRIGHT) != 0;
    { static unsigned n;
      if ((flip_v || flip_h) && n++ < 6)
          fprintf(stderr, "[dd] Blt mirror%s%s %lldx%lld -> 0x%08X\n",
                  flip_v ? " updown" : "", flip_h ? " leftright" : "",
                  (long long)w, (long long)h, dst); }
    HRESULT hr = blit_fx(dst, dx, dy, src, sx, sy, w, h, flip_v, flip_h);
    if (SUCCEEDED(hr) && dst == g_primary) present_surface(dst);
    RET(hr); STDRET(6);
}

static void sf_BltFast(void) {
    uint32_t dst = ARG(0);
    int dx = (int)ARG(1), dy = (int)ARG(2);
    uint32_t src = ARG(3), sr = ARG(4);
    int64_t sx = 0, sy = 0, w = src ? O_W(src) : 0, h = src ? O_H(src) : 0;
    if (sr) { sx = (int)MEM32(sr); sy = (int)MEM32(sr + 4);
              w = (int)MEM32(sr + 8) - sx; h = (int)MEM32(sr + 12) - sy; }
    HRESULT hr = blit(dst, dx, dy, src, sx, sy, w, h);
    if (SUCCEEDED(hr) && dst == g_primary) present_surface(dst);
    RET(hr); STDRET(6);
}

static void sf_GetSurfaceDesc(void) {
    uint32_t s = ARG(0), d = ARG(1);
    HRESULT hr = surface_description(s, d, O_BITS(s));
    if (SUCCEEDED(hr)) invalidate_gl_surface(s);
    RET(hr); STDRET(2);
}

static void sf_GetPixelFormat(void) {
    uint32_t s = ARG(0), p = ARG(1);
    if (p) surface_pixel_format(s, p);
    RET(DD_OK); STDRET(2);
}

/*
 * DDDEVICEIDENTIFIER2 -- 1068 bytes: two 512-byte strings, an 8-byte driver
 * version, vendor/device/subsys/revision, a GUID and dwWHQLLevel.
 *
 * This used to be an "return DD_OK and write nothing" stub, and the game read
 * the uninitialised buffer back and logged it:
 *
 *     [dbg] Driver: ''   Description: ''   VendorId: 00000030
 *     [dbg] WHQLLevel: 117abb00
 *
 * A 1999 title reads this to decide which card-specific workarounds to switch
 * on, so leaving it as stack garbage is a coin flip on every one of them. An
 * unknown vendor with a WHQL-signed driver is the combination that matches no
 * blacklist entry.
 */
static void dd_GetDeviceIdentifier(void) {
    uint32_t out = ARG(1);
    if (!out) { RET(DDERR_INVALIDPARAMS); STDRET(3); return; }
    uint8_t* p = (uint8_t*)(uintptr_t)ADDR(out);
    memset(p, 0, 1068);
    strcpy((char*)p, "ddraw.dll");
    strcpy((char*)p + 512, "Direct3D HAL");
    MEM32(out + 1024) = 0;            /* liDriverVersion low  */
    MEM32(out + 1028) = 4 << 16;      /* high: 4.x            */
    MEM32(out + 1064) = 1;            /* dwWHQLLevel: signed  */
    RET(DD_OK); STDRET(3);
}

static void sf_GetCaps(void) {
    if (ARG(1)) MEM32(ARG(1)) = O_CAPS(ARG(0));
    RET(DD_OK); STDRET(2);
}

/*
 * GetDDInterface(LPVOID*) -- hand back the IDirectDraw that owns the surface.
 *
 * It was sf_ok2, which returns DD_OK and leaves the out pointer holding
 * whatever the caller had there. RE3D (sub_00773DF0) calls straight through
 * the result to get at the device, so a stub here is a fault one call later
 * with nothing to connect it to.
 */
static void sf_GetDDInterface(void) {
    uint32_t dd = O_OWNER(ARG(0));
    if (ARG(1)) MEM32(ARG(1)) = dd;
    if (dd) O_REF(dd)++;
    RET(dd ? DD_OK : DDERR_UNSUPPORTED); STDRET(2);
}

/*
 * GetAttachedSurface(LPDDSCAPS2, LPDIRECTDRAWSURFACE7*) -- and it has to be
 * able to say no.
 *
 * This returned the surface itself when it had nothing attached, on the theory
 * that a non-NULL answer was the safer one. It is the opposite: the DX7
 * texture manager walks a mipmap chain with
 *
 *     while (surf) { Lock(surf); record the format; surf = next mip level; }
 *
 * and the terminator is GetAttachedSurface refusing. Handing back the same
 * surface every time made that loop run forever -- 280,000 iterations, each
 * appending to two vectors, until the whole gigabyte of target heap was gone
 * and the failure surfaced as a null-pointer memset inside msvcrt.
 *
 * So: match the caps that were asked for, and DDERR_NOTFOUND when nothing
 * does. A flipping primary has a back buffer; a render target has whatever
 * AddAttachedSurface gave it (the Z buffer); nothing here has mipmaps.
 */
static void sf_GetAttachedSurface(void) {
    uint32_t s = ARG(0), pcaps = ARG(1), out = ARG(2);
    if (!out) { RET(DDERR_INVALIDPARAMS); STDRET(3); return; }
    uint32_t want = pcaps ? MEM32(pcaps) : 0;      /* DDSCAPS2.dwCaps */
    uint32_t r = 0;

    if ((want & DDSCAPS_BACKBUFFER) && O_BACK(s)) r = O_BACK(s);
    else if (O_ATTACH(s) && (!want || (want & O_CAPS(O_ATTACH(s)))))
        r = O_ATTACH(s);
    else if (!want && O_BACK(s)) r = O_BACK(s);

    MEM32(out) = r;
    if (!r) { RET(DDERR_NOTFOUND); STDRET(3); return; }
    O_REF(r)++;
    RET(DD_OK); STDRET(3);
}

/* AddAttachedSurface(surf): one slot is enough -- the game attaches a Z buffer
 * to its render target and nothing else. */
static void sf_AddAttachedSurface(void) {
    uint32_t surface = ARG(0), attachment = ARG(1);
    if (!attachment || attachment == surface) { RET(DDERR_INVALIDPARAMS); STDRET(2); return; }
    invalidate_gl_surface(surface);
    surface_bind(&O_ATTACH(surface), attachment);
    RET(DD_OK); STDRET(2);
}

static void sf_DeleteAttachedSurface(void) {
    if (!ARG(2) || ARG(2) == O_ATTACH(ARG(0))) {
        invalidate_gl_surface(ARG(0));
        surface_bind(&O_ATTACH(ARG(0)), 0);
    }
    RET(DD_OK); STDRET(3);
}

static void sf_IsLost(void)    { RET(DD_OK); STDRET(1); }
static void sf_Restore(void)   { RET(DD_OK); STDRET(1); }
static void sf_ok1(void)       { RET(DD_OK); STDRET(1); }
static void sf_ok2(void)       { RET(DD_OK); STDRET(2); }
static void sf_ok3(void)       { RET(DD_OK); STDRET(3); }
static void sf_ok4(void)       { RET(DD_OK); STDRET(4); }
static void sf_ok5(void)       { RET(DD_OK); STDRET(5); }
static void sf_ok6(void)       { RET(DD_OK); STDRET(6); }

static void sf_GetDC(void) {
    /* No GDI on a target-memory surface. Refusing is correct and the game has
     * a non-GDI path; handing back a bogus HDC would fault inside GDI32. */
    if (ARG(1)) MEM32(ARG(1)) = 0;
    RET(DDERR_UNSUPPORTED); STDRET(2);
}

/* ------------------------------------------------------------- vtables */

typedef struct { import_fn_t fn; const char* nm; } vtent_t;

static uint32_t build_vtable(const vtent_t* m, unsigned n) {
    uint32_t v = crt_alloc(n * 4 + 4);
    for (unsigned i = 0; i < n; i++)
        MEM32(v + i * 4) = method(m[i].fn, m[i].nm);
    return v;
}

void ddraw_init(void) {
    g_trace = getenv("FOCOM_TRACE_DD") != NULL;
    g_capture_spatial_view = getenv("FOCOM_LOG_FPS") != NULL || getenv("FOCOM_TRACE_SPATIAL_SOUND") != NULL ||
                             getenv("FOCOM_CAMERA_SOUND_LISTENER") != NULL;
    const char* capture_frame = getenv("FOCOM_GL_CAPTURE_FRAME");
    if (capture_frame) g_gl_capture_frame = (unsigned)strtoul(capture_frame, NULL, 10);
    const char* capture_count = getenv("FOCOM_GL_CAPTURE_COUNT");
    if (capture_count) {
        unsigned long parsed = strtoul(capture_count, NULL, 10);
        if (parsed >= 1 && parsed <= 60) g_gl_capture_count = (unsigned)parsed;
    }
    const char* present_from = getenv("FOCOM_GL_PRESENT_FROM");
    const char* capture_scale = getenv("FOCOM_GL_CAPTURE_SCALE");
    if (capture_scale) {
        unsigned long parsed = strtoul(capture_scale, NULL, 10);
        if (parsed >= 1 && parsed <= 6) g_gl_capture_scale = (unsigned)parsed;
    }
    const char* window_scale = getenv("FOCOM_GL_WINDOW_SCALE");
    if (window_scale) {
        unsigned long parsed = strtoul(window_scale, NULL, 10);
        if (parsed >= 1 && parsed <= 6) g_gl_window_scale = (unsigned)parsed;
    }
    if (present_from) g_gl_present_from = (unsigned)strtoul(present_from, NULL, 10);
    backend = focom_opengl_backend();
    g_trace_frames = getenv("FOCOM_FRAME_TIMES") != NULL;
    g_log_fps = getenv("FOCOM_LOG_FPS") != NULL;
    audio_profiling = g_log_fps;
    profile_views = getenv("FOCOM_CAMERA_TEST") != NULL;
    if (g_trace_frames || g_log_fps) QueryPerformanceFrequency(&g_frame_frequency);
    g_trace_menu_uv = getenv("FOCOM_TRACE_MENU_UV") != NULL;

    /* IDirectDraw, in declaration order. Getting the order wrong calls the
     * wrong method with the wrong argument count, so the order IS the contract
     * and it is the one from ddraw.h. */
    static const vtent_t dd[] = {
        {m_QueryInterface,        "IDirectDraw::QueryInterface"},
        {m_AddRef,                "IDirectDraw::AddRef"},
        {m_Release,               "IDirectDraw::Release"},
        {dd_Compact,              "IDirectDraw::Compact"},
        {dd_CreateClipper,        "IDirectDraw::CreateClipper"},
        {dd_CreatePalette,        "IDirectDraw::CreatePalette"},
        {dd_CreateSurface,        "IDirectDraw::CreateSurface"},
        {dd_DuplicateSurface,     "IDirectDraw::DuplicateSurface"},
        {dd_EnumDisplayModes,     "IDirectDraw::EnumDisplayModes"},
        {dd_EnumSurfaces,         "IDirectDraw::EnumSurfaces"},
        {dd_FlipToGDISurface,     "IDirectDraw::FlipToGDISurface"},
        {dd_GetCaps,              "IDirectDraw::GetCaps"},
        {dd_GetDisplayMode,       "IDirectDraw::GetDisplayMode"},
        {dd_GetFourCC,            "IDirectDraw::GetFourCCCodes"},
        {dd_GetGDISurface,        "IDirectDraw::GetGDISurface"},
        {dd_GetMonitorFrequency,  "IDirectDraw::GetMonitorFrequency"},
        {dd_GetScanLine,          "IDirectDraw::GetScanLine"},
        {dd_GetVBStatus,          "IDirectDraw::GetVerticalBlankStatus"},
        {dd_Initialize,           "IDirectDraw::Initialize"},
        {dd_RestoreDisplayMode,   "IDirectDraw::RestoreDisplayMode"},
        {dd_SetCooperativeLevel,  "IDirectDraw::SetCooperativeLevel"},
        {dd_SetDisplayMode,       "IDirectDraw::SetDisplayMode"},
        {dd_WaitForVB,            "IDirectDraw::WaitForVerticalBlank"},
        /* v2 and later append; padded so one object serves every version. */
        {dd_GetAvailableVidMem,   "IDirectDraw2::GetAvailableVidMem"},
        {sf_ok3,                  "IDirectDraw4::GetSurfaceFromDC"},
        {sf_ok1,                  "IDirectDraw4::RestoreAllSurfaces"},
        {sf_ok1,                  "IDirectDraw4::TestCooperativeLevel"},
        {dd_GetDeviceIdentifier,  "IDirectDraw4::GetDeviceIdentifier"},
        {sf_ok4,                  "IDirectDraw7::StartModeTest"},
        {sf_ok3,                  "IDirectDraw7::EvaluateMode"},
    };
    static const vtent_t sf[] = {
        {m_QueryInterface,        "Surface::QueryInterface"},
        {m_AddRef,                "Surface::AddRef"},
        {sf_Release,              "Surface::Release"},
        {sf_AddAttachedSurface,   "Surface::AddAttachedSurface"},
        {sf_ok2,                  "Surface::AddOverlayDirtyRect"},
        {sf_Blt,                  "Surface::Blt"},
        {sf_ok4,                  "Surface::BltBatch"},
        {sf_BltFast,              "Surface::BltFast"},
        {sf_DeleteAttachedSurface,"Surface::DeleteAttachedSurface"},
        {sf_ok3,                  "Surface::EnumAttachedSurfaces"},
        {sf_ok4,                  "Surface::EnumOverlayZOrders"},
        {sf_Flip,                 "Surface::Flip"},
        {sf_GetAttachedSurface,   "Surface::GetAttachedSurface"},
        {sf_ok2,                  "Surface::GetBltStatus"},
        {sf_GetCaps,              "Surface::GetCaps"},
        {sf_ok2,                  "Surface::GetClipper"},
        {sf_ok3,                  "Surface::GetColorKey"},
        {sf_GetDC,                "Surface::GetDC"},
        {sf_ok2,                  "Surface::GetFlipStatus"},
        {sf_ok3,                  "Surface::GetOverlayPosition"},
        {sf_ok2,                  "Surface::GetPalette"},
        {sf_GetPixelFormat,       "Surface::GetPixelFormat"},
        {sf_GetSurfaceDesc,       "Surface::GetSurfaceDesc"},
        {sf_ok3,                  "Surface::Initialize"},
        {sf_IsLost,               "Surface::IsLost"},
        {sf_Lock,                 "Surface::Lock"},
        {sf_ok2,                  "Surface::ReleaseDC"},
        {sf_Restore,              "Surface::Restore"},
        {sf_ok2,                  "Surface::SetClipper"},
        {sf_ok3,                  "Surface::SetColorKey"},
        {sf_ok3,                  "Surface::SetOverlayPosition"},
        {sf_ok2,                  "Surface::SetPalette"},
        {sf_ok2,                  "Surface::Unlock"},     /* replaced below */
        {sf_ok6,                  "Surface::UpdateOverlay"},
        {sf_ok2,                  "Surface::UpdateOverlayDisplay"},
        {sf_ok3,                  "Surface::UpdateOverlayZOrder"},
        /* v2..v7 append these; stubs, but present so a v7 pointer is callable. */
        {sf_GetDDInterface,       "Surface2::GetDDInterface"},
        {sf_ok1,                  "Surface2::PageLock"},
        {sf_ok1,                  "Surface2::PageUnlock"},
        {sf_ok3,                  "Surface3::SetSurfaceDesc"},
        {sf_ok5,                  "Surface4::SetPrivateData"},
        {sf_ok4,                  "Surface4::GetPrivateData"},
        {sf_ok2,                  "Surface4::FreePrivateData"},
        {sf_ok2,                  "Surface4::GetUniquenessValue"},
        {sf_ok1,                  "Surface4::ChangeUniquenessValue"},
        {sf_ok2,                  "Surface7::SetPriority"},
        {sf_ok2,                  "Surface7::GetPriority"},
        {sf_ok2,                  "Surface7::SetLOD"},
        {sf_ok2,                  "Surface7::GetLOD"},
    };

    g_vtbl_dd = build_vtable(dd, sizeof(dd) / sizeof(dd[0]));
    g_vtbl_surf = build_vtable(sf, sizeof(sf) / sizeof(sf[0]));
    /* Unlock is slot 32 and needs the real body; the table above keeps the
     * ordering readable. */
    MEM32(g_vtbl_surf + 32 * 4) = method(sf_Unlock, "Surface::Unlock");

    printf("  DirectDraw: %u methods, IDirectDraw vtbl 0x%08X, "
           "surface vtbl 0x%08X\n", g_method_n, g_vtbl_dd, g_vtbl_surf);
}


/* ------------------------------------------------------- DirectInput

 * Same mechanism, and deliberately a device that reports "nothing pressed"
 * rather than no device at all: the game creates keyboard and mouse up front
 * and treats failure as fatal, so refusing here stops startup exactly the way
 * a missing DirectDrawCreate did.
 */
#define DI_OK 0

static uint32_t g_vtbl_di, g_vtbl_didev;

static void di_CreateDevice(void) {
    uint32_t o = obj_new(g_vtbl_didev, KIND_DD);
    if (ARG(2)) MEM32(ARG(2)) = o;
    if (g_trace) fprintf(stderr, "[di] CreateDevice -> 0x%08X\n", o);
    RET(DI_OK); STDRET(4);
}
static void di_EnumDevices(void)      { RET(DI_OK); STDRET(5); }
static void di_GetDeviceStatus(void)  { RET(DI_OK); STDRET(2); }
static void di_RunControlPanel(void)  { RET(DI_OK); STDRET(3); }
static void di_Initialize(void)       { RET(DI_OK); STDRET(3); }

static void dev_GetProperty(void) {
    uint32_t property = ARG(1), p = ARG(2);
    /* sub_00678D80 asks for DIPROP_GRANULARITY of DIMOFS_Z by offset. */
    uint32_t status = E_NOTIMPL;
    if (property == 3) {
        if (!p || MEM32(p) != 20 || MEM32(p + 4) != 16) {
            status = E_INVALIDARG;
        } else if (MEM32(p + 8) == 8 && MEM32(p + 12) == 1) {
            MEM32(p + 16) = FOCOM_WHEEL_STEP;
            status = DI_OK;
            fprintf(stderr, "[di] Mouse wheel granularity %u\n", (unsigned)MEM32(p + 16));
        }
    }
    RET(status); STDRET(3);
}

static void dev_GetCapabilities(void) {
    /* DIDEVCAPS: dwSize, dwFlags, dwDevType, then axis/button/POV counts. */
    uint32_t c = ARG(1);
    if (c) {
        MEM32(c + 0x00) = 0x44;
        MEM32(c + 0x04) = 0x00000001u;   /* DIDC_ATTACHED */
        MEM32(c + 0x08) = 0x00000012u;   /* keyboard */
        MEM32(c + 0x0C) = 0;             /* axes */
        MEM32(c + 0x10) = 256;           /* buttons */
        MEM32(c + 0x14) = 0;             /* POVs */
    }
    RET(DI_OK); STDRET(2);
}

/*
 * The mouse, as a device rather than as a message.
 *
 * The game's own window procedure (sub_00665D10 -> sub_00665500) dispatches
 * messages 7..0x100, 0x101, and 0x102..0x112 and sends everything else to
 * DefWindowProc. WM_MOUSEMOVE is 0x200 and WM_LBUTTONDOWN is 0x201, so they
 * are in none of those ranges: posting real mouse messages reaches the
 * procedure and the procedure throws them away. The mouse is DirectInput
 * only, and this is the device.
 *
 * sub_006794F0 is the poller, and its shape dictates the model here. It calls
 * GetDeviceState(0x10, ...) in a LOOP, accumulating lX/lY/lZ, and only stops
 * when a read comes back with all three deltas zero and the button bytes
 * unchanged from the first read. So a device that keeps returning the same
 * non-zero delta is drained dozens of times in one frame.
 *
 * Which means the honest model is a real one: a delta is pending until it is
 * read ONCE, and the buttons are a state that persists until changed. Then a
 * queued move is consumed in a single frame and the next read exits the loop,
 * exactly as hardware would.
 *
 * Only the wheel delta is divided by [device+0x2C] at 0x00679644.
 * --dimouse takes device units and not pixels, and
 * --uimap is how the result is read back: the cursor is a 51x51 quad and its
 * rectangle in the map says where the game thinks it is.
 */
static SRWLOCK g_mouse_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE g_script_mouse_polled = CONDITION_VARIABLE_INIT;
int ddraw_audio_view_position(float position[3]);
static float g_camera_projection_y;
static int g_script_view_pending;
static int     g_mouse_trace;           /* FOCOM_TRACE_MOUSE */
static long    g_mouse_dx, g_mouse_dy, g_mouse_dz;
static unsigned g_mouse_buttons;
static focom_mouse_queue g_native_mouse;
static int     g_script_mouse_pending;

/* Called with g_mouse_lock held after publishing a replay update. */
static int wait_for_script_mouse_poll(DWORD timeout_ms) {
    ULONGLONG deadline = GetTickCount64() + timeout_ms;
    g_script_mouse_pending = 1;
    while (g_script_mouse_pending) {
        ULONGLONG now = GetTickCount64();
        if (now >= deadline ||
            !SleepConditionVariableSRW(&g_script_mouse_polled, &g_mouse_lock,
                                       (DWORD)(deadline - now), 0))
            break;
    }
    int sampled = !g_script_mouse_pending;
    g_script_mouse_pending = 0;
    return sampled;
}

int ddraw_wait_mouse_delta(long dx, long dy, long dz, DWORD timeout_ms) {
    AcquireSRWLockExclusive(&g_mouse_lock);
    g_mouse_dx = dx;
    g_mouse_dy = dy;
    g_mouse_dz = dz;
    g_script_view_pending = !dx && !dy && !dz;
    int sampled = wait_for_script_mouse_poll(timeout_ms);
    g_script_view_pending = 0;
    if (!sampled) g_mouse_dx = g_mouse_dy = g_mouse_dz = 0;
    ReleaseSRWLockExclusive(&g_mouse_lock);
    return sampled;
}

int ddraw_wait_mouse_press(long dx, long dy, unsigned buttons, DWORD timeout_ms) {
    AcquireSRWLockExclusive(&g_mouse_lock);
    g_mouse_dx = dx;
    g_mouse_dy = dy;
    g_mouse_buttons = buttons;
    int sampled = wait_for_script_mouse_poll(timeout_ms);
    if (!sampled) {
        g_mouse_dx = g_mouse_dy = 0;
        g_mouse_buttons = 0;
    }
    ReleaseSRWLockExclusive(&g_mouse_lock);
    return sampled;
}

int ddraw_wait_mouse_buttons(unsigned buttons, DWORD timeout_ms) {
    return ddraw_wait_mouse_press(0, 0, buttons, timeout_ms);
}

void ddraw_mouse_client(long x, long y, long wheel, unsigned buttons) {
    AcquireSRWLockExclusive(&g_mouse_lock);
    focom_mouse_push(&g_native_mouse, x, y, wheel, buttons);
    ReleaseSRWLockExclusive(&g_mouse_lock);
}

void ddraw_mouse_client_release(void) {
    AcquireSRWLockExclusive(&g_mouse_lock);
    g_mouse_dx = g_mouse_dy = g_mouse_dz = 0;
    g_mouse_buttons = 0;
    focom_mouse_cancel(&g_native_mouse);
    ReleaseSRWLockExclusive(&g_mouse_lock);
}

/*
 * And the keyboard, which shares this entry point.
 *
 * DIMOUSESTATE is 16 bytes and DIMOUSESTATE2 is 24; a DirectInput keyboard
 * buffer is 256. The mouse fill used to run for any size >= 16, so a
 * keyboard read got the mouse deltas written over the state of keys 0x00 to
 * 0x0C -- which is DIK_ESCAPE, the digits and BACKSPACE held down whenever
 * the pointer moved. Size is the discriminator.
 *
 * Key state is by DirectInput scan code, which is what MapVirtualKey gives
 * for a virtual key, so --key can drive both paths from one argument.
 */
static uint8_t g_dikeys[256];

void ddraw_key(unsigned scancode, int down) {
    if (scancode < 256) g_dikeys[scancode] = down ? 0x80 : 0;
}

static void dev_GetDeviceState(void) {
    uint32_t n = ARG(1), p = ARG(2);
    /* Once per size: 16 or 24 is a mouse, 256 a keyboard, and whether the
     * game ever asks for a keyboard at all decides whether typing has to go
     * through this or through the window procedure. */
    { static uint32_t seen[8]; static unsigned ns; int fresh = 1;
      for (unsigned k = 0; k < ns; k++) if (seen[k] == n) fresh = 0;
      if (fresh && ns < 8) {
          seen[ns++] = n;
          fprintf(stderr, "[di] GetDeviceState size %u\n", n);
      } }
    if (p && n && n < 0x10000)
        memset((void*)(uintptr_t)ADDR(p), 0, n);
    if (p && (n == 16 || n == 24)) {
        static unsigned last_traced_buttons;
        int trace_sample = 0;
        AcquireSRWLockExclusive(&g_mouse_lock);
        int replay = g_script_mouse_pending && !g_native_mouse.confirming;
        focom_mouse_point scripted = {g_mouse_dx, g_mouse_dy, g_mouse_dz, g_mouse_buttons, 0};
        focom_mouse_point point = focom_mouse_poll(&g_native_mouse, replay ? &scripted : NULL);
        long dx = point.x, dy = point.y, dz = point.wheel;
        unsigned buttons = point.buttons;
        MEM32(p + 0) = (uint32_t)dx;
        MEM32(p + 4) = (uint32_t)dy;
        MEM32(p + 8) = (uint32_t)dz;
        for (unsigned button = 0; button < 4; ++button)
            MEM8(p + 12 + button) = (buttons & (1u << button)) ? 0x80 : 0;
        int sample_view = g_script_view_pending && replay;
        if (replay) {
            g_native_mouse.buttons = buttons;
            g_mouse_dx = g_mouse_dy = g_mouse_dz = 0;
            g_script_mouse_pending = 0;
            WakeConditionVariable(&g_script_mouse_polled);
        }
        if (g_mouse_trace) {
            trace_sample = dx || dy || dz || buttons != last_traced_buttons;
            last_traced_buttons = buttons;
        }
        ReleaseSRWLockExclusive(&g_mouse_lock);
        if (g_mouse_trace && (dz || sample_view)) {
            float camera[3];
            if (ddraw_audio_view_position(camera))
                fprintf(stderr, "[zoom-view] delta=%ld camera=%.3f %.3f %.3f projection=%.6f\n",
                        dz, camera[0], camera[1], camera[2], g_camera_projection_y);
        }
        if (trace_sample)
            fprintf(stderr, "[mouse-sample] t%lu from=0x%08X dx=%ld dy=%ld wheel=%ld"
                            " buttons=0x%X left=0x%02X\n",
                    GetCurrentThreadId(), g_cur_func, dx, dy, dz, buttons,
                    (buttons & 1u) ? 0x80u : 0u);
    } else if (p && n == 256) {
        memcpy((void*)(uintptr_t)ADDR(p), g_dikeys, sizeof g_dikeys);
    }
    RET(DI_OK); STDRET(3);
}

static void dev_GetDeviceData(void) {
    /* Buffered mode: report zero events by writing 0 back through pdwInOut. */
    { static unsigned c; if (++c % 500 == 1)
        fprintf(stderr, "[di] GetDeviceData #%u\n", c); }
    if (ARG(3)) MEM32(ARG(3)) = 0;
    RET(DI_OK); STDRET(5);
}

static void dev_ok1(void) { RET(DI_OK); STDRET(1); }
static void dev_ok2(void) { RET(DI_OK); STDRET(2); }
static void dev_ok3(void) { RET(DI_OK); STDRET(3); }
static void dev_ok4(void) { RET(DI_OK); STDRET(4); }
static void dev_ok5(void) { RET(DI_OK); STDRET(5); }

static void dinput_init(void);

/*
 * DirectInputCreateA(hinst, version, ppDI, punkOuter).
 *
 * dinput_init() had no caller at all: the vtables were built by a function
 * nobody ran, so this handed back an object whose vptr was 0 and
 * GamePPGlobalSysMouseManager faulted calling CreateDevice through it. The
 * version probe only ever asked GetProcAddress for the address and never
 * called it, so nothing had exercised the path.
 */
static void dinput_DirectInputCreateA(void) {
    if (!g_vtbl_di) {
        g_mouse_trace = getenv("FOCOM_TRACE_MOUSE") != NULL;
        dinput_init();
    }
    uint32_t o = obj_new(g_vtbl_di, KIND_DD);
    if (ARG(2)) MEM32(ARG(2)) = o;
    fprintf(stderr, "[di] DirectInputCreateA -> 0x%08X\n", o);
    RET(o ? DI_OK : DDERR_UNSUPPORTED); STDRET(4);
}

static void dinput_init(void) {
    static const vtent_t di[] = {
        {m_QueryInterface,   "IDirectInput::QueryInterface"},
        {m_AddRef,           "IDirectInput::AddRef"},
        {m_Release,          "IDirectInput::Release"},
        {di_CreateDevice,    "IDirectInput::CreateDevice"},
        {di_EnumDevices,     "IDirectInput::EnumDevices"},
        {di_GetDeviceStatus, "IDirectInput::GetDeviceStatus"},
        {di_RunControlPanel, "IDirectInput::RunControlPanel"},
        {di_Initialize,      "IDirectInput::Initialize"},
    };
    static const vtent_t dev[] = {
        {m_QueryInterface,      "Device::QueryInterface"},
        {m_AddRef,              "Device::AddRef"},
        {m_Release,             "Device::Release"},
        {dev_GetCapabilities,   "Device::GetCapabilities"},
        {dev_ok4,               "Device::EnumObjects"},
        {dev_GetProperty,       "Device::GetProperty"},
        {dev_ok3,               "Device::SetProperty"},
        {dev_ok1,               "Device::Acquire"},
        {dev_ok1,               "Device::Unacquire"},
        {dev_GetDeviceState,    "Device::GetDeviceState"},
        {dev_GetDeviceData,     "Device::GetDeviceData"},
        {dev_ok2,               "Device::SetDataFormat"},
        {dev_ok2,               "Device::SetEventNotification"},
        {dev_ok3,               "Device::SetCooperativeLevel"},
        {dev_ok4,               "Device::GetObjectInfo"},
        {dev_ok2,               "Device::GetDeviceInfo"},
        {dev_ok3,               "Device::RunControlPanel"},
        {dev_ok4,               "Device::Initialize"},
    };
    g_vtbl_di = build_vtable(di, sizeof(di) / sizeof(di[0]));
    g_vtbl_didev = build_vtable(dev, sizeof(dev) / sizeof(dev[0]));
}

/* ------------------------------------------------- DirectDrawCreate */

/* The entry point GetProcAddress hands out. */
static void ddraw_DirectDrawCreate(void) {
    uint32_t ppdd = ARG(1);
    uint32_t o = obj_new(g_vtbl_dd, KIND_DD);
    if (ppdd) MEM32(ppdd) = o;
    fprintf(stderr, "[dd] DirectDrawCreate -> 0x%08X\n", o);
    RET(o ? DD_OK : DDERR_UNSUPPORTED); STDRET(3);
}

/*
 * DirectDrawCreateEx is the DirectX 7 marker. The version probe finds the
 * DirectX 6 features, then looks for this export to decide whether 7 is
 * present -- so without it the answer comes back 0x600 and a game built
 * against 7 stops.
 *
 * It takes the IID as a third argument and returns that interface directly,
 * rather than requiring a QueryInterface afterwards.
 */
static void ddraw_DirectDrawCreateEx(void) {
    uint32_t ppdd = ARG(1);
    uint32_t o = obj_new(g_vtbl_dd, KIND_DD);
    if (ppdd) MEM32(ppdd) = o;
    fprintf(stderr, "[dd] DirectDrawCreateEx -> 0x%08X\n", o);
    RET(o ? DD_OK : DDERR_UNSUPPORTED); STDRET(4);
}

/*
 * Enumeration has to CALL BACK into lifted code, and a stub that returns
 * DD_OK without doing so leaves the game with an empty device list -- which it
 * then indexes, reading 0x910E06F8 out of uninitialised stack.
 *
 * The A and Ex forms are NOT interchangeable, and sharing one shim between them
 * was a purge bug: DirectDrawEnumerateA takes 2 arguments and its callback 4,
 * while DirectDrawEnumerateExA takes 3 and its callback 5 (the extra one is an
 * HMONITOR). One device is reported -- the primary display -- because that is
 * the one the software renderer draws to.
 */
static void enum_callback(uint32_t cb, uint32_t ctx, int ex) {
    recomp_func_t f = recomp_lookup(cb);
    if (!f) {
        /* A callback inside the image that the catalog missed: it will show up
         * as an unresolved dispatch rather than silently doing nothing. */
        fprintf(stderr, "[dd] enum callback 0x%08X is not in the dispatch "
                        "table\n", cb);
        return;
    }
    uint32_t desc = crt_alloc(64), name = crt_alloc(32);
    strcpy((char*)(uintptr_t)ADDR(desc), "Primary Display Driver");
    strcpy((char*)(uintptr_t)ADDR(name), "display");

    /* stdcall: push right to left, then the dummy return address. The
     * callback's own `ret` pops all of it. */
    if (ex) PUSH32(g_esp, 0);          /* hMonitor */
    PUSH32(g_esp, ctx);
    PUSH32(g_esp, name);
    PUSH32(g_esp, desc);
    PUSH32(g_esp, 0);                  /* lpGUID = NULL -> the primary device */
    PUSH32(g_esp, RECOMP_RETADDR);
    f();
}

static void ddraw_DirectDrawEnumerateA(void) {
    uint32_t cb = ARG(0), ctx = ARG(1);
    uint32_t save = g_esp;
    fprintf(stderr, "[dd] DirectDrawEnumerateA(cb=0x%08X)\n", cb);
    enum_callback(cb, ctx, 0);
    g_esp = save;
    RET(DD_OK); STDRET(2);
}

static void ddraw_DirectDrawEnumerateExA(void) {
    uint32_t cb = ARG(0), ctx = ARG(1);
    uint32_t save = g_esp;
    fprintf(stderr, "[dd] DirectDrawEnumerateExA(cb=0x%08X, flags=0x%X)\n",
            cb, ARG(2));
    enum_callback(cb, ctx, 1);
    g_esp = save;
    RET(DD_OK); STDRET(3);
}

/*
 * Resolve a name GetProcAddress was asked for. Returns a synthetic VA, so the
 * game can store it, call through it, and land in C.
 */
uint32_t ddraw_register_host_proc(import_fn_t fn, const char* name);

/* ------------------------------------------------------------ SMUSH.DLL
 *
 * The four entry points the game asks LoadLibrary/GetProcAddress for, and the
 * reason the boot script never finishes.
 *
 * Force Commander opens its first section by playing the intro movie: the boot
 * script starts a thread whose block is Loop Forever { Smush... Wait } and then
 * sits on a Wait If until that thread is done. With SMUSH.DLL's exports
 * unresolved the loader at 0x0068BE32 sees a NULL proc, FreeLibrary's the
 * module and zeroes its handle -- graceful, but the script still waits, and a
 * process whose every context is blocked is one the process manager retires.
 * The section then ends without a single frame ever being presented.
 *
 * Signatures come from the one caller, sub_0068D190, which is the movie player:
 *
 *     SmushSetVolume(vol)                         0x0068D283, esp += 4
 *     SmushStartup(surface)                       0x0068D296
 *     SmushPlay(name, 0xF, 0,0,0, 640, 480,       0x0068D2E8, esp += 0x34
 *               -1, 0, callback, 1, 1e6, 1e6)       -- 13 args, cdecl
 *     SmushShutdown()                             0x0068D30D
 *
 * SmushPlay is blocking -- the caller sets its state to 4 and shuts down on the
 * next line -- so returning at once is exactly "the movie finished", which is
 * what pressing a key during the intro does on real hardware.
 *
 * The optional Windows bridge decodes verified movies in a child process.
 * Its output uses the same window and framebuffer as the game's other draws.
 */
static void smush_Startup(void) {
    fprintf(stderr, "[smush] Startup(surface=0x%08X)\n", ARG(0));
    RET(1); CDECLRET();
}

static unsigned g_smush_volume = 127;

static void smush_Play(void) {
    int movie_play_windows(const char* source, unsigned volume);
    const char* n = ARG(0) ? (const char*)(uintptr_t)ADDR(ARG(0)) : NULL;
    fprintf(stderr, "[smush] Play(\"%s\", %ux%u)\n", n ? n : "(null)", ARG(5), ARG(6));
    int result = movie_play_windows(n, g_smush_volume);
    if (result <= 0) fprintf(stderr, "[smush] %s\n", result < 0 ? "Playback failed" : "Skipped");
    RET(0); CDECLRET();
}

static void smush_Shutdown(void) {
    fprintf(stderr, "[smush] Shutdown\n");
    RET(0); CDECLRET();
}

static void smush_SetVolume(void) {
    int32_t volume = (int32_t)ARG(0);
    g_smush_volume = volume < 0 ? 0u : volume > 127 ? 127u : (unsigned)volume;
    RET(0); CDECLRET();
}

uint32_t ddraw_proc(const char* name) {
    static uint32_t va_create, va_enum;
    if (!strcmp(name, "DirectDrawCreate")) {
        if (!va_create) va_create = method(ddraw_DirectDrawCreate,
                                           "DirectDrawCreate");
        return va_create;
    }
    if (!strcmp(name, "DirectDrawEnumerateA")) {
        if (!va_enum) va_enum = method(ddraw_DirectDrawEnumerateA,
                                       "DirectDrawEnumerateA");
        return va_enum;
    }
    static uint32_t va_enumex;
    if (!strcmp(name, "DirectDrawEnumerateExA")) {
        if (!va_enumex) va_enumex = method(ddraw_DirectDrawEnumerateExA,
                                           "DirectDrawEnumerateExA");
        return va_enumex;
    }
    static uint32_t va_createex;
    if (!strcmp(name, "DirectDrawCreateEx")) {
        if (!va_createex) va_createex = method(ddraw_DirectDrawCreateEx,
                                               "DirectDrawCreateEx");
        return va_createex;
    }
    static uint32_t va_di;
    if (!strcmp(name, "DirectInputCreateA")) {
        if (!va_di) va_di = method(dinput_DirectInputCreateA,
                                   "DirectInputCreateA");
        return va_di;
    }
    static const struct { const char* name; import_fn_t fn; } smush[] = {
        {"SmushStartup",   smush_Startup},
        {"SmushPlay",      smush_Play},
        {"SmushShutdown",  smush_Shutdown},
        {"SmushSetVolume", smush_SetVolume},
    };
    for (unsigned i = 0; i < sizeof smush / sizeof smush[0]; i++)
        if (!strcmp(name, smush[i].name))
            return ddraw_register_host_proc(smush[i].fn, smush[i].name);
    return 0;
}

/*
 * The DirectX entry points the game imports STATICALLY.
 *
 * Everything else in this file is reached either through a vtable slot or
 * through the GetProcAddress hook above, so it took a fault to notice that
 * DirectInputCreateA is also in the import table -- the version probe at
 * 0x0076A6C0 asks GetProcAddress for it, but GamePPGlobalSysMouseManager
 * calls the import. That went to the generated stub, which returns without
 * filling the out pointer, so the manager kept a null IDirectInput and then
 * called CreateDevice through it.
 *
 * It is the only one: DDRAW, DPLAY and D3D all arrive through LoadLibrary or
 * CoCreateInstance. The table exists rather than a strcmp so the next one is
 * one line.
 */
import_fn_t ddraw_static_import(const char* qualified) {
    static const struct { const char* name; import_fn_t fn; } dx[] = {
        { "DINPUT.dll!DirectInputCreateA", dinput_DirectInputCreateA },
    };
    for (unsigned i = 0; i < sizeof dx / sizeof dx[0]; i++)
        if (!strcmp(dx[i].name, qualified)) return dx[i].fn;
    return NULL;
}

/* ------------------------------------------- a generic COM object

 * The DirectX version probe needs CoCreateInstance(CLSID_DirectMusic) to
 * succeed -- not to do anything, just to hand back something it can Release:
 *
 *     CoCreateInstance(CLSID_DirectMusic, ...)   fails  -> version 0x600
 *                                                succeeds -> 0x601, then
 *     GetProcAddress(ddraw, "DirectDrawCreateEx")        -> 0x700
 *
 * So a refusal caps the answer at DirectX 6 and the game exits. This is the
 * object that gets it past 0x601.
 *
 * Its vtable is IUnknown followed by slots that ABORT rather than return.
 * Returning a plausible success from an unknown COM method is how the
 * CoCreateInstance bug happened in the first place; aborting names the slot in
 * the [com] line printed just before it, which says exactly what to implement.
 */
#define GENERIC_SLOTS 64

static void gen_unimplemented(void) {
    fprintf(stderr,
        "\n[com] unimplemented method on a generic object (the [com] line above\n"
        "      names it). No purge count is known for it, so returning would\n"
        "      desynchronise the stack silently. Implement it in ddraw_shims.c.\n");
    abort();
}

/*
 * DirectPlay. The game creates CLSID_DirectPlayLobby {2FE8F810-...} and
 * CLSID_DirectPlay {D1EB6D20-...} during startup even for a single-player run,
 * and calls slot 35 on one of them -- IDirectPlay3::EnumConnections, which asks
 * for the list of network service providers.
 *
 * An empty list is the right answer here. Focom.ini says `network disabled`,
 * and DirectPlay is a dead service anyway (see the README): whatever replaces
 * it is a design decision, not a recompilation one. The callback is simply not
 * invoked, and DP_OK reported.
 *
 * The purge count is what actually matters, and it is why the generic object
 * aborts rather than guessing: EnumConnections takes four arguments plus this.
 */
static void dp_EnumConnections(void)  { RET(0); STDRET(5); }   /* DP_OK, none */
static void dp_EnumSessions(void)     { RET(0); STDRET(6); }
static void dp_Close(void)            { RET(0); STDRET(1); }
static void dp_Initialize(void)       { RET(0); STDRET(2); }

/* IDirectPlayLobby3 is a DIFFERENT interface with a different slot order, so
 * it needs its own vtable -- sharing one had the lobby's RegisterApplication
 * land on IDirectPlay's GetGroupName. */
static void lob_RegisterApplication(void)   { RET(0); STDRET(3); }
static void lob_UnregisterApplication(void) { RET(0); STDRET(3); }
/*
 * GetConnectionSettings(appID, lpData, lpdwDataSize). The game was not
 * launched from a lobby, so the answer is DPERR_NOTLOBBIED --
 * MAKE_DPHRESULT(1070) = MAKE_HRESULT(1, _FACDP=0x877, 1070), which is
 * 0x8877042E. Taken from dplay.h rather than invented: a wrong DirectPlay
 * error is the kind of thing a game switches on.
 */
static void lob_GetConnectionSettings(void) { RET(0x8877042Eu); STDRET(4); }

static uint32_t g_vtbl_generic, g_vtbl_dplay, g_vtbl_lobby;

static void generic_init(void) {
    uint32_t v = crt_alloc(GENERIC_SLOTS * 4 + 4);
    MEM32(v + 0) = method(m_QueryInterface, "Generic::QueryInterface");
    MEM32(v + 4) = method(m_AddRef,         "Generic::AddRef");
    MEM32(v + 8) = method(m_Release,        "Generic::Release");
    static const char* names[GENERIC_SLOTS];
    for (unsigned i = 3; i < GENERIC_SLOTS; i++) {
        static char buf[GENERIC_SLOTS][24];
        snprintf(buf[i], sizeof(buf[i]), "Generic::slot%u", i);
        names[i] = buf[i];
        MEM32(v + i * 4) = method(gen_unimplemented, names[i]);
    }
    g_vtbl_generic = v;

    /* IDirectPlay3/4: a copy of the aborting vtable with the slots the game
     * actually reaches filled in. */
    uint32_t d = crt_alloc(GENERIC_SLOTS * 4 + 4);
    memcpy((void*)(uintptr_t)ADDR(d), (void*)(uintptr_t)ADDR(v), GENERIC_SLOTS * 4);
    MEM32(d + 4  * 4) = method(dp_Close,           "IDirectPlay::Close");
    MEM32(d + 13 * 4) = method(dp_EnumSessions,    "IDirectPlay::EnumSessions");
    MEM32(d + 23 * 4) = method(dp_Initialize,      "IDirectPlay::Initialize");
    MEM32(d + 35 * 4) = method(dp_EnumConnections, "IDirectPlay::EnumConnections");
    g_vtbl_dplay = d;

    uint32_t l = crt_alloc(GENERIC_SLOTS * 4 + 4);
    memcpy((void*)(uintptr_t)ADDR(l), (void*)(uintptr_t)ADDR(v), GENERIC_SLOTS * 4);
    MEM32(l + 8  * 4) = method(lob_GetConnectionSettings,
                               "IDirectPlayLobby::GetConnectionSettings");
    MEM32(l + 16 * 4) = method(lob_RegisterApplication,
                               "IDirectPlayLobby::RegisterApplication");
    MEM32(l + 17 * 4) = method(lob_UnregisterApplication,
                               "IDirectPlayLobby::UnregisterApplication");
    g_vtbl_lobby = l;
}

/*
 * CoCreateInstance. Answers with a generic object so the probe can Release it.
 * Every CLSID is accepted deliberately: the alternative is a table of GUIDs
 * that has to be guessed at, and an unknown class that returns an object whose
 * methods abort is more informative than one that is refused.
 */
/* ----------------------------------------------------------- DirectSound
 *
 * The DirectX version probe at 0x0076A680 CoCreateInstances CLSID_DirectSound
 * and calls Initialize on it, and a generic object has no slot 10 -- which is
 * how this interface announced itself.
 *
 * iMUSE writes PCM to the DirectSound ring buffer. The native COM object and
 * its locked pointers stay on the host. Lock and Unlock copy the corresponding
 * regions through the guest buffer, including writes that wrap around the end.
 */
static uint32_t g_vtbl_ds, g_vtbl_dsbuf;
static void dsound_init(void);

/* Buffer metadata fits in the unused surface width and pixel-buffer slots. */
#define DSB_BYTES(o)  MEM32((o) + 0x0C)
#define DSB_DATA(o)   MEM32((o) + 0x1C)

typedef struct native_sound_buffer {
    struct native_sound_buffer* next;
    uint32_t object;
    IDirectSoundBuffer* buffer;
    void* locked[2];
    DWORD length[2];
    int played;
    DWORD stream_offset, stream_flags, bytes_per_sec;
    LARGE_INTEGER trace_frequency;
} native_sound_buffer_t;

static IDirectSound8* g_native_sound;
static native_sound_buffer_t* g_native_buffers;

static native_sound_buffer_t* dsb_native(uint32_t object) {
    for (native_sound_buffer_t* entry = g_native_buffers; entry; entry = entry->next)
        if (entry->object == object) return entry;
    return NULL;
}

static int dsb_bind_native(uint32_t object, IDirectSoundBuffer* buffer) {
    native_sound_buffer_t* entry = calloc(1, sizeof *entry);
    if (!entry) return 0;
    entry->object = object;
    entry->buffer = buffer;
    entry->next = g_native_buffers;
    g_native_buffers = entry;
    return 1;
}

static void dsb_Release(void) {
    uint32_t object = ARG(0);
    uint32_t refs = O_REF(object);
    if (!refs) { RET(0); STDRET(1); return; }
    O_REF(object) = --refs;
    if (!refs) {
        native_sound_buffer_t** link = &g_native_buffers;
        while (*link && (*link)->object != object) link = &(*link)->next;
        if (*link) {
            native_sound_buffer_t* entry = *link;
            *link = entry->next;
            if (entry->locked[0] || entry->locked[1])
                IDirectSoundBuffer_Unlock(entry->buffer, entry->locked[0], 0, entry->locked[1], 0);
            IDirectSoundBuffer_Release(entry->buffer);
            free(entry);
        }
        crt_release(DSB_DATA(object));
        crt_release(object);
    }
    RET(refs); STDRET(1);
}

/* --- IDirectSoundBuffer. Offsets are from dsound.h, and the purge counts are
 *     the argument counts of those declarations. */

static void dsb_GetCaps(void) {
    /* DSBCAPS: dwSize, dwFlags, dwBufferBytes, dwUnlockTransferRate,
     * dwPlayCpuOverhead. */
    uint32_t c = ARG(1);
    native_sound_buffer_t* entry = dsb_native(ARG(0));
    if (entry && c) {
        DSBCAPS caps = {0};
        caps.dwSize = sizeof caps;
        HRESULT hr = IDirectSoundBuffer_GetCaps(entry->buffer, &caps);
        if (SUCCEEDED(hr)) memcpy((void*)(uintptr_t)ADDR(c), &caps, sizeof caps);
        RET(hr); STDRET(2); return;
    }
    if (c) {
        MEM32(c + 0x00) = 20;
        MEM32(c + 0x04) = 0;
        MEM32(c + 0x08) = DSB_BYTES(ARG(0));
        MEM32(c + 0x0C) = 0;
        MEM32(c + 0x10) = 0;
    }
    RET(DS_OK); STDRET(2);
}
static void dsb_GetCurrentPosition(void) {
    native_sound_buffer_t* entry = dsb_native(ARG(0));
    DWORD play = 0, write = 0;
    HRESULT hr = entry ? IDirectSoundBuffer_GetCurrentPosition(entry->buffer, &play, &write) : DS_OK;
    if (ARG(1)) MEM32(ARG(1)) = play;
    if (ARG(2)) MEM32(ARG(2)) = write;
    RET(hr); STDRET(3);
}
static void dsb_GetFormat(void) {
    uint32_t w = ARG(1), cb = ARG(2);
    native_sound_buffer_t* entry = dsb_native(ARG(0));
    if (entry) {
        LPWAVEFORMATEX format = w ? (LPWAVEFORMATEX)(uintptr_t)ADDR(w) : NULL;
        DWORD written = 0;
        HRESULT hr = IDirectSoundBuffer_GetFormat(entry->buffer, format, cb, &written);
        if (ARG(3)) MEM32(ARG(3)) = written;
        RET(hr); STDRET(4); return;
    }
    /* Fallback format for the software mixer when no native buffer is bound. */
    if (w && cb >= 18) {
        MEM16(w + 0x00) = 1;               /* WAVE_FORMAT_PCM */
        MEM16(w + 0x02) = 2;               /* channels */
        MEM32(w + 0x04) = 22050;           /* samples/sec */
        MEM32(w + 0x08) = 22050 * 4;       /* bytes/sec */
        MEM16(w + 0x0C) = 4;               /* block align */
        MEM16(w + 0x0E) = 16;              /* bits/sample */
        MEM16(w + 0x10) = 0;               /* cbSize */
    }
    if (ARG(3)) MEM32(ARG(3)) = 18;
    RET(DS_OK); STDRET(4);
}
#define DSB_GETTER(name, type, fallback)                             \
    static void dsb_##name(void) {                                   \
        native_sound_buffer_t* entry = dsb_native(ARG(0));           \
        type value = fallback;                                      \
        HRESULT hr = entry ? IDirectSoundBuffer_##name(entry->buffer, \
                                                       &value) : DS_OK; \
        if (ARG(1)) MEM32(ARG(1)) = (uint32_t)value;                  \
        RET(hr); STDRET(2);                                          \
    }
DSB_GETTER(GetVolume, LONG, 0)
DSB_GETTER(GetPan, LONG, 0)
DSB_GETTER(GetFrequency, DWORD, 22050)
#undef DSB_GETTER
static void dsb_GetStatus(void) {
    native_sound_buffer_t* entry = dsb_native(ARG(0));
    DWORD status = 0;
    HRESULT hr = entry ? IDirectSoundBuffer_GetStatus(entry->buffer, &status) : DS_OK;
    if (ARG(1)) MEM32(ARG(1)) = status;
    RET(hr); STDRET(2);
}
static void dsb_Initialize(void)  { RET(DS_OK); STDRET(3); }

/*
 * Lock(offset, bytes, &ptr1, &len1, &ptr2, &len2, flags) -- the caller writes
 * samples through the pointers it gets back, so they have to be real target
 * memory. DSBLOCK_ENTIREBUFFER is 2.
 */
static void dsb_Lock(void) {
    uint32_t o = ARG(0), off = ARG(1), bytes = ARG(2);
    uint32_t total = DSB_BYTES(o);
    native_sound_buffer_t* entry = dsb_native(o);
    if (entry && DSB_DATA(o)) {
        if (entry->locked[0] || entry->locked[1] || !ARG(3) || !ARG(4)) {
            RET(DSERR_INVALIDPARAM); STDRET(8); return;
        }
        entry->length[0] = entry->length[1] = 0;
        HRESULT hr = IDirectSoundBuffer_Lock(entry->buffer, off, bytes,
            &entry->locked[0], &entry->length[0], &entry->locked[1], &entry->length[1], ARG(7));
        if (SUCCEEDED(hr)) {
            uint32_t start = DSB_DATA(o);
            entry->stream_offset = off;
            entry->stream_flags = ARG(7);
            if (entry->length[0] > total || entry->length[1] > total - entry->length[0] ||
                (entry->length[1] && (!ARG(5) || !ARG(6)))) {
                IDirectSoundBuffer_Unlock(entry->buffer, entry->locked[0], 0, entry->locked[1], 0);
                entry->locked[0] = entry->locked[1] = NULL;
                RET(DSERR_INVALIDPARAM); STDRET(8); return;
            }
            if (entry->length[0]) memcpy((void*)(uintptr_t)ADDR(start), entry->locked[0], entry->length[0]);
            if (entry->length[1]) memcpy((void*)(uintptr_t)ADDR(start + entry->length[0]),
                                         entry->locked[1], entry->length[1]);
            MEM32(ARG(3)) = start;
            MEM32(ARG(4)) = entry->length[0];
            if (ARG(5)) MEM32(ARG(5)) = entry->length[1] ? start + entry->length[0] : 0;
            if (ARG(6)) MEM32(ARG(6)) = entry->length[1];
        }
        RET(hr); STDRET(8); return;
    }
    if ((ARG(7) & 2u) || bytes > total) bytes = total;
    if (off > total) off = 0;
    if (off + bytes > total) bytes = total - off;
    if (ARG(3)) MEM32(ARG(3)) = DSB_DATA(o) + off;
    if (ARG(4)) MEM32(ARG(4)) = bytes;
    if (ARG(5)) MEM32(ARG(5)) = 0;          /* no wrap-around second part */
    if (ARG(6)) MEM32(ARG(6)) = 0;
    RET(DSB_DATA(o) ? DS_OK : DSERR_UNSUPPORTED); STDRET(8);
}
static void dsb_Unlock(void) {
    native_sound_buffer_t* entry = dsb_native(ARG(0));
    if (!entry) { RET(DS_OK); STDRET(5); return; }
    uint32_t start = DSB_DATA(ARG(0)), first = ARG(2), second = ARG(4);
    if ((!entry->locked[0] && !entry->locked[1]) || first > entry->length[0] ||
        second > entry->length[1] || (first && ARG(1) != start) ||
        (second && ARG(3) != start + entry->length[0])) {
        RET(DSERR_INVALIDPARAM); STDRET(5); return;
    }
    if (first) memcpy(entry->locked[0], (const void*)(uintptr_t)ADDR(start), first);
    if (second) memcpy(entry->locked[1], (const void*)(uintptr_t)ADDR(start + entry->length[0]), second);
    HRESULT hr = IDirectSoundBuffer_Unlock(entry->buffer, entry->locked[0], first,
                                           entry->locked[1], second);
    if (audio_profiling) {
        if (SUCCEEDED(hr)) {
            ++audio_stats.writes;
            audio_stats.stream_bytes += (ULONGLONG)first + second;
        } else ++audio_stats.write_errors;
    }
    entry->locked[0] = entry->locked[1] = NULL;
    if (entry->trace_frequency.QuadPart) {
        LARGE_INTEGER now;
        DWORD play = 0, write = 0;
        HRESULT cursor = IDirectSoundBuffer_GetCurrentPosition(entry->buffer, &play, &write);
        QueryPerformanceCounter(&now);
        fprintf(stderr, "[music] buffer=%08X thread=%lu time=%.3f size=%u rate=%lu offset=%lu bytes=%u flags=%lu play=%lu write=%lu unlock=%08lX cursor=%08lX\n",
                entry->object, GetCurrentThreadId(), now.QuadPart * 1000.0 / entry->trace_frequency.QuadPart,
                DSB_BYTES(ARG(0)), entry->bytes_per_sec, entry->stream_offset, first + second,
                entry->stream_flags, play, write, (DWORD)hr, (DWORD)cursor);
    }
    RET(hr); STDRET(5);
}
static void dsb_Play(void) {
    native_sound_buffer_t* entry = dsb_native(ARG(0));
    HRESULT hr = entry ? IDirectSoundBuffer_Play(entry->buffer, ARG(1), ARG(2), ARG(3)) : DS_OK;
    if (entry && !entry->played) {
        fprintf(stderr, "[audio] Native DirectSound Play: 0x%08lX\n", (unsigned long)hr);
        entry->played = SUCCEEDED(hr);
    }
    RET(hr);
    STDRET(4);
}
static void dsb_Stop(void) {
    native_sound_buffer_t* entry = dsb_native(ARG(0));
    RET(entry ? IDirectSoundBuffer_Stop(entry->buffer) : DS_OK); STDRET(1);
}
static void dsb_Restore(void) {
    native_sound_buffer_t* entry = dsb_native(ARG(0));
    RET(entry ? IDirectSoundBuffer_Restore(entry->buffer) : DS_OK); STDRET(1);
}

#define DSB_SETTER(name, type)                                      \
    static void dsb_##name(void) {                                   \
        native_sound_buffer_t* entry = dsb_native(ARG(0));           \
        RET(entry ? IDirectSoundBuffer_##name(entry->buffer,          \
                                              (type)ARG(1)) : DS_OK); \
        STDRET(2);                                                  \
    }
DSB_SETTER(SetCurrentPosition, DWORD)
DSB_SETTER(SetVolume, LONG)
DSB_SETTER(SetPan, LONG)
DSB_SETTER(SetFrequency, DWORD)
#undef DSB_SETTER

static void dsb_SetFormat(void) {
    native_sound_buffer_t* entry = dsb_native(ARG(0));
    const WAVEFORMATEX* format = ARG(1) ? (const WAVEFORMATEX*)(uintptr_t)ADDR(ARG(1)) : NULL;
    RET(entry ? IDirectSoundBuffer_SetFormat(entry->buffer, format) : DS_OK); STDRET(2);
}

/* --- IDirectSound */

static void ds_CreateSoundBuffer(void) {
    /* DSBUFFERDESC: dwSize, dwFlags, dwBufferBytes, dwReserved, lpwfxFormat */
    uint32_t desc = ARG(1);
    uint32_t bytes = desc ? MEM32(desc + 0x08) : 0;
    uint32_t out = ARG(2);
    if (!desc || !out) { RET(DSERR_INVALIDPARAM); STDRET(4); return; }
    MEM32(out) = 0;
    uint32_t o = obj_new(g_vtbl_dsbuf, KIND_DD);
    if (!o) { RET(E_OUTOFMEMORY); STDRET(4); return; }
    /* A primary buffer is declared with dwBufferBytes 0; give it something
     * lockable anyway, because the game sets a format on it and may write. */
    if (!bytes) bytes = 4 * 22050;
    DSB_BYTES(o) = bytes;
    DSB_DATA(o) = crt_alloc(bytes);
    if (!DSB_DATA(o)) { crt_release(o); RET(E_OUTOFMEMORY); STDRET(4); return; }
    memset((void*)(uintptr_t)ADDR(DSB_DATA(o)), 0, bytes);
    if (g_native_sound && MEM32(desc + 0x08)) {
        DSBUFFERDESC native = {0};
        native.dwSize = sizeof native;
        native.dwFlags = MEM32(desc + 0x04) & ~(DSBCAPS_LOCHARDWARE | DSBCAPS_GLOBALFOCUS | DSBCAPS_STICKYFOCUS);
        native.dwBufferBytes = MEM32(desc + 0x08);
        uint32_t format = MEM32(desc + 0x10);
        native.lpwfxFormat = format ? (LPWAVEFORMATEX)(uintptr_t)ADDR(format) : NULL;
        IDirectSoundBuffer* buffer = NULL;
        HRESULT hr = IDirectSound8_CreateSoundBuffer(g_native_sound, &native, &buffer, NULL);
        if (SUCCEEDED(hr) && !dsb_bind_native(o, buffer)) {
            IDirectSoundBuffer_Release(buffer);
            hr = E_OUTOFMEMORY;
        }
        if (SUCCEEDED(hr) && native.lpwfxFormat && getenv("FOCOM_TRACE_MUSIC")) {
            native_sound_buffer_t* entry = dsb_native(o);
            entry->bytes_per_sec = native.lpwfxFormat->nAvgBytesPerSec;
            QueryPerformanceFrequency(&entry->trace_frequency);
        }
        fprintf(stderr, "[audio] Native DirectSound buffer (%u bytes): 0x%08lX\n", bytes, (unsigned long)hr);
        if (FAILED(hr)) {
            crt_release(DSB_DATA(o));
            crt_release(o);
            RET(hr); STDRET(4); return;
        }
    }
    MEM32(out) = o;
    RET(DS_OK); STDRET(4);
}
static void ds_GetCaps(void) {
    /* DSCAPS, the fields anything reads: dwSize, dwFlags, dwMinSecondarySampleRate,
     * dwMaxSecondarySampleRate, dwPrimaryBuffers, then the hardware counts. */
    uint32_t c = ARG(1);
    if (c) {
        for (uint32_t i = 0; i < 0x60; i += 4) MEM32(c + i) = 0;
        MEM32(c + 0x00) = 0x60;
        MEM32(c + 0x04) = 0x00000200u | 0x00000020u;  /* SECONDARY16BIT|STEREO */
        MEM32(c + 0x08) = 100;
        MEM32(c + 0x0C) = 100000;
        MEM32(c + 0x10) = 1;
    }
    RET(DS_OK); STDRET(2);
}
static void ds_DuplicateSoundBuffer(void) {
    if (ARG(2)) MEM32(ARG(2)) = ARG(1);
    if (ARG(1)) O_REF(ARG(1))++;
    RET(DS_OK); STDRET(3);
}
static void ds_SetCooperativeLevel(void) {
    HWND window = (HWND)i2h(ARG(1));
    HRESULT hr = g_native_sound && window
        ? IDirectSound8_SetCooperativeLevel(g_native_sound, window, ARG(2)) : DS_OK;
    RET(hr); STDRET(3);
}
static void ds_Compact(void)             { RET(DS_OK); STDRET(1); }
static void ds_GetSpeakerConfig(void) {
    if (ARG(1)) MEM32(ARG(1)) = 1;         /* DSSPEAKER_HEADPHONE-ish default */
    RET(DS_OK); STDRET(2);
}
static void ds_SetSpeakerConfig(void)    { RET(DS_OK); STDRET(2); }
IDirectSound8* native_sound_device(void) {
    if (!g_native_sound) {
        static HMODULE library;
        if (!library)
            library = LoadLibraryExW(L"dsound.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
        typedef HRESULT (WINAPI* create_sound_t)(LPCGUID, LPDIRECTSOUND8*, LPUNKNOWN);
        create_sound_t create = library ? (create_sound_t)GetProcAddress(library, "DirectSoundCreate8") : NULL;
        HRESULT hr = create ? create(NULL, &g_native_sound, NULL) : DSERR_NODRIVER;
        fprintf(stderr, "[audio] Native DirectSound device: 0x%08lX\n", (unsigned long)hr);
    }
    return g_native_sound;
}

static void ds_Initialize(void) {
    native_sound_device();
    RET(DS_OK); STDRET(2);
}

static void dsound_init(void) {
    static const vtent_t ds[] = {
        {m_QueryInterface,         "IDirectSound::QueryInterface"},
        {m_AddRef,                 "IDirectSound::AddRef"},
        {m_Release,                "IDirectSound::Release"},
        {ds_CreateSoundBuffer,     "IDirectSound::CreateSoundBuffer"},
        {ds_GetCaps,               "IDirectSound::GetCaps"},
        {ds_DuplicateSoundBuffer,  "IDirectSound::DuplicateSoundBuffer"},
        {ds_SetCooperativeLevel,   "IDirectSound::SetCooperativeLevel"},
        {ds_Compact,               "IDirectSound::Compact"},
        {ds_GetSpeakerConfig,      "IDirectSound::GetSpeakerConfig"},
        {ds_SetSpeakerConfig,      "IDirectSound::SetSpeakerConfig"},
        {ds_Initialize,            "IDirectSound::Initialize"},
    };
    static const vtent_t buf[] = {
        {m_QueryInterface,         "IDirectSoundBuffer::QueryInterface"},
        {m_AddRef,                 "IDirectSoundBuffer::AddRef"},
        {dsb_Release,              "IDirectSoundBuffer::Release"},
        {dsb_GetCaps,              "IDirectSoundBuffer::GetCaps"},
        {dsb_GetCurrentPosition,   "IDirectSoundBuffer::GetCurrentPosition"},
        {dsb_GetFormat,            "IDirectSoundBuffer::GetFormat"},
        {dsb_GetVolume,            "IDirectSoundBuffer::GetVolume"},
        {dsb_GetPan,               "IDirectSoundBuffer::GetPan"},
        {dsb_GetFrequency,         "IDirectSoundBuffer::GetFrequency"},
        {dsb_GetStatus,            "IDirectSoundBuffer::GetStatus"},
        {dsb_Initialize,           "IDirectSoundBuffer::Initialize"},
        {dsb_Lock,                 "IDirectSoundBuffer::Lock"},
        {dsb_Play,                 "IDirectSoundBuffer::Play"},
        {dsb_SetCurrentPosition,   "IDirectSoundBuffer::SetCurrentPosition"},
        {dsb_SetFormat,            "IDirectSoundBuffer::SetFormat"},
        {dsb_SetVolume,            "IDirectSoundBuffer::SetVolume"},
        {dsb_SetPan,               "IDirectSoundBuffer::SetPan"},
        {dsb_SetFrequency,         "IDirectSoundBuffer::SetFrequency"},
        {dsb_Stop,                 "IDirectSoundBuffer::Stop"},
        {dsb_Unlock,               "IDirectSoundBuffer::Unlock"},
        {dsb_Restore,              "IDirectSoundBuffer::Restore"},
    };
    g_vtbl_ds = build_vtable(ds, sizeof ds / sizeof ds[0]);
    g_vtbl_dsbuf = build_vtable(buf, sizeof buf / sizeof buf[0]);
}

uint32_t ddraw_cocreate(uint32_t clsid_guid) {
    if (!g_vtbl_generic) generic_init();
    /* The first dword is enough to tell the two DirectPlay classes apart. */
    uint32_t vt = g_vtbl_generic;
    const char* what = "generic";
    if (clsid_guid == 0xD1EB6D20u)      { vt = g_vtbl_dplay; what = "IDirectPlay"; }
    else if (clsid_guid == 0x2FE8F810u) { vt = g_vtbl_lobby; what = "IDirectPlayLobby"; }
    else if (clsid_guid == 0x47D4D946u) {          /* CLSID_DirectSound */
        if (!g_vtbl_ds) dsound_init();
        vt = g_vtbl_ds; what = "IDirectSound";
    }
    uint32_t o = obj_new(vt, KIND_DD);
    fprintf(stderr, "[ole] CoCreateInstance({%08X-...}) -> 0x%08X (%s)\n",
            clsid_guid, o, what);
    return o;
}

/* Let other shim files hand out a callable synthetic VA (GetProcAddress for a
 * function that lives outside this file, such as USER32's GetMonitorInfoA). */
uint32_t ddraw_register_host_proc(import_fn_t fn, const char* name) {
    for (unsigned i = 0; i < g_method_n; i++)
        if (g_methods[i] == fn) return METHOD_BASE + i * 4;
    return method(fn, name);
}

/* ------------------------------------------------------------ Direct3D 7

 * The device-acceptance check at 0x007318C0 builds a capability mask and
 * DDCAPS_3D is worth 0x200 of it. Without 3D the mask comes back 0x103 and the
 * device is rejected, so the software-only route does not exist as cleanly as
 * RE3D's CDD7MemRenderer suggested -- the game wants a 3D device.
 *
 * IDirect3D7 is small (8 methods). IDirect3DDevice7 is not, so rather than
 * guess at 40 methods its vtable names each slot and aborts: the [com] line
 * printed before the abort says precisely which method the game reached, which
 * turns "implement Direct3D" into an ordered list taken from a real run.
 */
static uint32_t g_vtbl_d3d, g_vtbl_d3ddev;
static void d3d_EnumDevices(void);
static void d3d_CreateDevice(void);
static void d3d_CreateVertexBuffer(void);
static void d3d_EnumZBufferFormats(void);
static void d3d_EvictManagedTextures(void);

/* IDirect3DDevice7 state, declared here because the IDirect3D7 methods that
 * create the device set the first two (g_d3d_rt is declared with g_primary,
 * which ddraw_present_target needs before this point). */
static uint32_t g_d3d_dev;                      /* the one device object */
static uint32_t g_d3d_devdesc;                  /* a target copy of the HAL desc */


/*
 * IDirect3D7::EnumDevices(callback, context).
 *
 * This used to offer nothing, on the reasoning that the caller's own "no
 * hardware device" path beat a fabricated description. The trace disagreed:
 * with no device the game has nothing to render with, and RE3D's driver object
 * comes back NULL -- sub_006BF7B0 then read [esi+0x30] off a null `this`. It is
 * the same shape as the DirectDraw enumeration (blocker #10 in
 * docs/STL-GATE.md): reporting success without calling back leaves an empty
 * list, and an empty list is not the same answer as "no hardware".
 *
 * One device is offered, the RGB software rasteriser, because that is the one
 * whose semantics this shim layer can actually honour -- RECON.md's finding
 * that RE3D has a CDD7MemRenderer is what makes a software device the honest
 * choice. Caps are set to what a complete DX7 software rasteriser reports.
 *
 * ponytail: one device, generous caps. Offer the HAL device too if the game
 * turns out to insist on one, and expect it to ask for things this layer does
 * not implement when it does.
 */
static void d3d_EnumDevices(void) {
    uint32_t cb = ARG(1), ctx = ARG(2);
    recomp_func_t f = recomp_lookup(cb);
    if (!f) {
        fprintf(stderr, "[d3d] EnumDevices: callback 0x%08X is not in the "
                        "dispatch table\n", cb);
        RET(DD_OK); STDRET(3); return;
    }

    D3DDEVICEDESC7 d;
    memset(&d, 0, sizeof d);
    d.dwDevCaps = D3DDEVCAPS_FLOATTLVERTEX | D3DDEVCAPS_EXECUTESYSTEMMEMORY
                | D3DDEVCAPS_TLVERTEXSYSTEMMEMORY | D3DDEVCAPS_TEXTURESYSTEMMEMORY
                | D3DDEVCAPS_DRAWPRIMTLVERTEX | D3DDEVCAPS_DRAWPRIMITIVES2
                | D3DDEVCAPS_DRAWPRIMITIVES2EX | D3DDEVCAPS_HWRASTERIZATION;
    d.dwDeviceRenderBitDepth  = DDBD_16 | DDBD_24 | DDBD_32;
    d.dwDeviceZBufferBitDepth = DDBD_16 | DDBD_32;
    d.dwMinTextureWidth = d.dwMinTextureHeight = 1;
    d.dwMaxTextureWidth = d.dwMaxTextureHeight = 2048;
    d.dwMaxTextureRepeat = 2048;
    d.dwMaxTextureAspectRatio = 2048;
    d.dwMaxAnisotropy = 1;
    d.dvGuardBandLeft = -32768.0f;  d.dvGuardBandTop    = -32768.0f;
    d.dvGuardBandRight = 32768.0f;  d.dvGuardBandBottom =  32768.0f;
    d.dwFVFCaps = 8;                       /* texture coordinate sets */
    d.dwTextureOpCaps = D3DTEXOPCAPS_DISABLE | D3DTEXOPCAPS_SELECTARG1
                      | D3DTEXOPCAPS_SELECTARG2 | D3DTEXOPCAPS_MODULATE
                      | D3DTEXOPCAPS_MODULATE2X | D3DTEXOPCAPS_ADD
                      | D3DTEXOPCAPS_BLENDDIFFUSEALPHA
                      | D3DTEXOPCAPS_BLENDTEXTUREALPHA;
    d.wMaxTextureBlendStages = 8;
    d.wMaxSimultaneousTextures = 1;        /* the software rasteriser's answer */
    d.dwMaxActiveLights = 8;
    d.dvMaxVertexW = 1.0e10f;

    /* Both D3DPRIMCAPS describe the same rasteriser. */
    D3DPRIMCAPS pc;
    memset(&pc, 0, sizeof pc);
    pc.dwSize = sizeof pc;
    pc.dwMiscCaps = D3DPMISCCAPS_CULLNONE | D3DPMISCCAPS_CULLCW
                  | D3DPMISCCAPS_CULLCCW | D3DPMISCCAPS_MASKZ;
    pc.dwRasterCaps = D3DPRASTERCAPS_DITHER | D3DPRASTERCAPS_ZTEST
                    | D3DPRASTERCAPS_FOGVERTEX | D3DPRASTERCAPS_FOGTABLE
                    | D3DPRASTERCAPS_SUBPIXEL | D3DPRASTERCAPS_ZBIAS;
    pc.dwZCmpCaps = D3DPCMPCAPS_NEVER | D3DPCMPCAPS_LESS | D3DPCMPCAPS_EQUAL
                  | D3DPCMPCAPS_LESSEQUAL | D3DPCMPCAPS_GREATER
                  | D3DPCMPCAPS_NOTEQUAL | D3DPCMPCAPS_GREATEREQUAL
                  | D3DPCMPCAPS_ALWAYS;
    pc.dwSrcBlendCaps = D3DPBLENDCAPS_ZERO | D3DPBLENDCAPS_ONE
                      | D3DPBLENDCAPS_SRCALPHA | D3DPBLENDCAPS_INVSRCALPHA
                      | D3DPBLENDCAPS_SRCCOLOR | D3DPBLENDCAPS_INVSRCCOLOR
                      | D3DPBLENDCAPS_DESTCOLOR | D3DPBLENDCAPS_INVDESTCOLOR
                      | D3DPBLENDCAPS_DESTALPHA | D3DPBLENDCAPS_INVDESTALPHA;
    pc.dwDestBlendCaps = pc.dwSrcBlendCaps;
    pc.dwAlphaCmpCaps = pc.dwZCmpCaps;
    pc.dwShadeCaps = D3DPSHADECAPS_COLORGOURAUDRGB | D3DPSHADECAPS_SPECULARGOURAUDRGB
                   | D3DPSHADECAPS_ALPHAGOURAUDBLEND | D3DPSHADECAPS_FOGGOURAUD;
    pc.dwTextureCaps = D3DPTEXTURECAPS_PERSPECTIVE | D3DPTEXTURECAPS_ALPHA
                     | D3DPTEXTURECAPS_TRANSPARENCY | D3DPTEXTURECAPS_POW2
                     | D3DPTEXTURECAPS_ALPHAPALETTE;
    pc.dwTextureFilterCaps = D3DPTFILTERCAPS_NEAREST | D3DPTFILTERCAPS_LINEAR
                           | D3DPTFILTERCAPS_MIPNEAREST | D3DPTFILTERCAPS_MIPLINEAR
                           | D3DPTFILTERCAPS_LINEARMIPNEAREST
                           | D3DPTFILTERCAPS_LINEARMIPLINEAR
                           | D3DPTFILTERCAPS_MAGFPOINT | D3DPTFILTERCAPS_MAGFLINEAR
                           | D3DPTFILTERCAPS_MINFPOINT | D3DPTFILTERCAPS_MINFLINEAR;
    pc.dwTextureBlendCaps = D3DPTBLENDCAPS_DECAL | D3DPTBLENDCAPS_MODULATE
                          | D3DPTBLENDCAPS_DECALALPHA | D3DPTBLENDCAPS_MODULATEALPHA
                          | D3DPTBLENDCAPS_COPY | D3DPTBLENDCAPS_ADD;
    pc.dwTextureAddressCaps = D3DPTADDRESSCAPS_WRAP | D3DPTADDRESSCAPS_MIRROR
                            | D3DPTADDRESSCAPS_CLAMP | D3DPTADDRESSCAPS_INDEPENDENTUV;
    d.dpcLineCaps = pc;
    d.dpcTriCaps  = pc;

    /*
     * Two devices, and the HAL is not optional.
     *
     * The game's callback (sub_0076ACC0) files each device into one of four
     * fixed slots by GUID -- TnLHal, HAL, RGB, Ref -- and CDD7Device keeps all
     * four 236-byte descriptions inline, at device+0x2D4, +0x3E0, +0x4EC and
     * +0x5F8. Then sub_007321C0 -- the gate that decides whether the device can
     * have a screen at all -- reads dwDeviceRenderBitDepth at a HARDCODED
     * offset: device + 0x454, which is desc+0x74 of the HAL slot.
     *
     * Offering only the RGB software device left that slot zeroed, the
     * `test ah,4` for DDBD_16 failed, and the screen and renderer registration
     * in the rest of the constructor was skipped: no CDD7WinScreen, no
     * Direct3D device, and a front end that ran 61 frames with nothing to draw
     * on. The RGB description was sitting correctly in slot 3 at device+0x560
     * the whole time (0x700 = DDBD_16|24|32), which is how the offsets were
     * confirmed rather than guessed.
     *
     * So the HAL is announced as well, with the video-memory capability bits a
     * real accelerated part reports. Nothing behind it is hardware -- this
     * layer draws everything itself -- but "this machine has an accelerated
     * device" is true, and it is the question RE3D is actually asking.
     *
     * ponytail: TnLHal and Ref are still absent. Add them if something reads
     * their slots (device+0x348 and +0x66C are the same field); each one is
     * another set of caps to keep honest.
     */
    static const struct { GUID guid; const char* name; const char* desc;
                          uint32_t extra_devcaps; } devices[] = {
        {{0x84E63DE0,0x46AA,0x11CF,{0x81,0x6F,0x00,0x00,0xC0,0x20,0x15,0x6E}},
         "Direct3D HAL",
         "Microsoft Direct3D Hardware acceleration through Direct3D HAL",
         D3DDEVCAPS_EXECUTEVIDEOMEMORY | D3DDEVCAPS_TLVERTEXVIDEOMEMORY
         | D3DDEVCAPS_TEXTUREVIDEOMEMORY | D3DDEVCAPS_TEXTURENONLOCALVIDMEM},
        {{0xA4665C60,0x2673,0x11CF,{0xA3,0x1A,0x00,0xAA,0x00,0xB9,0x33,0x56}},
         "RGB Emulation", "Microsoft Direct3D RGB Software Emulation", 0},
    };

    uint32_t base_devcaps = d.dwDevCaps;
    for (unsigned i = 0; i < sizeof devices / sizeof devices[0]; i++) {
        d.deviceGUID = devices[i].guid;
        d.dwDevCaps = base_devcaps | devices[i].extra_devcaps;

        uint32_t desc = crt_alloc(96), name = crt_alloc(32);
        uint32_t dd   = crt_alloc(sizeof d);
        strcpy((char*)(uintptr_t)ADDR(desc), devices[i].desc);
        strcpy((char*)(uintptr_t)ADDR(name), devices[i].name);
        memcpy((void*)(uintptr_t)ADDR(dd), &d, sizeof d);
        if (i == 0) g_d3d_devdesc = dd;         /* the HAL, for GetCaps */

        fprintf(stderr, "[d3d] EnumDevices callback=0x%08X -> %s"
                        " (desc %u bytes at 0x%08X)\n",
                cb, devices[i].name, (unsigned)sizeof d, dd);

        /* stdcall, pushed right to left, then the dummy return address the
         * callback's own `ret` will pop. D3DENUMRET_OK means "keep going". */
        uint32_t save = g_esp, save_fn = g_cur_func;
        PUSH32(g_esp, ctx);
        PUSH32(g_esp, dd);
        PUSH32(g_esp, name);
        PUSH32(g_esp, desc);
        PUSH32(g_esp, RECOMP_RETADDR);
        f();
        g_cur_func = save_fn;
        if (g_esp != save) {
            fprintf(stderr, "[d3d] EnumDevices callback left esp at 0x%08X,"
                            " expected 0x%08X\n", g_esp, save);
            g_esp = save;
        }
        if (g_eax == 0) break;      /* D3DENUMRET_CANCEL: it has seen enough */
    }
    RET(DD_OK); STDRET(3);
}

static void d3d_release_surfaces(void);

static void d3d_CreateDevice(void) {
    uint32_t out = ARG(3);
    if (!out || !ARG(2)) { RET(DDERR_INVALIDPARAMS); STDRET(4); return; }
    MEM32(out) = 0;
    uint32_t o = obj_new(g_vtbl_d3ddev, KIND_DD);
    if (!o) { RET(E_OUTOFMEMORY); STDRET(4); return; }
    uint32_t target = ARG(2);
    O_REF(target)++;
    d3d_release_surfaces();
    MEM32(out) = o;
    g_d3d_dev = o;
    /* CreateDevice(guid, surface, ppDevice): the surface it is created against
     * IS the initial render target, and RE3D never sets one explicitly before
     * its first Clear. */
    g_d3d_rt = target;
    fprintf(stderr, "[d3d] CreateDevice -> 0x%08X, render target 0x%08X\n",
            o, g_d3d_rt);
    RET(DD_OK); STDRET(4);
}

/* ------------------------------------------------- IDirect3DVertexBuffer7
 *
 * Nine methods, and the game reaches Lock on the first frame it renders.
 * It used to get a generic object whose slots abort, and slot 3 is Lock.
 *
 * D3DVERTEXBUFFERDESC is {dwSize, dwCaps, dwFVF, dwNumVertices}. The stride
 * that FVF implies is deliberately not computed: the buffer is only ever
 * written by the game and read back by DrawPrimitiveVB, so 64 bytes a vertex
 * is larger than any FVF DX7 can express and nothing needs the exact figure.
 *
 * ponytail: no vertex processing. ProcessVertices and ProcessVerticesStrided
 * accept and succeed without transforming anything -- they are the hardware
 * T&L path, and nothing is rasterised yet anyway. Compute the stride and do
 * the transform when there is a rasteriser to feed.
 */
#define VB_SLOTS  9
#define VB_STRIDE 64u
#define VB_NVERT(o) MEM32((o) + 0x10)        /* reuse the surface height slot */
#define VB_FVF(o)   MEM32((o) + 0x14)        /* ...the bpp slot */
#define VB_BYTES(o) MEM32((o) + 0x0C)        /* ...the width slot */
#define VB_DATA(o)  MEM32((o) + 0x1C)        /* ...the pixel-buffer slot */

static uint32_t g_vtbl_vbuf;

static void vb_Release(void) {
    uint32_t object = ARG(0);
    uint32_t refs = --O_REF(object);
    if (!refs) {
        crt_release(VB_DATA(object));
        crt_release(object);
    }
    RET(refs); STDRET(1);
}

static void vb_Lock(void) {
    uint32_t o = ARG(0), out = ARG(2), sz = ARG(3);
    if (out) MEM32(out) = VB_DATA(o);
    if (sz) MEM32(sz) = VB_BYTES(o);
    RET(VB_DATA(o) ? DD_OK : DDERR_INVALIDPARAMS); STDRET(4);
}

static void vb_GetVertexBufferDesc(void) {
    uint32_t o = ARG(0), d = ARG(1);
    if (!d) { RET(DDERR_INVALIDPARAMS); STDRET(2); return; }
    MEM32(d + 0) = 16;
    MEM32(d + 4) = 0;
    MEM32(d + 8) = VB_FVF(o);
    MEM32(d + 12) = VB_NVERT(o);
    RET(DD_OK); STDRET(2);
}

static void vb_ProcessVertices(void) { RET(DD_OK); STDRET(8); }

static void vbuf_init(void) {
    if (!g_vtbl_generic) generic_init();
    uint32_t v = crt_alloc(VB_SLOTS * 4);
    if (!v) return;
    static const vtent_t vb[VB_SLOTS] = {
        {m_QueryInterface,        "VertexBuffer::QueryInterface"},
        {m_AddRef,                "VertexBuffer::AddRef"},
        {vb_Release,              "VertexBuffer::Release"},
        {vb_Lock,                 "VertexBuffer::Lock"},
        {sf_ok1,                  "VertexBuffer::Unlock"},
        {vb_ProcessVertices,      "VertexBuffer::ProcessVertices"},
        {vb_GetVertexBufferDesc,  "VertexBuffer::GetVertexBufferDesc"},
        {sf_ok3,                  "VertexBuffer::Optimize"},
        {vb_ProcessVertices,      "VertexBuffer::ProcessVerticesStrided"},
    };
    for (unsigned i = 0; i < VB_SLOTS; i++)
        MEM32(v + i * 4) = method(vb[i].fn, vb[i].nm);
    g_vtbl_vbuf = v;
}

static void d3d_CreateVertexBuffer(void) {
    uint32_t d = ARG(1), out = ARG(2);
    if (!out) { RET(DDERR_INVALIDPARAMS); STDRET(4); return; }
    MEM32(out) = 0;
    uint32_t n = d ? MEM32(d + 12) : 0, fvf = d ? MEM32(d + 8) : 0;
    if (!n) n = 1;
    if (n > INT32_MAX / VB_STRIDE) { RET(E_OUTOFMEMORY); STDRET(4); return; }
    if (!g_vtbl_vbuf) vbuf_init();
    uint32_t o = g_vtbl_vbuf ? obj_new(g_vtbl_vbuf, KIND_DD) : 0;
    if (!o) { RET(E_OUTOFMEMORY); STDRET(4); return; }
    uint32_t bytes = n * VB_STRIDE;
    uint32_t data = crt_alloc(bytes);
    if (!data) {
        crt_release(o);
        RET(E_OUTOFMEMORY); STDRET(4); return;
    }
    VB_NVERT(o) = n;
    VB_FVF(o) = fvf;
    VB_BYTES(o) = bytes;
    VB_DATA(o) = data;
    memset((void*)(uintptr_t)ADDR(data), 0, bytes);
    if (g_trace) {
        fprintf(stderr, "[d3d] CreateVertexBuffer %u vertices fvf=0x%X -> 0x%08X data=0x%08X\n",
                n, fvf, o, data);
    }
    MEM32(out) = o;
    RET(DD_OK); STDRET(4);
}

/*
 * EnumZBufferFormats(riidDevice, callback, context).
 *
 * Same shape as every other enumeration in this file, and the same trap:
 * returning DD_OK without calling back is an empty list, not "any format will
 * do". The game got a Z buffer anyway because it falls back to the display
 * depth, but a renderer that asks for the list and indexes it is one fault
 * away. 16-bit Z and 24-bit Z with 8 bits of stencil, which is what a DX7 part
 * of this era reported.
 */
static void d3d_EnumZBufferFormats(void) {
    uint32_t cb = ARG(2), ctx = ARG(3);
    recomp_func_t f = cb ? recomp_lookup(cb) : NULL;
    if (!f) { RET(DD_OK); STDRET(4); return; }

    static const struct { uint32_t zbits, sbits, zmask, smask; } zf[] = {
        {16, 0, 0x0000FFFFu, 0},
        {24, 8, 0xFFFFFF00u, 0x000000FFu},
        {32, 0, 0xFFFFFFFFu, 0},
    };
    uint32_t pf = crt_alloc(32);
    for (unsigned i = 0; i < sizeof zf / sizeof zf[0]; i++) {
        for (uint32_t k = 0; k < 32; k += 4) MEM32(pf + k) = 0;
        MEM32(pf + 0x00) = 32;                     /* dwSize */
        MEM32(pf + 0x04) = 0x00000400u             /* DDPF_ZBUFFER */
                         | (zf[i].sbits ? 0x00004000u : 0u); /* DDPF_STENCILBUFFER */
        MEM32(pf + 0x0C) = zf[i].zbits;            /* dwZBufferBitDepth */
        MEM32(pf + 0x10) = zf[i].sbits;            /* dwStencilBitDepth */
        MEM32(pf + 0x14) = zf[i].zmask;            /* dwZBitMask */
        MEM32(pf + 0x18) = zf[i].smask;            /* dwStencilBitMask */

        uint32_t save = g_esp, save_fn = g_cur_func;
        PUSH32(g_esp, ctx);
        PUSH32(g_esp, pf);
        PUSH32(g_esp, RECOMP_RETADDR);
        f();
        g_cur_func = save_fn;
        if (g_esp != save) g_esp = save;
        if (g_eax == 0) break;                     /* D3DENUMRET_CANCEL */
    }
    fprintf(stderr, "[d3d] EnumZBufferFormats -> %u formats offered\n",
            (unsigned)(sizeof zf / sizeof zf[0]));
    RET(DD_OK); STDRET(4);
}
static void d3d_EvictManagedTextures(void) { RET(DD_OK); STDRET(1); }

/* ------------------------------------------------- IDirect3DDevice7
 *
 * 49 methods, and the purge count of every one of them is a fact about the DX7
 * headers rather than a guess -- which matters, because getting SetDisplayMode
 * wrong by two arguments was enough to hand CUtilityDevice::SelectRenderer a
 * null `this` several calls later. So the table below carries the argument
 * count next to each name.
 *
 * The state setters remember what they were given and the getters hand it
 * back. That is not politeness: RE3D reads back the viewport and the render
 * states it set, and a getter that leaves the caller's struct alone gives it
 * whatever was on the stack.
 *
 * ponytail: no rasterisation. Clear() really does clear the render target,
 * because that is the one drawing operation whose semantics fit in five lines
 * and it is what makes a frame visibly change; the DrawPrimitive family
 * accepts its vertices and counts them. Transform, light and material state is
 * stored and never used. Rasterising is the next job and it is a big one --
 * this is the layer that has to exist first so the game gets that far.
 */
#define D3DDEV_SLOTS 49

#define D3D_MAXRS      256      /* render states the game may set */
#define D3D_MAXSTAGE   8
#define D3D_MAXTSS     32
#define D3D_MAXLIGHT   16

static uint32_t g_d3d_rs[D3D_MAXRS] = {
    [D3DRENDERSTATE_TEXTUREPERSPECTIVE] = TRUE,
    [D3DRENDERSTATE_CLIPPING] = TRUE,
    [D3DRENDERSTATE_FOGEND] = 0x3F800000u, /* 1.0f */
    [D3DRENDERSTATE_COLORVERTEX] = TRUE,
    [D3DRENDERSTATE_DIFFUSEMATERIALSOURCE] = D3DMCS_COLOR1,
};
static uint32_t g_d3d_tss[D3D_MAXSTAGE][D3D_MAXTSS];
static uint32_t texture_stage_value(uint32_t stage, uint32_t state) {
    uint32_t value = g_d3d_tss[stage][state];
    if (!value && (state == D3DTSS_ADDRESS || state == D3DTSS_ADDRESSU ||
                   state == D3DTSS_ADDRESSV))
        return D3DTADDRESS_WRAP;
    return value;
}

static raster_address_t raster_address(uint32_t value) {
    switch (value) {
    case D3DTADDRESS_WRAP: return RADDR_WRAP;
    case D3DTADDRESS_MIRROR: return RADDR_MIRROR;
    default: return RADDR_CLAMP;
    }
}
static uint32_t g_d3d_tex[D3D_MAXSTAGE];
static uint8_t  g_d3d_lighton[D3D_MAXLIGHT];
static D3DLIGHT7 g_d3d_lights[D3D_MAXLIGHT];
static float    g_d3d_xf[8][16];                /* world/view/projection/... */
static float    g_spatial_view[16];

int ddraw_audio_view_position(float position[3]) {
    const float* view = g_spatial_view;
    if (view[3] != 0 || view[7] != 0 || view[11] != 0 || view[15] != 1) return 0;
    for (unsigned i = 0; i < 3; ++i) {
        const float* axis = view + i * 4;
        for (unsigned j = 0; j <= i; ++j) {
            const float* other = view + j * 4;
            float dot = axis[0] * other[0] + axis[1] * other[1] + axis[2] * other[2];
            if (!isfinite(dot) || fabsf(dot - (i == j ? 1.0f : 0.0f)) > 0.001f) return 0;
        }
        position[i] = -(axis[0] * view[12] + axis[1] * view[13] + axis[2] * view[14]);
        if (!isfinite(position[i])) return 0;
    }
    return 1;
}

static void log_camera(unsigned frame, const char* event) {
    float p[3];
    if (g_camera_frame != frame || !ddraw_audio_view_position(p) ||
        !isfinite(g_camera_projection_y) || g_camera_projection_y <= 0) return;
    if (profile_views) {
        /* Desert skirmish uses X/Z for the ground and (0,0) at map center.
         * Publish the heading, never guest pointers, to the replay thread. */
        float fx=g_camera_forward[0], fz=g_camera_forward[2];
        float dot = -p[0]*fx - p[2]*fz;
        float cross = p[0]*fz - p[2]*fx;
        /* The desert replay coasts about 31 degrees after key-up.
         * Stop on the approach and validate the settled heading offline. */
        InterlockedExchange(&camera_release_turn, dot > 0 && cross < 0.63f*dot);
        float horizontal = sqrtf(fx*fx + fz*fz);
        if (horizontal > 0.01f && fabsf(cross) < horizontal*10000.0f)
            InterlockedExchange(&camera_lateral, (LONG)(cross/horizontal));
    }
    fprintf(stderr,"[camera] frame=%u event=%s position=%.3f,%.3f,%.3f forward=%.5f,%.5f,%.5f projection=%.6f\n",
            frame,event,p[0],p[1],p[2],g_camera_forward[0],g_camera_forward[1],
            g_camera_forward[2],g_camera_projection_y);
}
static uint32_t g_d3d_viewport[6];              /* x, y, w, h, minz, maxz */
static D3DCLIPSTATUS g_d3d_clip_status;
static raster_bounds_t g_d3d_bounds;

static void d3ddev_QueryInterface(void) {
    /* The game asks a device for IID_IDirect3DDevice7 to confirm what it has. */
    if (ARG(2)) MEM32(ARG(2)) = ARG(0);
    O_REF(ARG(0))++;
    RET(DD_OK); STDRET(3);
}

static void d3ddev_GetCaps(void) {
    /* The same description that was enumerated. A device whose caps differ
     * from the ones it was chosen for is how a renderer ends up asking for
     * something this layer never offered. */
    if (ARG(1) && g_d3d_devdesc)
        memcpy((void*)(uintptr_t)ADDR(ARG(1)),
               (void*)(uintptr_t)ADDR(g_d3d_devdesc), sizeof(D3DDEVICEDESC7));
    RET(DD_OK); STDRET(2);
}

/*
 * EnumTextureFormats(callback, context).
 *
 * The callback takes a DDPIXELFORMAT, and returning without calling it means
 * "this device can draw no textures", which is not an answer any renderer can
 * work with. Four formats: 565 opaque, 1555 and 4444 for alpha, and 8888.
 */
static void d3ddev_EnumTextureFormats(void) {
    uint32_t cb = ARG(1), ctx = ARG(2);
    recomp_func_t f = cb ? recomp_lookup(cb) : NULL;
    if (!f) { RET(DD_OK); STDRET(3); return; }

    static const struct { uint32_t flags, bits, r, g, b, a; } fmts[] = {
        {0x40,       16, 0xF800,     0x07E0,     0x001F,     0},           /* RGB 565  */
        {0x40|0x1,   16, 0x7C00,     0x03E0,     0x001F,     0x8000},      /* ARGB 1555 */
        {0x40|0x1,   16, 0x0F00,     0x00F0,     0x000F,     0xF000},      /* ARGB 4444 */
        {0x40,       32, 0x00FF0000, 0x0000FF00, 0x000000FF, 0},           /* RGB 888  */
        {0x40|0x1,   32, 0x00FF0000, 0x0000FF00, 0x000000FF, 0xFF000000},  /* ARGB 8888 */
    };
    uint32_t pf = crt_alloc(32);
    for (unsigned i = 0; i < sizeof fmts / sizeof fmts[0]; i++) {
        for (uint32_t k = 0; k < 32; k += 4) MEM32(pf + k) = 0;
        MEM32(pf + 0x00) = 32;               /* dwSize */
        MEM32(pf + 0x04) = fmts[i].flags;    /* DDPF_RGB | DDPF_ALPHAPIXELS */
        MEM32(pf + 0x0C) = fmts[i].bits;     /* dwRGBBitCount */
        MEM32(pf + 0x10) = fmts[i].r;
        MEM32(pf + 0x14) = fmts[i].g;
        MEM32(pf + 0x18) = fmts[i].b;
        MEM32(pf + 0x1C) = fmts[i].a;

        uint32_t save = g_esp, save_fn = g_cur_func;
        PUSH32(g_esp, ctx);
        PUSH32(g_esp, pf);
        PUSH32(g_esp, RECOMP_RETADDR);
        f();
        g_cur_func = save_fn;
        if (g_esp != save) g_esp = save;
        if (g_eax == 0) break;               /* D3DENUMRET_CANCEL */
    }
    RET(DD_OK); STDRET(3);
}

static void d3ddev_BeginScene(void) { RET(DD_OK); STDRET(1); }
static void d3ddev_EndScene(void)   { RET(DD_OK); STDRET(1); }

static void d3ddev_GetDirect3D(void) {
    if (ARG(1)) MEM32(ARG(1)) = obj_new(ddraw_d3d_vtable(), KIND_DD);
    RET(DD_OK); STDRET(2);
}
static void d3ddev_SetRenderTarget(void) {
    if (!ARG(1)) { RET(DDERR_INVALIDPARAMS); STDRET(3); return; }
    surface_bind(&g_d3d_rt, ARG(1));
    RET(DD_OK); STDRET(3);
}
static void d3ddev_GetRenderTarget(void) {
    if (!ARG(1)) { RET(DDERR_INVALIDPARAMS); STDRET(2); return; }
    MEM32(ARG(1)) = g_d3d_rt;
    if (g_d3d_rt) O_REF(g_d3d_rt)++;
    RET(DD_OK); STDRET(2);
}

static D3DRECT clear_bounds(uint32_t surface, const D3DRECT* requested) {
    LONG width = (LONG)O_W(surface), height = (LONG)O_H(surface);
    D3DRECT area = {0, 0, width, height};
    if (g_d3d_viewport[2] && g_d3d_viewport[3]) {
        uint64_t right = (uint64_t)g_d3d_viewport[0] + g_d3d_viewport[2];
        uint64_t bottom = (uint64_t)g_d3d_viewport[1] + g_d3d_viewport[3];
        area.x1 = g_d3d_viewport[0] < (uint32_t)width ? (LONG)g_d3d_viewport[0] : width;
        area.y1 = g_d3d_viewport[1] < (uint32_t)height ? (LONG)g_d3d_viewport[1] : height;
        if (right < (uint32_t)width) area.x2 = (LONG)right;
        if (bottom < (uint32_t)height) area.y2 = (LONG)bottom;
    }
    if (requested) {
        if (requested->x1 > area.x1) area.x1 = requested->x1;
        if (requested->y1 > area.y1) area.y1 = requested->y1;
        if (requested->x2 < area.x2) area.x2 = requested->x2;
        if (requested->y2 < area.y2) area.y2 = requested->y2;
    }
    return area;
}

static void clear_pixels(uint32_t surface, D3DRECT area, uint32_t value) {
    if (area.x1 >= area.x2 || area.y1 >= area.y2) return;
    uint8_t* base = (uint8_t*)(uintptr_t)ADDR(O_BITS(surface));
    uint32_t pitch = O_PITCH(surface);
    uint32_t bpp = O_BPP(surface);
    int full = !area.x1 && !area.y1 && (uint32_t)area.x2 == O_W(surface) &&
               (uint32_t)area.y2 == O_H(surface);
    sync_plane(surface,full);
    if (full && bpp == 16 && pitch == O_W(surface)*2) {
        size_t pixels = (size_t)O_W(surface)*O_H(surface);
        if ((uint8_t)value == (uint8_t)(value >> 8))
            memset(base,(uint8_t)value,pixels*2);
        else {
            uint32_t pair = (uint16_t)value * 0x10001u;
            for (size_t i=0; i<pixels/2; ++i) ((uint32_t*)base)[i] = pair;
            if (pixels&1) ((uint16_t*)base)[pixels-1] = (uint16_t)value;
        }
        return;
    }
    for (LONG y = area.y1; y < area.y2; y++) {
        uint8_t* row = base + (size_t)y * pitch;
        if (bpp == 16) {
            for (LONG x = area.x1; x < area.x2; x++) ((uint16_t*)row)[x] = (uint16_t)value;
        } else if (bpp == 32) {
            for (LONG x = area.x1; x < area.x2; x++) ((uint32_t*)row)[x] = value;
        }
    }
}

/* Direct3D 7 uses target-space rectangles clipped to the current viewport.
 * A zero rectangle count clears the entire viewport. */
static void d3ddev_Clear(void) {
    uint32_t count = ARG(1), rects = ARG(2), flags = ARG(3), colour = ARG(4);
    uint32_t target = g_d3d_rt;
    uint32_t depth = target ? O_ATTACH(target) : 0;
    int clear_target = (flags & D3DCLEAR_TARGET) && target && O_BITS(target);
    int clear_depth = (flags & D3DCLEAR_ZBUFFER) && depth && O_BITS(depth) &&
                      (O_CAPS(depth) & DDSCAPS_ZBUFFER) && O_BPP(depth) == 16;
    if (count && (!rects || (uint64_t)rects + (uint64_t)count * sizeof(D3DRECT) > (UINT64_C(1) << 32))) {
        RET(DDERR_INVALIDPARAMS); STDRET(7); return;
    }
    uint32_t target_value = colour;
    if (clear_target && O_BPP(target) == 16)
        target_value = ((colour >> 8) & 0xF800u) | ((colour >> 5) & 0x07E0u) | ((colour >> 3) & 0x001Fu);
    uint32_t depth_value = 0;
    if (clear_depth) {
        uint32_t depth_bits = ARG(5);
        float dz;
        memcpy(&dz, &depth_bits, sizeof dz);
        depth_value = (uint32_t)(fminf(1.0f, fmaxf(0.0f, dz)) * 65535.0f + 0.5f);
    }

    if (tracking_gl_frame(g_presents + 1)) {
        flush_gl_deferred();
        int full_viewport = clear_target && !count &&
            !g_d3d_viewport[0] && !g_d3d_viewport[1] &&
            (!g_d3d_viewport[2] || g_d3d_viewport[2] == O_W(target)) &&
            (!g_d3d_viewport[3] || g_d3d_viewport[3] == O_H(target));
        if (!g_gl_capture_target && clear_depth && full_viewport) {
            g_gl_capture_target = target;
            g_gl_depth_target = depth;
            g_gl_capture_clear = colour;
            g_gl_capture_depth = (double)depth_value / 65535.0;
            g_gl_capture_full_clear = 1;
        } else if (flags == D3DCLEAR_TARGET && full_viewport &&
                   g_gl_capture_full_clear && !g_gl_capture_skipped &&
                   target == g_gl_capture_target && depth == g_gl_depth_target &&
                   !gl_frame_has_draws()) {
            /* The menu clears color again before drawing. Only the new
             * color survives, with depth still set by the initial clear. */
            g_gl_capture_clear = colour;
        } else {
            ++g_gl_capture_skipped;
        }
    }

    for (uint32_t i = 0; i < (count ? count : 1); i++) {
        D3DRECT rect;
        if (count) memcpy(&rect, (const void*)(uintptr_t)ADDR(rects + i * sizeof rect), sizeof rect);
        const D3DRECT* requested = count ? &rect : NULL;
        if (clear_depth) clear_pixels(depth, clear_bounds(depth, requested), depth_value);
        if (clear_target) {
            D3DRECT area = clear_bounds(target, requested);
            if (g_presents < DUMP_PRESENTS || (g_presents + 1) % 50 == 0) {
                for (unsigned j = 0; j < g_probe_count; j++) {
                    int x = g_probes[j].x, y = g_probes[j].y;
                    if (x < area.x1 || x >= area.x2 || y < area.y1 || y >= area.y2) continue;
                    fprintf(stderr, "[probe] clear before present#%u %06X at (%d,%d) surface=%08X caller=%08X\n",
                            g_presents + 1, colour & 0xFFFFFFu, x, y, target, g_cur_func);
                }
            }
            clear_pixels(target, area, target_value);
        }
    }
    RET(DD_OK); STDRET(7);
}

static void d3ddev_SetTransform(void) {
    uint32_t st = ARG(1), m = ARG(2);
    static unsigned texture_transforms;
    if (g_trace_menu_uv && st == D3DTRANSFORMSTATE_TEXTURE0 && m &&
        texture_transforms < 8) {
        float matrix[16];
        memcpy(matrix, (const void*)(uintptr_t)ADDR(m), sizeof matrix);
        ++texture_transforms;
        fprintf(stderr, "[menu-uv] SetTransform(TEXTURE0) from %08X present=%u:",
                g_cur_func, g_presents);
        for (unsigned i = 0; i < 16; ++i) fprintf(stderr, " %.7g", matrix[i]);
        fputc('\n', stderr);
    }
    if (m && st < 8)
        memcpy(g_d3d_xf[st], (void*)(uintptr_t)ADDR(m), 64);
    RET(DD_OK); STDRET(3);
}
static void d3ddev_GetTransform(void) {
    uint32_t st = ARG(1), m = ARG(2);
    if (m && st < 8)
        memcpy((void*)(uintptr_t)ADDR(m), g_d3d_xf[st], 64);
    RET(DD_OK); STDRET(3);
}
static void d3ddev_MultiplyTransform(void) { RET(DD_OK); STDRET(3); }

static void d3ddev_SetViewport(void) {
    uint32_t v = ARG(1);
    if (v) for (int i = 0; i < 6; i++) g_d3d_viewport[i] = MEM32(v + i * 4);
    RET(DD_OK); STDRET(2);
}
static void d3ddev_GetViewport(void) {
    uint32_t v = ARG(1);
    if (v) for (int i = 0; i < 6; i++) MEM32(v + i * 4) = g_d3d_viewport[i];
    RET(DD_OK); STDRET(2);
}

/*
 * D3DMATERIAL7: diffuse, ambient, specular and emissive, four floats each,
 * then power. The rasterizer uses the diffuse, ambient and emissive terms.
 */
static float g_d3d_mat[17] = {1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
static uint32_t g_d3d_mat_caller;
static uint32_t g_d3d_mat_entry, g_d3d_mat_index;
#define MAT_DIFFUSE  0
#define MAT_AMBIENT  4
#define MAT_EMISSIVE 12

static void d3ddev_GetMaterial(void) {
    /* The getter answers with what SetMaterial stored, because a getter that
     * leaves the struct alone gives the caller stack contents to multiply
     * colours by. */
    if (ARG(1))
        memcpy((void*)(uintptr_t)ADDR(ARG(1)), g_d3d_mat, sizeof g_d3d_mat);
    RET(DD_OK); STDRET(2);
}
static void d3ddev_SetLight(void) {
    uint32_t index = ARG(1), source = ARG(2);
    if (index < D3D_MAXLIGHT && source) {
        D3DLIGHT7* light = &g_d3d_lights[index];
        D3DLIGHTTYPE previous = light->dltType;
        memcpy(light, (const void*)(uintptr_t)ADDR(source), sizeof *light);
        if (g_probe_count && light->dltType != previous)
            fprintf(stderr, "[light] #%u type=%u direction=(%.3g,%.3g,%.3g) diffuse=(%.3g,%.3g,%.3g) ambient=(%.3g,%.3g,%.3g)\n",
                    index, (unsigned)light->dltType, light->dvDirection.x, light->dvDirection.y,
                    light->dvDirection.z, light->dcvDiffuse.r, light->dcvDiffuse.g,
                    light->dcvDiffuse.b, light->dcvAmbient.r, light->dcvAmbient.g, light->dcvAmbient.b);
    }
    RET(DD_OK); STDRET(3);
}
static void d3ddev_GetLight(void) {
    uint32_t index = ARG(1), output = ARG(2);
    if (output) {
        void* destination = (void*)(uintptr_t)ADDR(output);
        if (index < D3D_MAXLIGHT) memcpy(destination, &g_d3d_lights[index], sizeof(D3DLIGHT7));
        else memset(destination, 0, sizeof(D3DLIGHT7));
    }
    RET(DD_OK); STDRET(3);
}

/*
 * State blocks, which were a no-op and should not have been.
 *
 * Between BeginStateBlock and EndStateBlock, Direct3D RECORDS state-setting
 * calls instead of applying them; ApplyStateBlock applies the recorded set.
 * With recording unimplemented, every state in every block was applied the
 * moment it was recorded and never applied again after that -- so the live
 * device state was whatever the last block to be BUILT had wanted, at every
 * draw, for the rest of the run. That is why the front end's 2D draws were
 * seen with ALPHATESTENABLE on and a GREATER/0 test they never asked for,
 * which discarded every glyph whose vertex alpha was zero -- which is all of
 * them, because 2D vertices are drawn with blending off and the alpha is not
 * meant to be read at all.
 *
 * The game builds its blocks with Begin/End and replays them with Apply, and
 * calls neither CreateStateBlock nor CaptureStateBlock.
 *
 * The block records render state, texture-stage state, texture bindings and
 * the final material. Transform and light updates still apply immediately.
 * CaptureStateBlock re-records nothing.
 */
#define SB_MAX      64      /* blocks; the front end builds about a dozen */
#define SB_ENTRIES  512     /* recorded calls in one block */

enum { SB_RS = 1, SB_TSS, SB_TEX };

static struct { uint8_t kind; uint32_t a, b, c; } g_sb[SB_MAX][SB_ENTRIES];
static struct { int recorded; uint32_t caller, entry, index; float value[17]; } g_sb_material[SB_MAX];
static unsigned g_sb_n[SB_MAX];
static unsigned g_sb_rec;               /* 1 + block index while recording */

static void d3ddev_SetMaterial(void) {
    uint32_t material = ARG(1);
    if (material) {
        const void* input = (const void*)(uintptr_t)ADDR(material);
        /* The pinned guest's material selector holds the source record in
         * EDI and its table index in EBX when it calls SetMaterial. */
        uint32_t entry = 0, material_index = 0;
        if (g_probe_count && g_cur_func == 0x0077C940u) {
            entry = g_edi;
            material_index = g_ebx;
        }
        if (g_sb_rec) {
            unsigned index = g_sb_rec - 1;
            memcpy(g_sb_material[index].value, input, sizeof g_d3d_mat);
            g_sb_material[index].recorded = 1;
            g_sb_material[index].caller = g_cur_func;
            g_sb_material[index].entry = entry;
            g_sb_material[index].index = material_index;
            if (g_probe_count)
                fprintf(stderr, "[probe] recorded material block=%u caller=%08X\n", g_sb_rec, g_cur_func);
        } else {
            memcpy(g_d3d_mat, input, sizeof g_d3d_mat);
            g_d3d_mat_caller = g_cur_func;
            g_d3d_mat_entry = entry;
            g_d3d_mat_index = material_index;
        }
    }
    RET(DD_OK); STDRET(2);
}

static void sb_set(uint8_t kind, uint32_t a, uint32_t b, uint32_t c) {
    switch (kind) {
    case SB_RS:  if (a < D3D_MAXRS) g_d3d_rs[a] = b; break;
    case SB_TSS:
        if (a < D3D_MAXSTAGE && b < D3D_MAXTSS) {
            g_d3d_tss[a][b] = c;
            if (b == D3DTSS_ADDRESS) {
                g_d3d_tss[a][D3DTSS_ADDRESSU] = c;
                g_d3d_tss[a][D3DTSS_ADDRESSV] = c;
            }
        }
        break;
    case SB_TEX: if (a < D3D_MAXSTAGE) surface_bind(&g_d3d_tex[a], b); break;
    }
}

/* Returns 1 when the call was recorded and must NOT be applied. */
static int sb_record(uint8_t kind, uint32_t a, uint32_t b, uint32_t c) {
    if (!g_sb_rec) return 0;
    unsigned i = g_sb_rec - 1;
    if (g_sb_n[i] < SB_ENTRIES) {
        g_sb[i][g_sb_n[i]].kind = kind;
        g_sb[i][g_sb_n[i]].a = a;
        g_sb[i][g_sb_n[i]].b = b;
        g_sb[i][g_sb_n[i]].c = c;
        if (kind == SB_TEX && b) O_REF(b)++;
        g_sb_n[i]++;
    }
    return 1;
}

static void d3ddev_SetRenderState(void) {
    if (!sb_record(SB_RS, ARG(1), ARG(2), 0))
        sb_set(SB_RS, ARG(1), ARG(2), 0);
    RET(DD_OK); STDRET(3);
}
#ifdef FOCOM_THREAD_CPU
#include "submit_device.h"
#endif
static void d3ddev_GetRenderState(void) {
    if (ARG(2)) MEM32(ARG(2)) = (ARG(1) < D3D_MAXRS) ? g_d3d_rs[ARG(1)] : 0;
    RET(DD_OK); STDRET(3);
}

static uint32_t g_sb_next = 1;          /* handles the game holds on to */

static void sb_clear(unsigned index) {
    for (unsigned k = 0; k < g_sb_n[index]; k++)
        if (g_sb[index][k].kind == SB_TEX) surface_release(g_sb[index][k].b);
    g_sb_n[index] = 0;
    g_sb_material[index].recorded = 0;
}

static void d3d_release_surfaces(void) {
    memset(g_spatial_view, 0, sizeof g_spatial_view);
    for (unsigned i = 0; i < D3D_MAXSTAGE; i++) surface_bind(&g_d3d_tex[i], 0);
    for (unsigned i = 0; i < SB_MAX; i++) sb_clear(i);
    g_sb_rec = 0;
    g_sb_next = 1;
    surface_bind(&g_d3d_rt, 0);
}

static void d3ddev_Release(void) {
    uint32_t device = ARG(0);
    uint32_t refs = --O_REF(device);
    if (!refs) {
        if (device == g_d3d_dev) {
            d3d_release_surfaces();
            g_d3d_dev = 0;
        }
        crt_release(device);
    }
    RET(refs); STDRET(1);
}

static void d3ddev_BeginStateBlock(void) {
    if (g_sb_next <= SB_MAX) {
        g_sb_rec = g_sb_next;
        g_sb_n[g_sb_rec - 1] = 0;
        g_sb_material[g_sb_rec - 1].recorded = 0;
    }
    RET(DD_OK); STDRET(1);
}
static void d3ddev_EndStateBlock(void) {
    if (ARG(1)) MEM32(ARG(1)) = g_sb_next;
    if (g_sb_rec) g_sb_next++;
    g_sb_rec = 0;
    RET(DD_OK); STDRET(2);
}
static void d3ddev_PreLoad(void) { RET(DD_OK); STDRET(2); }

/* ------------------------------------------------------- the DrawPrimitive
 * family, rasterised.
 *
 * raster.c does the triangles; this is the part that has to know where the
 * game's data is. Three things have to be assembled per batch:
 *
 *   the render target   the surface CreateDevice was given, whose bits are
 *                       ordinary target memory
 *   the texture         stage 0's surface, or none
 *   the transform       world * view * projection, needed only when the FVF
 *                       carries XYZ rather than XYZRHW
 *
 * Force Commander's front end calls DrawIndexedPrimitiveVB and nothing else so
 * far, but all four unstrided entry points are wired because the difference
 * between them is only where the vertices come from.
 *
 * ponytail: the strided entry points still only count. Their
 * D3DDRAWPRIMITIVESTRIDEDDATA is a separate pointer and stride per vertex
 * element, which needs its own gather loop; nothing has called them.
 */
static void rs_from_surface(rsurf_t* o, uint32_t s) {
    if (!s || !O_BITS(s)) { memset(o, 0, sizeof *o); return; }
    o->bits = (uint8_t*)(uintptr_t)ADDR(O_BITS(s));
    o->w = (int)O_W(s);
    o->h = (int)O_H(s);
    o->pitch = (int)O_PITCH(s);
    o->bpp = (int)O_BPP(s);
    o->pf = (int)O_PF(s);
}

static void prepare_lighting(raster_lighting_t* state, raster_light_t lights[D3D_MAXLIGHT]) {
    state->world = g_d3d_xf[D3DTRANSFORMSTATE_WORLD];
    state->lights = lights;
    state->count = 0;
    state->global_ambient = g_d3d_rs[D3DRENDERSTATE_AMBIENT];
    state->normalize_normals = g_d3d_rs[D3DRENDERSTATE_NORMALIZENORMALS] != FALSE;
    memcpy(state->diffuse, g_d3d_mat + MAT_DIFFUSE, sizeof state->diffuse);
    memcpy(state->ambient, g_d3d_mat + MAT_AMBIENT, sizeof state->ambient);
    memcpy(state->emissive, g_d3d_mat + MAT_EMISSIVE, sizeof state->emissive);
    state->diffuse_source = RMATERIAL_CONSTANT;
    state->ambient_source = RMATERIAL_CONSTANT;
    state->emissive_source = RMATERIAL_CONSTANT;
    if (g_d3d_rs[D3DRENDERSTATE_COLORVERTEX]) {
        state->diffuse_source = (raster_material_source_t)g_d3d_rs[D3DRENDERSTATE_DIFFUSEMATERIALSOURCE];
        state->ambient_source = (raster_material_source_t)g_d3d_rs[D3DRENDERSTATE_AMBIENTMATERIALSOURCE];
        state->emissive_source = (raster_material_source_t)g_d3d_rs[D3DRENDERSTATE_EMISSIVEMATERIALSOURCE];
    }
    for (unsigned i = 0; i < D3D_MAXLIGHT; i++) {
        const D3DLIGHT7* source = &g_d3d_lights[i];
        if (!g_d3d_lighton[i] || source->dltType < D3DLIGHT_POINT || source->dltType > D3DLIGHT_DIRECTIONAL)
            continue;
        raster_light_t* light = &lights[state->count++];
        light->type = (raster_light_type_t)source->dltType;
        memcpy(light->diffuse, &source->dcvDiffuse, sizeof light->diffuse);
        memcpy(light->ambient, &source->dcvAmbient, sizeof light->ambient);
        memcpy(light->position, &source->dvPosition, sizeof light->position);
        memcpy(light->direction, &source->dvDirection, sizeof light->direction);
        float x = light->direction[0], y = light->direction[1], z = light->direction[2];
        float length = sqrtf(x*x + y*y + z*z);
        if (length > 0.0f) for (unsigned k = 0; k < 3; k++) light->direction[k] /= length;
        light->range = source->dvRange;
        light->attenuation[0] = source->dvAttenuation0;
        light->attenuation[1] = source->dvAttenuation1;
        light->attenuation[2] = source->dvAttenuation2;
        light->inner_cos = cosf(source->dvTheta * 0.5f);
        light->outer_cos = cosf(source->dvPhi * 0.5f);
        light->falloff = source->dvFalloff;
    }
}

/* row-major 4x4 multiply, a then b */
static void mat_mul(float* o, const float* a, const float* b) {
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) {
            float v = 0.0f;
            for (int k = 0; k < 4; k++) v += a[r * 4 + k] * b[k * 4 + c];
            o[r * 4 + c] = v;
        }
}

/* Capture the glyph batches of one settled 640x480 opening-menu frame.
 * The line starting near (140,130) begins the capture. Textures can be tied
 * to the raw uploads printed by --dumpframe using their surface addresses.
 */
static void trace_menu_uv(uint32_t verts, uint32_t nvert, uint32_t indices,
                          uint32_t nidx, uint32_t tex, const float* wvp,
                          const int* vp, const rsurf_t* target) {
    enum { MAX_MENU_VERTICES = 80, MAX_MENU_DRAWS = 16 };
    static unsigned frame, calls;
    if (g_presents < 150 || (frame && frame != g_presents) ||
        calls >= MAX_MENU_DRAWS || target->w != 640 || target->h != 480 ||
        nvert < 4 || nvert > MAX_MENU_VERTICES || nidx > 120 || !indices ||
        !tex || O_W(tex) != 256 || O_H(tex) != 256) return;

    float screen[MAX_MENU_VERTICES][2];
    float left = 640.0f, top = 480.0f, bottom = 0.0f;
    const uint8_t* vertices = (const uint8_t*)(uintptr_t)ADDR(verts);
    for (uint32_t i = 0; i < nvert; ++i) {
        float p[3];
        memcpy(p, vertices + (size_t)i * 24, sizeof p);
        float clip_x = p[0]*wvp[0] + p[1]*wvp[4] + p[2]*wvp[8]  + wvp[12];
        float clip_y = p[0]*wvp[1] + p[1]*wvp[5] + p[2]*wvp[9]  + wvp[13];
        float clip_w = p[0]*wvp[3] + p[1]*wvp[7] + p[2]*wvp[11] + wvp[15];
        if (!(clip_w > 0.0001f)) return;
        float inv_w = 1.0f / clip_w;
        float x = vp[0] + (clip_x * inv_w * 0.5f + 0.5f) * (vp[2] ? vp[2] : 640);
        float y = vp[1] + (0.5f - clip_y * inv_w * 0.5f) * (vp[3] ? vp[3] : 480);
        screen[i][0] = x;
        screen[i][1] = y;
        if (x < left) left = x;
        if (y < top) top = y;
        if (y > bottom) bottom = y;
    }
    if (left < 125.0f || left > 240.0f || top < 120.0f || bottom > 305.0f ||
        (!frame && top > 138.0f)) return;
    frame = g_presents;

    const uint32_t* stage = g_d3d_tss[0];
    fprintf(stderr, "[menu-uv] present=%u draw=%u texture=%08X size=%ux%u"
                    " vertices=%u indices=%u tci=%u address=%u/%u"
                    " mag/min=%u/%u transform=%u alpha=%u(%02X,%02X)"
                    " compare=%u/%u z=%u/%u/%u\n",
            frame, ++calls, tex, O_W(tex), O_H(tex), nvert, nidx,
            stage[D3DTSS_TEXCOORDINDEX], stage[D3DTSS_ADDRESSU], stage[D3DTSS_ADDRESSV],
            stage[D3DTSS_MAGFILTER], stage[D3DTSS_MINFILTER], stage[D3DTSS_TEXTURETRANSFORMFLAGS],
            stage[D3DTSS_ALPHAOP], stage[D3DTSS_ALPHAARG1], stage[D3DTSS_ALPHAARG2],
            g_d3d_rs[25], g_d3d_rs[24], g_d3d_rs[7], g_d3d_rs[14], g_d3d_rs[23]);
    for (uint32_t i = 0; i < nvert; ++i) {
        const uint8_t* vertex = vertices + (size_t)i * 24;
        float uv[2];
        uint32_t diffuse;
        memcpy(uv, vertex + 16, sizeof uv);
        memcpy(&diffuse, vertex + 12, sizeof diffuse);
        fprintf(stderr, "[menu-uv]   v%u xy %.3f %.3f uv %.8f %.8f"
                        " texel %.3f %.3f diffuse=%08X\n",
                i, screen[i][0], screen[i][1], uv[0], uv[1],
                uv[0] * O_W(tex), uv[1] * O_H(tex), diffuse);
    }
    const uint16_t* order = (const uint16_t*)(uintptr_t)ADDR(indices);
    fputs("[menu-uv]   indices:", stderr);
    for (uint32_t i = 0; i < nidx; ++i) fprintf(stderr, " %u", (unsigned)order[i]);
    fputc('\n', stderr);
}

static int guest_texture_view(uint32_t surface, focom_texture_view* view);

/* Large battles exceed the old 768 draw slots. Keep the byte cap unchanged. */
#define GL_CAPTURE_BATCH_LIMIT 4096
#include "texture_watch.h"
#include "vertex_jobs.h"
#define GL_CAPTURE_BYTE_LIMIT ((size_t)128 * 1024 * 1024)

typedef struct {
    focom_render_draw batches[GL_CAPTURE_BATCH_LIMIT];
    focom_texture_view textures[GL_CAPTURE_BATCH_LIMIT];
    void* memory[GL_CAPTURE_BATCH_LIMIT];
    float matrices[GL_CAPTURE_BATCH_LIMIT][16];
    size_t snapshot_bytes;
    unsigned texture_hint[1024]; /* One-based, validated against the current frame. */
    unsigned count, present, attempts;
    int passed;
} guest_draw_probe;

static guest_draw_probe frame_probe;
static unsigned frame_batches(void) { return frame_probe.count; }

static int gl_frame_has_draws(void) { return frame_probe.count != 0; }

/* All captured pointers must remain stable through GL replay and any CPU
 * fallback. Grow only between frames. Overflow uses the per-draw heap path. */
static uint8_t* frame_storage;
static size_t frame_capacity, frame_used;

static void reset_frame_storage(int keep) {
    vertex_finish();
    vertex_queue.used = 0;
    for (unsigned i = 0; i < frame_probe.count; ++i)
        if (frame_probe.memory[i]) free(frame_probe.memory[i]);
    if (!keep) {
        free(frame_storage);
        frame_storage = NULL;
        frame_capacity = 0;
    } else if (frame_used > frame_capacity) {
        size_t capacity = 1024 * 1024;
        while (capacity < frame_used) capacity *= 2;
        if (capacity > GL_CAPTURE_BYTE_LIMIT) capacity = GL_CAPTURE_BYTE_LIMIT;
        if (capacity > frame_capacity) {
            uint8_t* storage = realloc(frame_storage, capacity);
            if (storage) {
                frame_storage = storage;
                frame_capacity = capacity;
            }
        }
    }
    frame_used = 0;
    frame_probe.count = 0;
    frame_probe.snapshot_bytes = 0;
}

typedef struct {
    rstate_t state;
    int prim;
    rsurf_t texture;
} deferred_draw;

static deferred_draw deferred_draws[GL_CAPTURE_BATCH_LIMIT];

static void flush_gl_deferred(void) {
    if (!g_gl_deferred_draws) return;
    vertex_finish();
    rsurf_t target, depth;
    rs_from_surface(&target, g_gl_capture_target);
    rs_from_surface(&depth, g_gl_depth_target);
    for (unsigned i = 0; i < g_gl_deferred_draws; ++i) {
        const deferred_draw* draw = &deferred_draws[i];
        const focom_render_draw* batch = &frame_probe.batches[i];
        g_d3d_pixels += raster_draw(&target, &depth, draw->texture.bits ? &draw->texture : NULL,
                                    draw->prim, batch->fvf, batch->vertices, (uint32_t)batch->vertex_count,
                                    batch->indices, (uint32_t)batch->index_count,
                                    batch->world_view_projection, batch->viewport, &draw->state);
    }
    g_gl_deferred_draws = 0;
}

static void store_gl_guest_pixels(const uint8_t* pixels, const uint16_t* depths) {
    rsurf_t color, depth;
    rs_from_surface(&color, g_gl_capture_target);
    rs_from_surface(&depth, g_gl_depth_target);
    for (int y = 0; y < color.h; ++y) {
        uint16_t* colors = (uint16_t*)(color.bits + (size_t)y * color.pitch);
        for (int x = 0; x < color.w; ++x, pixels += 4)
            colors[x] = (uint16_t)(((pixels[2] >> 3) << 11) | ((pixels[1] >> 2) << 5) | (pixels[0] >> 3));
        memcpy(depth.bits + (size_t)y * depth.pitch, depths + (size_t)y * color.w, (size_t)color.w * 2);
    }
}

static int finish_gl_frame(uint32_t surface, uint32_t* display, int pitch, uint8_t** window_image) {
    vertex_finish();

    static int unavailable;
    static unsigned shown;
    static unsigned deferred_frames;
    static unsigned deferred_without_window;
    static unsigned texture_uploads;
    static ULONGLONG first_shown_at;
    uint32_t width = O_W(surface), height = O_H(surface);
    size_t bytes = (size_t)width * height * 4;
    int capture = capturing_gl_frame(g_presents);
    int present = presenting_gl_frame(g_presents) && display && pitch == (int)width &&
                  !g_gl_capture_skipped;
    int deferred = g_gl_deferred_draws != 0 && !g_gl_capture_skipped;
    int written = 0;
    int displayed = 0;
    if ((present || deferred || (capture && g_dump_path)) && frame_probe.count && surface == g_gl_capture_target &&
        g_gl_capture_full_clear && bytes <= UINT32_MAX - 54) {
        unsigned scale = capture && g_dump_path ? g_gl_capture_scale : 1;
        unsigned window_scale = present && bytes <= (UINT32_MAX - 54) / g_gl_window_scale / g_gl_window_scale
                              ? g_gl_window_scale : 1;
        size_t window_bytes = bytes * window_scale * window_scale;
        unsigned uploads = 0;
        int need_guest_pixels = deferred || scale == 1;
        /* Visible frames can read directly into the host bitmap. Scaled ones
         * still use it for the guest-size color alongside the large image. */
        uint8_t* pixels = present ? (uint8_t*)display : NULL;
        if (!pixels && need_guest_pixels) pixels = malloc(bytes);
        uint8_t* large_pixels = window_scale > 1 ? malloc(window_bytes) : NULL;
        uint16_t* depths = NULL;
        if (!replay && !unavailable) {
            /* The first WGL context and shader compilation can take over a
             * second. They use only private host data on this render thread.
             * Publish the result and read frame data under the guest lock. */
            int release = mach_depth() == 1;
            unavailable = 1;
            if (release) mach_leave();
            focom_renderer* created = backend->create();
            if (release) mach_enter();
            replay = created;
            unavailable = !replay;
        }
        unsigned slot = retained[0].color || retained[0].depth ? 1 : 0;
        int available = !retained[slot].color && !retained[slot].depth;
        focom_display view;
        int direct = available && replay && !direct_failed && present && deferred &&
                     !capture && window_scale == 1 && g_present_every == 1 &&
                     O_PITCH(surface) == width*2 && O_PITCH(g_gl_depth_target) == width*2 &&
                     host_direct_view(&view);
        if (direct) {
            int dump = g_dump_path && (g_presents <= DUMP_PRESENTS || !(g_presents % 50));
            direct_frame = backend->submit(replay,frame_probe.batches,frame_probe.count,
                g_gl_capture_clear,g_gl_capture_depth,(focom_render_readback){
                    .slot=slot, .display=&view, .texture_uploads=&uploads,
                    .bgra=dump ? pixels : NULL, .bgra_bytes=bytes,
                    .metrics=g_log_fps ? &current_frame : NULL});
            if (direct_frame) {
                static unsigned shown_direct;
                if (++shown_direct == 1 || !(shown_direct%500))
                    fprintf(stderr,"[render] Direct GPU display #%u slot=%u frame=%u\n",shown_direct,slot,g_presents);
                retained[slot]=(retained_image){O_BITS(surface),O_BITS(g_gl_depth_target),(int)width,(int)height};
            } else {
                direct_failed=1;
                fprintf(stderr,"[render] Direct display unavailable, using window bitmap\n");
            }
        }
        if (!direct_frame && deferred) depths=malloc(bytes/2);
        if (direct_frame || (available && pixels && (window_scale == 1 || large_pixels) && (!deferred || depths) &&
            backend->submit(replay,frame_probe.batches,frame_probe.count,
                g_gl_capture_clear,g_gl_capture_depth,(focom_render_readback){
                    .slot=slot, .bgra=large_pixels ? large_pixels : pixels,
                    .bgra_bytes=window_bytes, .depth=depths, .depth_count=bytes/4,
                    .texture_uploads=&uploads, .scale=window_scale,
                    .metrics=g_log_fps ? &current_frame : NULL,
                    .guest_bgra=large_pixels ? pixels : NULL, .guest_bgra_bytes=bytes}))) {
            if (deferred) {
                if (!direct_frame) store_gl_guest_pixels(pixels,depths);
                g_gl_deferred_draws = 0;
                ++deferred_frames;
                if (!present) ++deferred_without_window;
                if (deferred_frames == 1 || g_presents % 50 == 0)
                    fprintf(stderr, "[gl40] Frame %u rasterised on GPU only: %u frames\n",
                            g_presents, deferred_frames);
                if (deferred_without_window && g_presents % 50 == 0)
                    fprintf(stderr, "[gl40] Frame %u rasterised without window update: %u GPU frames\n",
                            g_presents, deferred_without_window);
            }
            if (capture && g_dump_path && (scale == 1 || scale == window_scale)) {
                char path[512];
                int length = snprintf(path, sizeof path, "%s.%u.gl.bmp", g_dump_path, g_presents);
                written = length > 0 && length < sizeof path &&
                    write_render_bmp(path, width * scale, height * scale, scale == 1 ? pixels : large_pixels);
            }
            if (present) {
                *window_image = large_pixels;
                large_pixels = NULL;
                displayed = 1;
                ++shown;
                texture_uploads += uploads;
                ULONGLONG now = GetTickCount64();
                if (!first_shown_at) first_shown_at = now;
                if (shown == 1 || g_presents % 50 == 0) {
                    fprintf(stderr, "[gl40] Frame %u presented: %u batches, %u GPU frames shown\n",
                            g_presents, frame_probe.count, shown);
                    fprintf(stderr, "[gl40] Frame %u texture uploads: %u in frame, %u total at %llu ms\n",
                            g_presents, uploads, texture_uploads, (unsigned long long)(now - first_shown_at));
                }
            }
        }
        free(large_pixels);
        free(depths);
        if (!present) free(pixels);
        if (scale > 1 && !written && available && replay && bytes <= (UINT32_MAX - 54) / scale / scale) {
            size_t scaled_bytes = bytes * scale * scale;
            uint8_t* scaled = malloc(scaled_bytes);
            char path[512];
            int length = snprintf(path, sizeof path, "%s.%u.gl.bmp", g_dump_path, g_presents);
            written = scaled && length > 0 && length < sizeof path &&
                backend->submit(replay, frame_probe.batches, frame_probe.count,
                                       g_gl_capture_clear, g_gl_capture_depth,
                                       (focom_render_readback){.slot=slot,.bgra=scaled, .bgra_bytes=scaled_bytes, .scale=scale}) &&
                write_render_bmp(path, width * scale, height * scale, scaled);
            free(scaled);
        }
        if (scale > 1 && written)
            fprintf(stderr, "[gl40] Frame %u raster size %ux%u (guest %ux%u)\n",
                    g_presents, width * scale, height * scale, width, height);
    }
    flush_gl_deferred();
    if (capture)
        fprintf(stderr, "[gl40] Frame %u %s: %u batches, %u skipped\n", g_presents,
                written ? "capture written" : "capture failed", frame_probe.count, g_gl_capture_skipped);
    int keep = tracking_gl_frame(g_presents + 1);
    reset_frame_storage(keep);
    g_gl_capture_target = 0;
    g_gl_depth_target = 0;
    g_gl_capture_full_clear = 0;
    g_gl_capture_skipped = 0;
    if (!keep && !retained[0].color && !retained[0].depth && !retained[1].color && !retained[1].depth) {
        backend->destroy(replay);
        replay = NULL;
    }
    return displayed;
}

static void run_guest_draw_probe(guest_draw_probe* probe) {
    unsigned samples[3] = {0};
    int success = focom_gl40_probe_sequence(probe->batches, probe->count, samples, NULL);
    if (success) {
        unsigned total = 0;
        for (unsigned i = 0; i < probe->count; i++) total += samples[i];
        probe->passed = total != 0 && probe->count > 1;
        fprintf(stderr, "[gl40] Guest draw sequence frame=%u batches=%u samples=%u\n",
                probe->present, probe->count, total);
    } else {
        probe->passed = 1;
        fprintf(stderr, "[gl40] Guest draw failed frame=%u batches=%u\n", probe->present, probe->count);
    }
    for (unsigned i = 0; i < probe->count; i++) free(probe->memory[i]);
    probe->count = 0;
    probe->snapshot_bytes = 0;
    ++probe->attempts;
}

static void check_guest_draw(uint32_t target_id, uint32_t prim, uint32_t fvf, uint32_t verts, uint32_t nvert, uint32_t indices,
                             uint32_t nidx, uint32_t texture, const rsurf_t* target,
                             const float* wvp, const int* vp, const rstate_t* state, int frame) {
    static int enabled = -1;
    static guest_draw_probe probes[2];
    static const focom_render_primitive primitives[] = {
        [RP_LINELIST] = FOCOM_RENDER_LINES,
        [RP_LINESTRIP] = FOCOM_RENDER_LINE_STRIP,
        [RP_TRIANGLELIST] = FOCOM_RENDER_TRIANGLES,
        [RP_TRIANGLESTRIP] = FOCOM_RENDER_TRIANGLE_STRIP,
        [RP_TRIANGLEFAN] = FOCOM_RENDER_TRIANGLE_FAN,
    };
    if (enabled < 0) enabled = getenv("FOCOM_CHECK_GL_DRAWS") != NULL;
    if (!frame && (!enabled || g_presents < 100)) return;
    if (frame && !g_gl_capture_target) g_gl_capture_target = target_id;
    if ((!frame && (prim != RP_TRIANGLELIST || !indices || state->lighting || state->fog != RFOG_NONE)) ||
        prim < RP_LINELIST || prim > RP_TRIANGLEFAN ||
        (indices ? !nidx : nvert > UINT16_MAX + 1u) ||
        (frame && (target_id != g_gl_capture_target ||
                   texture == g_gl_capture_target || (texture && texture == g_gl_depth_target) ||
                   frame_probe.count >= sizeof frame_probe.batches / sizeof frame_probe.batches[0]))) {
        if (frame) ++g_gl_capture_skipped;
        return;
    }
    unsigned transformed = (fvf & RFVF_XYZRHW) != 0;
    guest_draw_probe* probe = frame ? &frame_probe : &probes[transformed];
    if (!frame && probe->count && probe->present != g_presents) run_guest_draw_probe(probe);
    if (probe->passed || probe->attempts >= 12) return;
    focom_texture_view view = {0};
    if (texture && !guest_texture_view(texture, &view)) {
        if (frame) ++g_gl_capture_skipped;
        return;
    }
    const focom_texture_view* saved_texture = NULL;
    unsigned key = (texture * 2654435761u) >> 22;
    if (texture) {
        unsigned i = probe->texture_hint[key];
        if (!i || i > probe->count || probe->batches[i-1].texture_id != texture) {
            /* Collisions must not increase the frame snapshot byte budget. */
            for (i=probe->count; i && probe->batches[i-1].texture_id != texture; --i) {}
        }
        if (i && frame && texture_reusable((unsigned)(probe->batches[i-1].texture - probe->textures),
                                           &view, probe->batches[i-1].texture, texture))
            saved_texture = probe->batches[i-1].texture;
        else if (i && focom_gl40_same_texture(&view,probe->batches[i-1].texture))
            saved_texture = probe->batches[i-1].texture;
    }
    unsigned entry = probe->count;
    if (!indices) nidx = nvert;
    size_t vertex_bytes = (size_t)nvert * raster_stride(fvf);
    size_t index_bytes = (size_t)nidx * sizeof(uint16_t);
    size_t color_bytes = state->lighting ? (size_t)nvert * sizeof(uint32_t) : 0;
    size_t fog_bytes = state->fog != RFOG_NONE ? (size_t)nvert * sizeof(float) : 0;
    size_t texture_bytes = saved_texture ? 0 : view.bytes;
    if (!vertex_bytes || vertex_bytes > SIZE_MAX - index_bytes ||
        color_bytes > SIZE_MAX - vertex_bytes - index_bytes ||
        fog_bytes > SIZE_MAX - vertex_bytes - index_bytes - color_bytes ||
        texture_bytes > SIZE_MAX - vertex_bytes - index_bytes - color_bytes - fog_bytes) {
        if (frame) ++g_gl_capture_skipped;
        return;
    }
    /* A later lock or release in the guest can change these buffers before
     * the frame ends. Keep the original contents and the transform. */
    size_t snapshot_bytes = color_bytes + fog_bytes + index_bytes + vertex_bytes + texture_bytes;
    if (frame && snapshot_bytes > GL_CAPTURE_BYTE_LIMIT - probe->snapshot_bytes) {
        ++g_gl_capture_skipped;
        return;
    }
    size_t aligned = frame ? (snapshot_bytes + 15) & ~(size_t)15 : 0;
    int pooled = frame && frame_used + aligned <= frame_capacity;
    uint8_t* copy = pooled ? frame_storage + frame_used : malloc(snapshot_bytes);
    if (!copy) { if (frame) ++g_gl_capture_skipped; return; }
    frame_used += aligned;
    float* fog_copy = (float*)(copy + color_bytes);
    uint8_t* index_copy = copy + color_bytes + fog_bytes;
    uint8_t* vertex_copy = index_copy + index_bytes;
    if (indices) {
        memcpy(index_copy, (const void*)(uintptr_t)ADDR(indices), index_bytes);
    } else {
        uint16_t* sequential = (uint16_t*)index_copy;
        for (uint32_t i = 0; i < nidx; ++i) sequential[i] = (uint16_t)i;
    }
    memcpy(vertex_copy, (const void*)(uintptr_t)ADDR(verts), vertex_bytes);
    if (!frame) {
        if (state->lighting) raster_light_vertices(state->lighting, fvf, vertex_copy, nvert, (uint32_t*)copy);
        if (fog_bytes) raster_fog_vertices(state, fvf, vertex_copy, nvert, fog_copy);
    }
    if (texture_bytes) {
        uint8_t* texels = vertex_copy + vertex_bytes;
        if (frame) texture_before_copy(entry, &view);
        memcpy(texels, view.pixels, view.bytes);
        view.pixels = texels;
        probe->textures[entry] = view;
        saved_texture = &probe->textures[entry];
    }
    memcpy(probe->matrices[entry], wvp, sizeof probe->matrices[entry]);
    probe->memory[entry] = pooled ? NULL : copy;
    probe->present = g_presents;
    probe->batches[entry] = (focom_render_draw){
        .fvf = fvf,
        .vertices = vertex_copy,
        .lit_argb = state->lighting ? (const uint32_t*)copy : NULL,
        .fog_visibility = fog_bytes ? fog_copy : NULL,
        .fog_rgb = state->fog_color,
        .primitive = primitives[prim],
        .vertex_bytes = vertex_bytes,
        .vertex_count = nvert,
        .indices = (const uint16_t*)index_copy,
        .index_count = nidx,
        .world_view_projection = probe->matrices[entry],
        .texture = saved_texture,
        .texture_id = texture,
        .target_width = target->w, .target_height = target->h,
        .viewport = {vp[0], vp[1], vp[2] ? vp[2] : target->w, vp[3] ? vp[3] : target->h},
        .depth_range = {state->viewport_depth ? state->viewport_depth[0] : 0.0f,
                        state->viewport_depth ? state->viewport_depth[1] : 1.0f},
        .linear_filter = state->linear_filter, .address_u = state->address_u, .address_v = state->address_v,
        .alpha_func = state->alpha_func, .alpha_ref = (int)state->alpha_ref,
        .modulate_alpha = state->modulate_vertex_alpha || state->lighting != NULL, .perspective_uv = state->perspective_uv,
        .z_test = state->z_test, .z_write = state->z_write, .z_func = state->z_func, .cull = state->cull,
        .blend = state->blend == RBLEND_ALPHA ? FOCOM_RENDER_ALPHA_BLEND :
                 state->blend == RBLEND_ADD ? FOCOM_RENDER_ADDITIVE : FOCOM_RENDER_OPAQUE,
    };
    if (frame && (color_bytes || fog_bytes)) {
        vertex_enqueue(state, fvf, vertex_copy, nvert, color_bytes ? (uint32_t*)copy : NULL,
                       fog_bytes ? fog_copy : NULL, &probe->batches[entry]);
    }
    probe->snapshot_bytes += snapshot_bytes;
    ++probe->count;
    if (texture) probe->texture_hint[key]=probe->count;
    if (!frame && probe->count == 3) run_guest_draw_probe(probe);
}

static void rasterise_draw(uint32_t prim, uint32_t fvf, uint32_t verts,
                          uint32_t nvert, uint32_t indices, uint32_t nidx, uint32_t flags) {
    g_d3d_prims++;
    uint32_t rt = g_d3d_rt ? g_d3d_rt : (g_primary ? O_BACK(g_primary) : 0);
    if (!rt || !verts || !nvert) return;
    sync_plane(rt,0);
    sync_plane(O_ATTACH(rt),0);
    sync_plane(g_d3d_tex[0],0);

    rsurf_t target, tex, zbuf;
    rs_from_surface(&target, rt);
    uint32_t texture = g_d3d_tss[0][D3DTSS_COLOROP] == D3DTOP_DISABLE ? 0 : g_d3d_tex[0];
    rs_from_surface(&tex, texture);
    /* The depth buffer is the surface the game attached to the render target;
     * DDSCAPS_ZBUFFER is 0x20000. */
    uint32_t zs = O_ATTACH(rt);
    rs_from_surface(&zbuf, (zs && (O_CAPS(zs) & 0x20000u)) ? zs : 0);
    if (!target.bits) return;

#ifdef RECOMP_TRACE
    if (prim == 2 && fvf == 0x142 && nvert == 8 && nidx == 24) {
        static unsigned samples;
        if (samples < 3 && getenv("FOCOM_TRACE_BOXES")) {
            ++samples;
            fprintf(stderr, "[box] frame=%u caller=%08X vertices=%08X indices=%08X texture=%08X colors=",
                    g_presents + 1, g_cur_func, verts, indices, texture);
            for (unsigned i = 0; i < 8; ++i) fprintf(stderr, " %08X", MEM32(verts + 24*i + 12));
            fputs("\n[box] history", stderr);
            for (unsigned i = 160; i; --i)
                fprintf(stderr, " %08X", g_enter_trace[(g_enter_idx-i) & (RECOMP_ENTER_SIZE-1)]);
            fputc('\n', stderr);
        }
    }
#endif

    /* The pixel state the game is actually using, on the first few draws.
     * Every one of these mattered: blend/src/dst said which blend mode to
     * implement, atest/afunc/aref said the front end relies on the alpha test,
     * and the texture stage ops said alpha comes from the texture. */
    { static struct {uint32_t prim, fvf;} seen[32]; static unsigned nf; int newf = 1;
      for (unsigned q = 0; q < nf; q++)
          if (seen[q].prim == prim && seen[q].fvf == fvf) newf = 0;
      if (newf && nf < 32) {
          seen[nf].prim = prim;
          seen[nf++].fvf = fvf;
          fprintf(stderr, "[d3d] draw prim=%u fvf=0x%X nv=%u ni=%u"
                          " tex=0x%08X/%ubpp/pf%u blend=%u src=%u dst=%u"
                          " atest=%u afunc=%u aref=%u cull=%u zen=%u zw=%u"
                          " zf=%u ckey=%u\n",
                  prim, fvf, nvert, nidx, g_d3d_tex[0],
                  g_d3d_tex[0] ? O_BPP(g_d3d_tex[0]) : 0,
                  g_d3d_tex[0] ? O_PF(g_d3d_tex[0]) : 0,
                  g_d3d_rs[27], g_d3d_rs[19], g_d3d_rs[20], g_d3d_rs[15],
                  g_d3d_rs[25], g_d3d_rs[24], g_d3d_rs[22], g_d3d_rs[7],
                  g_d3d_rs[14], g_d3d_rs[23], g_d3d_rs[41]);
          float fog_start, fog_end;
          memcpy(&fog_start, &g_d3d_rs[D3DRENDERSTATE_FOGSTART], sizeof fog_start);
          memcpy(&fog_end, &g_d3d_rs[D3DRENDERSTATE_FOGEND], sizeof fog_end);
          fprintf(stderr, "[d3d]   lighting=%u colorvertex=%u ambient=%08X"
                          " specular=%u shade=%u tfactor=%08X fog=%u/%u/%u color=%08X"
                          " start=%.4g end=%.4g range=%u\n",
                  g_d3d_rs[D3DRENDERSTATE_LIGHTING], g_d3d_rs[D3DRENDERSTATE_COLORVERTEX],
                  g_d3d_rs[D3DRENDERSTATE_AMBIENT], g_d3d_rs[D3DRENDERSTATE_SPECULARENABLE],
                  g_d3d_rs[D3DRENDERSTATE_SHADEMODE], g_d3d_rs[D3DRENDERSTATE_TEXTUREFACTOR],
                  g_d3d_rs[D3DRENDERSTATE_FOGENABLE], g_d3d_rs[D3DRENDERSTATE_FOGTABLEMODE],
                  g_d3d_rs[D3DRENDERSTATE_FOGVERTEXMODE], g_d3d_rs[D3DRENDERSTATE_FOGCOLOR],
                  fog_start, fog_end, g_d3d_rs[D3DRENDERSTATE_RANGEFOGENABLE]);
          /* D3DTSS_COLOROP 1, COLORARG1 2, COLORARG2 3, ALPHAOP 4,
           * ALPHAARG1 5, ALPHAARG2 6, TEXCOORDINDEX 11. The argument
           * encoding is DIFFUSE 0, CURRENT 1, TEXTURE 2, TFACTOR 3,
           * SPECULAR 4, with 0x10 COMPLEMENT and 0x20 ALPHAREPLICATE. */
          for (int sg = 0; sg < 2; sg++)
              fprintf(stderr, "[d3d]   stage%d colour %u(%02X,%02X)"
                              " alpha %u(%02X,%02X) tci=%u address=%u/%u\n", sg,
                      g_d3d_tss[sg][1], g_d3d_tss[sg][2], g_d3d_tss[sg][3],
                      g_d3d_tss[sg][4], g_d3d_tss[sg][5], g_d3d_tss[sg][6],
                      g_d3d_tss[sg][11], texture_stage_value(sg, D3DTSS_ADDRESSU),
                      texture_stage_value(sg, D3DTSS_ADDRESSV));
      } }

    /*
     * --vtxdump: the first few 2D batches, vertex by vertex.
     *
     * FVF 0x142 is XYZ | DIFFUSE | TEX1, stride 24: position at +0, diffuse at
     * +12, u and v at +16 and +20. Glyph quads are what this FVF draws, so
     * whether a text run's texture coordinates advance per glyph -- a font
     * atlas -- or repeat is the question the illegible text turns on.
     */
    if (g_vtxdump && (fvf == 0x142u || fvf == 0x144u)) {
        static unsigned vn;
        if (vn++ < 6) {
            uint32_t stv = raster_stride(fvf);
            uint32_t uvo = (fvf & 4u) ? 20 : 16;
            fprintf(stderr, "[vtx] fvf=0x%X stride=%u nv=%u ni=%u tex=%08X"
                            " %ux%u\n",
                    fvf, stv, nvert, nidx, g_d3d_tex[0],
                    g_d3d_tex[0] ? O_W(g_d3d_tex[0]) : 0,
                    g_d3d_tex[0] ? O_H(g_d3d_tex[0]) : 0);
            /* And the atlas itself, once per texture. Correct positions and
             * correct texture coordinates leave only the texture's CONTENT,
             * and a font sheet is something a person can look at. */
            if (g_d3d_tex[0]) {
                static uint32_t dumped[8];
                static unsigned nd;
                int fresh = 1;
                for (unsigned q = 0; q < nd; q++)
                    if (dumped[q] == g_d3d_tex[0]) fresh = 0;
                if (fresh && nd < 8) {
                    dumped[nd++] = g_d3d_tex[0];
                    char path[128];
                    snprintf(path, sizeof path, "work/font_%08X.bmp",
                             g_d3d_tex[0]);
                    ddraw_dump_surface(g_d3d_tex[0], path);
                    fprintf(stderr, "[vtx]   atlas -> %s\n", path);
                    /* And the ALPHA, replicated into grey. A font sheet is
                     * white RGB with the glyphs in its alpha channel, so the
                     * colour dump above is a blank page and says nothing. */
                    uint32_t tw = O_W(g_d3d_tex[0]), th = O_H(g_d3d_tex[0]);
                    uint32_t bits = O_BITS(g_d3d_tex[0]);
                    if (bits && tw && th && O_BPP(g_d3d_tex[0]) == 32) {
                        snprintf(path, sizeof path, "work/fonta_%08X.pgm",
                                 g_d3d_tex[0]);
                        FILE* f = fopen(path, "wb");
                        if (f) {
                            fprintf(f, "P5\n%u %u\n255\n", tw, th);
                            const uint8_t* src =
                                (const uint8_t*)(uintptr_t)ADDR(bits);
                            uint32_t pitch = O_PITCH(g_d3d_tex[0]);
                            for (uint32_t yy = 0; yy < th; yy++)
                                for (uint32_t xx = 0; xx < tw; xx++)
                                    fputc(src[yy * pitch + xx * 4 + 3], f);
                            fclose(f);
                            fprintf(stderr, "[vtx]   alpha -> %s\n", path);
                        }
                    }
                }
            }
            for (uint32_t k = 0; k < nvert && k < 12; k++) {
                const uint8_t* b = (const uint8_t*)(uintptr_t)ADDR(verts + k * stv);
                float x, y, u, uv;
                memcpy(&x, b, 4);
                memcpy(&y, b + 4, 4);
                memcpy(&u, b + uvo, 4);
                memcpy(&uv, b + uvo + 4, 4);
                fprintf(stderr, "[vtx]   v%-2u xy %9.2f %9.2f  uv %7.4f %7.4f"
                                "  dif %08X\n",
                        k, x, y, u, uv, MEM32(verts + k * stv + (uvo - 4)));
            }
        }
    }

    float wv[16], wvp[16];
    const float* projection = g_d3d_xf[D3DTRANSFORMSTATE_PROJECTION];
    if (g_capture_spatial_view && !(fvf & RFVF_XYZRHW) && projection[11] != 0 && projection[15] == 0) {
        memcpy(g_spatial_view, g_d3d_xf[D3DTRANSFORMSTATE_VIEW], sizeof g_spatial_view);
        g_camera_projection_y = projection[5];
        g_camera_frame = g_presents+1;
        for (int j=0; j<3; ++j)
            g_camera_forward[j] = g_spatial_view[4*j+2] * (projection[11] < 0 ? -1 : 1);
    }
    mat_mul(wv, g_d3d_xf[1], g_d3d_xf[2]);      /* world * view */
    mat_mul(wvp, wv, g_d3d_xf[3]);              /* ... * projection */

    int vp[4] = {(int)g_d3d_viewport[0], (int)g_d3d_viewport[1],
                 (int)g_d3d_viewport[2], (int)g_d3d_viewport[3]};

    /* The guest projects into one fixed 4:3 logical space, even with a
     * wide DirectDraw target. Keep its original coordinates for picking.
     * Scale clip X (including the translation) on the way to the raster.
     * Perspective then gains horizontal coverage, orthographic UI keeps
     * its original proportions around the centre of the output. */
    if (focom_mode.horizontal > 1.0f && target.w == focom_mode.width &&
        target.h == focom_mode.height && !(fvf & RFVF_XYZRHW)) {
        /* Menu decorations use their own 5.0 x 6.666... perspective.
         * Crop them at the original edges, including during transitions.
         * After the world pass, cursor and selection overlays may cross
         * either edge of the HUD so retain the larger viewport. */
        int perspective = projection[11] != 0 && projection[15] == 0;
        int menu = perspective && fabsf(projection[0] - 5.0f) < 0.001f &&
                   fabsf(projection[5] - 20.0f/3.0f) < 0.001f;
        if (perspective && !menu) wide_scene = 1;
        if ((!wide_scene || menu) && !vp[0] && vp[2] == target.w) {
            vp[2] = focom_canvas_width(target.w, target.h);
            vp[0] = (target.w - vp[2]) / 2;
        } else {
            for (int j = 0; j < 16; j += 4) wvp[j] /= focom_mode.horizontal;
        }
    }
    if (g_trace_menu_uv && fvf == 0x142u)
        trace_menu_uv(verts, nvert, indices, nidx, g_d3d_tex[0], wvp, vp, &target);

    /* D3DRENDERSTATE_ALPHABLENDENABLE 27, SRCBLEND 19, DESTBLEND 20,
     * ALPHATESTENABLE 15, ALPHAFUNC 25, ALPHAREF 24. D3DBLEND_SRCALPHA is 5
     * and INVSRCALPHA is 6; D3DCMP_GREATER is 5, which with a reference of 0
     * is "draw anything that is not fully transparent". ZENABLE is 7,
     * ZWRITEENABLE 14, ZFUNC 23. */
    rstate_t st = {0};
    st.blend = RBLEND_OPAQUE;
    if (g_d3d_rs[D3DRENDERSTATE_ALPHABLENDENABLE]) {
        uint32_t src = g_d3d_rs[D3DRENDERSTATE_SRCBLEND];
        uint32_t dst = g_d3d_rs[D3DRENDERSTATE_DESTBLEND];
        if (src == D3DBLEND_SRCALPHA && dst == D3DBLEND_INVSRCALPHA)
            st.blend = RBLEND_ALPHA;
        else if (src == D3DBLEND_ONE && dst == D3DBLEND_ONE)
            st.blend = RBLEND_ADD;
    }
    st.alpha_func = g_d3d_rs[D3DRENDERSTATE_ALPHATESTENABLE]
                  ? (int)g_d3d_rs[D3DRENDERSTATE_ALPHAFUNC] : 0;
    st.modulate_vertex_alpha = g_d3d_tss[0][D3DTSS_COLOROP] != D3DTOP_DISABLE &&
                               g_d3d_tss[0][D3DTSS_ALPHAOP] == D3DTOP_MODULATE &&
                               g_d3d_tss[0][D3DTSS_ALPHAARG1] == D3DTA_TEXTURE &&
                               (g_d3d_tss[0][D3DTSS_ALPHAARG2] == D3DTA_CURRENT ||
                                g_d3d_tss[0][D3DTSS_ALPHAARG2] == D3DTA_DIFFUSE);
    st.alpha_ref = g_d3d_rs[D3DRENDERSTATE_ALPHAREF] & 0xFF;
    st.z_test = (g_d3d_rs[7] != 0);
    st.z_write = (g_d3d_rs[14] != 0);
    st.z_func = g_d3d_rs[23] ? (int)g_d3d_rs[23] : 4;
    float viewport_depth[2];
    memcpy(viewport_depth, g_d3d_viewport + 4, sizeof viewport_depth);
    st.viewport_depth = vp[2] && vp[3] ? viewport_depth : NULL;
    st.cull = (raster_cull_t)g_d3d_rs[D3DRENDERSTATE_CULLMODE];
    st.bounds = (g_d3d_clip_status.dwFlags & D3DCLIPSTATUS_EXTENTS2) &&
                !(flags & D3DDP_DONOTUPDATEEXTENTS) ? &g_d3d_bounds : NULL;
    st.clip_depth = g_d3d_rs[D3DRENDERSTATE_CLIPPING] != FALSE;
    st.address_u = raster_address(texture_stage_value(0, D3DTSS_ADDRESSU));
    st.address_v = raster_address(texture_stage_value(0, D3DTSS_ADDRESSV));
    st.linear_filter = g_d3d_tss[0][D3DTSS_MAGFILTER] == D3DTFG_LINEAR &&
                       g_d3d_tss[0][D3DTSS_MINFILTER] == D3DTFN_LINEAR;
    st.perspective_uv = g_d3d_rs[D3DRENDERSTATE_TEXTUREPERSPECTIVE] != FALSE;
    raster_lighting_t lighting;
    raster_light_t lights[D3D_MAXLIGHT];
    st.lighting = NULL;
    if (g_d3d_rs[D3DRENDERSTATE_LIGHTING] && (fvf & RFVF_NORMAL) && !(fvf & RFVF_XYZRHW)) {
        prepare_lighting(&lighting, lights);
        st.lighting = &lighting;
    }
    st.fog = RFOG_NONE;
    st.fog_view = wv;
    memcpy(&st.fog_start, &g_d3d_rs[D3DRENDERSTATE_FOGSTART], sizeof st.fog_start);
    memcpy(&st.fog_end, &g_d3d_rs[D3DRENDERSTATE_FOGEND], sizeof st.fog_end);
    st.fog_color = g_d3d_rs[D3DRENDERSTATE_FOGCOLOR];
    if (g_d3d_rs[D3DRENDERSTATE_FOGENABLE] &&
        g_d3d_rs[D3DRENDERSTATE_FOGTABLEMODE] == D3DFOG_NONE) {
        if (fvf & RFVF_XYZRHW) st.fog = RFOG_SPECULAR_ALPHA;
        else if (g_d3d_rs[D3DRENDERSTATE_FOGVERTEXMODE] == D3DFOG_LINEAR)
            st.fog = !g_depth_fog && g_d3d_rs[D3DRENDERSTATE_RANGEFOGENABLE]
                   ? RFOG_LINEAR_RANGE : RFOG_LINEAR_DEPTH;
    }

    /*
     * --uimap: every distinct UI rectangle the run ever draws, once each.
     *
     * A 2D batch's transformed bounding box IS its hot rectangle, near enough
     * to aim at, and the draws know where the buttons are even when the text
     * is not legible -- which it is not, on the pages past the first. Printing
     * each new rectangle as it appears turns one run with a click chain into
     * the layout of every page it passed through, interleaved with the
     * [click] lines that caused them.
     *
     * Deduped on the rectangle quantised to two pixels, because the same
     * button is redrawn every frame and a glyph run wobbles by a fraction.
     */
    if (g_uimap && (fvf & 0x40u)) {
        uint32_t stv = raster_stride(fvf);
        float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
        for (uint32_t k = 0; k < nvert; k++) {
            const float* f = (const float*)(uintptr_t)ADDR(verts + k * stv);
            float ox, oy, ow;
            if (fvf & 0x4u) { ox = f[0]; oy = f[1]; }
            else {
                ox = f[0]*wvp[0] + f[1]*wvp[4] + f[2]*wvp[8]  + wvp[12];
                oy = f[0]*wvp[1] + f[1]*wvp[5] + f[2]*wvp[9]  + wvp[13];
                ow = f[0]*wvp[3] + f[1]*wvp[7] + f[2]*wvp[11] + wvp[15];
                if (ow <= 0.0001f) continue;
                ox = (ox / ow * 0.5f + 0.5f) * (float)vp[2];
                oy = (0.5f - oy / ow * 0.5f) * (float)vp[3];
            }
            if (ox < x0) x0 = ox;
            if (ox > x1) x1 = ox;
            if (oy < y0) y0 = oy;
            if (oy > y1) y1 = oy;
        }
        static uint32_t seen[512];
        static unsigned seen_n, seen_epoch;
        if (x1 > x0 + 3.0f && y1 > y0 + 3.0f && x0 > -100.0f && y0 > -100.0f) {
            uint32_t key = ((((uint32_t)(int)(x0 / 2) & 0x1FFu)) << 23)
                         | ((((uint32_t)(int)(y0 / 2) & 0x1FFu)) << 14)
                         | ((((uint32_t)(int)((x1 - x0) / 2) & 0x7Fu)) << 7)
                         |   (((uint32_t)(int)((y1 - y0) / 2) & 0x7Fu));
            /* Reset by the clicker before each click, so a page whose rows
             * land on the same four y values as the last one still prints:
             * a global dedupe hid every item of every page after the first. */
            if (g_uimap_epoch != seen_epoch) { seen_epoch = g_uimap_epoch; seen_n = 0; }
            int fresh = 1;
            for (unsigned k = 0; k < seen_n; k++)
                if (seen[k] == key) { fresh = 0; break; }
            if (fresh && seen_n < 512) {
                seen[seen_n++] = key;
                fprintf(stderr, "[uimap] %3.0f,%3.0f %3.0fx%2.0f  centre"
                                " %3.0f,%3.0f  nv=%u\n",
                        x0, y0, x1 - x0, y1 - y0,
                        (x0 + x1) / 2.0f, (y0 + y1) / 2.0f, nvert);
            }
        }
    }

    uint32_t was[DRAW_PROBE_LIMIT];
    unsigned queued = frame_probe.count;
    unsigned next = g_presents + 1;
    int capture = capturing_gl_frame(next);
    int track_present = presenting_gl_frame(next) && !g_gl_capture_skipped && g_gl_capture_full_clear;
    int defer = track_present && !capture && !g_probe_count && g_gl_deferred_draws == queued &&
        target.bpp == 16 &&
        (target.pf == RPF_RGB565 || target.pf == RPF_UNKNOWN) &&
        zbuf.bits && zs == g_gl_depth_target &&
        target.w == zbuf.w && target.h == zbuf.h &&
        target.w == host_width() && target.h == host_height();
    int frame = capture || (track_present && (defer || updating_window(next)));
    check_guest_draw(rt, prim, fvf, verts, nvert, indices, nidx, texture, &target, wvp, vp, &st, frame);
    if (defer && frame_probe.count == queued + 1 && !g_gl_capture_skipped) {
        const focom_render_draw* batch = &frame_probe.batches[queued];
        deferred_draw* draw = &deferred_draws[queued];
        *draw = (deferred_draw){.state=st, .prim=(int)prim, .texture=tex};
        draw->state.bounds = NULL;
        draw->state.lighting = NULL;
        draw->state.fog_view = NULL;
        draw->state.viewport_depth = batch->depth_range;
        draw->state.modulate_vertex_alpha = batch->modulate_alpha;
        draw->state.evaluated_diffuse = batch->lit_argb;
        draw->state.evaluated_fog = batch->fog_visibility;
        draw->texture.bits = batch->texture ? (uint8_t*)batch->texture->pixels : NULL;
        ++g_gl_deferred_draws;
        if (st.bounds) {
            rstate_t bounds = {.bounds=st.bounds, .clip_depth=st.clip_depth, .bounds_only=1};
            bounds.viewport_depth = st.viewport_depth;
            raster_draw(&target, NULL, NULL, (int)prim, fvf, batch->vertices, nvert,
                        batch->indices, (uint32_t)batch->index_count, wvp, vp, &bounds);
        }
        return;
    }
    flush_gl_deferred();
    for (unsigned i = 0; i < g_probe_count; i++)
        was[i] = raster_peek(&target, g_probes[i].x, g_probes[i].y);
    g_d3d_pixels += raster_draw(&target, zbuf.bits ? &zbuf : NULL,
                                tex.bits ? &tex : NULL, (int)prim,
                                fvf, (const uint8_t*)(uintptr_t)ADDR(verts),
                                nvert,
                                indices ? (const uint16_t*)(uintptr_t)ADDR(indices)
                                        : NULL,
                                nidx, wvp, vp, &st);
    int fog_reported = 0;
    for (unsigned i = 0; i < g_probe_count; i++) {
        int x = g_probes[i].x, y = g_probes[i].y;
        uint32_t now = raster_peek(&target, x, y);
        if (now != was[i]) {
            uint32_t diffuse = 0xFFFFFFFFu;
            if (fvf & RFVF_DIFFUSE) {
                uint32_t offset = (fvf & RFVF_XYZRHW ? 16u : 12u) + (fvf & RFVF_NORMAL ? 12u : 0u);
                diffuse = MEM32(verts + offset);
            }
            static int reported_untextured_material;
            if (!reported_untextured_material && g_d3d_rs[D3DRENDERSTATE_LIGHTING] &&
                g_d3d_tss[0][D3DTSS_COLOROP] == D3DTOP_DISABLE) {
                reported_untextured_material = 1;
                fprintf(stderr, "[light] untextured diffuse=(%.3g,%.3g,%.3g,%.3g) ambient=(%.3g,%.3g,%.3g) emissive=(%.3g,%.3g,%.3g) global=%08X\n",
                        g_d3d_mat[0], g_d3d_mat[1], g_d3d_mat[2], g_d3d_mat[3],
                        g_d3d_mat[4], g_d3d_mat[5], g_d3d_mat[6], g_d3d_mat[12],
                        g_d3d_mat[13], g_d3d_mat[14], g_d3d_rs[D3DRENDERSTATE_AMBIENT]);
            }
            fprintf(stderr, "[probe] prim#%u before present#%u %06X->%06X at (%d,%d) fvf=0x%X nv=%u"
                            " tex=0x%08X blend=%u/%u/%u atest=%u/%u alpha=%u(%02X,%02X) zen=%u zw=%u"
                            " zf=%u cull=%u lighting=%u diffuse=%08X filter=%u/%u fog=%u/%06X/%.4g/%.4g caller=%08X\n",
                    g_d3d_prims, g_presents + 1, was[i], now, x, y, fvf, nvert, texture,
                    g_d3d_rs[D3DRENDERSTATE_ALPHABLENDENABLE],
                    g_d3d_rs[D3DRENDERSTATE_SRCBLEND], g_d3d_rs[D3DRENDERSTATE_DESTBLEND],
                    st.alpha_func != 0 && st.alpha_func != D3DCMP_ALWAYS, st.alpha_ref,
                    g_d3d_tss[0][D3DTSS_ALPHAOP], g_d3d_tss[0][D3DTSS_ALPHAARG1],
                    g_d3d_tss[0][D3DTSS_ALPHAARG2],
                    st.z_test, st.z_write, st.z_func, (unsigned)st.cull, g_d3d_rs[137], diffuse,
                    g_d3d_tss[0][D3DTSS_MAGFILTER], g_d3d_tss[0][D3DTSS_MINFILTER],
                    (unsigned)st.fog, st.fog_color & 0xFFFFFFu, st.fog_start, st.fog_end, g_cur_func);
            if (!fog_reported && (g_presents + 1) % 50 == 0 &&
                (st.fog == RFOG_LINEAR_DEPTH || st.fog == RFOG_LINEAR_RANGE)) {
                float depth_min = INFINITY, depth_max = 0.0f;
                float range_min = INFINITY, range_max = 0.0f;
                uint32_t stride = raster_stride(fvf);
                const uint8_t* data = (const uint8_t*)(uintptr_t)ADDR(verts);
                for (uint32_t j = 0; j < nvert; j++) {
                    float pos[3];
                    memcpy(pos, data + (size_t)j * stride, sizeof pos);
                    float depth = raster_fog_distance(wv, pos, RFOG_LINEAR_DEPTH);
                    float range = raster_fog_distance(wv, pos, RFOG_LINEAR_RANGE);
                    depth_min = fminf(depth_min, depth);
                    depth_max = fmaxf(depth_max, depth);
                    range_min = fminf(range_min, range);
                    range_max = fmaxf(range_max, range);
                }
                fprintf(stderr, "[probe] fog prim#%u before present#%u depth=%.5g..%.5g range=%.5g..%.5g\n",
                        g_d3d_prims, g_presents + 1, depth_min, depth_max, range_min, range_max);
                fog_reported = 1;
            }
            if ((g_presents + 1) % 50 == 0 && st.lighting) {
                const raster_lighting_t* light = st.lighting;
                fprintf(stderr, "[probe] lighting prim#%u colour=%u(%02X,%02X) stage1=%u"
                        " ambient=%08X material=(%.3g,%.3g,%.3g)/(%.3g,%.3g,%.3g)/(%.3g,%.3g,%.3g)"
                        " active-lights=%zu normalize=%d material-caller=%08X"
                        " entry=%08X index=%u colorvertex=%u sources=%u/%u/%u\n",
                        g_d3d_prims, g_d3d_tss[0][1], g_d3d_tss[0][2], g_d3d_tss[0][3],
                        g_d3d_tss[1][1], light->global_ambient,
                        light->diffuse[0], light->diffuse[1], light->diffuse[2],
                        light->ambient[0], light->ambient[1], light->ambient[2],
                        light->emissive[0], light->emissive[1], light->emissive[2],
                        light->count, light->normalize_normals, g_d3d_mat_caller,
                        g_d3d_mat_entry, g_d3d_mat_index,
                        g_d3d_rs[D3DRENDERSTATE_COLORVERTEX],
                        g_d3d_rs[D3DRENDERSTATE_DIFFUSEMATERIALSOURCE],
                        g_d3d_rs[D3DRENDERSTATE_AMBIENTMATERIALSOURCE],
                        g_d3d_rs[D3DRENDERSTATE_EMISSIVEMATERIALSOURCE]);
            }
            static uint32_t dumped[16];
            static unsigned count;
            if (texture && g_dump_path && count < sizeof dumped / sizeof dumped[0]) {
                unsigned i = 0;
                while (i < count && dumped[i] != texture) i++;
                if (i == count) {
                    char path[512];
                    dumped[count++] = texture;
                    snprintf(path, sizeof path, "%s.probe-tex-%08X.bmp", g_dump_path, texture);
                    ddraw_dump_surface(texture, path);
                }
            }
        }
    }
}

/* Wall time inside the emulated draw calls is a subset of before_ms.
 * Exclude timer callbacks, which can run arbitrary guest code. */
static void d3d_rasterise(uint32_t prim, uint32_t fvf, uint32_t verts,
                          uint32_t nvert, uint32_t indices, uint32_t nidx, uint32_t flags) {
    mm_timer_yield_pending();
    if (!g_log_fps) {
        rasterise_draw(prim, fvf, verts, nvert, indices, nidx, flags);
        return;
    }
    LARGE_INTEGER start, end;
    QueryPerformanceCounter(&start);
    rasterise_draw(prim, fvf, verts, nvert, indices, nidx, flags);
    QueryPerformanceCounter(&end);
    draw_ticks += end.QuadPart - start.QuadPart;
    draw_vertices += nvert;
}

/* DrawPrimitive(type, fvf, verts, count, flags) */
static void d3ddev_DrawPrimitive(void) {
    d3d_rasterise(ARG(1), ARG(2), ARG(3), ARG(4), 0, 0, ARG(5));
    RET(DD_OK); STDRET(6);
}

/* DrawIndexedPrimitive(type, fvf, verts, vcount, indices, icount, flags) */
static void d3ddev_DrawIndexedPrimitive(void) {
    d3d_rasterise(ARG(1), ARG(2), ARG(3), ARG(4), ARG(5), ARG(6), ARG(7));
    RET(DD_OK); STDRET(8);
}

/* DrawPrimitiveVB(type, vb, startVertex, numVertices, flags).
 *
 * The vertices are in OUR vertex buffer, written by the game through Lock at
 * its own FVF stride -- VB_STRIDE is only how much was allocated. */
static void d3ddev_DrawPrimitiveVB(void) {
    uint32_t vb = ARG(2), start = ARG(3), n = ARG(4);
    if (vb) {
        uint32_t fvf = VB_FVF(vb), st = raster_stride(fvf);
        d3d_rasterise(ARG(1), fvf, VB_DATA(vb) + start * st, n, 0, 0, ARG(5));
    } else g_d3d_prims++;
    RET(DD_OK); STDRET(6);
}

/* DrawIndexedPrimitiveVB(type, vb, startVertex, numVertices,
 *                        indices, icount, flags) */
static void d3ddev_DrawIndexedPrimitiveVB(void) {
    uint32_t vb = ARG(2), start = ARG(3), n = ARG(4);
    if (vb) {
        uint32_t fvf = VB_FVF(vb), st = raster_stride(fvf);
        d3d_rasterise(ARG(1), fvf, VB_DATA(vb) + start * st, n,
                      ARG(5), ARG(6), ARG(7));
    } else g_d3d_prims++;
    RET(DD_OK); STDRET(8);
}

/* Still only counted: see the note above. */
static void d3ddev_draw5(void) { g_d3d_prims++; RET(DD_OK); STDRET(6); }
static void d3ddev_draw7(void) { g_d3d_prims++; RET(DD_OK); STDRET(8); }

static void d3ddev_SetClipStatus(void) {
    if (!ARG(1)) { RET(DDERR_INVALIDPARAMS); STDRET(2); return; }
    memcpy(&g_d3d_clip_status, (const void*)(uintptr_t)ADDR(ARG(1)), sizeof g_d3d_clip_status);
    const D3DCLIPSTATUS* clip = &g_d3d_clip_status;
    /* The game starts each object query with empty extents. */
    g_d3d_bounds = (raster_bounds_t){clip->minx, clip->maxx, clip->miny, clip->maxy,
                                    clip->minx < clip->maxx && clip->miny < clip->maxy};
    RET(DD_OK); STDRET(2);
}
static void d3ddev_GetClipStatus(void) {
    if (!ARG(1)) { RET(DDERR_INVALIDPARAMS); STDRET(2); return; }
    D3DCLIPSTATUS clip = g_d3d_clip_status;
    if ((clip.dwFlags & D3DCLIPSTATUS_EXTENTS2) && g_d3d_bounds.valid) {
        clip.minx = g_d3d_bounds.left;
        clip.maxx = g_d3d_bounds.right;
        /* Compute extents on the full visible target, then map them back
         * to the coordinate space used by the guest selection routines.
         * Clipping against the old projection would drop side objects. */
        if (focom_mode.horizontal > 1.0f && host_width() == focom_mode.width) {
            float mid = 0.5f * focom_mode.width;
            clip.minx = mid + (clip.minx - mid) * focom_mode.horizontal;
            clip.maxx = mid + (clip.maxx - mid) * focom_mode.horizontal;
        }
        clip.miny = g_d3d_bounds.top;
        clip.maxy = g_d3d_bounds.bottom;
        static unsigned logged;
        if (logged < 8) {
            logged++;
            fprintf(stderr, "[clip-extents] from 0x%08X x %.1f..%.1f y %.1f..%.1f\n",
                    g_cur_func, clip.minx, clip.maxx, clip.miny, clip.maxy);
        }
    }
    memcpy((void*)(uintptr_t)ADDR(ARG(1)), &clip, sizeof clip);
    RET(DD_OK); STDRET(2);
}
static void d3ddev_ComputeSphereVisibility(void) {
    /* One DWORD per sphere; 0 means "wholly inside the frustum". */
    uint32_t n = ARG(2), out = ARG(4);
    if (out) for (uint32_t i = 0; i < n; i++) MEM32(out + i * 4) = 0;
    RET(DD_OK); STDRET(5);
}

static void d3ddev_GetTexture(void) {
    uint32_t stage = ARG(1), out = ARG(2);
    if (!out || stage >= D3D_MAXSTAGE) { RET(DDERR_INVALIDPARAMS); STDRET(3); return; }
    uint32_t texture = g_d3d_tex[stage];
    if (texture) O_REF(texture)++;
    MEM32(out) = texture;
    RET(DD_OK); STDRET(3);
}
static void d3ddev_SetTexture(void) {
    if (ARG(1) >= D3D_MAXSTAGE) { RET(DDERR_INVALIDPARAMS); STDRET(3); return; }
    /* Recorded or applied? If the game binds its font textures inside a
     * state block, recording them defers every bind and each glyph run draws
     * with whatever texture was last APPLIED -- which is right positions and
     * wrong glyphs, exactly what the text looks like. */
    { static unsigned rec, app;
      if (g_sb_rec) rec++; else app++;
      if (rec + app < 12)
          fprintf(stderr, "[tex] SetTexture(%u, %08X) %s (recorded %u,"
                          " applied %u)\n",
                  ARG(1), ARG(2), g_sb_rec ? "RECORDED" : "applied",
                  rec, app); }
    if (!sb_record(SB_TEX, ARG(1), ARG(2), 0))
        sb_set(SB_TEX, ARG(1), ARG(2), 0);
    RET(DD_OK); STDRET(3);
}
static void d3ddev_GetTextureStageState(void) {
    uint32_t st = ARG(1), k = ARG(2);
    if (ARG(3))
        MEM32(ARG(3)) = (st < D3D_MAXSTAGE && k < D3D_MAXTSS)
                      ? texture_stage_value(st, k) : 0;
    RET(DD_OK); STDRET(4);
}
static void d3ddev_SetTextureStageState(void) {
    if (!sb_record(SB_TSS, ARG(1), ARG(2), ARG(3)))
        sb_set(SB_TSS, ARG(1), ARG(2), ARG(3));
    RET(DD_OK); STDRET(4);
}
static void d3ddev_ValidateDevice(void) {
    if (ARG(1)) MEM32(ARG(1)) = 1;            /* one pass, no extra work */
    RET(DD_OK); STDRET(2);
}
static void d3ddev_ApplyStateBlock(void) {
    uint32_t h = ARG(1);
    if (h && h <= SB_MAX) {
        for (unsigned k = 0; k < g_sb_n[h - 1]; k++)
            sb_set(g_sb[h - 1][k].kind, g_sb[h - 1][k].a,
                   g_sb[h - 1][k].b, g_sb[h - 1][k].c);
        if (g_sb_material[h - 1].recorded) {
            memcpy(g_d3d_mat, g_sb_material[h - 1].value, sizeof g_d3d_mat);
            g_d3d_mat_caller = g_sb_material[h - 1].caller;
            g_d3d_mat_entry = g_sb_material[h - 1].entry;
            g_d3d_mat_index = g_sb_material[h - 1].index;
        }
    }
    RET(DD_OK); STDRET(2);
}
static void d3ddev_stateblock1(void) { RET(DD_OK); STDRET(2); }
static void d3ddev_DeleteStateBlock(void) {
    uint32_t handle = ARG(1);
    if (handle && handle < g_sb_next && handle <= SB_MAX) sb_clear(handle - 1);
    RET(DD_OK); STDRET(2);
}
static void d3ddev_CreateStateBlock(void) {
    static uint32_t next = 0x100;
    if (ARG(2)) MEM32(ARG(2)) = next++;
    RET(DD_OK); STDRET(3);
}
/*
 * IDirect3DDevice7::Load(destTex, destPoint, srcTex, srcRect, flags).
 *
 * This was a no-op, and it is how every texture in the game stayed black.
 *
 * The upload path is a PAIR of surfaces -- the trace shows them created back
 * to back:
 *
 *   [dd] CreateSurface 256x256 32bpp caps=0x4401008   texture, video memory
 *   [dd] CreateSurface 256x256 32bpp caps=0x401808    texture, system memory
 *
 * The game locks the system-memory one, writes the image into it, and then
 * calls Load to move it to the one it draws with. With Load doing nothing the
 * video-memory texture kept the zeros it was allocated with, so the rasteriser
 * modulated every pixel by black and 3.4 billion rasterised pixels came out
 * invisible.
 *
 * ponytail: the top level only. Load is defined to walk the whole mip chain
 * and colour-key/palette-convert on the way; the attached-surface chain is
 * there (O_ATTACH) to walk when a mip level is ever sampled.
 */
static int check_gl_texture(void* userdata) {
    const focom_texture_view* view = userdata;
    if (view->width > INT32_MAX || view->height > INT32_MAX ||
        view->width > SIZE_MAX / 4 / view->height) return 0;
    size_t bytes = view->width * view->height * 4;
    uint8_t* expected = malloc(bytes);
    uint8_t* actual = malloc(bytes);
    int matches = 0;
    if (expected && actual &&
        focom_gl40_pack_texture(view, (focom_texture_rect){0, 0, view->width, view->height},
                                expected, bytes)) {
        GLuint texture = 0;
        glGenTextures(1, &texture);
        glBindTexture(GL_TEXTURE_2D, texture);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, (GLsizei)view->width, (GLsizei)view->height,
                     0, GL_RGBA, GL_UNSIGNED_BYTE, expected);
        glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, actual);
        matches = glGetError() == GL_NO_ERROR && !memcmp(expected, actual, bytes);
        glDeleteTextures(1, &texture);
    }
    free(actual);
    free(expected);
    return matches;
}

static int guest_texture_view(uint32_t surface, focom_texture_view* view) {
    focom_texture_format format;
    switch (O_PF(surface)) {
    case RPF_RGB565: format = FOCOM_TEXTURE_RGB565; break;
    case RPF_ARGB1555:
        format = MEM32(O_DDPF(surface) + 0x1C) ? FOCOM_TEXTURE_ARGB1555 : FOCOM_TEXTURE_XRGB1555;
        break;
    case RPF_ARGB4444: format = FOCOM_TEXTURE_ARGB4444; break;
    case RPF_XRGB8888: format = FOCOM_TEXTURE_XRGB8888; break;
    case RPF_ARGB8888: format = FOCOM_TEXTURE_ARGB8888; break;
    default: return 0;
    }
    uint32_t rows = O_H(surface), pitch = O_PITCH(surface);
    if (!O_BITS(surface) || !O_W(surface) || !rows || !pitch) return 0;
    *view = (focom_texture_view){(const uint8_t*)(uintptr_t)ADDR(O_BITS(surface)),
                                (size_t)pitch * rows, pitch, O_W(surface), rows, format};
    return 1;
}

static void check_guest_texture_upload(uint32_t surface) {
    static int enabled = -1;
    static unsigned checked;
    if (enabled < 0) enabled = getenv("FOCOM_CHECK_GL_TEXTURES") != NULL;
    if (!enabled) return;
    focom_texture_view view;
    if (!guest_texture_view(surface, &view)) return;
    unsigned bit = 1u << view.format;
    if (checked & bit) return;
    checked |= bit;
    int matches = focom_wgl_run(check_gl_texture, &view);
    fprintf(stderr, "[gl40] Guest texture 0x%08X format=%u %zux%zu pitch=%zu: %s\n",
            surface, (unsigned)view.format, view.width, view.height, view.pitch,
            matches ? "RGBA8 readback matched" : "readback failed");
}

static void d3ddev_Load(void) {
    uint32_t dst = ARG(1), dp = ARG(2), src = ARG(3), sr = ARG(4);
    int dx = 0, dy = 0;
    int64_t sx = 0, sy = 0, w = src ? O_W(src) : 0, h = src ? O_H(src) : 0;
    if (dp) { dx = (int)MEM32(dp); dy = (int)MEM32(dp + 4); }
    if (sr) { sx = (int)MEM32(sr); sy = (int)MEM32(sr + 4);
              w = (int)MEM32(sr + 8) - sx; h = (int)MEM32(sr + 12) - sy; }
    if (dst && src) {
        HRESULT hr = blit(dst, dx, dy, src, sx, sy, w, h);
        if (FAILED(hr)) { RET(hr); STDRET(6); return; }
        check_guest_texture_upload(dst);
        static unsigned n;
        if (n++ < 12) {
            fprintf(stderr, "[d3d] Load 0x%08X <- 0x%08X %lldx%lld at %d,%d\n",
                    dst, src, (long long)w, (long long)h, dx, dy);
            if (g_dump_path) {
                char path[512];
                snprintf(path, sizeof path, "%s.tex%u.bmp", g_dump_path, n);
                ddraw_dump_surface(dst, path);
            }
        }
    }
    RET(DD_OK); STDRET(6);
}
static void d3ddev_LightEnable(void) {
    if (ARG(1) < D3D_MAXLIGHT) g_d3d_lighton[ARG(1)] = (uint8_t)(ARG(2) != 0);
    RET(DD_OK); STDRET(3);
}
static void d3ddev_GetLightEnable(void) {
    if (ARG(2))
        MEM32(ARG(2)) = (ARG(1) < D3D_MAXLIGHT) ? g_d3d_lighton[ARG(1)] : 0;
    RET(DD_OK); STDRET(3);
}
static void d3ddev_SetClipPlane(void) { RET(DD_OK); STDRET(3); }
static void d3ddev_GetClipPlane(void) {
    if (ARG(2)) for (int i = 0; i < 16; i += 4) MEM32(ARG(2) + i) = 0;
    RET(DD_OK); STDRET(3);
}
static void d3ddev_GetInfo(void) { RET(DDERR_UNSUPPORTED); STDRET(4); }

static void d3d_init(void) {
    static const vtent_t d3d[] = {
        {m_QueryInterface,        "IDirect3D7::QueryInterface"},
        {m_AddRef,                "IDirect3D7::AddRef"},
        {m_Release,               "IDirect3D7::Release"},
        {d3d_EnumDevices,         "IDirect3D7::EnumDevices"},
        {d3d_CreateDevice,        "IDirect3D7::CreateDevice"},
        {d3d_CreateVertexBuffer,  "IDirect3D7::CreateVertexBuffer"},
        {d3d_EnumZBufferFormats,  "IDirect3D7::EnumZBufferFormats"},
        {d3d_EvictManagedTextures,"IDirect3D7::EvictManagedTextures"},
    };
    g_vtbl_d3d = build_vtable(d3d, sizeof(d3d) / sizeof(d3d[0]));

    static const vtent_t dev[D3DDEV_SLOTS] = {
        {d3ddev_QueryInterface,      "IDirect3DDevice7::QueryInterface"},
        {m_AddRef,                   "IDirect3DDevice7::AddRef"},
        {d3ddev_Release,             "IDirect3DDevice7::Release"},
        {d3ddev_GetCaps,             "IDirect3DDevice7::GetCaps"},
        {d3ddev_EnumTextureFormats,  "IDirect3DDevice7::EnumTextureFormats"},
        {d3ddev_BeginScene,          "IDirect3DDevice7::BeginScene"},
        {d3ddev_EndScene,            "IDirect3DDevice7::EndScene"},
        {d3ddev_GetDirect3D,         "IDirect3DDevice7::GetDirect3D"},
        {d3ddev_SetRenderTarget,     "IDirect3DDevice7::SetRenderTarget"},
        {d3ddev_GetRenderTarget,     "IDirect3DDevice7::GetRenderTarget"},
        {d3ddev_Clear,               "IDirect3DDevice7::Clear"},
        {d3ddev_SetTransform,        "IDirect3DDevice7::SetTransform"},
        {d3ddev_GetTransform,        "IDirect3DDevice7::GetTransform"},
        {d3ddev_SetViewport,         "IDirect3DDevice7::SetViewport"},
        {d3ddev_MultiplyTransform,   "IDirect3DDevice7::MultiplyTransform"},
        {d3ddev_GetViewport,         "IDirect3DDevice7::GetViewport"},
        {d3ddev_SetMaterial,         "IDirect3DDevice7::SetMaterial"},
        {d3ddev_GetMaterial,         "IDirect3DDevice7::GetMaterial"},
        {d3ddev_SetLight,            "IDirect3DDevice7::SetLight"},
        {d3ddev_GetLight,            "IDirect3DDevice7::GetLight"},
        {d3ddev_SetRenderState,      "IDirect3DDevice7::SetRenderState"},
        {d3ddev_GetRenderState,      "IDirect3DDevice7::GetRenderState"},
        {d3ddev_BeginStateBlock,     "IDirect3DDevice7::BeginStateBlock"},
        {d3ddev_EndStateBlock,       "IDirect3DDevice7::EndStateBlock"},
        {d3ddev_PreLoad,             "IDirect3DDevice7::PreLoad"},
        {d3ddev_DrawPrimitive,       "IDirect3DDevice7::DrawPrimitive"},
        {d3ddev_DrawIndexedPrimitive, "IDirect3DDevice7::DrawIndexedPrimitive"},
        {d3ddev_SetClipStatus,       "IDirect3DDevice7::SetClipStatus"},
        {d3ddev_GetClipStatus,       "IDirect3DDevice7::GetClipStatus"},
        {d3ddev_draw5,               "IDirect3DDevice7::DrawPrimitiveStrided"},
        {d3ddev_draw7,               "IDirect3DDevice7::DrawIndexedPrimitiveStrided"},
        {d3ddev_DrawPrimitiveVB,     "IDirect3DDevice7::DrawPrimitiveVB"},
        {d3ddev_DrawIndexedPrimitiveVB, "IDirect3DDevice7::DrawIndexedPrimitiveVB"},
        {d3ddev_ComputeSphereVisibility, "IDirect3DDevice7::ComputeSphereVisibility"},
        {d3ddev_GetTexture,          "IDirect3DDevice7::GetTexture"},
        {d3ddev_SetTexture,          "IDirect3DDevice7::SetTexture"},
        {d3ddev_GetTextureStageState,"IDirect3DDevice7::GetTextureStageState"},
        {d3ddev_SetTextureStageState,"IDirect3DDevice7::SetTextureStageState"},
        {d3ddev_ValidateDevice,      "IDirect3DDevice7::ValidateDevice"},
        {d3ddev_ApplyStateBlock,     "IDirect3DDevice7::ApplyStateBlock"},
        {d3ddev_stateblock1,         "IDirect3DDevice7::CaptureStateBlock"},
        {d3ddev_DeleteStateBlock,    "IDirect3DDevice7::DeleteStateBlock"},
        {d3ddev_CreateStateBlock,    "IDirect3DDevice7::CreateStateBlock"},
        {d3ddev_Load,                "IDirect3DDevice7::Load"},
        {d3ddev_LightEnable,         "IDirect3DDevice7::LightEnable"},
        {d3ddev_GetLightEnable,      "IDirect3DDevice7::GetLightEnable"},
        {d3ddev_SetClipPlane,        "IDirect3DDevice7::SetClipPlane"},
        {d3ddev_GetClipPlane,        "IDirect3DDevice7::GetClipPlane"},
        {d3ddev_GetInfo,             "IDirect3DDevice7::GetInfo"},
    };
    g_vtbl_d3ddev = build_vtable(dev, D3DDEV_SLOTS);
}

uint32_t ddraw_d3d_vtable(void) {
    if (!g_vtbl_d3d) d3d_init();
    return g_vtbl_d3d;
}
