// Portable platform layer for the recompiled game (docs/RECOMP.md): the Win32 imports implemented in standard C++
// (threads, mutexes, files), so the same code serves the native test host (FNV_PAL=1) and the Emscripten build.
// Guest pointers are host pointers in both (native: the process; wasm32: linear memory).
#pragma once
// the game this build runs (recomp_build_linux.py: FNV_GAME=fo3 defines FNV_GAME_FO3): its My Games folder and exe name
#ifdef FNV_GAME_FO3
#define FNV_MYGAMES "Fallout3"
#define FNV_EXE_NAME "Fallout3.exe"
#elif defined(FNV_GAME_TES5)
#define FNV_MYGAMES "Skyrim"
#define FNV_EXE_NAME "TESV.exe"
#define FNV_INI_BASE "Skyrim"
#else
#define FNV_MYGAMES "FalloutNV"
#define FNV_EXE_NAME "FalloutNV.exe"
#endif
#ifndef FNV_INI_BASE
#define FNV_INI_BASE "Fallout"   // Fallout.ini, Fallout_default.ini, FalloutPrefs.ini (Skyrim: Skyrim*.ini)
#endif
#include "fnv_recomp_host.h"
#include <stddef.h>
#include <atomic>

// Heap use by the platform layer's own allocations, in bytes (problem reports sample them: an OOM names the pool
// that grew). Index: PAL_MEM_*.
enum { PAL_MEM_HEAP, PAL_MEM_TEX, PAL_MEM_BUF, PAL_MEM_VORBIS, PAL_MEM_VORBIS_N, PAL_MEM_SOUND, PAL_MEM_COUNT };
extern int64_t g_pal_mem[PAL_MEM_COUNT];
inline void pal_mem_add(int i, int64_t n) { __atomic_add_fetch(&g_pal_mem[i], n, __ATOMIC_RELAXED); }

struct PalEntry
{
    const char* name;   // the import's name as the exe's import table spells it
    HostFn fn;
};

// The implemented imports, terminated by {nullptr, nullptr}. Groups: pal_kernel.cpp (more to come).
const PalEntry* pal_kernel_entries();
const PalEntry* pal_user_entries();     // pal_user.cpp: user32, gdi32, comctl32, shell32, ole32, mmio, WinSock, Bink, XInput, Steam
const PalEntry* pal_input_entries();    // pal_input.cpp: DirectInput8
void pal_input_script(const char* script);                       // FNV_INPUT_SCRIPT key taps
void pal_input_key(int dik, bool down);                         // host input: DIK_* scan code
void pal_input_mouse(int dx, int dy, int dz, int button, bool down);   // button -1: movement only
// XInput pad 0 (pal_user.cpp): XINPUT_GAMEPAD words (buttons | left trigger << 16 | right trigger << 24, left stick
// x | y << 16, right stick x | y << 16); fed by the browser page or the Linux front end's SDL game controller
extern "C" void fnv_gamepad(int connected, uint32_t buttons, uint32_t left, uint32_t right);
extern void (*g_pal_gamepad_rumble)(uint32_t left, uint32_t right);
extern std::atomic<int> g_pad_probe;   // host pad probe: 0 none (headless, browser), 1 running, 2 done
extern std::atomic<uint32_t> g_pad_script_buttons;                  // FNV_INPUT_SCRIPT "p<hex>" steps, OR-ed into pad 0   // XInputSetState motor speeds (0-65535); host sets
extern std::atomic<uint32_t> g_pad_script_left, g_pad_script_right;   // FNV_INPUT_SCRIPT "L/S<x>/<y>/<ms>" steps: sThumbX | sThumbY << 16 while held
// on-screen keyboard (host_linux_gfx.cpp): Select + Right Stick Click toggles it; renderers draw the panel
extern bool g_kb_active;
extern int g_kb_row, g_kb_col, g_kb_shift, g_kb_caps;   // shift: one-shot (consumed by the next character); caps: sticky
void pal_kb_render(uint32_t* px, int pw, int ph, const uint8_t* (*glyph)(char));   // the panel's pixels (one layout)
// pal_start.cpp: FNV_START=quick begins a new game outside Doc Mitchell's house with the default character
void pal_start_quick();
void pal_start_house();
void pal_start_strip();
bool pal_start_at(const char* spec);   // FNV_START=at:<ref>[,x,y,z[,angle]] (false: bad spec)   // FNV_START=strip: the same opening, then the Strip (Lucky 38 plaza)
bool pal_start_load(const char* name);  // FNV_START=load:<name>: load Saves/<name>.fos from the main menu
void pal_start_save(const char* spec);  // FNV_SAVE=<name>[,seconds]: save once a scripted start has settled
void pal_start_tick(FnvCpu& s);         // main thread, once per keyboard poll
void pal_console_line(const char* line);   // run a console line on the main thread at the next poll (debugging)

