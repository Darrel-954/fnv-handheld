// The display's modes and refresh rate, and the Resolution / FPS Cap choices the three games' Display menus offer
// (fnv_hooks.cpp, fo3_hooks.cpp, tes5_hooks.cpp; user 2026-12-24: "query the resolution and refresh rate and show them
// in the options").
// Filled by the front end when its window opens (host_linux_gfx.cpp: SDL's desktop mode and mode list; on Android the
// app passes the display's modes in FNV_DISPLAY, android_sdl/SDL.h). Until then (or headless) the lists are built from
// a 640x480, 60 Hz display, which is also what the handhelds report.
// Resolution = the game's render size. The interface size is the window size the front end asks for (FNV_WIDTH x
// FNV_HEIGHT, 640x480 unset): with the native interface a choice up to that size sets the world's resolution under a
// native interface; a bigger choice (PC monitors) runs the game, interface included, at that size.
#pragma once
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

struct PalDisplay
{
    std::atomic<int> ready{0};
    int w = 0, h = 0, hz = 0;                 // the desktop (native) mode
    int n = 0;
    int mw[32], mh[32], mhz[32];              // every mode the display reports
};
extern PalDisplay g_pal_display;              // pal_d3d9.cpp

struct PalRes { int w, h; };

// ---- Renderer option (the three games' Display menus, user 2026-12-25: "make Vulkan/GL a toggle in the display options
// in every game"): port.ini renderer=vulkan|gles, used at the next start (host_linux_gfx.cpp pick_api: an explicit
// FNV_GFX_API first, then port.ini, then the launcher's FNV_GFX_API_DEFAULT, then the driver). g_pal_gfx_api: the
// running renderer (0 GLES, 1 Vulkan), set by the front end; -1 = no choice on this host (the option is not offered).
namespace portini { const char* get(const char* key); void set(const char* key, const char* value); }   // the hooks file
extern std::atomic<int> g_pal_gfx_api;        // pal_d3d9.cpp
inline bool pal_renderer_offered() { return g_pal_gfx_api.load(std::memory_order_acquire) >= 0; }
// the menu's value: 1 = Vulkan, 0 = OpenGL ES (the saved choice, else the running renderer)
inline int pal_renderer_value()
{
    if (const char* v = portini::get("renderer")) if (*v) return strcmp(v, "gles") != 0;
    return g_pal_gfx_api.load(std::memory_order_acquire) > 0;
}
inline void pal_renderer_set(int vulkan)
{
    portini::set("renderer", vulkan ? "vulkan" : "gles");
    char b[160];
    snprintf(b, sizeof b, "[settings] renderer %s at the next start%s\n", vulkan ? "vulkan" : "gles",
             getenv("FNV_GFX_API") && *getenv("FNV_GFX_API") ? " (FNV_GFX_API is set and takes precedence)" : "");
    extern void fnv_host_log(const char*);
    fnv_host_log(b);
}

inline bool pal_parse_res(const char* s, int& w, int& h)
{
    int a = 0, b = 0;
    if (!s || sscanf(s, "%dx%d", &a, &b) != 2 || a < 160 || b < 120 || a > 8192 || b > 8192) return false;
    w = a; h = b;
    return true;
}

// the interface / window size the front end asks for
inline PalRes pal_ui_size()
{
    PalRes r = {640, 480};
    if (const char* e = getenv("FNV_WIDTH")) if (atoi(e) >= 320) r.w = atoi(e);
    if (const char* e = getenv("FNV_HEIGHT")) if (atoi(e) >= 240) r.h = atoi(e);
    return r;
}

inline int pal_display_hz()
{
    if (const char* e = getenv("FNV_DISPLAY_HZ")) if (atoi(e) > 0) return atoi(e);
    return g_pal_display.ready.load(std::memory_order_acquire) && g_pal_display.hz > 0 ? g_pal_display.hz : 60;
}

// Resolution choices, largest first (at most max): the display's reported modes no bigger than its desktop mode, and
// the interface size scaled by 1, 3/4, 5/8 and 1/2 (640x480 gives the handhelds' 640x480 / 480x360 / 400x300 / 320x240).
inline int pal_res_choices(PalRes* out, int max)
{
    PalRes c[48];
    int n = 0;
    auto add = [&](int w, int h) {
        w &= ~1; h &= ~1;
        if (w < 320 || h < 240 || n >= 48) return;
        for (int i = 0; i < n; ++i) if (c[i].w == w && c[i].h == h) return;
        c[n++] = {w, h};
    };
    const PalRes ui = pal_ui_size();
    add(ui.w, ui.h);
    add(ui.w * 3 / 4, ui.h * 3 / 4);
    add(ui.w * 5 / 8, ui.h * 5 / 8);
    add(ui.w / 2, ui.h / 2);
    const PalDisplay& d = g_pal_display;
    if (d.ready.load(std::memory_order_acquire))
    {
        add(d.w, d.h);
        for (int i = 0; i < d.n; ++i)
            if (d.mw[i] <= (d.w > ui.w ? d.w : ui.w) && d.mh[i] <= (d.h > ui.h ? d.h : ui.h)) add(d.mw[i], d.mh[i]);
    }
    for (int i = 1; i < n; ++i)                         // by area, largest first
        for (int j = i; j > 0 && c[j].w * c[j].h > c[j - 1].w * c[j - 1].h; --j) { PalRes t = c[j]; c[j] = c[j - 1]; c[j - 1] = t; }
    if (n > max)
    {
        // keep the interface size and its scales, then the largest display modes
        PalRes k[48];
        int m = 0;
        const PalRes must[4] = {{ui.w & ~1, ui.h & ~1}, {(ui.w * 3 / 4) & ~1, (ui.h * 3 / 4) & ~1},
                                {(ui.w * 5 / 8) & ~1, (ui.h * 5 / 8) & ~1}, {(ui.w / 2) & ~1, (ui.h / 2) & ~1}};
        for (int i = 0; i < n; ++i)
        {
            bool keep = false;
            for (const PalRes& r : must) keep |= r.w == c[i].w && r.h == c[i].h;
            if (keep) k[m++] = c[i];
        }
        for (int i = 0; i < n && m < max; ++i)
        {
            bool have = false;
            for (int j = 0; j < m; ++j) have |= k[j].w == c[i].w && k[j].h == c[i].h;
            if (!have) k[m++] = c[i];
        }
        n = m < max ? m : max;
        for (int i = 1; i < n; ++i)
            for (int j = i; j > 0 && k[j].w * k[j].h > k[j - 1].w * k[j - 1].h; --j) { PalRes t = k[j]; k[j] = k[j - 1]; k[j - 1] = t; }
        for (int i = 0; i < n; ++i) c[i] = k[i];
    }
    for (int i = 0; i < n; ++i) out[i] = c[i];
    return n;
}

