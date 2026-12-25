#pragma once
#include <string.h>

/* Symmetric black rows measured over the complete German and English
 * 640x480 movies. Keep even faint edge pixels. A fixed per-film aperture
 * prevents fades and dark scenes from changing the zoom. */
static int focom_movie_margin(const char *name, const char *enabled) {
    if (!enabled || strcmp(enabled, "1") || !name) return 0;
    if (!_stricmp(name, "cutscene01a.znm")) return 101;
    if (!_stricmp(name, "cutscene01b.znm")) return 103;
    if (_strnicmp(name, "cutscene", 8) ||
        name[8] < '0' || name[8] > '9' || name[9] < '0' || name[9] > '9' ||
        _stricmp(name + 10, ".znm")) return 0;
    int number = 10 * (name[8] - '0') + name[9] - '0';
    if (number < 2 || number > 14) return 0;
    if (number == 3) return 95;
    if (number == 10 || number == 14) return 104;
    return 103;
}
