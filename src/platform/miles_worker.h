#pragma once

/* The serialized guest owns the sample handles and validates/copies WAV data.
 * The worker never dereferences guest memory. A voice lasts from PLAY through
 * STOP, even if its guest handle is immediately recycled. Only the worker
 * touches DirectSound buffers and the idle pool while it is running. */
static HRESULT miles_play(miles_sample_t *sample);
static void miles_apply_controls(miles_sample_t *sample);

typedef struct MilesVoice {
    miles_sample_t data;
    struct MilesVoice *next;
    volatile LONG playing;
} MilesVoice;

typedef struct {
    enum { MW_PLAY, MW_SET, MW_STOP, MW_DRAIN, MW_QUIT } op;
    MilesVoice *voice;
    unsigned char *release;
    int volume, pan;
    uint32_t rate, driver;
    LONGLONG submitted;
} MilesCommand;

typedef struct {
    unsigned queued, started, failed, reused, stalls, peak;
    ULONGLONG bytes;
    LONGLONG delay, longest;
} MilesMetrics;

enum { MW_CAPACITY = 256 };
static SRWLOCK mw_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE mw_ready = CONDITION_VARIABLE_INIT, mw_space = CONDITION_VARIABLE_INIT;
static MilesCommand mw_queue[MW_CAPACITY];
static unsigned mw_head, mw_count;
static MilesMetrics mw_metrics;
static HANDLE mw_thread;
static int mw_checked;

static void mw_push(MilesCommand cmd) {
    AcquireSRWLockExclusive(&mw_lock);
    if (mw_count == MW_CAPACITY) ++mw_metrics.stalls;
    while (mw_count == MW_CAPACITY)
        SleepConditionVariableSRW(&mw_space, &mw_lock, INFINITE, 0);
    if (cmd.op == MW_PLAY) ++mw_metrics.queued;
    mw_queue[(mw_head + mw_count) % MW_CAPACITY] = cmd;
    if (++mw_count > mw_metrics.peak) mw_metrics.peak = mw_count;
    if (mw_count == 1) WakeConditionVariable(&mw_ready);
    ReleaseSRWLockExclusive(&mw_lock);
}

static void mw_play(MilesVoice *voice, LONGLONG submitted) {
    miles_sample_t *s = &voice->data;
    HRESULT hr = miles_play(s);
    s->pcm = NULL;
    if (FAILED(hr)) {
        InterlockedExchange(&voice->playing, 0);
        fprintf(stderr, "[audio-thread] Play failed hr=0x%08lX\n", (unsigned long)hr);
    }
    if (!submitted) return;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    LONGLONG elapsed = now.QuadPart - submitted;
    AcquireSRWLockExclusive(&mw_lock);
    if (SUCCEEDED(hr)) {
        ++mw_metrics.started;
        mw_metrics.reused += s->reused;
        mw_metrics.bytes += (ULONGLONG)s->bytes * (s->loops > 0 ? s->loops : 1);
    } else ++mw_metrics.failed;
    mw_metrics.delay += elapsed;
    if (elapsed > mw_metrics.longest) mw_metrics.longest = elapsed;
    ReleaseSRWLockExclusive(&mw_lock);
}

static DWORD WINAPI mw_run(void *unused) {
    (void)unused;
    MilesVoice *active = NULL;
    ULONGLONG poll = 0;
    for (;;) {
        if (active && GetTickCount64() >= poll) {
            for (MilesVoice **p = &active; *p;) {
                MilesVoice *v = *p;
                DWORD status = 0;
                IDirectSoundBuffer_GetStatus(v->data.buffer, &status);
                if (status & DSBSTATUS_PLAYING) p = &v->next;
                else {
                    *p = v->next;
                    InterlockedExchange(&v->playing, 0);
                }
            }
            poll = GetTickCount64() + 5;
        }
        AcquireSRWLockExclusive(&mw_lock);
        if (!mw_count) {
            SleepConditionVariableSRW(&mw_ready, &mw_lock, active ? 5 : INFINITE, 0);
            ReleaseSRWLockExclusive(&mw_lock);
            continue;
        }
        MilesCommand cmd = mw_queue[mw_head];
        mw_head = (mw_head + 1) % MW_CAPACITY;
        if (mw_count-- == MW_CAPACITY) WakeConditionVariable(&mw_space);
        ReleaseSRWLockExclusive(&mw_lock);

        MilesVoice *v = cmd.voice;
        switch (cmd.op) {
        case MW_PLAY:
            mw_play(v, cmd.submitted);
            if (v->playing) {
                v->next = active;
                active = v;
            }
            break;
        case MW_SET:
            v->data.volume = cmd.volume;
            v->data.pan = cmd.pan;
            v->data.rate = cmd.rate;
            miles_apply_controls(&v->data);
            break;
        case MW_STOP:
            if (v) {
                MilesVoice **p = &active;
                while (*p && *p != v) p = &(*p)->next;
                if (*p) *p = v->next;
                miles_stop(&v->data);
                free(v);
            }
            free(cmd.release);
            break;
        case MW_DRAIN: miles_drain(cmd.driver); break;
        case MW_QUIT: return 0;
        }
    }
}

