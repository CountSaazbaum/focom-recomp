/*
 * A software rasteriser for the Direct3D 7 DrawPrimitive family.
 *
 * The game gets this far: it sets a 640x480 mode, creates a flipping primary
 * with a Z buffer, creates a device, uploads textures, sets render state,
 * fills vertex buffers, calls BeginScene / Clear / DrawPrimitive* / EndScene /
 * Flip, and presents 200 frames a run. Everything except the DrawPrimitive
 * family was implemented; the frames came out as the clear colour because the
 * draws were counted and thrown away. This is the part that turns a colour
 * into a picture.
 *
 * Force Commander's front end draws with FVF 0x142 and 0x144 -- XYZ or XYZRHW,
 * diffuse, one texture set -- in triangle lists, strips and fans, which is
 * what this covers.
 *
 * ponytail: the deliberate ceilings, all of them measurable by looking at a
 * frame rather than by reading this.
 *
 *   - The depth buffer is 16-bit only, which is what the game asks for
 *     (DDSCAPS_ZBUFFER, G mask 0xFFFF). A 24+8 or 32-bit Z surface would need
 *     its own unpack; EnumZBufferFormats offers all three.
 *   - Point and bilinear sampling with no mip selection.
 *   - One texture stage. The game sets up to eight; stage 0 is what it draws
 *     with so far.
 *
 * One runnable check, no framework:
 *
 *   gcc -DRASTER_MAIN -o raster_test src/runtime/raster.c -lm && ./raster_test
 */
#include "raster.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#if defined(_M_X64) || defined(__SSE2__)
#include <emmintrin.h>
#endif

uint32_t raster_stride(uint32_t fvf) {
    uint32_t n;
    if (fvf & RFVF_XYZRHW)   n = 16;
    else if (fvf & RFVF_XYZ) n = 12;
    else                     return 0;
    if (fvf & RFVF_NORMAL)   n += 12;
    if (fvf & RFVF_DIFFUSE)  n += 4;
    if (fvf & RFVF_SPECULAR) n += 4;
    n += ((fvf & RFVF_TEXMASK) >> RFVF_TEXSHIFT) * 8;
    return n;
}

/* A vertex after transform: screen x/y, depth, colour, texture coordinates. */
typedef struct {
    float x, y, z;
    float u, v, rhw, fog_visibility;
    float clip[4];        /* homogeneous position for untransformed input */
    uint32_t c;          /* 0xAARRGGBB */
    int ok;
} rvert_t;
typedef struct { int x, y, w, h; float min_z, max_z; } raster_viewport_t;
static const float min_projectable_w = 0.0001f;

static int pf_of(const rsurf_t* s) {
    if (s->pf != RPF_UNKNOWN) return s->pf;
    return s->bpp == 16 ? RPF_RGB565 : RPF_XRGB8888;
}

static void put(const rsurf_t* s, int x, int y, uint32_t rgb) {
    uint8_t* row = s->bits + (size_t)y * s->pitch;
    switch (pf_of(s)) {
    case RPF_ARGB1555:
        ((uint16_t*)row)[x] = (uint16_t)(0x8000u
                                       | ((rgb >> 9) & 0x7C00u)
                                       | ((rgb >> 6) & 0x03E0u)
                                       | ((rgb >> 3) & 0x001Fu));
        break;
    case RPF_ARGB4444:
        ((uint16_t*)row)[x] = (uint16_t)(0xF000u
                                       | ((rgb >> 12) & 0x0F00u)
                                       | ((rgb >> 8) & 0x00F0u)
                                       | ((rgb >> 4) & 0x000Fu));
        break;
    case RPF_RGB565:
        ((uint16_t*)row)[x] = (uint16_t)(((rgb >> 8) & 0xF800u)
                                       | ((rgb >> 5) & 0x07E0u)
                                       | ((rgb >> 3) & 0x001Fu));
        break;
    default:
        ((uint32_t*)row)[x] = rgb;
        break;
    }
}

/* Unpack one pixel to 0xAARRGGBB, alpha 0xFF where the format has none. */
static uint32_t unpack(const rsurf_t* s, int x, int y) {
    const uint8_t* row = s->bits + (size_t)y * s->pitch;
    uint32_t p;
    switch (pf_of(s)) {
    case RPF_ARGB1555:
        p = ((const uint16_t*)row)[x];
        return ((p & 0x8000u) ? 0xFF000000u : 0u)
             | ((p & 0x7C00u) << 9) | ((p & 0x03E0u) << 6)
             | ((p & 0x001Fu) << 3);
    case RPF_ARGB4444:
        p = ((const uint16_t*)row)[x];
        /* D3D7 RGB expands the alpha nibble to 0..255 and left-aligns RGB,
         * matching the color expansion it uses for RGB565 and ARGB1555. */
        return ((p & 0xF000u) << 16) | ((p & 0xF000u) << 12)
             | ((p & 0x0F00u) << 12) | ((p & 0x00F0u) << 8) | ((p & 0x000Fu) << 4);
    case RPF_RGB565:
        p = ((const uint16_t*)row)[x];
        return 0xFF000000u | ((p & 0xF800u) << 8) | ((p & 0x07E0u) << 5)
                           | ((p & 0x001Fu) << 3);
    case RPF_XRGB8888:
        return 0xFF000000u | (((const uint32_t*)row)[x] & 0xFFFFFFu);
    default:
        return ((const uint32_t*)row)[x];
    }
}

static float texture_coord(float coord, raster_address_t address) {
    if (!isfinite(coord)) return 0.0f;
    if (coord < 0.0f || coord >= 1.0f) {
        if (address == RADDR_WRAP) coord -= floorf(coord);
        else if (address == RADDR_MIRROR) {
            float period = coord - 2.0f * floorf(coord * 0.5f);
            coord = period <= 1.0f ? period : 2.0f - period;
        }
    }
    return coord;
}

static int point_texel(float coord, int size, raster_address_t address) {
    coord = texture_coord(coord, address);
    if (coord <= 0.0f) return 0;
    if (coord >= 1.0f) return size - 1;
    int texel = (int)(coord * (float)size);
    return texel < size ? texel : size - 1;
}

static unsigned linear_texels(float coord, int size, raster_address_t address, int texels[2]) {
    coord = texture_coord(coord, address);
    if (coord < 0.0f) coord = 0.0f;
    if (coord > 1.0f) coord = 1.0f;
    float position = coord * (float)size - 0.5f;
    /* A negative position is within [-0.5, 0), so truncating it needs
     * one correction to get the same lower texel as floor. */
    int low = (int)position - (position < 0.0f);
    texels[0] = low;
    texels[1] = low + 1;
    if (texels[0] < 0) texels[0] = address == RADDR_WRAP ? size - 1 : 0;
    if (texels[1] >= size) texels[1] = address == RADDR_WRAP ? 0 : size - 1;
    return (unsigned)((position - (float)low) * 256.0f + 0.5f);
}

static uint32_t bilinear_rgba(const uint32_t texels[4], unsigned fx, unsigned fy) {
#if defined(_M_X64) || defined(__SSE2__)
    const __m128i zero = _mm_setzero_si128();
    const __m128i wx = _mm_set1_epi32((int)((fx << 16) | (256 - fx)));
    const __m128i wy = _mm_set1_epi32((int)((fy << 16) | (256 - fy)));
    __m128i top = _mm_unpacklo_epi8(_mm_cvtsi32_si128((int)texels[0]), _mm_cvtsi32_si128((int)texels[1]));
    __m128i bottom = _mm_unpacklo_epi8(_mm_cvtsi32_si128((int)texels[2]), _mm_cvtsi32_si128((int)texels[3]));
    top = _mm_madd_epi16(_mm_unpacklo_epi8(top, zero), wx);
    bottom = _mm_madd_epi16(_mm_unpacklo_epi8(bottom, zero), wx);
    /* Each horizontal sum is in [0, 65280]. Center it in the signed
     * 16-bit range for the vertical multiply-add, then undo the bias. */
    const __m128i bias = _mm_set1_epi32(32768);
    __m128i rows = _mm_packs_epi32(_mm_sub_epi32(top, bias), _mm_sub_epi32(bottom, bias));
    rows = _mm_unpacklo_epi16(rows, _mm_srli_si128(rows, 8));
    __m128i sums = _mm_madd_epi16(rows, wy);
    __m128i rgba = _mm_srli_epi32(_mm_add_epi32(sums, _mm_set1_epi32(32768 * 256 + 32768)), 16);
    return (uint32_t)_mm_cvtsi128_si32(_mm_packus_epi16(_mm_packs_epi32(rgba, zero), zero));
#else
    const unsigned weights[4] = {(256 - fx) * (256 - fy), fx * (256 - fy),
                                  (256 - fx) * fy, fx * fy};
    uint32_t value = 0;
    for (unsigned shift = 0; shift < 32; shift += 8) {
        unsigned sum = 32768;
        for (unsigned i = 0; i < 4; i++) sum += ((texels[i] >> shift) & 255) * weights[i];
        value |= (sum >> 16) << shift;
    }
    return value;
#endif
}

