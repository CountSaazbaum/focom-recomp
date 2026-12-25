#ifndef FOCOM_GL40_TEXTURE_UPLOAD_H
#define FOCOM_GL40_TEXTURE_UPLOAD_H

#include "../renderer.h"

static inline int focom_same_texture_layout(const focom_texture_view* a, const focom_texture_view* b) {
    return a->bytes == b->bytes && a->pitch == b->pitch &&
           a->width == b->width && a->height == b->height && a->format == b->format;
}

/* Exact comparison of two readable texture snapshots, including row pitch. */
int focom_gl40_same_texture(const focom_texture_view* a, const focom_texture_view* b);

typedef struct {
    size_t x, y, width, height;
} focom_texture_rect;

/* Pack a guest rectangle as tightly packed RGBA8 for glTexSubImage2D.
 * The first returned row is the first guest row and maps to the lower v
 * coordinate of the upload. Source and destination storage must be distinct. */
int focom_gl40_pack_texture(const focom_texture_view* source, focom_texture_rect rect,
                            uint8_t* rgba, size_t rgba_bytes);

#endif
