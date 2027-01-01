#pragma once
#include "settings.h"
#include <uxtheme.h>
#pragma comment(lib,"uxtheme.lib")

namespace fc {
const Strings locales{L"de",L"en",L"es",L"fr",L"it"};
const Strings languages{L"Deutsch",L"English",L"Español",L"Français",L"Italiano"};
inline int languageFor(const Context& c) {
    Str code=c.english?L"en":L"de";
    if(c.setup) {
        wchar_t buf[LOCALE_NAME_MAX_LENGTH]{};
        GetUserDefaultLocaleName(buf,ARRAYSIZE(buf));
        code=Str(buf,2);
    }
    if(fs::is_regular_file(c.language)) code=read(c.language);
    int i=indexOf(locales,code);
    return i<0?1:i;
}
struct Table {
    std::map<Str,Strings> rows;
    explicit Table(const Path& file) {
        std::wistringstream csv(read(file));
        Str line;
        while(std::getline(csv,line)) {
            std::wistringstream row(trim(line));
            Str key,cell;
            std::getline(row,key,L'|');
            if(key.empty() || key==L"Key") continue;
            while(std::getline(row,cell,L'|')) rows[key].push_back(cell);
            if(rows[key].size()!=5) throw Error("Invalid launcher translation table.");
        }
    }
    Str get(const Str& key,int lang) const {
        auto it=rows.find(key);
        if(it==rows.end()) throw Error("Missing launcher translation: "+utf8(key));
        return it->second.at(lang);
    }
};
inline Str format(Str text,const Str& first,const Str& second=L"") {
    auto i=text.find(L"{0}");
    if(i!=Str::npos) text.replace(i,3,first);
    i=text.find(L"{1}");
    if(i!=Str::npos) text.replace(i,3,second);
    return text;
}
constexpr COLORREF bg=RGB(22,25,29), fg=RGB(242,236,219), gold=RGB(244,190,103), muted=RGB(188,196,202);

struct Window {
    Context& ctx;
    Table labels;
    int lang;
    HWND hwnd{}, tooltip{};
    HFONT font{},heading{},smallFont{};
    HBRUSH background{},field{};
    HICON icon{},tiny{};
    double scale=1;
    bool busy=false,finished=false,accepted=false,failed=false,updating=false;
    Display target;
    std::map<Str,HWND> controls;
    std::map<HWND,Str> names,tips;
    Str primary=L"Start";
    HWND hover=nullptr;
    int px(int v) const {return static_cast<int>(std::lround(scale*v));}
    Str tr(const Str& key) const {return labels.get(key,lang);}
    HWND at(const Str& key) const {return controls.at(key);}
    void text(const Str& key,const Str& val) {SetWindowTextW(at(key),val.c_str());}
    Str text(const Str& key) const {
        HWND h=at(key);
        Str value(GetWindowTextLengthW(h)+1,0);
        value.resize(GetWindowTextW(h,value.data(),static_cast<int>(value.size())));
        return value;
    }
    void enable(const Str& key,bool on) {EnableWindow(at(key),on);}
    bool checked(const Str& key) const {return Button_GetCheck(at(key))==BST_CHECKED;}
    void check(const Str& key,bool value) {Button_SetCheck(at(key),value?BST_CHECKED:BST_UNCHECKED);}
    int selected(const Str& key) const {return ComboBox_GetCurSel(at(key));}
    void select(const Str& key,int i) {ComboBox_SetCurSel(at(key),i);}
    void choices(const Str& key,const Strings& items,int current=0) {
        HWND h=at(key);
        SendMessageW(h,WM_SETREDRAW,FALSE,0);
        ComboBox_ResetContent(h);
        for(auto& s:items) ComboBox_AddString(h,s.c_str());
        select(key,current);
        SendMessageW(h,WM_SETREDRAW,TRUE,0);
        InvalidateRect(h,nullptr,TRUE);
    }
    void tip(const Str& key,const Str& value) {
        HWND h=at(key);
        bool exists=tips.count(h)!=0;
        tips[h]=value;
        TOOLINFOW t{};
        t.cbSize=sizeof(t); t.uFlags=TTF_IDISHWND|TTF_SUBCLASS; t.hwnd=hwnd;
        t.uId=reinterpret_cast<UINT_PTR>(h); t.lpszText=tips.at(h).data();
        SendMessageW(tooltip,exists?TTM_UPDATETIPTEXTW:TTM_ADDTOOLW,0,reinterpret_cast<LPARAM>(&t));
    }
    HWND add(const Str& name,LPCWSTR type,DWORD style,int x,int y,int w,int h,HFONT face=nullptr) {
        DWORD ex=wcscmp(type,L"EDIT")==0?WS_EX_CLIENTEDGE:0;
        HWND item=CreateWindowExW(ex,type,L"",WS_CHILD|WS_VISIBLE|style,px(x),px(y),px(w),px(h),
            hwnd,reinterpret_cast<HMENU>(100+controls.size()),GetModuleHandleW(nullptr),nullptr);
        if(!item) throw Error("Cannot create launcher control.");
        controls.emplace(name,item); names.emplace(item,name);
        SendMessageW(item,WM_SETFONT,reinterpret_cast<WPARAM>(face?face:font),TRUE);
        return item;
    }
    void label(const Str& k,int x,int y,int w,int h=26,HFONT face=nullptr,bool multiline=false) {
        add(k,L"STATIC",SS_NOTIFY|SS_NOPREFIX|(multiline?SS_LEFT:SS_CENTERIMAGE),x,y,w,h,face);
    }
    void combo(const Str& k,int x,int y,int w) {
        HWND h=add(k,L"COMBOBOX",WS_TABSTOP|CBS_DROPDOWNLIST|WS_VSCROLL|CBS_NOINTEGRALHEIGHT,x,y,w,242);
        ComboBox_SetItemHeight(h,-1,px(22));
    }
    void button(const Str& k,int x,int y,int w,int h) {
        add(k,L"BUTTON",BS_OWNERDRAW|WS_TABSTOP,x,y,w,h);
    }
    void toggle(const Str& k,int x,int y,int w) {
        HWND h=add(k,L"BUTTON",BS_AUTOCHECKBOX|WS_TABSTOP,x,y,w,25);
        SetWindowTheme(h,L"",L"");
    }
    void progressBar(int x,int y,int w) {add(L"Progress",PROGRESS_CLASSW,PBS_SMOOTH,x,y,w,12);}
    void progress(int value) {SendMessageW(at(L"Progress"),PBM_SETPOS,std::clamp(value,0,100),0);}
    Window(Context& c,const Path& file,int width,int height,HWND owner=nullptr):
        ctx(c),labels(file),lang(languageFor(c)),target(screen(c.monitor)) {
        auto area=target.work;
        scale=std::min({1.45,double(area.right-area.left-24)/width,double(area.bottom-area.top-34)/height});
        if(scale<0.7) throw Error("Display work area too small.");
        WNDCLASSW wc{};
        wc.lpfnWndProc=dispatch; wc.hInstance=GetModuleHandleW(nullptr);
        wc.hCursor=LoadCursorW(nullptr,IDC_ARROW);
        wc.style=CS_DROPSHADOW; wc.lpszClassName=L"FoComNativeLauncher";
        if(!RegisterClassW(&wc) && GetLastError()!=ERROR_CLASS_ALREADY_EXISTS) throw Error("Cannot register launcher.");
        auto makeFont=[&](int size,int weight){
            return CreateFontW(-px(size),0,0,0,weight,FALSE,FALSE,FALSE,DEFAULT_CHARSET,OUT_DEFAULT_PRECIS,
                               CLIP_DEFAULT_PRECIS,CLEARTYPE_QUALITY,DEFAULT_PITCH,L"Segoe UI");
        };
        font=makeFont(15,FW_NORMAL); smallFont=makeFont(14,FW_NORMAL); heading=makeFont(24,FW_SEMIBOLD);
        background=CreateSolidBrush(bg); field=CreateSolidBrush(RGB(47,54,62));
        int w=px(width),h=px(height);
        hwnd=CreateWindowExW(owner?WS_EX_DLGMODALFRAME:WS_EX_APPWINDOW,wc.lpszClassName,L"FoCom Recomp",
            WS_POPUP|WS_CLIPCHILDREN|WS_SYSMENU|WS_MINIMIZEBOX,(area.left+area.right-w)/2,(area.top+area.bottom-h)/2,
            w,h,owner,nullptr,wc.hInstance,nullptr);
        if(!hwnd) throw Error("Cannot create launcher.");
        SetWindowLongPtrW(hwnd,GWLP_USERDATA,reinterpret_cast<LONG_PTR>(this));
        auto image=ctx.game/L"Focom.exe";
        if(!ctx.setup && fs::is_regular_file(image) && ExtractIconExW(image.c_str(),0,&icon,&tiny,1)) {
            SendMessageW(hwnd,WM_SETICON,ICON_BIG,reinterpret_cast<LPARAM>(icon));
            SendMessageW(hwnd,WM_SETICON,ICON_SMALL,reinterpret_cast<LPARAM>(tiny));
        }
        tooltip=CreateWindowExW(WS_EX_TOPMOST,TOOLTIPS_CLASSW,nullptr,WS_POPUP|TTS_ALWAYSTIP|TTS_NOPREFIX,
                                 0,0,0,0,hwnd,nullptr,wc.hInstance,nullptr);
        SendMessageW(tooltip,TTM_SETMAXTIPWIDTH,0,px(345));
        SendMessageW(tooltip,TTM_SETDELAYTIME,TTDT_INITIAL,350);
    }
    virtual ~Window() {
        SetWindowLongPtrW(hwnd,GWLP_USERDATA,0);
        DestroyWindow(hwnd);
        for(auto f:{font,smallFont,heading}) DeleteObject(f);
        DeleteObject(background); DeleteObject(field);
        if(icon) DestroyIcon(icon);
        if(tiny) DestroyIcon(tiny);
    }
    virtual void action(const Str&,int) {}
    virtual void paint(HDC) {}
    virtual void sound(const Str&) {}
    virtual void opened() {}
    virtual void cancel() {finished=true;}
    void accept() {finished=accepted=true;}
    void draw(const DRAWITEMSTRUCT& item) {
        const auto& key=names.at(item.hwndItem);
        const bool disabled=(item.itemState&ODS_DISABLED)!=0, main=key==primary && !disabled;
        bool hot=hover==item.hwndItem && !disabled;
        COLORREF fill=main?(hot?RGB(255,209,127):gold):(hot?RGB(66,75,85):RGB(42,47,53));
        SetDCBrushColor(item.hDC,fill);
        auto rect=item.rcItem;
        FillRect(item.hDC,&rect,static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
        SetDCBrushColor(item.hDC,main?gold:RGB(92,99,106));
        FrameRect(item.hDC,&rect,static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
        SetBkMode(item.hDC,TRANSPARENT);
        SetTextColor(item.hDC,disabled?RGB(138,144,151):main?bg:fg);
        SelectObject(item.hDC,font);
        if(item.itemState&ODS_SELECTED) OffsetRect(&rect,1,1);
        DrawTextW(item.hDC,text(key).c_str(),-1,&rect,DT_CENTER|DT_VCENTER|DT_SINGLELINE);
        if(item.itemState&ODS_FOCUS) {InflateRect(&rect,-3,-3);DrawFocusRect(item.hDC,&rect);}
    }
    static LRESULT CALLBACK dispatch(HWND h,UINT msg,WPARAM wp,LPARAM lp) {
        auto self=reinterpret_cast<Window*>(GetWindowLongPtrW(h,GWLP_USERDATA));
        if(self) try {return self->message(msg,wp,lp);}
        catch(...) {self->failed=true; self->finished=true;return 0;}
        return DefWindowProcW(h,msg,wp,lp);
    }
    LRESULT message(UINT msg,WPARAM wp,LPARAM lp) {
        switch(msg) {
        case WM_CLOSE: if(!busy) cancel(); return 0;
        case WM_ERASEBKGND:return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            auto dc=BeginPaint(hwnd,&ps);
            FillRect(dc,&ps.rcPaint,background);
            paint(dc);
            EndPaint(hwnd,&ps);
            return 0;
        }
        case WM_DRAWITEM:
            if(wp && names.count(reinterpret_cast<DRAWITEMSTRUCT*>(lp)->hwndItem)){
                draw(*reinterpret_cast<DRAWITEMSTRUCT*>(lp));return TRUE;
            }
            break;
        case WM_CTLCOLORBTN: case WM_CTLCOLORSTATIC: case WM_CTLCOLOREDIT: case WM_CTLCOLORLISTBOX: {
            HDC dc=reinterpret_cast<HDC>(wp);
            HWND control=reinterpret_cast<HWND>(lp);
            Str name=names.count(control)?names.at(control):L"";
            bool input=msg==WM_CTLCOLOREDIT || msg==WM_CTLCOLORLISTBOX;
            SetTextColor(dc,name==L"Heading" || name==L"Title"?gold:
                name==L"Status" || name==L"Raster"?muted:fg);
            SetBkColor(dc,input?RGB(47,54,62):bg);
            return reinterpret_cast<LRESULT>(input?field:background);
        }
        case WM_COMMAND: {
            if(updating || busy) return 0;
            HWND sender=reinterpret_cast<HWND>(lp);
            if(LOWORD(wp)==IDCANCEL) {cancel();return 0;}
            if(LOWORD(wp)==IDOK) {
                if(controls.count(primary) && IsWindowEnabled(at(primary)) && IsWindowVisible(at(primary)))
                    action(primary,0);
                return 0;
            }
            if(names.count(sender)) action(names.at(sender),HIWORD(wp));
            return 0;
        }
        case WM_TIMER:
            if(!busy && !IsIconic(hwnd)) {
                auto now=screen(target.id);
                if(!EqualRect(&now.bounds,&target.bounds)) cancel();
            }
            return 0;
        }
        return DefWindowProcW(hwnd,msg,wp,lp);
    }
    bool show() {
        ShowWindow(hwnd,SW_SHOWNORMAL);
        UpdateWindow(hwnd);
        SetForegroundWindow(hwnd);
        SetTimer(hwnd,1,750,nullptr);
        opened();
        MSG msg{};
        while(!finished && GetMessageW(&msg,nullptr,0,0)>0) {
            if(msg.message==WM_MOUSEMOVE && hover!=msg.hwnd) {
                if(hover && names.count(hover)) InvalidateRect(hover,nullptr,FALSE);
                hover=msg.hwnd;
                if(names.count(hover) && tips.count(hover) && (GetWindowLongPtrW(hover,GWL_STYLE)&WS_TABSTOP)) {
                    InvalidateRect(hover,nullptr,FALSE); sound(L"HOVER");
                }
            }
            if(!IsDialogMessageW(hwnd,&msg)) {TranslateMessage(&msg);DispatchMessageW(&msg);}
        }
        ShowWindow(hwnd,SW_HIDE);
        if(failed) throw Error("Launcher could not complete the selected action.");
        return accepted;
    }
};
} // namespace fc
