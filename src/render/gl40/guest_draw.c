#define WIN32_LEAN_AND_MEAN
#include "wgl_context.h"
#include "guest_draw.h"
#include "guest_geometry.h"

#include <GL/gl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GL_CORE_FUNCTIONS(X) \
    X(const GLubyte*, GetStringi, (GLenum, GLuint)) \
    X(void, GenerateMipmap, (GLenum)) \
    X(void, RenderbufferStorageMultisample, (GLenum, GLsizei, GLenum, GLsizei, GLsizei)) \
    X(void, GetRenderbufferParameteriv, (GLenum, GLenum, GLint*)) \
    X(GLuint, CreateShader, (GLenum)) \
    X(void, ShaderSource, (GLuint, GLsizei, const char* const*, const GLint*)) \
    X(void, CompileShader, (GLuint)) \
    X(void, GetShaderiv, (GLuint, GLenum, GLint*)) \
    X(void, GetShaderInfoLog, (GLuint, GLsizei, GLsizei*, char*)) \
    X(GLuint, CreateProgram, (void)) \
    X(void, AttachShader, (GLuint, GLuint)) \
    X(void, LinkProgram, (GLuint)) \
    X(void, GetProgramiv, (GLuint, GLenum, GLint*)) \
    X(void, GetProgramInfoLog, (GLuint, GLsizei, GLsizei*, char*)) \
    X(void, UseProgram, (GLuint)) \
    X(GLint, GetUniformLocation, (GLuint, const char*)) \
    X(void, Uniform1i, (GLint, GLint)) \
    X(void, Uniform4f, (GLint, GLfloat, GLfloat, GLfloat, GLfloat)) \
    X(void, UniformMatrix4fv, (GLint, GLsizei, GLboolean, const GLfloat*)) \
    X(void, GenVertexArrays, (GLsizei, GLuint*)) \
    X(void, BindVertexArray, (GLuint)) \
    X(void, GenBuffers, (GLsizei, GLuint*)) \
    X(void, BindBuffer, (GLenum, GLuint)) \
    X(void, BufferData, (GLenum, ptrdiff_t, const void*, GLenum)) \
    X(void, EnableVertexAttribArray, (GLuint)) \
    X(void, VertexAttribPointer, (GLuint, GLint, GLenum, GLboolean, GLsizei, const void*)) \
    X(void, GenFramebuffers, (GLsizei, GLuint*)) \
    X(void, BindFramebuffer, (GLenum, GLuint)) \
    X(void, BlitFramebuffer, (GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum)) \
    X(void, FramebufferTexture2D, (GLenum, GLenum, GLenum, GLuint, GLint)) \
    X(GLenum, CheckFramebufferStatus, (GLenum)) \
    X(void, GenRenderbuffers, (GLsizei, GLuint*)) \
    X(void, BindRenderbuffer, (GLenum, GLuint)) \
    X(void, RenderbufferStorage, (GLenum, GLenum, GLsizei, GLsizei)) \
    X(void, FramebufferRenderbuffer, (GLenum, GLenum, GLenum, GLuint)) \
    X(void, GenQueries, (GLsizei, GLuint*)) \
    X(void, BeginQuery, (GLenum, GLuint)) \
    X(void, EndQuery, (GLenum)) \
    X(void, GetQueryObjectui64v, (GLuint, GLenum, uint64_t*)) \
    X(void, GetQueryObjectuiv, (GLuint, GLenum, GLuint*))

typedef struct {
#define DECLARE(type, name, args) type (APIENTRY *name) args;
    GL_CORE_FUNCTIONS(DECLARE)
#undef DECLARE
} core_gl;

enum {
    GL40_VERTEX_SHADER = 0x8B31, GL40_FRAGMENT_SHADER = 0x8B30,
    GL40_COMPILE_STATUS = 0x8B81, GL40_LINK_STATUS = 0x8B82,
    GL40_ARRAY_BUFFER = 0x8892, GL40_ELEMENT_ARRAY_BUFFER = 0x8893, GL40_STATIC_DRAW = 0x88E4,
    GL40_FRAMEBUFFER = 0x8D40, GL40_RENDERBUFFER = 0x8D41, GL40_FRAMEBUFFER_COMPLETE = 0x8CD5,
    GL40_READ_FRAMEBUFFER = 0x8CA8, GL40_MAX_SAMPLES = 0x8D57, GL40_RENDERBUFFER_SAMPLES = 0x8CAB,
    GL40_MAX_RENDERBUFFER_SIZE = 0x84E8, GL40_NUM_EXTENSIONS = 0x821D,
    GL40_TEXTURE_ANISOTROPY = 0x84FE, GL40_MAX_ANISOTROPY = 0x84FF,
    GL40_COLOR_ATTACHMENT0 = 0x8CE0, GL40_DEPTH_ATTACHMENT = 0x8D00, GL40_DEPTH_COMPONENT16 = 0x81A5,
    GL40_SAMPLES_PASSED = 0x8914, GL40_QUERY_RESULT = 0x8866,
    GL40_CLAMP_TO_EDGE = 0x812F, GL40_MIRRORED_REPEAT = 0x8370
};

static GLuint compile(const core_gl* gl, GLenum type, const char* source) {
    GLuint shader = gl->CreateShader(type);
    gl->ShaderSource(shader, 1, &source, NULL);
    gl->CompileShader(shader);
    GLint success = 0;
    gl->GetShaderiv(shader, GL40_COMPILE_STATUS, &success);
    if (success) return shader;
    char log[1024] = {0};
    gl->GetShaderInfoLog(shader, sizeof log, NULL, log);
    fprintf(stderr, "[gl40] Guest shader compile failed: %s\n", log);
    return 0;
}

static GLuint link_program(const core_gl* gl, const char* vertex, const char* fragment);

