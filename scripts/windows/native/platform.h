#pragma once
#define NOMINMAX
#define UNICODE
#define _UNICODE
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <bcrypt.h>
#include <gdiplus.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Data.Json.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <vector>

#pragma comment(lib,"windowsapp.lib")
#pragma comment(lib,"user32.lib")
#pragma comment(lib,"shell32.lib")
#pragma comment(lib,"gdi32.lib")
#pragma comment(lib,"gdiplus.lib")
#pragma comment(lib,"comdlg32.lib")
#pragma comment(lib,"comctl32.lib")
#pragma comment(lib,"winmm.lib")
#pragma comment(lib,"bcrypt.lib")
#pragma comment(linker,"/manifestdependency:\"type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace fc {
namespace fs = std::filesystem;
using namespace winrt::Windows::Data::Json;
using Str = std::wstring;
using Strings = std::vector<Str>;
using Path = fs::path;
using std::to_wstring;
using Error = std::runtime_error;

inline std::string utf8(const Str& s) { return winrt::to_string(s); }
inline Str wide(std::string_view s) { return Str(winrt::to_hstring(s)); }
inline Str trim(Str s) {
    auto first = s.find_first_not_of(L"\ufeff \t\r\n");
    return first == Str::npos ? L"" : s.substr(first, s.find_last_not_of(L" \t\r\n")-first+1);
}
inline Str read(const Path& file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) throw Error("Missing launcher file: " + file.filename().u8string());
    std::ostringstream bytes;
    bytes << in.rdbuf();
    return trim(wide(bytes.str()));
}
inline void save(const Path& file, const Str& text) {
    fs::create_directories(file.parent_path());
    const Path tmp = file.wstring() + L"." + to_wstring(GetCurrentProcessId()) + L".tmp";
    const auto bytes = utf8(text);
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) throw Error("Cannot write settings.");
    DWORD count = 0;
    bool ok = WriteFile(h, bytes.data(), static_cast<DWORD>(bytes.size()), &count, nullptr) && count == bytes.size();
    CloseHandle(h);
    if (!ok || !MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp.c_str());
        throw Error("Cannot replace settings.");
    }
}
inline void output(const Str& s, DWORD stream = STD_OUTPUT_HANDLE) {
    auto bytes = utf8(s + L"\n");
    DWORD n;
    WriteFile(GetStdHandle(stream), bytes.data(), static_cast<DWORD>(bytes.size()), &n, nullptr);
}
inline Str sha256(const Path& file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) throw Error("Missing file for integrity check.");
    BCRYPT_ALG_HANDLE alg{};
    BCRYPT_HASH_HANDLE hash{};
    unsigned char bytes[32], buffer[65536];
    bool ok = BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0 &&
              BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) >= 0;
    while (ok && in) {
        in.read(reinterpret_cast<char*>(buffer), sizeof(buffer));
        ok = BCryptHashData(hash, buffer, static_cast<ULONG>(in.gcount()), 0) >= 0;
    }
    ok = ok && in.eof() && BCryptFinishHash(hash, bytes, sizeof(bytes), 0) >= 0;
    if (hash) BCryptDestroyHash(hash);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    if (!ok) throw Error("Cannot verify file integrity.");
    Str value;
    for (auto b : bytes) {
        value += L"0123456789ABCDEF"[b >> 4];
        value += L"0123456789ABCDEF"[b & 15];
    }
    return value;
}
inline Str env(const Str& name) {
    wchar_t result[32768];
    DWORD size = GetEnvironmentVariableW(name.c_str(),result,ARRAYSIZE(result));
    return size && size < ARRAYSIZE(result) ? Str(result,size) : L"";
}
inline void set(const Str& name, const Str& value) {
    if (!SetEnvironmentVariableW(name.c_str(), value.empty() ? nullptr : value.c_str()))
        throw Error("Cannot set game environment.");
}
inline Str quote(const Str& value) {
    Str out = L"\"";
    size_t slash = 0;
    for (auto c : value) {
        if (c == L'\\') { ++slash; continue; }
        out.append(c == L'"' ? 2*slash+1 : slash, L'\\');
        out += c;
        slash = 0;
    }
    return out.append(2*slash, L'\\') + L'"';
}

struct Handle {
    HANDLE value{};
    ~Handle() { reset(); }
    void reset() {
        if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value);
        value = nullptr;
    }
    Handle() = default;
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
};
using Progress = std::function<void(const Str&)>;
struct Result { DWORD code; Str text; };

// Keep reading while setup compiles. Never hold a pipe open in the parent
// while waiting for EOF. Progress callbacks run only on the window thread.
inline Result run(const Path& cwd, const Path& exe, const Strings& args,
                  Progress progress = {}, const Str& log = L"", HWND owner = nullptr) {
    Str cmd = quote(exe);
    for (const auto& a : args) cmd += L" " + quote(a);
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    Handle input, reader, writer, errors, child;
    input.value = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ|FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    if (log.empty()) {
        if (!CreatePipe(&reader.value, &writer.value, &sa, 0) ||
            !SetHandleInformation(reader.value, HANDLE_FLAG_INHERIT, 0)) throw Error("Cannot open process pipe.");
    } else {
        auto openLog = [&](Str suffix) {
            return CreateFileW((log+suffix).c_str(), GENERIC_WRITE, FILE_SHARE_READ|FILE_SHARE_WRITE,
                               &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        };
        writer.value = openLog(L".stdout.log");
        errors.value = openLog(L".stderr.log");
        if (writer.value == INVALID_HANDLE_VALUE || errors.value == INVALID_HANDLE_VALUE)
            throw Error("Cannot write game logs.");
    }
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = input.value;
    startup.hStdOutput = writer.value;
    startup.hStdError = errors.value ? errors.value : writer.value;
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
                        cwd.c_str(), &startup, &process))
        throw Error("Could not start " + exe.filename().u8string() + " (" + std::to_string(GetLastError()) + ")");
    child.value = process.hProcess;
    CloseHandle(process.hThread);
    writer.reset(); errors.reset();
    std::string pending;
    Str text;
    auto drain = [&]() {
        DWORD available, n;
        char buf[8192];
        while (reader.value && PeekNamedPipe(reader.value, nullptr, 0, nullptr, &available, nullptr) && available &&
               ReadFile(reader.value, buf, std::min<DWORD>(sizeof(buf),available), &n, nullptr) && n) {
            pending.append(buf,n);
            size_t end;
            while ((end=pending.find('\n')) != std::string::npos) {
                Str line = trim(wide(pending.substr(0,end)));
                pending.erase(0,end+1);
                if (progress) progress(line);
                text += line + L"\n";
                if (text.size() > 65536) text.erase(0,32768);
            }
        }
    };
    for (;;) {
        drain();
        if (owner) {
            MSG msg;
            while (PeekMessageW(&msg,nullptr,0,0,PM_REMOVE)) {
                if (!IsDialogMessageW(owner,&msg)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
            }
        }
        if (WaitForSingleObject(child.value, reader.value ? 40 : INFINITE) == WAIT_OBJECT_0) break;
    }
    drain();
    DWORD code = 1;
    GetExitCodeProcess(child.value,&code);
    return {code, trim(text + wide(pending))};
}
} // namespace fc
