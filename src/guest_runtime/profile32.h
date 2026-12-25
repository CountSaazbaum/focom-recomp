#pragma once

/* PE32 generator hooks, expanded only inside profiled guest functions.
 * The helper returns this thread's live state, including through callbacks. */
#define RECOMP_CACHED_REGS \
    extern FocomCpu *focom_hot_context(void); \
    FocomCpu *const focom_local = focom_hot_context();

/* Match focom_push, multiply and focom_pop without changing first/fp_top
 * between instructions. Preserve even the inactive slot and its shadow so
 * a complete FocomCpu snapshot still compares byte for byte. */
#define RECOMP_X87_DUP_MUL_STORE(src_va, dst_va) do { \
    if (!focom_local->first) focom_center_stack(focom_local); \
    unsigned slot_ = focom_local->first; \
    double product_ = focom_local->r_g_st[slot_] * (double)*(float*)ADDR(src_va); \
    focom_local->r_g_st[slot_-1] = product_; \
    focom_local->r_g_st_i64[slot_-1] = focom_local->r_g_st_i64[slot_]; \
    focom_local->r_g_st[slot_+7] = 0.0; \
    focom_local->r_g_st_i64[slot_+7] = 0; \
    *(float*)ADDR(dst_va) = (float)product_; \
} while (0)
