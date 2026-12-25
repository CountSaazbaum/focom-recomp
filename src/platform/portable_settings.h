/* Private store for the five Win32 registry calls used by the game. Guest
 * names are data only. They never become paths or reach the Windows registry.
 * Each key marker and typed value has its own atomically replaced file. */
#pragma once
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char name[512];
    int used;
} PortableKey;
static PortableKey portable_handles[256];

static const char *portable_key_name(HKEY key) {
    if (key == HKEY_CURRENT_USER || key == HKEY_LOCAL_MACHINE) return "user";
    if (key == HKEY_CLASSES_ROOT) return "classes";
    if (key == HKEY_USERS) return "users";
    if (key == HKEY_CURRENT_CONFIG) return "config";
    for (unsigned i = 0; i < ARRAYSIZE(portable_handles); i++)
        if (key == (HKEY)&portable_handles[i] && portable_handles[i].used)
            return portable_handles[i].name;
    return NULL;
}

/* The file name is a lookup hint. Verify the complete identity on read. */
static LONG portable_entry(const char *key, const char *value, int marker, int writing,
                           DWORD *type, BYTE *dst, const BYTE *src, DWORD *size) {
    const wchar_t *dir = _wgetenv(L"FOCOM_PORTABLE_SETTINGS");
    if (!dir || !*dir) return ERROR_PATH_NOT_FOUND;
    if (!key) return ERROR_INVALID_HANDLE;
    if (!size || !type) return ERROR_INVALID_PARAMETER;
    char name[1024] = {0};
    int count = snprintf(name, sizeof name, "%c%zu:%s%s", marker ? 'k' : 'v',
                         strlen(key), key, value ? value : "");
    if (count < 0 || count >= (int)sizeof name) return ERROR_FILENAME_EXCED_RANGE;
    uint64_t hash = UINT64_C(14695981039346656037);
    for (int i = 0; i < count; ++i) {
        if (name[i] >= 'A' && name[i] <= 'Z') name[i] += 'a' - 'A';
        hash = (hash ^ (unsigned char)name[i]) * UINT64_C(1099511628211);
    }
    wchar_t file[1024], tmp[1060];
    if (swprintf_s(file, ARRAYSIZE(file), L"%ls\\%016llx.bin", dir,
                   (unsigned long long)hash) < 0) return ERROR_FILENAME_EXCED_RANGE;
    if (writing) {
        if (*size > 1024 * 1024 || (*size && !src)) return ERROR_INVALID_PARAMETER;
        if (swprintf_s(tmp, ARRAYSIZE(tmp), L"%ls.%lu.tmp", file,
                       GetCurrentProcessId()) < 0) return ERROR_FILENAME_EXCED_RANGE;
        FILE *f = _wfopen(tmp, L"wb");
        if (!f) return ERROR_ACCESS_DENIED;
        int ok = fwrite(name, 1, sizeof name, f) == sizeof name &&
                 fwrite(type, sizeof *type, 1, f) == 1 && fwrite(size, sizeof *size, 1, f) == 1 &&
                 (!*size || fwrite(src, 1, *size, f) == *size);
        if (fclose(f) || !ok || !MoveFileExW(tmp, file, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            DeleteFileW(tmp);
            return ERROR_WRITE_FAULT;
        }
        return ERROR_SUCCESS;
    }
    FILE *f = _wfopen(file, L"rb");
    if (!f) return ERROR_FILE_NOT_FOUND;
    char found[sizeof name];
    DWORD length;
    LONG result = ERROR_INVALID_DATA;
    if (fread(found, 1, sizeof found, f) == sizeof found && !memcmp(found, name, sizeof name) &&
        fread(type, sizeof *type, 1, f) == 1 && fread(&length, sizeof length, 1, f) == 1 &&
        length <= 1024 * 1024) {
        if (!dst) result = ERROR_SUCCESS;
        else if (*size < length) result = ERROR_MORE_DATA;
        else if (!length || fread(dst, 1, length, f) == length) result = ERROR_SUCCESS;
        *size = length;
    }
    fclose(f);
    return result;
}

static LONG portable_open(HKEY parent, const char *subkey, HKEY *out, DWORD *disposition) {
    const char *base = portable_key_name(parent);
    if (!base) return ERROR_INVALID_HANDLE;
    PortableKey *slot = NULL;
    for (unsigned i = 0; i < ARRAYSIZE(portable_handles); i++)
        if (!portable_handles[i].used) { slot = &portable_handles[i]; break; }
    if (!slot) return ERROR_TOO_MANY_OPEN_FILES;
    int length = snprintf(slot->name, sizeof slot->name, "%s%s%s", base,
                          subkey && *subkey ? "\\" : "", subkey ? subkey : "");
    if (length < 0 || length >= (int)sizeof slot->name) return ERROR_FILENAME_EXCED_RANGE;
    DWORD size = 0, type = 0;
    LONG result = portable_entry(slot->name, NULL, 1, 0, &type, NULL, NULL, &size);
    if (result == ERROR_FILE_NOT_FOUND && disposition) {
        result = portable_entry(slot->name, NULL, 1, 1, &type, NULL, NULL, &size);
        *disposition = REG_CREATED_NEW_KEY;
    } else if (disposition) *disposition = REG_OPENED_EXISTING_KEY;
    if (result == ERROR_SUCCESS) {
        slot->used = 1;
        *out = (HKEY)slot;
    }
    return result;
}

static LONG portable_query(HKEY key, const char *name, DWORD *type, BYTE *dst, DWORD *size) {
    return portable_entry(portable_key_name(key), name, 0, 0, type, dst, NULL, size);
}

static LONG portable_set(HKEY key, const char *name, DWORD type, const BYTE *src, DWORD size) {
    return portable_entry(portable_key_name(key), name, 0, 1, &type, NULL, src, &size);
}

static LONG portable_close(HKEY key) {
    for (unsigned i = 0; i < ARRAYSIZE(portable_handles); i++) {
        if (key == (HKEY)&portable_handles[i] && portable_handles[i].used) {
            portable_handles[i].used = 0;
            return ERROR_SUCCESS;
        }
    }
    return ERROR_INVALID_HANDLE;
}
