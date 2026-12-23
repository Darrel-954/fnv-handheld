// Start mode (FNV_START=load:<save> loads a save made with FNV_SAVE=<name>, see below; FNV_START=quick; =house stays inside, =strip goes on to the Strip): begin a new game outside Doc
// Mitchell's house with the default character, as if the player had taken every default in the opening.
//
// It works through the game's own console path. MenuConsole's "run a line" branch (0x0071c7fc in ConsoleManager::Idle)
// builds a Script on the stack, sets its text and compiles and runs it with the console's ScriptCompiler. This file
// makes the same calls from the main thread, from the keyboard poll (pal_input.cpp), outside rendering:
//   1. Once the main menu has been up for a moment (the start menu exists and the player is in no cell),
//      `coc GSDocMitchellHouse`. From the main menu that starts a fresh game in Doc's house, as New Game does.
//   2. Once the player has been in the world for a moment, the script lines the opening (quest VCG01, FalloutNV.esm)
//      would have run by the time the player walks out of the door:
//      - stage 200 and VGenericTimer event 3: VCG01 done, VMQ01/VCG04 started, VCG02 at stage 5, 8 AM;
//      - default tag skills: VCG01TestSCRIPT's picks with no quiz answers, Guns, Speech and Sneak;
//      - Doc's farewell dialogue:
//        - INFO 001057e4: the Pip-Boy, equipped. The new player already carries it equipped (checked), so only
//          ResetPipBoyManager runs; removing and re-adding the equipped Pip-Boy hung the main thread;
//        - INFO 001057e8: the Courier's note, 4 stimpaks, 18 caps, 6 lockpicks, and a 9mm pistol with 60 rounds
//          (the Guns-tagged branch);
//        - INFO 001057e7: the front door made usable, controls restored, casual mode (the hardcore prompt's
//          default);
//      - the opening's player package and image-space effects removed.
//   3. The player goes out the front door: `player.moveto` the exterior door (GSDocMitchellHouseIntDoorREF's teleport
//      target, 00103e69), which loads the exterior. Once the player is in the new cell, setpos/setangle put them
//      exactly where the door's teleport (XTEL) leads, on Doc's porch.
// The defaults: the name Courier, a male with the default face, SPECIAL 5 each, and no traits.
//
// Base forms and quests are named by form ID: the runtime keeps editor IDs only for references, so the console
// answers "Item 'VCG01' not found" for names (checked in this build). Form IDs come from FalloutNV.esm.
#include "pal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <chrono>
#include <deque>
#include <mutex>
#include <string>
#include <vector>
#include <thread>
#include <iterator>

