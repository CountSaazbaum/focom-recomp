#include "recomp_types.h"

#ifdef FOCOM_CONTEXT_PROBE
#include <intrin.h>
#include <stdio.h>
#include <windows.h>
extern IMAGE_DOS_HEADER __ImageBase;

/* One getter call per selected body. Emit thresholds so an abrupt end
 * of a replay still leaves a lower bound for each thread and caller. */
static void record_context(uintptr_t pc) {
    static __declspec(thread) struct { uintptr_t pc; uint64_t count; } slots[128];
    unsigned i = (unsigned)(pc >> 4) & 127;
    for (unsigned n = 0; n < 128; ++n, i = (i + 1) & 127) {
        if (slots[i].pc && slots[i].pc != pc) continue;
        slots[i].pc = pc;
        uint64_t count = ++slots[i].count;
        if (!(count & (count - 1)))
            fprintf(stderr, "[context-probe] tid=%lu rva=%llX count=%llu\n",
                    (unsigned long)GetCurrentThreadId(),
                    (unsigned long long)(pc - (uintptr_t)&__ImageBase), (unsigned long long)count);
        return;
    }
    fputs("[context-probe] table full\n", stderr);
    abort();
}
#endif

/* A direct &focom_cpu initializer lets clang-cl rematerialize the TLS address
 * across guest memory accesses. Return the current thread's block once, with
 * no cross-thread cache and no dependency on the D3D device. */
__declspec(noinline) FocomCpu *focom_hot_context(void) {
#ifdef FOCOM_CONTEXT_PROBE
    record_context((uintptr_t)_ReturnAddress());
#endif
    return &focom_cpu;
}
