#ifndef FOCOM_GL40_GUEST_GEOMETRY_H
#define FOCOM_GL40_GUEST_GEOMETRY_H

#include <stddef.h>
#include <stdint.h>

#include "../renderer.h"
typedef focom_render_vertex focom_gl40_vertex;

/* Decode tightly packed Direct3D 7 FVF vertices with zero or one UV set. */
int focom_gl40_decode_vertices(uint32_t fvf, const void* src, size_t src_bytes,
                               focom_gl40_vertex* dst, size_t count);
/* For indexed XYZ triangle lists only. Invalid positions have w=0 and must
 * be excluded from the index buffer before submitting the draw. */
int focom_gl40_decode_triangle_vertices(uint32_t fvf, const void* src, size_t src_bytes,
                                        focom_gl40_vertex* dst, size_t count, size_t* invalid);
int focom_gl40_check_indices(const uint16_t* indices, size_t index_count, size_t vertex_count);

extern const char focom_gl40_vertex_shader[];

#endif