static GLuint make_program(const core_gl* gl) {
    static const char fragment[] =
        "#version 400 core\n"
        "uniform sampler2D image;\n"
        "uniform bool textured, modulateAlpha, perspectiveUV;\n"
        "uniform bool fogEnabled;\n"
        "uniform vec4 fogColor;\n"
        "uniform int alphaFunc, alphaRef;\n"
        "in vec2 uv;\n"
        "noperspective in vec2 affineUV;\n"
        "noperspective in vec4 diffuse;\n"
        "noperspective in float fogVisibility;\n"
        "out vec4 color;\n"
        "bool alphaPass(int a) {\n"
        "  switch (alphaFunc) {\n"
        "  case 1:return false; case 2:return a<alphaRef; case 3:return a==alphaRef;\n"
        "  case 4:return a<=alphaRef; case 5:return a>alphaRef; case 6:return a!=alphaRef;\n"
        "  case 7:return a>=alphaRef; default:return true; }\n"
        "}\n"
        "void main() {\n"
        "  color = diffuse;\n"
        "  if (textured) {\n"
        "    vec4 texel = texture(image, perspectiveUV ? uv : affineUV);\n"
        "    color = vec4(diffuse.rgb*texel.rgb, modulateAlpha ? diffuse.a*texel.a : texel.a);\n"
        "  }\n"
        "  if (!alphaPass(int(color.a*255.0+0.001))) discard;\n"
        "  if (fogEnabled) color.rgb = mix(fogColor.rgb, color.rgb, clamp(fogVisibility, 0.0, 1.0));\n"
        "}\n";
    return link_program(gl, focom_gl40_vertex_shader, fragment);
}

static GLuint link_program(const core_gl* gl, const char* vertex, const char* fragment) {
    GLuint vs = compile(gl, GL40_VERTEX_SHADER, vertex);
    GLuint fs = compile(gl, GL40_FRAGMENT_SHADER, fragment);
    if (!vs || !fs) return 0;
    GLuint program = gl->CreateProgram();
    gl->AttachShader(program, vs);
    gl->AttachShader(program, fs);
    gl->LinkProgram(program);
    GLint linked = 0;
    gl->GetProgramiv(program, GL40_LINK_STATUS, &linked);
    if (linked) return program;
    char log[1024] = {0};
    gl->GetProgramInfoLog(program, sizeof log, NULL, log);
    fprintf(stderr, "[gl40] Guest shader link failed: %s\n", log);
    return 0;
}

static GLint wrap_mode(int address) {
    switch (address) {
    case 1: return GL_REPEAT;
    case 2: return GL40_MIRRORED_REPEAT;
    default: return GL40_CLAMP_TO_EDGE;
    }
}

enum { TEXTURE_CACHE_SLOTS = 256, TEXTURE_CACHE_BYTES = 256 * 1024 };

#define DRAW_UNIFORMS(X) \
    X(pretransformed) X(worldViewProjection) X(viewport) X(textured) X(modulateAlpha) \
    X(perspectiveUV) X(alphaFunc) X(alphaRef) X(fogEnabled) X(fogColor)

typedef struct {
#define LOCATION(name) GLint name;
    DRAW_UNIFORMS(LOCATION)
#undef LOCATION
} draw_uniforms;

typedef struct {
    uint32_t id;
    GLuint name;
    uint8_t* pixels;
    focom_texture_view view;
    const focom_texture_view* snapshot;
    uint64_t used;
    GLint filter, wrap_u, wrap_v, mipmaps;
} cached_texture;

typedef struct {
    GLuint framebuffer, color, depth;
    int width, height;
} replay_target;

struct focom_renderer {
    focom_wgl_context* context;
    core_gl gl;
    GLuint query, elapsed[4];
    unsigned pending, head;
    draw_uniforms uniforms;
    focom_gl40_vertex* vertices;
    size_t vertex_capacity, index_capacity, batch_capacity;
    uint32_t* indices;
    GLsizei* lengths;
    cached_texture* hints[512];
    replay_target render[2], guest, overlay;
    replay_target scratch;
    GLuint program, box_program;
    GLfloat max_line_width;
    int superscale, samples, anisotropy, logged_filter, logged_width, logged_height;
    GLint max_viewport[2];
    DWORD thread;
    cached_texture textures[TEXTURE_CACHE_SLOTS];
    uint64_t texture_clock;
    unsigned texture_uploads;
};

static int bind_draw_texture(focom_gl40_replay* replay, const focom_gl40_draw* batch, GLuint* temporary) {
    const focom_texture_view* view = batch->texture;
    if (!view->pixels || !view->width || !view->height ||
        view->height > INT_MAX || view->width > INT_MAX ||
        view->width > SIZE_MAX / 4 / view->height) return 0;
    size_t bytes = view->width * view->height * 4;
    cached_texture* entry = NULL;
    if (batch->texture_id && view->bytes <= TEXTURE_CACHE_BYTES && bytes <= TEXTURE_CACHE_BYTES) {
        unsigned slot = ((batch->texture_id * 2654435761u) >> 23);
        cached_texture* hint = replay->hints[slot];
        if (hint && hint->id == batch->texture_id) entry = hint;
        cached_texture* oldest = replay->textures;
        for (size_t i = 0; !entry && i < TEXTURE_CACHE_SLOTS; ++i) {
            cached_texture* candidate = &replay->textures[i];
            if (candidate->id == batch->texture_id) {
                entry = candidate;
                break;
            }
            if (candidate->used < oldest->used) oldest = candidate;
        }
        if (!entry) entry = oldest;
        replay->hints[slot] = entry;
    }

    if (entry && entry->id == batch->texture_id &&
        (entry->snapshot == view || focom_gl40_same_texture(view, &entry->view))) {
        glBindTexture(GL_TEXTURE_2D, entry->name);
    } else {
        uint8_t* rgba = malloc(bytes);
        if (!rgba || !focom_gl40_pack_texture(view, (focom_texture_rect){0, 0, view->width, view->height},
                                              rgba, bytes)) {
            free(rgba);
            return 0;
        }
        GLuint* texture = temporary;
        if (entry) {
            uint8_t* copy = realloc(entry->pixels, view->bytes);
            if (copy) {
                entry->pixels = copy;
                entry->id = 0;
                entry->used = 0;
                texture = &entry->name;
            } else {
                entry = NULL;
            }
        }
        if (!*texture) glGenTextures(1, texture);
        glBindTexture(GL_TEXTURE_2D, *texture);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, (GLsizei)view->width, (GLsizei)view->height,
                     0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
        free(rgba);
        if (glGetError() != GL_NO_ERROR) return 0;
        ++replay->texture_uploads;
        if (entry) {
            entry->mipmaps = 0;
            memcpy(entry->pixels, view->pixels, view->bytes);
            entry->view = *view;
            entry->view.pixels = entry->pixels;
            entry->id = batch->texture_id;
        }
    }
    if (entry) {
        entry->snapshot = view;
        entry->used = ++replay->texture_clock;
    }
    GLint filter = batch->linear_filter ? GL_LINEAR : GL_NEAREST;
    /* Leave pretransformed interface quads and point-sampled sprites alone.
       Generate levels lazily and invalidate them on each new base image. */
    int filtered = replay->anisotropy > 1 && batch->linear_filter && !(batch->fvf & 4);
    if (filtered && (!entry || !entry->mipmaps)) {
        replay->gl.GenerateMipmap(GL_TEXTURE_2D);
        if (entry) entry->mipmaps = 1;
    }
    GLint min_filter = filtered ? GL_LINEAR_MIPMAP_LINEAR : filter;
    GLint wrap_u = wrap_mode(batch->address_u), wrap_v = wrap_mode(batch->address_v);
    if (!entry || entry->filter != min_filter) {
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, min_filter);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
        if (replay->anisotropy > 1) {
            glTexParameterf(GL_TEXTURE_2D, GL40_TEXTURE_ANISOTROPY, filtered ? (float)replay->anisotropy : 1.f);
            if (filtered && !replay->logged_filter) {
                GLfloat value = 0;
                glGetTexParameterfv(GL_TEXTURE_2D, GL40_TEXTURE_ANISOTROPY, &value);
                fprintf(stderr, "[quality] World texture AF=%.0f mipmaps=1\n", value);
                replay->logged_filter = 1;
            }
        }
    }
    if (!entry || entry->wrap_u != wrap_u) glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap_u);
    if (!entry || entry->wrap_v != wrap_v) glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap_v);
    if (entry) {
        entry->filter = min_filter;
        entry->wrap_u = wrap_u;
        entry->wrap_v = wrap_v;
    }
    return 1;
}

