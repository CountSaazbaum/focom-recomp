#ifndef FOCOM_GL40_GUEST_DRAW_H
#define FOCOM_GL40_GUEST_DRAW_H

#include "texture_upload.h"

/* Compatibility names for GL probes and standalone checks. */
typedef focom_render_draw focom_gl40_draw;
typedef focom_render_primitive focom_gl40_primitive;
typedef focom_render_blend focom_gl40_blend;
typedef focom_render_readback focom_gl40_readback;
#define FOCOM_GL40_OPAQUE FOCOM_RENDER_OPAQUE
#define FOCOM_GL40_ALPHA_BLEND FOCOM_RENDER_ALPHA_BLEND
#define FOCOM_GL40_ADDITIVE FOCOM_RENDER_ADDITIVE
#define FOCOM_GL40_TRIANGLES FOCOM_RENDER_TRIANGLES
#define FOCOM_GL40_TRIANGLE_STRIP FOCOM_RENDER_TRIANGLE_STRIP
#define FOCOM_GL40_TRIANGLE_FAN FOCOM_RENDER_TRIANGLE_FAN
#define FOCOM_GL40_LINES FOCOM_RENDER_LINES
#define FOCOM_GL40_LINE_STRIP FOCOM_RENDER_LINE_STRIP
typedef struct {
    int x, y; /* Guest coordinates, measured from the top left. */
    uint8_t rgba[4];
    float depth;
} focom_gl40_pixel;

/* Draw into a shared private target, cleared once to transparent black and
 * depth 1. Optional samples has one entry per batch. Optional pixel reads a
 * framebuffer coordinate after all draws. */
int focom_gl40_probe_sequence(const focom_gl40_draw* batches, size_t count,
                               unsigned* samples, focom_gl40_pixel* pixel);

int focom_gl40_probe_draw(const focom_gl40_draw* batch, unsigned* samples);

typedef focom_renderer focom_gl40_replay;

/* A reusable framebuffer and draw resources in a private context. Create,
 * draw and destroy on the same thread. Each image starts with a fresh clear
 * and reads back as tightly packed, top-down BGRA8. */
focom_gl40_replay* focom_gl40_replay_create(void);
void focom_gl40_replay_destroy(focom_gl40_replay* replay);
int focom_gl40_replay_image(focom_gl40_replay* replay, const focom_gl40_draw* batches, size_t count,
                            uint32_t clear_argb, double clear_depth, focom_gl40_readback output);

#endif
