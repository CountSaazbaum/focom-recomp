// The same entry point serves the player, RecompLauncher and setup.
// Forward the original Windows argument list without running a command shell.
#include "../windows/native/main.h"

#ifndef FOCOM_LOCAL
static int run(PWSTR args) {
    wchar_t path[32768];
    const DWORD n = GetModuleFileNameW(nullptr, path, ARRAYSIZE(path));
    if (!n || n >= ARRAYSIZE(path)) return 2;
    std::wstring root(path, n);
    root.resize(root.find_last_of(L'\\'));
    std::wstring python = root + L"\\tools\\python\\python.exe";
    std::wstring cmd = L"\"" + python + L"\" -I -B \"" + root + L"\\scripts\\portable\\startup.py\" " + args;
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
                        nullptr, root.c_str(), &startup, &process)) {
        const DWORD error = GetLastError();
        const std::wstring message = L"Could not start tools\\python\\python.exe (Windows error " +
            std::to_wstring(error) + L").\nCheck the extracted files and Windows protection history.";
        if (!*args) MessageBoxW(nullptr, message.c_str(), L"FoCom Recomp", MB_OK | MB_ICONERROR);
        else fwprintf(stderr, L"%ls\n", message.c_str());
        return *args ? 4 : 0x464301;
    }
    CloseHandle(process.hThread);
    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD result = 1;
    GetExitCodeProcess(process.hProcess, &result);
    CloseHandle(process.hProcess);
    return static_cast<int>(result);
}

#endif

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR args, int) {
    wchar_t file[32768];
    const DWORD n=GetModuleFileNameW(nullptr,file,ARRAYSIZE(file));
    if(!n || n>=ARRAYSIZE(file)) return 2;
    auto folder=fc::Path(file).parent_path();
    int count=0;
    auto argv=CommandLineToArgvW(GetCommandLineW(),&count);
    if(!argv) return 2;
    fc::Strings options(argv+1,argv+count);
    LocalFree(argv);
#ifdef FOCOM_LOCAL
    (void)args;
    return fc::nativeMain(folder,options,true);
#else
    if(!options.empty() && options.front()==L"--native-ui") {
        options.erase(options.begin());
        return fc::nativeMain(folder,options,false);
    }
    const int result = run(args);
    // The portable runtime already showed the localized startup diagnostic.
    if (!*args && result == 0x464301) return 1;
    if (result && !*args) {
        const std::wstring message = L"FoCom Recomp could not initialize (exit " +
            std::to_wstring(result) + L").\nRun FoCom-Recomp.exe --check-only "
            L"for details. Keep your entire recompdata folder.";
        MessageBoxW(nullptr, message.c_str(), L"FoCom Recomp", MB_OK | MB_ICONERROR);
    }
    return result;
#endif
}