static uint32_t sample(const rsurf_t* t, float u, float v, const rstate_t* st) {
    if (st && st->linear_filter) {
        int x[2], y[2];
        unsigned fx = linear_texels(u, t->w, st->address_u, x);
        unsigned fy = linear_texels(v, t->h, st->address_v, y);
        const uint32_t texels[4] = {unpack(t, x[0], y[0]), unpack(t, x[1], y[0]),
                                     unpack(t, x[0], y[1]), unpack(t, x[1], y[1])};
        return bilinear_rgba(texels, fx, fy);
    }
    int x = point_texel(u, t->w, st ? st->address_u : RADDR_CLAMP);
    int y = point_texel(v, t->h, st ? st->address_v : RADDR_CLAMP);
    return unpack(t, x, y);
}

static uint32_t modulate(uint32_t a, uint32_t b) {
    uint32_t r = (((a >> 16) & 0xFF) * ((b >> 16) & 0xFF)) / 255;
    uint32_t g = (((a >> 8) & 0xFF) * ((b >> 8) & 0xFF)) / 255;
    uint32_t bl = ((a & 0xFF) * (b & 0xFF)) / 255;
    return (r << 16) | (g << 8) | bl;
}

static uint32_t mix_color(uint32_t a, uint32_t b, uint32_t weight) {
    uint32_t inverse = 255 - weight;
    uint32_t r = (((a >> 16) & 255) * weight + ((b >> 16) & 255) * inverse) / 255;
    uint32_t g = (((a >> 8) & 255) * weight + ((b >> 8) & 255) * inverse) / 255;
    uint32_t bl = ((a & 255) * weight + (b & 255) * inverse) / 255;
    return (r << 16) | (g << 8) | bl;
}

/* One triangle, half-space edge functions, barycentric interpolation. */
static uint32_t add_rgb(uint32_t src, uint32_t dst) {
    uint32_t rgb = 0;
    for (unsigned shift = 0; shift < 24; shift += 8) {
        uint32_t value = ((src >> shift) & 255) + ((dst >> shift) & 255);
        rgb |= (value > 255 ? 255 : value) << shift;
    }
    return rgb;
}

/* D3DCMP_* for both depth and alpha tests. */
static int compare_pixel(int func, uint32_t value, uint32_t reference) {
    switch (func) {
    case 1: return 0;                       /* NEVER */
    case 2: return value <  reference;     /* LESS */
    case 3: return value == reference;     /* EQUAL */
    case 4: return value <= reference;     /* LESSEQUAL */
    case 5: return value >  reference;     /* GREATER */
    case 6: return value != reference;     /* NOTEQUAL */
    case 7: return value >= reference;     /* GREATEREQUAL */
    default: return 1;                      /* ALWAYS */
    }
}

static void include_bounds(raster_bounds_t* bounds, int x0, int x1, int y0, int y1) {
    if (!bounds->valid) {
        *bounds = (raster_bounds_t){(float)x0, (float)x1, (float)y0, (float)y1, 1};
        return;
    }
    bounds->left = fminf(bounds->left, (float)x0);
    bounds->right = fmaxf(bounds->right, (float)x1);
    bounds->top = fminf(bounds->top, (float)y0);
    bounds->bottom = fmaxf(bounds->bottom, (float)y1);
}

typedef struct {
    float x, y, constant;
    int top_left;
} raster_edge_t;

static raster_edge_t make_edge(const rvert_t* from, const rvert_t* to) {
    float dx = to->x - from->x, dy = to->y - from->y;
    return (raster_edge_t){-dy, dx, from->x * to->y - from->y * to->x,
                           dy < 0.0f || (dy == 0.0f && dx > 0.0f)};
}

static uint32_t tri(const rsurf_t* rt, const rsurf_t* zb, const rsurf_t* tex,
                    const rstate_t* st, int fvf_has_diffuse, const raster_viewport_t* clip,
                    const rvert_t* a, const rvert_t* b, const rvert_t* c) {
    if (!a->ok || !b->ok || !c->ok) return 0;

    float area = (b->x - a->x) * (c->y - a->y) - (b->y - a->y) * (c->x - a->x);
    if (area > -0.0001f && area < 0.0001f) return 0;   /* degenerate */

#if defined(_M_X64) || defined(__SSE2__)
    /* A deferred draw only needs inclusive, rounded guest clip extents.
     * Pack (x,y,-x,-y) so the four minima also encode both maxima.
     * cvtt rounds toward zero. Subtract one for negative fractions to
     * recover floor, using -floor(-v) for the upper bounds. */
    if (st && st->bounds_only && st->bounds && isfinite(area) &&
        clip->x + clip->w <= 16777216 && clip->y + clip->h <= 16777216) {
        __m128 xy = _mm_setr_ps(a->x, a->y, -a->x, -a->y);
        xy = _mm_min_ps(xy, _mm_setr_ps(b->x, b->y, -b->x, -b->y));
        xy = _mm_min_ps(xy, _mm_setr_ps(c->x, c->y, -c->x, -c->y));
        __m128 limits = _mm_setr_ps((float)clip->x, (float)clip->y,
                (float)(1 - clip->x - clip->w), (float)(1 - clip->y - clip->h));
        xy = _mm_max_ps(xy, limits);
        if (!_mm_movemask_ps(_mm_cmpgt_ps(xy, _mm_set1_ps(16777216.0f)))) {
            __m128i trunc = _mm_cvttps_epi32(xy);
            __m128i rounded = _mm_add_epi32(trunc, _mm_castps_si128(_mm_cmplt_ps(xy, _mm_cvtepi32_ps(trunc))));
            int v[4];
            _mm_storeu_si128((__m128i*)v, rounded);
            if (v[0] <= -v[2] && v[1] <= -v[3]) {
                raster_bounds_t* box = st->bounds;
                if (!box->valid) *box = (raster_bounds_t){(float)v[0], (float)-v[2], (float)v[1], (float)-v[3], 1};
                else {
                    if (v[0] < box->left) box->left = (float)v[0];
                    if (-v[2] > box->right) box->right = (float)-v[2];
                    if (v[1] < box->top) box->top = (float)v[1];
                    if (-v[3] > box->bottom) box->bottom = (float)-v[3];
                }
            }
            return 0;
        }
    }
#endif
    float left = fmaxf((float)clip->x, floorf(fminf(fminf(a->x, b->x), c->x)));
    float right = fminf((float)(clip->x + clip->w - 1), ceilf(fmaxf(fmaxf(a->x, b->x), c->x)));
    float top = fmaxf((float)clip->y, floorf(fminf(fminf(a->y, b->y), c->y)));
    float bottom = fminf((float)(clip->y + clip->h - 1), ceilf(fmaxf(fmaxf(a->y, b->y), c->y)));
    if (right < left || bottom < top) return 0;
    int x0 = (int)left, x1 = (int)right, y0 = (int)top, y1 = (int)bottom;
    if (st && st->bounds) include_bounds(st->bounds, x0, x1, y0, y1);
    if (st && st->bounds_only) return 0;
    /* Screen Y grows downward, so a positive area winds clockwise. */
    if (st && ((st->cull == RCULL_CW && area > 0.0f) ||
               (st->cull == RCULL_CCW && area < 0.0f))) return 0;
    if (area < 0.0f) {
        const rvert_t* swap = b;
        b = c;
        c = swap;
        area = -area;
    }

    float inv = 1.0f / area;
    raster_edge_t ab = make_edge(a, b), bc = make_edge(b, c), ca = make_edge(c, a);
    int textured = tex && tex->bits;
    int perspective_uv = textured && st && st->perspective_uv &&
                         (a->rhw != b->rhw || a->rhw != c->rhw);
    float au = a->u, bu = b->u, cu = c->u;
    float av = a->v, bv = b->v, cv = c->v;
    if (perspective_uv) {
        au *= a->rhw; bu *= b->rhw; cu *= c->rhw;
        av *= a->rhw; bv *= b->rhw; cv *= c->rhw;
    }
    float base[3], to_b[3], to_c[3];
    uint32_t first_rgb = a->c & 0xFFFFFFu;
    int constant_rgb = !(((a->c ^ b->c) | (a->c ^ c->c)) & 0xFFFFFFu);
    for (unsigned i = 0; i < 3; i++) {
        unsigned shift = 8 * i;
        base[i] = (float)((a->c >> shift) & 0xFFu);
        to_b[i] = (float)((b->c >> shift) & 0xFFu) - base[i];
        to_c[i] = (float)((c->c >> shift) & 0xFFu) - base[i];
    }
    int depth_active = zb && zb->bits && st && (st->z_test || st->z_write);
    int use_vertex_alpha = fvf_has_diffuse && st &&
                           (st->modulate_vertex_alpha || st->lighting || !textured);
    if (use_vertex_alpha && !((a->c | b->c | c->c) >> 24) &&
        st->alpha_func && !compare_pixel(st->alpha_func, 0, st->alpha_ref)) return 0;
    float a0 = (float)(a->c >> 24), a1 = (float)(b->c >> 24), a2 = (float)(c->c >> 24);
    uint32_t drawn = 0;
    for (int y = y0; y <= y1; y++) {
        uint16_t* zrow = depth_active ? (uint16_t*)(zb->bits + (size_t)y * zb->pitch) : NULL;
        /* Direct3D 7 places pixel centers at integer screen coordinates. */
        float ab_row = ab.y * (float)y + ab.constant;
        float bc_row = bc.y * (float)y + bc.constant;
        float ca_row = ca.y * (float)y + ca.constant;
        for (int x = x0; x <= x1; x++) {
            float edge_ab = ab.x * (float)x + ab_row;
            float edge_bc = bc.x * (float)x + bc_row;
            float edge_ca = ca.x * (float)x + ca_row;
            if (edge_ab < 0.0f || (edge_ab == 0.0f && !ab.top_left) ||
                edge_bc < 0.0f || (edge_bc == 0.0f && !bc.top_left) ||
                edge_ca < 0.0f || (edge_ca == 0.0f && !ca.top_left)) continue;
            float bw = edge_ca * inv, cw = edge_ab * inv;
            float aw = 1.0f - bw - cw;

            /* Reject occluded fragments before sampling or interpolating color. */
            uint32_t nz = 0;
            if (zrow) {
                float zf = aw * a->z + bw * b->z + cw * c->z;
                if (zf < 0.0f) zf = 0.0f; else if (zf > 1.0f) zf = 1.0f;
                nz = (uint32_t)(zf * 65535.0f);
                if (st->z_test && !compare_pixel(st->z_func, nz, zrow[x])) continue;
            }

            /* Stage 0 CURRENT supplies diffuse alpha. In MODULATE mode a
             * zero vertex alpha makes the fragment transparent even when
             * its texture is opaque. Other texture-stage operations retain
             * the existing single-stage fallback. */
            uint32_t alpha = 0xFF;
            if (use_vertex_alpha)
                alpha = (uint32_t)(aw*a0 + bw*a1 + cw*a2 + 0.5f);
            uint32_t tc = 0;
            if (textured) {
                float u = aw * au + bw * bu + cw * cu;
                float v = aw * av + bw * bv + cw * cv;
                if (perspective_uv) {
                    float w = 1.0f / (aw * a->rhw + bw * b->rhw + cw * c->rhw);
                    u *= w;
                    v *= w;
                }
                tc = sample(tex, u, v, st);
                alpha = (alpha * ((tc >> 24) & 0xFF)) / 255;
            }
            if (st && st->alpha_func && !compare_pixel(st->alpha_func, alpha, st->alpha_ref)) continue;
            uint32_t col = first_rgb;
            if (!constant_rgb) {
                col = 0;
                for (unsigned i = 0; i < 3; i++) {
                    float value = base[i] + bw * to_b[i] + cw * to_c[i];
                    col |= (uint32_t)fminf(255.0f, fmaxf(0.0f, value)) << (8 * i);
                }
            }
            if (textured) col = modulate(tc, col);
            if (st && st->fog != RFOG_NONE) {
                float visibility = aw * a->fog_visibility + bw * b->fog_visibility
                                 + cw * c->fog_visibility;
                col = mix_color(col, st->fog_color,
                                (uint32_t)(fminf(1.0f, fmaxf(0.0f, visibility)) * 255.0f + 0.5f));
            }
            if (st && st->blend == RBLEND_ALPHA && alpha < 255)
                col = mix_color(col, unpack(rt, x, y), alpha);
            else if (st && st->blend == RBLEND_ADD)
                col = add_rgb(col, unpack(rt, x, y));
            put(rt, x, y, col);
            if (zrow && st->z_write) zrow[x] = (uint16_t)nz;
            drawn++;
        }
    }
    return drawn;
}

