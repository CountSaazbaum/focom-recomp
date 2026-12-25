#pragma once
#include "wide_input.h"

enum { FOCOM_HANGAR_OFFSET = 245302260, FOCOM_HANGAR_BYTES = 12603 };

/* GamePP "Check For Poss Entry" in the German hangar. The original sums
 * the whole selection before attempting even the first boarding. Fuse its
 * two loops so that Lookup CPs sees the balance after each actual debit.
 * The existing type switch, MMF checks, capacity test, transfer, debit
 * and storage routines still run in the VM. Never edit selectedObjects. */
static inline void focom_hangar_word(unsigned char *p, uint32_t v) {
    memcpy(p, &v, sizeof v);
}

static inline int focom_hangar_script(unsigned char *data) {
    if (focom_script_hash(data, FOCOM_HANGAR_BYTES) != 0xfaa97e47u) return 0;
    /* DE line offsets are in words relative to the table. The two
     * extra entries fit the table padding. Keep the whole code block
     * the same size, including its initial and terminal offsets. */
    unsigned char *table = data + 3633;
    unsigned char original[8361 - 3633];
    memcpy(original, table, sizeof original);
    uint32_t old[125];
    memcpy(old, original, sizeof old);
    const unsigned char *src[125];
    for (unsigned i = 0; i <= 124; ++i) src[i] = original + 4*old[i];
    focom_hangar_word(table - 16, 126);

    /* Move the balance lookup inside the loop. Its old line becomes
     * a comment, leaving 36 bytes for the empty-selection check. */
    unsigned char *p = table + old[3]*4;
    memset(p, 0, 16);
    p[2] = 0x44;
    p[4] = 129;
    for (unsigned i = 4; i <= 14; ++i)
        focom_hangar_word(table + i*4, old[i] - 9);
    memcpy(p+16, src[4], (size_t)(src[14] - src[4]));
    focom_hangar_word(table + (old[5]-9)*4 + 8, 117); /* For ... Next */

    /* 14: Refresh playerCPs. 15: costOfVehicle <= playerCPs.
     * 16: Mark an affordable order in the former running-total scratch
     * slot. Keep 17..19 as comments to preserve every switch label. */
    p = table + (old[14]-9)*4;
    memcpy(p, src[3], 52);
    p[1] = 0x10;
    p += 52;
    focom_hangar_word(table + 15*4, (uint32_t)(p-table)/4);
    memcpy(p, src[16], 44);
    p[1] = 0x10;
    focom_hangar_word(p+8, 116);
    focom_hangar_word(p+12, 116);
    memcpy(p+16, src[12] + 8, 12);
    p += 44;
    focom_hangar_word(table + 16*4, (uint32_t)(p-table)/4);
    memcpy(p, src[12], 40);
    memcpy(p+8, src[16]+16, 12);
    p[20] = 5; /* assign 1.0 */
    p += 40;
    for (unsigned i = 17; i <= 19; ++i) {
        focom_hangar_word(table + i*4, (uint32_t)(p-table)/4);
        unsigned size = i == 19 ? 16 : 20;
        memset(p, 0, size);
        p[1] = 0x20;
        p[2] = (unsigned char)(0x40 + size/4);
        p[4] = 129;
        p += size;
    }
    const size_t switch_bytes = (size_t)(src[116] - src[20]);
    const uint32_t shift = old[20] - (uint32_t)(p-table)/4;
    memcpy(p, src[20], switch_bytes);
    for (unsigned i = 20; i <= 116; ++i)
        focom_hangar_word(table + i*4, old[i] - shift);
    p += switch_bytes;
    memcpy(p, src[123], 12);
    p[1] = 0x10;
    focom_hangar_word(p+8, 15);
    memcpy(p+12, src[15], 12);
    focom_hangar_word(table + 117*4, (uint32_t)(p-table)/4 + 3);
    focom_hangar_word(table + 118*4, (uint32_t)(p-table)/4 + 6);

    /* Report insufficient points once if none was affordable AND the
     * selection was nonempty. The game also sends empty target orders. */
    p += 24;
    memcpy(p, src[16], 44);
    focom_hangar_word(p+8, 125);
    focom_hangar_word(p+12, 125);
    memcpy(p+32, src[12] + 24, 12);
    focom_hangar_word(p+36, 0);
    p += 44;
    focom_hangar_word(table + 119*4, (uint32_t)(p-table)/4);
    focom_hangar_word(p, 0x00491000u);
    focom_hangar_word(p+4, 136); /* AND */
    memcpy(p+8, src[5]+24, 12); /* numSelectedUnits */
    memcpy(p+20, src[9]+28, 4); /* integer != */
    memcpy(p+24, src[3]+28, 12); /* zero */
    p += 36;
    for (unsigned i = 118; i <= 124; ++i)
        focom_hangar_word(table + (i+2)*4, old[i]);
    /* The original faction-specific message tree starts two lines later. */
    focom_hangar_word(p+8, 122);
    focom_hangar_word(p+12, 124);
    focom_hangar_word(table + old[120]*4 + 8, 124);
    focom_hangar_word(table + old[122]*4 + 8, 120);
    focom_hangar_word(table + old[123]*4 + 8, 118);
    return 1;
}
