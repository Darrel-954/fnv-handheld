// PAL input group: DirectInput8 as guest COM objects (pal_com.h). Keyboard and mouse report the host's input
// (pal_input_key / pal_input_mouse, fed by the browser later); with no input they report idle devices.
#include "pal_com.h"

#include <string>
#include <string.h>
#include <stdio.h>

#include <stdlib.h>

#include <chrono>
#include <deque>
#include <mutex>
#include <thread>
#include <atomic>

namespace {
#define A(i) harg(s, (i))
#define RET(v, n) return hret(s, (uint32_t)(v), (n))

struct Event { uint32_t ofs, data; };
struct Device
{
    bool mouse;
    std::deque<Event> events;      // buffered data (GetDeviceData)
};
std::mutex g_mx;
uint8_t g_keys[256];               // DIK_ scan codes, 0x80 = down
int32_t g_dx, g_dy, g_dz;          // mouse deltas since the last GetDeviceState
uint8_t g_buttons[8];
Device g_keyboard{false, {}}, g_mouse{true, {}};
uint32_t g_seq;

Device* dev(FnvCpu& s) { return (Device*)com_host(A(0)); }

template <class... T> void ilog(const char* fmt, T... a) { char b[160]; snprintf(b, sizeof b, fmt, a...); fnv_host_log(b); }

// ---- IDirectInputDevice8A ----------------------------------------------------------------------------------------
void d_Acquire(FnvCpu& s) { ilog("[input] Acquire %s\n", dev(s)->mouse ? "mouse" : "keyboard"); RET(0, 1); }
void d_Unacquire(FnvCpu& s) { ilog("[input] Unacquire %s\n", dev(s)->mouse ? "mouse" : "keyboard"); RET(0, 1); }
void d_Poll(FnvCpu& s) { RET(0, 1); }
void d_SetDataFormat(FnvCpu& s) { ilog("[input] SetDataFormat %s fmt=%08x\n", dev(s)->mouse ? "mouse" : "keyboard", A(1)); RET(0, 2); }
void d_SetProperty(FnvCpu& s) { ilog("[input] SetProperty %s prop=%08x\n", dev(s)->mouse ? "mouse" : "keyboard", A(1)); RET(0, 3); }
void d_ok1(FnvCpu& s) { RET(0, 1); }     // Poll (this only)
void d_ok2(FnvCpu& s) { RET(0, 2); }     // SetEventNotification
void d_ok3(FnvCpu& s) { RET(0, 3); }     // SetCooperativeLevel, GetProperty
void d_GetCapabilities(FnvCpu& s)
{
    uint32_t c = A(1);
    uint32_t size = M32(c);
    memset(gbuf(c + 4), 0, size > 4 ? size - 4 : 0);
    M32(c + 4) = 0x5;                                    // DIDC_ATTACHED | DIDC_POLLEDDEVICE
    M32(c + 8) = dev(s)->mouse ? 0x12 : 0x13;            // DI8DEVTYPE_MOUSE / KEYBOARD
    M32(c + 12) = dev(s)->mouse ? 3 : 0;                 // axes
    M32(c + 16) = dev(s)->mouse ? 8 : 256;               // buttons
    RET(0, 2);
}
void d_GetDeviceState(FnvCpu& s)
{
    if (!dev(s)->mouse) pal_start_tick(s);     // the main thread's input poll: a safe point for console lines
    uint32_t cb = A(1), out = A(2);
    static bool logged[2];
    if (!logged[dev(s)->mouse]) { logged[dev(s)->mouse] = true; ilog("[input] first GetDeviceState: %s, %u bytes\n", dev(s)->mouse ? "mouse" : "keyboard", cb); }
    std::lock_guard<std::mutex> lk(g_mx);
    memset(gbuf(out), 0, cb);
    if (!dev(s)->mouse)
        memcpy(gbuf(out), g_keys, cb < 256 ? cb : 256);
    else
    {
        M32(out) = (uint32_t)g_dx; M32(out + 4) = (uint32_t)g_dy;
        if (cb >= 12) M32(out + 8) = (uint32_t)g_dz;
        for (uint32_t i = 0; i < 8 && 12 + i < cb; ++i) M8(out + 12 + i) = g_buttons[i];
        g_dx = g_dy = g_dz = 0;
    }
    RET(0, 3);
}
void d_GetDeviceData(FnvCpu& s)
{
#ifdef FNV_GAME_TES5
    if (!dev(s)->mouse) pal_start_tick(s);     // Skyrim polls the keyboard this way (main thread, once a frame)
#endif
    uint32_t cbo = A(1), rg = A(2), pn = A(3), flags = A(4);
    static bool logged[2];
    if (!logged[dev(s)->mouse]) { logged[dev(s)->mouse] = true; ilog("[input] first GetDeviceData: %s, %u-byte records, flags %x\n", dev(s)->mouse ? "mouse" : "keyboard", cbo, flags); }
    if (!dev(s)->mouse) { static uint32_t last_want; uint32_t want_now = M32(pn); if (want_now != last_want) { last_want = want_now; ilog("[input] keyboard GetDeviceData want=%u flags=%x\n", want_now, flags); } }
    if (!dev(s)->mouse && M32(pn) > 0) { static uint32_t last_ret; uint32_t ret = M32(s.esp); if (ret != last_ret) { last_ret = ret; ilog("[input] keyboard GetDeviceData caller ret=%08x\n", ret); } }
    std::lock_guard<std::mutex> lk(g_mx);
    Device* d = dev(s);
    uint32_t want = M32(pn), n = 0;
    while (n < want && n < d->events.size())
    {
        const Event& e = d->events[n];
        if (rg)
        {
            uint32_t p = rg + n * cbo;
            memset(gbuf(p), 0, cbo);
            M32(p) = e.ofs; M32(p + 4) = e.data; M32(p + 12) = ++g_seq;
        }
        ++n;
    }
    if (!(flags & 1))                                    // DIGDD_PEEK leaves them
        d->events.erase(d->events.begin(), d->events.begin() + n);
    M32(pn) = n;
    RET(0, 5);
}
void d_GetDeviceInfo(FnvCpu& s)
{
    uint32_t p = A(1), size = M32(p);
    memset(gbuf(p + 4), 0, size > 4 ? size - 4 : 0);
    M32(p + 36) = dev(s)->mouse ? 0x12 : 0x13;
    RET(0, 2);
}

// ---- IDirectInput8A ------------------------------------------------------------------------------------------------
void i_CreateDevice(FnvCpu& s)
{
    static ComClass* cls = com_class("IDirectInputDevice8A", {
        {"GetCapabilities", d_GetCapabilities}, {"SetProperty", d_SetProperty}, {"GetProperty", d_ok3},
        {"Acquire", d_Acquire}, {"Unacquire", d_Unacquire}, {"GetDeviceState", d_GetDeviceState},
        {"GetDeviceData", d_GetDeviceData}, {"SetDataFormat", d_SetDataFormat}, {"SetEventNotification", d_ok2},
        {"SetCooperativeLevel", d_ok3}, {"GetDeviceInfo", d_GetDeviceInfo}, {"Poll", d_ok1}});
    uint32_t guid = A(1);
    bool mouse = M32(guid) == 0x6F1D2B60u;               // GUID_SysMouse (GUID_SysKeyboard is ...61)
    ilog("[input] CreateDevice %08x: %s\n", M32(guid), mouse ? "mouse" : "keyboard");
    M32(A(2)) = com_new(cls, mouse ? &g_mouse : &g_keyboard);
    RET(0, 4);
}
void i_EnumDevices(FnvCpu& s) { RET(0, 5); }            // no game controllers to report
void i_GetDeviceStatus(FnvCpu& s) { RET(M32(A(1)) == 0x6F1D2B60u || M32(A(1)) == 0x6F1D2B61u ? 0 : 0x80040154u, 2); }

void p_DirectInput8Create(FnvCpu& s)
{
    static ComClass* cls = com_class("IDirectInput8A", {
        {"CreateDevice", i_CreateDevice}, {"EnumDevices", i_EnumDevices}, {"GetDeviceStatus", i_GetDeviceStatus}});
    M32(A(3)) = com_new(cls, nullptr);
    RET(0, 5);
}

const PalEntry kInput[] = {{"DirectInput8Create", p_DirectInput8Create}, {nullptr, nullptr}};
} // namespace

