#pragma once
#include "game.h"
#include "setup.h"
#include "launcher.h"

namespace fc {
struct Runtime {
    ULONG_PTR token{};
    Runtime() {
        SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        winrt::init_apartment(winrt::apartment_type::single_threaded);
        INITCOMMONCONTROLSEX init{sizeof(init),ICC_STANDARD_CLASSES|ICC_PROGRESS_CLASS|ICC_WIN95_CLASSES};
        InitCommonControlsEx(&init);
        Gdiplus::GdiplusStartupInput input;
        if(Gdiplus::GdiplusStartup(&token,&input,nullptr)!=Gdiplus::Ok) throw Error("GDI+ initialization failed.");
    }
    ~Runtime() {
        Gdiplus::GdiplusShutdown(token);
        winrt::uninit_apartment();
    }
};
inline int launch(const Path& folder,const Strings& args,bool local) {
    Runtime runtime;
    Context c;
    c.local=local;
    if(local) {
        c.root=folder.parent_path().parent_path();
        c.english=folder.filename()==L"spieltest-11-en";
        if(!c.english && folder.filename()!=L"spieltest-11") throw Error("Unexpected playtest folder.");
    } else c.root=folder;
    for(size_t i=0;i<args.size();++i) {
        const Str& a=args[i];
        if(a==L"--data" && !local) c.data=args.at(++i);
        else if(a==L"--launcher-monitor" || a==L"-LauncherMonitor") c.monitor=std::stoi(args.at(++i));
        else if(a==L"--standalone" && !local) c.standalone=true;
        else if(a==L"--setup" && !local) c.setup=true;
        else if(a==L"--check-only") c.check=true;
        else if(a==L"--play" && !local) c.play=true;
        else if(!local && (a.find(L"--intro=")==0 || a.find(L"--fps=")==0 || a.find(L"--audio-thread=")==0))
            c.options.push_back(a);
        else throw Error("Unexpected native launcher argument.");
    }
    if(!local && !c.data.is_absolute()) throw Error("Missing portable data directory.");
    c.paths();
    if(c.setup) {
        if(c.play || c.check) throw Error("Run setup first.");
        if(!Setup(c).show()) return 0;
        c.setup=false;
        c.paths();
    }
    Settings settings;
    if(c.play || c.check) {
        if(fs::is_regular_file(c.config)) settings=Settings::load(c.config);
        if(c.local) {
            if(screen(2).primary) throw Error("Test display 2 unavailable.");
            settings.PlaytestMonitor=2;
            settings.RefreshRate=0;
        }
        settings.resolve();
        for(auto& a:c.options) {
            if(a.find(L"--intro=")==0) settings.SkipIntro=a==L"--intro=skip";
            if(a.find(L"--fps=")==0) settings.ShowFps=a==L"--fps=on";
            if(a.find(L"--audio-thread=")==0) settings.AudioThread=a==L"--audio-thread=on";
        }
    } else {
        Launcher window(c);
        if(!window.show()) return 0;
        settings=window.chosen;
    }
    return startGame(c,settings);
}
inline int nativeMain(const Path& folder,const Strings& args,bool local) {
    Str message;
    try {
        return launch(folder,args,local);
    } catch(const std::exception& e) {message=wide(e.what());}
    catch(const winrt::hresult_error& e) {message=Str(e.message());}
    catch(...) {message=L"Unexpected launcher error.";}
    output(message,STD_ERROR_HANDLE);
    if(local && args.empty()) MessageBoxW(nullptr,message.c_str(),L"FoCom Recomp",MB_OK|MB_ICONERROR);
    return 1;
}
} // namespace fc
