// Run the actual Win32 controls off screen. Only disposable profile files are touched.
#include "../scripts/windows/native/main.h"
#include <cassert>
#include <iostream>

using namespace fc;

static void inspect(const Window& form) {
    RECT bounds;
    GetClientRect(form.hwnd,&bounds);
    for(auto& [key,h]:form.controls) {
        RECT r;
        GetWindowRect(h,&r);
        MapWindowPoints(nullptr,form.hwnd,reinterpret_cast<POINT*>(&r),2);
        if(r.left<0 || r.top<0 || r.right>bounds.right || r.bottom>bounds.bottom)
            throw Error("Control outside window: "+utf8(key));
        if((GetWindowLongPtrW(h,GWL_STYLE)&WS_TABSTOP) && (GetWindowLongPtrW(h,GWL_STYLE)&WS_VISIBLE) &&
           (!form.tips.count(h) || form.tips.at(h).empty())) throw Error("Missing tooltip: "+utf8(key));
    }
}
static void test(const Path& root,const Path& scratch) {
    Context c;
    c.root=root;
    c.data=scratch;
    c.standalone=true;
    c.monitor=2;
    c.inspect=true;
    c.setup=true;
    c.paths();
    if(screen(2).primary) throw Error("DISPLAY2 must be secondary.");
    fs::create_directories(scratch);
    {
        Setup form(c);
        for(int i=0;i<5;++i) {
            form.lang=i; form.localize(); inspect(form);
            assert(form.failure(L"wrong-input disc1 bad")==form.tr(L"Disc1Help"));
        }
        save(scratch/L"Demo (Disc 2).cue",L"");
        save(scratch/L"Demo (Disc 2).iso",L"");
        save(scratch/L"FocomUpdate1_1.exe",L"");
        form.companions(scratch/L"Demo (Disc 1).cue");
        assert(form.text(L"Disc2")== (scratch/L"Demo (Disc 2).cue").wstring());
        assert(form.text(L"Update")== (scratch/L"FocomUpdate1_1.exe").wstring());
        form.text(L"Disc2",L"manual");
        form.companions(scratch/L"Demo (Disc 1).iso");
        assert(form.text(L"Disc2")==L"manual");
        form.prepare();
        assert(form.text(L"Status")==form.tr(L"Disc1Help"));
    }
    c.setup=false;
    Settings o;
    o.PlaytestMonitor=2;
    o.GameResolution=L"1366x768";
    o.SkipIntro=false; o.AudioThread=true; o.ExpandedHud=true;
    o.Msaa=4; o.Anisotropy=16;
    c.persist(o,L"en");
    assert(Settings::load(c.config).json()==o.json());
    {
        Launcher form(c);
        assert(form.collect().json()==o.json());
        for(int i=0;i<5;++i) {
            form.select(L"Language",i);
            form.action(L"Language",CBN_SELCHANGE);
            inspect(form);
            assert(form.collect().json()==o.json());
            assert(form.text(L"Start")==form.tr(L"Start"));
            Updates update(c,form.hwnd,i,false);
            update.reply(JsonObject::Parse(LR"({"current":"v1.1.1.0","head":"abcdef","ahead":3,"update":"v1.1.2.0"})"));
            assert(update.operation==L"Install");
            inspect(update);
            update.reply(JsonObject::Parse(LR"({"backups":["test"]})"));
            assert(update.operation==L"Remove");
            inspect(update);
        }
        for(int i=0;i<int(sizes.size());++i) {
            form.select(L"Resolution",i);
            form.action(L"Resolution",CBN_SELCHANGE);
            assert(form.collect().GameResolution==sizes[i]);
        }
        form.apply(o);
        for(int i=0;i<6;++i) {
            form.select(L"AntiAliasing",i);
            auto settings=form.collect();
            settings.validate();
            assert(settings.GlWindowScale==(i<4?1:i-2));
            assert(settings.Msaa==(i<4?1<<i:1));
        }
        form.apply(o);
        form.select(L"Resolution",2);
        form.action(L"Resolution",CBN_SELCHANGE);
        form.select(L"Renderer",1);
        form.action(L"Renderer",CBN_SELCHANGE);
        auto soft=form.collect();
        soft.validate();
        assert(!soft.OpenGl && soft.Msaa==1 && soft.Anisotropy==1);
        form.submit();
        assert(form.accepted && Settings::load(c.previous).json()==o.json());
        assert(Settings::load(c.config).json()==soft.json());
    }
    {
        Launcher form(c);
        form.action(L"Restore",BN_CLICKED);
        assert(form.collect().json()==o.json());
        form.action(L"Reset",BN_CLICKED);
        assert(form.collect().PlaytestMonitor==screen(0).id);
        form.cancel();
        assert(!form.accepted && !Settings::load(c.config).OpenGl);
    }
    o.PlaytestMonitor=9999; o.RefreshRate=120; o.Fullscreen=true;
    o.resolve();
    assert(o.PlaytestMonitor==screen(0).id && !o.RefreshRate);
    save(c.config,L"{}");
    {
        Launcher form(c);
        assert(form.text(L"Status")==form.tr(L"Invalid"));
    }
    assert(read(c.config)==L"{}");
}
int wmain(int argc,wchar_t** argv) {
    if(argc!=3 || fs::exists(argv[2])) return 2;
    try {
        Runtime rt;
        test(argv[1],argv[2]);
    } catch(const std::exception& e) {std::cerr<<e.what()<<'\n';return 1;}
    catch(...) {return 1;}
    std::cout<<"Win32 launcher, setup, settings and updates passed in five languages.\n";
    return 0;
}
