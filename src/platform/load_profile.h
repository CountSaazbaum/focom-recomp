#pragma once

/* Accessed under the guest execution lock. Attribute I/O to the next present,
 * including the interval before frame one. Preserve the Win32 error state. */
typedef struct {
    unsigned reads, tiny_reads, seeks, finds, missed;
    uint64_t bytes, read_ticks, seek_ticks, find_ticks;
} LoadStats;
static LoadStats load_stats;
static int profile_load = -1;
static LONGLONG load_frequency;
static LONGLONG load_clock(void) {
    if (!profile_load) return 0;
    LARGE_INTEGER n;
    if (profile_load < 0) {
        DWORD error = GetLastError();
        profile_load = getenv("FOCOM_PROFILE_LOAD") != NULL;
        QueryPerformanceFrequency(&n);
        load_frequency = n.QuadPart;
        SetLastError(error);
        if (!profile_load) return 0;
    }
    QueryPerformanceCounter(&n);
    return n.QuadPart;
}

void focom_load_frame(unsigned frame) {
    static LONGLONG last;
    LONGLONG now = load_clock();
    if (!now) return;
    double ms = 1000.0/load_frequency;
    double gap = last ? (now-last)*ms : 0;
    last = now;
    if (frame == 1 || gap >= 100 || load_stats.reads >= 500) {
        DWORD error = GetLastError();
        fprintf(stderr, "[load-io] frame=%u gap_ms=%.2f reads=%u small=%u bytes=%llu read_ms=%.2f "
                "seeks=%u seek_ms=%.2f finds=%u missed=%u find_ms=%.2f\n",
                frame, gap, load_stats.reads, load_stats.tiny_reads, load_stats.bytes,
                load_stats.read_ticks*ms, load_stats.seeks, load_stats.seek_ticks*ms,
                load_stats.finds, load_stats.missed, load_stats.find_ticks*ms);
        SetLastError(error);
    }
    load_stats = (LoadStats){0};
}
