#pragma once

/* RPK handles are only read and sought by the synchronous guest file shims.
 * The guest execution lock protects their cursors. Keep a complete handle id
 * (including generation) and never displace another open view on collision. */
typedef struct {
    HANDLE file;
    const unsigned char *base;
    uint32_t id;
    DWORD size, position;
} ArchiveView;
static ArchiveView archive_views[256];

/* Use a second read-only view so closing or seeking the guest handle never
 * races the preload. Windows can discard prefetched pages under pressure. */
typedef struct {
    void *base;
    SIZE_T size;
} ArchiveRange;
typedef BOOL (WINAPI *ArchivePrefetch)(HANDLE, ULONG_PTR, ArchiveRange *, ULONG);

static DWORD WINAPI archive_warm_pages(void *context) {
    ArchiveRange *range = context;
    ArchivePrefetch prefetch = (ArchivePrefetch)GetProcAddress(
        GetModuleHandleW(L"kernel32.dll"), "PrefetchVirtualMemory");
    if (prefetch) {
        ULONGLONG start = GetTickCount64();
        BOOL ok = prefetch(GetCurrentProcess(), 1, range, 0);
        fprintf(stderr, "[archive] prefetch bytes=%zu ok=%d elapsed_ms=%llu\n",
                range->size, ok, GetTickCount64() - start);
    }
    UnmapViewOfFile(range->base);
    free(range);
    return 0;
}

static void archive_prefetch(HANDLE mapping, DWORD size) {
    MEMORYSTATUSEX memory = {sizeof memory};
    /* Include the 11,436,847-byte fcv1p1.rpk script overlay. */
    if (size < 8u*1024*1024 || size > 512u*1024*1024 || getenv("FOCOM_NO_ARCHIVE_PREFETCH") ||
        !GlobalMemoryStatusEx(&memory) || memory.ullAvailPhys < 2048ull*1024*1024) return;
    ArchiveRange *range = malloc(sizeof *range);
    if (!range) return;
    range->size = size;
    range->base = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0);
    if (range->base) {
        if (QueueUserWorkItem(archive_warm_pages, range, WT_EXECUTEDEFAULT)) return;
        UnmapViewOfFile(range->base);
    }
    free(range);
}

static ArchiveView *archive_lookup(uint32_t id, HANDLE file) {
    ArchiveView *a = &archive_views[id & 255];
    return file && a->file == file && a->id == id ? a : NULL;
}

static void archive_open(uint32_t id, HANDLE file, const char *path, DWORD access,
                         DWORD share, DWORD creation, DWORD flags) {
    ArchiveView *a = &archive_views[id & 255];
    const char *ext = strrchr(path, '.');
    if (!ext || _stricmp(ext, ".rpk") || a->file || access != GENERIC_READ ||
        share != FILE_SHARE_READ || creation != OPEN_EXISTING || flags != 0 ||
        getenv("FOCOM_NO_ARCHIVE_VIEW")) return;
    DWORD error = GetLastError();
    LARGE_INTEGER size;
    if (GetFileType(file) == FILE_TYPE_DISK && GetFileSizeEx(file, &size) &&
        size.QuadPart > 0 && size.QuadPart <= INT32_MAX) {
        HANDLE mapping = CreateFileMappingW(file, NULL, PAGE_READONLY, 0, 0, NULL);
        if (mapping) {
            const unsigned char *base = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0);
            if (base) archive_prefetch(mapping, size.LowPart);
            CloseHandle(mapping);
            if (base) *a = (ArchiveView){file, base, id, size.LowPart, 0};
        }
    }
    SetLastError(error);
}

static void archive_release(ArchiveView *a) {
    if (!a) return;
    DWORD error = GetLastError();
    UnmapViewOfFile(a->base);
    memset(a, 0, sizeof *a);
    SetLastError(error);
}

/* Restore the physical cursor before passing exceptional operations to Win32.
 * All subsequent calls for this handle then stay on the original path. */
static BOOL archive_detach(ArchiveView *a) {
    LARGE_INTEGER pos;
    pos.QuadPart = a->position;
    if (!SetFilePointerEx(a->file, pos, NULL, FILE_BEGIN)) return FALSE;
    archive_release(a);
    return TRUE;
}

static DWORD archive_seek(ArchiveView *a, HANDLE file, LONG delta, LONG *hi, DWORD origin) {
    if (a) {
        LONGLONG pos = (LONGLONG)delta + (origin == FILE_CURRENT ? a->position :
                                         origin == FILE_END ? a->size : 0);
        if (!hi && origin <= FILE_END && pos >= 0 && pos <= INT32_MAX) {
            a->position = (DWORD)pos;
            return a->position;
        }
        if (!archive_detach(a)) return INVALID_SET_FILE_POINTER;
    }
    return SetFilePointer(file, delta, hi, origin);
}

static BOOL archive_read(ArchiveView *a, HANDLE file, void *dest, DWORD count, DWORD *got) {
    if (a) {
        DWORD left = a->position < a->size ? a->size - a->position : 0;
        DWORD n = count < left ? count : left;
        if (n && !dest) {
            if (!archive_detach(a)) return FALSE;
        } else {
            __try {
                if (n) memcpy(dest, a->base + a->position, n);
                a->position += n;
                *got = n;
                return TRUE;
            } __except(GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ||
                       GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ?
                       EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
                if (!archive_detach(a)) return FALSE;
            }
        }
    }
    return ReadFile(file, dest, count, got, NULL);
}
