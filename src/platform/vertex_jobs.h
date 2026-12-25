#pragma once

/* One producer (the guest machine owner). Workers only see immutable
 * snapshots and disjoint output slices. Never enter guest code or OpenGL. */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xmmintrin.h>
#include "raster.h"
#include "../render/gl40/guest_geometry.h"

enum { VERTEX_GROUP = 16, VERTEX_WORKERS_MAX = 4 };
typedef struct {
    const uint8_t *vertices;
    uint32_t fvf, count;
    uint32_t *colors;
    float *fog;
    focom_render_draw *batch;
    focom_render_vertex *decoded;
    size_t bytes;
    int decoded_ok;
    raster_fog_t mode;
    float start, end, view[16], world[16];
    raster_lighting_t lighting;
    raster_light_t lights[D3D_MAXLIGHT];
} VertexJob;

typedef struct {
    PTP_WORK work;
    unsigned csr;
    unsigned count;
    DWORD thread;
    LONGLONG ticks;
    VertexJob jobs[VERTEX_GROUP];
} VertexGroup;

static struct {
    PTP_POOL pool;
    TP_CALLBACK_ENVIRON env;
    int initialized, verify, measure;
    unsigned workers, sent;
    unsigned used;
    focom_render_vertex geometry[131072];
    VertexGroup groups[(GL_CAPTURE_BATCH_LIMIT + VERTEX_GROUP - 1) / VERTEX_GROUP];
    struct {
        LONGLONG work, wait, serial;
        unsigned jobs, vertices, groups, verified, threads, decoded;
        DWORD ids[VERTEX_WORKERS_MAX];
    } stats;
} vertex_queue;

/* Materialize only fully valid lists. The normal renderer can discard
 * individual bad triangles and retains that responsibility on failure. */
static int vertex_decode(const VertexJob *job) {
    if (!job->decoded || !focom_gl40_decode_vertices(job->fvf, job->vertices,
        job->bytes, job->decoded, job->count)) return 0;
    for (unsigned i = 0; i < job->count; ++i) {
        focom_render_vertex *v = &job->decoded[i];
        if (job->fog) v->fog_visibility = job->fog[i];
        if (job->colors) {
            uint32_t c = job->colors[i];
            v->diffuse[0] = (uint8_t)(c >> 16);
            v->diffuse[1] = (uint8_t)(c >> 8);
            v->diffuse[2] = (uint8_t)c;
            v->diffuse[3] = (uint8_t)(c >> 24);
        }
    }
    return 1;
}

