#pragma once

/* Accessed only by the owner of the guest machine, including the timer
 * callback. Timings are elapsed host time, not driver/DSP CPU usage. */
typedef struct {
    LONGLONG ticks, peak;
    unsigned calls;
} AudioSpan;

typedef struct {
    AudioSpan miles, music;
    AudioSpan wave, play, pages;
    const char *peak_call;
    unsigned heap_checks;
    unsigned starts, failed, writes, write_errors, reused;
    ULONGLONG sample_bytes, stream_bytes;
} AudioStats;

extern AudioStats audio_stats;
extern int audio_profiling;

static inline LONGLONG audio_begin(void) {
    LARGE_INTEGER now;
    if (!audio_profiling) return 0;
    QueryPerformanceCounter(&now);
    return now.QuadPart;
}

static inline void audio_add(AudioSpan *span, LONGLONG elapsed) {
    span->ticks += elapsed;
    if (elapsed > span->peak) span->peak = elapsed;
    ++span->calls;
}

static inline void audio_end(AudioSpan *span, LONGLONG start) {
    if (start) audio_add(span, audio_begin() - start);
}

static inline void audio_miles_end(LONGLONG start, const char *name, AudioSpan *part) {
    if (!start) return;
    LONGLONG elapsed = audio_begin() - start;
    if (elapsed > audio_stats.miles.peak) audio_stats.peak_call = name;
    audio_add(&audio_stats.miles, elapsed);
    if (part) audio_add(part, elapsed);
}

static inline void audio_report(unsigned frame, unsigned frames, double ms) {
    AudioStats *s = &audio_stats;
    fprintf(stderr, "[audio-profile] frame=%u frames=%u backend=dsound8 miles_calls=%u miles_ms=%.4f miles_peak_ms=%.4f starts=%u failed=%u sample_bytes=%llu imuse_calls=%u imuse_ms=%.4f imuse_peak_ms=%.4f writes=%u write_errors=%u stream_bytes=%llu reused=%u\n",
            frame, frames, s->miles.calls, s->miles.ticks * ms, s->miles.peak * ms,
            s->starts, s->failed, s->sample_bytes, s->music.calls,
            s->music.ticks * ms, s->music.peak * ms, s->writes, s->write_errors, s->stream_bytes, s->reused);
    if (s->peak_call)
        fprintf(stderr, "[miles-profile] frame=%u peak_call=%s wave_ms=%.4f play_ms=%.4f heap_checks=%u page_checks=%u page_ms=%.4f\n",
                frame, s->peak_call, s->wave.ticks * ms, s->play.ticks * ms,
                s->heap_checks, s->pages.calls, s->pages.ticks * ms);
    *s = (AudioStats){0};
}
