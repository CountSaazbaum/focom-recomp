/* Windows frame capture. Only the guest thread creates and checks snapshots.
 * Slots belong to the immutable copies, not to the draws referencing them.
 * Every new copy (including an ineligible one) initializes its slot. */
#ifndef FOCOM_TEXTURE_WATCH_H
#define FOCOM_TEXTURE_WATCH_H

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../render/gl40/texture_upload.h"

enum { WATCH_PAGE = 4096, WATCH_MIN_BYTES = 16384 };
_Static_assert(GL_CAPTURE_BATCH_LIMIT <= UINT16_MAX, "texture owner slot overflow");

static struct {
    uintptr_t base;
    size_t bytes;
    int enabled, check;
    uint16_t owner[0x40000000u / WATCH_PAGE]; /* One-based, unique within a frame. */
    const uint8_t *source[GL_CAPTURE_BATCH_LIMIT];
} texture_watch;

static struct {
    unsigned copies, hits, checked, dirty, fallback, errors, mismatches;
    unsigned long long bytes;
} texture_stats;

void *focom_alloc_texture_heap(void *base, size_t bytes) {
    const char *mode = getenv("FOCOM_TEXTURE_REUSE");
    const DWORD flags = MEM_RESERVE | MEM_COMMIT;
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    texture_watch.check = mode && !strcmp(mode, "check");
    if ((!mode || !strcmp(mode, "on") || texture_watch.check) &&
        info.dwPageSize == WATCH_PAGE && bytes <= sizeof texture_watch.owner / sizeof(uint16_t) * WATCH_PAGE) {
        void *heap = VirtualAlloc(base, bytes, flags | MEM_WRITE_WATCH, PAGE_READWRITE);
        if (heap) {
            texture_watch.base = (uintptr_t)heap;
            texture_watch.bytes = bytes;
            texture_watch.enabled = 1;
            fprintf(stderr, "[texture-watch] mode=%s\n", texture_watch.check ? "check" : "on");
            return heap;
        }
    }
    fprintf(stderr, "[texture-watch] mode=off\n");
    return VirtualAlloc(base, bytes, flags, PAGE_READWRITE);
}

static void texture_report(unsigned frame, unsigned frames) {
    fprintf(stderr, "[texture-reuse] frame=%u frames=%u copies=%u hits=%u bytes=%llu checked=%u dirty=%u fallback=%u errors=%u mismatches=%u\n",
            frame, frames, texture_stats.copies, texture_stats.hits, texture_stats.bytes,
            texture_stats.checked, texture_stats.dirty, texture_stats.fallback,
            texture_stats.errors, texture_stats.mismatches);
    memset(&texture_stats, 0, sizeof texture_stats);
}

/* Never reset a shared boundary page. Its texture bytes are checked directly. */
static size_t texture_prefix(const focom_texture_view *v) {
    return (0u - (uintptr_t)v->pixels) & (WATCH_PAGE - 1);
}

static void texture_before_copy(unsigned slot, const focom_texture_view *v) {
    ++texture_stats.copies;
    texture_watch.source[slot] = NULL;
    size_t offset = (uintptr_t)v->pixels - texture_watch.base;
    if (!texture_watch.enabled || v->bytes < WATCH_MIN_BYTES ||
        offset >= texture_watch.bytes || v->bytes > texture_watch.bytes - offset) return;

    size_t prefix = texture_prefix(v);
    size_t pages = (v->bytes - prefix) / WATCH_PAGE;
    size_t first = (offset + prefix) / WATCH_PAGE;
    /* Invalidate any overlapping baseline before resetting, even on failure. */
    for (size_t j = 0; j < pages; ++j) texture_watch.owner[first+j] = (uint16_t)(slot+1);
    if (ResetWriteWatch((void *)(v->pixels + prefix), pages * WATCH_PAGE)) {
        ++texture_stats.errors;
        return;
    }
    texture_watch.source[slot] = v->pixels;
}

static int texture_clean(unsigned slot, const focom_texture_view *v, const focom_texture_view *saved) {
    if (!texture_watch.enabled || texture_watch.source[slot] != v->pixels ||
        !focom_same_texture_layout(v, saved)) return 0;
    size_t prefix = texture_prefix(v);
    size_t pages = (v->bytes - prefix) / WATCH_PAGE;
    size_t first = ((uintptr_t)v->pixels + prefix - texture_watch.base) / WATCH_PAGE;
    for (size_t j = 0; j < pages; ++j)
        if (texture_watch.owner[first+j] != slot+1) return 0;

    void *dirty;
    ULONG_PTR count = 1;
    DWORD granularity = 0;
    if (GetWriteWatch(0, (void *)(v->pixels + prefix), pages * WATCH_PAGE,
                      &dirty, &count, &granularity) || granularity != WATCH_PAGE) {
        ++texture_stats.errors;
        return 0;
    }
    size_t end = prefix + pages * WATCH_PAGE;
    if (count || memcmp(v->pixels, saved->pixels, prefix) ||
        memcmp(v->pixels + end, saved->pixels + end, v->bytes - end)) {
        ++texture_stats.dirty;
        return 0;
    }
    return 1;
}

static int texture_reusable(unsigned slot, const focom_texture_view *v,
                            const focom_texture_view *saved, uint32_t id) {
    if (texture_clean(slot, v, saved)) {
        if (texture_watch.check) {
            ++texture_stats.checked;
            if (!focom_gl40_same_texture(v, saved)) {
                ++texture_stats.mismatches;
                texture_watch.enabled = 0;
                fprintf(stderr, "[texture-mismatch] surface=%08X slot=%u bytes=%zu reuse disabled\n",
                        id, slot, v->bytes);
                ++texture_stats.fallback;
                return 0;
            }
        }
        ++texture_stats.hits;
        texture_stats.bytes += v->bytes;
        return 1;
    }
    ++texture_stats.fallback;
    return 0;
}
#endif
