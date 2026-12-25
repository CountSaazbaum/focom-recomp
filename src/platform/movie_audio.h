#pragma once

#include <dsound.h>

IDirectSound8* native_sound_device(void);

typedef struct {
    IDirectSoundBuffer *buffer;
    int audible;
} MovieAudio;

static void movie_audio_close(MovieAudio *audio) {
    if (!audio->buffer) return;
    IDirectSoundBuffer_Stop(audio->buffer);
    IDirectSoundBuffer_Release(audio->buffer);
    audio->buffer = NULL;
}

/* The movie may run on a worker thread, so GetFocus() would inspect
 * the wrong input queue. Keep playback advancing while muted. */
static void movie_audio_focus(MovieAudio *audio, HWND window) {
    if (!audio->buffer) return;
    int active = window && window == GetForegroundWindow() &&
                 IsWindowVisible(window) && !IsIconic(window);
    if (active == audio->audible) return;
    /* The decoder has already applied the game's volume to the PCM. */
    LONG gain = active ? DSBVOLUME_MAX : DSBVOLUME_MIN;
    HRESULT hr = IDirectSoundBuffer_SetVolume(audio->buffer, gain);
    if (FAILED(hr)) {
        fprintf(stderr, "[smush] Volume change failed: 0x%08lX\n", (unsigned long)hr);
        movie_audio_close(audio);
        return;
    }
    audio->audible = active;
    fprintf(stderr, "[smush] Movie audio %s\n", active ? "foreground" : "muted");
}

static int movie_audio_start(MovieAudio *audio, HWND window, const char *path,
                             uint32_t samples, DWORD rate) {
    if (!samples || samples > DSBSIZE_MAX / 4) return 0;
    IDirectSound8 *device = native_sound_device();
    if (!device) return 0;
    WAVEFORMATEX format = {WAVE_FORMAT_PCM, 2, rate, rate * 4, 4, 16, 0};
    DSBUFFERDESC desc = {0};
    desc.dwSize = sizeof desc;
    desc.dwFlags = DSBCAPS_LOCSOFTWARE | DSBCAPS_CTRLVOLUME;
    desc.dwBufferBytes = samples * 4;
    desc.lpwfxFormat = &format;
    FILE *source = fopen(path, "rb");
    if (!source) return 0;
    HRESULT hr = IDirectSound8_CreateSoundBuffer(device, &desc, &audio->buffer, NULL);
    void *data = NULL;
    DWORD size = 0;
    int complete = 0;
    if (SUCCEEDED(hr)) {
        hr = IDirectSoundBuffer_Lock(audio->buffer, 0, desc.dwBufferBytes,
                                     &data, &size, NULL, NULL, 0);
        if (SUCCEEDED(hr)) {
            complete = size == desc.dwBufferBytes && fread(data, 1, size, source) == size;
            hr = IDirectSoundBuffer_Unlock(audio->buffer, data, size, NULL, 0);
        }
    }
    fclose(source);
    if (SUCCEEDED(hr) && complete) {
        audio->audible = -1;
        movie_audio_focus(audio, window);
        if (!audio->buffer) return 0;
        hr = IDirectSoundBuffer_Play(audio->buffer, 0, 0, 0);
        if (SUCCEEDED(hr)) return 1;
    }
    fprintf(stderr, "[smush] Movie audio unavailable: 0x%08lX\n", (unsigned long)hr);
    movie_audio_close(audio);
    return 0;
}
