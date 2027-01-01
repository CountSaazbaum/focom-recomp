#pragma once
#include "updates.h"

namespace fc {
struct Launcher : Window {
    Table help;
    std::vector<Display> displays=screens();
    std::vector<int> rates;
    std::unique_ptr<Gdiplus::Bitmap> art;
    Settings chosen;
    bool restart=false;
    const Strings checks{L"WideMovies",L"Graphics",L"Audio",L"AudioThread",L"UnlimitedCommandPoints",L"ExpandedHud"};
    const Strings fields{L"Monitor",L"Renderer",L"Resolution",L"RefreshRate",L"WindowMode",L"VertexWorkers"};
    explicit Launcher(Context& c):Window(c,c.windows()/L"launcher-languages.csv",952,648),
        help(c.windows()/L"launcher-tips.csv") {
        SetWindowTextW(hwnd,(L"Force Commander  /  Recomp "+c.version).c_str());
        auto bmp=c.art/L"FOCOMG.BMP";
        if(fs::is_regular_file(bmp) && sha256(bmp)==L"259BAECDE233FE1D82CD5ED7B2D34F7B9D8CDDB64A9EDB825DF14AD84F23B999") {
            art.reset(Gdiplus::Bitmap::FromFile(bmp.c_str()));
            if(!art || art->GetLastStatus()!=Gdiplus::Ok) art.reset();
        }
        toggle(L"EnableDebugger",24,461,140);
        toggle(L"SkipIntro",170,461,204);
        toggle(L"ShowFps",382,461,150);
        label(L"AntiAliasingCaption",24,498,124,26,smallFont);
        combo(L"AntiAliasing",148,498,105);
        label(L"AfCaption",268,498,173,26,smallFont);
        combo(L"Anisotropy",441,498,91);
        label(L"LanguageCaption",24,537,216);
        combo(L"Language",240,537,292);
        choices(L"Language",languages,lang);
        label(L"Status",24,580,508,52,smallFont,true);
        label(L"Heading",562,16,365,40,heading);
        for(int i=0;i<6;++i) {
            auto k=fields[i];
            int y=i==5?440:67+i*38;
            label(k+L"Caption",562,y,148,26,smallFont);
            combo(k,710,y,218);
        }
        label(L"Raster",562,253,240,26,smallFont);
        toggle(L"VSync",819,253,105);
        text(L"VSync",L"&VSync");
        for(int i=0;i<6;++i) toggle(checks[i],562,282+i*25,366);
        button(L"Reset",562,478,170,37);
        button(L"Restore",742,478,186,37);
        button(L"Cancel",562,526,147,44);
        button(L"Start",719,526,209,44);
        if(c.local) toggle(L"LegacySaves",562,589,366);
        if(c.standalone) {
            button(L"CheckUpdates",562,582,232,37);
            button(L"Backups",804,582,124,37);
        }
        Strings resolutions;
        for(auto& size:sizes) {
            Size s(size);
            resolutions.push_back(s.text()+L"   ·   "+s.aspect());
        }
        choices(L"Resolution",resolutions);
        Settings settings;
        bool invalid=false;
        if(fs::exists(c.config)) try {settings=Settings::load(c.config);} catch(...) {invalid=true;}
        localize(settings);
        if(invalid) text(L"Status",tr(L"Invalid"));
        auto update=env(L"FOCOM_UPDATE_RESULT");
        if(c.standalone && (update==L"UpdateDone" || update==L"UpdateFailed")) {
            text(L"Status",Table(c.scripts()/L"update_ui.csv").get(update,lang));
            set(L"FOCOM_UPDATE_RESULT",L"");
        }
    }
    void paint(HDC dc) override {
        RECT r{px(24),px(24),px(532),px(450)};
        if(art) {
            Gdiplus::Graphics g(dc);
            g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
            g.DrawImage(art.get(),Gdiplus::Rect(r.left,r.top,px(508),px(426)),0,0,508,426,Gdiplus::UnitPixel);
        } else {
            FillRect(dc,&r,field);
            SelectObject(dc,heading);
            SetBkMode(dc,TRANSPARENT); SetTextColor(dc,gold);
            DrawTextW(dc,L"FORCE COMMANDER",-1,&r,DT_SINGLELINE|DT_CENTER|DT_VCENTER);
        }
    }
    void sound(const Str& key) override {
        if(ctx.inspect) return;
        auto file=ctx.art/L"launcher-sounds"/(key+L".WAV");
        if(fs::is_regular_file(file))
            PlaySoundW(file.c_str(),nullptr,SND_FILENAME|SND_NODEFAULT|(key==L"BACK"?SND_SYNC:SND_ASYNC)|
                       (key==L"HOVER"?SND_NOSTOP:0));
    }
    void opened() override {sound(L"OPEN");}
    void cancel() override {sound(L"BACK");finished=true;}
    void localize(const Settings& settings) {
        updating=true;
        for(auto& [key,h]:controls) {
            if(labels.rows.count(key)) text(key,tr(key));
            auto tipKey=key==L"AfCaption"?L"Anisotropy":key.substr(0,key.rfind(L"Caption"));
            if(help.rows.count(tipKey)) tip(key,help.get(tipKey,lang));
        }
        choices(L"AntiAliasing",{tr(L"Off"),L"MSAA 2×",L"MSAA 4×",L"MSAA 8×",L"SSAA 4×",L"SSAA 9×"});
        choices(L"Anisotropy",{tr(L"Off"),L"2 ×",L"4 ×",L"8 ×",L"16 ×"});
        choices(L"Renderer",{L"OpenGL 4.0",tr(L"Software")});
        choices(L"WindowMode",{tr(L"Fit"),tr(L"Original"),tr(L"Borderless")});
        Strings counts{tr(L"Auto"),tr(L"Main")};
        for(int i=1;i<=4;++i) counts.push_back(to_wstring(i)+L" "+tr(i==1?L"Worker":L"Workers"));
        choices(L"VertexWorkers",counts);
        Strings targets;
        for(auto& d:displays) {
            auto r=d.bounds;
            targets.push_back(tr(L"MonitorName")+L" "+to_wstring(d.id)+L" · "+to_wstring(r.right-r.left)+
                              L" × "+to_wstring(r.bottom-r.top));
        }
        choices(L"Monitor",targets);
        enable(L"Monitor",targets.size()>1);
        enable(L"Restore",fs::is_regular_file(ctx.previous));
        apply(settings);
        updating=false;
    }
    void loadRates(int preferred=0) {
        Strings rows{tr(L"Desktop")};
        rates={0};
        int rateIndex=0;
        try {
            auto modes=displays.at(selected(L"Monitor")).modes(sizes.at(selected(L"Resolution")));
            for(auto& [hz,dm]:modes) {
                if(hz==preferred) rateIndex=int(rows.size());
                rows.push_back(to_wstring(hz)+L" Hz · "+tr(L"Full"));
                rates.push_back(hz);
            }
            if(preferred && !rateIndex) text(L"Status",tr(L"RateMissing"));
        } catch(...) {text(L"Status",tr(L"Rates"));}
        choices(L"RefreshRate",rows,rateIndex);
        enable(L"RefreshRate",rows.size()>1);
    }
    void refresh() {
        int i=selected(L"Resolution");
        bool gl=selected(L"Renderer")==0,legacy=ctx.local && checked(L"LegacySaves");
        enable(L"Renderer",i<4);
        for(auto k:{L"VSync",L"AntiAliasing",L"Anisotropy",L"VertexWorkers"}) enable(k,gl);
        if(!gl) {check(L"VSync",false);select(L"AntiAliasing",0);select(L"Anisotropy",0);}
        for(auto k:{L"AudioThread",L"ExpandedHud"}) enable(k,!legacy);
        Size s(sizes.at(i));
        int aa=selected(L"AntiAliasing");
        text(L"Raster",tr(L"RasterLabel")+L"  "+s.text(aa<4?1:aa-2)+L" px");
        auto r=displays.at(selected(L"Monitor")).work;
        if(selected(L"WindowMode")==1 && (s.w>r.right-r.left-18 || s.h>r.bottom-r.top-45))
            select(L"WindowMode",0);
    }
    void apply(const Settings& o) {
        text(L"Status",tr(ctx.english?L"GameEN":L"GameDE")+L"  ·  Windows Recomp "+ctx.version);
        int i=screenIndex(displays,o.PlaytestMonitor);
        select(L"Monitor",std::max(i,0));
        select(L"Resolution",indexOf(sizes,o.GameResolution));
        select(L"Renderer",!o.OpenGl);
        select(L"WindowMode",o.Fullscreen?2:!o.FitWindow);
        select(L"AntiAliasing",o.GlWindowScale>1?o.GlWindowScale+2:int(std::log2(o.Msaa)));
        select(L"Anisotropy",int(std::log2(o.Anisotropy)));
        select(L"VertexWorkers",indexOf(workers,o.VertexWorkers));
        for(auto [key,member]:Settings::flags) if(controls.count(key)) check(key,o.*member);
        check(L"Audio",o.CameraSoundListener);
        check(L"Graphics",o.ReferenceGraphics);
        loadRates(i<0?0:o.RefreshRate);
        if(i<0) text(L"Status",tr(L"Missing"));
        refresh();
    }
    Settings collect() const {
        Settings o;
        for(auto [key,member]:Settings::flags) if(controls.count(key)) o.*member=checked(key);
        o.CameraSoundListener=checked(L"Audio");
        o.ReferenceGraphics=checked(L"Graphics");
        o.GameResolution=sizes.at(selected(L"Resolution"));
        o.VertexWorkers=workers.at(selected(L"VertexWorkers"));
        o.PlaytestMonitor=displays.at(selected(L"Monitor")).id;
        o.RefreshRate=rates.at(selected(L"RefreshRate"));
        o.OpenGl=selected(L"Renderer")==0;
        o.Fullscreen=selected(L"WindowMode")==2;
        o.FitWindow=selected(L"WindowMode")!=1;
        int aa=selected(L"AntiAliasing");
        o.GlWindowScale=aa<4?1:aa-2;
        o.Msaa=aa<4?1<<aa:1;
        o.Anisotropy=1<<selected(L"Anisotropy");
        return o;
    }
    void submit() {
        try {
            chosen=collect();
            auto d=screen(chosen.PlaytestMonitor);
            if(!EqualRect(&d.bounds,&displays.at(selected(L"Monitor")).bounds) ||
               (chosen.RefreshRate && !d.modes(chosen.GameResolution).count(chosen.RefreshRate))) {
                text(L"Status",tr(L"DisplayChanged"));return;
            }
            ctx.persist(chosen,locales.at(lang));
            ctx.legacy=ctx.local && checked(L"LegacySaves");
            sound(L"START");accept();
        } catch(...) {text(L"Status",tr(L"SaveError"));}
    }
    void action(const Str& key,int event) override {
        if(!tips.count(at(key))) return;
        bool box=key==L"AntiAliasing" || key==L"Anisotropy" || key==L"Language" || indexOf(fields,key)>=0;
        if(event!=(box?CBN_SELCHANGE:BN_CLICKED)) return;
        if(key==L"Cancel") {cancel();return;}
        if(key==L"Start") {submit();return;}
        sound(L"CLICK");
        if(key==L"Language") {lang=selected(key);localize(collect());}
        else if(key==L"Reset") apply(Settings{});
        else if(key==L"Restore") {
            try {apply(Settings::load(ctx.previous));} catch(...) {text(L"Status",tr(L"PreviousError"));}
        } else if(key==L"CheckUpdates" || key==L"Backups") {
            Updates dialog(ctx,hwnd,lang,key==L"Backups");
            EnableWindow(hwnd,FALSE);
            restart=dialog.show();
            EnableWindow(hwnd,TRUE);
            SetActiveWindow(hwnd);
            if(restart) finished=true;
        } else {
            if(key==L"Monitor" || key==L"Resolution") {
                if(selected(L"Resolution")>=4) select(L"Renderer",0);
                loadRates();
            }
            if(key==L"RefreshRate" && selected(key)>0) select(L"WindowMode",2);
            if(key==L"WindowMode" && selected(key)!=2) select(L"RefreshRate",0);
            refresh();
        }
    }
};
} // namespace fc