namespace {
// addresses in FalloutNV.exe 1.4.0.525 (names from the decomp's @fnv annotations)
const uint32_t kPlayer = 0x011dea3c;            // PlayerCharacter* g_thePlayer
const uint32_t kStartMenu = 0x011daac0;         // StartMenu* (exists while the main or pause menu is up)
const uint32_t kRefParentCell = 0x40;           // TESObjectREFR::parentCell
const uint32_t kConsoleInstance = 0x0071b160;   // ConsoleManager::Instance(bool create), cdecl
const uint32_t kScriptCtor = 0x005aa0f0;        // Script::Script()                (thiscall)
const uint32_t kScriptDtor = 0x005aa1a0;        // Script::~Script()
const uint32_t kFormChanged = 0x00484490;       // TESForm::NotifySaveLoadGameOfFormChange()
const uint32_t kScriptSetText = 0x005abe50;     // Script::SetText(const char*)
const uint32_t kScriptCompile = 0x005ac400;     // Script::CompileScriptText(ScriptCompiler*, COMPILER_NAME, TESObjectREFR*)
const uint32_t kCompilerSystemWindow = 1;       // the console's compiler name

const char* const kStartCell = "coc GSDocMitchellHouse";
const char* const kAfterDocsHouse[] = {
    "SetPlayerTagSkill Guns 0",
    "SetPlayerTagSkill Speech 1",
    "SetPlayerTagSkill Sneak 2",
    "SetStage 00104C1C 200",                          // VCG01
    "SetStage 0010A214 5",                            // VCG02
    "player.removescriptpackage",
    "RemoveImageSpaceModifier 00120E95",              // VCG01FadeInFromBlackISFX
    "RemoveImageSpaceModifier 00120E96",              // VCG01PlayerStrainISFX
    "EnablePlayerControls 1 1 1 1 1 1 1",
    "GSDocMitchellHouseIntDoorREF.SetDestroyed 0",
    "ResetPipBoyManager",
    "AddNote 00105BCD",                               // VMQ01CourierNote
    "player.additem 00015169 4 1",                    // Stimpak
    "player.additem 0000000F 18 1",                   // Caps001
    "player.additem 0000000A 6 1",                    // Lockpick
    "player.additem 000E3982 1 1",                    // CondNV9mmPistolLoot
    "player.additem 00096BDF 60 1",                   // Ammo9mm75
    "SetHardcore 0",
    "player.moveto 00103E69",
};
const char* const kOnPorch[] = {
    "player.setpos x -73162.9",
    "player.setpos y 1312.4",
    "player.setpos z 8686.4",
    "player.setangle z 72.8",
};

enum State { kOff, kWaitMenu, kWaitWorld, kWaitOutside, kWaitLoaded, kDone };
State g_state = kOff;
uint32_t g_house_cell;
std::chrono::steady_clock::time_point g_since;
bool g_timing;

// true once `cond` has held for `ms` without a break
bool held(bool cond, int ms)
{
    auto now = std::chrono::steady_clock::now();
    if (!cond) { g_timing = false; return false; }
    if (!g_timing) { g_timing = true; g_since = now; }
    return std::chrono::duration_cast<std::chrono::milliseconds>(now - g_since).count() >= ms;
}

uint32_t this_call(FnvCpu& s, uint32_t fn, uint32_t self, const uint32_t* args, int n)
{
    s.ecx = self;
    return fnv_guest_call(s, fn, args, n);
}

// one console line, run the way the console runs it
void run_line(FnvCpu& s, const char* line)
{
    uint32_t a1 = 1;
    uint32_t console = fnv_guest_call(s, kConsoleInstance, &a1, 1);
    if (!console || !M32(console)) { fnv_host_log("[start] no console\n"); return; }
    uint32_t compiler = M32(console);                                  // ConsoleManager::m_pScriptCompiler
    char* text = (char*)low_calloc(1, strlen(line) + 1);
    strcpy(text, line);
    uint32_t script = low_u32(low_calloc(1, 0x200));           // Script (0x54 bytes) with room to spare
    this_call(s, kScriptCtor, script, nullptr, 0);
    this_call(s, kFormChanged, script, nullptr, 0);
    uint32_t t = low_u32(text);
    this_call(s, kScriptSetText, script, &t, 1);
    uint32_t c[3] = {compiler, kCompilerSystemWindow, 0};               // no selected reference
    this_call(s, kScriptCompile, script, c, 3);
    this_call(s, kScriptDtor, script, nullptr, 0);
    low_free((void*)(uintptr_t)script);
    low_free(text);
    fnv_host_log((std::string("[start] ") + line + "\n").c_str());
}
} // namespace

std::mutex g_queue_mx;
std::deque<std::string> g_queue;     // console lines from the host (pal_console_line), run at the next poll

PalBoot g_pal_boot;
void pal_boot_stage(uint32_t stage)
{
    if (stage > g_pal_boot.stage) g_pal_boot.stage = stage;
}

