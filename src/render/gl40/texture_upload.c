#include "texture_upload.h"
#include <string.h>

int focom_gl40_same_texture(const focom_texture_view* a, const focom_texture_view* b) {
    return focom_same_texture_layout(a, b) &&
           (a->pixels == b->pixels || !memcmp(a->pixels, b->pixels, a->bytes));
}

int focom_gl40_pack_texture(const focom_texture_view* source, focom_texture_rect rect,
                            uint8_t* rgba, size_t rgba_bytes) {
    if (!source || !source->pixels || !rgba || !rect.width || !rect.height) return 0;
    if (source->format < FOCOM_TEXTURE_RGB565 || source->format > FOCOM_TEXTURE_ARGB8888) return 0;
    size_t pixel_bytes = source->format >= FOCOM_TEXTURE_XRGB8888 ? 4 : 2;
    if (source->width > source->pitch / pixel_bytes ||
        rect.x > source->width || rect.width > source->width - rect.x ||
        rect.y > source->height || rect.height > source->height - rect.y ||
        rect.width > rgba_bytes / 4 / rect.height) return 0;
    size_t row_end = (rect.x + rect.width) * pixel_bytes;
    size_t last_row = rect.y + rect.height - 1;
    if (row_end > source->bytes || last_row > (source->bytes - row_end) / source->pitch) return 0;

    for (size_t y = 0; y < rect.height; y++) {
        const uint8_t* pixel = source->pixels + (rect.y + y) * source->pitch + rect.x * pixel_bytes;
        for (size_t x = 0; x < rect.width; x++, pixel += pixel_bytes, rgba += 4) {
            unsigned bits = (unsigned)pixel[0] | ((unsigned)pixel[1] << 8);
            rgba[3] = 255;
            switch (source->format) {
            case FOCOM_TEXTURE_RGB565:
                rgba[0] = (uint8_t)((bits >> 8) & 0xF8u);
                rgba[1] = (uint8_t)((bits >> 3) & 0xFCu);
                rgba[2] = (uint8_t)((bits << 3) & 0xF8u);
                break;
            case FOCOM_TEXTURE_ARGB1555:
            case FOCOM_TEXTURE_XRGB1555:
                rgba[0] = (uint8_t)((bits >> 7) & 0xF8u);
                rgba[1] = (uint8_t)((bits >> 2) & 0xF8u);
                rgba[2] = (uint8_t)((bits << 3) & 0xF8u);
                if (source->format == FOCOM_TEXTURE_ARGB1555) rgba[3] = bits & 0x8000u ? 255 : 0;
                break;
            case FOCOM_TEXTURE_ARGB4444:
                rgba[0] = (uint8_t)((bits >> 4) & 0xF0u);
                rgba[1] = (uint8_t)(bits & 0xF0u);
                rgba[2] = (uint8_t)((bits << 4) & 0xF0u);
                rgba[3] = (uint8_t)((bits >> 12) * 17);
                break;
            case FOCOM_TEXTURE_XRGB8888:
            case FOCOM_TEXTURE_ARGB8888:
                rgba[0] = pixel[2];
                rgba[1] = pixel[1];
                rgba[2] = pixel[0];
                if (source->format == FOCOM_TEXTURE_ARGB8888) rgba[3] = pixel[3];
                break;
            }
        }
    }
    return 1;
}
