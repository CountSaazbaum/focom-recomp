#pragma once

/* Each VA is a compile-time constant in the lift. The compiler eliminates
 * the hook test everywhere except the actual script, sky and audio entries.
 * The full toolkit path also records the ring, so never record twice. */
extern int focom_full_trace;
extern void (*recomp_trace_extra)(uint32_t);
#define FOCOM_HAS_HOOK(va) ( \
    (va) == 0x0052C300u || (va) == 0x005127E0u || (va) == 0x00512170u || \
    (va) == 0x005F0B20u || (va) == 0x006AE1F0u || (va) == 0x0069BB50u || \
    (va) == 0x005B7BF0u || (va) == 0x005B7C00u || (va) == 0x005B8000u || \
    (va) == 0x005B8010u || (va) == 0x005B8140u || (va) == 0x005B8230u)
#define RECOMP_ENTER(va) do { \
    g_cur_func = (va); \
    RECOMP_FLAGS_IN(); \
    if (focom_full_trace) recomp_trace_enter(va); \
    else { \
        g_enter_trace[g_enter_idx++ & (RECOMP_ENTER_SIZE - 1)] = (va); \
        if (FOCOM_HAS_HOOK(va) && recomp_trace_extra) recomp_trace_extra(va); \
    } \
} while (0)
