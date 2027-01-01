#pragma once
#include "wide_input.h"

enum {
    HUD_ROWS = 4, HUD_COLUMNS = 15, HUD_SLOTS = HUD_ROWS * HUD_COLUMNS,
    HUD_LEGACY = 14, HUD_WORDS = 314, HUD_SELECTED = HUD_SLOTS + 1,
    HUD_UNIT_OFFSET = 7939171, HUD_UNIT_BYTES = 19128,
    HUD_BASE_OFFSET = 8474663, HUD_BASE_BYTES = 14745,
    HUD_SET_OFFSET = 7986533, HUD_SET_BYTES = 4094
};

enum {
    HUD_SET_NODE = 0x20025, HUD_SET_PREFIX = 12,
    HUD_SET_OLD = HUD_LEGACY + 1,
    HUD_SET_OLD_WORDS = HUD_SET_PREFIX + HUD_SET_OLD,
    HUD_SET_WORDS = HUD_SET_PREFIX + HUD_SELECTED
};

/* The two axes in the 1.1 image each have 16 floats. The first 15
 * positions span three rows. Slot 15 already starts the next block.
 * Repeat that layout behind the group, using the player's own table. */
static inline float focom_formation_axis(const float *axis, uint32_t offset, int depth) {
    uint32_t slot = offset / sizeof(float);
    if (slot < 16) return axis[slot];
    if (slot >= HUD_SELECTED) return axis[0];
    return axis[slot % 15] + (depth ? (float)(slot / 15) * (axis[15] - axis[0]) : 0.0f);
}

/* The terrain lookup indexes 192 rows of 192 cells, ten world units
 * each. A formation can extend beyond the edge even for a valid order.
 * Bring only outlying coordinates back to the nearest cell centre. */
static inline float focom_formation_bound(float position, float origin) {
    float relative = position - origin;
    if (relative < 0.0f) return origin + 5.0f;
    if (relative >= 1920.0f) return origin + 1915.0f;
    return position;
}

/* Selection Set ends with set[] and has no fields after it. GamePP
 * serializes the whole instance, but restores the array bound from the
 * original declaration (15). Repair that bound before cleanse runs.
 * Keep maxSize (v[8]) intact for recall with the classic HUD. */
static inline int hud_set_layout(uint32_t *v, uint32_t words) {
    if (v[8] != HUD_SET_OLD || v[5] > 9 || v[4] > words - HUD_SET_PREFIX)
        return 0;
    if (words == HUD_SET_WORDS && (v[11] == HUD_SET_OLD || v[11] == HUD_SELECTED))
        v[11] = HUD_SELECTED;
    return words == HUD_SET_OLD_WORDS && v[11] == HUD_SET_OLD && v[4] == HUD_SET_OLD;
}

static inline void hud_expand_set(uint32_t *larger, const uint32_t *v) {
    memcpy(larger, v, HUD_SET_OLD_WORDS * 4);
    memset(larger + HUD_SET_OLD_WORDS, 0, (HUD_SELECTED - HUD_SET_OLD) * 4);
    larger[11] = HUD_SELECTED;
}

/* Find Set must advance its source index independently of the number
 * copied. This also bounds a large selection restored with the HUD off. */
