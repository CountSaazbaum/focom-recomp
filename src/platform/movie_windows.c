#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <mmsystem.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "host_output.h"
#include "movie_audio.h"
#include "movie_framing.h"

enum { MOVIE_WIDTH = 640, MOVIE_HEIGHT = 480, MOVIE_FPS = 15, MOVIE_RATE = 22050 };

void* host_surface(void);
int host_width(void);
int host_height(void);
int host_present_movie(const void* pixels, int width, int height);
void* win_main_hwnd(void);
int mach_depth(void);
void mach_yield(uint32_t sleep_ms);
int host_replay_key_down(unsigned vk);

static void movie_wait(void) {
    if (mach_depth() == 1) mach_yield(1);
    else Sleep(1);
}

static int skip_requested(MovieAudio *sound) {
    static int escape_was_down;
    HWND window = (HWND)win_main_hwnd();
    movie_audio_focus(sound, window);
    int down = host_replay_key_down(VK_ESCAPE) ||
               (window && window == GetForegroundWindow() && (GetAsyncKeyState(VK_ESCAPE) & 0x8000));
    int pressed = down && !escape_was_down;
    escape_was_down = down;
    return pressed;
}

/* Read exact binary data without blocking the game thread inside ReadFile.
 * Mark intentional cancellation separately from read errors and clean EOF. */
static int movie_read(HANDLE pipe, void* data, DWORD size, int* cancelled, MovieAudio *sound) {
    DWORD offset = 0;
    /* The helper first decompresses the movie and prepares the PCM track.
       Give slow storage more time for the header, but keep Escape responsive. */
    ULONGLONG deadline = GetTickCount64() + (size == sizeof(uint32_t) ? 120000 : 30000);
    while (offset < size) {
        DWORD available, read;
        if (skip_requested(sound)) { *cancelled = 1; return -1; }
        if (GetTickCount64() >= deadline) {
            fprintf(stderr, "[smush] Decoder timeout at %lu/%lu bytes\n", offset, size);
            return -1;
        }
        if (!PeekNamedPipe(pipe, NULL, 0, NULL, &available, NULL))
            return !offset && GetLastError() == ERROR_BROKEN_PIPE ? 0 : -1;
        if (!available) { movie_wait(); continue; }
        DWORD request = size - offset;
        if (!ReadFile(pipe, (uint8_t*)data + offset, available < request ? available : request,
                      &read, NULL) || !read) return -1;
        offset += read;
        deadline = GetTickCount64() + 30000;
    }
    return 1;
}

