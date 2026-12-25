/* Offscreen Windows smoke test for the native movie reader. Set FOCOM_MOVIE_PYTHON
 * and FOCOM_MOVIE_BRIDGE to the extracted package's interpreter and helper.
 * Supply a private ZNM path and optionally a one-time presentation delay in ms. */
#include <movie_windows.c>

static unsigned count, colored, delay;
static ULONGLONG first;
void *host_surface(void) { return &count; }
void *win_main_hwnd(void) { return NULL; }
int mach_depth(void) { return 0; }
void mach_yield(uint32_t ms) { Sleep(ms); }
int host_replay_key_down(unsigned key) { (void)key; return 0; }
void host_check_display_change(void) {}
void host_capture_movie_frame(const char *path) { (void)path; }
IDirectSound8 *native_sound_device(void) { return NULL; }
int host_present_movie(const void *frame, int width, int height) {
    if (width != 640 || height <= 0 || height > 480) return 0;
    if (!count) first = GetTickCount64();
    const uint32_t *pixels = frame;
    for (int i = 0; i < width * height; i += 29)
        if (pixels[i] & 0x00ffffff) { colored++; break; }
    if (++count == 5 && delay) Sleep(delay);
    return 1;
}
int main(int argc, char **argv) {
    if (argc < 2) return 2;
    delay = argc > 2 ? (unsigned)atoi(argv[2]) : 0;
    int result = movie_play_windows(argv[1], 82);
    printf("Presented=%u nonblack=%u duration=%llu ms\n", count, colored,
           (unsigned long long)(GetTickCount64() - first));
    return result != 1 || !colored || count < 10;
}