// FPS cap choices, ascending, 0 (unlimited) last: the fastest refresh rate and its whole divisions down to 20, every
// other rate the display offers at its desktop size, and 30 and 60 when the display reaches them (60 Hz: 20 / 30 / 60 /
// unlimited; the tablet's 144/120/60/30 Hz panel: 24 30 36 48 60 72 120 144 / unlimited).
inline int pal_fps_choices(int* out, int max)
{
    const int hz = pal_display_hz();
    int c[16], n = 0;
    auto add = [&](int f) {
        if (f < 15 || n >= 15) return;
        for (int i = 0; i < n; ++i) if (c[i] == f) return;
        c[n++] = f;
    };
    for (int k = 1; k <= 8; ++k) if (hz % k == 0 && hz / k >= 20) add(hz / k);
    if (hz >= 30) add(30);
    if (hz >= 60) add(60);
    const PalDisplay& d = g_pal_display;
    if (d.ready.load(std::memory_order_acquire) && !getenv("FNV_DISPLAY_HZ"))
        for (int i = 0; i < d.n; ++i) if (d.mw[i] == d.w && d.mh[i] == d.h && d.mhz[i] <= hz) add(d.mhz[i]);
    for (int i = 1; i < n; ++i)
        for (int j = i; j > 0 && c[j] < c[j - 1]; --j) { int t = c[j]; c[j] = c[j - 1]; c[j - 1] = t; }
    // too many: the slowest go
    if (n > max - 1) { int drop = n - (max - 1); memmove(c, c + drop, (size_t)(n - drop) * sizeof(int)); n -= drop; }
    for (int i = 0; i < n; ++i) out[i] = c[i];
    out[n++] = 0;
    return n;
}

// The game's iSize and the world's resolution for a chosen render size (native interface: see the top of the file).
// Returns the iSize; world_w/h = 0 when the world is drawn at the iSize.
inline PalRes pal_res_apply(PalRes want, bool native_ui, int& world_w, int& world_h)
{
    world_w = world_h = 0;
    if (!native_ui) return want;
    const PalRes ui = pal_ui_size();
    if (want.w > ui.w || want.h > ui.h) return want;
    if (want.w != ui.w || want.h != ui.h) { world_w = want.w; world_h = want.h; }
    return ui;
}

// A menu's list: the choices above with the saved value added in order when it is not one of them, and their labels
// (static storage in the caller: guest-readable for the menus). Built once, so menu indices stay put.
struct PalChoices
{
    static constexpr int kMax = 10;
    int n = 0;
    PalRes res[kMax];
    int fps[kMax];
    char label[kMax][16];
    void build_res(PalRes cur)
    {
        if (n) return;
        n = pal_res_choices(res, kMax - 1);
        if (find_res(cur) < 0)
        {
            int at = 0;
            while (at < n && res[at].w * res[at].h > cur.w * cur.h) ++at;
            memmove(res + at + 1, res + at, (size_t)(n - at) * sizeof(PalRes));
            res[at] = cur; ++n;
        }
        for (int k = 0; k < n; ++k) snprintf(label[k], 16, "%dx%d", res[k].w, res[k].h);
    }
    void build_fps(int cur)
    {
        if (n) return;
        n = pal_fps_choices(fps, kMax - 1);
        if (find_fps(cur) < 0)
        {
            int at = 0;
            while (at < n - 1 && fps[at] < cur) ++at;    // before 0 (none), which stays last
            if (cur == 0) at = n;
            memmove(fps + at + 1, fps + at, (size_t)(n - at) * sizeof(int));
            fps[at] = cur; ++n;
        }
        for (int k = 0; k < n; ++k)
            if (fps[k]) snprintf(label[k], 16, "%d", fps[k]); else snprintf(label[k], 16, "Unlimited");
    }
    int find_res(PalRes r) const { for (int i = 0; i < n; ++i) if (res[i].w == r.w && res[i].h == r.h) return i; return -1; }
    int find_fps(int f) const { for (int i = 0; i < n; ++i) if (fps[i] == f) return i; return -1; }
};
