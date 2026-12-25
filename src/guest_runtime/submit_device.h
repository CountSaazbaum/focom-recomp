#pragma once

/* Host side, included after the real D3D7 setter. Keep the CPU lookup
 * in another translation unit so clang-cl retains the pointer across calls. */
int focom_submit_check;
static int submit_context_only;

FocomCpu *focom_submit_context(void) {
    static int initialized;
    /* Guest entry is serialized by g_mach. */
    if (!initialized) {
        const char *mode = getenv("FOCOM_SUBMIT_MODE");
        submit_context_only = mode && !strcmp(mode, "context");
        focom_submit_check = mode && !strcmp(mode, "check");
        fprintf(stderr, "[submit] 00770F00 mode=%s\n",
                submit_context_only ? "context" : focom_submit_check ? "check" : "native");
        initialized = 1;
    }
    return &focom_cpu;
}

/* Return the live state, never a cache that could go stale on ApplyStateBlock.
 * Check the actual method and preserve the first-use COM diagnostic. */
uint32_t *focom_submit_states(uint32_t table, uint32_t setter) {
    if (submit_context_only || g_sb_rec || g_trace || g_probe_count ||
        !table || table != g_vtbl_d3ddev || (setter & 3) ||
        ddraw_lookup_method(setter) != d3ddev_SetRenderState)
        return NULL;
    return g_d3d_rs + 145;
}
