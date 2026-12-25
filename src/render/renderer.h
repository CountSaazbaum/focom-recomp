#ifndef FOCOM_RENDERER_H
#define FOCOM_RENDERER_H

#include <stddef.h>
#include <stdint.h>

typedef enum {
    FOCOM_TEXTURE_RGB565,
    FOCOM_TEXTURE_ARGB1555,
    FOCOM_TEXTURE_XRGB1555,
    FOCOM_TEXTURE_ARGB4444,
    FOCOM_TEXTURE_XRGB8888,
    FOCOM_TEXTURE_ARGB8888
} focom_texture_format;

typedef struct {
    const uint8_t* pixels;
    size_t bytes;
    size_t pitch;
    size_t width, height;
    focom_texture_format format;
} focom_texture_view;

typedef enum {
    FOCOM_RENDER_OPAQUE,
    FOCOM_RENDER_ALPHA_BLEND,
    FOCOM_RENDER_ADDITIVE
} focom_render_blend;

typedef enum {
    FOCOM_RENDER_TRIANGLES,
    FOCOM_RENDER_TRIANGLE_STRIP,
    FOCOM_RENDER_TRIANGLE_FAN,
    FOCOM_RENDER_LINES,
    FOCOM_RENDER_LINE_STRIP
} focom_render_primitive;

typedef struct {
    float position[4]; /* XYZ plus RHW, or XYZ plus 1 for untransformed input */
    float normal[3];
    float uv[2];
    float fog_visibility;
    uint8_t diffuse[4], specular[4]; /* RGBA */
} focom_render_vertex;

typedef struct {
    uint32_t fvf;
    const void* vertices;
    size_t vertex_bytes, vertex_count;
    const uint32_t* lit_argb; /* Optional evaluated diffuse color per vertex. */
    const float* fog_visibility;
    uint32_t fog_rgb;
    const uint16_t* indices;
    size_t index_count;
    const float* world_view_projection;
    const focom_texture_view* texture;
    uint32_t texture_id; /* Optional stable identity. Contents are checked before reuse. */
    int target_width, target_height;
    int viewport[4];
    float depth_range[2];
    int linear_filter, address_u, address_v;
    int alpha_func, alpha_ref, modulate_alpha, perspective_uv;
    int z_test, z_write, z_func, cull;
    focom_render_blend blend;
    focom_render_primitive primitive;
    /* Optional fully decoded snapshot. Non-finite input uses the raw path. */
    const focom_render_vertex* decoded;
} focom_render_draw;

typedef struct {
    double submit_ms, gpu_ms, color_ms, depth_ms, swap_ms;
    unsigned gpu_samples;
    unsigned uploads, draws, buffer_uploads;
} focom_frame_metrics;

/* Native child drawable and optional BGRA overlay, both owned by the host. */
typedef struct {
    void* window;
    int width, height, left, top, view_width, view_height;
    const void* overlay;
    int overlay_width, overlay_height;
} focom_display;

typedef struct {
    void* bgra;
    size_t bgra_bytes;
    uint16_t* depth;
    size_t depth_count;
    unsigned* texture_uploads; /* Optional upload count for this image. */
    unsigned scale; /* 0 or 1 for the guest size, otherwise an integer viewport multiplier. */
    void* guest_bgra; /* Optional guest-size color copy. If present, depth is also guest-size. */
    size_t guest_bgra_bytes;
    focom_frame_metrics* metrics;
    unsigned slot; /* One of two retained flip-chain images. */
    const focom_display* display; /* Direct presentation instead of CPU transfer. */
} focom_render_readback;

/* Backends own their resources. Submit consumes all guest pointers before
 * returning. A slot remains readable until resubmitted or destroyed. */
typedef struct focom_renderer focom_renderer;
typedef struct {
    const char* name;
    focom_renderer* (*create)(void);
    void (*destroy)(focom_renderer*);
    int (*submit)(focom_renderer*, const focom_render_draw*, size_t,
                  uint32_t clear_color, double clear_depth, focom_render_readback);
    int (*read)(focom_renderer*, unsigned slot, int width, int height,
                uint32_t* bgra, uint16_t* depth);
} focom_renderer_api;

const focom_renderer_api* focom_opengl_backend(void);
#endif
