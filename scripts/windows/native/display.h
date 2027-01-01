#pragma once
#include "platform.h"

namespace fc {
const Strings sizes{
    L"640x480",L"800x600",L"1024x768",L"1280x1024",L"1280x720",L"1360x768",L"1366x768",
    L"1600x900",L"1920x1080",L"2560x1440",L"3200x1800",L"3840x2160",L"1680x720",
    L"1720x720",L"2520x1080",L"3360x1440",L"3440x1440",L"3840x1600",L"5040x2160",
    L"5120x2160",L"2560x720",L"3840x1080",L"5120x1440",L"7680x2160",L"1280x800",
    L"1440x900",L"1680x1050",L"1920x1200",L"2304x1440",L"2560x1600",L"2880x1800",
    L"3072x1920",L"3840x2400",L"1080x720",L"1440x960",L"1620x1080",L"1800x1200",
    L"1920x1280",L"2160x1440",L"2256x1504",L"2400x1600",L"2496x1664",L"2736x1824",
    L"2880x1920",L"3000x2000",L"3240x2160"
};
inline int indexOf(const Strings& values, const Str& value) {
    auto it = std::find(values.begin(),values.end(),value);
    return it == values.end() ? -1 : static_cast<int>(it-values.begin());
}
struct Size {
    int w,h;
    explicit Size(const Str& s): w(std::stoi(s)),h(std::stoi(s.substr(s.find(L'x')+1))) {}
    Str text(int scale=1) const { return to_wstring(w*scale)+L" × "+to_wstring(h*scale); }
    Str aspect() const {
        if (w*9==h*32) return L"32:9";
        if (w>2*h) return L"21:9";
        if (w*3==h*4) return L"4:3";
        if (w*4==h*5) return L"5:4";
        if (w*2==h*3) return L"3:2";
        if (w*10==h*16) return L"16:10";
        return L"16:9";
    }
};
struct Display {
    int id;
    Str name;
    RECT bounds, work;
    bool primary;
    DEVMODEW current() const {
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        if (!EnumDisplaySettingsW(name.c_str(),ENUM_CURRENT_SETTINGS,&dm))
            throw Error("Display unavailable.");
        return dm;
    }
    bool change(DEVMODEW mode,bool test) const {
        mode.dmFields = DM_BITSPERPEL|DM_PELSWIDTH|DM_PELSHEIGHT|DM_DISPLAYFLAGS|DM_DISPLAYFREQUENCY;
        mode.dmDriverExtra = 0;
        return ChangeDisplaySettingsExW(name.c_str(),&mode,nullptr,test?CDS_TEST:CDS_FULLSCREEN,nullptr)
               == DISP_CHANGE_SUCCESSFUL;
    }
    std::map<int,DEVMODEW> modes(const Str& size) const {
        auto desktop = current();
        Size s(size);
        std::map<int,DEVMODEW> result;
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        for (DWORD i=0; desktop.dmDisplayFrequency>1 && EnumDisplaySettingsW(name.c_str(),i,&dm); ++i) {
            int hz = static_cast<int>(dm.dmDisplayFrequency);
            if (hz>1 && dm.dmPelsWidth==DWORD(s.w) && dm.dmPelsHeight==DWORD(s.h) &&
                dm.dmBitsPerPel==desktop.dmBitsPerPel && dm.dmDisplayOrientation==desktop.dmDisplayOrientation &&
                !(dm.dmDisplayFlags&DM_INTERLACED) && !result.count(hz) && change(dm,true)) result[hz]=dm;
        }
        return result;
    }
};
inline BOOL CALLBACK collectDisplay(HMONITOR handle,HDC,LPRECT,LPARAM ref) {
    MONITORINFOEXW info{};
    info.cbSize=sizeof(info);
    int id=0;
    if (GetMonitorInfoW(handle,&info) && swscanf_s(info.szDevice,L"\\\\.\\DISPLAY%d",&id)==1 && id>0) {
        auto& list=*reinterpret_cast<std::vector<Display>*>(ref);
        list.push_back({id,info.szDevice,info.rcMonitor,info.rcWork,(info.dwFlags&MONITORINFOF_PRIMARY)!=0});
    }
    return TRUE;
}
inline std::vector<Display> screens() {
    std::vector<Display> list;
    EnumDisplayMonitors(nullptr,nullptr,collectDisplay,reinterpret_cast<LPARAM>(&list));
    std::sort(list.begin(),list.end(),[](auto& a,auto& b){
        return a.primary!=b.primary ? a.primary : a.id<b.id;
    });
    if (list.empty() || !list.front().primary) throw Error("Windows did not report a primary display.");
    return list;
}
inline int screenIndex(const std::vector<Display>& list,int id) {
    if (!id) return 0;
    int found=-1;
    for (int i=0;i<int(list.size());++i) if (list[i].id==id) {
        if (found>=0) return -1;
        found=i;
    }
    return found;
}
inline Display screen(int id) {
    auto list=screens();
    int index=screenIndex(list,id);
    if (index<0) throw Error("Display missing or ambiguous.");
    return list[index];
}
struct ModeGuard {
    Display display;
    DEVMODEW desktop{};
    bool changed=false;
    static bool equal(const DEVMODEW& a,const DEVMODEW& b) {
        return a.dmPelsWidth==b.dmPelsWidth && a.dmPelsHeight==b.dmPelsHeight &&
               a.dmDisplayFrequency==b.dmDisplayFrequency && a.dmBitsPerPel==b.dmBitsPerPel &&
               a.dmDisplayOrientation==b.dmDisplayOrientation && a.dmDisplayFlags==b.dmDisplayFlags;
    }
    void apply(const Str& size,int hz) {
        if (!hz) return;
        auto modes=display.modes(size);
        if (!modes.count(hz)) throw Error("Selected refresh rate unavailable.");
        desktop=display.current();
        if (equal(modes.at(hz),desktop)) return;
        changed=display.change(modes.at(hz),false);
        if (!changed || !equal(display.current(),modes.at(hz))) throw Error("Cannot apply display mode.");
    }
    void restore() {
        if (changed && (!display.change(desktop,false) || !equal(display.current(),desktop)))
            throw Error("Cannot restore desktop display mode.");
        changed=false;
    }
    ~ModeGuard() { if (changed) display.change(desktop,false); }
};
} // namespace fc
