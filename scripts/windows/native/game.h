#pragma once
#include "settings.h"

namespace fc {
inline Str sessionId() {
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t id[64];
    swprintf_s(id,L"%04u%02u%02u-%02u%02u%02u-%03u-%lu",t.wYear,t.wMonth,t.wDay,t.wHour,t.wMinute,
               t.wSecond,t.wMilliseconds,GetCurrentProcessId());
    return id;
}
inline void activateHost(const Path& host,bool check) {
    auto build=host/L"build";
    auto file=build/L"focom.exe";
    auto pending=build/L"pending.sha256";
    if(!check && fs::exists(pending)) {
        auto id=read(pending);
        if(id.size()!=64 || id.find_first_not_of(L"0123456789ABCDEF")!=Str::npos)
            throw Error("Invalid pending host.");
        auto candidate=host/L"archive"/id/L"focom.exe";
        if(sha256(candidate)!=id) throw Error("Invalid staged host.");
        auto tmp=build/(L"host-"+sessionId()+L".tmp");
        fs::copy_file(candidate,tmp);
        if(sha256(tmp)!=id || !MoveFileExW(tmp.c_str(),file.c_str(),MOVEFILE_REPLACE_EXISTING)) {
            fs::remove(tmp);
            throw Error("Cannot activate staged game. Close other playtests.");
        }
        save(build/L"focom.exe.sha256",id);
        fs::remove(pending);
    }
    if(sha256(file)!=read(build/L"focom.exe.sha256")) throw Error("Playtest executable checksum mismatch.");
}
inline void gameEnvironment(const Context& c,const Settings& o) {
    auto flag=[](const Str& name,bool on){set(L"FOCOM_"+name,on?L"1":L"");};
    set(L"FOCOM_RECOMP_VERSION",c.legacy?L"":c.version);
    if(!c.local) {
        fs::create_directories(c.prefs/L"game");
        set(L"FOCOM_PORTABLE_SETTINGS",c.prefs/L"game");
    } else set(L"FOCOM_PORTABLE_SETTINGS",L"");
    flag(L"FIT_WINDOW",o.FitWindow);
    set(L"FOCOM_VERTEX_WORKERS",o.OpenGl?o.VertexWorkers:L"0");
    flag(L"REFERENCE_GRAPHICS",o.ReferenceGraphics);
    flag(L"CAMERA_SOUND_LISTENER",o.CameraSoundListener);
    set(L"FOCOM_GAME_RESOLUTION",o.GameResolution);
    flag(L"FULLSCREEN",o.Fullscreen);
    set(L"FOCOM_SWAP_INTERVAL",o.OpenGl?(o.VSync?L"1":L"0"):L"");
    flag(L"GL_PRESENT_FROM",o.OpenGl);
    set(L"FOCOM_GL_WINDOW_SCALE",L"");
    set(L"FOCOM_GL_SSAA_SCALE",to_wstring(o.GlWindowScale));
    set(L"FOCOM_GL_MSAA",to_wstring(o.Msaa));
    set(L"FOCOM_GL_AF",to_wstring(o.Anisotropy));
    flag(L"SHOW_FPS",o.ShowFps);
    flag(L"LOG_FPS",o.EnableDebugger);
    flag(L"PROFILE_LOAD",o.EnableDebugger);
    flag(L"SKIP_INTRO",o.SkipIntro);
    flag(L"WIDE_MOVIES",o.WideMovies);
    flag(L"UNIT_GRID",!c.legacy && o.ExpandedHud);
    flag(L"AUDIO_THREAD",!c.legacy && o.AudioThread);
    flag(L"UNLIMITED_CP",o.UnlimitedCommandPoints);
    set(L"FOCOM_MOVIE_BRIDGE",c.root/L"scripts/media/stream_movie.py");
    set(L"FOCOM_MOVIE_PYTHON",c.python);
}
inline int startGame(Context& c,Settings o) {
    o.validate();
    const auto host=c.local?c.data/(c.legacy?L"spieltest-host":L"spieltest-host-11"):c.data;
    const auto game=c.legacy?c.data/(c.english?L"spieltest-en":L"spieltest"):c.game;
    const auto image=game/L"Focom.exe";
    const auto debugger=host/L"build/playtest-debug.exe";
    const auto exe=host/L"build/focom.exe";
    if(c.local) activateHost(host,c.check);
    auto started=GetTickCount64();
    Strings verify{L"-I",L"-B",c.scripts()/L"prepare.py",L"--launch-check",L"--data",c.data};
    if(c.local) {
        verify={L"-B",c.root/L"scripts/media/verify_install.py",game};
        if(!c.legacy) verify.push_back(L"--update11");
        if(!c.check && env(L"FOCOM_FULL_VERIFY")!=L"1") verify.push_back(L"--playtest-cache");
    }
    auto result=run(c.root,c.python,verify);
    if(result.code || result.text!=L"FOCOM_2")
        throw Error("Could not verify local game files. "+utf8(result.text));
    if(!fs::is_regular_file(exe) || (o.EnableDebugger && !fs::is_regular_file(debugger)))
        throw Error("Missing launcher file: game or debugger.");
    const auto display=screen(o.PlaytestMonitor);
    if(c.check) {
        output(L"Installation : "+game.wstring()+L"\nRecompVersion : "+c.version+L"\nVolume : FOCOM_2\nDisplay : "+
               display.name+L"\nGameResolution : "+o.GameResolution+L"\nRenderer : "+(o.OpenGl?L"OpenGL":L"Software"));
        for(auto [key,member]:Settings::flags) output(Str(key)+(o.*member?L" : True":L" : False"));
        for(auto [key,member]:Settings::numbers) output(Str(key)+L" : "+to_wstring(o.*member));
        output(L"VertexWorkers : "+o.VertexWorkers);
        return 0;
    }
    Path logs=c.data/(c.local?L"spieltest-logs":L"logs");
    fs::create_directories(logs);
    const Str prefix=logs/sessionId();
    std::ofstream session(Path(prefix+L".session.log"));
    if(!session) throw Error("Cannot open session log.");
    session<<utf8(o.json())<<"\nRecompVersion "<<(c.legacy?"legacy":utf8(c.version))<<"\nInstallation "<<game.u8string()
           <<"\nDisplay "<<utf8(display.name)<<"\nMedia verification ms="<<(GetTickCount64()-started)<<std::endl;
    gameEnvironment(c,o);
    Str monitor=L"--manual-display"+to_wstring(display.id);
    ModeGuard guard{display};
    guard.apply(o.GameResolution,o.RefreshRate);
    auto end=o.EnableDebugger?run(host,debugger,{prefix,image,monitor}):
        run(host,exe,{image,L"--run",L"--local-disc2",monitor},{},prefix);
    session<<"Exit "<<end.code<<std::endl;
    guard.restore();
    if(end.code) output(L"Game exited with code "+to_wstring(end.code)+L". See session logs.",STD_ERROR_HANDLE);
    return static_cast<int>(end.code);
}
} // namespace fc
