#include "pal_occlusion.h"
// Native front end for the Linux host (FNV_GFX=1 builds): an SDL2 window with a GLES 3 context, and a renderer thread
// that consumes the PAL's Direct3D 9 command ring (pal_d3d9.h) the way web/recomp/renderer.js does in the browser.
//
// Layout: the renderer thread owns SDL and GL. The game's back buffer is an offscreen framebuffer; Present blits it to
// the window. Everything is drawn with Y flipped (gl_Position.y negated, viewports in D3D's top-left convention), so
// render targets hold rows top-down as D3D textures do and sampling needs no flip; the Present blit flips once.
//
// FNV_HEADLESS=1 turns the front end off (draws dropped as in the headless build). FNV_GFX_LOG=1 logs unhandled ops.
#include <SDL.h>
#include <SDL_vulkan.h>
#include <GLES3/gl3.h>

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include <chrono>
#include <thread>
bool fnv_fps_counter();   // fnv_hooks.cpp: Settings > Display > FPS Counter
#include <unistd.h>
#include <dirent.h>

#include <atomic>
#include <string>
#include <vector>

#include "pal_d3d9.h"
#include "pal_display.h"
extern bool g_vk_headless;   // gfx_vk.cpp: SDL's offscreen driver has no Vulkan, the surface is a headless one
namespace portini { const char* get(const char* key); }   // the game's hooks file
#include "gfx_gles.h"
#include "gfx_vk.h"
#include "pal_sound.h"
void pal_dshow_enable_sink();
void pal_vorbis_enable_decoder();

bool g_kb_active = false;
int g_kb_row = 0, g_kb_col = 0, g_kb_shift = 0, g_kb_caps = 0;

namespace {
SDL_Window* g_win;
SDL_GLContext g_ctx;
int g_win_w = 640, g_win_h = 480;
// the renderer: Vulkan (gfx_vk.cpp) or GLES (gfx_gles.cpp), chosen when the window opens (pick_api; port.ini is
// readable by then): an explicit FNV_GFX_API=vulkan|gles (tests), else the Display menu's Renderer (port.ini
// renderer=, pal_display.h), else the launcher's per-device default FNV_GFX_API_DEFAULT (target.conf: the RG35XX Pro
// runs Skyrim on GLES), else Vulkan where the Mali blob's ICD file is (/usr/share/vulkan/icd.d/mali.json; user request
// 2026-12-17). Without the blob (stock ROCKNIX, Mesa Panfrost) GLES; PanVK only when asked for. A Vulkan window or device that
// cannot be made falls back to GLES.
void glog(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
bool g_vulkan = false;
// the Mali blob is the running driver: its ICD file and its kernel device (ROCKNIX keeps mali.json installed when
// `gpudriver panfrost` switches to Mesa; forcing it then left the loader no driver: vkCreateInstance -9, GLES fallback)
bool mali_blob() { return access("/usr/share/vulkan/icd.d/mali.json", R_OK) == 0 && access("/dev/mali0", F_OK) == 0; }
void pick_api()
{
    static bool picked;
    if (picked) return;
    picked = true;
    const char* src = "FNV_GFX_API";
    const char* a = getenv("FNV_GFX_API");
    if (!a || !*a) { a = portini::get("renderer"); src = "port.ini renderer"; }
    if (!a || !*a) { a = getenv("FNV_GFX_API_DEFAULT"); src = "launcher default"; }
    if (a && *a) g_vulkan = strcmp(a, "gles") != 0;
    else { g_vulkan = mali_blob(); src = "driver"; }
    glog("[gfx] renderer %s (%s)\n", g_vulkan ? "vulkan" : "gles", src);
}

void glog(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void glog(const char* fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    fnv_host_log(buf);
}

double now_s()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

void open_pad();

// ---- audio: SDL drains the DirectSound mixer's ring (pal_sound.h: 48 kHz stereo float, free-running counters) -------
// The mixer (pal_dsound.cpp) keeps write - read near `target` frames and moves the buffers' play cursors with what
// it mixes, so streaming follows the device. Underruns play silence. FNV_AUDIO=0: no sink (the mixer is then off
// and play cursors run on the clock, as before).
SDL_AudioDeviceID g_audio_dev;
uint64_t g_audio_underruns;

void audio_callback(void*, Uint8* stream, int len)
{
    PalAudioRing* r = pal_sound_ring();
    float* out = (float*)stream;
    uint32_t want = (uint32_t)len / 8;
    uint32_t rd = __atomic_load_n(&r->read, __ATOMIC_ACQUIRE), wr = __atomic_load_n(&r->write, __ATOMIC_ACQUIRE);
    uint32_t have = wr - rd, n = have < want ? have : want;
    const float* ring = (const float*)(uintptr_t)r->data;
    for (uint32_t i = 0; i < n; ++i)
    {
        uint32_t at = (rd + i) % r->frames;
        out[2 * i] = ring[2 * at];
        out[2 * i + 1] = ring[2 * at + 1];
    }
    if (n < want) { memset(out + 2 * n, 0, (want - n) * 8); ++g_audio_underruns; }
    __atomic_store_n(&r->read, rd + n, __ATOMIC_RELEASE);
    static float peak[2];                    // level report every 5 s (is anything audible? left vs right?)
    static uint32_t frames;
    for (uint32_t i = 0; i < 2 * n; ++i) { float a = fabsf(out[i]); if (a > peak[i & 1]) peak[i & 1] = a; }
    frames += want;
    if (frames >= 5 * PAL_AUDIO_RATE)
    {
        glog("[audio] peak L %.3f R %.3f, underruns %llu, queued %u frames\n", peak[0], peak[1], (unsigned long long)g_audio_underruns,
             wr - (rd + n));
        peak[0] = peak[1] = 0; frames = 0;
    }
}

bool audio_wanted() { return !(getenv("FNV_AUDIO") && !atoi(getenv("FNV_AUDIO"))); }

void open_audio()
{
    if (!audio_wanted()) return;
    if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) { glog("[audio] SDL audio init failed: %s\n", SDL_GetError()); return; }
    SDL_AudioSpec want{}, have{};
    want.freq = PAL_AUDIO_RATE;
    want.format = AUDIO_F32SYS;
    want.channels = 2;
    // FNV_AUDIO_SAMPLES=<frames> (power of two, default 2048 = ~43 ms per callback): a larger buffer wakes the audio
    // thread and the sound server less often, at the cost of that much more latency. H700 Skyrim 2026-12-24: audio
    // CPU (game + pipewire) 222 -> 121 ms/s, outdoor 29.06 -> 30.15 fps (+3.7%, ABBA) against 1024
    want.samples = 2048;
    if (const char* e = getenv("FNV_AUDIO_SAMPLES")) { int n = atoi(e); if (n >= 256 && n <= 16384 && !(n & (n - 1))) want.samples = (Uint16)n; }
    want.callback = audio_callback;
    g_audio_dev = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);   // SDL converts if the device differs
    if (!g_audio_dev) { glog("[audio] SDL_OpenAudioDevice failed: %s\n", SDL_GetError()); return; }
    glog("[audio] %s: %d Hz, %d channels, %d-frame buffer\n", SDL_GetCurrentAudioDriver(), have.freq, have.channels, have.samples);
    SDL_PauseAudioDevice(g_audio_dev, 0);
}

// the display's desktop mode and mode list (pal_display.h: the Display menus' Resolution and FPS Cap choices)
static void query_display()
{
    PalDisplay& d = g_pal_display;
    if (d.ready.load()) return;
    SDL_DisplayMode m;
    if (SDL_GetDesktopDisplayMode(0, &m) == 0) { d.w = m.w; d.h = m.h; d.hz = m.refresh_rate; }
    const int n = SDL_GetNumDisplayModes(0);
    for (int i = 0; i < n && d.n < 32; ++i)
        if (SDL_GetDisplayMode(0, i, &m) == 0) { d.mw[d.n] = m.w; d.mh[d.n] = m.h; d.mhz[d.n] = m.refresh_rate; ++d.n; }
    if (d.w <= 0 || d.h <= 0) { d.w = 640; d.h = 480; }
#ifdef __ANDROID__
    // Android: the fastest rate at the desktop size, not the one it runs at now (the presenter asks the panel for the
    // cap's rate: ASurfaceTransaction_setFrameRate)
    for (int i = 0; i < d.n; ++i)
        if (d.mw[i] == d.w && d.mh[i] == d.h && d.mhz[i] > d.hz) d.hz = d.mhz[i];
#endif
    // Linux: the rate the desktop mode runs at. The window is fullscreen-desktop, so the mode never changes and vsync
    // holds the game there: caps above it do nothing (R36S clone: modes up to 120 Hz, runs at 80; user 2026-12-25)
    if (d.hz <= 0) d.hz = 60;
    d.ready.store(1, std::memory_order_release);
    glog("[gfx] display %dx%d at %d Hz, %d modes\n", d.w, d.h, d.hz, d.n);
}
bool open_gfx_window();
bool open_window()
{
    if (!getenv("SDL_VIDEODRIVER") && getenv("WAYLAND_DISPLAY")) setenv("SDL_VIDEODRIVER", "wayland", 0);
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_GAMECONTROLLER) != 0)
    {
        glog("[gfx] SDL_Init failed: %s\n", SDL_GetError());
        return false;
    }
    open_audio();
    query_display();
    return open_gfx_window();
}
// fullscreen on the handhelds; FNV_WINDOWED=1 (the default on the x86_64 PC build) opens a plain window
static Uint32 win_mode()
{
#if defined(__x86_64__)
    const bool def = true;
#else
    const bool def = false;
#endif
    const char* e = getenv("FNV_WINDOWED");
    return (e ? atoi(e) != 0 : def) ? 0u : (Uint32)SDL_WINDOW_FULLSCREEN_DESKTOP;
}

