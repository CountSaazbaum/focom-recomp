#ifndef FOCOM_WIDE_DISPLAY_H
#define FOCOM_WIDE_DISPLAY_H

#include <stdint.h>

/* The fourth enumerated DirectDraw slot supplies the requested native raster.
 * Keep the original three slots and the guest's Screen\Size setting intact. */
typedef struct {
    int width, height, fullscreen;
    float horizontal;
} FocomDisplayMode;
extern FocomDisplayMode focom_mode;

static inline int focom_canvas_width(int width, int height) {
    return width * 3 > height * 4 ? (height * 4 + 1) / 3 : width;
}

int focom_world_input(void);
void focom_present_world(int visible);

#ifdef FOCOM_DISPLAY_IMPLEMENTATION
FocomDisplayMode focom_mode;
static volatile LONG world_input;
int focom_world_input(void) {
    return InterlockedCompareExchange(&world_input, 0, 0) != 0;
}
void focom_present_world(int visible) {
    InterlockedExchange(&world_input, visible);
}

static int focom_select_resolution(const char *resolution) {
    static const char *const modes[] = {
        "640x480", "800x600", "1024x768", "1280x1024",
        "1280x720",
        "1360x768",
        "1366x768",
        "1600x900",
        "1920x1080",
        "2560x1440",
        "3200x1800",
        "3840x2160",
        "1680x720",
        "1720x720",
        "2520x1080",
        "2560x1080",
        "3360x1440",
        "3440x1440",
        "3840x1600",
        "5040x2160",
        "5120x2160",
        "2560x720",
        "3840x1080",
        "5120x1440",
        "7680x2160",
        "1280x800",
        "1440x900",
        "1680x1050",
        "1920x1200",
        "2304x1440",
        "2560x1600",
        "2880x1800",
        "3072x1920",
        "3840x2400",
        "1080x720",
        "1440x960",
        "1620x1080",
        "1800x1200",
        "1920x1280",
        "2160x1440",
        "2256x1504",
        "2400x1600",
        "2496x1664",
        "2736x1824",
        "2880x1920",
        "3000x2000",
        "3240x2160",
        "3840x2560"
    };
    for (unsigned i = 0; i < sizeof modes / sizeof modes[0]; ++i) {
        if (strcmp(resolution, modes[i])) continue;
        int w = atoi(modes[i]), h = atoi(strchr(modes[i], 'x') + 1);
        focom_mode.width = w;
        focom_mode.height = h;
        focom_mode.horizontal = (float)w / focom_canvas_width(w,h);
        fprintf(stderr, "[display] raster=%dx%d canvas=%dx%d horizontal=%.5f fullscreen=%d\n",
                w,h,focom_canvas_width(w,h),h,focom_mode.horizontal,focom_mode.fullscreen);
        return i > 3 ? 3 : (int)i;
    }
    return -1;
}
#endif
#endif
