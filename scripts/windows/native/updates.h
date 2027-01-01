#pragma once
#include "window.h"

namespace fc {
struct Updates : Window {
    bool backups,account=false;
    Str operation,version;
    Updates(Context& c,HWND owner,int language,bool list):Window(c,c.scripts()/L"update_ui.csv",620,338,owner),backups(list) {
        lang=language;
        primary=L"Action";
        auto title=tr(list?L"Backups":L"Title");
        SetWindowTextW(hwnd,title.c_str());
        label(L"Title",24,15,570,40,heading);
        text(L"Title",title);
        label(L"Message",24,65,568,118,font,true);
        combo(L"List",24,185,572);
        tip(L"List",tr(L"ListHelp"));
        progressBar(24,234,572);
        button(L"Close",204,270,156,42);
        text(L"Close",tr(L"Close")); tip(L"Close",tr(L"CloseHelp"));
        button(primary,372,270,224,42);
        ShowWindow(at(L"List"),SW_HIDE);
        operationIs(L"");
    }
    void operationIs(const Str& key) {
        operation=key;
        if(!key.empty()) {text(primary,tr(key));tip(primary,tr(key+L"Help"));}
        ShowWindow(at(primary),key.empty()?SW_HIDE:SW_SHOW);
    }
    void reply(const JsonObject& j) {
        Str message=tr(L"UpdateFailed");
        if(j.HasKey(L"error")) {
            Str error(j.GetNamedString(L"error"));
            if(error==L"SignIn") {
                message=tr(account?L"NoAccess":L"SignIn");
                if(!account) operationIs(L"Account");
            } else if(labels.rows.count(error)) message=tr(error);
        } else if(j.GetNamedBoolean(L"restart",false)) {
            accept();return;
        } else if(j.HasKey(L"backups")) {
            Strings ids;
            for(auto item:j.GetNamedArray(L"backups")) ids.emplace_back(item.GetString());
            message=tr(ids.empty()?L"NoBackups":L"Saved");
            if(!ids.empty()) {
                choices(L"List",ids);
                ShowWindow(at(L"List"),SW_SHOW);
                operationIs(L"Remove");
            }
        } else if(j.HasKey(L"current")) {
            message=format(tr(L"Current"),Str(j.GetNamedString(L"current")),Str(j.GetNamedString(L"head")))+L"\r\n";
            if(j.HasKey(L"ahead") && j.GetNamedValue(L"ahead").ValueType()==JsonValueType::Number)
                message+=format(tr(L"Commits"),to_wstring(int(j.GetNamedNumber(L"ahead"))));
            else message+=tr(L"Unknown");
            message+=L"\r\n\r\n";
            if(j.HasKey(L"update") && j.GetNamedValue(L"update").ValueType()==JsonValueType::String) {
                version=Str(j.GetNamedString(L"update"));
                message+=format(tr(L"Available"),version);operationIs(L"Install");
            } else message+=tr(j.GetNamedBoolean(L"incomplete",false)?L"Incomplete":L"NoRelease");
        } else if(j.GetNamedBoolean(L"ok",false)) message=tr(L"Removed");
        text(L"Message",message);
    }
    void request(Strings args) {
        busy=true;
        enable(L"Close",false);
        operationIs(L"");
        ShowWindow(at(L"List"),SW_HIDE);
        text(L"Message",tr(args.front()==L"--stage"?L"Downloading":L"Checking"));
        progress(0);
        args.insert(args.begin(),{L"-I",L"-B",(ctx.scripts()/L"update_install.py").wstring()});
        if(account) args.push_back(L"--account");
        try {
            Str answer;
            auto result=run(ctx.root,ctx.python,args,[&](const Str& line){
                std::wistringstream stream(line);
                Str key,stage;
                int pct;
                if(stream>>key>>stage>>pct && key==L"progress" && labels.rows.count(stage)) {
                    progress(pct);
                    text(L"Message",tr(stage)+L"   "+to_wstring(pct)+L"%");
                }
                if(!line.empty() && line.front()==L'{') answer=line;
            },L"",hwnd);
            if(result.code) throw Error("Update failed.");
            reply(JsonObject::Parse(answer));
        } catch(...) {text(L"Message",tr(L"UpdateFailed"));}
        enable(L"Close",true);
        busy=false;
    }
    void opened() override {request({backups?L"--backups":L"--check"});}
    void action(const Str& key,int event) override {
        if(event!=BN_CLICKED) return;
        if(key==L"Close") cancel();
        if(key!=primary) return;
        if(operation==L"Account") {account=true; request({L"--check"});}
        else if(operation==L"Install") request({L"--stage",version,L"--monitor",to_wstring(ctx.monitor)});
        else if(operation==L"Remove") {
            auto id=text(L"List");
            if(!id.empty() && MessageBoxW(hwnd,format(tr(L"Confirm"),id).c_str(),tr(L"Backups").c_str(),
                MB_YESNO|MB_ICONWARNING|MB_DEFBUTTON2)==IDYES) request({L"--discard",id,L"--confirm",id});
        }
    }
};
} // namespace fc