static int miles_threaded(void) {
    if (!mw_checked) {
        mw_checked = 1;
        const char *enabled = getenv("FOCOM_AUDIO_THREAD");
        if (enabled && !strcmp(enabled, "1")) {
            /* Initialize the shared device on its original owner before PLAY. */
            if (native_sound_device())
                mw_thread = CreateThread(NULL, 0, mw_run, NULL, 0, NULL);
            fprintf(stderr, "[audio-thread] %s\n", mw_thread ? "started" : "unavailable, using synchronous audio");
        }
    }
    return mw_thread != NULL;
}

static void miles_voice_stop(miles_sample_t *s, int discard) {
    unsigned char *release = discard ? s->pcm : NULL;
    if (mw_thread) {
        /* Even after an earlier End, a queued PLAY can still read this PCM.
         * FIFO ordering transfers ownership without another payload copy. */
        if (s->voice || release)
            mw_push((MilesCommand){.op=MW_STOP, .voice=s->voice, .release=release});
        s->voice = NULL;
    } else {
        miles_stop(s);
        free(release);
    }
    if (discard) s->pcm = NULL;
}

static HRESULT miles_voice_play(miles_sample_t *s) {
    if (!miles_threaded()) {
        HRESULT hr = miles_play(s);
        if (audio_profiling && SUCCEEDED(hr)) audio_stats.reused += s->reused;
        return hr;
    }
    miles_voice_stop(s, 0);
    MilesVoice *v = calloc(1, sizeof *v);
    if (!v) return E_OUTOFMEMORY;
    v->data = (miles_sample_t){.driver=s->driver, .format=s->format, .pcm=s->pcm,
        .bytes=s->bytes, .volume=s->volume, .pan=s->pan, .rate=s->rate, .loops=s->loops};
    v->playing = 1;
    s->voice = v;
    mw_push((MilesCommand){.op=MW_PLAY, .voice=v, .submitted=audio_begin()});
    return DS_OK;
}

static void miles_voice_controls(miles_sample_t *s) {
    if (s->voice)
        mw_push((MilesCommand){.op=MW_SET, .voice=s->voice,
            .volume=s->volume, .pan=s->pan, .rate=s->rate});
    else if (!mw_thread) miles_apply_controls(s);
}

static void miles_voice_drain(uint32_t driver) {
    if (mw_thread) mw_push((MilesCommand){.op=MW_DRAIN, .driver=driver});
    else miles_drain(driver);
}

static void miles_voice_shutdown(void) {
    if (mw_thread) {
        mw_push((MilesCommand){.op=MW_QUIT});
        WaitForSingleObject(mw_thread, INFINITE);
        CloseHandle(mw_thread);
        mw_thread = NULL;
    }
    mw_checked = 0;
}

void miles_worker_report(unsigned frame, double ms) {
    if (!mw_thread) return;
    AcquireSRWLockExclusive(&mw_lock);
    MilesMetrics m = mw_metrics;
    mw_metrics = (MilesMetrics){0};
    ReleaseSRWLockExclusive(&mw_lock);
    audio_stats.starts += m.started;
    audio_stats.failed += m.failed;
    audio_stats.reused += m.reused;
    audio_stats.sample_bytes += m.bytes;
    fprintf(stderr, "[audio-thread] frame=%u queued=%u completed=%u stalls=%u depth_peak=%u delay_ms=%.4f delay_peak_ms=%.4f\n",
            frame, m.queued, m.started + m.failed, m.stalls, m.peak, m.delay * ms, m.longest * ms);
}