// FNV_WIDTH x FNV_HEIGHT; else a window (PC) as big as a Resolution choice above 640x480 (the game then runs at that
// size: pal_display.h), fullscreen the desktop's own size
static void pick_win_size()
{
    if (const char* w = getenv("FNV_WIDTH")) g_win_w = atoi(w);
    if (const char* h = getenv("FNV_HEIGHT")) g_win_h = atoi(h);
    int rw, rh;
    if (!getenv("FNV_WIDTH") && win_mode() == 0 && pal_parse_res(portini::get("resolution"), rw, rh) && (rw > 640 || rh > 480))
    { g_win_w = rw; g_win_h = rh; }
}
bool open_gfx_window()
{
    pick_api();
    if (g_vulkan)
    {
        // the Mali blob's ICD (the loader would also find PanVK's); its Wayland surfaces come from the WSI layer
        if (!getenv("VK_ICD_FILENAMES") && mali_blob())
            setenv("VK_ICD_FILENAMES", "/usr/share/vulkan/icd.d/mali.json", 1);
        pick_win_size();
        const char* vd = SDL_GetCurrentVideoDriver();
        g_vk_headless = vd && !strcmp(vd, "offscreen");
        g_win = SDL_CreateWindow("Fallout: New Vegas", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, g_win_w, g_win_h,
                                 (g_vk_headless ? 0 : SDL_WINDOW_VULKAN) | win_mode());
        if (!g_win)
        {
            glog("[gfx] SDL_CreateWindow (Vulkan) failed: %s; falling back to GLES\n", SDL_GetError());
            g_vulkan = false;
            return open_gfx_window();
        }
        if (!g_vk_headless) SDL_Vulkan_GetDrawableSize(g_win, &g_win_w, &g_win_h);
        SDL_ShowCursor(SDL_DISABLE);
        open_pad();
        glog("[gfx] Vulkan window %dx%d (video driver %s)\n", g_win_w, g_win_h, SDL_GetCurrentVideoDriver());
        return true;
    }
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);              // the back buffer is an FBO with its own depth
    pick_win_size();
    g_win = SDL_CreateWindow("Fallout: New Vegas", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, g_win_w, g_win_h,
                             SDL_WINDOW_OPENGL | win_mode());
    if (!g_win)
    {
        glog("[gfx] SDL_CreateWindow failed: %s\n", SDL_GetError());
        return false;
    }
    g_ctx = SDL_GL_CreateContext(g_win);
    if (!g_ctx)
    {
        glog("[gfx] SDL_GL_CreateContext failed: %s\n", SDL_GetError());
        return false;
    }
    SDL_GL_MakeCurrent(g_win, g_ctx);
    SDL_GL_SetSwapInterval(getenv("FNV_VSYNC") ? atoi(getenv("FNV_VSYNC")) : 0);
    SDL_GL_GetDrawableSize(g_win, &g_win_w, &g_win_h);
    SDL_ShowCursor(SDL_DISABLE);
    open_pad();
    glog("[gfx] %s, %s, %s; window %dx%d (video driver %s)\n", (const char*)glGetString(GL_VENDOR),
         (const char*)glGetString(GL_RENDERER), (const char*)glGetString(GL_VERSION), g_win_w, g_win_h,
         SDL_GetCurrentVideoDriver());
    return true;
}

// ---- the device's controller as XInput pad 0 -------------------------------------------------------------------------------
// SDL's game controller API with the system's mapping database (ROCKNIX: /usr/config/SDL-GameControllerDB; the RG35XX
// Pro's "H700 Gamepad"; SDL maps face buttons by position, swapped to the device's labels below), converted to
// XINPUT_GAMEPAD.
// The game handles pads itself (bUse Joystick, set by the preset): button prompts, analog movement, rumble. Holding the
// guide (Menu) button for 2 s quits. Rumble is off unless FNV_RUMBLE=1 (user request: the device's motor could be left
// running continuously, e.g. when the game stops re-sending or stalls, and may be damaged); the motor is also
// explicitly stopped when the pad opens.
SDL_GameController* g_pad;
std::atomic<uint32_t> g_rumble{0xffffffffu};    // pending XInputSetState (left | right << 16), applied on this thread
double g_guide_since;