// Start-up progress, for the page's loading bar (host_web.cpp fnv_boot). The game thread writes it and the page
// only reads it, so a torn read just shows a stale value for one poll.
//   stage   kBoot* below, only ever increases
//   fetches blocks the file layer fetched from the server (pal_fs_web.cpp; cache hits are not counted)
//   kb      kilobytes in those blocks
//   file    the file of the last fetch, NUL-terminated
enum { kBootMain = 1, kBootMenu = 2, kBootWorld = 3, kBootPorch = 4 };
// retries: requests the browser file layer had to send again (timed out, dropped, or a server error)
struct PalBoot { volatile uint32_t stage, fetches, kb, retries; char file[112]; };
extern PalBoot g_pal_boot;
void pal_boot_stage(uint32_t stage);   // raises g_pal_boot.stage to `stage` (never lowers it)
const PalEntry* pal_sound_entries();
const PalEntry* pal_xaudio2_entries();   // pal_xaudio2.cpp: X3DAudio (Skyrim; empty elsewhere)
// music: the last .mp3 this thread opened through CreateFileA (pal_kernel.cpp). The game's music thread opens the
// track with its own reader right before it builds the DirectShow graph (pal_dshow.cpp), which plays that file.
const char* pal_media_last_open();
void pal_dshow_enable_sink();
void pal_vorbis_enable_decoder();      // browser: ov_* decode through the page (pal_user.cpp)            // browser: graphs drive web/recomp/index.html's music player    // pal_dsound.cpp: DirectSound 8
const PalEntry* pal_d3d9_entries();     // pal_d3d9.cpp: Direct3DCreate9
const PalEntry* pal_d3dx_entries();     // pal_d3dx.cpp: D3DX
// pal_user.cpp: the host's screen size, input messages for the main window, its handle
void pal_user_set_screen(int w, int h);
void pal_user_post(uint32_t msg, uint32_t wp, uint32_t lp);
uint32_t pal_user_main_window();

// Host services the PAL needs (the host provides them):
//   run guest code `fn(arg)` as a new guest thread, on the calling OS thread (it sets up the TEB, stack, TLS)
uint32_t fnv_host_thread_main(uint32_t fn, uint32_t arg);
//   start an OS thread with a native stack big enough for recompiled code (std::thread cannot set one)
//   (returns an OS thread token for fnv_host_set_priority, 0 if the platform has none)
uintptr_t fnv_host_spawn(void (*fn)(void*), void* arg);
//   Win32 priority -15..15 for a thread from fnv_host_spawn (0 token = the calling thread); no-op where unsupported
void fnv_host_set_priority(uintptr_t token, int priority);
//   name an OS thread for tools (top -H, perf); 0 token = the calling thread; no-op where unsupported
void fnv_host_set_thread_name(uintptr_t token, const char* name);

// Memory the guest can address (it keeps the pointer in a u32 or reads through it): COM objects and vtables, D3D
// buffer/lock memory, HeapAlloc, CRITICAL_SECTION mutexes, anything handed back to the game. 32-bit hosts: plain
// malloc. 64-bit hosts: a heap inside the low guest arena, so host and driver allocations can live anywhere.
// low_free accepts only low_alloc/low_calloc pointers (and null).
void* low_alloc(size_t n);
void* low_calloc(size_t n, size_t size);
void low_free(void* p);
inline uint32_t low_u32(const void* p) { return (uint32_t)(uintptr_t)p; }
#if UINTPTR_MAX > 0xffffffffu
// host side of the 64-bit low heap: `size` bytes (a 64 KB multiple) below 4 GB, zero-filled; unmap gives them back
uint32_t fnv_host_low_map(uint32_t size);
uint32_t fnv_host_low_map_fresh(uint32_t size);
void fnv_host_low_unmap(uint32_t addr, uint32_t size);
#endif
//   a handle the PAL did not create (native test host: made by a real DLL): wait on it / close it; -1 = unknown
int64_t fnv_host_wait_foreign(uint32_t h, uint32_t ms);
bool fnv_host_close_foreign(uint32_t h);
//   the guest's own module (its image base), its path, the private documents folder
uint32_t fnv_host_image_base();
const char* fnv_host_exe_path();

// Guest-visible handle values: multiples of 4 from here (Win32 pseudo handles -1/-2 stay distinct)
static const uint32_t kPalHandleBase = 0x00100000u;

inline const char* gstr(uint32_t p) { return (const char*)(uintptr_t)p; }
inline char* gbuf(uint32_t p) { return (char*)(uintptr_t)p; }

// Image space mode (fnv_hooks.cpp): 0 = leave the game's setting alone, else one of these. Read per frame.
enum { kImageSpaceOn = 1, kImageSpaceOff = 2, kImageSpaceMenus = 3, kImageSpaceOffUi = 4 };
extern int g_fnv_ui_window;   // fnv_hooks.cpp: set around InterfaceManager::DrawInterface_Screen (FNV_UI_NATIVE)
int fnv_imagespace_mode();
// Settings > Display "FPS Cap" / "FPS Counter" (fnv_hooks.cpp, port.ini fpscap / fpscounter): the frame-rate cap the
// game thread's Present paces to (0 = none) and whether the fps overlay is shown. Read per frame, any thread.
int fnv_fps_cap();
bool fnv_fps_counter();
bool fnv_fxaa();          // Settings > Display "Anti-aliasing" (fnv_hooks.cpp, port.ini aa): FXAA on the world upscale
// Settings answered by the port ahead of the player's saved INI values (port.ini options that the game reads from its
// INI, such as Resolution): returns the value, or null to fall through. Set by fnv_hooks.cpp; null in builds without it.
extern const char* (*g_pal_ini_port_hook)(const char* app, const char* key);
