#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <dbghelp.h>
#include <wct.h>
#include <cstdio>
#include <string>
#include <set>
#include <share.h>
#include <cstdarg>

static FILE *report;
static std::wstring prefix;
static PROCESS_INFORMATION game;
static std::set<DWORD> threads;

static void record(const char *format, ...) {
    SYSTEMTIME t;
    GetLocalTime(&t);
    fprintf(report, "%04u-%02u-%02u %02u:%02u:%02u.%03u ", t.wYear, t.wMonth, t.wDay,
            t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_list args;
    va_start(args, format);
    vfprintf(report, format, args);
    va_end(args);
    fputc('\n', report);
    fflush(report);
}

static void waits() {
    HWCT session = OpenThreadWaitChainSession(0, nullptr);
    if (!session) { record("Wait chain unavailable error=%lu", GetLastError()); return; }
    for (DWORD tid : threads) {
        WAITCHAIN_NODE_INFO nodes[WCT_MAX_NODE_COUNT] = {};
        DWORD count = WCT_MAX_NODE_COUNT;
        BOOL cycle = FALSE;
        if (!GetThreadWaitChain(session, 0, 0, tid, &count, nodes, &cycle)) {
            record("thread=%lu wait query error=%lu", tid, GetLastError());
            continue;
        }
        record("thread=%lu wait chain nodes=%lu cycle=%s", tid, count, cycle ? "YES" : "no");
        for (DWORD i=0; i<count; ++i) {
            auto &n = nodes[i];
            if (n.ObjectType == WctThreadType)
                record("  pid=%lu tid=%lu status=%u wait_ms=%lu", n.ThreadObject.ProcessId,
                    n.ThreadObject.ThreadId, n.ObjectStatus, n.ThreadObject.WaitTime);
            else
                record("  object type=%u status=%u", n.ObjectType, n.ObjectStatus);
        }
    }
    CloseThreadWaitChainSession(session);
}

static void snapshot(const std::wstring &suffix, DEBUG_EVENT *event = nullptr) {
    std::wstring path = prefix + suffix + L".dmp";
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                              CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) { record("Dump open failed error=%lu", GetLastError()); return; }
    CONTEXT context = {};
    EXCEPTION_POINTERS pointers = {};
    MINIDUMP_EXCEPTION_INFORMATION info = {};
    if (event) {
        HANDLE thread = OpenThread(THREAD_GET_CONTEXT, FALSE, event->dwThreadId);
        context.ContextFlags = CONTEXT_ALL;
        if (thread && GetThreadContext(thread, &context)) {
            pointers.ExceptionRecord = &event->u.Exception.ExceptionRecord;
            pointers.ContextRecord = &context;
            info.ThreadId = event->dwThreadId;
            info.ExceptionPointers = &pointers;
        } else record("Exception context unavailable error=%lu", GetLastError());
        if (thread) CloseHandle(thread);
    }
    auto type = static_cast<MINIDUMP_TYPE>(MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules);
    BOOL ok = MiniDumpWriteDump(game.hProcess, game.dwProcessId, file, type,
                                info.ExceptionPointers ? &info : nullptr, nullptr, nullptr);
    DWORD error = ok ? 0 : GetLastError();
    LARGE_INTEGER size = {};
    GetFileSizeEx(file, &size);
    CloseHandle(file);
    record("dump=%ls.dmp bytes=%lld error=%lu", suffix.c_str(), size.QuadPart, error);
}

static BOOL CALLBACK checkWindow(HWND window, LPARAM data) {
    DWORD pid;
    DWORD tid = GetWindowThreadProcessId(window, &pid);
    if (pid == game.dwProcessId && IsWindowVisible(window) && IsHungAppWindow(window)) {
        *reinterpret_cast<DWORD*>(data) = tid;
        return FALSE;
    }
    return TRUE;
}

// Read only appended diagnostics. A steady stream of unrelated messages does
// not count as rendering progress.
static void poll(HANDLE input, ULONGLONG now) {
    static std::string partial;
    static ULONGLONG lastFrameTime, hungSince;
    static unsigned frame, captures;
    static bool stalled;
    char data[16384];
    DWORD bytes;
    for (int i=0; i<128 && ReadFile(input, data, sizeof data, &bytes, nullptr) && bytes; ++i) {
        partial.append(data, bytes);
        size_t start=0, end;
        while ((end=partial.find('\n', start)) != std::string::npos) {
            unsigned next;
            if (sscanf_s(partial.c_str()+start, "[smush] Progress frame=%u", &next)==1) {
                lastFrameTime=now;
            } else if (sscanf_s(partial.c_str()+start, "[present] #%u", &next)==1 && next!=frame) {
                frame=next;
                lastFrameTime=now;
            }
            start=end+1;
        }
        partial.erase(0,start);
        if (partial.size()>65536) partial.clear();
    }
    DWORD tid=0;
    EnumWindows(checkWindow, reinterpret_cast<LPARAM>(&tid));
    if (!tid) hungSince=0;
    else if (!hungSince) hungSince=now;
    bool frozen = (hungSince && now-hungSince>=3000) || (lastFrameTime && now-lastFrameTime>=30000);
    if (frozen && !stalled) {
        record("Possible hang: unresponsive_tid=%lu last_frame=%u frame_age_ms=%llu",
               tid, frame, lastFrameTime ? now-lastFrameTime : 0);
        if (captures<3) {
            snapshot(L".hang-" + std::to_wstring(++captures));
            waits();
        } else record("Automatic hang dump limit reached");
    } else if (!frozen && stalled) record("Responsive again frame=%u",frame);
    stalled=frozen;
}

