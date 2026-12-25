/* A software rasteriser for the Direct3D 7 DrawPrimitive family.
 *
 * Deliberately free of the recomp runtime: it takes host pointers and plain
 * integers, so it compiles and runs on its own (see RASTER_MAIN in raster.c)
 * and the caller owns every target-address translation.
 */
#ifndef RASTER_H
#define RASTER_H

#include <stdint.h>
#include <stddef.h>

/*
 * Pixel formats, because a bit depth is not a format.
 *
 * The 128x128 font atlas is created as ARGB1555 (R=0x7C00, G=0x03E0,
 * B=0x001F, A=0x8000) and decoding it as 565 shifts every channel. The 32-bit
 * textures come in two flavours and only one of them has a meaningful high
 * byte: a surface created with an alpha mask of 0 is XRGB, and reading its top
 * byte as alpha is reading whatever the game left there.
 */
#define RPF_UNKNOWN   0
#define RPF_RGB565    1
#define RPF_ARGB1555  2
#define RPF_ARGB4444  3
#define RPF_XRGB8888  4
#define RPF_ARGB8888  5

typedef struct {
    uint8_t* bits;
    int w, h, pitch, bpp;
    int pf;                    /* RPF_*; RPF_UNKNOWN falls back to the bpp */
} rsurf_t;

/* D3DPRIMITIVETYPE */
#define RP_POINTLIST     1
#define RP_LINELIST      2
#define RP_LINESTRIP     3
#define RP_TRIANGLELIST  4
#define RP_TRIANGLESTRIP 5
#define RP_TRIANGLEFAN   6

/* The FVF bits this understands. */
#define RFVF_XYZ      0x002
#define RFVF_XYZRHW   0x004
#define RFVF_NORMAL   0x010
#define RFVF_DIFFUSE  0x040
#define RFVF_SPECULAR 0x080
#define RFVF_TEXMASK  0xF00
#define RFVF_TEXSHIFT 8

typedef struct {
    float left, right, top, bottom;
    int valid;
} raster_bounds_t;

typedef enum {
    RADDR_CLAMP,
    RADDR_WRAP,
    RADDR_MIRROR
} raster_address_t;

typedef enum {
    RCULL_NONE = 1,
    RCULL_CW,
    RCULL_CCW
} raster_cull_t;

typedef enum {
    RFOG_NONE,
    RFOG_SPECULAR_ALPHA,
    RFOG_LINEAR_DEPTH,
    RFOG_LINEAR_RANGE
} raster_fog_t;

typedef enum {
    RBLEND_OPAQUE,
    RBLEND_ALPHA,
    RBLEND_ADD
} raster_blend_t;

typedef enum {
    RLIGHT_POINT = 1,
    RLIGHT_SPOT,
    RLIGHT_DIRECTIONAL
} raster_light_type_t;

typedef struct {
    raster_light_type_t type;
    float diffuse[3], ambient[3];
    float position[3], direction[3];
    float range, attenuation[3];
    float inner_cos, outer_cos, falloff;
} raster_light_t;

typedef enum {
    RMATERIAL_CONSTANT,
    RMATERIAL_COLOR1,
    RMATERIAL_COLOR2
} raster_material_source_t;

typedef struct {
    const float* world;
    const raster_light_t* lights;
    size_t count;
    uint32_t global_ambient;
    float diffuse[4], ambient[3], emissive[3];
    raster_material_source_t diffuse_source, ambient_source, emissive_source;
    int normalize_normals;
} raster_lighting_t;

typedef struct {
    raster_blend_t blend;
    int alpha_func;     /* D3DCMP_*; zero disables alpha testing */
    int modulate_vertex_alpha; /* stage 0 multiplies texture and diffuse alpha */
    uint32_t alpha_ref;
    int z_test;         /* 1 = compare against the depth buffer */
    int z_write;        /* 1 = store the depth of a pixel that passed */
    int z_func;         /* D3DCMP_*: 1 never .. 8 always, 4 = lessequal */
    const float* viewport_depth; /* optional {min, max} for untransformed vertices */
    raster_cull_t cull;
    raster_bounds_t* bounds; /* optional accumulated screen extents */
    int clip_depth;     /* D3DRENDERSTATE_CLIPPING enables frustum clipping */
    raster_address_t address_u, address_v;
    int linear_filter;
    int perspective_uv;
    raster_fog_t fog;
    const float* fog_view; /* world * view for untransformed vertex fog */
    float fog_start, fog_end;
    uint32_t fog_color;
    const raster_lighting_t* lighting; /* optional diffuse vertex lighting */
    const uint32_t* evaluated_diffuse;
    const float* evaluated_fog;
    int bounds_only;     /* project and accumulate extents without writing pixels */
} rstate_t;

/* Bytes per vertex for an FVF, or 0 if the position format is unknown. */
uint32_t raster_stride(uint32_t fvf);

/* Diffuse ARGB for an untransformed FVF with normals, shared by both render paths. */
void raster_light_vertices(const raster_lighting_t* lighting, uint32_t fvf,
                           const uint8_t* vertices, uint32_t count, uint32_t* argb);
void raster_fog_vertices(const rstate_t* state, uint32_t fvf,
                         const uint8_t* vertices, uint32_t count, float* visibility);

/* Eye-space distance for linear vertex fog. */
float raster_fog_distance(const float* world_view, const float* xyz, raster_fog_t mode);

/* One pixel of a surface as 0xAARRGGBB, for a caller that wants to know
 * whether a draw changed it. */
uint32_t raster_peek(const rsurf_t* s, int x, int y);

/*
 * Draw one primitive batch.
 *
 *   tex      NULL or tex->bits == NULL for untextured
 *   idx      NULL for a sequential (non-indexed) draw
 *   wvp      world*view*projection, row-major, or NULL when the FVF carries
 *            XYZRHW and the positions are already in screen space
 *   vp       viewport x, y, w, h
 *
 * Returns the number of pixels written, which is what a caller logs to find
 * out whether a frame had anything in it.
 */
uint32_t raster_draw(const rsurf_t* rt, const rsurf_t* z, const rsurf_t* tex,
                     int prim, uint32_t fvf, const uint8_t* v, uint32_t nvert,
                     const uint16_t* idx, uint32_t nidx,
                     const float* wvp, const int* vp, const rstate_t* st);

#endif