const PalEntry* pal_input_entries() { return kInput; }

// FNV_INPUT_SCRIPT="ms:dik,ms:dik,..." (hex scan codes; "ms:M<dx>x<dy>" moves the mouse; "ms:p<hex>" presses XInput pad buttons, e.g. p2000 = B, delays from the previous step, the first from start-up): key
// taps for unattended runs, the same in the native host and the browser
void pal_input_script(const char* script)
{
    std::string sc(script);
    std::thread([sc]() {
        size_t i = 0;
        while (i < sc.size())
        {
            size_t comma = sc.find(',', i);
            std::string step = sc.substr(i, comma == std::string::npos ? std::string::npos : comma - i);
            i = comma == std::string::npos ? sc.size() : comma + 1;
            size_t colon = step.find(':');
            if (colon == std::string::npos) continue;
            std::this_thread::sleep_for(std::chrono::milliseconds(atoi(step.c_str())));
            if (step[colon + 1] == 'p')                  // "ms:p<hex>": hold XInput buttons (pad 0) for 300 ms
            {
                g_pad_script_buttons = (uint32_t)strtoul(step.c_str() + colon + 2, nullptr, 16);
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
                g_pad_script_buttons = 0;
                continue;
            }
            if (step[colon + 1] == 'L' || step[colon + 1] == 'S')   // "ms:L<x>/<y>/<hold ms>": tilt the left (L) or right (S) stick
            {                                                     // (-32768..32767, y up) for that long, e.g. L0/30000/1500
                int x = 0, y = 0, hold = 500;
                sscanf(step.c_str() + colon + 2, "%d/%d/%d", &x, &y, &hold);
                auto& st = step[colon + 1] == 'L' ? g_pad_script_left : g_pad_script_right;
                st = ((uint32_t)(uint16_t)(int16_t)x | (uint32_t)(uint16_t)(int16_t)y << 16);
                if (!st) st = 0x00010001u;                        // "centred" still counts as held
                std::this_thread::sleep_for(std::chrono::milliseconds(hold));
                st = 0;
                continue;
            }
            if (step[colon + 1] == 'B')                  // "ms:B<button>/<hold ms>": hold a mouse button (0 left, 1 right), e.g. B0/4000 (casting tests)
            {
                int b = 0, hold = 300;
                sscanf(step.c_str() + colon + 2, "%d/%d", &b, &hold);
                pal_input_mouse(0, 0, 0, b, true);
                std::this_thread::sleep_for(std::chrono::milliseconds(hold));
                pal_input_mouse(0, 0, 0, b, false);
                continue;
            }
            if (step[colon + 1] == 'M')                  // "ms:M<dx>x<dy>": move the mouse (camera turns in tests), e.g. M200x0
            {
                int dx = 0, dy = 0;
                if (sscanf(step.c_str() + colon + 2, "%dx%d", &dx, &dy) >= 1) pal_input_mouse(dx, dy, 0, -1, false);
                continue;
            }
            if (step[colon + 1] == 'H')                  // "ms:H<hex>": press a key and hold it (never released) - unattended walk tests with FNV_PAD=0
            {
                pal_input_key((int)strtol(step.c_str() + colon + 2, nullptr, 16), true);
                continue;
            }
            if (step[colon + 1] == 'R')                  // "ms:R<hex>": release a key held by H
            {
                pal_input_key((int)strtol(step.c_str() + colon + 2, nullptr, 16), false);
                continue;
            }
            int dik = (int)strtol(step.c_str() + colon + 1, nullptr, 16);
            pal_input_key(dik, true);
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            pal_input_key(dik, false);
        }
    }).detach();
}

// host input (browser): DirectInput scan code (DIK_*) down/up, mouse movement and buttons
void pal_input_key(int dik, bool down)
{
    std::lock_guard<std::mutex> lk(g_mx);
    g_keys[dik & 255] = down ? 0x80 : 0;
    g_keyboard.events.push_back({(uint32_t)(dik & 255), down ? 0x80u : 0u});
}
void pal_input_mouse(int dx, int dy, int dz, int button, bool down)
{
    std::lock_guard<std::mutex> lk(g_mx);
    g_dx += dx; g_dy += dy; g_dz += dz;
    if (dx) g_mouse.events.push_back({0, (uint32_t)dx});
    if (dy) g_mouse.events.push_back({4, (uint32_t)dy});
    if (dz) g_mouse.events.push_back({8, (uint32_t)dz});
    if (button >= 0 && button < 8)
    {
        g_buttons[button] = down ? 0x80 : 0;
        g_mouse.events.push_back({12u + (uint32_t)button, down ? 0x80u : 0u});
    }
}