void pad_rumble(uint32_t left, uint32_t right) { g_rumble = (left & 0xffff) | right << 16; }

void open_pad()
{
    static bool mapped;
    if (!mapped)
    {
        mapped = true;
        const char* files[] = {getenv("SDL_GAMECONTROLLERCONFIG_FILE"), "/usr/config/SDL-GameControllerDB/gamecontrollerdb.txt",
                               "/storage/.config/SDL-GameControllerDB/gamecontrollerdb.txt"};
        for (const char* f : files)
            if (f && access(f, R_OK) == 0)
            {
                int n = SDL_GameControllerAddMappingsFromFile(f);
                glog("[pad] %d mappings from %s\n", n, f);
                break;
            }
        // the RG35XX Pro's pad, in case no database is found
        SDL_GameControllerAddMapping("1900f6a24b480000df14000000010000,H700 Gamepad,platform:Linux,x:b3,a:b1,b:b0,y:b2,"
            "back:b8,guide:b10,start:b9,dpleft:b15,dpdown:b14,dpright:b16,dpup:b13,leftshoulder:b4,lefttrigger:b6,"
            "rightshoulder:b5,righttrigger:b7,leftstick:b11,rightstick:b12,leftx:a0,lefty:a1,rightx:a2,righty:a3,");
    }
    struct ProbeDone { ~ProbeDone() { g_pad_probe = 2; } } probe_done;
    if (g_pad || (getenv("FNV_PAD") && !atoi(getenv("FNV_PAD")))) return;   // FNV_PAD=0: no controller
    for (int i = 0; i < SDL_NumJoysticks(); ++i)
        if (SDL_IsGameController(i) && (g_pad = SDL_GameControllerOpen(i)))
        {
            static const bool rumble = getenv("FNV_RUMBLE") && atoi(getenv("FNV_RUMBLE"));
            SDL_GameControllerRumble(g_pad, 0, 0, 0);
            g_pal_gamepad_rumble = rumble ? pad_rumble : nullptr;   // null: XInputSetState reports no vibration support
            glog("[pad] %s (joystick %d), rumble %s\n", SDL_GameControllerName(g_pad), i, rumble ? "on" : "off");
            fnv_gamepad(1, 0, 0, 0);   // report it now, not at the first present: the game decides at start-up whether a
                                       // pad exists (the Pip-Boy's X Drop / Y Repair prompts need it), like a PC pad
                                       // switched on after launch
            return;
        }
}

int16_t axis(SDL_GameControllerAxis a, bool flip)
{
    int v = SDL_GameControllerGetAxis(g_pad, a);
    if (flip) v = -v - 1;                       // SDL: down is positive; XInput: up is positive
    return (int16_t)(v < -32768 ? -32768 : v > 32767 ? 32767 : v);
}