/* row-major 4x4 times (x,y,z,1) */
static void xform(const float* m, float x, float y, float z, float* o) {
    o[0] = x * m[0] + y * m[4] + z * m[8]  + m[12];
    o[1] = x * m[1] + y * m[5] + z * m[9]  + m[13];
    o[2] = x * m[2] + y * m[6] + z * m[10] + m[14];
    o[3] = x * m[3] + y * m[7] + z * m[11] + m[15];
}

static float dot3(const float* a, const float* b) {
    return a[0]*b[0] + a[1]*b[1] + a[2]*b[2];
}

static void normal_matrix(const float* world, float output[3][3]) {
    for (unsigned i = 0; i < 3; i++) {
        const float* a = world + 4 * ((i + 1) % 3);
        const float* b = world + 4 * ((i + 2) % 3);
        output[i][0] = a[1]*b[2] - a[2]*b[1];
        output[i][1] = a[2]*b[0] - a[0]*b[2];
        output[i][2] = a[0]*b[1] - a[1]*b[0];
    }
    float determinant = dot3(world, output[0]);
    float inverse = determinant != 0.0f && isfinite(determinant) ? 1.0f / determinant : 0.0f;
    for (unsigned i = 0; i < 3; i++)
        for (unsigned j = 0; j < 3; j++) output[i][j] *= inverse;
}

static float unit_range(float value) {
    /* As with fmaxf(0, NaN), unordered input maps to zero. */
    return value > 0.0f ? (value < 1.0f ? value : 1.0f) : 0.0f;
}

static uint32_t color_byte(float value) {
    return (uint32_t)(255.0f * unit_range(value) + 0.5f);
}

static const float* material_color(raster_material_source_t source, const float* constant,
                                   const float* color1, const float* color2) {
    if (source == RMATERIAL_COLOR1 && color1) return color1;
    if (source == RMATERIAL_COLOR2 && color2) return color2;
    return constant;
}

static void unpack_vertex_color(float rgba[4], uint32_t argb) {
    for (unsigned i = 0; i < 3; i++)
        rgba[i] = (float)((argb >> (16 - 8*i)) & 255) / 255.0f;
    rgba[3] = (float)(argb >> 24) / 255.0f;
}

static uint32_t vertex_lighting(const raster_lighting_t* state, const float matrix[3][3],
                                const float* position, const float* normal,
                                const float* color1, const float* color2) {
    const float* material_diffuse = material_color(state->diffuse_source, state->diffuse, color1, color2);
    const float* material_ambient = material_color(state->ambient_source, state->ambient, color1, color2);
    const float* material_emissive = material_color(state->emissive_source, state->emissive, color1, color2);
    float n[3], xyz[4], rgb[3];
    for (unsigned i = 0; i < 3; i++) {
        n[i] = normal[0]*matrix[0][i] + normal[1]*matrix[1][i] + normal[2]*matrix[2][i];
        float global = (float)((state->global_ambient >> (16 - 8*i)) & 255) / 255.0f;
        rgb[i] = material_emissive[i] + material_ambient[i] * global;
    }
    if (state->normalize_normals) {
        float length = sqrtf(dot3(n, n));
        if (length > 0.0f) for (unsigned i = 0; i < 3; i++) n[i] /= length;
    }
    xform(state->world, position[0], position[1], position[2], xyz);
    for (size_t j = 0; j < state->count; j++) {
        const raster_light_t* light = &state->lights[j];
        float toward[3], weight = 1.0f;
        if (light->type == RLIGHT_DIRECTIONAL) {
            for (unsigned i = 0; i < 3; i++) toward[i] = -light->direction[i];
        } else {
            for (unsigned i = 0; i < 3; i++) toward[i] = light->position[i] - xyz[i];
            float squared = dot3(toward, toward);
            float distance = sqrtf(squared);
            if (distance > light->range) continue;
            float attenuation = light->attenuation[0] + light->attenuation[1]*distance
                              + light->attenuation[2]*squared;
            if (attenuation <= 0.0f) continue;
            weight = 1.0f / attenuation;
            if (distance > 0.0f) for (unsigned i = 0; i < 3; i++) toward[i] /= distance;
            if (light->type == RLIGHT_SPOT) {
                float cone = -dot3(toward, light->direction);
                if (cone < light->outer_cos) continue;
                if (cone < light->inner_cos)
                    weight *= powf((cone - light->outer_cos) / (light->inner_cos - light->outer_cos),
                                   light->falloff);
            }
        }
        float diffuse = dot3(n, toward);
        if (!(diffuse > 0.0f)) diffuse = 0.0f;
        for (unsigned i = 0; i < 3; i++)
            rgb[i] += weight * (material_ambient[i]*light->ambient[i]
                             + diffuse*material_diffuse[i]*light->diffuse[i]);
    }
    return (color_byte(material_diffuse[3]) << 24) | (color_byte(rgb[0]) << 16)
         | (color_byte(rgb[1]) << 8) | color_byte(rgb[2]);
}

static uint32_t lit_vertex_color(const raster_lighting_t* lighting, const float matrix[3][3],
                                 const uint8_t* vertex, uint32_t fvf) {
    float position[3], normal[3], color1[4], color2[4];
    memcpy(position, vertex, sizeof position);
    memcpy(normal, vertex + 12, sizeof normal);
    const uint8_t* attributes = vertex + 24;
    if (fvf & RFVF_DIFFUSE) {
        uint32_t color;
        memcpy(&color, attributes, sizeof color);
        unpack_vertex_color(color1, color);
        attributes += 4;
    }
    if (fvf & RFVF_SPECULAR) {
        uint32_t color;
        memcpy(&color, attributes, sizeof color);
        unpack_vertex_color(color2, color);
    }
    return vertex_lighting(lighting, matrix, position, normal, (fvf & RFVF_DIFFUSE) ? color1 : NULL,
                           (fvf & RFVF_SPECULAR) ? color2 : NULL);
}

void raster_light_vertices(const raster_lighting_t* lighting, uint32_t fvf,
                           const uint8_t* vertices, uint32_t count, uint32_t* argb) {
    float matrix[3][3];
    normal_matrix(lighting->world, matrix);
    uint32_t stride = raster_stride(fvf);
    for (uint32_t i = 0; i < count; i++)
        argb[i] = lit_vertex_color(lighting, matrix, vertices + (size_t)i * stride, fvf);
}

