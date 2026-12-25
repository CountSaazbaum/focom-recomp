#ifndef FOCOM_SPLASH_TITLE_H
#define FOCOM_SPLASH_TITLE_H

#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* Opening uses a 3200 x 2400 canvas with a five-unit shadow offset. */
static int focom_splash_title(const char *text, size_t length, uint32_t *box,
                              const char *version, char *out, size_t capacity) {
    static const char suffix[] = " v1.1";
    if (!version || !*version || length < sizeof suffix || length > 64 ||
        (box[1] != 2000 && box[1] != 2005) || box[0] != box[1] - 750 ||
        box[0] != box[2] || box[1] != box[3]) return 0;
    size_t prefix = length - (sizeof suffix - 1);
    if (memcmp(text + prefix, suffix, sizeof suffix - 1)) return 0;
    int n = snprintf(out, capacity, "%.*s Recomp %s", (int)prefix, text, version);
    if (n <= 0 || (size_t)n >= capacity) return 0;
    /* The English edition uses wider glyphs. Half the measured average
     * advance in script units keeps the center stable as digits are added. */
    uint32_t half = prefix == 7 && !memcmp(text, "Loading", 7) ? 34 : 29;
    if ((uint32_t)n > 1550 / half) return 0;
    box[0] = box[2] = 1600 - half * (uint32_t)n + (box[1] - 2000);
    return n;
}

#endif
