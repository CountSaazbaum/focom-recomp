#pragma once

/* Preserve the eight logical slots (including the signed integer shadows)
 * of the toolkit's shift stack. Repeated balanced pushes/pops touch only
 * the slot entering the window. No stale ninth value can reappear. */
static __declspec(noinline) void focom_center_stack(FocomCpu *cpu) {
    memmove(cpu->r_g_st + 16, cpu->r_g_st + cpu->first, 8 * sizeof(double));
    memmove(cpu->r_g_st_i64 + 16, cpu->r_g_st_i64 + cpu->first, 8 * sizeof(int64_t));
    cpu->first = 16;
}

static __forceinline void focom_push(FocomCpu *cpu, double value) {
    if (!cpu->first) focom_center_stack(cpu);
    unsigned first = --cpu->first;
    cpu->r_g_st[first] = value;
    cpu->r_g_st_i64[first] = 0;
    ++cpu->r_g_fp_top;
}

static __forceinline double focom_pop(FocomCpu *cpu) {
    if (cpu->first == 32) focom_center_stack(cpu);
    unsigned first = cpu->first++;
    double value = cpu->r_g_st[first];
    cpu->r_g_st[first + 8] = 0.0;
    cpu->r_g_st_i64[first + 8] = 0;
    --cpu->r_g_fp_top;
    return value;
}

/* Generated functions and the CRT use the same window. The toolkit's
 * original helpers remain available to the differential test. */
#define fp_push_impl(st, top, value) focom_push(&FOCOM_CPU, (value))
#define fp_pop_impl(st, top) focom_pop(&FOCOM_CPU)
