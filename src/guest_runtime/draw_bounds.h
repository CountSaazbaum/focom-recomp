#pragma once

/* Included after the rasteriser's projection helpers. For interior triangles
 * the union of rounded boxes is the rounded union. Only visit vertices that
 * belong to valid, nondegenerate triangles when accumulating that union.
 * Leave the caller's extents untouched if clipping or other work is needed. */
static int draw_interior_bounds(int prim, uint32_t fvf, const uint8_t *v,
                                uint32_t stride, uint32_t nvert,
                                const uint16_t *idx, uint32_t nidx, const float *wvp,
                                const raster_viewport_t *vp, const raster_viewport_t *clip,
                                const rstate_t *st) {
    enum { CAPACITY = 256 };
    if (nvert > CAPACITY || (prim != RP_TRIANGLELIST && prim != RP_TRIANGLESTRIP &&
                            prim != RP_TRIANGLEFAN) || (!(fvf & RFVF_XYZRHW) && !wvp))
        return 0;
    int right = clip->x + clip->w - 1, bottom = clip->y + clip->h - 1;
    if (right >= 16777216 || bottom >= 16777216) return 0;

    __m128 xy[CAPACITY];
    for (uint32_t i = 0; i < nvert; ++i, v += stride) {
        float p[3];
        memcpy(p, v, sizeof p);
        float x = p[0], y = p[1];
        if (!(fvf & RFVF_XYZRHW)) {
            rvert_t vert;
            xform(wvp, x, y, p[2], vert.clip);
            float w = vert.clip[3];
            if (!(w >= min_projectable_w) ||
                (st->clip_depth && !(vert.clip[2] >= 0 && vert.clip[2] <= w &&
                                     fabsf(vert.clip[0]) <= w && fabsf(vert.clip[1]) <= w)))
                return 0;
            project_vertex(&vert, vp);
            if (!vert.ok) return 0;
            x = vert.x;
            y = vert.y;
        }
        if (!(x >= clip->x && y >= clip->y && x <= right && y <= bottom)) return 0;
        xy[i] = _mm_setr_ps(x, y, -x, -y);
    }

    uint32_t n = idx ? nidx : nvert;
    __m128 bounds = _mm_set1_ps(16777216.0f);
    for (uint32_t k = 0; k + 2 < n; k += prim == RP_TRIANGLELIST ? 3 : 1) {
        unsigned flip = prim == RP_TRIANGLESTRIP ? k & 1u : 0;
        unsigned a = prim == RP_TRIANGLEFAN ? 0 : k + flip, b = k + 1 - flip, c = k + 2;
        if (idx) {
            a = idx[a];
            b = idx[b];
            c = idx[c];
            if (a >= nvert || b >= nvert || c >= nvert) continue;
        }
        __m128 ab = _mm_sub_ps(xy[b], xy[a]), ac = _mm_sub_ps(xy[c], xy[a]);
        __m128 cross = _mm_mul_ps(ab, _mm_shuffle_ps(ac, ac, _MM_SHUFFLE(2, 3, 0, 1)));
        float area = _mm_cvtss_f32(cross) - _mm_cvtss_f32(_mm_shuffle_ps(cross, cross, 1));
        if (fabsf(area) < 0.0001f) continue;
        bounds = _mm_min_ps(bounds, _mm_min_ps(xy[a], _mm_min_ps(xy[b], xy[c])));
    }
    if (_mm_cvtss_f32(bounds) != 16777216.0f) {
        __m128i trunc = _mm_cvttps_epi32(bounds);
        __m128i rounded = _mm_add_epi32(trunc, _mm_castps_si128(
            _mm_cmplt_ps(bounds, _mm_cvtepi32_ps(trunc))));
        int box[4];
        _mm_storeu_si128((__m128i *)box, rounded);
        include_bounds(st->bounds, box[0], -box[2], box[1], -box[3]);
    }
    return 1;
}