// ---- on-screen keyboard (Select + Right Stick Click toggles it, regardless of context): the renderers draw a
// panel over the bottom 30% of the screen; D-pad moves the cursor, A types the key (DIK via pal_input_key),
// B = backspace, X = shift toggle, Start = Enter. While open the game gets no pad input.
uint32_t g_kb_prev = 0;
struct KbKey { const char* label; uint8_t dik; int w; };   // w in half-units (2 = one letter key)
static const KbKey kKbRow0[] = {{"Q",0x10,2},{"W",0x11,2},{"E",0x12,2},{"R",0x13,2},{"T",0x14,2},{"Y",0x15,2},{"U",0x16,2},{"I",0x17,2},{"O",0x18,2},{"P",0x19,2},{"DEL",0x0e,4}};
static const KbKey kKbRow1[] = {{"CAPS",0,3},{"A",0x1e,2},{"S",0x1f,2},{"D",0x20,2},{"F",0x21,2},{"G",0x22,2},{"H",0x23,2},{"J",0x24,2},{"K",0x25,2},{"L",0x26,2},{"ENT",0x1c,4}};
static const KbKey kKbRow2[] = {{"SHF",0,3},{"Z",0x2c,2},{"X",0x2d,2},{"C",0x2e,2},{"V",0x2f,2},{"B",0x30,2},{"N",0x31,2},{"M",0x32,2},{",",0x33,2},{".",0x34,2},{"?",0x35,2}};
static const KbKey kKbRow3[] = {{"",0x39,10},{"KB",0,3}};   // spacebar + close
static const KbKey* const kKbRows[4] = {kKbRow0, kKbRow1, kKbRow2, kKbRow3};
static const int kKbRowLen[4] = {11, 11, 11, 2};
// A typed key is held ~60 ms (the game polls DirectInput once a frame) and released by a later poll, so the pad
// poll never sleeps; a new key releases a still-held one first.
struct KbHeld { uint8_t dik = 0; bool shift = false; double until = 0; } g_kb_held;
void kb_release_held()
{
    if (!g_kb_held.dik) return;
    pal_input_key(g_kb_held.dik, false);
    if (g_kb_held.shift) pal_input_key(0x2a, false);
    g_kb_held.dik = 0;
}
void kb_type(uint8_t dik)
{
    kb_release_held();
    bool sh = g_kb_caps || g_kb_shift;
    bool wrap = dik >= 0x10 && dik <= 0x32 || dik == 0x35;   // letters and '?' (shifted slash)
    if (sh && wrap) pal_input_key(0x2a, true);
    pal_input_key(dik, true);
    g_kb_held = {dik, sh && wrap, now_s() + 0.06};
    if (dik >= 0x10 && dik <= 0x35) g_kb_shift = false;   // one-shot shift is consumed by the character just typed
}
void kb_handle(uint32_t buttons)
{
    if (g_kb_held.dik && now_s() >= g_kb_held.until) kb_release_held();
    uint32_t edge = buttons & ~g_kb_prev;
    static double sel_t = 0, rstick_t = 0;   // Select (0x0020) and Right Stick Click (0x0080) within 1 s, either order
    if (edge & 0x0020) sel_t = now_s();
    if (edge & 0x0080) rstick_t = now_s();
    if (sel_t && rstick_t && fabs(sel_t - rstick_t) < 1.0)
    {
        sel_t = rstick_t = 0;
        g_kb_active = !g_kb_active;
        glog("[kb] on-screen keyboard %s\n", g_kb_active ? "on" : "off");
        return;
    }
    if (!g_kb_active) return;
    if (edge & 0x0001 && g_kb_row > 0) --g_kb_row;   // up/down: keep the column, clamped to the row's length
    if (edge & 0x0002 && g_kb_row < 3) ++g_kb_row;
    if (g_kb_col >= kKbRowLen[g_kb_row]) g_kb_col = kKbRowLen[g_kb_row] - 1;
    if (edge & 0x0004 && g_kb_col > 0) --g_kb_col;
    if (edge & 0x0008 && g_kb_col < kKbRowLen[g_kb_row] - 1) ++g_kb_col;
    if (edge & 0x1000)   // A: type the key under the cursor
    {
        const KbKey& k = kKbRows[g_kb_row][g_kb_col];
        if (k.dik) kb_type(k.dik);
        else if (!strcmp(k.label, "SHF")) g_kb_shift = !g_kb_shift;   // one-shot
        else if (!strcmp(k.label, "CAPS")) g_kb_caps = !g_kb_caps;    // sticky
        else if (!strcmp(k.label, "KB")) g_kb_active = false;
    }
    if (edge & 0x2000) kb_type(0x0e);   // B: backspace
    if (edge & 0x4000) g_kb_shift = !g_kb_shift;   // X: shift toggle
    if (edge & 0x0010) kb_type(0x1c);   // Start: Enter
}
}  // namespace (the panel renderer is shared with the backends, pal.h)
// The keyboard panel as pixels (pw x ph, 0xAARRGGBB; the colours are grey levels, so RGBA and BGRA uploads agree):
// both renderers blit it over the bottom 30% of the screen. Blits do not blend, so the panel is opaque.
void pal_kb_render(uint32_t* px, int pw, int ph, const uint8_t* (*glyph)(char))
{
    std::fill(px, px + (size_t)pw * ph, 0xff1a1a1au);
    int rh = ph / 4;
    for (int r = 0; r < 4; ++r)
    {
        int tot = 0; for (int c = 0; c < kKbRowLen[r]; ++c) tot += kKbRows[r][c].w;
        int x = 2;
        for (int c = 0; c < kKbRowLen[r]; ++c)
        {
            const KbKey& k = kKbRows[r][c];
            int kw = pw * k.w / tot - 3;
            bool sel = (r == g_kb_row && c == g_kb_col);
            bool lit = sel || (!strcmp(k.label, "SHF") && g_kb_shift) || (!strcmp(k.label, "CAPS") && g_kb_caps);
            uint32_t bg = lit ? 0xffffffffu : 0xff555555u, ink = lit ? 0xff000000u : 0xffffffffu;
            for (int y = r * rh + 2; y < (r + 1) * rh - 2; ++y)
                for (int xx = x; xx < x + kw && xx < pw; ++xx) px[(size_t)y * pw + xx] = bg;
            int scale = std::max(1, (rh - 6) / 8);
            int n = (int)strlen(k.label), tw = n * 6 * scale - scale, th = 7 * scale;
            int gx = x + (kw - tw) / 2, gy = r * rh + (rh - th) / 2;
            for (int i = 0; i < n; ++i)
            {
                const uint8_t* g = glyph(k.label[i]);
                for (int yy = 0; yy < 7; ++yy)
                    for (int xx = 0; xx < 5; ++xx)
                        if (g[yy] >> (4 - xx) & 1)
                            for (int sy = 0; sy < scale; ++sy)
                                for (int sx = 0; sx < scale; ++sx)
                                {
                                    int py = gy + yy * scale + sy, pxx = gx + i * 6 * scale + xx * scale + sx;
                                    if (py >= 0 && py < ph && pxx >= 0 && pxx < pw) px[(size_t)py * pw + pxx] = ink;
                                }
            }
            x += kw + 3;
        }
    }
}
namespace {
void poll_pad()
{
    if (!g_pad) { fnv_gamepad(0, 0, 0, 0); return; }
    static const struct { SDL_GameControllerButton b; uint32_t x; } kMap[] = {
        {SDL_CONTROLLER_BUTTON_DPAD_UP, 0x0001}, {SDL_CONTROLLER_BUTTON_DPAD_DOWN, 0x0002},
        {SDL_CONTROLLER_BUTTON_DPAD_LEFT, 0x0004}, {SDL_CONTROLLER_BUTTON_DPAD_RIGHT, 0x0008},
        {SDL_CONTROLLER_BUTTON_START, 0x0010}, {SDL_CONTROLLER_BUTTON_BACK, 0x0020},
        {SDL_CONTROLLER_BUTTON_LEFTSTICK, 0x0040}, {SDL_CONTROLLER_BUTTON_RIGHTSTICK, 0x0080},
        {SDL_CONTROLLER_BUTTON_LEFTSHOULDER, 0x0100}, {SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, 0x0200},
        {SDL_CONTROLLER_BUTTON_A, 0x1000}, {SDL_CONTROLLER_BUTTON_B, 0x2000},
        {SDL_CONTROLLER_BUTTON_X, 0x4000}, {SDL_CONTROLLER_BUTTON_Y, 0x8000}};
    // The RG35XX Pro is labelled Nintendo style (A right, B bottom, X top, Y left) while SDL maps by position (Xbox:
    // A bottom): by default swap A/B and X/Y so the button printed A is the game's A and prompts match the labels.
    // FNV_PAD_LAYOUT=position keeps SDL's positional (Xbox) layout.
    static const bool by_label = !(getenv("FNV_PAD_LAYOUT") && !strcmp(getenv("FNV_PAD_LAYOUT"), "position"));
    uint32_t buttons = 0;
    for (const auto& m : kMap)
        if (SDL_GameControllerGetButton(g_pad, m.b)) buttons |= m.x;
    if (by_label)
        buttons = (buttons & 0x0fff) | (buttons & 0x1000) << 1 | (buttons & 0x2000) >> 1 |
                  (buttons & 0x4000) << 1 | (buttons & 0x8000) >> 1;
    buttons |= g_pad_script_buttons.load();   // scripted presses (FNV_INPUT_FIFO tests) also drive the keyboard toggle
    kb_handle(buttons);
    g_kb_prev = buttons;
    // triggers: 0..32767 -> 0..255 (the H700's are digital: 0 or full)
    uint32_t lt = SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_TRIGGERLEFT) >> 7;
    uint32_t rt = SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) >> 7;
    buttons |= (lt > 255 ? 255 : lt) << 16 | (rt > 255 ? 255 : rt) << 24;
    int16_t lx = axis(SDL_CONTROLLER_AXIS_LEFTX, false);
    int16_t ly = axis(SDL_CONTROLLER_AXIS_LEFTY, true);
    uint32_t left = (uint16_t)lx | (uint32_t)(uint16_t)ly << 16;
    uint32_t right = (uint16_t)axis(SDL_CONTROLLER_AXIS_RIGHTX, false) | (uint32_t)(uint16_t)axis(SDL_CONTROLLER_AXIS_RIGHTY, true) << 16;
    if (const char* fw = getenv("FNV_WALK"))   // auto-walk: forward while the stick sits at its rest point, so manual steering still works
    {
        static int16_t rx = 0, ry = 0; static bool cal = false;
        if (!cal) { rx = lx; ry = ly; cal = true; }   // the stick is idle at start-up: that reading is its rest point
        int v = atoi(fw); if (v <= 0 || v > 32767) v = 32767;
        int dx = lx - rx, dy = ly - ry; if (dx < 0) dx = -dx; if (dy < 0) dy = -dy;
        static const double wd = getenv("FNV_WALK_DELAY") ? atof(getenv("FNV_WALK_DELAY")) : 0.0;   // seconds after start-up (menus first)
        static const double w0 = now_s();
        bool ovr = dx < 8000 && dy < 8000 && now_s() - w0 >= wd;
        if (ovr) left = (uint32_t)(uint16_t)v << 16;
        // FNV_WALK_TURN=<speed>,<period ms>,<turn ms> (unattended walk tests): the right stick at <speed> (x) for the first
        // <turn ms> of every <period ms>, so the walk changes direction instead of stopping at the first slope
        if (const char* wt = getenv("FNV_WALK_TURN"))
        {
            int sp = 0, per = 0, dur = 0;
            if (ovr && sscanf(wt, "%d,%d,%d", &sp, &per, &dur) == 3 && per > 0 && (right & 0xffff) == 0)
            {
                static const double t0 = now_s();
                const long ms = (long)((now_s() - t0) * 1000.0);
                if (ms % per < dur) right = (right & 0xffff0000u) | (uint16_t)(int16_t)sp;
            }
        }
        static uint32_t wn = 0;
        if ((wn++ % 120) == 0)
            glog("[walk] pad=%d lx=%d ly=%d rest=%d,%d ovr=%d left=%08x\n", (int)(g_pad != 0), (int)lx, (int)ly, (int)rx, (int)ry, (int)ovr, left);
    }
    if (g_kb_active) fnv_gamepad(0, 0, 0, 0);   // keyboard open: the game gets no pad input
    else fnv_gamepad(1, buttons, left, right);
    uint32_t r = g_rumble.exchange(0xffffffffu);
    if (r != 0xffffffffu) SDL_GameControllerRumble(g_pad, r & 0xffff, r >> 16, (r ? 1000 : 0));   // the game re-sends while it lasts
    if (SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_GUIDE))
    {
        if (!g_guide_since) g_guide_since = now_s();
        else if (now_s() - g_guide_since > 2) { glog("[pad] guide held: quitting\n"); _exit(0); }
    }
    else g_guide_since = 0;
}

