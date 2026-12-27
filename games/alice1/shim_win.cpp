// The Win32 functions Alice imports beyond the shared layer's (platform/win32): one window the size of the
// screen whose messages are few (made, active, and the keys a test types), the display and its one mode, the
// controller (XInput), time, and the rest answered as a machine without network, joystick, MIDI or registry.
#include <sys/stat.h>
#include <time.h>

#include <cmath>
#include <cstdio>
#include <deque>
#include <map>
#include <mutex>

#include "host.h"
#include "macho.h"
#include "port.h"
#include "scimitar/guest_heap.h"
#include "win32.h"

namespace scimitar::imports {
using namespace scimitar::win32;
void imp_kernel32_GetModuleHandleA(Context& c);

namespace {
constexpr uint32_t kWindow = 0x10100, kDc = 0x10200;
constexpr uint32_t WM_CREATE = 1, WM_ACTIVATE = 6;

struct Msg { uint32_t hwnd, msg, wparam, lparam; };
std::mutex g_lock;
std::deque<Msg> g_queue;
std::map<std::string, uint32_t> g_classes;  // class name -> window procedure
std::map<uint32_t, uint32_t> g_windows;     // window -> window procedure
uint32_t g_next_window = kWindow;

uint32_t now_ms() {
    static const timespec start = [] { timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t; }();
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    // Starts a minute in: the engine treats time 0 as "not set" in places.
    return 60000u + (uint32_t)((t.tv_sec - start.tv_sec) * 1000 + (t.tv_nsec - start.tv_nsec) / 1000000);
}

uint32_t send(Context& c, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
    const auto it = g_windows.find(hwnd);
    if (it == g_windows.end() || !it->second) return 0;
    const uint32_t esp = c.esp;
    c.esp = (c.esp - 64) & ~15u;
    const uint32_t r = call_guest(c, it->second, {hwnd, msg, wp, lp});
    c.esp = esp;
    return r;
}

void put_screen_rect(uint32_t r) {
    int w, h;
    port::game_size(&w, &h);
    wr(r, 0), wr(r + 4, 0), wr(r + 8, (uint32_t)w), wr(r + 12, (uint32_t)h);
}
}  // namespace
}  // namespace scimitar::imports

// A message for the game's window, from any thread (keys typed by a test).
void port::post_message(uint32_t msg, uint32_t wparam, uint32_t lparam) {
    using namespace scimitar::imports;
    std::lock_guard<std::mutex> l(g_lock);
    g_queue.push_back({kWindow, msg, wparam, lparam});
}