bool g_house_mode;                   // FNV_START=house: stay inside Doc Mitchell's house (an interior benchmark)
// FNV_START=strip / at:...: after the opening, moveto somewhere else instead of the porch, then these lines there
bool g_dest_mode;
std::string g_dest_moveto;
std::vector<std::string> g_dest_after;
// The Strip's centre (TheStripWorldNew, FalloutNV.esm): Lucky 38's plaza, the Tops and Gomorrah in view, the busiest
// exterior in the game. Like the porch start: moveto a persistent marker there (EmilysCornerMarkerREF 00179aed; moveto
// needs a persistent target, the cell's own COC marker 00156a16 is not loaded until the cell is), then, once in the
// new cell, setpos/setangle to the COC marker's spot. A `coc StripLucky38` run between frames swapped the worldspace
// under the running AI threads and crashed in Havok (bench PC, 0.1 s after the coc).
const char* const kStripCell = "player.moveto 00179AED";
const char* const kOnStrip[] = {
    "player.setpos x 874",
    "player.setpos y 5976",
    "player.setpos z 1064",
    "player.setangle z 270",
};
// FNV_START=load:<name>: from the main menu, `load <name>` (a save made with FNV_SAVE, Saves/<name>.fos), then arrive
// once the player has been in a cell for a moment. Skips the opening and the DLC introduction messages.
std::string g_load_name;
// FNV_SAVE=<name>[,seconds]: after a scripted start has arrived, `save <name>` once the game has been there for
// `seconds` (default 45: the DLC messages arrive ~10 s after the porch) and no message box has been up for 5 s
std::string g_save_name;
int g_save_after = 45;
std::chrono::steady_clock::time_point g_arrived, g_box_seen;
bool g_saved;

static void arrive()
{
    g_state = kDone;
    g_arrived = g_box_seen = std::chrono::steady_clock::now();
    pal_boot_stage(kBootPorch);
}

void pal_start_quick() { g_state = kWaitMenu; }
bool pal_start_load(const char* name)
{
    if (!*name) return false;
    g_state = kWaitMenu;
    g_load_name = name;
    return true;
}
void pal_start_save(const char* spec)
{
    g_save_name = spec;
    size_t c = g_save_name.find(',');
    if (c != std::string::npos) { g_save_after = atoi(g_save_name.c_str() + c + 1); g_save_name.resize(c); }
}
void pal_start_house() { g_state = kWaitMenu; g_house_mode = true; }
void pal_start_strip()
{
    g_state = kWaitMenu;
    g_dest_mode = true;
    g_dest_moveto = kStripCell;
    g_dest_after.assign(std::begin(kOnStrip), std::end(kOnStrip));
}
// FNV_START=at:<ref>[,x,y,z[,angle]]: moveto a persistent reference (hex form ID), then optionally setpos/setangle
bool pal_start_at(const char* spec)
{
    std::vector<std::string> f;
    std::string cur;
    for (const char* p = spec;; ++p)
    {
        if (*p == ',' || !*p) { f.push_back(cur); cur.clear(); if (!*p) break; }
        else cur += *p;
    }
    if (f.empty() || f[0].empty() || (f.size() != 1 && f.size() != 4 && f.size() != 5)) return false;
    g_state = kWaitMenu;
    g_dest_mode = true;
    g_dest_moveto = "player.moveto " + f[0];
    g_dest_after.clear();
    if (f.size() >= 4)
    {
        g_dest_after.push_back("player.setpos x " + f[1]);
        g_dest_after.push_back("player.setpos y " + f[2]);
        g_dest_after.push_back("player.setpos z " + f[3]);
    }
    if (f.size() == 5) g_dest_after.push_back("player.setangle z " + f[4]);
    return true;
}
void pal_console_line(const char* line)
{
    std::lock_guard<std::mutex> lk(g_queue_mx);
    g_queue.push_back(line);
}

// FNV_ROUTE="secs:line;secs:line;...": console lines queued at those seconds after arrival (a travel route for memory
// tests: player.moveto map markers). Each is logged as [route].
void start_route()
{
    const char* e = getenv("FNV_ROUTE");
    if (!e) return;
    std::string all = e;
    std::thread([all]() {
        double done = 0;
        for (size_t a = 0; a <= all.size();)
        {
            size_t b = all.find(';', a);
            if (b == std::string::npos) b = all.size();
            std::string item = all.substr(a, b - a);
            a = b + 1;
            size_t c = item.find(':');
            if (c == std::string::npos) continue;
            double at = atof(item.c_str());
            if (at > done) std::this_thread::sleep_for(std::chrono::milliseconds((long)((at - done) * 1000)));
            done = at;
            std::string line = item.substr(c + 1);
            char m[200];
            snprintf(m, sizeof m, "[route] %s\n", line.c_str());
            fnv_host_log(m);
            pal_console_line(line.c_str());
        }
    }).detach();
}