void pump_events()
{
    SDL_Event e;
    while (SDL_PollEvent(&e))
    {
        if (e.type == SDL_QUIT) _exit(0);
        else if (e.type == SDL_CONTROLLERDEVICEADDED) open_pad();
        else if (e.type == SDL_CONTROLLERDEVICEREMOVED && g_pad &&
                 e.cdevice.which == SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(g_pad)))
        {
            glog("[pad] disconnected\n");
            SDL_GameControllerClose(g_pad);
            g_pad = nullptr;
            g_pal_gamepad_rumble = nullptr;
            open_pad();
        }
    }
    poll_pad();
}

// ---- the fps overlay (Settings > Display > FPS Counter; FNV_FPS=0 hides it): every 0.5 s from the game thread's Present statistics (pal_d3d9.cpp):
// "FPS" frames presented per second; "CPU" what the game thread alone would reach: frames per second of its own work,
// that is frame time minus the time it spent blocked on the renderer/GPU (at Present and on a full command ring)
extern "C" uint64_t* fnv_present_stats();

// GPU utilization from the Mali blob's DVFS counters (debugfs, root): cumulative busy and idle time. Without root (the
// R36S clone runs the game as a user) the GPU devfreq device's "load" ("N@freqHz", busy % since the previous read):
// /sys/class/devfreq/<name containing "gpu">. NOT the Rockchip kbase "utilisation" file: each read of it sleeps for its
// 100 ms measuring window (measured 107 ms on the clone), which stalled the renderer when the overlay read it.
// -1 if none is readable. FNV_GPU_UTIL_FILE overrides the debugfs path.
static double gpu_util_percent_file(const char* p)
{
    FILE* f = fopen(p, "r");
    if (!f) return -1;
    int v = -1;
    if (fscanf(f, "%d", &v) != 1) v = -1;
    fclose(f);
    return v >= 0 && v <= 100 ? v : -1;
}

// The devfreq fallback: sampled every 100 ms between overlay updates (gpu_util_tick) and averaged by gpu_util().
// FNV_GPU_UTIL_LOG=1 logs each value.
static int g_gpu_src = -1;                     // -1 not chosen yet, 0 debugfs, 1 devfreq load, 3 none
static std::string g_gpu_devfreq;
static double g_gpu_sum, g_gpu_last;
static int g_gpu_n;
void gpu_util_tick()
{
    if (g_gpu_src != 1) return;
    double t = now_s();
    if (t - g_gpu_last < 0.1) return;
    g_gpu_last = t;
    double v = gpu_util_percent_file(g_gpu_devfreq.c_str());
    if (v >= 0) { g_gpu_sum += v; ++g_gpu_n; }
}

double gpu_util()
{
    static const char* path = getenv("FNV_GPU_UTIL_FILE") ? getenv("FNV_GPU_UTIL_FILE") : "/sys/kernel/debug/mali0/dvfs_utilization";
    static const bool log = getenv("FNV_GPU_UTIL_LOG") && atoi(getenv("FNV_GPU_UTIL_LOG"));
    int& src = g_gpu_src;
    if (src < 0)
    {
        src = 3;
        if (FILE* f = fopen(path, "r")) { fclose(f); src = 0; }
        else if (DIR* d = opendir("/sys/class/devfreq"))
        {
            while (dirent* e = readdir(d))
                if (strstr(e->d_name, "gpu"))
                {
                    std::string p = std::string("/sys/class/devfreq/") + e->d_name + "/load";
                    if (gpu_util_percent_file(p.c_str()) >= 0) { g_gpu_devfreq = p; src = 1; break; }
                }
            closedir(d);
        }
        glog("[gfx] GPU load: %s\n", src == 0 ? path : src == 1 ? g_gpu_devfreq.c_str() : "none readable");
    }
    if (src == 3) return -1;
    if (src == 1)
    {
        double u = g_gpu_n ? g_gpu_sum / g_gpu_n : gpu_util_percent_file(g_gpu_devfreq.c_str());
        if (log) glog("[gfx] GPU load %.0f%% (%d samples)\n", u, g_gpu_n);
        g_gpu_sum = 0; g_gpu_n = 0;
        return u;
    }
    static bool dead;
    static unsigned long long last_busy, last_idle;
    if (dead) return -1;
    FILE* f = fopen(path, "r");
    if (!f) { dead = true; return -1; }
    unsigned long long busy = 0, idle = 0;
    int n = fscanf(f, " busy_time: %llu idle_time: %llu", &busy, &idle);
    fclose(f);
    if (n != 2) { dead = true; return -1; }
    double u = -1;
    if (last_busy && busy >= last_busy && idle >= last_idle && busy + idle > last_busy + last_idle)
        u = 100.0 * (double)(busy - last_busy) / (double)(busy - last_busy + idle - last_idle);
    last_busy = busy; last_idle = idle;
    return u;
}