static inline void hud_numbered_group(unsigned char *script, int expanded) {
    unsigned char *table = script + 2352;
    /* The caller verified the complete Selection Set member. Reuse its
     * Assign/Clear loops and the original Find Set predicate before any
     * edits. GamePP words in the archive may be unaligned. */
    uint32_t loop[31], finish[19] = {0};
    memcpy(loop, script + 3027, 6 * 4);
    memcpy(loop + 6, script + 3455, 4);
    loop[7] = expanded ? HUD_SELECTED : HUD_SET_OLD;
    loop[8] = UINT32_MAX;
    memcpy(loop + 9, script + 3315, 14 * 4);
    memcpy(loop + 23, script + 3067, 4 * 4);
    memcpy(loop + 27, table + 66*4, 4 * 4);
    memcpy(finish, table + 97*4, 3 * 4);
    memcpy(finish + 3, script + 1990, 2 * 4);
    finish[5] = 2;
    memcpy(finish + 6, table + 50*4, 4);
    finish[7] = 129;
    /* Only these three line offsets change. */
    uint32_t next = 60;
    memcpy(table + 3*4, &next, 4);
    next = 73;
    memcpy(table + 4*4, &next, 4);
    next = 103;
    memcpy(table + 9*4, &next, 4);
    /* Assign Set tests each entry for null. Clear Set zeroes used slots.
     * Bound both passes by maxSize instead of count with the option off,
     * so recalling an expanded save never selects invisible members. */
    if (!expanded) {
        memcpy(script + 3027 + 6*4, table + 78*4, 3 * 4);
        memcpy(script + 3279 + 6*4, table + 78*4, 3 * 4);
    }
    memcpy(table+50*4, loop, sizeof loop);
    memcpy(table+97*4, finish, sizeof finish);
}

/* Change Unit Selection and Trim Dead Vehicles share the original
 * limit of 15, which includes the focused unit. Replace the operand
 * without changing the declared array length in the save format. */
static inline void hud_limit(unsigned char *dest, uint32_t start, uint32_t size) {
    const unsigned offsets[] = {144634, 67825};
    for (unsigned i = 0; i < 2; ++i) {
        unsigned pos = FOCOM_CAMERA_OFFSET + offsets[i];
        focom_edge_operand(dest, start, size, pos, 0x02083020);
        focom_edge_operand(dest, start, size, pos + 4, HUD_SELECTED);
        focom_edge_operand(dest, start, size, pos + 8, -1);
    }
}

/* A saved selection can outlive the launcher setting. For a list longer
 * than the 15 serialized references, ask Build Selected List to recover
 * the rest from the saved unit flags. This also lets Clear Selected List
 * deselect the hidden units when switching back to the original panel.
 * Reuse three disabled lines of Interface.Load Refresh (9..11). */
enum { HUD_REFRESH_WORDS = 42 };
static inline void hud_prepare_refresh(uint32_t *refresh, const unsigned char *camera) {
    /* Take the branch, selection operand and call from the verified
     * camera member before its scratch buffer is used for other scripts. */
    memset(refresh, 0, HUD_REFRESH_WORDS * 4);
    memcpy(refresh, camera + 68551, 3 * 4);
    refresh[3] = 11;
    memcpy(refresh + 4, camera + 106006, 5 * 4);
    refresh[9] = HUD_SET_OLD;
    memcpy(refresh + 10, camera + 60420, 2 * 4);
    memcpy(refresh + 12, camera + 53589, 3 * 4);
    refresh[15] = 0x5b0000; /* End If and unused words */
    memcpy(refresh + 16, camera + 60069, 2 * 4);
}

static inline void hud_restore(unsigned char *dest, uint32_t start, uint32_t size,
                               const uint32_t *refresh) {
    const unsigned table = FOCOM_CAMERA_OFFSET + 131161;
    focom_edge_operand(dest, start, size, table + 10*4, 187);
    focom_edge_operand(dest, start, size, table + 11*4, 191);
    for (unsigned i = 0; i < HUD_REFRESH_WORDS; ++i)
        focom_edge_operand(dest, start, size, table + (176+i)*4, refresh[i]);
}

/* Unit Group Icon in fcv1p1.rpk. All positions are in the original
 * 3200 by 2400 interface. Only the group panel owns these operands. */
static inline int hud_script(unsigned char *unit, const unsigned char *base) {
    if (focom_script_hash(unit, HUD_UNIT_BYTES) != 0x0da4ef13u ||
        focom_script_hash(base, HUD_BASE_BYTES) != 0x271367d9u) return 0;
    static const struct { unsigned offset, value; } edits[] = {
        {8257, HUD_SLOTS - 1}, {11068, HUD_SLOTS}, /* Draw Icons, Icon Pressed */
        {9942, 9}, {10030, 6}, {10042, 12}, {10094, 16}, {10146, 5}, /* rank */
        {12463, 0x42c80000}, {12631, 6}, {12643, 18}, {12695, 9}, /* shield */
        {13179, 0x42c80000}, {13395, 6}, {13407, 4}, {13459, 9} /* health */
    };
    for (unsigned i = 0; i < sizeof edits / sizeof edits[0]; i++)
        memcpy(unit + edits[i].offset, &edits[i].value, 4);
    return 1;
}