static void submit_batch(const focom_gl40_replay* replay, const focom_gl40_draw* batch,
                         const focom_gl40_draw* previous, int scale, unsigned* samples,
                         size_t offset, GLsizei length) {
    const core_gl* gl = &replay->gl;
    const draw_uniforms* uniforms = &replay->uniforms;
    int transformed = (batch->fvf & 0x004u) != 0;
    if (!previous || ((previous->fvf ^ batch->fvf) & 4))
        gl->Uniform1i(uniforms->pretransformed, transformed);
    if (!transformed && (!previous || (previous->fvf & 4) ||
        memcmp(previous->world_view_projection, batch->world_view_projection, 16 * sizeof(float))))
        gl->UniformMatrix4fv(uniforms->worldViewProjection, 1, GL_FALSE, batch->world_view_projection);
    const int* vp = batch->viewport;
    if (!previous || memcmp(vp, previous->viewport, sizeof batch->viewport)) {
        gl->Uniform4f(uniforms->viewport, (float)vp[0], (float)vp[1], (float)vp[2], (float)vp[3]);
        glViewport(vp[0] * scale, (batch->target_height - vp[1] - vp[3]) * scale,
                   vp[2] * scale, vp[3] * scale);
    }
    if (!previous || ((previous->fvf ^ batch->fvf) & 4) ||
        memcmp(previous->depth_range,batch->depth_range,sizeof batch->depth_range))
        glDepthRange(transformed ? 0.0 : batch->depth_range[0], transformed ? 1.0 : batch->depth_range[1]);
    if (!previous || previous->texture != batch->texture)
        gl->Uniform1i(uniforms->textured, batch->texture != NULL);
    if (!previous || previous->modulate_alpha != batch->modulate_alpha)
        gl->Uniform1i(uniforms->modulateAlpha, batch->modulate_alpha);
    if (!previous || previous->perspective_uv != batch->perspective_uv)
        gl->Uniform1i(uniforms->perspectiveUV, batch->perspective_uv);
    if (!previous || previous->alpha_func != batch->alpha_func)
        gl->Uniform1i(uniforms->alphaFunc, batch->alpha_func);
    if (!previous || previous->alpha_ref != batch->alpha_ref)
        gl->Uniform1i(uniforms->alphaRef, batch->alpha_ref);
    uint32_t fog = batch->fog_rgb;
    if (!previous || previous->fog_visibility != batch->fog_visibility)
        gl->Uniform1i(uniforms->fogEnabled, batch->fog_visibility != NULL);
    if (!previous || previous->fog_rgb != fog)
        gl->Uniform4f(uniforms->fogColor, (float)((fog >> 16) & 255) / 255,
                  (float)((fog >> 8) & 255) / 255, (float)(fog & 255) / 255, 1);
    if (!previous || previous->z_test != batch->z_test || previous->z_write != batch->z_write ||
        previous->z_func != batch->z_func) {
        if (batch->z_test || batch->z_write) {
            glEnable(GL_DEPTH_TEST);
            glDepthFunc(batch->z_test ? GL_NEVER + batch->z_func - 1 : GL_ALWAYS);
        } else {
            glDisable(GL_DEPTH_TEST);
        }
    }
    if (!previous || previous->z_write != batch->z_write) glDepthMask(batch->z_write ? GL_TRUE : GL_FALSE);
    if (!previous || previous->cull != batch->cull) {
        if (batch->cull == 2 || batch->cull == 3) {
            glEnable(GL_CULL_FACE);
            /* Guest CCW becomes GL front-facing after screen Y is inverted. */
            glCullFace(batch->cull == 2 ? GL_BACK : GL_FRONT);
        } else {
            glDisable(GL_CULL_FACE);
        }
    }
    if (!previous || previous->blend != batch->blend) {
        if (batch->blend == FOCOM_GL40_OPAQUE) {
            glDisable(GL_BLEND);
        } else {
            glEnable(GL_BLEND);
            if (batch->blend == FOCOM_GL40_ADDITIVE) glBlendFunc(GL_ONE, GL_ONE);
            else glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        }
    }
    if (samples) gl->BeginQuery(GL40_SAMPLES_PASSED, replay->query);
    static const GLenum modes[] = {GL_TRIANGLES, GL_TRIANGLE_STRIP, GL_TRIANGLE_FAN, GL_LINES, GL_LINE_STRIP};
    glDrawElements(modes[batch->primitive], length, GL_UNSIGNED_INT, (const void*)(offset * sizeof(uint32_t)));
    if (samples) {
        gl->EndQuery(GL40_SAMPLES_PASSED);
        gl->GetQueryObjectuiv(replay->query, GL40_QUERY_RESULT, samples);
    }
}

