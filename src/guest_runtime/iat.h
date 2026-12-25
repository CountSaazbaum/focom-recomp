#ifndef FOCOM_GUEST_IAT_H
#define FOCOM_GUEST_IAT_H

#include "imports.h"

/* Validate the whole table before changing the first slot. Lifted indirect
 * calls use the 32-bit slot VA as a token, never a truncated host pointer.
 * The host binds data imports separately after this first pass. */
static inline int focom_init_iat(uint32_t base, uint32_t span,
                                 const import_entry_t* entries, unsigned count) {
    if (!entries || !count || span < 4 || base > UINT32_MAX - (span - 1)) return 0;
    for (unsigned i = 0; i < count; ++i) {
        uint32_t slot = entries[i].iat_va;
        if ((slot & 3) || slot < base || slot - base > span - 4) return 0;
        for (unsigned j = 0; j < i; ++j)
            if (entries[j].iat_va == slot) return 0;
    }
    for (unsigned i = 0; i < count; ++i)
        MEM32(entries[i].iat_va) = entries[i].iat_va;
    return 1;
}

#endif