// Thermal throttling: a CPU or GPU cooling device of the kernel's thermal framework (type containing "cpufreq" or
// "devfreq": "cpufreq-cpu0" on the H700, "thermal-cpufreq-0" on the RK3326) above state 0 caps that clock. Its
// cur_state is world-readable. Checked every 2 s with the clock ceilings below; each change is logged, and the overlay
// text turns red while on.
static int thermal_throttled()   // 0 none, 1 a cooling device (red), 2 only a lowered clock ceiling (amber)
{
    struct Dev { std::string path, type; int max; };
    static std::vector<Dev> devs;
    static bool scanned;
    static int on;
    static double last_t = -1e9;
    if (!scanned)
    {
        scanned = true;
        for (int i = 0; i < 32; ++i)
        {
            char d[96], t[64] = {};
            snprintf(d, sizeof d, "/sys/class/thermal/cooling_device%d", i);
            std::string td = std::string(d) + "/type";
            FILE* f = fopen(td.c_str(), "r");
            if (!f) continue;
            if (!fgets(t, sizeof t, f)) t[0] = 0;
            fclose(f);
            t[strcspn(t, "\n")] = 0;
            if (!strstr(t, "cpufreq") && !strstr(t, "devfreq")) continue;
            int mx = 0;
            if (FILE* m = fopen((std::string(d) + "/max_state").c_str(), "r")) { if (fscanf(m, "%d", &mx) != 1) mx = 0; fclose(m); }
            devs.push_back({std::string(d) + "/cur_state", t, mx});
        }
        glog("[gfx] thermal: %zu CPU/GPU cooling devices watched\n", devs.size());
    }
    // clock ceilings: a CPU policy's scaling_max_freq or a devfreq device's max_freq (GPU, memory) below the highest it
    // had this session also counts: limits applied that way bypass the cooling devices (the clone on Android lowers the
    // GPU's ceiling 520 -> 480 -> 400 MHz on a low battery voltage while every cur_state reads 0). A ceiling the player
    // set low before the game started is its own peak and does not count.
    struct Cap { std::string path, name; long peak; };
    static std::vector<Cap> caps;
    static bool caps_scanned;
    if (!caps_scanned)
    {
        caps_scanned = true;
        for (int i = 0; i < 8; ++i)
        {
            char p[96];
            snprintf(p, sizeof p, "/sys/devices/system/cpu/cpufreq/policy%d/scaling_max_freq", i);
            if (access(p, R_OK) == 0) caps.push_back({p, "cpu" + std::to_string(i), 0});
        }
        if (DIR* d = opendir("/sys/class/devfreq"))
        {
            while (dirent* e = readdir(d))
                if (e->d_name[0] != '.')
                {
                    std::string p = std::string("/sys/class/devfreq/") + e->d_name + "/max_freq";
                    if (access(p.c_str(), R_OK) == 0) caps.push_back({p, e->d_name, 0});
                }
            closedir(d);
        }
        glog("[gfx] thermal: %zu clock ceilings watched\n", caps.size());
    }
    double t = now_s();
    if (t - last_t < 2.0) return on;     // cheap: a few small sysfs reads
    last_t = t;
    bool now = false, capped = false;
    std::string what;
    for (auto& c : caps)
    {
        long v = 0;
        if (FILE* f = fopen(c.path.c_str(), "r")) { if (fscanf(f, "%ld", &v) != 1) v = 0; fclose(f); }
        if (v <= 0) continue;
        if (v > c.peak) c.peak = v;
        else if (v < c.peak)
        {
            capped = true;
            char b[96];
            const long div = c.name.compare(0, 3, "cpu") ? 1000000 : 1000;   // devfreq in Hz, cpufreq in kHz
            snprintf(b, sizeof b, "%s%s max %ld/%ld MHz", what.empty() ? "" : ", ", c.name.c_str(), v / div, c.peak / div);
            what += b;
        }
    }
    for (auto& d : devs)
    {
        int cur = 0;
        if (FILE* f = fopen(d.path.c_str(), "r")) { if (fscanf(f, "%d", &cur) != 1) cur = 0; fclose(f); }
        if (cur > 0)
        {
            now = true;
            char b[96];
            snprintf(b, sizeof b, "%s%s %d/%d", what.empty() ? "" : ", ", d.type.c_str(), cur, d.max);
            what += b;
        }
    }
    if (getenv("FNV_THERMAL_TEST") && atoi(getenv("FNV_THERMAL_TEST")))   // overlay test: 1 red, 2 amber
    { (atoi(getenv("FNV_THERMAL_TEST")) == 2 ? capped : now) = true; what = "FNV_THERMAL_TEST"; }
    static std::string last_what;
    const int state = now ? 1 : capped ? 2 : 0;
    if (state != on || what != last_what)
        glog("[gfx] thermal throttling %s%s\n", state ? "on: " : "off", what.c_str());
    last_what = what;
    on = state;
    return on;
}

void update_overlay(Gles* gl, Vk* vk)
{
    // a leading \x01 asks the renderer for red text (thermal throttling), \x03 for amber (a lowered clock ceiling); the
    // renderers copy the string
    const int hot = thermal_throttled();
    auto set = [&](const char* t) {
        std::string s = (hot && *t ? (hot == 1 ? "\x01" : "\x03") : "") + std::string(t);
        if (vk) vk_overlay(vk, s.c_str()); else gles_overlay(gl, s.c_str());
    };
    static double last_t;
    static uint64_t last[3];
    static bool shown;
    if (!fnv_fps_counter())                    // Settings > Display > FPS Counter (FNV_FPS=0 also hides it)
    {
        if (shown) { set(""); shown = false; last_t = 0; }
        return;
    }
    shown = true;
    gpu_util_tick();
    double t = now_s();
    if (t - last_t < 0.5) return;
    volatile uint64_t* st = fnv_present_stats();
    uint64_t cur[3] = {st[0], st[1], st[2]};
    if (last_t > 0 && cur[0] > last[0])
    {
        double frames = (double)(cur[0] - last[0]), us = (double)(cur[1] - last[1]), wait = (double)(cur[2] - last[2]);
        double fps = frames * 1e6 / us, cpu = us - wait > 0 ? frames * 1e6 / (us - wait) : 0;
        // layout: one line at the top centre, or (Skyrim's default: its compass is at the top centre) one stat per
        // line in the top-left corner (\x02 asks the renderer for the corner). FNV_FPS_LAYOUT=top|left overrides.
        static const bool left = [] {
            const char* e = getenv("FNV_FPS_LAYOUT");
            if (e) return strcmp(e, "left") == 0;
#ifdef FNV_GAME_TES5
            return true;
#else
            return false;
#endif
        }();
        const char* sep = left ? "\n" : "  ";
        char b[80];
        double g = gpu_util();
        int n = snprintf(b, sizeof b, "%s%.1f FPS%sCPU %.1f", left ? "\x02" : "", fps, sep, cpu > 999 ? 999.0 : cpu);
        if (g >= 0) snprintf(b + n, sizeof b - n, "%sGPU %.0f%%", sep, g);
        set(b);
    }
    last_t = t;
    memcpy(last, cur, sizeof last);
}