static int decode_batch(focom_gl40_replay* replay, const focom_gl40_draw* batch,
                        size_t base, size_t offset, GLsizei* length) {
    const size_t count = batch->index_count;
    if (batch->primitive < FOCOM_GL40_TRIANGLES || batch->primitive > FOCOM_GL40_LINE_STRIP ||
        (batch->primitive <= FOCOM_GL40_TRIANGLE_FAN && count < 3) ||
        (batch->primitive >= FOCOM_GL40_LINES && count < 2)) {
        fprintf(stderr, "[gl40] Invalid primitive or index count\n");
        return 0;
    }
    if (batch->vertex_count > PTRDIFF_MAX / sizeof(focom_gl40_vertex) ||
        batch->index_count > INT_MAX ||
        !focom_gl40_check_indices(batch->indices, batch->index_count, batch->vertex_count)) {
        fprintf(stderr, "[gl40] Invalid geometry size or index range\n");
        return 0;
    }
    if (batch->viewport[0] < 0 || batch->viewport[1] < 0 || !batch->world_view_projection ||
        batch->viewport[2] <= 0 || batch->viewport[2] > batch->target_width - batch->viewport[0] ||
        batch->viewport[3] <= 0 || batch->viewport[3] > batch->target_height - batch->viewport[1]) {
        fprintf(stderr, "[gl40] Invalid transform or viewport (%d,%d %dx%d) on %dx%d\n",
                batch->viewport[0], batch->viewport[1], batch->viewport[2], batch->viewport[3],
                batch->target_width, batch->target_height);
        return 0;
    }
    focom_gl40_vertex* vertices = replay->vertices + base;
    size_t invalid = 0;
    if (batch->decoded) {
        memcpy(vertices, batch->decoded, batch->vertex_count * sizeof *vertices);
    } else if (!focom_gl40_decode_triangle_vertices(batch->fvf, batch->vertices, batch->vertex_bytes,
            vertices, batch->vertex_count, batch->primitive == FOCOM_GL40_TRIANGLES ? &invalid : NULL)) {
        fprintf(stderr, "[gl40] Cannot decode %zu vertex bytes\n", batch->vertex_bytes);
        return 0;
    }
    uint32_t* indices = replay->indices + offset;
    size_t used = 0;
    if (invalid) {
        /* Match software clipping: a non-finite position invalidates only
         * the triangles that reference it. Preserve order and winding. */

        for (size_t i = 0; i + 2 < count; i += 3) {
            const uint16_t* triangle = batch->indices + i;
            if (!vertices[triangle[0]].position[3] || !vertices[triangle[1]].position[3] ||
                !vertices[triangle[2]].position[3]) continue;
            for (int j=0; j<3; ++j) indices[used++] = (uint32_t)base + triangle[j];
        }
        static unsigned reports;
        if (reports++ < 4)
            fprintf(stderr, "[gl40] Non-finite XYZ: %zu/%zu vertices, retained %zu/%zu triangles\n",
                    invalid, batch->vertex_count, used / 3, count / 3);
    } else {
        for (; used < count; ++used) indices[used] = (uint32_t)base + batch->indices[used];
    }
    *length = (GLsizei)used;
    if (batch->decoded) return 1;
    if (batch->lit_argb) {
        for (size_t i = 0; i < batch->vertex_count; i++) {
            uint32_t argb = batch->lit_argb[i];
            uint8_t* diffuse = vertices[i].diffuse;
            diffuse[0] = (uint8_t)(argb >> 16);
            diffuse[1] = (uint8_t)(argb >> 8);
            diffuse[2] = (uint8_t)argb;
            diffuse[3] = (uint8_t)(argb >> 24);
        }
    }
    if (batch->fog_visibility)
        for (size_t i = 0; i < batch->vertex_count; i++)
            vertices[i].fog_visibility = batch->fog_visibility[i];
    return 1;
}

/* Rebase guest indices into one frame stream. Each buffer is orphaned once,
 * preserving draw order and the original draw boundaries for sample queries. */
static int stream_frame(focom_gl40_replay* r, const focom_gl40_draw* b, size_t n) {
    size_t nv=0, ni=0;
    for (size_t i=0; i<n; ++i) {
        if (!b[i].vertex_count || b[i].vertex_count > INT_MAX-nv ||
            !b[i].index_count || b[i].index_count > INT_MAX-ni) return 0;
        nv += b[i].vertex_count;
        ni += b[i].index_count;
    }
#define RESERVE(field, capacity, needed) do { \
    if ((needed) > PTRDIFF_MAX / sizeof *r->field) return 0; \
    if (r->capacity < (needed)) { \
        void* p = realloc(r->field, (needed) * sizeof *r->field); \
        if (!p) return 0; \
        r->field = p; r->capacity = (needed); \
    } \
} while (0)
    RESERVE(vertices, vertex_capacity, nv);
    RESERVE(indices, index_capacity, ni);
    RESERVE(lengths, batch_capacity, n);
#undef RESERVE
    nv = ni = 0;
    for (size_t i=0; i<n; ++i) {
        if (!decode_batch(r, b+i, nv, ni, &r->lengths[i])) return 0;
        nv += b[i].vertex_count;
        ni += r->lengths[i];
    }
    r->gl.BufferData(GL40_ARRAY_BUFFER, nv * sizeof *r->vertices, r->vertices, 0x88E0 /* STREAM_DRAW */);
    r->gl.BufferData(GL40_ELEMENT_ARRAY_BUFFER, ni * sizeof *r->indices, r->indices, 0x88E0);
    return 1;
}

/* Only join complete, adjacent lists. Never cross a blend, viewport, vertex
 * transform, sampler or depth change, or a separately queried draw. */
static int same_state(const focom_gl40_draw* a, const focom_gl40_draw* b) {
    return a->primitive == b->primitive && !((a->fvf ^ b->fvf) & 4) &&
        a->texture == b->texture && a->texture_id == b->texture_id &&
        a->linear_filter == b->linear_filter && a->address_u == b->address_u &&
        a->address_v == b->address_v && a->alpha_func == b->alpha_func &&
        a->alpha_ref == b->alpha_ref && a->modulate_alpha == b->modulate_alpha &&
        a->perspective_uv == b->perspective_uv && a->blend == b->blend &&
        a->z_test == b->z_test && a->z_write == b->z_write && a->z_func == b->z_func &&
        a->cull == b->cull && a->fog_rgb == b->fog_rgb && !!a->fog_visibility == !!b->fog_visibility &&
        !memcmp(a->viewport,b->viewport,sizeof a->viewport) &&
        !memcmp(a->depth_range,b->depth_range,sizeof a->depth_range) &&
        ((a->fvf & 4) || !memcmp(a->world_view_projection,b->world_view_projection,16*sizeof(float)));
}