float raster_fog_distance(const float* world_view, const float* xyz, raster_fog_t mode) {
    float eye[4];
    xform(world_view, xyz[0], xyz[1], xyz[2], eye);
    if (mode == RFOG_LINEAR_RANGE)
        return sqrtf(eye[0] * eye[0] + eye[1] * eye[1] + eye[2] * eye[2]);
    return fabsf(eye[2]);
}

static float vertex_fog_visibility(const rstate_t* st, const float* xyz) {
    if (!st->fog_view || !isfinite(st->fog_start) || !isfinite(st->fog_end) ||
        !(st->fog_end > st->fog_start)) return 1.0f;
    float distance = raster_fog_distance(st->fog_view, xyz, st->fog);
    return unit_range((st->fog_end - distance) / (st->fog_end - st->fog_start));
}

static float guest_fog_visibility(const rstate_t* st, uint32_t fvf, const uint8_t* vertex, const float* xyz) {
    if (st->fog == RFOG_SPECULAR_ALPHA && (fvf & RFVF_SPECULAR)) {
        uint32_t offset = (fvf & RFVF_XYZRHW) ? 16 : 12;
        if (fvf & RFVF_NORMAL) offset += 12;
        if (fvf & RFVF_DIFFUSE) offset += 4;
        return (float)vertex[offset + 3] / 255.0f;
    }
    if (st->fog == RFOG_LINEAR_DEPTH || st->fog == RFOG_LINEAR_RANGE)
        return vertex_fog_visibility(st, xyz);
    return 1.0f;
}

void raster_fog_vertices(const rstate_t* state, uint32_t fvf,
                         const uint8_t* vertices, uint32_t count, float* visibility) {
    uint32_t stride = raster_stride(fvf);
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t* vertex = vertices + (size_t)i * stride;
        float xyz[3];
        memcpy(xyz, vertex, sizeof xyz);
        visibility[i] = guest_fog_visibility(state, fvf, vertex, xyz);
    }
}

uint32_t raster_peek(const rsurf_t* s, int x, int y) {
    return s->bits && x >= 0 && x < s->w && y >= 0 && y < s->h
         ? unpack(s, x, y) : 0;
}

static void project_vertex(rvert_t* v, const raster_viewport_t* vp) {
    float w = v->clip[3];
    float iw = 1.0f / w;
    v->x = (float)vp->x + (v->clip[0] * iw * 0.5f + 0.5f) * (float)vp->w;
    v->y = (float)vp->y + (0.5f - v->clip[1] * iw * 0.5f) * (float)vp->h;
    /* A reciprocal followed by a multiplication can move a vertex off
     * the exact clip boundary and skip a row or column of pixels. */
    if (v->clip[0] == -w) v->x = (float)vp->x;
    if (v->clip[0] ==  w) v->x = (float)vp->x + vp->w;
    if (v->clip[1] ==  w) v->y = (float)vp->y;
    if (v->clip[1] == -w) v->y = (float)vp->y + vp->h;
    v->z = vp->min_z + v->clip[2] * iw * (vp->max_z - vp->min_z);
    v->rhw = iw;
    v->ok = isfinite(v->x) && isfinite(v->y) && isfinite(v->z);
}

typedef enum {
    CLIP_PROJECTABLE, CLIP_NEAR, CLIP_FAR, CLIP_LEFT, CLIP_RIGHT, CLIP_BOTTOM, CLIP_TOP
} clip_plane_t;

static double clip_distance(const rvert_t* vertex, clip_plane_t plane) {
    double w = vertex->clip[3];
    switch (plane) {
    case CLIP_PROJECTABLE: return w - min_projectable_w;
    case CLIP_NEAR: return vertex->clip[2];
    case CLIP_FAR: return w - vertex->clip[2];
    case CLIP_LEFT: return w + vertex->clip[0];
    case CLIP_RIGHT: return w - vertex->clip[0];
    case CLIP_BOTTOM: return w + vertex->clip[1];
    case CLIP_TOP: return w - vertex->clip[1];
    }
    return 0;
}

static unsigned clip_polygon(const rvert_t* in, unsigned count, rvert_t* out,
                             clip_plane_t plane, int perspective_uv) {
    unsigned n = 0;
    const rvert_t* previous = &in[count - 1];
    double prev_delta = clip_distance(previous, plane);
    for (unsigned i = 0; i < count; i++) {
        const rvert_t* current = &in[i];
        double delta = clip_distance(current, plane);
        if ((prev_delta < 0.0f && delta > 0.0f) || (prev_delta > 0.0f && delta < 0.0f)) {
            double t = prev_delta / (prev_delta - delta);
            rvert_t v = {0};
            for (unsigned j = 0; j < 4; j++)
                v.clip[j] = (float)((1.0 - t) * previous->clip[j] + t * current->clip[j]);
            switch (plane) {
            case CLIP_PROJECTABLE: v.clip[3] = min_projectable_w; break;
            case CLIP_NEAR: v.clip[2] = 0.0f; break;
            case CLIP_FAR: v.clip[2] = v.clip[3]; break;
            case CLIP_LEFT: v.clip[0] = -v.clip[3]; break;
            case CLIP_RIGHT: v.clip[0] = v.clip[3]; break;
            case CLIP_BOTTOM: v.clip[1] = -v.clip[3]; break;
            case CLIP_TOP: v.clip[1] = v.clip[3]; break;
            }
            /* Side clipping preserves the existing screen-linear diffuse,
             * fog and affine texture interpolation inside the viewport. */
            float screen_t = plane >= CLIP_LEFT ? (float)(t * current->clip[3] / v.clip[3]) : (float)t;
            float uv_t = perspective_uv ? (float)t : screen_t;
            v.u = previous->u + uv_t * (current->u - previous->u);
            v.v = previous->v + uv_t * (current->v - previous->v);
            v.fog_visibility = previous->fog_visibility
                             + screen_t * (current->fog_visibility - previous->fog_visibility);
            for (unsigned shift = 0; shift < 32; shift += 8) {
                float a = (float)((previous->c >> shift) & 255u);
                float b = (float)((current->c >> shift) & 255u);
                v.c |= (uint32_t)(a + screen_t * (b - a) + 0.5f) << shift;
            }
            out[n++] = v;
        }
        if (delta >= 0.0f) out[n++] = *current;
        previous = current;
        prev_delta = delta;
    }
    return n;
}

static uint32_t draw_triangle(const rsurf_t* rt, const rsurf_t* z, const rsurf_t* tex,
                              const rstate_t* st, int hasdif, const raster_viewport_t* vp,
                              const raster_viewport_t* clip,
                              const rvert_t* a, const rvert_t* b, const rvert_t* c) {
    if (!vp || (a->ok && b->ok && c->ok)) return tri(rt, z, tex, st, hasdif, clip, a, b, c);
    /* A convex polygon can add at most one vertex for each of the seven planes. */
    rvert_t vertices[10] = {*a, *b, *c};
    rvert_t clipped[10];
    for (unsigned i = 0; i < 3; i++)
        for (unsigned j = 0; j < 4; j++)
            if (!isfinite(vertices[i].clip[j])) return 0;

    rvert_t* polygon = vertices;
    rvert_t* output = clipped;
    unsigned count = 3;
    clip_plane_t last = st && !st->clip_depth ? CLIP_PROJECTABLE : CLIP_TOP;
    for (clip_plane_t plane = CLIP_PROJECTABLE; plane <= last; plane++) {
        count = clip_polygon(polygon, count, output, plane, st && st->perspective_uv);
        if (count < 3) return 0;
        rvert_t* swap = polygon;
        polygon = output;
        output = swap;
    }
    for (unsigned i = 0; i < count; i++) project_vertex(&polygon[i], vp);
    uint32_t drawn = 0;
    for (unsigned i = 2; i < count; i++)
        drawn += tri(rt, z, tex, st, hasdif, clip, &polygon[0], &polygon[i-1], &polygon[i]);
    return drawn;
}

static uint32_t draw_line(const rsurf_t* rt, const rsurf_t* z, const rsurf_t* tex,
                          const rstate_t* st, int hasdif, const raster_viewport_t* vp,
                          const raster_viewport_t* clip, const rvert_t* a, const rvert_t* b) {
    rvert_t ends[2] = {*a, *b};
    if (vp && (!a->ok || !b->ok)) {
        for (unsigned i = 0; i < 2; i++)
            for (unsigned j = 0; j < 4; j++) if (!isfinite(ends[i].clip[j])) return 0;
        clip_plane_t last = st && !st->clip_depth ? CLIP_PROJECTABLE : CLIP_TOP;
        for (clip_plane_t plane = CLIP_PROJECTABLE; plane <= last; plane++) {
            double da = clip_distance(&ends[0], plane), db = clip_distance(&ends[1], plane);
            if (da <= 0.0 && db <= 0.0 && (da < 0.0 || db < 0.0)) return 0;
            if (da < 0.0 || db < 0.0) {
                /* Treat the segment as a closed two-edge polygon. The middle
                 * vertex of its three outputs is the surviving endpoint. */
                rvert_t clipped[3];
                if (clip_polygon(ends, 2, clipped, plane, st && st->perspective_uv) != 3) return 0;
                ends[da < 0.0 ? 0 : 1] = da < 0.0 ? clipped[0] : clipped[2];
            }
        }
        project_vertex(&ends[0], vp);
        project_vertex(&ends[1], vp);
    }
    if (!ends[0].ok || !ends[1].ok || !isfinite(ends[0].x) || !isfinite(ends[0].y) ||
        !isfinite(ends[1].x) || !isfinite(ends[1].y)) return 0;
    float dx = ends[1].x - ends[0].x, dy = ends[1].y - ends[0].y;
    if (!isfinite(dx) || !isfinite(dy) || (dx == 0.0f && dy == 0.0f)) return 0;

    /* Expand along the minor axis. Keep the existing per-pixel texture,
     * depth, alpha and fog rules, and omit polygon culling for a line. */
    rvert_t corners[4] = {ends[0], ends[0], ends[1], ends[1]};
    if (fabsf(dx) >= fabsf(dy)) {
        corners[0].y -= 0.5f; corners[1].y += 0.5f;
        corners[2].y -= 0.5f; corners[3].y += 0.5f;
    } else {
        corners[0].x -= 0.5f; corners[1].x += 0.5f;
        corners[2].x -= 0.5f; corners[3].x += 0.5f;
    }
    rstate_t line_state;
    if (st) {
        line_state = *st;
        line_state.cull = RCULL_NONE;
        st = &line_state;
    }
    return tri(rt, z, tex, st, hasdif, clip, &corners[0], &corners[1], &corners[2]) +
           tri(rt, z, tex, st, hasdif, clip, &corners[1], &corners[3], &corners[2]);
}