int movie_play_windows(const char* source, unsigned volume) {
    const char* helper = getenv("FOCOM_MOVIE_BRIDGE");
    if (!helper || !*helper || !source) return 0;
    const char* python = getenv("FOCOM_MOVIE_PYTHON");
    const char* filter = getenv("FOCOM_MOVIE_FILTER");
    const char* capture = getenv("FOCOM_MOVIE_CAPTURE");
    const char* leaf = source + strcspn(source, "\\/");
    const char* name = source;
    while (*leaf) {
        name = ++leaf;
        leaf += strcspn(leaf, "\\/");
    }
    const char* skip = getenv("FOCOM_SKIP_INTRO");
    static int intro_finished;
    if (!intro_finished && skip && !strcmp(skip, "1")) {
        int last = !_stricmp(name, "cutscene01a.znm");
        if (last || !_stricmp(name, "open_tm.znm") || !_stricmp(name, "ronin.znm") ||
            !_stricmp(name, "faraway.znm")) {
            intro_finished = last;
            fprintf(stderr, "[smush] Intro skipped: %s\n", name);
            return 0;
        }
        intro_finished = 1;
    }
    if (filter && *filter && _stricmp(filter, name)) return 0;
    if (!host_surface() ||
        !python || !*python || strpbrk(python, "\"\r\n") ||
        strpbrk(helper, "\"\r\n") || strpbrk(source, "\"\r\n")) return -1;

    HANDLE pipe = NULL, writer = NULL, null_io = INVALID_HANDLE_VALUE, job = NULL;
    PROCESS_INFORMATION process = {0};
    SECURITY_ATTRIBUTES inheritable = {sizeof inheritable, NULL, TRUE};
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {0};
    STARTUPINFOA startup = {0};
    char temp[MAX_PATH], audio[MAX_PATH] = "", video[MAX_PATH] = "";
    char command[MAX_PATH * 6];
    uint32_t samples = 0, frames = 0, skipped = 0, late = 0;
    ULONGLONG opened = GetTickCount64(), worst_lag = 0;
    MovieAudio sound = {0};
    int cancelled = 0, result = -1;
    ULONGLONG start = 0;
    const DWORD frame_size = MOVIE_WIDTH * MOVIE_HEIGHT * 4;
    const int margin = focom_movie_margin(name, getenv("FOCOM_WIDE_MOVIES"));
    const int picture_height = MOVIE_HEIGHT - 2 * margin;
    fprintf(stderr, "[smush] Framing %s source=%dx%d margin=%d picture=%dx%d\n",
            name, MOVIE_WIDTH, MOVIE_HEIGHT, margin, MOVIE_WIDTH, picture_height);
    uint8_t* frame = malloc(frame_size);

    DWORD temp_length = GetTempPathA(MAX_PATH, temp);
    if (!frame || !temp_length || temp_length >= MAX_PATH ||
        !GetTempFileNameA(temp, "fca", 0, audio) || !GetTempFileNameA(temp, "fcv", 0, video))
        goto cleanup;
    /* A BGRA frame is 1,228,800 bytes. Buffer complete frames instead of
       waking the producer and polling the default small pipe repeatedly. */
    if ((!CreatePipe(&pipe, &writer, &inheritable, 3 * frame_size) &&
         !CreatePipe(&pipe, &writer, &inheritable, 65536)) ||
        !SetHandleInformation(pipe, HANDLE_FLAG_INHERIT, 0)) goto cleanup;
    null_io = CreateFileA("NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                          &inheritable, OPEN_EXISTING, 0, NULL);
    if (null_io == INVALID_HANDLE_VALUE) goto cleanup;
    job = CreateJobObjectW(NULL, NULL);
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!job || !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits,
                                         sizeof limits)) goto cleanup;
    int length = snprintf(command, sizeof command, "\"%s\" -B \"%s\" \"%s\" \"%s\" \"%s\" %u --pcm",
                          python, helper, source, video, audio, volume);
    if (length < 0 || (size_t)length >= sizeof command) goto cleanup;
    startup.cb = sizeof startup;
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = null_io;
    startup.hStdOutput = writer;
    startup.hStdError = null_io;
    if (!CreateProcessA(python, command, NULL, NULL, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED,
                        NULL, NULL, &startup, &process)) goto cleanup;
    if (!AssignProcessToJobObject(job, process.hProcess)) {
        TerminateProcess(process.hProcess, 1);
        goto cleanup;
    }
    CloseHandle(writer);
    writer = NULL;
    if (ResumeThread(process.hThread) == (DWORD)-1 ||
        movie_read(pipe, &samples, sizeof samples, &cancelled, &sound) != 1) goto cleanup;

    for (;;) {
        int received = movie_read(pipe, frame, frame_size, &cancelled, &sound);
        if (received < 0) goto cleanup;
        if (!received) break;
        if (!frames) {
            if (samples && !movie_audio_start(&sound, (HWND)win_main_hwnd(), audio, samples, MOVIE_RATE))
                fprintf(stderr, "[smush] Continuing without audio\n");
            start = GetTickCount64();
        }
        ULONGLONG timestamp = start + (ULONGLONG)frames * 1000 / MOVIE_FPS;
        ULONGLONG now = GetTickCount64();
        if (now > timestamp) {
            ULONGLONG lag = now - timestamp;
            if (lag > worst_lag) worst_lag = lag;
            if (lag * MOVIE_FPS >= 1000) {
                DWORD queued = 0;
                late++;
                /* Never drop the first or last image, or wait on an empty
                   screen for an overloaded decoder to supply another one. */
                if (frames && PeekNamedPipe(pipe, NULL, 0, NULL, &queued, NULL) && queued >= frame_size) {
                    frames++;
                    skipped++;
                    continue;
                }
            }
        }
        while (GetTickCount64() < timestamp) {
            if (skip_requested(&sound)) { cancelled = 1; goto cleanup; }
            movie_wait();
        }
        host_check_display_change();
        /* Read full frames for timing and alignment. Both presenters fit
         * the same contiguous BGRA rows to the actual window. */
        if (!host_present_movie(frame + margin * MOVIE_WIDTH * 4, MOVIE_WIDTH, picture_height))
            goto cleanup;
        frames++;
        if (frames % 75 == 1) fprintf(stderr, "[smush] Progress frame=%u\n", frames);
        if (frames == 1) fprintf(stderr, "[smush] First movie frame presented after %llu ms\n",
                                 (unsigned long long)(GetTickCount64() - opened));
        if (frames == 30 && capture && *capture) host_capture_movie_frame(capture);
    }
    if (!frames || WaitForSingleObject(process.hProcess, 3000) != WAIT_OBJECT_0) goto cleanup;
    DWORD status = 1;
    if (!GetExitCodeProcess(process.hProcess, &status) || status) goto cleanup;
    ULONGLONG video_ms = (ULONGLONG)frames * 1000 / MOVIE_FPS;
    ULONGLONG audio_ms = (ULONGLONG)samples * 1000 / MOVIE_RATE;
    ULONGLONG end = start + (video_ms > audio_ms ? video_ms : audio_ms);
    while (GetTickCount64() < end) {
        if (skip_requested(&sound)) { cancelled = 1; goto cleanup; }
        movie_wait();
    }
    fprintf(stderr, "[smush] Presented %u video frames, %u PCM sample frames, volume %u/127\n",
            frames - skipped, samples, volume);
    result = 1;

cleanup:
    fprintf(stderr, "[smush] Timing frames=%u late=%u skipped=%u max-lag=%llu ms result=%d\n",
            frames, late, skipped, (unsigned long long)worst_lag, cancelled ? 2 : result);
    movie_audio_close(&sound);
    if (job) CloseHandle(job);
    if (process.hProcess) {
        WaitForSingleObject(process.hProcess, 3000);
        CloseHandle(process.hProcess);
    }
    if (process.hThread) CloseHandle(process.hThread);
    if (pipe) CloseHandle(pipe);
    if (writer) CloseHandle(writer);
    if (null_io != INVALID_HANDLE_VALUE) CloseHandle(null_io);
    if (*audio) DeleteFileA(audio);
    if (*video) DeleteFileA(video);
    free(frame);
    if (cancelled) {
        fprintf(stderr, "[smush] Cancelled after %u video frames\n", frames);
        return 2;
    }
    return result;
}