typedef struct {
    focom_gl40_replay* replay;
    const focom_gl40_draw* batches;
    size_t count;
    unsigned* samples;
    focom_gl40_pixel* pixel;
    uint32_t clear_argb;
    double clear_depth;
    focom_gl40_readback output;
} probe_sequence;

static int quality_value(const char* key, int max) {
    const char* text = getenv(key);
    int value = text ? atoi(text) : 1;
    return value > 1 && value <= max ? value : 1;
}

static void init_quality(focom_gl40_replay* r) {
    GLint samples = 1, af = 1, extensions = 0, render_size = 0, texture_size = 0;
    glGetIntegerv(GL40_MAX_SAMPLES, &samples);
    glGetIntegerv(GL40_MAX_RENDERBUFFER_SIZE, &render_size);
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &texture_size);
    GLfloat line_range[2];
    glGetFloatv(0x846E /* GL_ALIASED_LINE_WIDTH_RANGE */, line_range);
    r->max_line_width = line_range[1];
    for (int i = 0; i < 2; ++i) {
        if (r->max_viewport[i] > render_size) r->max_viewport[i] = render_size;
        if (r->max_viewport[i] > texture_size) r->max_viewport[i] = texture_size;
    }
    glGetIntegerv(GL40_NUM_EXTENSIONS, &extensions);
    for (int i = 0; i < extensions; ++i) {
        const char* ext = (const char*)r->gl.GetStringi(GL_EXTENSIONS, i);
        if (!strcmp(ext, "GL_EXT_texture_filter_anisotropic") ||
            !strcmp(ext, "GL_ARB_texture_filter_anisotropic")) {
            glGetIntegerv(GL40_MAX_ANISOTROPY, &af);
            break;
        }
    }
    r->superscale = quality_value("FOCOM_GL_SSAA_SCALE", 6);
    r->samples = r->superscale == 1 ? quality_value("FOCOM_GL_MSAA", 8) : 1;
    while (r->samples > samples) r->samples /= 2;
    r->anisotropy = quality_value("FOCOM_GL_AF", 16);
    if (r->anisotropy > af) r->anisotropy = af;
    fprintf(stderr, "[quality] %s max_samples=%d max_af=%d max_target=%dx%d scale=%d samples=%d af=%d\n",
            (const char*)glGetString(GL_RENDERER), samples, af, r->max_viewport[0], r->max_viewport[1],
            r->superscale, r->samples, r->anisotropy);
    /* A linear blit averages exactly four samples at 2:1. Larger integer
       factors need a box filter covering the entire source footprint. */
    if (r->superscale > 2) {
        r->box_program = link_program(&r->gl,
            "#version 400 core\n"
            "void main(){ vec2 p=vec2((gl_VertexID<<1)&2,gl_VertexID&2);"
            "gl_Position=vec4(p*2.-1.,0.,1.); }",
            "#version 400 core\n"
            "uniform sampler2D image; uniform int n; out vec4 color;"
            "void main(){ ivec2 base=ivec2(gl_FragCoord.xy)*n; vec4 sum=vec4(0.);"
            "for(int j=0;j<n;++j) for(int i=0;i<n;++i)"
            "sum+=texelFetch(image,base+ivec2(i,j),0); color=sum/float(n*n); }");
        if (!r->box_program) r->superscale = 1;
    }
}

static int init_replay(void* userdata) {
    focom_gl40_replay* replay = userdata;
    core_gl gl;
#define LOAD(type, name, args) \
    gl.name = (type (APIENTRY *) args)focom_wgl_proc("gl" #name); \
    if (!gl.name) return 0;
    GL_CORE_FUNCTIONS(LOAD)
#undef LOAD
    GLuint program = make_program(&gl);
    if (!program) return 0;
#define FIND_LOCATION(name) replay->uniforms.name = gl.GetUniformLocation(program, #name);
    DRAW_UNIFORMS(FIND_LOCATION)
#undef FIND_LOCATION
    gl.UseProgram(program);
    GLuint vao, buffers[2];
    gl.GenVertexArrays(1, &vao);
    gl.BindVertexArray(vao);
    gl.GenBuffers(2, buffers);
    gl.BindBuffer(GL40_ARRAY_BUFFER, buffers[0]);
    gl.BindBuffer(GL40_ELEMENT_ARRAY_BUFFER, buffers[1]);
    gl.EnableVertexAttribArray(0);
    gl.VertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(focom_gl40_vertex),
                          (const void*)offsetof(focom_gl40_vertex, position));
    gl.EnableVertexAttribArray(1);
    gl.VertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(focom_gl40_vertex),
                          (const void*)offsetof(focom_gl40_vertex, uv));
    gl.EnableVertexAttribArray(2);
    gl.VertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(focom_gl40_vertex),
                          (const void*)offsetof(focom_gl40_vertex, diffuse));
    gl.EnableVertexAttribArray(3);
    gl.VertexAttribPointer(3, 1, GL_FLOAT, GL_FALSE, sizeof(focom_gl40_vertex),
                          (const void*)offsetof(focom_gl40_vertex, fog_visibility));
    glDisable(GL_DITHER);
    glGetIntegerv(GL_MAX_VIEWPORT_DIMS, replay->max_viewport);
    replay->gl = gl;
    replay->program = program;
    init_quality(replay);
    return glGetError() == GL_NO_ERROR;
}

focom_gl40_replay* focom_gl40_replay_create(void) {
    focom_gl40_replay* replay = calloc(1, sizeof *replay);
    if (!replay) return NULL;
    replay->thread = GetCurrentThreadId();
    replay->context = focom_wgl_create();
    if (focom_wgl_call(replay->context, init_replay, replay)) return replay;
    focom_gl40_replay_destroy(replay);
    return NULL;
}