typedef struct {
    uint32_t extra[HUD_SELECTED - (HUD_LEGACY + 1)];
    uint32_t icon[HUD_SLOTS], material[HUD_SLOTS], units[HUD_SLOTS];
    uint32_t overlay[5][HUD_SLOTS], rect[HUD_SLOTS][4];
} HudGroup;

static inline void hud_rectangle(uint32_t *r, unsigned i) {
    r[0] = 1404 + (i % HUD_COLUMNS)*117;
    r[1] = 1770 + (i / HUD_COLUMNS)*136;
    r[2] = r[0] + 110;
    r[3] = r[1] + 110;
}

/* High words are declaration indices in Unit Group Icon and its parent
 * Drawable Group Icons. Other subclasses (e.g. reinforcements) share the
 * parent's nodes but have a different number of words and array layout. */
enum {
    HUD_SELECTION = 0x910025, HUD_RECT = 0x1a0026, HUD_UNIT = 0x400025,
    HUD_ICON = 0x520025, HUD_BASE_ICON = 0x550025,
    HUD_MATERIAL = 0x490025, HUD_BASE_MATERIAL = 0x590025,
    HUD_RANK1 = 0x4b0025, HUD_RANK2 = 0x4c0025, HUD_RANK3 = 0x4d0025,
    HUD_HEALTH = 0x4e0025, HUD_SHIELD = 0x4f0025
};

static inline int hud_node(uint32_t node) {
    switch (node) {
        case HUD_SELECTION: case HUD_RECT: case HUD_UNIT:
        case HUD_ICON: case HUD_BASE_ICON: case HUD_MATERIAL: case HUD_BASE_MATERIAL:
        case HUD_RANK1: case HUD_RANK2: case HUD_RANK3: case HUD_HEALTH: case HUD_SHIELD:
            return 1;
        default: return 0;
    }
}

static inline int hud_matches(uint32_t node, const uint32_t *v, unsigned i) {
    if (node == HUD_SELECTION)
        return v[108] == 15 && v[739] == 15 && i >= 15 && i < HUD_SELECTED;
    return i < HUD_SLOTS && (v[34] == HUD_LEGACY || v[34] == HUD_SLOTS) &&
           v[88] == HUD_LEGACY && v[108] == HUD_LEGACY && v[123] == HUD_LEGACY &&
           v[224] == HUD_LEGACY && v[299] == HUD_LEGACY;
}

static inline uint32_t *hud_element(HudGroup *h, uint32_t *v, uint32_t node,
                                    unsigned i, unsigned field) {
    switch (node) {
        case HUD_SELECTION: return &h->extra[i - 15];
        case HUD_RECT:
            if (field > 2 && (field < 5 || field > 8)) return NULL;
            hud_rectangle(h->rect[i], i);
            return h->rect[i] + (field > 2 ? field - 5 : 0);
        case HUD_BASE_ICON:
            /* Load Refresh creates icon groups first, then five overlay
             * groups per icon. Restore numIcons after the last group so
             * a subsequent load with the option off still sees 14. */
            if (i == 0 && v[34] == HUD_LEGACY) {
                v[34] = HUD_SLOTS;
                memset(h->units, 0, sizeof h->units);
                v[189] = 0; /* countIcons */
                v[192] = UINT32_MAX; /* invalidate cached selection */
            }
            return &h->icon[i];
        case HUD_ICON: return &h->icon[i];
        case HUD_BASE_MATERIAL: case HUD_MATERIAL: return &h->material[i];
        case HUD_UNIT: return &h->units[i];
        case HUD_SHIELD:
            if (i == HUD_SLOTS - 1) v[34] = HUD_LEGACY;
            return &h->overlay[4][i];
        default: return &h->overlay[(node - HUD_RANK1) >> 16][i];
    }
}
