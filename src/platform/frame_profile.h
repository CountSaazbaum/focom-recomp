#pragma once
/* Optional self-profiling of the presenting thread. Never inspect another process.
 * No heap calls, locks or logging while the thread is suspended. */
static volatile LONG profile_frame;
static DWORD WINAPI sample_presenter(void *target) {
    HANDLE thread = target;
    uintptr_t base = (uintptr_t)GetModuleHandleW(NULL);
    const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)base;
    const IMAGE_NT_HEADERS *nt = (const IMAGE_NT_HEADERS *)(base + dos->e_lfanew);
    DWORD bytes = nt->OptionalHeader.SizeOfImage;
    fprintf(stderr, "[cpu-map] stamp=%08lX\n", nt->FileHeader.TimeDateStamp);
    timeBeginPeriod(1);
    while (WaitForSingleObject(thread, 2) == WAIT_TIMEOUT) {
        CONTEXT ctx = {0};
        ctx.ContextFlags = CONTEXT_CONTROL;
        if (SuspendThread(thread) == (DWORD)-1) break;
        BOOL ok = GetThreadContext(thread, &ctx);
        LONG frame = InterlockedCompareExchange(&profile_frame, 0, 0);
        ResumeThread(thread);
        if (!ok) break;
        uintptr_t rva = ctx.Rip - base;
        fprintf(stderr, "[cpu-ip] %ld %08lX\n", frame, rva < bytes ? (DWORD)rva : 0UL);
    }
    timeEndPeriod(1);
    CloseHandle(thread);
    return 0;
}

static void profile_begin_frame(unsigned frame) {
    static int started;
    InterlockedExchange(&profile_frame, (LONG)frame);
    if (!started) {
        started = 1;
        if (!getenv("FOCOM_SAMPLE_CPU")) return;
        HANDLE thread;
        if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(),
                             &thread, 0, FALSE, DUPLICATE_SAME_ACCESS)) return;
        HANDLE sampler = CreateThread(NULL, 0, sample_presenter, thread, 0, NULL);
        if (sampler) CloseHandle(sampler);
        else CloseHandle(thread);
    }
}

static uint64_t profile_cpu_ticks(int process) {
    FILETIME created, exited, kernel, user;
    if (!(process ? GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)
                  : GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user))) return 0;
    ULARGE_INTEGER k = {kernel.dwLowDateTime, kernel.dwHighDateTime};
    ULARGE_INTEGER u = {user.dwLowDateTime, user.dwHighDateTime};
    return k.QuadPart + u.QuadPart;
}