void focom_gl40_replay_destroy(focom_gl40_replay* replay) {
    if (!replay || replay->thread != GetCurrentThreadId()) return;
    focom_wgl_destroy(replay->context);
    for (size_t i = 0; i < TEXTURE_CACHE_SLOTS; ++i) free(replay->textures[i].pixels);
    free(replay->vertices);
    free(replay->indices);
    free(replay->lengths);
    free(replay);
}

static int bind_target(focom_gl40_replay* replay, replay_target* target, int width, int height) {
    if (width > replay->max_viewport[0] || height > replay->max_viewport[1]) {
        fprintf(stderr, "[gl40] Guest target %dx%d exceeds viewport limit %dx%d\n",
                width, height, replay->max_viewport[0], replay->max_viewport[1]);
        return 0;
    }
    const core_gl* gl = &replay->gl;
    if (!target->framebuffer) {
        gl->GenFramebuffers(1, &target->framebuffer);
        if (target == &replay->scratch && replay->samples > 1)
            gl->GenRenderbuffers(1, &target->color);
        else glGenTextures(1, &target->color);
        gl->GenRenderbuffers(1, &target->depth);
    }
    if (!target->framebuffer || !target->color || !target->depth) return 0;
    gl->BindFramebuffer(GL40_FRAMEBUFFER, target->framebuffer);
    if (width == target->width && height == target->height) return 1;
    if (target == &replay->scratch && replay->samples > 1) {
        gl->BindRenderbuffer(GL40_RENDERBUFFER, target->color);
        gl->RenderbufferStorageMultisample(GL40_RENDERBUFFER, replay->samples, GL_RGBA8, width, height);
        gl->FramebufferRenderbuffer(GL40_FRAMEBUFFER, GL40_COLOR_ATTACHMENT0, GL40_RENDERBUFFER, target->color);
        gl->BindRenderbuffer(GL40_RENDERBUFFER, target->depth);
        gl->RenderbufferStorageMultisample(GL40_RENDERBUFFER, replay->samples, GL40_DEPTH_COMPONENT16, width, height);
        GLint actual = 0;
        gl->GetRenderbufferParameteriv(GL40_RENDERBUFFER, GL40_RENDERBUFFER_SAMPLES, &actual);
        fprintf(stderr, "[quality] MSAA requested=%d actual=%d\n", replay->samples, actual);
    } else {
        glBindTexture(GL_TEXTURE_2D, target->color);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        gl->FramebufferTexture2D(GL40_FRAMEBUFFER, GL40_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target->color, 0);
        gl->BindRenderbuffer(GL40_RENDERBUFFER, target->depth);
        gl->RenderbufferStorage(GL40_RENDERBUFFER, GL40_DEPTH_COMPONENT16, width, height);
    }
    gl->FramebufferRenderbuffer(GL40_FRAMEBUFFER, GL40_DEPTH_ATTACHMENT, GL40_RENDERBUFFER, target->depth);
    GLenum status = gl->CheckFramebufferStatus(GL40_FRAMEBUFFER);
    GLenum error = glGetError();
    if (status != GL40_FRAMEBUFFER_COMPLETE || error != GL_NO_ERROR) {
        target->width = target->height = 0;
        fprintf(stderr, "[gl40] Could not size guest target %dx%d (status 0x%04X, error 0x%04X)\n",
                width, height, status, error);
        return 0;
    }
    target->width = width;
    target->height = height;
    return 1;
}

static void flip_rows(uint8_t* pixels, size_t pitch, int height) {
    uint8_t scratch[4096];
    for (int y = 0; y < height / 2; y++) {
        uint8_t* upper = pixels + (size_t)y * pitch;
        uint8_t* lower = pixels + (size_t)(height - 1 - y) * pitch;
        for (size_t offset = 0; offset < pitch; offset += sizeof scratch) {
            size_t length = pitch - offset;
            if (length > sizeof scratch) length = sizeof scratch;
            memcpy(scratch, upper + offset, length);
            memcpy(upper + offset, lower + offset, length);
            memcpy(lower + offset, scratch, length);
        }
    }
}

static void read_color(void* pixels, int width, int height) {
    const GLenum bgra = 0x80E1; /* GL_BGRA */
    glReadPixels(0, 0, width, height, bgra, GL_UNSIGNED_BYTE, pixels);
    flip_rows(pixels, (size_t)width * 4, height);
}

static int display_image(focom_gl40_replay* replay, const replay_target* source,
                         const focom_display* view) {
    const core_gl* gl = &replay->gl;
    if (view->overlay) {
        if (!bind_target(replay,&replay->overlay,view->overlay_width,view->overlay_height)) return 0;
        glBindTexture(GL_TEXTURE_2D,replay->overlay.color);
        glTexSubImage2D(GL_TEXTURE_2D,0,0,0,view->overlay_width,view->overlay_height,
                        0x80E1 /* BGRA */,GL_UNSIGNED_BYTE,view->overlay);
    }
    gl->BindFramebuffer(GL40_FRAMEBUFFER,0);
    glClearColor(0,0,0,1);
    glClear(GL_COLOR_BUFFER_BIT);
    gl->BindFramebuffer(GL40_READ_FRAMEBUFFER,source->framebuffer);
    int x=view->left, y=view->height-view->top;
    gl->BlitFramebuffer(0,0,source->width,source->height,
                        x,y-view->view_height,x+view->view_width,y,GL_COLOR_BUFFER_BIT,GL_NEAREST);
    if (view->overlay) {
        gl->BindFramebuffer(GL40_READ_FRAMEBUFFER,replay->overlay.framebuffer);
        gl->BlitFramebuffer(0,0,view->overlay_width,view->overlay_height,
                            x+8,y-8,x+8+view->overlay_width,y-8-view->overlay_height,
                            GL_COLOR_BUFFER_BIT,GL_NEAREST);
    }
    return glGetError() == GL_NO_ERROR;
}

/* Keep both flip-chain slots at guest size. Only the current frame needs
   the large attachment. The guest may later lock either color or depth. */
