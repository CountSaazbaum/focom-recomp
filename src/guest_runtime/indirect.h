#pragma once

/* The Windows runtime publishes its existing table after applying all
 * session overrides. It never contains imports or synthetic COM methods. */
extern recomp_func_t const *focom_call_table;
recomp_func_t focom_checked_resolve(uint32_t va);

static inline recomp_func_t focom_indexed_target(uint32_t va, recomp_func_t const *table) {
    uint32_t offset = va - 0x00400000u;
    if ((offset & 0xFFC0000Fu) || recomp_is_import) return NULL;
    return table[offset >> 4];
}

static inline recomp_func_t focom_resolve_call(uint32_t va) {
    if (!focom_call_table) return focom_checked_resolve(va);
    recomp_func_t fn = focom_indexed_target(va, focom_call_table);
    return fn ? fn : recomp_resolve(va);
}