uint32_t raster_draw(const rsurf_t* rt, const rsurf_t* z, const rsurf_t* tex,
                     int prim, uint32_t fvf, const uint8_t* v, uint32_t nvert,
                     const uint16_t* idx, uint32_t nidx,
                     const float* wvp, const int* vp,
                     const rstate_t* st) {
    if (!rt || !rt->bits || !v || !nvert) return 0;
    if (st && st->bounds_only && !st->bounds) return 0;
    uint32_t stride = raster_stride(fvf);
    if (!stride) return 0;

    /* Where each element sits inside a vertex. */
    uint32_t off = (fvf & RFVF_XYZRHW) ? 16 : 12;
    if (fvf & RFVF_NORMAL) off += 12;
    uint32_t off_diffuse = (fvf & RFVF_DIFFUSE) ? off : 0xFFFFFFFFu;
    if (fvf & RFVF_DIFFUSE) off += 4;
    if (fvf & RFVF_SPECULAR) off += 4;
    uint32_t ntex = (fvf & RFVF_TEXMASK) >> RFVF_TEXSHIFT;
    uint32_t off_uv = ntex ? off : 0xFFFFFFFFu;

    int vx = vp ? vp[0] : 0, vy = vp ? vp[1] : 0;
    int vw = vp && vp[2] ? vp[2] : rt->w;
    int vh = vp && vp[3] ? vp[3] : rt->h;
    /* The viewport restricts framebuffer writes even for XYZRHW and with
     * geometry clipping disabled. Intersect it with the target once. */
    int64_t right = (int64_t)vx + vw, bottom = (int64_t)vy + vh;
    int left = vx > 0 ? vx : 0, top = vy > 0 ? vy : 0;
    if (right > rt->w) right = rt->w;
    if (bottom > rt->h) bottom = rt->h;
    if (right <= left || bottom <= top) return 0;
    raster_viewport_t clip = {.x = left, .y = top, .w = (int)right - left, .h = (int)bottom - top};
    raster_viewport_t viewport = {vx, vy, vw, vh, 0.0f, 1.0f};
    if (st && st->viewport_depth) {
        viewport.min_z = st->viewport_depth[0];
        viewport.max_z = st->viewport_depth[1];
    }

    rvert_t small[96];
    rvert_t* tv = nvert <= 96 ? small : (rvert_t*)malloc(sizeof(rvert_t) * nvert);
    if (!tv) return 0;

    const raster_viewport_t* projection = (fvf & RFVF_XYZRHW) || !wvp ? NULL : &viewport;
    const raster_lighting_t* lighting = projection && (fvf & RFVF_NORMAL) && st ? st->lighting : NULL;
    float normals[3][3];
    if (lighting) normal_matrix(lighting->world, normals);

    for (uint32_t i = 0; i < nvert; i++) {
        const uint8_t* p = v + (size_t)i * stride;
        float f[4];
        memcpy(f, p, 12);
        tv[i].ok = 1;
        tv[i].rhw = 1.0f;
        tv[i].fog_visibility = 1.0f;
        if (st && !st->bounds_only && st->fog)
            tv[i].fog_visibility = st->evaluated_fog ? st->evaluated_fog[i] : guest_fog_visibility(st, fvf, p, f);
        if (fvf & RFVF_XYZRHW) {
            memcpy(&f[3], p + 12, 4);
            if (isfinite(f[3]) && f[3] > 0.0f) tv[i].rhw = f[3];
            tv[i].x = f[0];
            tv[i].y = f[1];
            tv[i].z = f[2];
        } else if (wvp) {
            xform(wvp, f[0], f[1], f[2], tv[i].clip);
            tv[i].ok = 0;
            tv[i].x = tv[i].y = tv[i].z = 0.0f;
            const float* pclip = tv[i].clip;
            float w = pclip[3];
            if (w >= min_projectable_w &&
                ((st && !st->clip_depth) || (pclip[2] >= 0.0f && pclip[2] <= w &&
                                             fabsf(pclip[0]) <= w && fabsf(pclip[1]) <= w)))
                project_vertex(&tv[i], &viewport);
        } else {
            /* No transform to apply and positions that are not in screen
             * space: nothing honest to draw. */
            tv[i].ok = 0;
            tv[i].x = tv[i].y = tv[i].z = 0.0f;
        }
        tv[i].c = (off_diffuse != 0xFFFFFFFFu)
                ? *(const uint32_t*)(p + off_diffuse) : 0xFFFFFFFFu;
        if (st && st->evaluated_diffuse) tv[i].c = st->evaluated_diffuse[i];
        else if (lighting) tv[i].c = lit_vertex_color(lighting, normals, p, fvf);
        if (off_uv != 0xFFFFFFFFu) {
            memcpy(&tv[i].u, p + off_uv, 4);
            memcpy(&tv[i].v, p + off_uv + 4, 4);
        } else {
            tv[i].u = tv[i].v = 0.0f;
        }
    }

    int hasdif = lighting || (st && st->evaluated_diffuse) || off_diffuse != 0xFFFFFFFFu;
    uint32_t n = idx ? nidx : nvert, drawn = 0;
#define VI(k) (idx ? (uint32_t)idx[(k)] : (k))
    switch (prim) {
    case RP_LINELIST:
    case RP_LINESTRIP:
        for (uint32_t k = 0; k + 1 < n; k += prim == RP_LINELIST ? 2 : 1)
            if (VI(k) < nvert && VI(k + 1) < nvert)
                drawn += draw_line(rt, z, tex, st, hasdif, projection, &clip, &tv[VI(k)], &tv[VI(k + 1)]);
        break;
    case RP_TRIANGLELIST:
        for (uint32_t k = 0; k + 2 < n; k += 3)
            if (VI(k) < nvert && VI(k + 1) < nvert && VI(k + 2) < nvert)
                drawn += draw_triangle(rt, z, tex, st, hasdif, projection, &clip, &tv[VI(k)],
                             &tv[VI(k + 1)], &tv[VI(k + 2)]);
        break;
    case RP_TRIANGLESTRIP:
        for (uint32_t k = 0; k + 2 < n; k++)
            if (VI(k) < nvert && VI(k + 1) < nvert && VI(k + 2) < nvert)
                drawn += draw_triangle(rt, z, tex, st, hasdif, projection, &clip,
                             &tv[VI(k + (k & 1u))], &tv[VI(k + 1u - (k & 1u))], &tv[VI(k + 2)]);
        break;
    case RP_TRIANGLEFAN:
        for (uint32_t k = 1; k + 1 < n; k++)
            if (VI(0) < nvert && VI(k) < nvert && VI(k + 1) < nvert)
                drawn += draw_triangle(rt, z, tex, st, hasdif, projection, &clip, &tv[VI(0)], &tv[VI(k)],
                             &tv[VI(k + 1)]);
        break;
    case RP_POINTLIST:
        for (uint32_t k = 0; k < n; k++) {
            uint32_t j = VI(k);
            if (j >= nvert || !tv[j].ok) continue;
            int x = (int)tv[j].x, y = (int)tv[j].y;
            if (x < left || y < top || x >= right || y >= bottom) continue;
            if (st && st->bounds) include_bounds(st->bounds, x, x, y, y);
            if (st && st->bounds_only) continue;
            put(rt, x, y, tv[j].c & 0xFFFFFF);
            drawn++;
        }
        break;
    default: break;
    }
#undef VI
    if (tv != small) free(tv);
    return drawn;
}

#ifdef RASTER_MAIN
#include <assert.h>
#include <stdio.h>

/* One triangle, screen space, no texture: the middle is filled, the corner
 * outside it is not, and the edge functions accept both windings. */
