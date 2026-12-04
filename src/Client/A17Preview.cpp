#include "A17Preview.h"
#include <windows.h>
#include <shellapi.h>
#include <windowsx.h>
#include <mmsystem.h>
#include <objbase.h>
#include <algorithm>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <vector>

namespace openwsa::client {
namespace {
constexpr int width = 960, height = 540;
constexpr size_t bytes = width * height * 4;
constexpr wchar_t windowClass[] = L"OpenWsaA17PreviewWindow";
struct Frame {
    const BYTE* source;
    DWORD sequence = 0;
    std::vector<BYTE> pixels = std::vector<BYTE>(bytes);
    std::vector<BYTE> pending = std::vector<BYTE>(bytes);
    BITMAPINFO bitmap{};
};
void report(const char* action, int x=0, int y=0, int delta=0) {
    char message[96];
    const int length = std::snprintf(message, sizeof(message), "%s %d %d %d\n", action,x,y,delta);
    DWORD written;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), message, length, &written, nullptr);
}
void paint(HDC dc, const Frame& frame) {
    if (frame.sequence)
        SetDIBitsToDevice(dc,0,0,width,height,0,0,0,height,frame.pixels.data(),&frame.bitmap,DIB_RGB_COLORS);
}
LRESULT CALLBACK windowProc(HWND window, UINT msg, WPARAM wp, LPARAM lp) {
    auto frame = reinterpret_cast<Frame*>(GetWindowLongPtrW(window,GWLP_USERDATA));
    switch (msg) {
    case WM_NCCREATE:
        SetWindowLongPtrW(window,GWLP_USERDATA,reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams));
        break;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(window,&ps);
        if (frame) paint(dc,*frame);
        EndPaint(window,&ps);
        return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_LBUTTONDOWN: SetCapture(window); report("DOWN",GET_X_LPARAM(lp),GET_Y_LPARAM(lp)); return 0;
    case WM_MOUSEMOVE:
        if (GetCapture()==window) report("MOVE",GET_X_LPARAM(lp),GET_Y_LPARAM(lp));
        return 0;
    case WM_LBUTTONUP:
        if (GetCapture()==window) {
            report("UP",GET_X_LPARAM(lp),GET_Y_LPARAM(lp));
            ReleaseCapture();
        }
        return 0;
    case WM_MOUSEWHEEL: {
        POINT point{GET_X_LPARAM(lp),GET_Y_LPARAM(lp)};
        ScreenToClient(window,&point);
        report("WHEEL",point.x,point.y,GET_WHEEL_DELTA_WPARAM(wp));
        return 0;
    }
    case WM_KEYDOWN:
        if (wp==VK_ESCAPE || wp==VK_BACK) { report("BACK"); return 0; }
        break;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(window,msg,wp,lp);
}
}

int StartA17Preview() {
    wchar_t executable[32768]{};
    if (!GetModuleFileNameW(nullptr,executable,32768)) return 1;
    auto root = std::filesystem::path(executable).parent_path().parent_path();
    auto script = root / L"Tools" / L"A17" / L"start_preview.py";
    if (!std::filesystem::is_regular_file(script)) {
        MessageBoxW(nullptr,L"The A17 preview runtime is missing from Tools\\A17.",L"OpenWsa A17",MB_ICONERROR);
        return 1;
    }
    std::wstring args = L"-B \"" + script.wstring() + L"\"";
    auto result = ShellExecuteW(nullptr,L"open",L"pythonw.exe",args.c_str(),root.c_str(),SW_SHOWNORMAL);
    return reinterpret_cast<INT_PTR>(result) <= 32 ? 1 : 0;
}

int ShowA17Display(const std::wstring& vmId) {
    GUID id{};
    if (vmId.size()!=36 || FAILED(CLSIDFromString((L"{"+vmId+L"}").c_str(),&id))) return 2;
    const std::wstring name = L"Local\\OpenWsa-A17-display-"+vmId;
    HANDLE mapping = OpenFileMappingW(FILE_MAP_READ,FALSE,name.c_str());
    if (!mapping) return 3;
    auto data = static_cast<const BYTE*>(MapViewOfFile(mapping,FILE_MAP_READ,0,0,64+2*bytes));
    if (!data || std::memcmp(data,"OWSADSP1",8)!=0) {
        if (data) UnmapViewOfFile(data);
        CloseHandle(mapping);
        return 4;
    }
    Frame frame{data};
    auto& header = frame.bitmap.bmiHeader;
    header.biSize=sizeof(header); header.biWidth=width; header.biHeight=-height;
    header.biPlanes=1; header.biBitCount=32; header.biCompression=BI_RGB;
    WNDCLASSW cls{};
    cls.lpfnWndProc=windowProc; cls.hInstance=GetModuleHandleW(nullptr);
    cls.lpszClassName=windowClass; cls.hCursor=LoadCursorW(nullptr,IDC_ARROW);
    RegisterClassW(&cls);
    constexpr DWORD style=WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT bounds{0,0,width,height};
    AdjustWindowRectEx(&bounds,style,FALSE,0);
    HWND window=CreateWindowExW(0,windowClass,L"OpenWsa A17 Preview",style,
        CW_USEDEFAULT,CW_USEDEFAULT,bounds.right-bounds.left,bounds.bottom-bounds.top,
        nullptr,nullptr,cls.hInstance,&frame);
    if (window) {
        ShowWindow(window,SW_SHOWNORMAL);
        timeBeginPeriod(1);
        while (IsWindow(window)) {
            MSG message{};
            while (PeekMessageW(&message,nullptr,0,0,PM_REMOVE)) {
                TranslateMessage(&message); DispatchMessageW(&message);
            }
            if (!IsWindow(window)) break;
            if (std::memcmp(data,"OWSADSP1",8)!=0) { DestroyWindow(window); break; }
            auto serial = reinterpret_cast<const volatile DWORD*>(data+8);
            DWORD next=*serial;
            if (next && next!=frame.sequence) {
                std::memcpy(frame.pending.data(),data+64+(next&1)*bytes,bytes);
                MemoryBarrier();
                if (*serial==next) {
                    bool first=!frame.sequence;
                    frame.sequence=next; frame.pending.swap(frame.pixels);
                    HDC dc=GetDC(window); paint(dc,frame); ReleaseDC(window,dc);
                    if (first) report("READY");
                }
            }
            MsgWaitForMultipleObjectsEx(0,nullptr,2,QS_ALLINPUT,MWMO_INPUTAVAILABLE);
        }
        timeEndPeriod(1);
    }
    UnmapViewOfFile(data); CloseHandle(mapping);
    return window ? 0 : 5;
}
}
