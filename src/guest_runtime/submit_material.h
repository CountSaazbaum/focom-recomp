#pragma once

extern FocomCpu *focom_submit_context(void);
extern uint32_t *focom_submit_states(uint32_t table, uint32_t setter);
extern int focom_submit_check;
extern int focom_full_trace;

/* 00771042..0077111A. Assign the two vertex colours in the order
 * diffuse, specular, emissive, ambient. Zero selects the material. */
static void submit_apply(FocomCpu *focom_local, uint32_t *states, uint32_t device,
                         uint32_t table, uint32_t setter, uint32_t format) {
    unsigned diffuse = !!(format & 0x2000);
    unsigned next = 1 + diffuse;
    unsigned specular = (format & 0x4000) ? next : 0;
    if (specular) next = next == 1 ? 2 : 0;
    unsigned emissive = (format & 0x8000) ? next : 0;
    if (emissive) next = next == 1 ? 2 : 0;
    unsigned shared = diffuse && (format & 0x04000000);
    unsigned ambient = shared ? 1 : (format & 0x1000) ? next : 0;
    if (states[0] != diffuse)  states[0] = diffuse;
    if (states[1] != specular) states[1] = specular;
    if (states[3] != emissive) states[3] = emissive;
    if (states[2] != ambient)  states[2] = ambient;

    /* Preserve the four logical calls for crash reports without resolving
     * each target. Their __stdcall frames overlap. Only the last survives. */
    for (unsigned i = 0; i < 4; ++i) RECOMP_ICALL_TRACE(setter);
    MEM32(esp - 16) = RECOMP_RETADDR;
    MEM32(esp - 12) = device;
    MEM32(esp - 8) = 147;
    MEM32(esp - 4) = ambient;
    eax = 0;
    edi = next;
    if (!diffuse || (format & 0xc000)) edx = table;
    ecx = (format & 0x8000) ? emissive : table;
    if (shared || !(format & 0x1000)) edx = table;
    else ecx = table;
    g_flag_k = FK_NARROW(FK_TEST, 24);
    g_flag_a = (format & 0xff00u) << 16;
    g_flag_b = shared ? 0x20000000u : 0x10000000u;
    g_flag_cf = 0;
}

/* Compare on real input. Run the native side against private register and
 * material copies. Restore stack scratch and rewind the four trace slots,
 * then let the original COM calls produce the live state exactly once. */
static __declspec(noinline) void submit_compare(FocomCpu *focom_local, uint32_t *states,
        uint32_t device, uint32_t table, uint32_t setter, uint32_t format) {
    static unsigned checked;
    FocomCpu predicted;
    uint32_t expected[4], saved[4], scratch[4];
    uint32_t idx = g_icall_trace_idx, calls = g_icall_count;
    void *base = (void *)ADDR(esp - 16);
    memcpy(saved, base, sizeof saved);
    memcpy(&predicted, focom_local, sizeof predicted);
    memcpy(expected, states, sizeof expected);
    submit_apply(&predicted, expected, device, table, setter, format);
    memcpy(scratch, base, sizeof scratch);
    memcpy(base, saved, sizeof saved);
    g_icall_trace_idx = idx;
    g_icall_count = calls;
    submit_reference(focom_local);
    if (memcmp(&predicted, focom_local, sizeof predicted) ||
        memcmp(expected, states, sizeof expected) || memcmp(scratch, base, sizeof scratch) ||
        g_icall_trace_idx != idx + 4 || g_icall_count != calls + 4) {
        fprintf(stderr, "[submit-mismatch] format=%08X checked=%u\n", format, checked);
        abort();
    }
    ++checked;
    if (!(checked & (checked-1))) fprintf(stderr, "[submit-verified] calls=%u\n", checked);
}

static int submit_materials(FocomCpu *focom_local) {
    if (focom_full_trace || ebx || MEM8(esi + 0x2c)) return 0;
    uint32_t device = MEM32(esi);
    uint32_t table = MEM32(device);
    uint32_t setter = MEM32(table + 0x50);
    uint32_t *states = focom_submit_states(table, setter);
    if (!states) return 0;
    uint32_t format = MEM32(esp + 0x2c);
    if (focom_submit_check)
        submit_compare(focom_local, states, device, table, setter, format);
    else
        submit_apply(focom_local, states, device, table, setter, format);
    return 1;
}
