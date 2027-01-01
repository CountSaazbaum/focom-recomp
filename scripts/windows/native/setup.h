#pragma once
#include "window.h"

namespace fc {
struct Setup : Window {
    const Strings namesOfFiles{L"Disc1",L"Disc2",L"Update"};
    bool resume;
    std::map<Str,Str> suggestions;
    explicit Setup(Context& c):Window(c,c.scripts()/L"setup.csv",740,456),
        resume(fs::exists(c.game/L"media-manifest.json")) {
        primary=L"Prepare";
        label(L"Title",24,14,422,42,heading);
        label(L"LanguageCaption",450,21,98);
        combo(L"Language",548,22,168);
        choices(L"Language",languages,lang);
        label(L"Notice",24,68,692,58,font,true);
        int y=133;
        for(auto& k:namesOfFiles) {
            label(k+L"Caption",24,y,102);
            add(k,L"EDIT",WS_TABSTOP|ES_AUTOHSCROLL,127,y,436,28);
            button(k+L"Pick",574,y-2,142,32);
            y+=46;
        }
        progressBar(24,277,692);
        label(L"Status",24,302,692,82,smallFont,true);
        button(L"Cancel",328,392,160,42);
        button(primary,500,392,216,42);
        localize();
        lock(false);
    }
    void localize() {
        SetWindowTextW(hwnd,(tr(L"Title")+L" / "+ctx.version).c_str());
        text(L"Title",tr(L"Title")); text(L"Notice",tr(resume?L"Retry":L"Notice"));
        text(L"Status",tr(L"Wait")); text(L"LanguageCaption",tr(L"Language"));
        for(auto k:{L"Language",L"Cancel",L"Prepare"}) {
            if(Str(k)!=L"Language") text(k,tr(k));
            tip(k,tr(Str(k)+L"Help"));
        }
        for(const auto& k:namesOfFiles) {
            text(k+L"Caption",tr(k)); text(k+L"Pick",tr(L"Browse"));
            for(auto suffix:{L"",L"Pick",L"Caption"}) tip(k+suffix,tr(k+L"Help"));
        }
    }
    void lock(bool on) {
        busy=on;
        for(auto& k:namesOfFiles) {
            enable(k,!on && !resume);
            enable(k+L"Pick",!on && !resume);
        }
        for(auto k:{L"Cancel",L"Prepare",L"Language"}) enable(k,!on);
    }
    void suggest(const Str& key,const Str& value) {
        if(text(key).empty() || text(key)==suggestions[key]) {
            suggestions[key]=value;
            text(key,value);
        }
    }
    void companions(const Path& first) {
        auto folder=first.parent_path();
        auto patch=folder/L"FocomUpdate1_1.exe";
        suggest(L"Update",fs::is_regular_file(patch)?patch.wstring():L"");
        static const std::wregex disc(LR"((^|[\s(\[_.-])(cd|dis[ck])[\s_.-]*0?2($|[\s)\]_.-]))",std::regex::icase);
        Strings all,same;
        for(auto& item:fs::directory_iterator(folder)) {
            auto f=item.path();
            auto ext=f.extension();
            if((_wcsicmp(ext.c_str(),L".cue") && _wcsicmp(ext.c_str(),L".iso")) ||
               !_wcsicmp(f.c_str(),first.c_str()) || !std::regex_search(f.stem().wstring(),disc) ||
               !item.is_regular_file()) continue;
            all.push_back(f);
            if(!_wcsicmp(ext.c_str(),first.extension().c_str())) same.push_back(f);
        }
        auto& candidates=same.empty()?all:same;
        suggest(L"Disc2",candidates.size()==1?candidates.front():L"");
    }
    void pick(const Str& key) {
        wchar_t file[32768]{};
        OPENFILENAMEW dialog{};
        dialog.lStructSize=sizeof(dialog); dialog.hwndOwner=hwnd;
        dialog.lpstrFile=file; dialog.nMaxFile=ARRAYSIZE(file);
        dialog.lpstrFilter=key==L"Update"?L"FocomUpdate1_1.exe\0*.exe\0":L"ISO / CUE\0*.iso;*.cue\0";
        auto title=tr(key); dialog.lpstrTitle=title.c_str();
        dialog.Flags=OFN_FILEMUSTEXIST|OFN_PATHMUSTEXIST|OFN_NOCHANGEDIR|OFN_EXPLORER;
        if(GetOpenFileNameW(&dialog)) {
            text(key,file);
            suggestions.erase(key);
            if(key==L"Disc1") try {companions(file);} catch(const fs::filesystem_error&) {}
        }
    }
    Str failure(Str detail) {
        for(auto& key:namesOfFiles) {
            Str lower=key;
            CharLowerBuffW(lower.data(),static_cast<DWORD>(lower.size()));
            if(detail.find(L"wrong-input "+lower+L" ")!=Str::npos) return tr(key+L"Help");
        }
        if(detail.find(L"Setup failed: ")==0) detail.erase(0,14);
        for(auto& [key,values]:labels.rows) if(key.find(L"Failure")==0 && values[1]==detail) return tr(key);
        return detail.substr(0,240);
    }
    void prepare() {
        Strings args{L"-I",L"-B",ctx.scripts()/L"prepare.py",L"--prepare",L"--data",ctx.data};
        if(!resume) for(auto key:namesOfFiles) {
            auto value=trim(text(key));
            if(value.size()>1 && value.front()==L'"' && value.back()==L'"') value=value.substr(1,value.size()-2);
            std::error_code ec;
            if(!fs::is_regular_file(Path(value),ec)) {text(L"Status",tr(key+L"Help"));return;}
            CharLowerBuffW(key.data(),static_cast<DWORD>(key.size()));
            args.push_back(L"--"+key+L"="+value);
        }
        lock(true);
        progress(0);
        text(L"Status",tr(L"Wait"));
        try {
            save(ctx.language,locales[lang]);
            auto begin=GetTickCount64();
            auto result=run(ctx.root,ctx.python,args,[&](const Str& line){
                std::wistringstream stream(line);
                Str key,detail;
                double ratio;
                if(stream>>key>>ratio && key==L"progress") {
                    std::getline(stream,detail);
                    int pct=int(100*std::clamp(ratio,0.,1.));
                    progress(pct);
                    text(L"Status",tr(L"Wait")+L"\r\n"+to_wstring((GetTickCount64()-begin)/1000)+
                        L" s    "+to_wstring(pct)+L"%   "+detail);
                }
            },L"",hwnd);
            if(!result.code) accept();
            else text(L"Status",tr(L"Error")+L"\r\n"+failure(result.text.substr(result.text.rfind(L'\n')+1)));
        } catch(...) {text(L"Status",tr(L"StartError"));}
        lock(false);
    }
    void action(const Str& key,int event) override {
        if(key==L"Language" && event==CBN_SELCHANGE) {lang=selected(key);localize();}
        if(event!=BN_CLICKED) return;
        if(key==L"Cancel") cancel();
        if(key==primary) prepare();
        for(auto& k:namesOfFiles) if(key==k+L"Pick") pick(k);
    }
};
} // namespace fc
