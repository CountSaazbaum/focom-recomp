#include "guest_geometry.h"

#include <math.h>
#include <string.h>

enum { XYZ = 0x002, XYZRHW = 0x004, NORMAL = 0x010, DIFFUSE = 0x040,
       SPECULAR = 0x080, TEX1 = 0x100 };

static void decode_color(uint8_t rgba[4], const uint8_t bgra[4]) {
    rgba[0] = bgra[2];
    rgba[1] = bgra[1];
    rgba[2] = bgra[0];
    rgba[3] = bgra[3];
}

int focom_gl40_decode_vertices(uint32_t fvf, const void* src, size_t src_bytes,
                               focom_gl40_vertex* dst, size_t count) {
    return focom_gl40_decode_triangle_vertices(fvf, src, src_bytes, dst, count, NULL);
}

int focom_gl40_decode_triangle_vertices(uint32_t fvf, const void* src, size_t src_bytes,
                                        focom_gl40_vertex* dst, size_t count, size_t* invalid) {
    if (invalid) *invalid = 0;
    if (!src || !dst || !count || fvf & ~(XYZ | XYZRHW | NORMAL | DIFFUSE | SPECULAR | TEX1)) return 0;
    uint32_t position = fvf & (XYZ | XYZRHW);
    if ((position != XYZ && position != XYZRHW) || (position == XYZRHW && (fvf & NORMAL))) return 0;
    size_t position_bytes = position == XYZ ? 12 : 16;
    size_t stride = position_bytes + ((fvf & NORMAL) ? 12 : 0) + ((fvf & DIFFUSE) ? 4 : 0) +
                    ((fvf & SPECULAR) ? 4 : 0) + ((fvf & TEX1) ? 8 : 0);
    if (count > src_bytes / stride || count > SIZE_MAX / sizeof *dst) return 0;

    const uint8_t* input = src;
    for (size_t i = 0; i < count; i++, input += stride) {
        focom_gl40_vertex vertex = {0};
        vertex.position[3] = 1.0f;
        vertex.fog_visibility = 1.0f;
        memcpy(vertex.position, input, position_bytes);
        if (!isfinite(vertex.position[0]) || !isfinite(vertex.position[1]) ||
            !isfinite(vertex.position[2]) || !isfinite(vertex.position[3]) || vertex.position[3] <= 0.0f) {
            if (!invalid || position != XYZ) return 0;
            ++*invalid;
            dst[i] = (focom_gl40_vertex){0};
            continue;
        }
        const uint8_t* attributes = input + position_bytes;
        if (fvf & NORMAL) {
            memcpy(vertex.normal, attributes, sizeof vertex.normal);
            attributes += sizeof vertex.normal;
        }
        memset(vertex.diffuse, 255, sizeof vertex.diffuse);
        if (fvf & DIFFUSE) {
            decode_color(vertex.diffuse, attributes);
            attributes += 4;
        }
        if (fvf & SPECULAR) {
            decode_color(vertex.specular, attributes);
            attributes += 4;
        }
        if (fvf & TEX1) memcpy(vertex.uv, attributes, sizeof vertex.uv);
        dst[i] = vertex;
    }
    return 1;
}

int focom_gl40_check_indices(const uint16_t* indices, size_t index_count, size_t vertex_count) {
    if (!indices || !index_count || index_count > SIZE_MAX / sizeof *indices) return 0;
    for (size_t i = 0; i < index_count; i++)
        if (indices[i] >= vertex_count) return 0;
    return 1;
}

const char focom_gl40_vertex_shader[] =
    "#version 400 core\n"
    "layout(location=0) in vec4 guestPosition;\n"
    "layout(location=1) in vec2 guestUV;\n"
    "layout(location=2) in vec4 guestDiffuse;\n"
    "layout(location=3) in float guestFog;\n"
    "uniform bool pretransformed;\n"
    "uniform mat4 worldViewProjection;\n"
    "uniform vec4 viewport;\n"
    "out vec2 uv;\n"
    "noperspective out vec2 affineUV;\n"
    "noperspective out vec4 diffuse;\n"
    "noperspective out float fogVisibility;\n"
    "void main() {\n"
    "  if (pretransformed) {\n"
    "    float w = 1.0 / guestPosition.w;\n"
    "    vec2 p = (guestPosition.xy + vec2(0.5) - viewport.xy) / viewport.zw;\n"
    "    gl_Position = vec4(vec2(2.0, -2.0)*p + vec2(-1.0, 1.0),\n"
    "                       2.0*guestPosition.z - 1.0, 1.0) * w;\n"
    "  } else {\n"
    "    vec4 clip = worldViewProjection * vec4(guestPosition.xyz, 1.0);\n"
    "    clip.xy += vec2(1.0, -1.0) * clip.w / viewport.zw;\n"
    "    clip.z = 2.0*clip.z - clip.w;\n"
    "    gl_Position = clip;\n"
    "  }\n"
    "  uv = guestUV;\n"
    "  affineUV = guestUV;\n"
    "  diffuse = guestDiffuse;\n"
    "  fogVisibility = guestFog;\n"
    "}\n";