void renderer_thread(void*)
{
    if (!(getenv("FNV_PAD") && !atoi(getenv("FNV_PAD")))) g_pad_probe = 1;   // XInputGetState waits for open_pad
    if (!open_window())
    {
        glog("[gfx] no window: dropping draws\n");
        gfx_drain_forever();
        return;
    }
    glog("[gfx] api: %s\n", g_vulkan ? "vulkan" : "gles");
    Gles* gl = nullptr;
    Vk* vk = nullptr;
    if (g_vulkan && !(vk = vk_create(g_win, g_win_w, g_win_h)))
    {
        glog("[gfx] Vulkan renderer unavailable: falling back to GLES\n");
        SDL_DestroyWindow(g_win);
        g_win = nullptr;
        g_vulkan = false;
        if (!open_gfx_window())
        {
            glog("[gfx] no window: dropping draws\n");
            gfx_drain_forever();
            return;
        }
    }
    if (!vk) gl = gles_create(g_win_w, g_win_h);
    // the "Compiling shaders" screen (first start, new pipeline list, driver update; again after a shader-related
    // setting changed, OP_SHADER_SETTINGS below): events pumped, B or Escape skips
    bool (*tick)() = [] {
        pump_events();
        const Uint8* ks = SDL_GetKeyboardState(nullptr);
        return (g_kb_prev & 0x2000) != 0 || (ks && ks[SDL_SCANCODE_ESCAPE]);
    };
    void (*swap)() = [] { SDL_GL_SwapWindow(g_win); };
    if (vk) vk_precompile(vk, tick);
    else if (gl) gles_precompile(gl, tick, swap);
    bool shader_settings = false;   // OP_SHADER_SETTINGS seen: compile after this frame's Present
    g_pal_gfx_api.store(vk ? 1 : 0, std::memory_order_release);   // the Display menus' Renderer option (pal_display.h)
    D3dRing* r = pal_d3d_ring();
    pthread_setname_np(pthread_self(), "gfx");
    // where the renderer thread's time goes, logged every 300 frames: waiting for packets, the Present blit + swap,
    // and the rest (executing packets)
    double t_idle = 0, t_swap = 0, t_frame0 = now_s();
    uint32_t nframes = 0;
    for (;;)
    {
        uint32_t rd = r->read, w = __atomic_load_n(&r->write, __ATOMIC_ACQUIRE);
        if (rd == w)
        {
            double t0 = now_s();
            usleep(200);
            t_idle += now_s() - t0;
            continue;
        }
        uint32_t op = M32(r->data + rd), len = M32(r->data + rd + 4);
        if (op == OP_WRAP)
        {
            __atomic_store_n(&r->read, 0u, __ATOMIC_RELEASE);
            continue;
        }
        const uint32_t* p = (const uint32_t*)(uintptr_t)(r->data + rd + 8);
        if (op == OP_SHADER_SETTINGS) shader_settings = true;
        else if (vk) vk_packet(vk, op, p, len);
        else gles_packet(gl, op, p, len);
        if (op == OP_PRESENT)
        {
            double t0 = now_s();
            if (vk) { update_overlay(gl, vk); vk_present(vk); }
            else
            {
                update_overlay(gl, vk);
                gles_present(gl);
                SDL_GL_SwapWindow(g_win);
            }
            pump_events();
            t_swap += now_s() - t0;
            if (shader_settings)
            {   // between frames: the game thread waits on the ring meanwhile
                shader_settings = false;
                if (vk) vk_settings_recompile(vk, tick);
                else gles_settings_recompile(gl, tick, swap);
                t_frame0 = now_s(); nframes = 0; t_idle = t_swap = 0;
            }
            if (++nframes == 300)
            {
                double total = now_s() - t_frame0;
                glog("[gfx] renderer: %.1f fps; per frame %.1f ms = %.1f idle (waiting for the game) + %.1f present/swap + %.1f packets\n",
                     nframes / total, 1000 * total / nframes, 1000 * t_idle / nframes, 1000 * t_swap / nframes,
                     1000 * (total - t_idle - t_swap) / nframes);
                nframes = 0; t_idle = t_swap = 0; t_frame0 = now_s();
            }
        }
        __atomic_store_n(&r->read, rd + 8 + len, __ATOMIC_RELEASE);
        if (op == OP_PRESENT) __atomic_add_fetch(&r->frames_done, 1, __ATOMIC_RELEASE);
    }
}
}  // namespace

void gfx_drain_forever()
{
    D3dRing* r = pal_d3d_ring();
    for (;;)
    {
        uint32_t rd = r->read, w = __atomic_load_n(&r->write, __ATOMIC_ACQUIRE);
        if (rd == w) { usleep(500); continue; }
        uint32_t op = M32(r->data + rd), len = M32(r->data + rd + 4);
        if (op == OP_WRAP) { __atomic_store_n(&r->read, 0u, __ATOMIC_RELEASE); continue; }
        if (op == OP_PRESENT) __atomic_add_fetch(&r->frames_done, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&r->read, rd + 8 + len, __ATOMIC_RELEASE);
    }
}

