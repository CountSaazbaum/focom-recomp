#pragma once
#include "wide_input.h"
#include <stdlib.h>

/* ConfigExitScreen and Briefings, fcv1p1.rpk. No on-disk changes. */
enum {
    FOCOM_PAUSE_OFFSET = 8489408, FOCOM_PAUSE_BYTES = 152941,
    FOCOM_BRIEF_OFFSET = 4239829, FOCOM_BRIEF_BYTES = 114278,
    FOCOM_NAME_TEST = FOCOM_BRIEF_OFFSET + 85469
};
_Static_assert(FOCOM_BRIEF_BYTES <= FOCOM_PAUSE_BYTES, "shared verification buffer");

static int focom_match_script(const unsigned char *script) {
    return focom_script_hash(script, FOCOM_BRIEF_BYTES) == 0x88921002u;
}

/* Briefings.MP Objective: the lobby can return a non-empty default CPU
 * name for every slot after a reload. Use the existing GameVars.LookupName
 * branch for the match name and colour, just as the score table does. */
static void focom_match_names(unsigned char *dest, uint32_t start, uint32_t length) {
    /* Replace only the empty-string predicate with a true GamePP literal.
     * Reads may split an operand across several buffers. */
    static const unsigned char predicate[] = {
        0x20,0x30,0x00,0x02, 0xff,0xff,0xff,0xff,
        0xff,0xff,0xff,0xff, 0x1f,0x01,0x00,0x02
    };
    for (unsigned i = 0; i < sizeof predicate; ++i) {
        uint32_t index = FOCOM_NAME_TEST + i - start;
        if (index < length) dest[index] = predicate[i];
    }
}

static uint32_t pause_word(const unsigned char *p) {
    uint32_t value;
    memcpy(&value, p, sizeof value);
    return value;
}

static void pause_write(unsigned char *p, uint32_t value) {
    memcpy(p, &value, sizeof value);
}

/* Both the mouse handler and the drawing code use "not multiplayer".
 * Reuse the game's "Or skirmish" from the restart test. GamePP branches
 * reference line numbers, while the line directory uses word offsets. */
static unsigned pause_line(unsigned index, const unsigned *guards, unsigned count) {
    unsigned result = index;
    for (unsigned i = 0; i < count; ++i) result += index > guards[i];
    return result;
}

static int pause_extend(unsigned char *out, const unsigned char *src,
                        const unsigned *guards, unsigned count,
                        const unsigned char *or_skirmish) {
    unsigned lines = pause_word(src - 16), first = pause_word(src - 12);
    unsigned end = pause_word(src - 8) + count * 7;
    pause_write(out - 16, lines + count);
    pause_write(out - 12, first + count);
    pause_write(out - 8, end);
    pause_write(out - 4, pause_word(src - 4));
    unsigned pos = first + count;
    for (unsigned i = 0; i < lines; ++i) {
        const unsigned char *line = src + 4 * pause_word(src + 4*i);
        unsigned size = line[2] & 63;
        unsigned n = pause_line(i, guards, count);
        pause_write(out + 4*n, pos);
        unsigned char *row = out + 4*pos;
        if (pos + size > end) return 0;
        memcpy(row, line, 4*size);
        unsigned op = pause_word(row + 4);
        if (op == 0x9c || op == 0x9d || op == 0x9f) { /* If, Else, End If */
            pause_write(row + 8, pause_line(pause_word(line + 8), guards, count));
            if (op == 0x9c)
                pause_write(row + 12, pause_line(pause_word(line + 12), guards, count));
        } else if (op == 0xb4 || op == 0xb5) { /* Switch and Case use 16-bit labels */
            for (unsigned j = 8; j < (op == 0xb4 ? 12u : 14u); j += 2) {
                uint16_t label;
                memcpy(&label, line + j, 2);
                label = (uint16_t)pause_line(label, guards, count);
                memcpy(row + j, &label, 2);
            }
        }
        pos += size;
        if (pause_line(i+1, guards, count) == n+2) {
            if (op != 0x9c || pos + 6 > end) return 0;
            pause_write(out + 4*(n+1), pos);
            memcpy(out + 4*pos, or_skirmish, 24);
            out[4*pos + 1] = line[1] + 16;
            pos += 6;
        }
    }
    pause_write(out + 4*(lines+count), pos);
    return pos == end;
}

static int focom_pause_script(unsigned char *script) {
    if (focom_script_hash(script, FOCOM_PAUSE_BYTES) != 0xd8a42100u) return 0;
    /* Five new six-word instructions and five directory entries fit in
     * the unused part of Restart's 100-word, 24-line directory. */
    const unsigned restart = 55790, mouse = 57018, draw = 79686;
    const unsigned mouse_guards[] = {3, 12}, draw_guards[] = {4, 11, 23};
    unsigned char *src = malloc(FOCOM_PAUSE_BYTES);
    if (!src) return 0;
    memcpy(src, script, FOCOM_PAUSE_BYTES);
    pause_write(script + restart - 12, 65);
    pause_write(script + restart - 8, 251);
    for (unsigned i = 0; i <= 24; ++i)
        pause_write(script + restart + 4*i, pause_word(src + restart + 4*i) - 35);
    memcpy(script + restart + 65*4, src + restart + 100*4, mouse - 16 - (restart + 100*4));
    memcpy(script + 58630 - 84, src + 58630, draw - 16 - 58630);
    int ok = pause_extend(script + mouse - 140, src + mouse, mouse_guards, 2, src + 48871)
          && pause_extend(script + draw - 84, src + draw, draw_guards, 3, src + 48871)
          && focom_script_hash(script, FOCOM_PAUSE_BYTES) == 0x122f8ab8u;
    if (!ok) memcpy(script, src, FOCOM_PAUSE_BYTES);
    free(src);
    return ok;
}
