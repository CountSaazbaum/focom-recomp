#pragma once
#include "display.h"

namespace fc {
const Strings workers{L"auto",L"0",L"1",L"2",L"3",L"4"};
struct Settings {
    Str GameResolution=L"1024x768", VertexWorkers=L"auto";
    int PlaytestMonitor=0, RefreshRate=0, GlWindowScale=1, Msaa=1, Anisotropy=1;
    bool OpenGl=true, FitWindow=true, Fullscreen=false, VSync=false, ReferenceGraphics=true,
         CameraSoundListener=true, EnableDebugger=true, SkipIntro=true, ShowFps=true, WideMovies=false,
         ExpandedHud=false, AudioThread=false, UnlimitedCommandPoints=false;
    static constexpr std::pair<const wchar_t*,bool Settings::*> flags[]={
        {L"OpenGl",&Settings::OpenGl},{L"FitWindow",&Settings::FitWindow},
        {L"Fullscreen",&Settings::Fullscreen},{L"VSync",&Settings::VSync},
        {L"ReferenceGraphics",&Settings::ReferenceGraphics},{L"CameraSoundListener",&Settings::CameraSoundListener},
        {L"EnableDebugger",&Settings::EnableDebugger},{L"SkipIntro",&Settings::SkipIntro},
        {L"ShowFps",&Settings::ShowFps},{L"WideMovies",&Settings::WideMovies},
        {L"ExpandedHud",&Settings::ExpandedHud},{L"AudioThread",&Settings::AudioThread},
        {L"UnlimitedCommandPoints",&Settings::UnlimitedCommandPoints}
    };
    static constexpr std::pair<const wchar_t*,int Settings::*> numbers[]={
        {L"PlaytestMonitor",&Settings::PlaytestMonitor},{L"RefreshRate",&Settings::RefreshRate},
        {L"GlWindowScale",&Settings::GlWindowScale},{L"Msaa",&Settings::Msaa},{L"Anisotropy",&Settings::Anisotropy}
    };
    Str json() const {
        JsonObject j;
        j.SetNamedValue(L"GameResolution",JsonValue::CreateStringValue(GameResolution));
        j.SetNamedValue(L"VertexWorkers",JsonValue::CreateStringValue(VertexWorkers));
        for(auto [name,member]:flags) j.SetNamedValue(name,JsonValue::CreateBooleanValue(this->*member));
        for(auto [name,member]:numbers) j.SetNamedValue(name,JsonValue::CreateNumberValue(this->*member));
        return Str(j.Stringify());
    }
    void validate() const {
        int i=indexOf(sizes,GameResolution);
        auto valid=[](int v,int max){return v>0 && v<=max && (v&(v-1))==0;};
        if(i<0 || indexOf(workers,VertexWorkers)<0 || !valid(Msaa,8) || !valid(Anisotropy,16) ||
           GlWindowScale<1 || GlWindowScale>3 || (Msaa>1 && GlWindowScale>1) ||
           (!OpenGl && (i>3 || VSync || GlWindowScale!=1 || Msaa!=1 || Anisotropy!=1)) ||
           (Fullscreen && !FitWindow) || RefreshRate>65535 || (RefreshRate && !Fullscreen))
            throw Error("Invalid launcher settings.");
    }
    static Settings load(const Path& file) {
        try {
            auto j=JsonObject::Parse(read(file));
            Settings o;
            o.GameResolution=Str(j.GetNamedString(L"GameResolution"));
            o.VertexWorkers=Str(j.GetNamedString(L"VertexWorkers",L"auto"));
            for(auto [name,member]:flags) {
                if(j.HasKey(name)) o.*member=j.GetNamedBoolean(name);
            }
            for(auto [name,member]:numbers) if(j.HasKey(name)) {
                double d=j.GetNamedNumber(name);
                if(d<0 || d>INT_MAX || d!=std::floor(d)) throw Error("Invalid setting.");
                o.*member=static_cast<int>(d);
            }
            // Accept the older schemas but never interpret arbitrary JSON as defaults.
            auto known=JsonObject::Parse(o.json());
            for(auto item:j) if(!known.HasKey(item.Key())) throw Error("Unknown setting.");
            for(auto name:{L"OpenGl",L"FitWindow",L"ReferenceGraphics",L"CameraSoundListener",L"GlWindowScale"})
                if (!j.HasKey(name)) throw Error("Incomplete settings.");
            o.validate();
            return o;
        } catch(...) { throw Error("Cannot read launcher settings. Open FoCom-Recomp.exe and save the game settings again."); }
    }
    void resolve() {
        auto list=screens();
        int i=screenIndex(list,PlaytestMonitor);
        if(i<0) {
            output(L"Saved DISPLAY"+to_wstring(PlaytestMonitor)+L" unavailable. Using the primary display and desktop refresh rate.",STD_ERROR_HANDLE);
            i=0; RefreshRate=0;
        }
        PlaytestMonitor=list[i].id;
        if(RefreshRate) {
            bool valid=false;
            try { valid=list[i].modes(GameResolution).count(RefreshRate)!=0; } catch(...) {}
            if(!valid) {
                output(L"Saved refresh rate unavailable. Using the desktop refresh rate.",STD_ERROR_HANDLE);
                RefreshRate=0;
            }
        }
    }
};

struct Context {
    Path root,data,game,art,prefs,config,previous,language,python;
    Str version;
    bool local=false,english=false,standalone=false,legacy=false,play=false,check=false,setup=false,inspect=false;
    int monitor=0;
    Strings options;
    Path scripts() const { return root/L"scripts/portable"; }
    Path windows() const { return root/L"scripts/windows"; }
    void paths() {
        if (local) {
            data=root/L"local";
            game=data/(english?L"spieltest-11-en":L"spieltest-11");
            art=prefs=data/L"spieltest-host";
            wchar_t path[32768];
            if (!SearchPathW(nullptr,L"python.exe",nullptr,ARRAYSIZE(path),path,nullptr))
                throw Error("Python 3 is required for local media verification.");
            python=path;
        } else {
            game=data/L"game";
            art=game/L"launcher";
            prefs=data/L"settings";
            python=root/L"tools/python/python.exe";
            if(fs::exists(game/L"media-manifest.json"))
                english=JsonObject::Parse(read(game/L"media-manifest.json")).GetNamedString(L"edition")==L"en";
        }
        Str suffix=local && english?L"-en":L"";
        config=prefs/(L"launcher"+suffix+L".json");
        previous=prefs/(L"previous"+suffix+L".json");
        language=prefs/(L"language"+suffix+L".txt");
        version=read(root/L"VERSION");
    }
    void persist(const Settings& settings,const Str& code) const {
        settings.validate();
        if(fs::exists(config)) {
            Str old;
            try { old=Settings::load(config).json(); } catch (...) {}
            if (!old.empty() && old!=settings.json()) save(previous,old);
        }
        save(config,settings.json());
        save(language,code);
    }
};
} // namespace fc