bool fnv_linux_frontend_enabled() { return !getenv("FNV_HEADLESS"); }
// The device's GPU (Mali-G31, one core) is the limit with graphics on; this preset roughly doubles the frame rate at
// the porch (11.3 -> 21.5 fps with mediump, measured 2026-12-08): no image-space/HDR, refraction, blur, water
// reflections or actor/canopy shadows, sparse grass, shorter LOD fades, 480x360 scaled to the screen.
// Used when FNV_INI is not set; FNV_GFX_PRESET=none turns it off. (Headless runs keep the INI as it is.)
// Water reflection maps 256x256 (the "!" makes it win over the stock 512 the game saves in FalloutPrefs.ini; no menu
// sets it): at Lake Mead 24.87 -> 29.45 fps, GPU 40.2 -> 33.7 ms, screenshots alike (2026-12-10).
// Texture Size Small (iTexMipMapSkip 2) = the 32 MB texture streaming budget (fnv_hooks.cpp texpool; it no longer drops
// mips): no swap pressure on the H700 in the user's play session (2026-12-16, Large reached 337 MB swap). A player's
// own menu choice wins (not a "!" key).
// The Display sliders the preset did not set fell back to the engine's built-in (high-end) values on a fresh install
// (no FalloutPrefs.ini; user report 2026-12-17): now the stock Low profile's values (low.ini) for specular/light/
// shadow fade, decals, depth of field, radial blur, anisotropy, transparency/water multisampling and water blur;
// grass fade 3000 (Medium: Low's 0 removes the grass the preset keeps sparse). Menu keys, so a player's choice wins.
// Loaded cells stay at the stock 5x5 (uGridsToLoad was 3 until 2026-12-25): quests, scenes and AI are built around 5x5,
// and the H700 showed no cost for 5 in any game (Skyrim Riverwood/outdoor, New Vegas porch/Strip, Fallout 3 Save 13;
// with drawing and CPU-side with draws skipped: all within run-to-run noise).
#ifdef FNV_GAME_TES5
// Skyrim (2026-12-23): the lowest settings the H700 numbers were measured with (docs/skyrim.md: 17 fps at a forest
// save, ~280 draws): 320x240 world, no shadows, decals, grass, water reflections, anti-aliasing or
// depth of field, shorter terrain/LOD distances (the gamepad: tes5_hooks.cpp). Same rules as New Vegas's preset below (a saved choice wins).
const char kLowPreset[] =
    "iSize W:Display=320;iSize H:Display=240;fShadowDistance:Display=0;"
    "iShadowMapResolution:Display=256;iShadowMapResolutionPrimary:Display=256;bTreesReceiveShadows:Display=0;"
    "bDrawLandShadows:Display=0;bShadowsOnGrass:Display=0;iActorShadowCountInt:Display=0;"
    "iActorShadowCountExt:Display=0;iMaxDecalsPerFrame:Display=0;iMaxSkinDecalsPerFrame:Display=0;"
    "uMaxDecals:Decals=0;bDecals:Decals=0;bSkinnedDecals:Decals=0;iMultiSample:Display=0;bFXAAEnabled:Display=0;"
    "iMaxAnisotropy:Display=0;iTexMipMapSkip:Display=2;bAllowCreateGrass:Grass=0;bAllowLoadGrass:Grass=0;"
    "fGrassStartFadeDistance:Grass=0;bUseWaterReflections:Water=0;bReflectLODObjects:Water=0;"
    "bReflectLODLand:Water=0;bReflectSky:Water=0;bReflectLODTrees:Water=0;bUseWaterDisplacements:Water=0;"
    "iWaterReflectWidth:Water=128;iWaterReflectHeight:Water=128;bDoDepthOfField:Imagespace=0;"
    "bDoRadialBlur:Imagespace=0;iRadialBlurLevel:Imagespace=0;fTreeLoadDistance:TerrainManager=0;"
    "fSplitDistanceMult:TerrainManager=0.4;fBlockMaximumDistance:TerrainManager=60000;"
    "fBlockLevel1Distance:TerrainManager=25000;fBlockLevel0Distance:TerrainManager=15000;"
    "bRenderSkinnedTrees:Trees=0;uiMaxSkinnedTreesToRender:Trees=0;fLODFadeOutMultObjects:LOD=1;"
    "fLODFadeOutMultItems:LOD=1;fLODFadeOutMultActors:LOD=2;iMaxDesired:Particles=150;"
    "fLightLODStartFade:Display=200;fSpecularLODStartFade:Display=200;fShadowLODStartFade:Display=0";
#else
const char kLowPreset[] =
    "bImageSpaceEffects:Display=1;bUseRefractionShader:Display=0;bUseWaterRefractions:Water=0;bUseBlurShader:BlurShader=0;"
    "bUseWaterReflections:Water=1;bDoActorShadows:Display=0;bDoCanopyShadowPass:Display=0;"
    "bDoTallGrassEffect:Display=0;iMinGrassSize:Grass=400;fLODFadeOutMultObjects:LOD=2;fLODFadeOutMultItems:LOD=1;"
    "fLODFadeOutMultActors:LOD=3;iSize W:Display=480;iSize H:Display=360;bUse Joystick:Controls=1;"
    "!iWaterReflectWidth:Water=256;!iWaterReflectHeight:Water=256;iTexMipMapSkip:Display=2;"
    "fSpecularLODStartFade:Display=200;fLightLODStartFade:Display=200;fShadowLODStartFade:Display=100;"
    "fGrassStartFadeDistance:Grass=3000;iMaxDecalsPerFrame:Display=2;bDoDepthOfField:Imagespace=0;"
    "iRadialBlurLevel:Imagespace=0;iMaxAnisotropy:Display=1;bTransparencyMultisampling:Display=0;"
    "iWaterMultisamples:Display=1;bUseWaterReflectionBlur:Water=0;iWaterBlurAmount:Water=0;b30GrassVS:Grass=0"
#ifndef FNV_GAME_FO3
    // New Vegas (2027-01-01): the actor scene-graph update on the tasklet threads (stock 0): it moves the ~15%
    // skeleton update off the main thread, +8.2% on the R36S clone at the Strip save (docs/levers.md); the Havok
    // island filter (f_00cb55d0, FNV_HAVOK_STRIP) covers the cell-change crash it once exposed
    ";bTaskletActorSceneGraphUpdates:General=1"
#endif
    ;
#endif

void fnv_linux_frontend_start()
{
    const char* preset = getenv("FNV_GFX_PRESET");
    if (!getenv("FNV_INI") && !(preset && !strcmp(preset, "none")))
    {
        // the preset only answers settings the player has not saved through the game's menus (pal_kernel.cpp
        // ini_lookup); FNV_INI_EXTRA still overrides everything (tests, archive invalidation for loose-file mods)
        setenv("FNV_INI_PRESET", kLowPreset, 1);
        // image space only while a menu is open (the Pip-Boy screen and menu backdrops need it): ~5% faster in the
        // world (user's Goodsprings save 16.4 -> 17.2 fps). The default when neither FNV_IMAGESPACE nor the
        // Settings > Display "Image Space" option (port.ini) says otherwise.
        setenv("FNV_IMAGESPACE_DEFAULT", "menus", 0);
        // occlusion culling against the previous frames' depth (pal_occlusion.h): on unless FNV_OCCLUSION=0
        if (!getenv("FNV_OCCLUSION")) g_pal_occlusion = true;
        glog("[gfx] low settings preset (FNV_GFX_PRESET=none to turn off)%s\n", getenv("FNV_INI_EXTRA") ? " + FNV_INI_EXTRA" : "");
    }
    // texture uploads travel through the ring (a 2048x2048 DXT5 level is 4 MB); the ring is zero-filled guest-arena
    // memory and its write pointer sweeps all of it within minutes, so it is fully resident. 32 MB is 8x the largest
    // level and measured -38 MB of arena with no drops; FNV_RING_MB overrides (a packet larger than the ring is
    // dropped, logged as a gap).
    {
        uint32_t ring_mb = 32;
        if (const char* e = getenv("FNV_RING_MB")) ring_mb = ring_mb ? (uint32_t)atoi(e) : 32;
        if (ring_mb < 8) ring_mb = 8;
        if (ring_mb > 256) ring_mb = 256;
        pal_d3d_enable_ring(ring_mb << 20);
    }
    // the DirectSound mixer, before the game creates buffers: ~85 ms of mixed audio ahead of the device (the mixer
    // keeps real time on its own until the SDL device starts reading)
    if (audio_wanted())
    {
        pal_sound_enable(16384, 4096);
        pal_dshow_enable_sink();            // music: libmpg123 decodes the tracks the DirectShow graphs run
        pal_vorbis_enable_decoder();        // voices: libvorbisfile decodes the Ogg lines (pal_user.cpp)
    }
    fnv_host_spawn(renderer_thread, nullptr);
}
