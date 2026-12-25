#pragma once
#include "unit_grid.h"

/* GamePPGlobalSysStructureArrayTypeDef, alongside GAMEPP_ARRAY_ACCESS.
 * Install both before the dispatch cache is populated, but only use them
 * after all four 1.1 scripts have passed verification. */
#define GAMEPP_RECT_ACCESS 0x0065ACC0u
extern int focom_unit_grid;
extern int focom_selection_restore;
extern void crt_release(uint32_t p);

/* Find Set appends via set[count]. The set array is the final field of
 * the guest object. Grow just that instance when writing unit 16 so the
 * normal save/load, cleanse and clear loops see its full list. */
static void hud_prepare_set(uint32_t owner, uint32_t vars, uint32_t words, uint32_t op) {
    if (words == HUD_SET_OLD_WORDS) {
        if (!focom_unit_grid || MEM32(op + 4) != 3 || MEM32(op + 8) != 4) return;
    } else if (words != HUD_SET_WORDS) return;
    if (!vx_mapped(vars, words * 4, crt_heap_top()) ||
        (words == HUD_SET_WORDS && MEM32(vars + 44) == HUD_SELECTED)) return;
    uint32_t *v = (uint32_t*)ADDR(vars);
    if (!hud_set_layout(v, words)) return;
    uint32_t addr = crt_alloc(4 * HUD_SET_WORDS);
    if (!addr) return;
    hud_expand_set((uint32_t*)ADDR(addr), v);
    MEM32(owner + 24) = addr;
    MEM32(owner + 40) = HUD_SET_WORDS;
    fprintf(stderr, "[hud] group %u capacity %u\n", v[5], HUD_SELECTED);
    crt_release(vars);
}

static int hud_access(void) {
    uint32_t op = MEM32(g_esp + 12), ctx = MEM32(g_esp + 16);
    if (!T_OK(op) || !T_OK(ctx)) return 0;
    uint32_t node = MEM32(op);
    if (node != HUD_SET_NODE && node != HUD_SELECTION &&
        (!focom_unit_grid || !hud_node(node))) return 0;

    uint32_t owner = MEM32(ctx + 20);
    if (!T_OK(owner) || MEM32(owner) != 0x007C5E00u) return 0;
    uint32_t words = MEM32(owner + 40), vars = MEM32(owner + 24);
    if (node == HUD_SET_NODE) {
        hud_prepare_set(owner, vars, words, op);
        return 0;
    }
    if (words != (node == HUD_SELECTION ? 807 : HUD_WORDS) ||
        !vx_readable(vars, 4*words, crt_heap_top())) return 0;
    uint32_t *v = (uint32_t*)ADDR(vars);
    uint32_t sub = MEM32(op + 4), idx = MEM32(op + 8);
    if (!(sub & 0x8000) && idx >= words) return 0;
    uint32_t i = sub & 0x8000 ? (sub & 0xfff) : v[idx];
    if (!hud_matches(node, v, i)) return 0;

    /* Only the active interface owns this workspace. The game expects
     * pointers into guest memory and serializes its original arrays. */
    static uint32_t storage;
    if (!storage) {
        storage = crt_alloc(sizeof(HudGroup));
        if (!storage) return 0;
        memset((void*)ADDR(storage), 0, sizeof(HudGroup));
    }
    HudGroup *h = (HudGroup*)ADDR(storage);
    uint32_t *p = hud_element(h, v, node, i, sub >> 16);
    if (!p) return 0;
    uint32_t size = MEM32(g_esp + 28);
    if (size) MEM32(size) = node == HUD_SELECTION ? HUD_SELECTED - i :
                            (node == HUD_RECT && sub >> 16) ? 1 : HUD_SLOTS - i;
    RET(storage + (uint32_t)((unsigned char*)p - (unsigned char*)h));
    STDRET(7);
    return 1;
}

static void hud_rect_access(void) {
    if (!focom_unit_grid || !hud_access()) recomp_lookup(GAMEPP_RECT_ACCESS)();
}

static void hud_array_access(void) {
    if (focom_selection_restore && hud_access()) return;
    if (g_unlimited_cp) focom_command_points();
    else recomp_lookup(GAMEPP_ARRAY_ACCESS)();
}