// FNV_CONSOLE="line;line;...": extra console lines run on arrival (benchmark experiments, e.g. setgs), no rebuild
void run_extra(FnvCpu& s)
{
    start_route();
    const char* e = getenv("FNV_CONSOLE");
    if (!e) return;
    std::string all = e;
    for (size_t a = 0; a <= all.size();)
    {
        size_t b = all.find(';', a);
        if (b == std::string::npos) b = all.size();
        std::string line = all.substr(a, b - a);
        if (!line.empty()) run_line(s, line.c_str());
        a = b + 1;
    }
}

#ifdef FNV_GAME_TES5
// ---- Skyrim (feasibility test, 2026-12-22): no scripted start yet; the other games' ticks read their own addresses
void tes5_mem_tick(FnvCpu& s);   // tes5_hooks.cpp: buffered-cell purge on memory pressure
void pal_start_tick(FnvCpu& s) { tes5_mem_tick(s); }
#elif defined(FNV_GAME_FO3)
// ---- Fallout 3 (2026-12-22): FNV_START=load:<name> and FNV_SAVE=<name>[,seconds] ----------------------------------------
// No console path yet (Script ctor/SetText/Compile and ConsoleManager are not mapped), so the console's own `load` and
// `save` commands are called below them: their handlers (CommandInfo "LoadGame"/"SaveGame" at 0x011118c8/0x011118a0,
// execute 0x007989f0/0x007a1700) extract the name and call, on the save-load manager [0x0123cad0] (thiscall),
// LoadGame 0x009c3fe0(name, -1, bool second argument, 1) and SaveGame 0x009c4620(name, -1, bool). The main menu is
// "open" when the menu table (f_00b488f0: [0x011ff548] indexed by id - 1001, count at [0x011ff54e]) has StartMenu
// (1013); the player [0x0123c674] (recomp/tools/fo3map globmap: 16 mapped functions) is in no cell (+0x40).
// The other start modes and FNV_CONSOLE/FNV_ROUTE need the console: logged and ignored.
namespace {
const uint32_t kFo3Player = 0x0123c674, kFo3SaveLoad = 0x0123cad0, kFo3Load = 0x009c3fe0, kFo3Save = 0x009c4620;
const uint32_t kFo3Menus = 0x011ff548, kFo3MenuCount = 0x011ff54e, kFo3StartMenu = 1013;
bool fo3_menu_open(uint32_t id) { return id - 1001 < 90 && M8(0x1319c5fu + id) != 0; }   // Menu visibility bytes (as New Vegas's 0x011f308f + id)
// the console command's call: true if the game accepted it
bool fo3_save_load(FnvCpu& s, bool load, const std::string& name)
{
    uint32_t mgr = M32(kFo3SaveLoad);
    if (!mgr) { fnv_host_log("[start] no save-load manager\n"); return false; }
    char* text = (char*)low_calloc(1, name.size() + 1);
    strcpy(text, name.c_str());
    uint32_t eax = s.eax, ecx = s.ecx, edx = s.edx;
    uint32_t a[4] = {low_u32(text), 0xffffffffu, 0, 1};
    uint32_t r = this_call(s, load ? kFo3Load : kFo3Save, mgr, a, load ? 4 : 3);
    s.eax = eax; s.ecx = ecx; s.edx = edx;
    low_free(text);
    char m[300];
    snprintf(m, sizeof m, "[start] %s %s: %s\n", load ? "load" : "save", name.c_str(), (r & 0xff) ? "ok" : "refused");
    fnv_host_log(m);
    return (r & 0xff) != 0;
}
}  // namespace
void fo3_mem_tick(FnvCpu& s);   // fo3_hooks.cpp: the game's memory reclaim on pressure
void pal_start_tick(FnvCpu& s)
{
    fo3_mem_tick(s);
    // FNV_MENU_LOG=1: menus opening and closing (visibility bytes 0x01319c5f + id, ids 1001-1090; 1009 = dialogue)
    static const bool menu_log = getenv("FNV_MENU_LOG") != nullptr;
    if (menu_log)
    {
        static uint8_t prev[90];
        for (uint32_t i = 0; i < 90; ++i)
        {
            uint8_t v = M8(0x01319c5fu + 1001 + i);
            if (v != prev[i])
            {
                char b[64];
                snprintf(b, sizeof b, "[menu] %u %s\n", 1001 + i, v ? "shown" : "hidden");
                fnv_host_log(b);
                prev[i] = v;
            }
        }
    }
    // Image space (fnv_imagespace_mode, fo3_hooks.cpp: FNV_IMAGESPACE, else Settings > Display "Image Space" in port.ini,
    // else the preset's menus): the draw functions (0x009a9ada.. 0x009b27c9) test the byte at 0x0131a3b7, which the
    // renderer fills from bImageSpaceEffects:Display (0x00b68851). "menus" keeps it on only while a menu other than
    // the HUD (1004) and the loading screen (1007) is visible (the Pip-Boy screen and menu backdrops need it).
    if (const int ism = fnv_imagespace_mode())
    {
        bool want = ism == kImageSpaceOn || ism == kImageSpaceOffUi;
        if (ism == kImageSpaceMenus)
            for (uint32_t i = 1001; i <= 1084 && !want; ++i)
                if (i != 1004 && i != 1007 && fo3_menu_open(i)) want = true;
        M8(0x0131a3b7u) = want ? 1 : 0;
    }
    {
        std::lock_guard<std::mutex> lk(g_queue_mx);
        if (!g_queue.empty()) { fnv_host_log("[start] console lines are not supported in Fallout 3 yet: dropped\n"); g_queue.clear(); }
    }
    uint32_t player = M32(kFo3Player);
    uint32_t cell = player ? M32(player + 0x3c) : 0;      // TESObjectREFR::parentCell (+0x40: the extra data list)
    const bool menu = fo3_menu_open(kFo3StartMenu);
    static const bool slog = getenv("FNV_START_LOG") != nullptr;
    static int nlog;
    if (slog && ++nlog % 200 == 0)
    {
        char m[400];
        int k = snprintf(m, sizeof m, "[start] state %d player %08x cell %08x menus %08x count %u open:", (int)g_state, player, cell, M32(kFo3Menus), M16(kFo3MenuCount));
        for (uint32_t id = 1001; id < 1091 && k < 300; ++id) if (M8(0x1319c5fu + id)) k += snprintf(m + k, sizeof m - k, " %u", id);
        snprintf(m + k, sizeof m - k, "\n");
        fnv_host_log(m);
    }
    if (menu && player && !cell) pal_boot_stage(kBootMenu);
    else if (cell && g_pal_boot.stage >= kBootMenu) pal_boot_stage(kBootWorld);
    if (g_state == kDone && !g_saved && !g_save_name.empty() && cell)
    {
        if (std::chrono::steady_clock::now() - g_arrived >= std::chrono::seconds(g_save_after))
        {
            g_saved = true;
            fo3_save_load(s, false, g_save_name);
        }
    }
    if (g_state == kOff || g_state == kDone) return;
    if (g_load_name.empty())
    {
        fnv_host_log("[start] Fallout 3 supports FNV_START=load:<name> only (the other modes need the console)\n");
        g_state = kOff;
        return;
    }
    if (g_state == kWaitMenu)
    {
        if (held(menu && player && !cell, 2500))
        {
            g_state = fo3_save_load(s, true, g_load_name) ? kWaitLoaded : kOff;
            g_timing = false;
        }
    }
    else if (g_state == kWaitLoaded)
    {
        if (held(cell != 0, 3000))
        {
            if (getenv("FNV_CONSOLE") || getenv("FNV_ROUTE")) fnv_host_log("[start] FNV_CONSOLE/FNV_ROUTE need the console: ignored in Fallout 3\n");
            arrive();
        }
    }
}
#else
// called from the keyboard's GetDeviceState: the main thread, once per input poll
void pal_start_tick(FnvCpu& s)
{
    for (;;)
    {
        std::string line;
        {
            std::lock_guard<std::mutex> lk(g_queue_mx);
            if (g_queue.empty()) break;
            line = g_queue.front();
            g_queue.pop_front();
        }
        uint32_t eax = s.eax, ecx = s.ecx, edx = s.edx;
        run_line(s, line.c_str());
        s.eax = eax; s.ecx = ecx; s.edx = edx;
    }
    uint32_t player = M32(kPlayer);
    uint32_t cell = player ? M32(player + kRefParentCell) : 0;
    // start-up progress: the main menu is up, then the player is in a cell
    if (M32(kStartMenu) && player && !cell) pal_boot_stage(kBootMenu);
    else if (cell && g_pal_boot.stage >= kBootMenu) pal_boot_stage(kBootWorld);
    // A message box during a scripted start (the DLCs' introduction messages arrive a few seconds into a new game)
    // pauses the game and ruins the benchmark: accept it with Enter. The game keeps a visibility flag per menu at
    // 0x011f308f + menu id (Menu::SetVisible); MessageMenu is 1001. Scripted starts only (g_state != kOff).
    if (g_state != kOff && cell)
    {
        // a cycle of held keys while the box is up: Down (select the first button: menus start with none selected
        // when driven by keyboard), Enter, then E (activate); each held for several input polls
        static const int kKeys[3] = {0xD0, 0x1C, 0x12};
        static int tick, held = -1, logged;
        if (M8(0x011f308fu + 1001)) g_box_seen = std::chrono::steady_clock::now();
        if (M8(0x011f308fu + 1001) || held >= 0)
        {
            int phase = (tick / 6) % 3, step = tick % 6;
            if (step == 0 && M8(0x011f308fu + 1001)) { pal_input_key(kKeys[phase], true); held = kKeys[phase]; }
            if (step == 3 && held >= 0) { pal_input_key(held, false); held = -1; }
            if (step == 0 && phase == 0 && logged++ < 10) fnv_host_log("[start] message box up: pressing Down, Enter, E\n");
            ++tick;
        }
        else tick = 0;
    }
    // Image space mode (g_pal_imagespace, fnv_hooks.cpp: FNV_IMAGESPACE=menus|on|off, else the Settings > Display
    // "Image Space" option saved in port.ini, else the graphics preset's menus): the game draws the Pip-Boy screen and
    // the menu backdrops only inside its image-space pass (TESMain_DrawWorld: Main_DrawWorld_RenderedMenu runs only
    // when BSShaderManager_GetImageSpaceEffects(), the byte at 0x011f91a4, is set), which costs ~6% at the porch.
    // "menus" starts with it on (render targets made) and keeps it on only while a menu other than the HUD (1004) and
    // the loading screen (1007) is visible; the flag is read per frame at draw time.
    if (const int ism = fnv_imagespace_mode())
    {
        bool want = ism == kImageSpaceOn || ism == kImageSpaceOffUi;
        if (ism == kImageSpaceMenus)
            for (int i = 1001; i <= 1084 && !want; ++i)
                if (i != 1004 && i != 1007 && M8(0x011f308fu + i)) want = true;
        M8(0x011f91a4u) = want ? 1 : 0;
    }
    // FNV_MENU_LOG=1: log menus opening and closing (visibility flags 0x011f308f + id, ids 1001-1090)
    static const bool menu_log = getenv("FNV_MENU_LOG") != nullptr;
    if (menu_log)
    {
        static uint8_t prev[90];
        for (int i = 0; i < 90; ++i)
        {
            uint8_t v = M8(0x011f308fu + 1001 + i);
            if (v != prev[i])
            {
                char b[64];
                snprintf(b, sizeof b, "[menu] %d %s\n", 1001 + i, v ? "shown" : "hidden");
                fnv_host_log(b);
                prev[i] = v;
            }
        }
        static bool dumped;                       // the control map (OSInputGlobals at *0x011f35cc): 28 bytes each for
        if (cell && !dumped && M32(0x011f35ccu))  // keyboard (+0x1b94), mouse, joystick, controller (+0x1be8)
        {
            dumped = true;
            uint32_t in = M32(0x011f35ccu);
            static const char* names[4] = {"keyboard", "mouse", "joystick", "controller"};
            for (int a = 0; a < 4; ++a)
            {
                std::string line = std::string("[menu] binds ") + names[a] + ":";
                for (int i = 0; i < 28; ++i) { char b[4]; snprintf(b, sizeof b, " %02x", M8(in + 0x1b94 + a * 28 + i)); line += b; }
                fnv_host_log((line + "\n").c_str());
            }
        }
        static int prev_dc = -1;                  // PlayerCharacter disabled-controls flags (+0x680, SetControlsDisabled)
        int dc = player ? M8(player + 0x680) : -1;
        if (dc != prev_dc)
        {
            char b[64];
            snprintf(b, sizeof b, "[menu] player disabled controls: %#x\n", dc);
            fnv_host_log(b);
            prev_dc = dc;
        }
    }
    if (g_state == kDone && !g_saved && !g_save_name.empty() && cell)
    {
        auto now = std::chrono::steady_clock::now();
        using std::chrono::seconds;
        if (now - g_arrived >= seconds(g_save_after) && now - g_box_seen >= seconds(5) && !M8(0x011f308fu + 1001))
        {
            g_saved = true;
            uint32_t eax = s.eax, ecx = s.ecx, edx = s.edx;
            run_line(s, ("save " + g_save_name).c_str());
            s.eax = eax; s.ecx = ecx; s.edx = edx;
        }
    }
    if (g_state == kOff || g_state == kDone) return;
    if (g_state == kWaitMenu)
    {
        if (held(M32(kStartMenu) && player && !cell, 2500))
        {
            uint32_t eax = s.eax, ecx = s.ecx, edx = s.edx;
            run_line(s, g_load_name.empty() ? kStartCell : ("load " + g_load_name).c_str());
            s.eax = eax; s.ecx = ecx; s.edx = edx;
            g_state = g_load_name.empty() ? kWaitWorld : kWaitLoaded;
            g_timing = false;
        }
    }
    else if (g_state == kWaitLoaded)
    {
        if (held(cell != 0, 3000))
        {
            uint32_t eax = s.eax, ecx = s.ecx, edx = s.edx;
            run_extra(s);
            s.eax = eax; s.ecx = ecx; s.edx = edx;
            arrive();
        }
    }
    else if (g_state == kWaitWorld)
    {
        if (held(cell != 0, 3000))
        {
            uint32_t eax = s.eax, ecx = s.ecx, edx = s.edx;
            g_house_cell = cell;
            for (const char* line : kAfterDocsHouse)
                if (!g_dest_mode || strncmp(line, "player.moveto", 13)) run_line(s, line);
            if (g_dest_mode) run_line(s, g_dest_moveto.c_str());
            if (g_house_mode) run_extra(s);
            s.eax = eax; s.ecx = ecx; s.edx = edx;
            g_state = kWaitOutside;
            g_timing = false;
            if (g_house_mode) arrive();   // the benchmark's "arrived" stage, here inside
        }
    }
    else if (g_state == kWaitOutside)
    {
        if (held(cell && cell != g_house_cell, 1500))
        {
            uint32_t eax = s.eax, ecx = s.ecx, edx = s.edx;
            if (g_dest_mode)
                for (const std::string& line : g_dest_after) run_line(s, line.c_str());
            else
                for (const char* line : kOnPorch) run_line(s, line);
            run_extra(s);
            s.eax = eax; s.ecx = ecx; s.edx = edx;
            arrive();
        }
    }
}
#endif  // FNV_GAME_TES5 / FNV_GAME_FO3