int main(void) {
    {
        uint32_t pixels[] = {0x00000000u, 0xFFFF0000u, 0xFF00FF00u, 0x000000FFu};
        const rsurf_t texture = {(uint8_t*)pixels, 2, 2, 8, 32, RPF_ARGB8888};
        rstate_t state = {.linear_filter = 1};
        assert(sample(&texture, 0.5f, 0.5f, &state) == 0x80404040u);
        assert(sample(&texture, 0.0f, 0.25f, &state) == 0x00000000u);
        state.address_u = RADDR_WRAP;
        assert(sample(&texture, 0.0f, 0.25f, &state) == 0x80800000u);
        assert(sample(&texture, -0.25f, 0.25f, &state) == 0xFFFF0000u);
        state.address_u = RADDR_MIRROR;
        assert(sample(&texture, -0.25f, 0.25f, &state) == 0x00000000u);
    }
    assert(add_rgb(0, 0x00383CA8u) == 0x00383CA8u);
    assert(add_rgb(0x0080A010u, 0x00A05040u) == 0x00FFF050u);
    assert(point_texel(1.25f, 4, RADDR_WRAP) == 1);
    assert(point_texel(-0.25f, 4, RADDR_WRAP) == 3);
    assert(point_texel(1.0f, 4, RADDR_WRAP) == 0);
    assert(point_texel(1.25f, 4, RADDR_MIRROR) == 3);
    assert(point_texel(-0.25f, 4, RADDR_MIRROR) == 1);
    assert(point_texel(1.25f, 4, RADDR_CLAMP) == 3);
    static uint32_t pix[64 * 64];
    rsurf_t rt = {(uint8_t*)pix, 64, 64, 64 * 4, 32, RPF_XRGB8888};

    typedef struct { float x, y, z, rhw; uint32_t c; } tlv_t;
    tlv_t v[3] = {
        {2.0f,  2.0f,  0.0f, 1.0f, 0xFFFF0000u},
        {60.0f, 2.0f,  0.0f, 1.0f, 0xFF00FF00u},
        {2.0f,  60.0f, 0.0f, 1.0f, 0xFF0000FFu},
    };
    uint32_t fvf = RFVF_XYZRHW | RFVF_DIFFUSE;
    assert(raster_stride(fvf) == 20);
    assert(raster_stride(RFVF_XYZ | RFVF_DIFFUSE | 0x100) == 24);
    assert(raster_stride(0) == 0);

    {
        const float world[16] = {2,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
        const float vertex[3] = {0,0,0}, up[3] = {0,0,1}, down[3] = {0,0,-1};
        const raster_light_t lights[] = {
            {.type = RLIGHT_DIRECTIONAL, .diffuse = {1,0,0}, .direction = {0,0,-1}},
            {.type = RLIGHT_POINT, .diffuse = {0,1,0}, .position = {0,0,2},
             .range = 2, .attenuation = {0,1,0}},
        };
        const raster_lighting_t lighting = {.world = world, .lights = lights, .count = 2,
            .global_ambient = 0x000000FF, .diffuse = {1,1,1,0.5f}, .ambient = {0,0,0.25f},
            .emissive = {0,0,0.25f}, .normalize_normals = 1};
        float normals[3][3];
        normal_matrix(world, normals);
        assert(normals[0][0] == 0.5f && normals[2][2] == 1.0f);
        assert(vertex_lighting(&lighting, normals, vertex, up, NULL, NULL) == 0x80FF8080u);
        assert(vertex_lighting(&lighting, normals, vertex, down, NULL, NULL) == 0x80000080u);
        const float distant[3] = {0,0,-1};
        assert(vertex_lighting(&lighting, normals, distant, up, NULL, NULL) == 0x80FF0080u);
    }

    /* A requested vertex source falls back to the material if that FVF
     * attribute is absent. The selected diffuse color supplies alpha too. */
    {
        const float identity[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
        const raster_light_t light = {
            .type = RLIGHT_DIRECTIONAL, .diffuse = {1,1,1}, .direction = {0,0,-1}
        };
        raster_lighting_t lighting = {.world = identity, .lights = &light, .count = 1,
            .global_ambient = 0x00FFFFFFu, .diffuse = {0,0,1,0.25f},
            .diffuse_source = RMATERIAL_COLOR2};
        const struct { float xyz[3], normal[3]; uint32_t diffuse, specular; } colored = {
            {0,0,0.5f}, {0,0,1}, 0x80C00000u, 0x4000C000u
        };
        const rstate_t state = {.lighting = &lighting};
        const uint32_t lit_fvf = RFVF_XYZ | RFVF_NORMAL | RFVF_DIFFUSE;
        const uint8_t* source = (const uint8_t*)&colored;
        assert(raster_draw(&rt, NULL, NULL, RP_POINTLIST, lit_fvf, source, 1,
                           NULL, 0, identity, NULL, &state) == 1);
        assert(raster_peek(&rt, 32, 32) == 0xFF0000FFu);
        assert(raster_draw(&rt, NULL, NULL, RP_POINTLIST, lit_fvf | RFVF_SPECULAR, source, 1,
                           NULL, 0, identity, NULL, &state) == 1);
        assert(raster_peek(&rt, 32, 32) == 0xFF00C000u);

        float normals[3][3], color1[4], color2[4];
        normal_matrix(identity, normals);
        unpack_vertex_color(color1, colored.diffuse);
        unpack_vertex_color(color2, colored.specular);
        lighting.ambient_source = RMATERIAL_COLOR1;
        lighting.emissive_source = RMATERIAL_COLOR2;
        assert(vertex_lighting(&lighting, normals, colored.xyz, colored.normal,
                               color1, color2) == 0x40C0FF00u);
    }

    /* Fog from transformed vertices uses the independent specular alpha. */
    {
        struct { float x, y, z, rhw; uint32_t diffuse, specular; } fogged[3] = {
            {2, 2, 0, 1, 0xFFFF0000u, 0x00000000u},
            {60, 2, 0, 1, 0xFFFF0000u, 0x00000000u},
            {2, 60, 0, 1, 0xFFFF0000u, 0x00000000u},
        };
        rstate_t fog = {.fog = RFOG_SPECULAR_ALPHA, .fog_color = 0x000000FFu};
        raster_draw(&rt, NULL, NULL, RP_TRIANGLELIST, fvf | RFVF_SPECULAR,
                    (const uint8_t*)fogged, 3, NULL, 0, NULL, NULL, &fog);
        assert(pix[10 * 64 + 10] == 0x000000FFu);
        float visibility[3];
        raster_fog_vertices(&fog, fvf | RFVF_SPECULAR, (const uint8_t*)fogged, 3, visibility);
        const uint32_t diffuse[] = {0xFF00FF00u, 0xFF00FF00u, 0xFF00FF00u};
        for (unsigned i = 0; i < 3; ++i) fogged[i].specular = 0xFF000000u;
        fog.evaluated_fog = visibility;
        fog.evaluated_diffuse = diffuse;
        assert(raster_draw(&rt, NULL, NULL, RP_TRIANGLELIST, fvf | RFVF_SPECULAR,
                           (const uint8_t*)fogged, 3, NULL, 0, NULL, NULL, &fog) > 1000);
        assert(pix[10 * 64 + 10] == 0x000000FFu);
        for (unsigned i = 0; i < 3; ++i) visibility[i] = 1.0f;
        raster_draw(&rt, NULL, NULL, RP_TRIANGLELIST, fvf | RFVF_SPECULAR,
                    (const uint8_t*)fogged, 3, NULL, 0, NULL, NULL, &fog);
        assert(pix[10 * 64 + 10] == 0x0000FF00u);
    }

    memset(pix, 0, sizeof pix);
    uint32_t drawn = raster_draw(&rt, NULL, NULL, RP_TRIANGLELIST, fvf,
                                 (const uint8_t*)v, 3, NULL, 0, NULL, NULL, NULL);
    assert(drawn > 1000);                      /* about half of 58x58 */
    assert(pix[10 * 64 + 10] != 0);            /* inside */
    assert(pix[60 * 64 + 60] == 0);            /* outside, past the diagonal */

    /* Reversed winding must draw the same pixels. */
    static uint32_t pix2[64 * 64];
    rsurf_t rt2 = {(uint8_t*)pix2, 64, 64, 64 * 4, 32, RPF_XRGB8888};
    memset(pix2, 0, sizeof pix2);
    tlv_t r[3] = {v[0], v[2], v[1]};
    uint32_t drawn2 = raster_draw(&rt2, NULL, NULL, RP_TRIANGLELIST, fvf,
                                  (const uint8_t*)r, 3, NULL, 0, NULL, NULL, NULL);
    /* Same coverage AND the same colours: the weights follow the vertices, so
     * reversing the winding is not supposed to change a pixel. */
    assert(drawn2 == drawn);
    {
        rstate_t state = {.cull = RCULL_CCW};
        const tlv_t strip[] = {v[0], v[1], v[2], {60, 60, 0, 1, 0xFFFFFFFFu}};
        assert(raster_draw(&rt2, NULL, NULL, RP_TRIANGLELIST, fvf,
                           (const uint8_t*)r, 3, NULL, 0, NULL, NULL, &state) == 0);
        assert(raster_draw(&rt2, NULL, NULL, RP_TRIANGLESTRIP, fvf,
                           (const uint8_t*)strip, 4, NULL, 0, NULL, NULL, &state) > 2 * drawn - 100);
        state.cull = RCULL_CW;
        assert(raster_draw(&rt2, NULL, NULL, RP_TRIANGLELIST, fvf,
                           (const uint8_t*)v, 3, NULL, 0, NULL, NULL, &state) == 0);
        assert(raster_draw(&rt2, NULL, NULL, RP_TRIANGLELIST, fvf,
                           (const uint8_t*)r, 3, NULL, 0, NULL, NULL, &state) == drawn);
        memset(pix2, 0, sizeof pix2);
        raster_draw(&rt2, NULL, NULL, RP_TRIANGLELIST, fvf,
                    (const uint8_t*)r, 3, NULL, 0, NULL, NULL, NULL);
    }
    { int cov = 0;
      for (int i = 0; i < 64 * 64; i++)
          if ((pix[i] != 0) != (pix2[i] != 0)) cov++;
      assert(cov == 0); }

    /* Two additive triangles must cover their shared edge exactly once.
     * The expected masks were captured from the native Direct3D 7 RGB device. */
    {
        tlv_t square[] = {
            {8.25f,8.25f,0,1,0xFF400000}, {12.25f,8.25f,0,1,0xFF400000}, {8.25f,12.25f,0,1,0xFF400000},
            {12.25f,8.25f,0,1,0xFF004000}, {12.25f,12.25f,0,1,0xFF004000}, {8.25f,12.25f,0,1,0xFF004000},
        };
        const char* masks[2][4] = {{"RRRG", "RRGG", "RGGG", "GGGG"},
                                   {"RRRR", "RRRG", "RRGG", "RGGG"}};
        const rstate_t additive = {.blend = RBLEND_ADD};
        for (int test = 0; test < 2; test++) {
            int origin = 9 - test;
            memset(pix2, 0, sizeof pix2);
            assert(raster_draw(&rt2, NULL, NULL, RP_TRIANGLELIST, fvf,
                               (const uint8_t*)square, 6, NULL, 0, NULL, NULL, &additive) == 16);
            for (int y = 0; y < 4; y++) for (int x = 0; x < 4; x++) {
                uint32_t pixel = pix2[(origin + y) * 64 + origin + x];
                assert(pixel == (masks[test][y][x] == 'R' ? 0x400000u : 0x004000u));
            }
            for (int i = 0; i < 6; i++) {
                square[i].x -= 0.25f;
                square[i].y -= 0.25f;
            }
        }
    }

    /* A texture modulates, and 16bpp writes go through the 565 pack. */
    static uint16_t tpix[4 * 4];
    for (int i = 0; i < 16; i++) tpix[i] = 0xF800;      /* red */
    rsurf_t tex = {(uint8_t*)tpix, 4, 4, 4 * 2, 16, RPF_RGB565};
    struct { float x, y, z, rhw; uint32_t c; float u, v; } t[3] = {
        {2.0f,  2.0f,  0.0f, 1.0f, 0xFFFFFFFFu, 0.0f, 0.0f},
        {60.0f, 2.0f,  0.0f, 1.0f, 0xFFFFFFFFu, 1.0f, 0.0f},
        {2.0f,  60.0f, 0.0f, 1.0f, 0xFFFFFFFFu, 0.0f, 1.0f},
    };
    static uint16_t out[64 * 64];
    rsurf_t rt3 = {(uint8_t*)out, 64, 64, 64 * 2, 16, RPF_RGB565};
    memset(out, 0, sizeof out);
    uint32_t fvft = RFVF_XYZRHW | RFVF_DIFFUSE | 0x100;
    assert(raster_stride(fvft) == 28);
    raster_draw(&rt3, NULL, &tex, RP_TRIANGLELIST, fvft, (const uint8_t*)t, 3,
                NULL, 0, NULL, NULL, NULL);
    assert(out[10 * 64 + 10] == 0xF800);       /* white * red = red */

    {
        /* D3D7 RGB SELECTARG1 returned F0F0F0 for FFFF and 303030 for F333.
         * An alpha test with EQUAL matched 0, 51, 136 and 255 respectively. */
        uint16_t packed[] = {0x0FFF, 0x3FFF, 0x8FFF, 0xFFFF, 0xF333, 0xF93D};
        const rsurf_t tex4444 = {(uint8_t*)packed, 6, 1, sizeof packed, 16, RPF_ARGB4444};
        assert(raster_peek(&tex4444, 0, 0) == 0x00F0F0F0u);
        assert(raster_peek(&tex4444, 1, 0) == 0x33F0F0F0u);
        assert(raster_peek(&tex4444, 2, 0) == 0x88F0F0F0u);
        assert(raster_peek(&tex4444, 3, 0) == 0xFFF0F0F0u);
        assert(raster_peek(&tex4444, 4, 0) == 0xFF303030u);
        assert(raster_peek(&tex4444, 5, 0) == 0xFF9030D0u);
    }

    {
        const rstate_t st = {.alpha_func = 5, .modulate_vertex_alpha = 1};
        memset(out, 0, sizeof out);
        for (int i = 0; i < 3; i++) t[i].c = 0x00FFFFFFu;
        assert(raster_draw(&rt3, NULL, &tex, RP_TRIANGLELIST, fvft, (const uint8_t*)t,
                           3, NULL, 0, NULL, NULL, &st) == 0);
        assert(out[10 * 64 + 10] == 0);
        for (int i = 0; i < 3; i++) t[i].c = 0xFFFFFFFFu;
        raster_draw(&rt3, NULL, &tex, RP_TRIANGLELIST, fvft, (const uint8_t*)t,
                    3, NULL, 0, NULL, NULL, &st);
        assert(out[10 * 64 + 10] == 0xF800);
    }

    /* A nearer texel covers more screen space when reciprocal W differs. */
    {
        const uint32_t colors[] = {0x00FF0000, 0x0000FF00};
        const rsurf_t bands = {(uint8_t*)colors, 2, 1, 8, 32, RPF_XRGB8888};
        rstate_t perspective_state = {.perspective_uv = 1};
        t[1].rhw = 0.25f;
        raster_draw(&rt, NULL, &bands, RP_TRIANGLELIST, fvft, (const uint8_t*)t,
                    3, NULL, 0, NULL, NULL, NULL);
        assert(pix[10 * 64 + 31] == colors[1]);
        raster_draw(&rt, NULL, &bands, RP_TRIANGLELIST, fvft, (const uint8_t*)t,
                    3, NULL, 0, NULL, NULL, &perspective_state);
        assert(pix[10 * 64 + 31] == colors[0]);
        t[1].rhw = 1.0f;
    }

    /* ARGB1555 must decode as 1555, which is the bug that made the front end
     * draw a solid red panel over its own title. 0x7C00 is pure red in 1555
     * and pure green-ish in 565. */
    {
        static uint16_t t15[4];
        for (int i = 0; i < 4; i++) t15[i] = 0xFC00;   /* opaque red */
        rsurf_t tex15 = {(uint8_t*)t15, 2, 2, 2 * 2, 16, RPF_ARGB1555};
        memset(out, 0, sizeof out);
        raster_draw(&rt3, NULL, &tex15, RP_TRIANGLELIST, fvft, (const uint8_t*)t, 3,
                    NULL, 0, NULL, NULL, NULL);
        assert(out[10 * 64 + 10] == 0xF800);           /* red in the 565 target */
        /* ...and a transparent 1555 pixel is discarded by the alpha test. */
        for (int i = 0; i < 4; i++) t15[i] = 0x7C00;   /* alpha bit clear */
        rstate_t st = {.alpha_func = 5};    /* GREATER */
        memset(out, 0, sizeof out);
        raster_draw(&rt3, NULL, &tex15, RP_TRIANGLELIST, fvft, (const uint8_t*)t, 3,
                    NULL, 0, NULL, NULL, &st);
        assert(out[10 * 64 + 10] == 0);
        st.alpha_func = 3;                 /* EQUAL */
        raster_draw(&rt3, NULL, &tex15, RP_TRIANGLELIST, fvft, (const uint8_t*)t, 3,
                    NULL, 0, NULL, NULL, &st);
        assert(out[10 * 64 + 10] == 0xF800);
        st.alpha_func = 6;                 /* NOTEQUAL */
        memset(out, 0, sizeof out);
        raster_draw(&rt3, NULL, &tex15, RP_TRIANGLELIST, fvft, (const uint8_t*)t, 3,
                    NULL, 0, NULL, NULL, &st);
        assert(out[10 * 64 + 10] == 0);
    }

    /* An untransformed FVF with no matrix draws nothing rather than garbage. */
    memset(pix, 0, sizeof pix);
    struct { float x, y, z; uint32_t c; } u[3] = {
        {0.0f, 0.0f, 0.0f, 0xFFFFFFFFu},
        {1.0f, 0.0f, 0.0f, 0xFFFFFFFFu},
        {0.0f, 1.0f, 0.0f, 0xFFFFFFFFu},
    };
    assert(raster_draw(&rt, NULL, NULL, RP_TRIANGLELIST, RFVF_XYZ | RFVF_DIFFUSE,
                       (const uint8_t*)u, 3, NULL, 0, NULL, NULL, NULL) == 0);

    /* ...and with an identity matrix it lands in the viewport. */
    static const float I[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    {
        rstate_t fog = {
            .fog = RFOG_LINEAR_DEPTH, .fog_view = I, .fog_start = 2.0f, .fog_end = 10.0f,
        };
        const float xyz[3] = {6.0f, 0.0f, 6.0f};
        assert(vertex_fog_visibility(&fog, xyz) == 0.5f);
        fog.fog = RFOG_LINEAR_RANGE;
        assert(vertex_fog_visibility(&fog, xyz) < 0.25f);
    }
    int vp[4] = {0, 0, 64, 64};
    struct { float x, y, z; uint32_t c; } q[3] = {
        {-0.9f, -0.9f, 0.5f, 0xFFFFFFFFu},
        { 0.9f, -0.9f, 0.5f, 0xFFFFFFFFu},
        {-0.9f,  0.9f, 0.5f, 0xFFFFFFFFu},
    };
    memset(pix, 0, sizeof pix);
    raster_bounds_t bounds = {0};
    rstate_t extent_state = {.bounds = &bounds};
    assert(raster_draw(&rt, NULL, NULL, RP_TRIANGLELIST, RFVF_XYZ | RFVF_DIFFUSE,
                       (const uint8_t*)q, 3, NULL, 0, I, vp, &extent_state) > 1000);
    assert(bounds.valid && bounds.left == 3 && bounds.right == 61);
    assert(bounds.top == 3 && bounds.bottom == 61);
    vp[0] = 8;
    assert(raster_draw(&rt, NULL, NULL, RP_TRIANGLELIST, RFVF_XYZ | RFVF_DIFFUSE,
                       (const uint8_t*)q, 3, NULL, 0, I, vp, &extent_state) > 1000);
    assert(bounds.left == 3 && bounds.right == 63);
    uint32_t before = pix[20 * 64 + 20];
    extent_state.bounds_only = 1;
    bounds = (raster_bounds_t){0};
    assert(!raster_draw(&rt, NULL, NULL, RP_TRIANGLELIST, RFVF_XYZ | RFVF_DIFFUSE,
                        (const uint8_t*)q, 3, NULL, 0, I, vp, &extent_state));
    assert(bounds.valid && bounds.left == 11 && bounds.right == 63);
    assert(pix[20 * 64 + 20] == before);

    {
        /* The native D3D7 RGB device clips both FVF paths to this inset
         * viewport with D3DRENDERSTATE_CLIPPING on or off. */
        const int inset[] = {4, 6, 24, 20};
        const struct { float x, y, z, rhw; uint32_t c; } tl[] = {
            {0,0,.125f,1,0xFFFFFFFFu}, {32,0,.125f,1,0xFFFFFFFFu},
            {0,32,.125f,1,0xFFFFFFFFu}, {32,32,.125f,1,0xFFFFFFFFu},
        };
        const struct { float x, y, z; uint32_t c; } world[] = {
            {-2,2,.125f,0xFFFFFFFFu}, {2,2,.125f,0xFFFFFFFFu},
            {-2,-2,.125f,0xFFFFFFFFu}, {2,-2,.125f,0xFFFFFFFFu},
        };
        uint16_t depths[64 * 64];
        const rsurf_t depth = {(uint8_t*)depths, 64, 64, 64 * 2, 16, RPF_UNKNOWN};
        const float depth_range[] = {.25f, .75f};
        rstate_t viewport_state = {.z_write = 1, .viewport_depth = depth_range};
        for (int i = 0; i < 4; i++) {
            int transformed = i < 2;
            viewport_state.clip_depth = i & 1;
            memset(pix, 0, sizeof pix);
            memset(depths, 0, sizeof depths);
            assert(raster_draw(&rt, &depth, NULL, RP_TRIANGLESTRIP,
                               (transformed ? RFVF_XYZRHW : RFVF_XYZ) | RFVF_DIFFUSE,
                               transformed ? (const uint8_t*)tl : (const uint8_t*)world,
                               4, NULL, 0, I, inset, &viewport_state) == 24 * 20);
            assert(depths[16 * 64 + 16] == (transformed ? 8191 : 20479));
            for (int y = 0; y < rt.h; y++)
                for (int x = 0; x < rt.w; x++)
                    assert(pix[y * rt.w + x] ==
                           ((x >= 4 && x < 28 && y >= 6 && y < 26) ? 0xFFFFFFu : 0));
        }

        /* w * (1 / w) can round below one. Newly clipped vertices still
         * lie exactly on the screen edges, including the first pixel row. */
        const float wide_w[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,41};
        const struct { float x, y, z; uint32_t c; } wide_quad[] = {
            {-82,82,.5f,0xFFFFFFFFu}, {82,82,.5f,0xFFFFFFFFu},
            {-82,-82,.5f,0xFFFFFFFFu}, {82,-82,.5f,0xFFFFFFFFu},
        };
        memset(pix, 0, sizeof pix);
        assert(raster_draw(&rt, NULL, NULL, RP_TRIANGLESTRIP, RFVF_XYZ | RFVF_DIFFUSE,
                           (const uint8_t*)wide_quad, 4, NULL, 0, wide_w, inset, NULL) == 24 * 20);
        assert(pix[6 * rt.w + 4] == 0xFFFFFFu);
    }

    /* A large off-screen triangle still crosses the center diagonal. */
    {
        const float extents[] = {2.0f, 100.0f, 10000.0f, 1e6f, 1e8f};
        for (size_t i = 0; i < sizeof extents / sizeof extents[0]; i++) {
            float span = extents[i];
            const struct { float x, y, z; uint32_t c; } wide[] = {
                {-span,-span,.5f,0xFFFFFFFFu}, {span,span,.5f,0xFFFFFFFFu},
                {span,-span,.5f,0xFFFFFFFFu},
            };
            memset(pix, 0, sizeof pix);
            vp[0] = 0;
            raster_draw(&rt, NULL, NULL, RP_TRIANGLELIST, RFVF_XYZ | RFVF_DIFFUSE,
                        (const uint8_t*)wide, 3, NULL, 0, I, vp, NULL);
            for (int y = 0; y < rt.h; y++)
                for (int x = 0; x < rt.w; x++)
                    if (x + y != 64)
                        assert(pix[y * rt.w + x] == (x + y > 64 ? 0xFFFFFFu : 0));
        }
    }

    /* A triangle crossing the near plane still covers its visible part. */
    static const float perspective[16] = {1,0,0,0, 0,1,0,0, 0,0,1,1, 0,0,-0.5f,0};
    q[0].x = -0.55f; q[0].y = -0.55f; q[0].z = 1.0f;
    q[1].x = 0.55f; q[1].y = -0.55f; q[1].z = 1.0f;
    q[2].x = 0.0f; q[2].y = 1.0f; q[2].z = -1.0f;
    vp[0] = 0;
    assert(raster_draw(&rt, NULL, NULL, RP_TRIANGLELIST, RFVF_XYZ | RFVF_DIFFUSE,
                       (const uint8_t*)q, 3, NULL, 0, perspective, vp, NULL) > 0);
    q[0].z = q[1].z = q[2].z = 0.25f;
    assert(raster_draw(&rt, NULL, NULL, RP_TRIANGLELIST, RFVF_XYZ | RFVF_DIFFUSE,
                       (const uint8_t*)q, 3, NULL, 0, perspective, vp, NULL) == 0);

    q[0].z = q[1].z = 0.5f;
    q[2].z = 1.5f;
    const uint32_t partial = raster_draw(&rt, NULL, NULL, RP_TRIANGLELIST, RFVF_XYZ | RFVF_DIFFUSE,
                                         (const uint8_t*)q, 3, NULL, 0, I, vp, NULL);
    rstate_t unclipped = {0};
    assert(partial > 0);
    assert(raster_draw(&rt, NULL, NULL, RP_TRIANGLELIST, RFVF_XYZ | RFVF_DIFFUSE,
                       (const uint8_t*)q, 3, NULL, 0, I, vp, &unclipped) > partial);
    q[0].z = q[1].z = 1.5f;
    assert(raster_draw(&rt, NULL, NULL, RP_TRIANGLELIST, RFVF_XYZ | RFVF_DIFFUSE,
                       (const uint8_t*)q, 3, NULL, 0, I, vp, NULL) == 0);

    /* Depth: draw near, then far, and the far one must not win. */
    {
        static uint32_t cpix[64 * 64];
        static uint16_t zpix[64 * 64];
        rsurf_t crt = {(uint8_t*)cpix, 64, 64, 64 * 4, 32, RPF_XRGB8888};
        rsurf_t zb = {(uint8_t*)zpix, 64, 64, 64 * 2, 16, RPF_UNKNOWN};
        rstate_t zs = {.z_test = 1, .z_write = 1, .z_func = 4};
        memset(cpix, 0, sizeof cpix);
        for (int i = 0; i < 64 * 64; i++) zpix[i] = 0xFFFF;

        tlv_t near3[3] = {v[0], v[1], v[2]};
        near3[0].z = near3[1].z = near3[2].z = 0.25f;
        near3[0].c = near3[1].c = near3[2].c = 0xFF00FF00u;   /* green */
        raster_draw(&crt, &zb, NULL, RP_TRIANGLELIST, fvf,
                    (const uint8_t*)near3, 3, NULL, 0, NULL, NULL, &zs);
        assert((cpix[10 * 64 + 10] & 0xFFFFFF) == 0x00FF00);

        tlv_t far3[3] = {v[0], v[1], v[2]};
        far3[0].z = far3[1].z = far3[2].z = 0.75f;
        far3[0].c = far3[1].c = far3[2].c = 0xFFFF0000u;      /* red */
        raster_draw(&crt, &zb, NULL, RP_TRIANGLELIST, fvf,
                    (const uint8_t*)far3, 3, NULL, 0, NULL, NULL, &zs);
        assert((cpix[10 * 64 + 10] & 0xFFFFFF) == 0x00FF00);  /* still green */

        /* ...and with the test off it does. */
        zs.z_test = 0;
        raster_draw(&crt, &zb, NULL, RP_TRIANGLELIST, fvf,
                    (const uint8_t*)far3, 3, NULL, 0, NULL, NULL, &zs);
        assert((cpix[10 * 64 + 10] & 0xFFFFFF) == 0xFF0000);
    }

    printf("raster.c self-test OK\n");
    return 0;
}
#endif