static void resolve_quality(focom_gl40_replay* r, const replay_target* target) {
    const core_gl* gl = &r->gl;
    int w = target->width, h = target->height, n = r->superscale;
    gl->BindFramebuffer(GL40_FRAMEBUFFER, target->framebuffer);
    gl->BindFramebuffer(GL40_READ_FRAMEBUFFER, r->scratch.framebuffer);
    GLbitfield mask = GL_DEPTH_BUFFER_BIT;
    if (n == 1) mask |= GL_COLOR_BUFFER_BIT;
    gl->BlitFramebuffer(0,0,w*n,h*n,0,0,w,h,mask,GL_NEAREST);
    if (n == 2) {
        gl->BlitFramebuffer(0,0,w*n,h*n,0,0,w,h,GL_COLOR_BUFFER_BIT,GL_LINEAR);
    } else if (n > 2) {
        glViewport(0,0,w,h);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_BLEND);
        glDisable(GL_CULL_FACE);
        glBindTexture(GL_TEXTURE_2D, r->scratch.color);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        gl->UseProgram(r->box_program);
        gl->Uniform1i(gl->GetUniformLocation(r->box_program, "n"), n);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        gl->UseProgram(r->program);
    }
    gl->BindFramebuffer(GL40_FRAMEBUFFER, target->framebuffer);
    if (w != r->logged_width || h != r->logged_height) {
        fprintf(stderr, "[quality] GPU resolve %dx%d -> %dx%d samples=%d\n", w*n,h*n,w,h,r->samples);
        r->logged_width = w;
        r->logged_height = h;
    }
}

static int draw_sequence(void* userdata) {
    const probe_sequence* task = userdata;
    const focom_gl40_draw* first = task->batches;
    focom_gl40_replay* replay = task->replay;
    const core_gl* gl = &replay->gl;
    int scale = task->output.scale ? (int)task->output.scale : 1;
    int width = first->target_width * scale, height = first->target_height * scale;
    replay_target* target = &replay->render[task->output.slot];
    if (!bind_target(replay, target, width, height)) return 0;
    int resolve = scale == 1 && (task->output.display || task->output.bgra) &&
                  (replay->superscale > 1 || replay->samples > 1);
    if (resolve) {
        int n = replay->superscale;
        if (width > replay->max_viewport[0]/n || height > replay->max_viewport[1]/n ||
            !bind_target(replay, &replay->scratch, width*n, height*n)) {
            fprintf(stderr, "[quality] Cannot allocate quality target, reverting to native rendering\n");
            replay->superscale = replay->samples = 1;
            gl->BindFramebuffer(GL40_FRAMEBUFFER, target->framebuffer);
            resolve = 0;
        } else scale = n;
    }
    replay->texture_uploads = 0;
    /* A view is immutable within this sequence only. Its address can be
     * reused for different pixels on the next call, even after an error. */
    for (size_t i = 0; i < TEXTURE_CACHE_SLOTS; ++i) replay->textures[i].snapshot = NULL;
    uint32_t c = task->clear_argb;
    glClearColor((float)((c >> 16) & 255) / 255, (float)((c >> 8) & 255) / 255,
                 (float)(c & 255) / 255, (float)(c >> 24) / 255);
    glClearDepth(task->clear_depth);
    glDepthMask(GL_TRUE);
    focom_frame_metrics* stats = task->output.metrics;
    LARGE_INTEGER hz={0}, begin={0}, submitted={0}, colored={0}, ended;
    GLuint timer=0;
    uint64_t ns=0;
    unsigned completed=0;
    if (stats) {
        QueryPerformanceFrequency(&hz);
        QueryPerformanceCounter(&begin);
        /* Poll older frames. Never stall the interactive renderer to get a
         * timer result. If the driver lags four frames, skip the next sample. */
        if (!replay->elapsed[0]) gl->GenQueries(4,replay->elapsed);
        while (replay->pending) {
            GLuint ready=0, id=replay->elapsed[replay->head];
            gl->GetQueryObjectuiv(id,0x8867 /* GL_QUERY_RESULT_AVAILABLE */,&ready);
            if (!ready) break;
            uint64_t delta=0;
            gl->GetQueryObjectui64v(id,GL40_QUERY_RESULT,&delta);
            ns+=delta;
            ++completed;
            replay->head=(replay->head+1)%4;
            --replay->pending;
        }
        if (replay->pending<4) {
            timer=replay->elapsed[(replay->head+replay->pending)%4];
            gl->BeginQuery(0x88BF /* GL_TIME_ELAPSED */,timer);
        }
    }
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    /* A one-pixel selection outline must still cover one guest pixel after SSAA. */
    GLfloat line = resolve ? (GLfloat)scale : 1.f;
    glLineWidth(line < replay->max_line_width ? line : replay->max_line_width);
    if (task->samples && !replay->query) gl->GenQueries(1, &replay->query);
    if (!stream_frame(replay,task->batches,task->count)) {
        if (timer) gl->EndQuery(0x88BF);
        return 0;
    }
    size_t offset = 0;
    unsigned submitted_draws = 0;
    for (size_t i=0; i<task->count; ) {
        const focom_gl40_draw* batch = &task->batches[i];
        const focom_gl40_draw* previous = i ? batch - 1 : NULL;
        GLuint temporary = 0;
        if (batch->texture && !bind_draw_texture(replay,batch,&temporary)) {
            if (timer) gl->EndQuery(0x88BF);
            if (temporary) glDeleteTextures(1,&temporary);
            return 0;
        }
        size_t next = i+1;
        GLsizei length = replay->lengths[i];
        int group = batch->primitive == FOCOM_GL40_TRIANGLES ? 3 :
                    batch->primitive == FOCOM_GL40_LINES ? 2 : 0;
        while (!task->samples && group && !(length % group) && next < task->count &&
               same_state(batch, &task->batches[next])) length += replay->lengths[next++];
        submit_batch(replay,batch,previous,scale,task->samples ? task->samples+i : NULL,offset,length);
        if (temporary) glDeleteTextures(1,&temporary);
        ++submitted_draws;
        offset += length;
        i = next;
    }
    if (resolve) resolve_quality(replay, target);
    if (stats) {
        if (timer) {
            gl->EndQuery(0x88BF);
            ++replay->pending;
        }
        QueryPerformanceCounter(&submitted);
    }
    if (task->pixel) {
        focom_gl40_pixel* pixel = task->pixel;
        int y = first->target_height - pixel->y - 1;
        glReadPixels(pixel->x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel->rgba);
        glReadPixels(pixel->x, y, 1, 1, GL_DEPTH_COMPONENT, GL_FLOAT, &pixel->depth);
    }
    if (task->output.bgra) read_color(task->output.bgra, width, height);
    if (task->output.guest_bgra) {
        int guest_w = first->target_width, guest_h = first->target_height;
        if (!bind_target(replay, &replay->guest, guest_w, guest_h)) return 0;
        gl->BindFramebuffer(GL40_READ_FRAMEBUFFER, target->framebuffer);
        gl->BlitFramebuffer(0, 0, width, height, 0, 0, guest_w, guest_h,
                            GL_COLOR_BUFFER_BIT | (task->output.depth ? GL_DEPTH_BUFFER_BIT : 0), GL_NEAREST);
        gl->BindFramebuffer(GL40_READ_FRAMEBUFFER, replay->guest.framebuffer);
        width = guest_w;
        height = guest_h;
        read_color(task->output.guest_bgra, width, height);
    }
    if (stats) QueryPerformanceCounter(&colored);
    if (task->output.depth) {
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(0, 0, width, height, GL_DEPTH_COMPONENT, GL_UNSIGNED_SHORT, task->output.depth);
        glPixelStorei(GL_PACK_ALIGNMENT, 4);
        flip_rows((uint8_t*)task->output.depth, (size_t)width * 2, height);
    }
    if (stats) {
        QueryPerformanceCounter(&ended);

        double ms = 1000.0 / hz.QuadPart;
        *stats = (focom_frame_metrics){
            .submit_ms=(submitted.QuadPart - begin.QuadPart)*ms, .gpu_ms=ns/1e6, .gpu_samples=completed,
            .color_ms=task->output.bgra ? (colored.QuadPart - submitted.QuadPart)*ms : 0,
            .depth_ms=task->output.depth ? (ended.QuadPart - colored.QuadPart)*ms : 0,
            .uploads=replay->texture_uploads, .draws=submitted_draws,
            .buffer_uploads=2};
    }
    GLenum error = glGetError();
    if (error != GL_NO_ERROR) fprintf(stderr, "[gl40] Guest draw OpenGL error: 0x%04X\n", error);
    if (task->output.display && !display_image(replay,target,task->output.display)) return 0;
    if (task->output.texture_uploads) *task->output.texture_uploads = replay->texture_uploads;
    return error == GL_NO_ERROR;
}

