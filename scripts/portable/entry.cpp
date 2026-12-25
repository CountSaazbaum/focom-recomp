// The same entry point serves the player, RecompLauncher and setup.
// Forward the original Windows argument list without running a command shell.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <string>

static int run(PWSTR args) {
    wchar_t path[32768];
    const DWORD n = GetModuleFileNameW(nullptr, path, ARRAYSIZE(path));
    if (!n || n >= ARRAYSIZE(path)) return 2;
    std::wstring root(path, n);
    root.resize(root.find_last_of(L'\\'));
    std::wstring python = root + L"\\tools\\python\\python.exe";
    std::wstring cmd = L"\"" + python + L"\" -I -B \"" + root + L"\\scripts\\portable\\prepare.py\" " + args;
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    // Preserve pipes when RecompLauncher collects progress or error lines.
    if (GetStdHandle(STD_OUTPUT_HANDLE) && GetStdHandle(STD_ERROR_HANDLE)) {
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
        startup.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
        startup.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    }
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(python.c_str(), cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                        nullptr, root.c_str(), &startup, &process)) return 4;
    CloseHandle(process.hThread);
    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD result = 1;
    GetExitCodeProcess(process.hProcess, &result);
    CloseHandle(process.hProcess);
    return static_cast<int>(result);
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR args, int) {
    const int result = run(args);
    if (result && !*args) {
        MessageBoxW(nullptr,
            L"Could not start FoCom Recomp.\n\nExtract the complete ZIP into a writable "
            L"folder. Check the README and run --verify to see setup errors.",
            L"FoCom Recomp", MB_OK | MB_ICONERROR);
    }
    return result;
}