static LONGLONG vertex_clock(void) {
    LARGE_INTEGER t;
    if (!vertex_queue.measure) return 0;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

static void vertex_evaluate(const VertexJob *job, uint32_t *colors, float *fog) {
    if (colors) raster_light_vertices(&job->lighting, job->fvf, job->vertices, job->count, colors);
    if (fog) {
        const rstate_t state = {.fog=job->mode, .fog_view=job->view,
                                .fog_start=job->start, .fog_end=job->end};
        raster_fog_vertices(&state, job->fvf, job->vertices, job->count, fog);
    }
}

static void CALLBACK vertex_worker(PTP_CALLBACK_INSTANCE instance, void *data, PTP_WORK work) {
    (void)instance;
    (void)work;
    VertexGroup *group = data;
    LONGLONG start = vertex_clock();
    unsigned previous = _mm_getcsr();
    _mm_setcsr(group->csr);
    for (unsigned i = 0; i < group->count; ++i) {
        VertexJob *job = &group->jobs[i];
        vertex_evaluate(job, job->colors, job->fog);
        job->decoded_ok = vertex_decode(job);
    }
    _mm_setcsr(previous);
    group->thread = GetCurrentThreadId();
    group->ticks = vertex_clock() - start;
}

static unsigned vertex_worker_count(const char *setting) {
    if (setting && strcmp(setting, "auto")) {
        return setting[0] >= '0' && setting[0] <= '0' + VERTEX_WORKERS_MAX && !setting[1]
            ? (unsigned)(setting[0] - '0') : 0;
    }
    /* Count usable physical cores once. SMT siblings share execution resources. */
    DWORD_PTR process, system;
    DWORD bytes = 0;
    if (!GetProcessAffinityMask(GetCurrentProcess(), &process, &system)) return 0;
    GetLogicalProcessorInformation(NULL, &bytes);
    SYSTEM_LOGICAL_PROCESSOR_INFORMATION *info = bytes ? malloc(bytes) : NULL;
    unsigned cores = 0;
    if (info && GetLogicalProcessorInformation(info, &bytes)) {
        for (size_t i = 0; i < bytes / sizeof(*info); ++i)
            if (info[i].Relationship == RelationProcessorCore && (info[i].ProcessorMask & process)) ++cores;
    }
    free(info);
    return cores >= 4 ? 2 : cores >= 2 ? 1 : 0;
}

static void vertex_finish(void);
static void vertex_shutdown(void) {
    if (!vertex_queue.pool) return;
    vertex_finish();
    for (size_t i = 0; i < sizeof(vertex_queue.groups)/sizeof(VertexGroup); ++i) {
        if (vertex_queue.groups[i].work) CloseThreadpoolWork(vertex_queue.groups[i].work);
    }
    DestroyThreadpoolEnvironment(&vertex_queue.env);
    CloseThreadpool(vertex_queue.pool);
    vertex_queue.pool = NULL;
}

static void vertex_init(void) {
    const char *setting = getenv("FOCOM_VERTEX_WORKERS");
    unsigned n = vertex_worker_count(setting);
    vertex_queue.measure = getenv("FOCOM_LOG_FPS") != NULL;
    vertex_queue.verify = getenv("FOCOM_VERIFY_VERTICES") != NULL;
    vertex_queue.initialized = 1;
    if (n && (vertex_queue.pool = CreateThreadpool(NULL)) != NULL) {
        SetThreadpoolThreadMaximum(vertex_queue.pool, n);
        InitializeThreadpoolEnvironment(&vertex_queue.env);
        SetThreadpoolCallbackPool(&vertex_queue.env, vertex_queue.pool);
        vertex_queue.workers = n;
        atexit(vertex_shutdown);
    }
    fprintf(stderr, "[vertex-pool] workers=%u verify=%d\n", vertex_queue.workers, vertex_queue.verify);
}

static void vertex_submit(VertexGroup *group) {
    if (!group->work) group->work = CreateThreadpoolWork(vertex_worker, group, &vertex_queue.env);
    ++vertex_queue.sent;
    if (group->work) SubmitThreadpoolWork(group->work);
    else vertex_worker(NULL, group, NULL);
}

static void vertex_enqueue(const rstate_t *state, uint32_t fvf, const uint8_t *vertices,
                           uint32_t count, uint32_t *colors, float *fog, focom_render_draw *batch) {
    if (!vertex_queue.initialized) vertex_init();
    ++vertex_queue.stats.jobs;
    vertex_queue.stats.vertices += count;
    unsigned csr = _mm_getcsr() & ~0x3fu;
    const unsigned capacity = sizeof(vertex_queue.groups)/sizeof(VertexGroup);
    if (vertex_queue.sent < capacity) {
        VertexGroup *pending = &vertex_queue.groups[vertex_queue.sent];
        if (pending->count && csr != pending->csr) vertex_submit(pending);
    }
    if (!vertex_queue.pool || (state->lighting && state->lighting->count > D3D_MAXLIGHT) ||
        (fog && !state->fog_view) || vertex_queue.sent >= capacity) {
        LONGLONG start = vertex_clock();
        if (colors) raster_light_vertices(state->lighting, fvf, vertices, count, colors);
        if (fog) raster_fog_vertices(state, fvf, vertices, count, fog);
        vertex_queue.stats.serial += vertex_clock() - start;
        return;
    }
    VertexGroup *group = &vertex_queue.groups[vertex_queue.sent];
    group->csr = csr;
    VertexJob *job = &group->jobs[group->count++];
    job->vertices = vertices;
    job->count = count;
    job->fvf = fvf;
    job->colors = colors;
    job->fog = fog;
    job->batch = batch;
    job->decoded = NULL;
    job->bytes = 0;
    if (batch && count <= sizeof vertex_queue.geometry / sizeof *vertex_queue.geometry - vertex_queue.used) {
        job->decoded = vertex_queue.geometry + vertex_queue.used;
        vertex_queue.used += count;
        job->bytes = batch->vertex_bytes;
    }
    if (colors) {
        job->lighting = *state->lighting;
        memcpy(job->world, state->lighting->world, sizeof job->world);
        if (job->lighting.count)
            memcpy(job->lights, state->lighting->lights, job->lighting.count * sizeof(raster_light_t));
        job->lighting.world = job->world;
        job->lighting.lights = job->lights;
    }
    if (fog) {
        job->mode = state->fog;
        job->start = state->fog_start;
        job->end = state->fog_end;
        memcpy(job->view, state->fog_view, sizeof job->view);
    }
    if (group->count == VERTEX_GROUP) vertex_submit(group);
}

static void vertex_verify(const VertexJob *job) {
    size_t bytes = (size_t)job->count * 4;
    uint32_t *check = malloc(bytes * 2);
    if (!check) abort();
    float *fog = (float *)(check + job->count);
    vertex_evaluate(job, job->colors ? check : NULL, job->fog ? fog : NULL);
    if (job->decoded) {
        focom_render_vertex *ref = malloc(job->count * sizeof *ref);
        if (!ref) abort();
        int ok = focom_gl40_decode_vertices(job->fvf, job->vertices, job->bytes, ref, job->count);
        if (ok != job->decoded_ok) abort();
        for (unsigned i = 0; ok && i < job->count; ++i) {
            if (job->fog) ref[i].fog_visibility = fog[i];
            if (job->colors) {
                for (int k = 0; k < 4; ++k)
                    ref[i].diffuse[k] = (uint8_t)(check[i] >> ((2 - k + 4) % 4 * 8));
            }
            if (memcmp(&ref[i], &job->decoded[i], sizeof *ref)) {
                fprintf(stderr, "[geometry-mismatch] fvf=%x index=%u\n", job->fvf, i);
                abort();
            }
        }
        free(ref);
    }
    if ((job->colors && memcmp(check, job->colors, bytes)) ||
        (job->fog && memcmp(fog, job->fog, bytes))) {
        fprintf(stderr, "[vertex-mismatch] fvf=%x count=%u\n", job->fvf, job->count);
        abort();
    }
    free(check);
    ++vertex_queue.stats.verified;
}

/* Fence before any consumer (including software replay) or storage reuse. */
static void vertex_finish(void) {
    if (!vertex_queue.pool) return;
    if (vertex_queue.sent < sizeof(vertex_queue.groups)/sizeof(VertexGroup)) {
        VertexGroup *tail = &vertex_queue.groups[vertex_queue.sent];
        if (tail->count) vertex_submit(tail);
    }
    if (!vertex_queue.sent) return;
    LONGLONG start = vertex_clock();
    for (unsigned i = 0; i < vertex_queue.sent; ++i) {
        VertexGroup *group = &vertex_queue.groups[i];
        if (group->work) WaitForThreadpoolWorkCallbacks(group->work, FALSE);
        vertex_queue.stats.work += group->ticks;
        ++vertex_queue.stats.groups;
        unsigned k = 0;
        while (k < vertex_queue.stats.threads && vertex_queue.stats.ids[k] != group->thread) ++k;
        if (k == vertex_queue.stats.threads && k < VERTEX_WORKERS_MAX && group->thread != GetCurrentThreadId())
            vertex_queue.stats.ids[vertex_queue.stats.threads++] = group->thread;
        if (vertex_queue.verify)
            for (unsigned j = 0; j < group->count; ++j) vertex_verify(&group->jobs[j]);
        for (unsigned j = 0; j < group->count; ++j) {
            VertexJob *job = &group->jobs[j];
            if (job->decoded_ok) {
                job->batch->decoded = job->decoded;
                vertex_queue.stats.decoded += job->count;
            }
        }
        group->count = 0;
    }
    vertex_queue.stats.wait += vertex_clock() - start;
    vertex_queue.sent = 0;
}

static void vertex_report(unsigned frame, unsigned frames, double ms) {
    fprintf(stderr, "[vertex-profile] frame=%u frames=%u workers=%u threads=%u jobs=%u vertices=%u groups=%u verified=%u work_ms=%.4f wait_ms=%.4f serial_ms=%.4f decoded=%u\n",
        frame, frames, vertex_queue.workers, vertex_queue.stats.threads,
        vertex_queue.stats.jobs, vertex_queue.stats.vertices, vertex_queue.stats.groups,
        vertex_queue.stats.verified, vertex_queue.stats.work * ms,
        vertex_queue.stats.wait * ms, vertex_queue.stats.serial * ms, vertex_queue.stats.decoded);
    memset(&vertex_queue.stats, 0, sizeof vertex_queue.stats);
}
