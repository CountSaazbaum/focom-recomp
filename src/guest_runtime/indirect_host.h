#pragma once
#include "indirect.h"

#if FOCOM_IMAGE_BASE != 0x00400000u || DISPATCH_BLOCKS != (1u << 18)
#error Update the bounds in focom_indexed_target before changing the dispatch layout
#endif

recomp_func_t const *focom_call_table;
static int focom_check_indirect;

static void focom_publish_calls(void) {
    const char *mode = getenv("FOCOM_ICALL_MODE");
    focom_check_indirect = mode && !strcmp(mode, "check");
    int direct = !mode || !strcmp(mode, "indexed");
    focom_call_table = direct ? aligned_calls : NULL;
    fprintf(stderr, "[icall] mode=%s\n", direct ? "indexed" :
            (focom_check_indirect ? "check" : "original"));
}

/* The diagnostic path resolves each call exactly once, including imports
 * with observable side effects. Keep counters private to each guest thread. */
recomp_func_t focom_checked_resolve(uint32_t va) {
    recomp_func_t original = recomp_resolve(va);
    if (focom_check_indirect) {
        static __declspec(thread) unsigned calls, hits, repeated, previous;
        recomp_func_t fast = focom_indexed_target(va, aligned_calls);
        if (fast && fast != original) {
            fprintf(stderr, "[icall-mismatch] va=%08X\n", va);
            abort();
        }
        hits += fast != NULL;
        repeated += calls && previous == va;
        previous = va;
        if (++calls == 262144) {
            fprintf(stderr, "[icall-check] tid=%lu calls=%u hits=%u repeated=%u\n",
                    (unsigned long)GetCurrentThreadId(), calls, hits, repeated);
            calls = hits = repeated = 0;
        }
    }
    return original;
}