static int valid_target(const focom_gl40_draw* batches, size_t count) {
    if (!batches || !count || batches[0].target_width <= 0 || batches[0].target_height <= 0) return 0;
    for (size_t i = 1; i < count; i++) {
        if (batches[i].target_width != batches[0].target_width ||
            batches[i].target_height != batches[0].target_height) return 0;
    }
    return 1;
}

int focom_gl40_probe_sequence(const focom_gl40_draw* batches, size_t count,
                               unsigned* samples, focom_gl40_pixel* pixel) {
    if (!valid_target(batches, count)) return 0;
    if (pixel && (pixel->x < 0 || pixel->x >= batches[0].target_width ||
                  pixel->y < 0 || pixel->y >= batches[0].target_height)) return 0;
    focom_gl40_replay* replay = focom_gl40_replay_create();
    probe_sequence task = {.replay=replay, .batches=batches, .count=count, .samples=samples, .pixel=pixel, .clear_depth=1};
    int result = replay && focom_wgl_call(replay->context, draw_sequence, &task);
    focom_gl40_replay_destroy(replay);
    return result;
}

int focom_gl40_probe_draw(const focom_gl40_draw* batch, unsigned* samples) {
    return focom_gl40_probe_sequence(batch, 1, samples, NULL);
}

int focom_gl40_replay_image(focom_gl40_replay* replay, const focom_gl40_draw* batches, size_t count,
                            uint32_t clear_argb, double clear_depth, focom_gl40_readback output) {
    unsigned scale = output.scale ? output.scale : 1;
    if (!replay || !valid_target(batches, count) || output.slot >= 2 ||
        (!output.bgra && !output.display) || (output.display && (scale != 1 || output.guest_bgra)) ||
        (unsigned)batches[0].target_width > INT_MAX / scale ||
        (unsigned)batches[0].target_height > INT_MAX / scale) return 0;
    size_t width = (size_t)batches[0].target_width * scale;
    size_t height = (size_t)batches[0].target_height * scale;
    size_t depth_width = output.guest_bgra ? width / scale : width;
    size_t depth_height = output.guest_bgra ? height / scale : height;
    if ((output.bgra && width > output.bgra_bytes / 4 / height) ||
        (output.guest_bgra && depth_width > output.guest_bgra_bytes / 4 / depth_height) ||
        (output.depth && depth_width > output.depth_count / depth_height)) return 0;
    probe_sequence task = {.replay=replay, .batches=batches, .count=count, .clear_argb=clear_argb,
                           .clear_depth=clear_depth, .output=output};
    if (output.display)
        return focom_wgl_present(replay->context,output.display->window,
                                 output.metrics ? &output.metrics->swap_ms : NULL,draw_sequence,&task);
    return focom_wgl_call(replay->context, draw_sequence, &task);
}

typedef struct {
    focom_gl40_replay* replay;
    replay_target* target;
    uint32_t* color;
    uint16_t* depth;
} read_job;

static int read_retained(void* data) {
    read_job* job = data;
    int w = job->target->width, h = job->target->height;
    job->replay->gl.BindFramebuffer(GL40_FRAMEBUFFER, job->target->framebuffer);
    if (job->color) read_color(job->color,w,h);
    if (job->depth) {
        glPixelStorei(GL_PACK_ALIGNMENT,1);
        glReadPixels(0,0,w,h,GL_DEPTH_COMPONENT,GL_UNSIGNED_SHORT,job->depth);
        glPixelStorei(GL_PACK_ALIGNMENT,4);
        flip_rows((uint8_t*)job->depth,(size_t)w*2,h);
    }
    return glGetError() == GL_NO_ERROR;
}

static int read_slot(focom_renderer* r, unsigned slot, int w, int h, uint32_t* color, uint16_t* depth) {
    if (!r || slot >= 2 || (!color && !depth) || w <= 0 || h <= 0 ||
        w != r->render[slot].width || h != r->render[slot].height) return 0;
    read_job job={r,&r->render[slot],color,depth};
    return focom_wgl_call(r->context,read_retained,&job);
}

const focom_renderer_api* focom_opengl_backend(void) {
    static const focom_renderer_api api = {
        "OpenGL 4.0", focom_gl40_replay_create, focom_gl40_replay_destroy,
        focom_gl40_replay_image, read_slot
    };
    return &api;
}
