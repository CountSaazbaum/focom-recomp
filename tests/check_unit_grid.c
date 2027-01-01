/* clang -std=c11 -Isrc/guest_runtime tests/check_unit_grid.c -o local/reports/test-grid.exe */
#define _CRT_SECURE_NO_WARNINGS
#include <assert.h>
#include <stdio.h>
#include "unit_grid.h"

static uint32_t word(const unsigned char *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

static void scripts(const char *archive, const char *main_archive) {
    FILE *f = fopen(archive, "rb");
    unsigned char unit[HUD_UNIT_BYTES], base[HUD_BASE_BYTES], keys[HUD_SET_BYTES];
    assert(f && !fseek(f, HUD_UNIT_OFFSET, SEEK_SET));
    assert(fread(unit, 1, sizeof unit, f) == sizeof unit);
    assert(!fseek(f, HUD_BASE_OFFSET, SEEK_SET));
    assert(fread(base, 1, sizeof base, f) == sizeof base);
    assert(!fseek(f, HUD_SET_OFFSET, SEEK_SET));
    assert(fread(keys, 1, sizeof keys, f) == sizeof keys);
    fclose(f);
    base[8] ^= 1;
    assert(!hud_script(unit, base) && word(unit + 8257) == 13);
    base[8] ^= 1;
    assert(hud_script(unit, base) && !hud_script(unit, base));
    assert(word(unit+8257) == 59 && word(unit+11068) == 60);
    assert(word(unit+12463) == word(unit+13179) && word(unit+13179) == 0x42c80000);
    assert(focom_script_hash(keys, sizeof keys) == 0x813e3d23u);
    unsigned char *table = keys+2352;
    unsigned char original[HUD_SET_BYTES];
    memcpy(original, keys, sizeof keys);
    for (int expanded = 1; expanded >= 0; --expanded) {
        memcpy(keys, original, sizeof keys);
        hud_numbered_group(keys, expanded);
        assert(focom_script_hash(keys, sizeof keys) == (expanded ? 0x14a54fa6u : 0x31212bbcu));
        for (unsigned i = 0; i < 2; ++i) {
            unsigned char *pass = keys + (i ? 3279 : 3027);
            assert(word(pass+4) == 170);
            assert(word(pass+24) == (expanded ? 0x31022 : 0x1022));
            assert(word(pass+32) == (expanded ? 4 : 8));
        }
        assert(word(table+56*4) == 0x2083020);
        assert(word(table+57*4) == (expanded ? 61 : 15));
        assert(word(table+58*4) == UINT32_MAX);
        assert(word(table+83*4) == HUD_SET_NODE && word(table+84*4) == 3 &&
               word(table+85*4) == 4);
    }
    unsigned pos = word(table-12);
    for (unsigned j = 0; j < word(table-16); ++j) {
        assert(pos == word(table + j*4));
        pos += table[4*pos+2] & 63;
    }
    assert(pos == word(table-8));
    unsigned char bytes[12] = {0};
    for (unsigned i = 0; i < 12; ++i)
        hud_limit(bytes+i, FOCOM_CAMERA_OFFSET+144634+i, 1);
    assert(word(bytes) == 0x02083020 && word(bytes+4) == 61 && word(bytes+8) == UINT32_MAX);
    unsigned char refresh[218*4] = {0};
    unsigned char camera[FOCOM_CAMERA_BYTES];
    uint32_t lines[HUD_REFRESH_WORDS];
    f = fopen(main_archive, "rb");
    assert(f && !fseek(f, FOCOM_CAMERA_OFFSET, SEEK_SET));
    assert(fread(camera, 1, sizeof camera, f) == sizeof camera);
    fclose(f);
    assert(focom_camera_script(camera));
    hud_prepare_refresh(lines, camera);
    for (unsigned i = 0; i < sizeof refresh; ++i)
        hud_restore(refresh+i, FOCOM_CAMERA_OFFSET+131161+i, 1, lines);
    assert(focom_script_hash(refresh, sizeof refresh) == 0xc4bddc8cu);
    pos = 176;
    for (unsigned j = 9; j <= 11; ++j) {
        if (j != 9) assert(word(refresh + 4*j) == pos);
        pos += refresh[4*pos+2] & 63;
    }
    assert(pos == 218 && word(refresh+4*190) == 173);
}

static void numbered_groups(void) {
    uint32_t sets[10][HUD_SET_WORDS];
    for (unsigned digit = 0; digit < 10; ++digit) {
        uint32_t old[HUD_SET_OLD_WORDS] = {0};
        old[5] = digit;
        old[8] = old[11] = 15;
        for (unsigned i = 0; i < 15; ++i) {
            assert(!hud_set_layout(old, HUD_SET_OLD_WORDS));
            old[HUD_SET_PREFIX + i] = 1000 + digit * 100 + i;
            old[4]++;
        }
        assert(hud_set_layout(old, HUD_SET_OLD_WORDS));
        uint32_t *v = sets[digit];
        memset(v, 0xff, sizeof sets[digit]);
        hud_expand_set(v, old);
        assert(v[11] == 61 && v[8] == 15 && v[4] == 15 && v[5] == digit);
        for (unsigned i = 15; i < 61; ++i) {
            assert(v[HUD_SET_PREFIX + i] == 0);
            v[HUD_SET_PREFIX + i] = 1000 + digit * 100 + i;
            v[4]++;
        }
        v[11] = 15; /* GamePP redeclares set[] when loading a saved group */
        assert(!hud_set_layout(v, HUD_SET_WORDS));
        assert(v[11] == 61 && v[4] == 61);
    }
    for (unsigned digit = 0; digit < 10; ++digit)
        for (unsigned i = 0; i < 61; ++i)
            assert(sets[digit][HUD_SET_PREFIX + i] == 1000 + digit * 100 + i);
    sets[0][11] = 15;
    sets[0][4] = 62;
    assert(!hud_set_layout(sets[0], HUD_SET_WORDS) && sets[0][11] == 15);
}

static void formation(void) {
    float x[16], z[16];
    for (unsigned i = 0; i < 16; ++i) {
        x[i] = (float)(i % 5);
        z[i] = -(float)(i / 5);
    }
    for (unsigned i = 0; i < HUD_SELECTED; ++i) {
        assert(focom_formation_axis(x, i * 4, 0) == (float)(i % 5));
        assert(focom_formation_axis(z, i * 4, 1) == -(float)(i / 5));
    }
    assert(focom_formation_axis(z, HUD_SELECTED * 4, 1) == z[0]);
    assert(focom_formation_axis(x, UINT32_MAX, 0) == x[0]);
    assert(focom_formation_bound(-961, -960) == -955);
    assert(focom_formation_bound(-960, -960) == -960);
    assert(focom_formation_bound(959, -960) == 959);
    assert(focom_formation_bound(960, -960) == 955);
}

int main(int argc, char **argv) {
    assert(argc == 3);
    scripts(argv[1], argv[2]);
    numbered_groups();
    formation();
    HudGroup h = {0};
    uint32_t v[HUD_WORDS] = {0}, selection[807] = {0};
    selection[108] = selection[739] = 15;
    assert(!hud_matches(HUD_SELECTION, selection, 14));
    assert(!hud_matches(HUD_SELECTION, selection, 61));
    assert(!hud_matches(HUD_ICON, v, 0));
    v[34] = v[88] = v[108] = v[123] = v[224] = v[299] = 14;
    assert(!hud_matches(HUD_ICON, v, 60));
    for (unsigned i = 0; i < 60; ++i) {
        assert(hud_matches(HUD_ICON, v, i));
        *hud_element(&h,v,HUD_BASE_ICON,i,0) = i;
        *hud_element(&h,v,HUD_BASE_MATERIAL,i,0) = 100+i;
        *hud_element(&h,v,HUD_UNIT,i,0) = 200+i;
        for (unsigned j = 0; j < 5; ++j)
            *hud_element(&h,v,HUD_RANK1+(j<<16),i,0) = 300+5*i+j;
        if (i >= 14) {
            assert(hud_matches(HUD_SELECTION, selection, i+1));
            *hud_element(&h,selection,HUD_SELECTION,i+1,0) = 500+i;
        }
    }
    assert(v[34] == 14);
    for (unsigned i = 0; i < 60; ++i) {
        uint32_t *r = hud_element(&h,v,HUD_RECT,i,0);
        assert(r[2]-r[0] == 110 && r[3]-r[1] == 110);
        assert(r[0] >= 1390 && r[2] <= 3160 && r[1] >= 1760 && r[3]+18 < 2330);
        assert(*hud_element(&h,v,HUD_RECT,i,5) == r[0]);
        assert(*hud_element(&h,v,HUD_RECT,i,6) == r[1]);
        if (i%15) assert(h.rect[i-1][2] < r[0]);
        if (i>=15) assert(h.rect[i-15][3]+18 < r[1]);
        assert(*hud_element(&h,v,HUD_ICON,i,0) == i);
        assert(*hud_element(&h,v,HUD_MATERIAL,i,0) == 100+i);
        assert(h.units[i] == 200+i);
        if (i >= 14) assert(h.extra[i-14] == 500+i);
        for (unsigned j = 0; j < 5; ++j) assert(h.overlay[j][i] == 300+5*i+j);
    }
    puts("4x15 unit HUD and numbered groups passed");
}