static HANDLE output(const wchar_t *suffix) {
    SECURITY_ATTRIBUTES sa = {sizeof(sa),nullptr,TRUE};
    return CreateFileW((prefix+suffix).c_str(), GENERIC_WRITE, FILE_SHARE_READ|FILE_SHARE_WRITE,
                       &sa, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
}

int wmain(int argc, wchar_t **argv) {
    if (argc!=3 && argc!=4) return 2;
    if (argc==4) {
        const std::wstring option=argv[3], flag=L"--manual-display";
        if (option.compare(0,flag.size(),flag) || option.size()==flag.size() ||
            option.find_first_not_of(L"0123456789",flag.size())!=std::wstring::npos) return 2;
    }
    prefix=argv[1];
    report = _wfsopen((prefix+L".debug.log").c_str(),L"wx",_SH_DENYWR);
    if (!report) return 3;
    wchar_t self[MAX_PATH];
    if (GetModuleFileNameW(nullptr,self,MAX_PATH)>=MAX_PATH) return 4;
    std::wstring host=std::wstring(self).substr(0,std::wstring(self).find_last_of(L'\\')+1)+L"focom.exe";
    std::wstring cmd=L"\""+host+L"\" \""+argv[2]+L"\" --run --local-disc2";
    if (argc==4) { cmd+=L" "; cmd+=argv[3]; }
    STARTUPINFOW si={};
    si.cb=sizeof(si);
    si.dwFlags=STARTF_USESTDHANDLES;
    si.hStdOutput=output(L".stdout.log");
    si.hStdError=output(L".stderr.log");
    SECURITY_ATTRIBUTES sa = {sizeof(sa),nullptr,TRUE};
    si.hStdInput=CreateFileW(L"NUL",GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE,&sa,OPEN_EXISTING,0,nullptr);
    HANDLE reader=CreateFileW((prefix+L".stderr.log").c_str(), GENERIC_READ, FILE_SHARE_READ|FILE_SHARE_WRITE,
                              nullptr,OPEN_EXISTING,0,nullptr);
    if (reader==INVALID_HANDLE_VALUE || si.hStdError==INVALID_HANDLE_VALUE ||
        si.hStdOutput==INVALID_HANDLE_VALUE || si.hStdInput==INVALID_HANDLE_VALUE) {
        record("Cannot open log streams error=%lu",GetLastError()); return 5;
    }
    if (!CreateProcessW(host.c_str(),cmd.data(),nullptr,nullptr,TRUE,
                        DEBUG_ONLY_THIS_PROCESS|CREATE_NO_WINDOW,nullptr,nullptr,&si,&game)) {
        record("Game launch failed error=%lu",GetLastError()); return 6;
    }
    CloseHandle(si.hStdOutput);
    CloseHandle(si.hStdError);
    CloseHandle(si.hStdInput);
    if (!DebugSetProcessKillOnExit(FALSE)) record("Detach policy failed error=%lu",GetLastError());
    record("Debugger active pid=%lu",game.dwProcessId);
    bool initialBreak=true, done=false;
    DWORD exitCode=7;
    ULONGLONG nextPoll=0;
    while (!done) {
        DEBUG_EVENT e={};
        if (WaitForDebugEvent(&e,500)) {
            DWORD status=DBG_CONTINUE;
            switch (e.dwDebugEventCode) {
            case CREATE_PROCESS_DEBUG_EVENT:
                if (e.u.CreateProcessInfo.hFile) CloseHandle(e.u.CreateProcessInfo.hFile);
                record("Host base=%p main_tid=%lu",e.u.CreateProcessInfo.lpBaseOfImage,e.dwThreadId);
                threads.insert(e.dwThreadId);
                break;
            case CREATE_THREAD_DEBUG_EVENT: threads.insert(e.dwThreadId); break;
            case EXIT_THREAD_DEBUG_EVENT: threads.erase(e.dwThreadId); break;
            case LOAD_DLL_DEBUG_EVENT:
                if (e.u.LoadDll.hFile) CloseHandle(e.u.LoadDll.hFile);
                break;
            case EXCEPTION_DEBUG_EVENT: {
                auto &ex=e.u.Exception.ExceptionRecord;
                if (initialBreak && ex.ExceptionCode==EXCEPTION_BREAKPOINT && e.u.Exception.dwFirstChance) {
                    initialBreak=false;
                    break;
                }
                // Let the game run its own handlers before declaring a crash.
                status=DBG_EXCEPTION_NOT_HANDLED;
                if (!e.u.Exception.dwFirstChance) {
                    record("Unhandled exception 0x%08lX tid=%lu address=%p",ex.ExceptionCode,e.dwThreadId,ex.ExceptionAddress);
                    if (ex.ExceptionCode==EXCEPTION_ACCESS_VIOLATION && ex.NumberParameters>=2)
                        record("Access violation %s target=%p",ex.ExceptionInformation[0]==8 ? "execute" :
                               ex.ExceptionInformation[0] ? "write" : "read", (void*)ex.ExceptionInformation[1]);
                    snapshot(L".crash",&e);
                }
                break;
            }
            case EXIT_PROCESS_DEBUG_EVENT:
                exitCode=e.u.ExitProcess.dwExitCode;
                record("Exit code=0x%08lX",exitCode);
                done=true;
                break;
            }
            if (!ContinueDebugEvent(e.dwProcessId,e.dwThreadId,status)) {
                record("Continue failed error=%lu",GetLastError()); break;
            }
        } else if (GetLastError()!=ERROR_SEM_TIMEOUT) {
            record("Debug wait failed error=%lu",GetLastError()); break;
        }
        ULONGLONG now=GetTickCount64();
        if (!done && now>=nextPoll) { poll(reader,now); nextPoll=now+1000; }
    }
    CloseHandle(reader);
    CloseHandle(game.hThread);
    CloseHandle(game.hProcess);
    fclose(report);
    return static_cast<int>(exitCode);
}