namespace scimitar::imports {

// ---- USER32: the window ----

W32(user32, RegisterClassA) {
    const uint32_t wc = arg(c, 0);
    g_classes[gstr(rd(wc + 36))] = rd(wc + 4);
    ret(c, 0xc001, 1);
}
// CreateWindowExA(exstyle, class, title, style, x, y, w, h, parent, menu, instance, param)
W32(user32, CreateWindowExA) {
    const uint32_t cls = arg(c, 1);
    const std::string name = cls < 0x10000 ? "" : gstr(cls);
    const auto it = g_classes.find(name);
    // The game's own window has a fixed handle; the others (the text console and its controls) are never shown.
    const bool game = name.size() > 3 && name.compare(name.size() - 3, 3, "Win") == 0;
    const uint32_t hwnd = game ? kWindow : (g_next_window += 4);
    g_windows[hwnd] = it == g_classes.end() || !game ? 0 : it->second;
    port::log("window %x of class \"%s\" %s", hwnd, name.c_str(), arg(c, 2) ? gstr(arg(c, 2)).c_str() : "");
    if (game) {
        send(c, hwnd, WM_CREATE, 0, 0);
        std::lock_guard<std::mutex> l(g_lock);
        g_queue.push_back({hwnd, WM_ACTIVATE, 1, 0});
    }
    ret(c, hwnd, 12);
}
W32(user32, DestroyWindow) {
    g_windows.erase(arg(c, 0));
    ret(c, 1, 1);
}
W32(user32, DefWindowProcA) { ret(c, 0, 4); }
W32(user32, CallWindowProcA) { ret(c, 0, 5); }
// PeekMessageA(msg, hwnd, min, max, remove)
W32(user32, PeekMessageA) {
    const uint32_t out = arg(c, 0);
    std::lock_guard<std::mutex> l(g_lock);
    if (g_queue.empty()) return ret(c, 0, 5);
    const Msg m = g_queue.front();
    if (arg(c, 4) & 1) g_queue.pop_front();
    wr(out, m.hwnd), wr(out + 4, m.msg), wr(out + 8, m.wparam), wr(out + 12, m.lparam), wr(out + 16, now_ms());
    wr(out + 20, 0), wr(out + 24, 0);
    ret(c, 1, 5);
}
W32(user32, GetMessageA) {
    const uint32_t out = arg(c, 0);
    Msg m{kWindow, 0, 0, 0};  // nothing waiting: WM_NULL, so the engine's loop goes on
    {
        std::lock_guard<std::mutex> l(g_lock);
        if (!g_queue.empty()) m = g_queue.front(), g_queue.pop_front();
    }
    wr(out, m.hwnd), wr(out + 4, m.msg), wr(out + 8, m.wparam), wr(out + 12, m.lparam), wr(out + 16, now_ms());
    wr(out + 20, 0), wr(out + 24, 0);
    ret(c, 1, 4);
}
W32(user32, TranslateMessage) { ret(c, 0, 1); }
W32(user32, DispatchMessageA) {
    const uint32_t m = arg(c, 0);
    const uint32_t r = send(c, rd(m), rd(m + 4), rd(m + 8), rd(m + 12));
    ret(c, r, 1);
}
// The engine's text console is an edit control it appends to (EM_REPLACESEL): its lines go to the log.
W32(user32, SendMessageA) {
    if (arg(c, 1) == 0xc2 && arg(c, 3)) {
        static std::string line;
        static std::mutex lock;
        std::lock_guard<std::mutex> l(lock);
        for (char ch : gstr(arg(c, 3))) {
            if (ch == '\r') continue;
            if (ch != '\n') {
                line += ch;
                continue;
            }
            std::fprintf(stderr, "game: %s\n", line.c_str());
            line.clear();
        }
    }
    ret(c, 0, 4);
}
W32(user32, PostQuitMessage) { ret(c, 0, 1); }
W32(user32, RegisterWindowMessageA) { ret(c, 0xc100, 1); }
W32(user32, ShowWindow) { ret(c, 0, 2); }
W32(user32, UpdateWindow) { ret(c, 1, 1); }
W32(user32, CloseWindow) { ret(c, 1, 1); }
W32(user32, SetFocus) { ret(c, kWindow, 1); }
W32(user32, SetForegroundWindow) { ret(c, 1, 1); }
W32(user32, SetWindowPos) { ret(c, 1, 7); }
W32(user32, SetWindowLongA) { ret(c, 0, 3); }
W32(user32, GetWindowLongA) { ret(c, 0, 2); }
W32(user32, SetWindowTextA) {
    if (arg(c, 1)) port::log("window %x says: %s", arg(c, 0), gstr(arg(c, 1)).c_str());
    ret(c, 1, 2);
}
W32(user32, GetWindowTextA) { ret(c, 0, 3); }
W32(user32, AdjustWindowRect) { ret(c, 1, 3); }
W32(user32, GetWindowRect) { put_screen_rect(arg(c, 1)), ret(c, 1, 2); }
W32(user32, GetDesktopWindow) { ret(c, 0x10010, 0); }
W32(user32, FindWindowExA) { ret(c, 0, 4); }
W32(user32, InvalidateRect) { ret(c, 1, 3); }
W32(user32, GetUpdateRect) { ret(c, 0, 3); }
W32(user32, BeginPaint) { ret(c, kDc, 2); }
W32(user32, EndPaint) { ret(c, 1, 2); }
W32(user32, SetTimer) { ret(c, 1, 4); }
W32(user32, UnregisterHotKey) { ret(c, 1, 2); }
W32(user32, LoadIconA) { ret(c, 0x10020, 2); }
W32(user32, LoadCursorA) { ret(c, 0x10030, 2); }
W32(user32, LoadBitmapA) { ret(c, 0, 2); }
W32(user32, MessageBoxA) {
    port::log("message box \"%s\": %s", gstr(arg(c, 2)).c_str(), gstr(arg(c, 1)).c_str());
    ret(c, 1, 4);
}
W32(user32, SystemParametersInfoA) { ret(c, 0, 4); }

// The mouse: there is none. The pointer is wherever the engine last put it, so it never moves by itself; the
// first few readings push it far down and right, which parks the menus' arrow outside the picture, over nothing.
uint32_t g_cursor[2];
int g_push = 8;
W32(user32, GetCursorPos) {
    const uint32_t push = g_push > 0 ? 4000 : 0;
    if (g_push > 0) g_push--;
    wr(arg(c, 0), g_cursor[0] + push), wr(arg(c, 0) + 4, g_cursor[1] + push), ret(c, 1, 1);
}
W32(user32, SetCursorPos) { g_cursor[0] = arg(c, 0), g_cursor[1] = arg(c, 1), ret(c, 1, 2); }
W32(user32, ShowCursor) { ret(c, arg(c, 0) ? 0 : 0xffffffffu, 1); }
W32(user32, ClipCursor) { ret(c, 1, 1); }
W32(user32, SetCapture) { ret(c, 0, 1); }
W32(user32, ReleaseCapture) { ret(c, 1, 0); }

W32(user32, OpenClipboard) { ret(c, 0, 1); }
W32(user32, CloseClipboard) { ret(c, 1, 0); }
W32(user32, EmptyClipboard) { ret(c, 1, 0); }
W32(user32, GetClipboardData) { ret(c, 0, 1); }
W32(user32, SetClipboardData) { ret(c, 0, 2); }

// ---- the display: one mode, the screen's ----

W32(user32, GetSystemMetrics) {
    int w, h;
    port::game_size(&w, &h);
    const uint32_t i = arg(c, 0);
    ret(c, i == 0 ? (uint32_t)w : i == 1 ? (uint32_t)h : 0, 1);
}
// EnumDisplaySettingsA(device, mode number, DEVMODEA*)
W32(user32, EnumDisplaySettingsA) {
    const uint32_t i = arg(c, 1), dm = arg(c, 2);
    if (i != 0 && i != 0xffffffffu) return ret(c, 0, 3);
    int w, h;
    port::game_size(&w, &h);
    wr16(dm + 36, 156);
    wr(dm + 40, 0x5c0000);  // bits per pixel, width, height, frequency
    wr(dm + 104, 32), wr(dm + 108, (uint32_t)w), wr(dm + 112, (uint32_t)h), wr(dm + 116, 0), wr(dm + 120, 60);
    ret(c, 1, 3);
}
W32(user32, ChangeDisplaySettingsA) { ret(c, 0, 2); }
W32(user32, GetDC) { ret(c, kDc, 1); }
W32(user32, ReleaseDC) { ret(c, 1, 2); }

W32(gdi32, GetDeviceCaps) {
    int w, h;
    port::game_size(&w, &h);
    switch (arg(c, 1)) {
    case 8: return ret(c, (uint32_t)w, 2);
    case 10: return ret(c, (uint32_t)h, 2);
    case 12: return ret(c, 32, 2);
    case 14: return ret(c, 1, 2);
    case 116: return ret(c, 60, 2);
    }
    ret(c, 0, 2);
}
// DescribePixelFormat(dc, number, size, PIXELFORMATDESCRIPTOR*): one format, 32-bit colour, 24-bit depth, 8-bit stencil.
void describe_pixel_format(uint32_t p) {
    if (!p) return;
    std::memset(gptr(p), 0, 40);
    wr16(p, 40), wr16(p + 2, 1);
    wr(p + 4, 0x25);  // double buffer, draw to window, OpenGL
    const uint8_t bytes[] = {0, 32, 8, 16, 8, 8, 8, 0, 8, 24, 0, 0, 0, 0, 0, 24, 8, 0, 0};
    std::memcpy(gptr(p + 8), bytes, sizeof bytes);
}
W32(gdi32, DescribePixelFormat) { describe_pixel_format(arg(c, 3)), ret(c, 1, 4); }
W32(gdi32, SetPixelFormat) { ret(c, 1, 3); }
W32(gdi32, SwapBuffers) { port::gl_swap(), ret(c, 1, 1); }
// No gamma ramp: the renderer then brightens its textures itself instead of counting on the display.
W32(gdi32, GetDeviceGammaRamp) { ret(c, 0, 2); }
W32(gdi32, SetDeviceGammaRamp) { ret(c, 0, 2); }
W32(gdi32, BitBlt) { ret(c, 1, 9); }
W32(gdi32, CreateCompatibleDC) { ret(c, kDc + 4, 1); }
W32(gdi32, DeleteDC) { ret(c, 1, 1); }
W32(gdi32, CreateFontA) { ret(c, 0x10300, 14); }
W32(gdi32, CreateSolidBrush) { ret(c, 0x10304, 1); }
W32(gdi32, SelectObject) { ret(c, 0, 2); }
W32(gdi32, SetBkColor) { ret(c, 0, 2); }
W32(gdi32, SetTextColor) { ret(c, 0, 2); }

// ---- the controller ----

// XInputGetState(user, XINPUT_STATE*): the first controller is the host's.
W32(xinput1_3, XInputGetState) {
    const uint32_t user = arg(c, 0), s = arg(c, 1);
    const host::Pad p = host::pad();
    if (user != 0 || !p.connected) return ret(c, 1167, 2);  // ERROR_DEVICE_NOT_CONNECTED
    static const uint16_t kBits[15] = {0x1000, 0x2000, 0x4000, 0x8000, 0x20, 0, 0x10, 0x40, 0x80, 0x100, 0x200, 1, 2, 4, 8};
    uint16_t buttons = 0;
    for (int k = 0; k < 15; k++)
        if (p.buttons >> k & 1) buttons |= kBits[k];
    static uint32_t packet = 0;
    static host::Pad last;
    if (std::memcmp(&last.buttons, &p.buttons, sizeof p.buttons) || std::memcmp(last.axes, p.axes, sizeof p.axes)) packet++, last = p;
    auto up = [](int16_t v) { return (uint16_t)(int16_t)(v == -32768 ? 32767 : -v); };  // XInput: up is positive
    wr(s, packet), wr16(s + 4, buttons);
    gptr(s + 6)[0] = (uint8_t)(p.axes[4] >> 7), gptr(s + 7)[0] = (uint8_t)(p.axes[5] >> 7);
    wr16(s + 8, (uint16_t)p.axes[0]), wr16(s + 10, up(p.axes[1])), wr16(s + 12, (uint16_t)p.axes[2]), wr16(s + 14, up(p.axes[3]));
    ret(c, 0, 2);
}

// ---- WINMM: time; no joystick, no MIDI ----

W32(winmm, timeGetTime) { ret(c, now_ms(), 0); }
W32(winmm, timeBeginPeriod) { ret(c, 0, 1); }
W32(winmm, timeEndPeriod) { ret(c, 0, 1); }
W32(winmm, joyGetNumDevs) { ret(c, 0, 0); }
W32(winmm, joyGetDevCapsA) { ret(c, 165, 3); }
W32(winmm, joyGetPosEx) { ret(c, 167, 2); }
W32(winmm, midiInGetNumDevs) { ret(c, 0, 0); }
W32(winmm, midiInGetDevCapsA) { ret(c, 2, 3); }
W32(winmm, midiInOpen) { ret(c, 2, 5); }
W32(winmm, midiInStart) { ret(c, 5, 1); }
W32(winmm, midiInClose) { ret(c, 5, 1); }

// ---- WSOCK32: no network (the game is single-player; its own loopback needs none) ----

W32(wsock32, ord115) { ret(c, 10091, 2); }        // WSAStartup: not ready
W32(wsock32, ord116) { ret(c, 0, 0); }            // WSACleanup
W32(wsock32, ord111) { ret(c, 10050, 0); }        // WSAGetLastError: network down
W32(wsock32, ord23) { ret(c, 0xffffffffu, 3); }   // socket
W32(wsock32, ord2) { ret(c, 0xffffffffu, 3); }    // bind
W32(wsock32, ord3) { ret(c, 0xffffffffu, 1); }    // closesocket
W32(wsock32, ord4) { ret(c, 0xffffffffu, 3); }    // connect
W32(wsock32, ord12) { ret(c, 0xffffffffu, 3); }   // ioctlsocket
W32(wsock32, ord16) { ret(c, 0xffffffffu, 4); }   // recv
W32(wsock32, ord17) { ret(c, 0xffffffffu, 6); }   // recvfrom
W32(wsock32, ord19) { ret(c, 0xffffffffu, 4); }   // send
W32(wsock32, ord20) { ret(c, 0xffffffffu, 6); }   // sendto
W32(wsock32, ord21) { ret(c, 0xffffffffu, 5); }   // setsockopt
W32(wsock32, ord52) { ret(c, 0, 1); }             // gethostbyname
W32(wsock32, ord57) { ret(c, 0xffffffffu, 2); }   // gethostname
W32(wsock32, ord10) { ret(c, 0xffffffffu, 1); }   // inet_addr
W32(wsock32, ord9) { ret(c, __builtin_bswap16((uint16_t)arg(c, 0)), 1); }  // htons
W32(wsock32, ord14) { ret(c, __builtin_bswap32(arg(c, 0)), 1); }           // ntohl

// ---- ADVAPI32: an empty registry ----

W32(advapi32, RegOpenKeyA) { ret(c, 2, 3); }
W32(advapi32, RegCreateKeyA) { ret(c, 5, 3); }
W32(advapi32, RegQueryValueExA) { ret(c, 2, 6); }
W32(advapi32, RegSetValueExA) { ret(c, 5, 6); }
W32(advapi32, RegCloseKey) { ret(c, 0, 1); }
W32(advapi32, GetUserNameA) {
    const uint32_t n = put_str(arg(c, 0), rd(arg(c, 1)), "Alice");
    wr(arg(c, 1), n + 1), ret(c, 1, 2);
}

// ---- SHELL32 ----

// Every folder of the user's is one folder of the port's.
W32(shell32, SHGetFolderPathA) {
    const std::string dir = port::user_dir();
    port::log("the user's folder %x is %s", arg(c, 1), dir.c_str());
    put_str(arg(c, 4), 260, dir), ret(c, 0, 5);
}
// SHCreateDirectory(window, wide path)
W32(shell32, ord165) {
    const std::string path = host_path(utf8(gwstr(arg(c, 1))));
    for (size_t at = 1; at <= path.size(); at++)
        if (at == path.size() || path[at] == '/') ::mkdir(path.substr(0, at).c_str(), 0755);
    ret(c, 0, 2);
}
W32(shell32, ShellExecuteA) { ret(c, 33, 6); }

// ---- KERNEL32: the remainder ----

W32(kernel32, GlobalAlloc) {
    const uint32_t n = arg(c, 1), p = galloc(n);
    std::memset(gptr(p), 0, n), ret(c, p, 2);
}
W32(kernel32, GlobalFree) { gfree(arg(c, 0)), ret(c, 0, 1); }
W32(kernel32, GlobalLock) { ret(c, arg(c, 0), 1); }
W32(kernel32, GlobalUnlock) { ret(c, 1, 1); }
W32(kernel32, GlobalSize) { ret(c, heap::size_of(mem(), arg(c, 0)), 1); }
W32(kernel32, HeapValidate) { ret(c, 1, 3); }
W32(kernel32, MulDiv) {
    const int64_t a = (int32_t)arg(c, 0), b = (int32_t)arg(c, 1), d = (int32_t)arg(c, 2);
    ret(c, d ? (uint32_t)(int32_t)((a * b + (d / 2) * ((a * b < 0) != (d < 0) ? -1 : 1)) / d) : 0xffffffffu, 3);
}
W32(kernel32, GetDiskFreeSpaceA) {  // sectors per cluster, bytes per sector, free clusters, clusters: 2 GB free of 4
    const uint32_t v[4] = {8, 512, 500000, 1000000};
    for (int k = 0; k < 4; k++)
        if (arg(c, 1 + k)) wr(arg(c, 1 + k), v[k]);
    ret(c, 1, 5);
}
W32(kernel32, GetShortPathNameA) { ret(c, put_str(arg(c, 1), arg(c, 2), gstr(arg(c, 0))), 3); }
W32(kernel32, GetSystemDirectoryA) { ret(c, put_str(arg(c, 0), arg(c, 1), "C:\\WINDOWS\\system32"), 2); }
W32(kernel32, GetModuleHandleW) {
    if (!arg(c, 0)) return ret(c, process().image->image_base(), 1);
    const std::string name = utf8(gwstr(arg(c, 0)));
    const uint32_t esp = c.esp;
    c.esp = (c.esp - (uint32_t)name.size() - 32) & ~15u;
    const uint32_t text = c.esp + 8;
    put_str(text, (uint32_t)name.size() + 1, name);
    wr(c.esp + 4, text);
    imp_kernel32_GetModuleHandleA(c);
    c.esp = esp;
    ret(c, c.eax, 1);
}
W32(kernel32, SetEnvironmentVariableW) { ret(c, 1, 2); }
W32(kernel32, RtlUnwind) { fatal("RtlUnwind (called from %08x)", rd(c.esp)); }

}  // namespace scimitar::imports
