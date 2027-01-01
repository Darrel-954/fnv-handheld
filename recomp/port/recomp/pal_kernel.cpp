// PAL kernel group: handles and waitable objects, threads, TLS, critical sections, interlocked operations, time,
// files and directories, INI files, heaps, code pages, process information. Standard C++ only, so it builds for the
// native test host and for Emscripten. Struct layouts are written out (Win32 32-bit offsets).
#include "pal.h"

const char* (*g_pal_ini_port_hook)(const char* app, const char* key) = nullptr;   // pal.h

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>

#include "pal_fs.h"
#include "pal_d3d9.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <shared_mutex>
#include <chrono>
#include <condition_variable>
#include <map>
#include <set>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#include <new>

int64_t g_pal_mem[PAL_MEM_COUNT];

#ifdef FNV_GAME_TES5
extern bool fnv_loading_screen();   // tes5_hooks.cpp (LoadingMenu open?)
#endif
void fnv_host_note_tid(uint32_t tid) __attribute__((weak));   // host_linux.cpp (the stack sampler's lock owner)
namespace {
int strcasecmp_portable(const char* a, const char* b);
// ---- last error -------------------------------------------------------------------------------------------------
thread_local uint32_t t_last_error;
void set_err(uint32_t e) { t_last_error = e; }

// ---- handles ----------------------------------------------------------------------------------------------------
enum ObjType { OBJ_FREE, OBJ_EVENT, OBJ_SEMAPHORE, OBJ_MUTEX, OBJ_THREAD, OBJ_FILE, OBJ_FIND, OBJ_HEAP, OBJ_STD };

struct Obj
{
    ObjType type = OBJ_FREE;
    // waitable state
    bool signaled = false, manual = false;
    int32_t count = 0, max = 0;
    uint32_t owner = 0, recursion = 0;            // mutex
    uint32_t exit_code = 259;                     // thread (STILL_ACTIVE)
    int suspend = 0;
    uint32_t tid = 0;
    uintptr_t os_thread = 0;                      // fnv_host_spawn's token
    int priority = 0;
    // file
    PalFile* f = nullptr;
    std::string path;
    // find
    std::vector<std::string> found;            // full paths
    size_t next = 0;
    int std_id = 0;
    std::vector<struct Waiter*> waiters;          // threads blocked on this object (wait_many), under g_mx
};

std::mutex g_mx;                                  // all handle state
std::condition_variable g_cv;                     // a thread created suspended was resumed (k_CreateThread)
// A blocked thread waits on its own condition variable and is listed on each object it waits for, so a signal wakes
// the threads waiting for that object and no others. With one condition variable for every handle, each SetEvent or
// ReleaseSemaphore woke all of the game's sixty-odd threads, and the one that mattered (the main thread waiting for
// the AI threads, every frame) queued behind them for g_mx.
struct Waiter { std::condition_variable cv; };
void wake(Obj* o) { for (Waiter* w : o->waiters) w->cv.notify_one(); }      // caller holds g_mx
std::vector<Obj*> g_objs;
std::map<std::string, uint32_t> g_named;

uint32_t new_handle(Obj* o)
{
    std::lock_guard<std::mutex> lk(g_mx);
    for (size_t i = 0; i < g_objs.size(); ++i)
        if (!g_objs[i])
        {
            g_objs[i] = o;
            return kPalHandleBase + 4u * (uint32_t)i;
        }
    g_objs.push_back(o);
    return kPalHandleBase + 4u * (uint32_t)(g_objs.size() - 1);
}

Obj* get(uint32_t h)                              // caller holds g_mx or the object is not shared
{
    if (h < kPalHandleBase || (h - kPalHandleBase) % 4) return nullptr;
    size_t i = (h - kPalHandleBase) / 4;
    return i < g_objs.size() ? g_objs[i] : nullptr;
}

std::atomic<uint32_t> g_next_tid{0x100};
thread_local uint32_t t_tid;
uint32_t cur_tid()
{
    if (!t_tid) { t_tid = g_next_tid.fetch_add(4); if (::fnv_host_note_tid) ::fnv_host_note_tid(t_tid); }
    return t_tid;
}

// FNV_WAIT_STATS=1: where the game's main thread (guest tid 0x100) blocks. Times object waits (by guest caller),
// contended critical sections (by caller) and Sleep/yield; pal_d3d9's Present adds the renderer hand-off and calls
// waitstats_frame(), which logs per-frame averages every 300 frames as "[wait]".
namespace waitstats {
static const bool on = getenv("FNV_WAIT_STATS") && atoi(getenv("FNV_WAIT_STATS"));
enum { kObj, kCs, kSleep, kKinds };
static uint64_t us[kKinds];                          // main thread only: no atomics needed
struct Site { uint64_t us; uint32_t n; };
static std::map<uint64_t, Site> sites;               // (kind << 32 | guest caller) -> time, count
inline bool mine() { return on && t_tid == 0x100; }
inline uint64_t now_us()
{
    return (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
inline void add(int kind, uint32_t caller, uint64_t t0)
{
    uint64_t d = now_us() - t0;
    us[kind] += d;
    Site& st = sites[(uint64_t)kind << 32 | caller];
    st.us += d;
    ++st.n;
}
} // namespace waitstats
// FNV_THREAD_LOG=1: each CreateThread's start routine, each thread's Sleep call sites (logged at their first call on
// that thread) and ReleaseSemaphore's callers per second (every 5 s): which guest loops poll or are kept busy
static const bool thread_log = getenv("FNV_THREAD_LOG") && atoi(getenv("FNV_THREAD_LOG"));

} // namespace (anonymous): waitstats_frame is called from pal_d3d9.cpp
// Present (main thread) reports its frame: frames since the last call, microseconds between Presents and blocked on the
// renderer. Every 300 frames logs per-frame milliseconds and the top wait sites.
void waitstats_frame(uint64_t frames, uint64_t frame_us, uint64_t render_wait_us)
{
    using namespace waitstats;
    if (!on) return;
    static uint64_t f0, fu0, rw0;
    if (frames - f0 < 300) return;
    double n = (double)(frames - f0);
    char buf[512];
    snprintf(buf, sizeof buf,
             "[wait] main thread per frame: %.1f ms frame, blocked %.2f renderer + %.2f object waits + %.2f locks + "
             "%.2f sleep/yield\n",
             (frame_us - fu0) / n / 1000.0, (render_wait_us - rw0) / n / 1000.0, us[kObj] / n / 1000.0,
             us[kCs] / n / 1000.0, us[kSleep] / n / 1000.0);
    fnv_host_log(buf);
    std::vector<std::pair<uint64_t, Site>> v(sites.begin(), sites.end());
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second.us > b.second.us; });
    static const char* kinds[] = {"wait", "lock", "sleep"};
    for (size_t i = 0; i < v.size() && i < 6; ++i)
    {
        snprintf(buf, sizeof buf, "[wait]   %-5s from %08x: %.2f ms/frame, %.1f calls/frame\n", kinds[v[i].first >> 32],
                 (uint32_t)v[i].first, v[i].second.us / n / 1000.0, v[i].second.n / n);
        fnv_host_log(buf);
    }
    f0 = frames; fu0 = frame_us; rw0 = render_wait_us;
    for (uint64_t& u : us) u = 0;
    sites.clear();
}
namespace {

// ---- waits ------------------------------------------------------------------------------------------------------
bool ready(Obj* o, uint32_t tid)
{
    switch (o->type)
    {
    case OBJ_EVENT: return o->signaled;
    case OBJ_SEMAPHORE: return o->count > 0;
    case OBJ_MUTEX: return o->recursion == 0 || o->owner == tid;
    case OBJ_THREAD: return o->signaled;
    default: return true;                         // files, std handles: always signaled
    }
}
void consume(Obj* o, uint32_t tid)
{
    if (o->type == OBJ_EVENT && !o->manual) o->signaled = false;
    else if (o->type == OBJ_SEMAPHORE) --o->count;
    else if (o->type == OBJ_MUTEX) { o->owner = tid; ++o->recursion; }
}

uint32_t wait_many(uint32_t n, const uint32_t* hs, bool all, uint32_t ms)
{
    uint32_t tid = cur_tid();
    static thread_local Waiter w;
    std::unique_lock<std::mutex> lk(g_mx);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    for (bool timed_out = false;;)
    {
        if (all)
        {
            bool ok = true;
            for (uint32_t i = 0; i < n && ok; ++i)
            {
                Obj* o = get(hs[i]);
                ok = !o || ready(o, tid);
            }
            if (ok)
            {
                for (uint32_t i = 0; i < n; ++i)
                    if (Obj* o = get(hs[i])) consume(o, tid);
                return 0;
            }
        }
        else
            for (uint32_t i = 0; i < n; ++i)
            {
                Obj* o = get(hs[i]);
                if (!o || ready(o, tid))
                {
                    if (o) consume(o, tid);
                    return i;                         // WAIT_OBJECT_0 + i
                }
            }
        if (ms == 0 || timed_out) return 0x102;       // WAIT_TIMEOUT (checked once more after the time ran out)
        // listed on every object while asleep; a closed handle wakes its waiters too (k_CloseHandle)
        for (uint32_t i = 0; i < n; ++i)
            if (Obj* o = get(hs[i])) o->waiters.push_back(&w);
        if (ms == 0xffffffffu)
            w.cv.wait(lk);
        else
            timed_out = w.cv.wait_until(lk, deadline) == std::cv_status::timeout;
        for (uint32_t i = 0; i < n; ++i)
            if (Obj* o = get(hs[i]))
            {
                auto it = std::find(o->waiters.begin(), o->waiters.end(), &w);
                if (it != o->waiters.end()) o->waiters.erase(it);
            }
    }
}

// ---- strings and paths ------------------------------------------------------------------------------------------
std::string host_path(const char* p)
{
    std::string s(p ? p : "");
#ifndef _WIN32
    for (char& c : s)
        if (c == '\\') c = '/';
#endif
    return s;
}

bool wild_match(const char* pat, const char* str)    // * and ?, case-insensitive (FindFirstFile)
{
    if (!*pat) return !*str;
    if (*pat == '*')
    {
        if (!strcmp(pat, "*") || !strcmp(pat, "*.*")) return true;
        for (const char* s = str;; ++s)
        {
            if (wild_match(pat + 1, s)) return true;
            if (!*s) return false;
        }
    }
    if (!*str) return false;
    if (*pat != '?' && tolower((unsigned char)*pat) != tolower((unsigned char)*str)) return false;
    return wild_match(pat + 1, str + 1);
}

uint64_t to_filetime(int64_t unix_seconds) { return (uint64_t)(unix_seconds + 11644473600LL) * 10000000ull; }

void put_filetime(uint32_t p, uint64_t ft)
{
    if (p) { M32(p) = (uint32_t)ft; M32(p + 4) = (uint32_t)(ft >> 32); }
}

bool stat_path(const std::string& p, PalStat& st) { return pal_fs_stat(p.c_str(), &st); }

void fill_find(uint32_t d, const std::string& full)
{
    memset((void*)(uintptr_t)d, 0, 320);
    PalStat st;
    if (!stat_path(full, st)) return;
    M32(d) = st.dir ? 0x10u : 0x20u;
    uint64_t ft = to_filetime(st.mtime);
    put_filetime(d + 4, ft);
    put_filetime(d + 12, ft);
    put_filetime(d + 20, ft);
    uint64_t size = st.dir ? 0 : st.size;
    M32(d + 28) = (uint32_t)(size >> 32);
    M32(d + 32) = (uint32_t)size;
    size_t slash = full.find_last_of("\\/");
    std::string name = slash == std::string::npos ? full : full.substr(slash + 1);
    strncpy(gbuf(d + 44), name.c_str(), 259);
}

// ---- INI files --------------------------------------------------------------------------------------------------
struct Ini
{
    int64_t mtime = -1;
    uint64_t checked = ~0ull;    // pal_fs_change_count() when mtime was last compared
    std::vector<std::pair<std::string, std::vector<std::pair<std::string, std::string>>>> sections;
};
std::mutex g_ini_mx;
std::unordered_map<std::string, Ini> g_ini;

std::string lower(std::string s)
{
    for (char& c : s) c = (char)tolower((unsigned char)c);
    return s;
}
std::string trim(const std::string& s)
{
    size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}

// The game reads each setting with its own call; a file is re-checked only after something was written through
// pal_fs (in the browser every stat is a request to the server, and start-up reads hundreds of settings).
const Ini& load_ini(const std::string& path)
{
    Ini& ini = g_ini[lower(path)];
    uint64_t changes = pal_fs_change_count();
    if (ini.checked == changes) return ini;
    PalStat st;
    int64_t mt = stat_path(path, st) ? st.mtime : -2;
    ini.checked = changes;
    if (ini.mtime == mt) return ini;
    ini = Ini();
    ini.mtime = mt;
    ini.checked = changes;
    PalFile* f = pal_fs_open(path.c_str(), "rb");
    if (!f) return ini;
    std::string text;
    char chunk[65536];
    for (size_t n; (n = pal_fs_read(chunk, sizeof chunk, f)) > 0;) text.append(chunk, n);
    pal_fs_close(f);
    size_t at = 0;
    while (at < text.size())
    {
        size_t eol = text.find('\n', at);
        std::string raw = text.substr(at, eol == std::string::npos ? std::string::npos : eol - at);
        at = eol == std::string::npos ? text.size() : eol + 1;
        const char* line = raw.c_str();
        std::string l = trim(line);
        if (l.empty() || l[0] == ';') continue;
        if (l[0] == '[')
        {
            size_t e = l.find(']');
            ini.sections.push_back({trim(l.substr(1, e == std::string::npos ? std::string::npos : e - 1)), {}});
            continue;
        }
        size_t eq = l.find('=');
        if (eq == std::string::npos || ini.sections.empty()) continue;
        ini.sections.back().second.push_back({trim(l.substr(0, eq)), trim(l.substr(eq + 1))});
    }
    return ini;
}

// copies a double-null list or a value the way GetPrivateProfileString does; returns the count it reports
uint32_t ini_copy(char* out, uint32_t size, const std::vector<std::string>& items, bool list)
{
    if (!size) return 0;
    if (!list)
    {
        const std::string& v = items.empty() ? std::string() : items[0];
        uint32_t n = (uint32_t)std::min<size_t>(v.size(), size - 1);
        memcpy(out, v.data(), n);
        out[n] = 0;
        return n;
    }
    uint32_t pos = 0;
    for (const std::string& it : items)
    {
        if (pos + it.size() + 2 > size) { if (size >= 2) { out[size - 2] = out[size - 1] = 0; } return size - 2; }
        memcpy(out + pos, it.c_str(), it.size() + 1);
        pos += (uint32_t)it.size() + 1;
    }
    out[pos] = 0;
    return pos;
}

// FNV_INI="uGridsToLoad:General=3;iSize W:Display=960": settings in the game's own "key:section" notation that answer
// before any file does. The page's quality tuner (web/recomp/tuner.js) sets it for the settings the game reads only
// at start-up, so no settings file has to be rewritten.
// Settings are answered in this order:
//   1. FNV_INI and FNV_INI_EXTRA: explicit overrides (tests, the browser's tuner); the last entry for a key wins;
//   2. what the player saved through the game (WritePrivateProfileString), kept in "<file>.port" next to the file;
//   3. FNV_INI_PRESET: a front end's defaults (the Linux graphics build's low preset);
//   4. the file itself.
// So the preset only fills in what the player has not chosen, and a menu change survives the next start. Except: a
// preset key written "!key:section=value" is answered before step 2. For settings no game menu offers (the game
// rewrites all of FalloutPrefs.ini on any settings change, so the saved copy holds the stock value, not a choice).
struct IniOverride { std::string key, section, value; };
std::vector<IniOverride> parse_overrides(std::string text)
{
    std::vector<IniOverride> list;
    {
        size_t at = 0;
        while (at < text.size())
        {
            size_t end = text.find(';', at);
            std::string item = text.substr(at, end == std::string::npos ? std::string::npos : end - at);
            at = end == std::string::npos ? text.size() : end + 1;
            size_t colon = item.find(':'), eq = item.find('=', colon == std::string::npos ? 0 : colon);
            if (colon == std::string::npos || eq == std::string::npos) continue;
            list.push_back({trim(item.substr(0, colon)), trim(item.substr(colon + 1, eq - colon - 1)), trim(item.substr(eq + 1))});
        }
    }
    return list;
}
const std::vector<IniOverride>& ini_overrides()
{
    static const std::vector<IniOverride> v = [] {
        std::string text = getenv("FNV_INI") ? getenv("FNV_INI") : "";
        if (const char* e = getenv("FNV_INI_EXTRA")) text = text + ";" + e;
        return parse_overrides(text);
    }();
    return v;
}
const std::vector<IniOverride>& ini_defaults()
{
    static const std::vector<IniOverride> v = parse_overrides(getenv("FNV_INI_PRESET") ? getenv("FNV_INI_PRESET") : "");
    return v;
}
const std::vector<IniOverride>& ini_forced()             // the preset's "!key" entries, without the '!'
{
    static const std::vector<IniOverride> v = [] {
        std::vector<IniOverride> f;
        for (IniOverride o : parse_overrides(getenv("FNV_INI_PRESET") ? getenv("FNV_INI_PRESET") : ""))
            if (!o.key.empty() && o.key[0] == '!') { o.key.erase(0, 1); f.push_back(o); }
        return f;
    }();
    return v;
}
bool find_override(const std::vector<IniOverride>& list, const char* app, const char* key, std::vector<std::string>& out)
{
    for (auto it = list.rbegin(); it != list.rend(); ++it)
        if (!strcasecmp_portable(it->key.c_str(), key) && !strcasecmp_portable(it->section.c_str(), app))
        {
            out.push_back(it->value);
            return true;
        }
    return false;
}
bool find_in(const Ini& ini, const char* app, const char* key, std::vector<std::string>& out)
{
    for (auto& s : ini.sections)
        if (!strcasecmp_portable(s.first.c_str(), app))
            for (auto& kv : s.second)
                if (!strcasecmp_portable(kv.first.c_str(), key))
                {
                    std::string v = kv.second;
                    if (v.size() >= 2 && (v[0] == '"' || v[0] == '\'') && v.back() == v[0]) v = v.substr(1, v.size() - 2);
                    out.push_back(v);
                    return true;
                }
    return false;
}

bool ini_lookup(const char* file, const char* app, const char* key, std::vector<std::string>& out)
{
    if (app && key)
    {
        if (find_override(ini_overrides(), app, key, out)) return true;
        if (g_pal_ini_port_hook)                           // port.ini options (after explicit test overrides)
            if (const char* v = g_pal_ini_port_hook(app, key)) { out.push_back(v); return true; }
        if (find_override(ini_forced(), app, key, out)) return true;
        std::lock_guard<std::mutex> lk(g_ini_mx);
        if (find_in(load_ini(host_path(file) + ".port"), app, key, out)) return true;
        if (find_override(ini_defaults(), app, key, out)) return true;
    }
    std::lock_guard<std::mutex> lk(g_ini_mx);
    const Ini& ini = load_ini(host_path(file));
    if (!app)
    {
        for (auto& s : ini.sections) out.push_back(s.first);
        return true;
    }
    for (auto& s : ini.sections)
        if (!strcasecmp_portable(s.first.c_str(), app))
        {
            if (!key)
            {
                for (auto& kv : s.second) out.push_back(kv.first);
                return true;
            }
            for (auto& kv : s.second)
                if (!strcasecmp_portable(kv.first.c_str(), key))
                {
                    std::string v = kv.second;
                    if (v.size() >= 2 && (v[0] == '"' || v[0] == '\'') && v.back() == v[0]) v = v.substr(1, v.size() - 2);
                    out.push_back(v);
                    return true;
                }
        }
    return false;
}

// ---- low heap: guest-addressable host allocations (pal.h) --------------------------------------------------------
}  // namespace (the low heap is public, pal.h)

#if UINTPTR_MAX > 0xffffffffu
// Size classes (16-byte steps to 256, then eight per power of two, so internal waste stays under 12.5%) up to
// 256 KB, carved from 1 MB arena chunks and recycled through per-class free lists; bigger blocks are mapped and
// unmapped whole. Chunks track their live-block count: a chunk whose blocks all come back is returned to the
// arena (pages dropped, address reusable by VirtualAlloc) instead of pinning its pages for the process lifetime.
// Classes up to 2 KB also get per-thread caches (batch 8): their alloc/free fast path takes no lock. A block held
// in a thread cache still counts as live; a thread's cache goes back to the global lists when the thread exits.
// A 16-byte header in front of each block: class (or kLowBigClass), magic, size (class size incl. header, or
// mapped size for big blocks), chunk base (small blocks only). User pointers stay 16-byte aligned.
// Free lists are host-side (a released chunk's pages read as zero, so links inside blocks would be lost) and hold
// (block, chunk base, chunk generation): releasing a chunk only bumps its generation; stale entries are dropped
// when popped, or by one compaction once they outnumber the valid ones -- no scan of every list per release.
namespace {
const uint32_t kLowHdr = 16, kLowMagic = 0x4c564e46u /* "FNVL" */, kLowBigClass = 0xffffu, kLowChunk = 1u << 20;
const uint32_t kLowMaxSmall = 256u << 10;
const uint32_t kLowTlsMax = 2048, kLowTlsBatch = 8;
struct LowFree { uint32_t addr, base, gen; };
struct LowChunk { uint32_t cur, end, live, gen; };
struct LowState
{
    std::mutex mx;
    std::vector<uint32_t> sizes;                     // class -> block size (header included)
    uint32_t tls_classes = 0;                        // number of leading classes with thread-local caches
    std::vector<std::vector<LowFree>> free;          // class -> free blocks
    std::unordered_map<uint32_t, LowChunk> chunks;   // chunk base -> state (live chunks only)
    uint32_t open = 0;                               // chunk most recently mapped (carving continues there)
    uint32_t gen = 0;                                // generation counter for new chunks
    size_t entries = 0, stale = 0;                   // free-list entries in total / of released chunks
    LowState()
    {
        for (uint32_t n = 32; n <= 256; n += 16) sizes.push_back(n);
        for (uint32_t p = 256; p < kLowMaxSmall; p *= 2)
            for (uint32_t k = 1; k <= 8; ++k) sizes.push_back(p + k * (p / 8));
        free.assign(sizes.size(), {});
        while (tls_classes < sizes.size() && sizes[tls_classes] <= kLowTlsMax) ++tls_classes;
    }
};
// Never destroyed (thread-exit flushes may run after static destructors); a function-local static, so the first
// use from any thread initialises it and later calls cost one acquire load.
LowState& low_state() { static LowState* st = new LowState; return *st; }
uint32_t low_class(const LowState& st, uint32_t need)
{
    if (need <= 256) return need <= 32 ? 0 : (need - 17) / 16;   // 32,48,..,256 -> 0..14
    return (uint32_t)(std::lower_bound(st.sizes.begin(), st.sizes.end(), need) - st.sizes.begin());
}
void low_stamp(uint32_t a, uint32_t c, uint32_t size, uint32_t base)
{
    M32(a) = c; M32(a + 4) = kLowMagic; M32(a + 8) = size; M32(a + 12) = base;
}
// Carve one block of class `c` from the open chunk, else a fresh chunk (an old chunk's uncarved tail is given up:
// at most one class size per chunk). Lock held.
uint32_t low_carve(LowState& st, uint32_t c)
{
    const uint32_t size = st.sizes[c];
    if (st.open)
    {
        auto it = st.chunks.find(st.open);
        if (it != st.chunks.end() && it->second.end - it->second.cur >= size)
        {
            const uint32_t a = it->second.cur;
            it->second.cur += size; ++it->second.live;
            low_stamp(a, c, size, st.open);
            return a;
        }
    }
    const uint32_t base = fnv_host_low_map(kLowChunk);
    if (!base) return 0;
    st.chunks[base] = { base + size, base + kLowChunk, 1, ++st.gen };
    st.open = base;
    low_stamp(base, c, size, base);
    return base;
}
// Drop every stale entry (all lists): amortised, runs only when stale entries outnumber the valid ones. Lock held.
void low_compact(LowState& st)
{
    for (auto& v : st.free)
        v.erase(std::remove_if(v.begin(), v.end(), [&](const LowFree& f) {
                    auto it = st.chunks.find(f.base);
                    return it == st.chunks.end() || it->second.gen != f.gen; }), v.end());
    st.entries -= st.stale;
    st.stale = 0;
}
// Pop a block of class `c` from the global list, skipping stale entries; it counts as live again. Lock held.
uint32_t low_pop(LowState& st, uint32_t c)
{
    auto& v = st.free[c];
    while (!v.empty())
    {
        const LowFree f = v.back();
        v.pop_back();
        --st.entries;
        auto it = st.chunks.find(f.base);
        if (it == st.chunks.end() || it->second.gen != f.gen) { --st.stale; continue; }
        ++it->second.live;
        return f.addr;
    }
    return 0;
}
// A freed block back to its class list; the chunk is released when its last live block returns. Lock held, magic
// already cleared.
void low_push(LowState& st, uint32_t a)
{
    const uint32_t c = M32(a), base = M32(a + 12);
    auto it = st.chunks.find(base);
    if (it == st.chunks.end()) return;   // cannot happen (header intact, chunk live while a block is out)
    st.free[c].push_back({ a, base, it->second.gen });
    ++st.entries;
    if (--it->second.live) return;
    // every block of the chunk is in a free list now: those entries go stale with the generation
    uint32_t n = 0;
    for (uint32_t p = base; p < it->second.cur; p += M32(p + 8)) ++n;   // carved blocks (headers stay intact)
    st.stale += n;
    if (st.open == base) st.open = 0;
    st.chunks.erase(it);
    fnv_host_low_unmap(base, kLowChunk);
    if (st.stale > 4096 && st.stale * 2 > st.entries) low_compact(st);
}
thread_local bool t_low_dead = false;   // this thread's cache was destroyed (thread exit): global lists only
struct LowTls
{
    std::vector<std::array<uint32_t, kLowTlsBatch>> stack;
    std::vector<uint32_t> count;
    bool init = false;
    ~LowTls()   // thread exit: hand the cached blocks back (else their chunks could never be released)
    {
        if (!init) return;
        LowState& st = low_state();
        std::lock_guard<std::mutex> lk(st.mx);
        for (uint32_t c = 0; c < count.size(); ++c)
            for (uint32_t i = 0; i < count[c]; ++i) low_push(st, stack[c][i]);
        init = false;
        t_low_dead = true;
    }
};
thread_local LowTls g_low_tls;
}  // namespace

void* low_alloc(size_t n)
{
    if (n > 0xf0000000u) return nullptr;
    const uint32_t need = (uint32_t)n + kLowHdr;
    uint32_t a;
    if (need > kLowMaxSmall)
    {
        const uint32_t mapped = (need + 0xffffu) & ~0xffffu;
        a = fnv_host_low_map(mapped);
        if (!a) return nullptr;
        low_stamp(a, kLowBigClass, mapped, 0);
        return (void*)(uintptr_t)(a + kLowHdr);
    }
    LowState& st = low_state();
    const uint32_t c = low_class(st, need);
    if (c < st.tls_classes && !t_low_dead)
    {
        LowTls& t = g_low_tls;
        if (!t.init) { t.stack.assign(st.tls_classes, {}); t.count.assign(st.tls_classes, 0); t.init = true; }
        if (t.count[c])
        {
            a = t.stack[c][--t.count[c]];
            M32(a + 4) = kLowMagic;   // class/size/chunk survive in the header
            return (void*)(uintptr_t)(a + kLowHdr);
        }
        // refill a batch: the global list first, then carving
        std::lock_guard<std::mutex> lk(st.mx);
        uint32_t got = 0;
        while (got < kLowTlsBatch && (a = low_pop(st, c))) t.stack[c][got++] = a;
        while (got < kLowTlsBatch && (a = low_carve(st, c))) t.stack[c][got++] = a;
        if (!got) return nullptr;
        t.count[c] = got - 1;
        a = t.stack[c][got - 1];
        M32(a + 4) = kLowMagic;
        return (void*)(uintptr_t)(a + kLowHdr);
    }
    std::lock_guard<std::mutex> lk(st.mx);
    if ((a = low_pop(st, c))) M32(a + 4) = kLowMagic;
    else if (!(a = low_carve(st, c))) return nullptr;
    return (void*)(uintptr_t)(a + kLowHdr);
}
void* low_calloc(size_t n, size_t size)
{
    if (size && n > 0xf0000000u / size) return nullptr;
    void* p = low_alloc(n * size);
    if (p) memset(p, 0, n * size);        // recycled small blocks hold old data; fresh pages are already zero
    return p;
}
void low_free(void* p)
{
    if (!p) return;
    const uint32_t a = (uint32_t)(uintptr_t)p - kLowHdr;
    if ((uintptr_t)p >> 32 || M32(a + 4) != kLowMagic)
    {
        static std::atomic<int> logged;
        if (logged++ < 8)
        {
            char buf[96];
            snprintf(buf, sizeof buf, "[low] free of %p: not a low-heap block (ignored)%c", p, 10);
            fnv_host_log(buf);
        }
        return;
    }
    M32(a + 4) = 0;
    const uint32_t c = M32(a);
    if (c == kLowBigClass) { fnv_host_low_unmap(a, M32(a + 8)); return; }
    LowState& st = low_state();
    if (c < st.tls_classes && !t_low_dead && g_low_tls.init)
    {
        LowTls& t = g_low_tls;
        if (t.count[c] < kLowTlsBatch) { t.stack[c][t.count[c]++] = a; return; }
        // full: the whole batch and this block go back together (one lock per kLowTlsBatch frees)
        std::lock_guard<std::mutex> lk(st.mx);
        for (uint32_t i = 0; i < t.count[c]; ++i) low_push(st, t.stack[c][i]);
        t.count[c] = 0;
        low_push(st, a);
        return;
    }
    std::lock_guard<std::mutex> lk(st.mx);
    low_push(st, a);
}
#else
void* low_alloc(size_t n) { return malloc(n); }
void* low_calloc(size_t n, size_t size) { return calloc(n, size); }
void low_free(void* p) { free(p); }
#endif

namespace {

// ---- heaps: size-prefixed blocks over the low heap ---------------------------------------------------------------
const uint32_t kHeapHeader = 16;
uint32_t heap_alloc(uint32_t size, bool zero)
{
    uint8_t* p = (uint8_t*)(zero ? low_calloc(1, size + kHeapHeader) : low_alloc(size + kHeapHeader));
    if (!p) return 0;
    pal_mem_add(PAL_MEM_HEAP, size);
    memcpy(p, &size, 4);
    memcpy(p + 4, "FNVH", 4);
    return low_u32(p + kHeapHeader);
}
bool heap_ours(uint32_t p) { return p && !memcmp((void*)(uintptr_t)(p - kHeapHeader + 4), "FNVH", 4); }
uint32_t heap_size(uint32_t p) { return M32(p - kHeapHeader); }
void heap_free(uint32_t p)
{
    if (heap_ours(p))
    {
        pal_mem_add(PAL_MEM_HEAP, -(int64_t)heap_size(p));
        memset((void*)(uintptr_t)(p - kHeapHeader + 4), 0, 4);
        low_free((void*)(uintptr_t)(p - kHeapHeader));
    }
}

// ---- thread start -----------------------------------------------------------------------------------------------
thread_local jmp_buf* t_exit_jmp;
thread_local uint32_t t_exit_code;

std::chrono::steady_clock::time_point g_t0 = std::chrono::steady_clock::now();
// The clocks report an uptime of an hour plus the run time: the game compares tick counts against times it initialises
// to 0 (a near-zero GetTickCount let the loading-menu thread run ahead of start-up and crash on 0x126fac4)
const uint64_t kUptimeMs = 3600000;
uint32_t ticks() { return (uint32_t)(kUptimeMs + std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - g_t0).count()); }

} // namespace

namespace {
int strcasecmp_portable(const char* a, const char* b)
{
    for (;; ++a, ++b)
    {
        int ca = tolower((unsigned char)*a), cb = tolower((unsigned char)*b);
        if (ca != cb || !ca) return ca - cb;
    }
}

#define A(i) harg(s, (i))
#define RET(v, n) return hret(s, (uint32_t)(v), (n))

// ---- errors, process -----------------------------------------------------------------------------------------
void k_GetLastError(FnvCpu& s) { RET(t_last_error, 0); }
void k_SetLastError(FnvCpu& s) { t_last_error = A(0); RET(0, 1); }
void k_GetCurrentThreadId(FnvCpu& s) { RET(cur_tid(), 0); }
void k_GetCurrentProcessId(FnvCpu& s) { RET(0x1234, 0); }
void k_GetCurrentThread(FnvCpu& s) { RET(0xfffffffeu, 0); }
void k_GetCurrentProcess(FnvCpu& s) { RET(0xffffffffu, 0); }
void k_IsDebuggerPresent(FnvCpu& s) { RET(0, 0); }

// ---- interlocked --------------------------------------------------------------------------------------------------
uint32_t* gp(uint32_t a) { return (uint32_t*)(uintptr_t)a; }
void k_InterlockedIncrement(FnvCpu& s) { RET(__atomic_add_fetch(gp(A(0)), 1u, __ATOMIC_SEQ_CST), 1); }
void k_InterlockedDecrement(FnvCpu& s) { RET(__atomic_sub_fetch(gp(A(0)), 1u, __ATOMIC_SEQ_CST), 1); }
void k_InterlockedExchange(FnvCpu& s) { RET(__atomic_exchange_n(gp(A(0)), A(1), __ATOMIC_SEQ_CST), 2); }
void k_InterlockedExchangeAdd(FnvCpu& s) { RET(__atomic_fetch_add(gp(A(0)), A(1), __ATOMIC_SEQ_CST), 2); }
void k_InterlockedCompareExchange(FnvCpu& s)
{
    uint32_t expected = A(2);
    __atomic_compare_exchange_n(gp(A(0)), &expected, A(1), false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    RET(expected, 3);                                 // the initial value, whether or not it was replaced
}

// ---- critical sections: DebugInfo (offset 0) holds the host mutex --------------------------------------------------
std::mutex g_cs_init;
std::recursive_mutex* cs_of(uint32_t cs)
{
    uint32_t m = __atomic_load_n(gp(cs), __ATOMIC_ACQUIRE);
    if (m && m != 0xffffffffu) return (std::recursive_mutex*)(uintptr_t)m;
    std::lock_guard<std::mutex> lk(g_cs_init);
    m = M32(cs);
    if (!m || m == 0xffffffffu)
    {
        m = low_u32(new (low_alloc(sizeof(std::recursive_mutex))) std::recursive_mutex);
        __atomic_store_n(gp(cs), m, __ATOMIC_RELEASE);
    }
    return (std::recursive_mutex*)(uintptr_t)m;
}
void cs_init(uint32_t cs)
{
    memset((void*)(uintptr_t)cs, 0, 24);
    M32(cs + 12) = 0;                                 // OwningThread
    cs_of(cs);
}
void k_InitializeCriticalSection(FnvCpu& s) { cs_init(A(0)); RET(0, 1); }
void k_InitializeCriticalSectionAndSpinCount(FnvCpu& s) { cs_init(A(0)); RET(1, 2); }
void k_EnterCriticalSection(FnvCpu& s)
{
    uint32_t cs = A(0);
    if (waitstats::mine() && !cs_of(cs)->try_lock())
    {
        uint64_t t0 = waitstats::now_us();
        cs_of(cs)->lock();
        waitstats::add(waitstats::kCs, M32(s.esp), t0);
    }
    else if (!waitstats::mine())
        cs_of(cs)->lock();
    M32(cs + 12) = cur_tid();
    ++M32(cs + 8);                                    // RecursionCount (the game never reads it, the CRT might)
    RET(0, 1);
}
void k_TryEnterCriticalSection(FnvCpu& s)
{
    uint32_t cs = A(0);
    if (!cs_of(cs)->try_lock()) RET(0, 1);
    M32(cs + 12) = cur_tid();
    ++M32(cs + 8);
    RET(1, 1);
}
void k_LeaveCriticalSection(FnvCpu& s)
{
    uint32_t cs = A(0);
    if (--M32(cs + 8) == 0) M32(cs + 12) = 0;
    cs_of(cs)->unlock();
    RET(0, 1);
}
void k_DeleteCriticalSection(FnvCpu& s)
{
    uint32_t cs = A(0), m = M32(cs);
    if (m && m != 0xffffffffu)
    {
        ((std::recursive_mutex*)(uintptr_t)m)->~recursive_mutex();
        low_free((void*)(uintptr_t)m);
    }
    M32(cs) = 0;
    RET(0, 1);
}

// ---- TLS ----------------------------------------------------------------------------------------------------------
const uint32_t kTlsSlots = 1088;
std::atomic<bool> g_tls_used[kTlsSlots];
// Windows clears a slot in every thread when it is freed: TlsFree followed by a TlsAlloc that gets the same index
// reads 0 everywhere, not what a thread stored for the slot's previous owner. A thread's value only counts when it
// was stored in the slot's current generation. The model loader's queues keep a per-thread view in a slot: a save
// load rebuilds them, and a stale view pointed at a freed queue (a jump to garbage at 0x0044ce65).
std::atomic<uint32_t> g_tls_gen[kTlsSlots];
thread_local uint32_t t_tls[kTlsSlots];
thread_local uint32_t t_tls_gen[kTlsSlots];
void k_TlsAlloc(FnvCpu& s)
{
    for (uint32_t i = 0; i < kTlsSlots; ++i)
    {
        bool f = false;
        if (g_tls_used[i].compare_exchange_strong(f, true)) RET(i, 0);
    }
    RET(0xffffffffu, 0);
}
void k_TlsFree(FnvCpu& s)
{
    if (A(0) >= kTlsSlots || !g_tls_used[A(0)]) { set_err(87); RET(0, 1); }
    g_tls_gen[A(0)].fetch_add(1);
    g_tls_used[A(0)] = false;
    RET(1, 1);
}
void k_TlsGetValue(FnvCpu& s)
{
    set_err(0);
    uint32_t i = A(0);
    RET(i < kTlsSlots && t_tls_gen[i] == g_tls_gen[i].load(std::memory_order_relaxed) ? t_tls[i] : 0, 1);
}
void k_TlsSetValue(FnvCpu& s)
{
    uint32_t i = A(0);
    if (i < kTlsSlots)
    {
        t_tls[i] = A(1);
        t_tls_gen[i] = g_tls_gen[i].load(std::memory_order_relaxed);
    }
    RET(1, 2);
}

// ---- waitable objects -------------------------------------------------------------------------------------------
uint32_t named_or_new(const char* name, Obj* o, bool* existed)
{
    *existed = false;
    if (name && *name)
    {
        std::lock_guard<std::mutex> lk(g_mx);
        auto it = g_named.find(name);
        if (it != g_named.end()) { *existed = true; delete o; return it->second; }
    }
    uint32_t h = new_handle(o);
    if (name && *name)
    {
        std::lock_guard<std::mutex> lk(g_mx);
        g_named[name] = h;
    }
    return h;
}
void k_CreateEventA(FnvCpu& s)
{
    Obj* o = new Obj;
    o->type = OBJ_EVENT;
    o->manual = A(1) != 0;
    o->signaled = A(2) != 0;
    bool existed;
    uint32_t h = named_or_new(gstr(A(3)), o, &existed);
    set_err(existed ? 183 : 0);
    RET(h, 4);
}
void signal_event(uint32_t h, int how)               // 1 set, 0 reset, 2 pulse
{
    std::lock_guard<std::mutex> lk(g_mx);
    if (Obj* o = get(h))
    {
        o->signaled = how != 0;
        if (how) wake(o);
    }
}
void k_SetEvent(FnvCpu& s) { signal_event(A(0), 1); RET(1, 1); }
void k_ResetEvent(FnvCpu& s) { signal_event(A(0), 0); RET(1, 1); }
void k_PulseEvent(FnvCpu& s) { signal_event(A(0), 1); signal_event(A(0), 0); RET(1, 1); }
void k_CreateSemaphoreA(FnvCpu& s)
{
    Obj* o = new Obj;
    o->type = OBJ_SEMAPHORE;
    o->count = (int32_t)A(1);
    o->max = (int32_t)A(2);
    bool existed;
    uint32_t h = named_or_new(gstr(A(3)), o, &existed);
    set_err(existed ? 183 : 0);
    RET(h, 4);
}
void k_ReleaseSemaphore(FnvCpu& s)
{
    std::lock_guard<std::mutex> lk(g_mx);
    Obj* o = get(A(0));
    if (!o) RET(0, 3);
    if (A(2)) M32(A(2)) = (uint32_t)o->count;
    if (o->count + (int32_t)A(1) > o->max) { set_err(298); RET(0, 3); }
    o->count += (int32_t)A(1);
    wake(o);
    if (thread_log)
    {
        static std::map<uint32_t, uint32_t> by;   // under g_mx
        static auto t0 = std::chrono::steady_clock::now();
        ++by[M32(s.esp)];
        static std::map<std::pair<uint32_t, uint32_t>, uint32_t> sub;   // the tasklet submit (Skyrim 0x00a5ad60): its caller, the task's vtable
        if (M32(s.esp) == 0x00a5add0u) ++sub[{M32(s.esp + 28), M32(M32(s.esp + 32))}];
        const double dt = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        if (dt >= 5)
        {
            for (auto& kv : by)
            {
                char b[96];
                snprintf(b, sizeof b, "[thread] ReleaseSemaphore from %08x: %.0f a second\n", kv.first, kv.second / dt);
                fnv_host_log(b);
            }
            for (auto& kv : sub)
                if (kv.second / dt >= 10)
                {
                    char b[128];
                    snprintf(b, sizeof b, "[thread]   tasklet from %08x, task vtable %08x: %.0f a second\n", kv.first.first, kv.first.second, kv.second / dt);
                    fnv_host_log(b);
                }
            sub.clear();
            by.clear(); t0 = std::chrono::steady_clock::now();
        }
    }
    RET(1, 3);
}
// for host code (fo3_hooks.cpp's quit fix): release a guest semaphore once; false if it is not one or is full
}  // namespace
bool pal_release_semaphore(uint32_t h)
{
    std::lock_guard<std::mutex> lk(g_mx);
    Obj* o = get(h);
    if (!o || o->type != OBJ_SEMAPHORE || o->count + 1 > o->max) return false;
    ++o->count;
    wake(o);
    return true;
}
namespace {
void k_CreateMutexA(FnvCpu& s)
{
    Obj* o = new Obj;
    o->type = OBJ_MUTEX;
    if (A(1)) { o->owner = cur_tid(); o->recursion = 1; }
    bool existed;
    uint32_t h = named_or_new(gstr(A(2)), o, &existed);
    set_err(existed ? 183 : 0);
    RET(h, 3);
}
void k_ReleaseMutex(FnvCpu& s)
{
    std::lock_guard<std::mutex> lk(g_mx);
    Obj* o = get(A(0));
    if (!o || o->owner != cur_tid() || !o->recursion) RET(0, 1);
    if (--o->recursion == 0) { o->owner = 0; wake(o); }
    RET(1, 1);
}
void k_WaitForSingleObject(FnvCpu& s)
{
    uint32_t h = A(0);
    bool ours;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        ours = get(h) != nullptr;
    }
    if (!ours)
    {
        int64_t r = fnv_host_wait_foreign(h, A(1));
        static int logged;
        if (logged++ < 20)
        {
            char buf[128];
            snprintf(buf, sizeof buf, "[pal] wait on a foreign handle %08x (%u ms) -> %08x from %08x%c", h, A(1),
                     (uint32_t)r, M32(s.esp), 10);
            fnv_host_log(buf);
        }
        if (r >= 0) RET((uint32_t)r, 2);
    }
    if (waitstats::mine())
    {
        uint64_t t0 = waitstats::now_us();
        uint32_t r = wait_many(1, &h, false, A(1));
        waitstats::add(waitstats::kObj, M32(s.esp), t0);
        RET(r, 2);
    }
    RET(wait_many(1, &h, false, A(1)), 2);
}
static bool run_apcs(FnvCpu& s);
void k_WaitForSingleObjectEx(FnvCpu& s)
{
    if (A(2) && run_apcs(s)) RET(0xc0, 3);             // alertable with completions queued: WAIT_IO_COMPLETION
    uint32_t h = A(0);
    uint64_t t0 = waitstats::mine() ? waitstats::now_us() : 0;
    uint32_t r = wait_many(1, &h, false, A(1));
    if (t0) waitstats::add(waitstats::kObj, M32(s.esp), t0);
    RET(r, 3);
}
void k_WaitForMultipleObjects(FnvCpu& s)
{
    std::vector<uint32_t> hs(A(0));
    for (uint32_t i = 0; i < A(0); ++i) hs[i] = M32(A(1) + 4 * i);
    uint64_t t0 = waitstats::mine() ? waitstats::now_us() : 0;
    uint32_t r = wait_many(A(0), hs.data(), A(2) != 0, A(3));
    if (t0) waitstats::add(waitstats::kObj, M32(s.esp), t0);
    RET(r, 4);
}
void k_CloseHandle(FnvCpu& s)
{
    std::lock_guard<std::mutex> lk(g_mx);
    uint32_t h = A(0);
    Obj* o = get(h);
    static const bool clog = getenv("FNV_CLOSE_LOG") != nullptr;     // debugging: who closes which handle
    if (clog) { char b[96]; snprintf(b, sizeof b, "[pal] CloseHandle %08x (type %d) from %08x\n", h, o ? (int)o->type : -1, M32(s.esp)); fnv_host_log(b); }
    if (!o) RET(fnv_host_close_foreign(h) ? 1 : 1, 1);
    if (o->type == OBJ_FILE && o->f) pal_fs_close(o->f);
    if (o->type == OBJ_THREAD && !o->signaled) RET(1, 1);   // the thread still uses its object: keep it until it ends
    for (auto it = g_named.begin(); it != g_named.end();)
        it = it->second == h ? g_named.erase(it) : std::next(it);
    g_objs[(h - kPalHandleBase) / 4] = nullptr;
    wake(o);                                          // its waiters find the handle gone and return
    delete o;
    RET(1, 1);
}

// ---- threads --------------------------------------------------------------------------------------------------------
static void sleep_site(uint32_t caller, uint32_t ms)
{
    static thread_local std::set<uint32_t> seen;
    if (!seen.insert(caller).second) return;
    char b[128];
    snprintf(b, sizeof b, "[thread] %08x sleeps from %08x (%u ms)\n", t_tid, caller, ms);
    fnv_host_log(b);
}
void k_CreateThread(FnvCpu& s)
{
    uint32_t fn = A(2), arg = A(3), flags = A(4), ptid = A(5);
    // FNV_TASKLETS=<n>: cap BSWin32TaskletManager's worker pool (thread proc 0x00b023f0), which the engine sizes to a
    // hardcoded 6 (0x00b00a42 push 6, from the Xbox 360). Its constructor (0x00b01d50) stops at the first failed
    // CreateThread and keeps the count it got in [this+0x1c], so failing the rest is a clean cap.
    if (fn == 0x00b023f0u)
    {
        static const int cap = getenv("FNV_TASKLETS") ? atoi(getenv("FNV_TASKLETS")) : 0;
        static std::atomic<int> made{0};
        if (cap > 0 && made.fetch_add(1) >= cap)
        {
            static bool logged;
            if (!logged) { logged = true; fnv_host_log("[thread] tasklet pool capped by FNV_TASKLETS\n"); }
            RET(0, 6);
        }
    }
    Obj* o = new Obj;
    o->type = OBJ_THREAD;
    o->suspend = (flags & 4) ? 1 : 0;              // CREATE_SUSPENDED
    o->tid = g_next_tid.fetch_add(4);
    if (thread_log)
    {
        char b[128];
        snprintf(b, sizeof b, "[thread] %08x created: start %08x, arg %08x, from %08x\n", o->tid, fn, arg, M32(s.esp));
        fnv_host_log(b);
    }
    uint32_t h = new_handle(o);
    struct Start { uint32_t h, fn, arg, tid; };
    o->os_thread = fnv_host_spawn([](void* p) {
        Start st = *(Start*)p;
        delete (Start*)p;
        uint32_t h = st.h, fn = st.fn, arg = st.arg;
        t_tid = st.tid;
        {
            std::unique_lock<std::mutex> lk(g_mx);
            g_cv.wait(lk, [h] { Obj* o = get(h); return !o || o->suspend <= 0; });
        }
        jmp_buf jb;
        t_exit_jmp = &jb;
        uint32_t code;
        if (setjmp(jb) == 0)
            code = fnv_host_thread_main(fn, arg);
        else
            code = t_exit_code;                     // ExitThread
        std::lock_guard<std::mutex> lk(g_mx);
        if (Obj* o = get(h)) { o->exit_code = code; o->signaled = true; wake(o); }
    }, new Start{h, fn, arg, o->tid});
    if (ptid) M32(ptid) = o->tid;
    RET(h, 6);
}
void k_ResumeThread(FnvCpu& s)
{
    std::lock_guard<std::mutex> lk(g_mx);
    Obj* o = get(A(0));
    if (!o) RET(0xffffffffu, 1);
    int prev = o->suspend;
    if (o->suspend > 0) --o->suspend;
    g_cv.notify_all();
    RET(prev, 1);
}
void k_SuspendThread(FnvCpu& s) { RET(0, 1); }      // not used for real by the game (logged by a trap if it matters)
void k_ExitThread(FnvCpu& s)
{
    t_exit_code = A(0);
    if (t_exit_jmp) longjmp(*t_exit_jmp, 1);
    fnv_rtrap(s, 0, "ExitThread on a thread the PAL did not start");
}
void k_GetExitCodeThread(FnvCpu& s)
{
    std::lock_guard<std::mutex> lk(g_mx);
    Obj* o = get(A(0));
    if (A(1)) M32(A(1)) = o ? o->exit_code : 0;
    RET(o != nullptr, 2);
}
void k_true2(FnvCpu& s) { RET(1, 2); }               // SetThreadAffinityMask-like no-ops
// Priorities matter: the loading-menu thread lowers its own priority and polls state the main thread is still
// creating (0x126fac4); at equal priority it got there first
void k_SetThreadPriority(FnvCpu& s)
{
    uint32_t h = A(0);
    int prio = (int)A(1);
    if (h == 0xfffffffeu) { fnv_host_set_priority(0, prio); RET(1, 2); }
    std::lock_guard<std::mutex> lk(g_mx);
    Obj* o = get(h);
    if (!o || o->type != OBJ_THREAD) RET(0, 2);
    o->priority = prio;
    if (o->os_thread) fnv_host_set_priority(o->os_thread, prio);
    RET(1, 2);
}
void k_GetThreadPriorityReal(FnvCpu& s)
{
    std::lock_guard<std::mutex> lk(g_mx);
    Obj* o = get(A(0));
    RET(o ? (uint32_t)o->priority : 0u, 1);
}
void k_true1(FnvCpu& s) { RET(1, 1); }
void k_SetThreadIdealProcessor(FnvCpu& s) { RET(0, 2); }
void k_GetThreadPriority(FnvCpu& s) { RET(0, 1); }
// Sleep on the game's main thread has to end on time: the game's frame limiter (BSTimer::Update, 0x00aa4ee0) sleeps
// what is left of 10 ms every frame that was shorter, and a late return is a late frame. A timed wait in a browser
// worker ends on the operating system's timer tick, which on Windows is 15.6 ms unless the browser has raised the
// timer rate: measured, one frame in twelve took 25 ms instead of 10. So the main thread sleeps in 1 ms steps only
// while those steps come back on time, and spins for the rest (always for the last millisecond and a half). Other
// threads keep the plain sleep: several poll with Sleep(1), and spinning there would hold a core each.
void sleep_on_time(uint32_t ms)
{
    using clock = std::chrono::steady_clock;
    static std::atomic<bool> coarse{false};           // a step overshot: the timer is coarse, spin from now on
    const auto end = clock::now() + std::chrono::milliseconds(ms);
    while (!coarse.load(std::memory_order_relaxed))
    {
        auto left = std::chrono::duration<double, std::milli>(end - clock::now()).count();
        if (left < 2.5) break;
        auto t0 = clock::now();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if (std::chrono::duration<double, std::milli>(clock::now() - t0).count() > 2.5) coarse = true;
    }
    while (clock::now() < end) {}
}
#ifdef FNV_GAME_TES5
// Skyrim's tasklet workers (BSWin32TaskletManager-like pool, thread proc 0x00a5b000, 6 threads) run one task, then
// Sleep(1) (0x00a5b02d) and take the next; a task that is not finished requeues itself (0x00a5af69). The game never
// raises the Windows timer resolution, so there Sleep(1) lasts a timer tick (~15.6 ms) and each worker passes ~64
// times a second; here it lasted 1 ms: ~950 passes a second per worker, ~13,500 requeues a second of one polling
// task (vtable 0x0114c944), ~380 M cycles a second on the clone's A35 cores. FNV_TASKLET_SLEEP=<ms> sets that sleep.
// Default 15 (a Windows timer tick; H700 2026-12-24: outdoor +10.9%, Riverwood +7.3%); =1: the old 1 ms.
static const uint32_t tasklet_sleep = [] { const char* e = getenv("FNV_TASKLET_SLEEP"); return e ? (uint32_t)atoi(e) : 15u; }();
#endif
// Sleep(0) polling back-off (idea from the Skyrim Android port's notes: its job and Havok threads poll with Sleep(0),
// ~1/4 of all CPU samples there): after <count> back-to-back Sleep(0) calls on a thread (each within 200 us of the
// previous), sleep <us> microseconds instead of yielding, so a poller stops holding a core. FNV_SLEEP0_BACKOFF=
// "<count>:<us>" (e.g. 256:20); unset or 0: plain yields.
struct Sleep0Backoff { uint32_t count = 0, us = 0; };
static const Sleep0Backoff sleep0_backoff = [] {
    Sleep0Backoff b;
    if (const char* e = getenv("FNV_SLEEP0_BACKOFF")) { unsigned c = 0, u = 0; if (sscanf(e, "%u:%u", &c, &u) == 2) { b.count = c; b.us = u; } }
    return b;
}();
static void sleep0()
{
    if (!sleep0_backoff.count) { std::this_thread::yield(); return; }
    thread_local uint32_t run = 0;
    thread_local std::chrono::steady_clock::time_point last;
    auto now = std::chrono::steady_clock::now();
    run = (now - last < std::chrono::microseconds(200)) ? run + 1 : 0;
    if (run >= sleep0_backoff.count) std::this_thread::sleep_for(std::chrono::microseconds(sleep0_backoff.us));   // until the streak ends
    else std::this_thread::yield();
    last = std::chrono::steady_clock::now();
}
void k_Sleep(FnvCpu& s)
{
#ifdef FNV_GAME_TES5
    // Load screens run at ~30 fps because the game's main loop sleeps what is left of ~33 ms each frame; skipping
    // those sleeps while the LoadingMenu is open lets cell loads proceed at full speed (the PC mods' approach).
    // Opt-in: FNV_LOAD_UNCAP=1 (default off keeps the stock sleep). Small sleeps (polling) are untouched.
    static const bool load_uncap = [] { const char* e = getenv("FNV_LOAD_UNCAP"); return e && atoi(e) != 0; }();
    if (load_uncap && A(0) >= 25 && fnv_host_is_main_thread())
    {
        static uint32_t skips = 0;
        if (fnv_loading_screen()) { if (++skips % 60 == 1) { char b[80]; snprintf(b, sizeof b, "[loaduncap] skipping main-thread Sleep(%u) at %08x\n", A(0), M32(s.esp)); fnv_host_log(b); } RET(0, 1); }
    }
#endif
    if (thread_log) sleep_site(M32(s.esp), A(0));
#ifdef FNV_GAME_TES5
    if (M32(s.esp) == 0x00a5b02fu && A(0) == 1 && tasklet_sleep != 1)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(tasklet_sleep));
        RET(0, 1);
    }
#endif
    uint64_t t0 = waitstats::mine() ? waitstats::now_us() : 0;
    if (A(0) == 0) sleep0();
#ifdef __EMSCRIPTEN__
    else if (A(0) <= 50 && fnv_host_is_main_thread()) sleep_on_time(A(0));
#endif
    else std::this_thread::sleep_for(std::chrono::milliseconds(A(0)));
    if (t0) waitstats::add(waitstats::kSleep, M32(s.esp), t0);
    RET(0, 1);
}
void k_SleepEx(FnvCpu& s)
{
    if (A(1) && run_apcs(s)) RET(0xc0, 2);             // alertable with completions queued: WAIT_IO_COMPLETION
    uint64_t t0 = waitstats::mine() ? waitstats::now_us() : 0;
    if (A(0) == 0xffffffffu)                           // INFINITE: only a completion can end it (none can arrive
        for (;;) std::this_thread::sleep_for(std::chrono::seconds(1));   // from another thread here)
    std::this_thread::sleep_for(std::chrono::milliseconds(A(0)));
    if (t0) waitstats::add(waitstats::kSleep, M32(s.esp), t0);
    RET(0, 2);
}
void k_SwitchToThread(FnvCpu& s)
{
    uint64_t t0 = waitstats::mine() ? waitstats::now_us() : 0;
    std::this_thread::yield();
    if (t0) waitstats::add(waitstats::kSleep, M32(s.esp), t0);
    RET(1, 0);
}

// ---- time -----------------------------------------------------------------------------------------------------------
void k_GetTickCount(FnvCpu& s) { RET(ticks(), 0); }
void k_timeGetTime(FnvCpu& s) { RET(ticks(), 0); }
void k_QueryPerformanceCounter(FnvCpu& s)
{
    uint64_t t = kUptimeMs * 1000 + (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - g_t0).count();
    M32(A(0)) = (uint32_t)t;
    M32(A(0) + 4) = (uint32_t)(t >> 32);
    RET(1, 1);
}
void k_QueryPerformanceFrequency(FnvCpu& s) { M32(A(0)) = 1000000; M32(A(0) + 4) = 0; RET(1, 1); }
uint64_t now_filetime()
{
    auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    return (uint64_t)us * 10ull + 11644473600ull * 10000000ull;
}
void k_GetSystemTimeAsFileTime(FnvCpu& s) { put_filetime(A(0), now_filetime()); RET(0, 1); }
void filetime_to_systemtime(uint64_t ft, uint32_t st)
{
    int64_t secs = (int64_t)(ft / 10000000ull) - 11644473600LL;
    uint32_t ms = (uint32_t)((ft / 10000ull) % 1000);
    int64_t days = secs / 86400, rem = secs % 86400;
    if (rem < 0) { rem += 86400; --days; }
    // civil from days (Howard Hinnant)
    int64_t z = days + 719468, era = (z >= 0 ? z : z - 146096) / 146097;
    uint32_t doe = (uint32_t)(z - era * 146097), yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t y = (int64_t)yoe + era * 400;
    uint32_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    uint32_t d = doy - (153 * mp + 2) / 5 + 1, m = mp < 10 ? mp + 3 : mp - 9;
    y += m <= 2;
    uint16_t v[8] = {(uint16_t)y, (uint16_t)m, (uint16_t)((days + 4) % 7 < 0 ? (days + 4) % 7 + 7 : (days + 4) % 7),
                     (uint16_t)d, (uint16_t)(rem / 3600), (uint16_t)(rem / 60 % 60), (uint16_t)(rem % 60), (uint16_t)ms};
    memcpy((void*)(uintptr_t)st, v, 16);
}
void k_FileTimeToSystemTime(FnvCpu& s)
{
    uint64_t ft = M32(A(0)) | ((uint64_t)M32(A(0) + 4) << 32);
    filetime_to_systemtime(ft, A(1));
    RET(1, 2);
}
void k_FileTimeToLocalFileTime(FnvCpu& s) { M32(A(1)) = M32(A(0)); M32(A(1) + 4) = M32(A(0) + 4); RET(1, 2); }
void k_CompareFileTime(FnvCpu& s)
{
    uint64_t a = M32(A(0)) | ((uint64_t)M32(A(0) + 4) << 32), b = M32(A(1)) | ((uint64_t)M32(A(1) + 4) << 32);
    RET(a < b ? 0xffffffffu : a > b ? 1u : 0u, 2);
}
void k_GetSystemTime(FnvCpu& s) { filetime_to_systemtime(now_filetime(), A(0)); RET(0, 1); }
void k_GetLocalTime(FnvCpu& s) { filetime_to_systemtime(now_filetime(), A(0)); RET(0, 1); }
void k_GetTimeZoneInformation(FnvCpu& s) { memset((void*)(uintptr_t)A(0), 0, 172); RET(0, 1); }

// ---- files ----------------------------------------------------------------------------------------------------------
uint32_t g_std[3];
void k_GetStdHandle(FnvCpu& s)
{
    int i = (int)(-10 - (int32_t)A(0));
    if (i < 0 || i > 2) RET(0xffffffffu, 1);
    if (!g_std[i])
    {
        Obj* o = new Obj;
        o->type = OBJ_STD;
        o->std_id = i;
        g_std[i] = new_handle(o);
    }
    RET(g_std[i], 1);
}
void k_GetFileType(FnvCpu& s)
{
    std::lock_guard<std::mutex> lk(g_mx);
    Obj* o = get(A(0));
    RET(!o ? 0 : o->type == OBJ_FILE ? 1 : 2, 1);
}
thread_local std::string t_last_media;
static bool fs_trace() { static const bool v = getenv("FNV_FS_TRACE") != nullptr; return v; }
void k_CreateFileA(FnvCpu& s)
{
    std::string p = host_path(gstr(A(0)));
    if (fs_trace()) { char b[600]; snprintf(b, sizeof b, "[fs] CreateFileA %s -> %s\n", gstr(A(0)), p.c_str()); fnv_host_log(b); }
    uint32_t access = A(1), disp = A(4);
    PalStat st;
    bool exists = stat_path(p, st);
    if (exists && st.dir) { set_err(5); RET(0xffffffffu, 7); }
    const char* mode = "rb";
    if (access & 0x40000000u)                          // GENERIC_WRITE
    {
        switch (disp)
        {
        case 1: if (exists) { set_err(80); RET(0xffffffffu, 7); } mode = "w+b"; break;   // CREATE_NEW
        case 2: mode = "w+b"; break;                                                    // CREATE_ALWAYS
        case 3: if (!exists) { set_err(2); RET(0xffffffffu, 7); } mode = "r+b"; break;  // OPEN_EXISTING
        case 4: mode = exists ? "r+b" : "w+b"; break;                                   // OPEN_ALWAYS
        case 5: if (!exists) { set_err(2); RET(0xffffffffu, 7); } mode = "w+b"; break;  // TRUNCATE_EXISTING
        }
    }
    else if (!exists || disp == 1 || disp == 2)
    {
        if (!exists && (disp == 2 || disp == 4 || disp == 1))
            mode = "w+b";
        else { set_err(2); RET(0xffffffffu, 7); }
    }
    PalFile* f = pal_fs_open(p.c_str(), mode);
    if (!f) { set_err(exists ? 32 : 3); RET(0xffffffffu, 7); }
    if (p.size() > 4 && !strcasecmp_portable(p.c_str() + p.size() - 4, ".mp3")) t_last_media = pal_fs_resolve(p.c_str());
    if (p.size() > 4 && !strcasecmp_portable(p.c_str() + p.size() - 4, ".sdp") && !(access & 0x40000000u))
        pal_d3d9_shader_package(p.c_str());               // shader package: which pixel shaders draw water
    Obj* o = new Obj;
    o->type = OBJ_FILE;
    o->f = f;
    o->path = p;
    set_err(exists && (disp == 2 || disp == 4) ? 183 : 0);
    RET(new_handle(o), 7);
}
Obj* file_of(uint32_t h)
{
    std::lock_guard<std::mutex> lk(g_mx);
    Obj* o = get(h);
    return o && (o->type == OBJ_FILE || o->type == OBJ_STD) ? o : nullptr;
}
void k_ReadFile(FnvCpu& s)
{
    Obj* o = file_of(A(0));
    if (!o || !o->f) { if (A(3)) M32(A(3)) = 0; set_err(6); RET(0, 5); }
    size_t n = pal_fs_read(gbuf(A(1)), A(2), o->f);
    if (A(3)) M32(A(3)) = (uint32_t)n;
    RET(1, 5);
}
// ReadFileEx (asynchronous read with a completion routine): Skyrim's streamed sounds (the bigger files, read from
// "Skyrim - Sounds.bsa" through a handle of their own: 0x00a585a0, routine 0x00a58420) wait for it in an alertable
// SleepEx on the issuing thread. Here the read is done at once at the OVERLAPPED's offset, and the completion is
// queued for the calling thread, to run at its next alertable wait (as on Windows: never inside ReadFileEx itself;
// the game marks the request pending after the call returns). It was a stub returning failure: streamed sounds had
// no data (weapon draw/sheathe, 2026-12-24).
struct Apc { uint32_t fn, err, n, ovl; };
thread_local std::vector<Apc> t_apcs;
static std::mutex g_rfx_mx;
void k_ReadFileEx(FnvCpu& s)
{
    Obj* o = file_of(A(0));
    uint32_t buf = A(1), want = A(2), ovl = A(3), fn = A(4);
    if (!o || !o->f || !ovl) { set_err(6); RET(0, 5); }
    int64_t off = (int64_t)(((uint64_t)M32(ovl + 12) << 32) | M32(ovl + 8));
    size_t n = 0;
    {
        std::lock_guard<std::mutex> lk(g_rfx_mx);
        if (pal_fs_seek(o->f, off, SEEK_SET) == 0) n = pal_fs_read(gbuf(buf), want, o->f);
    }
    uint32_t err = (n == 0 && want) ? 38u : 0u;        // ERROR_HANDLE_EOF
    M32(ovl) = err ? 0xc0000011u : 0;                  // Internal: STATUS_END_OF_FILE / STATUS_SUCCESS
    M32(ovl + 4) = (uint32_t)n;                        // InternalHigh: bytes transferred
    t_apcs.push_back({fn, err, (uint32_t)n, ovl});
    set_err(0);
    RET(1, 5);
}
// runs the calling thread's queued completion routines (stdcall: error, bytes, OVERLAPPED*); true if any ran
static bool run_apcs(FnvCpu& s)
{
    if (t_apcs.empty()) return false;
    while (!t_apcs.empty())
    {
        std::vector<Apc> q;
        q.swap(t_apcs);
        for (const Apc& a : q)
        {
            uint32_t args[3] = {a.err, a.n, a.ovl};
            fnv_guest_call(s, a.fn, args, 3);
        }
    }
    return true;
}
void k_WriteFile(FnvCpu& s)
{
    Obj* o = file_of(A(0));
    if (!o) { set_err(6); RET(0, 5); }
    size_t n = A(2);
    if (o->type == OBJ_STD)
        fnv_host_log(std::string(gstr(A(1)), n).c_str());
    else
        n = pal_fs_write(gstr(A(1)), n, o->f);
    if (A(3)) M32(A(3)) = (uint32_t)n;
    RET(1, 5);
}
void k_SetFilePointer(FnvCpu& s)
{
    Obj* o = file_of(A(0));
    if (!o || !o->f) { set_err(6); RET(0xffffffffu, 4); }
    int64_t off = (int32_t)A(1);
    if (A(2)) off = (int64_t)(((uint64_t)M32(A(2)) << 32) | A(1));
    int whence = A(3) == 0 ? SEEK_SET : A(3) == 1 ? SEEK_CUR : SEEK_END;
    if (pal_fs_seek(o->f, off, whence)) { set_err(131); RET(0xffffffffu, 4); }
    int64_t pos = pal_fs_tell(o->f);
    if (A(2)) M32(A(2)) = (uint32_t)((uint64_t)pos >> 32);
    set_err(0);
    RET((uint32_t)pos, 4);
}
void k_GetFileSize(FnvCpu& s)
{
    Obj* o = file_of(A(0));
    if (!o || !o->f) { set_err(6); RET(0xffffffffu, 2); }
    int64_t cur = pal_fs_tell(o->f);
    pal_fs_seek(o->f, 0, SEEK_END);
    int64_t size = pal_fs_tell(o->f);
    pal_fs_seek(o->f, cur, SEEK_SET);
    if (A(1)) M32(A(1)) = (uint32_t)((uint64_t)size >> 32);
    RET((uint32_t)size, 2);
}
void k_GetFileSizeEx(FnvCpu& s)
{
    Obj* o = file_of(A(0));
    if (!o || !o->f) { set_err(6); RET(0, 2); }
    int64_t cur = pal_fs_tell(o->f);
    pal_fs_seek(o->f, 0, SEEK_END);
    int64_t size = pal_fs_tell(o->f);
    pal_fs_seek(o->f, cur, SEEK_SET);
    M32(A(1)) = (uint32_t)size;
    M32(A(1) + 4) = (uint32_t)((uint64_t)size >> 32);
    RET(1, 2);
}
void k_FlushFileBuffers(FnvCpu& s) { if (Obj* o = file_of(A(0))) if (o->f) pal_fs_flush(o->f); RET(1, 1); }
void k_SetEndOfFile(FnvCpu& s) { RET(1, 1); }        // only used after full rewrites here
void k_GetFileTime(FnvCpu& s)
{
    Obj* o = file_of(A(0));
    PalStat st;
    if (!o || !stat_path(o->path, st)) { set_err(6); RET(0, 4); }
    uint64_t ft = to_filetime(st.mtime);
    put_filetime(A(1), ft);
    put_filetime(A(2), ft);
    put_filetime(A(3), ft);
    RET(1, 4);
}
void k_GetFileAttributesA(FnvCpu& s)
{
    PalStat st;
    if (!stat_path(host_path(gstr(A(0))), st))
    {
        if (fs_trace()) { char b[600]; snprintf(b, sizeof b, "[fs] GetFileAttributesA %s: missing\n", gstr(A(0))); fnv_host_log(b); }
        set_err(2); RET(0xffffffffu, 1);
    }
    RET(st.dir ? 0x10u : 0x20u, 1);
}
// (name, GetFileExInfoStandard, WIN32_FILE_ATTRIBUTE_DATA*): attributes, three FILETIMEs (zero), size high/low.
// Skyrim checks files and archives with it (New Vegas never called it).
void k_GetFileAttributesExA(FnvCpu& s)
{
    PalStat st;
    if (!stat_path(host_path(gstr(A(0))), st))
    {
        if (fs_trace()) { char b[600]; snprintf(b, sizeof b, "[fs] GetFileAttributesExA %s: missing\n", gstr(A(0))); fnv_host_log(b); }
        set_err(2); RET(0, 3);
    }
    uint32_t d = A(2);
    memset((void*)(uintptr_t)d, 0, 36);
    M32(d) = st.dir ? 0x10u : 0x20u;
    M32(d + 28) = (uint32_t)(st.size >> 32);
    M32(d + 32) = (uint32_t)st.size;
    RET(1, 3);
}
// (name, buffer length, buffer, file part*): the name as given (game paths are already rooted or relative to the game
// folder, which host_path resolves later). Skyrim's movie player calls it; registered for Skyrim only.
[[maybe_unused]] static void k_GetFullPathNameA(FnvCpu& s)
{
    const char* v = gstr(A(0));
    const uint32_t n = (uint32_t)strlen(v);
    if (A(1) <= n) RET(n + 1, 4);
    memcpy((void*)(uintptr_t)A(2), v, n + 1);
    if (A(3))
    {
        const char* k = strrchr(v, '\\');
        const char* k2 = strrchr(v, '/');
        if (k2 > k) k = k2;
        M32(A(3)) = A(2) + (uint32_t)(k ? k - v + 1 : 0);
    }
    RET(n, 4);
}
void k_CreateDirectoryA(FnvCpu& s)
{
    std::string p = host_path(gstr(A(0)));
    PalStat st;
    if (stat_path(p, st)) { set_err(183); RET(0, 2); }
    RET(pal_fs_mkdir(p.c_str()), 2);
}
void k_DeleteFileA(FnvCpu& s) { RET(pal_fs_remove(host_path(gstr(A(0))).c_str()), 1); }
void k_MoveFileA(FnvCpu& s) { RET(pal_fs_rename(host_path(gstr(A(0))).c_str(), host_path(gstr(A(1))).c_str()), 2); }
void k_CopyFileA(FnvCpu& s)
{
    const std::string from = host_path(gstr(A(0))), to = host_path(gstr(A(1)));
    if (pal_fs_copy(from.c_str(), to.c_str(), A(2) != 0)) RET(1, 3);
    PalStat st;
    if (!stat_path(from, st)) set_err(2); // ERROR_FILE_NOT_FOUND
    else if (A(2) && stat_path(to, st)) set_err(80); // ERROR_FILE_EXISTS
    else set_err(5); // ERROR_ACCESS_DENIED
    RET(0, 3);
}
void k_FindFirstFileA(FnvCpu& s)
{
    std::string pat = host_path(gstr(A(0)));
    size_t slash = pat.find_last_of("\\/");
    std::string dir = slash == std::string::npos ? "." : pat.substr(0, slash), name = slash == std::string::npos ? pat : pat.substr(slash + 1);
    Obj* o = new Obj;
    o->type = OBJ_FIND;
    if (name.find_first_of("*?") == std::string::npos)
    {
        PalStat st;
        if (stat_path(pat, st)) o->found.push_back(pat);
    }
    else
    {
        std::vector<std::string> names;
        pal_fs_list(dir.c_str(), names);
        for (const std::string& n : names)
            if (wild_match(name.c_str(), n.c_str()))
                o->found.push_back(dir + "/" + n);
    }
    if (o->found.empty()) { delete o; set_err(2); RET(0xffffffffu, 2); }
    fill_find(A(1), o->found[0]);
    o->next = 1;
    RET(new_handle(o), 2);
}
void k_FindNextFileA(FnvCpu& s)
{
    Obj* o;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        o = get(A(0));
    }
    if (!o || o->type != OBJ_FIND || o->next >= o->found.size()) { set_err(18); RET(0, 2); }
    fill_find(A(1), o->found[o->next++]);
    RET(1, 2);
}
void k_FindClose(FnvCpu& s)
{
    std::lock_guard<std::mutex> lk(g_mx);
    uint32_t h = A(0);
    if (Obj* o = get(h)) { g_objs[(h - kPalHandleBase) / 4] = nullptr; delete o; }
    RET(1, 1);
}

// ---- INI ------------------------------------------------------------------------------------------------------------
void k_GetPrivateProfileStringA(FnvCpu& s)
{
    const char *app = gstr(A(0)), *key = gstr(A(1)), *def = gstr(A(2)), *file = gstr(A(5));
    char* out = gbuf(A(3));
    uint32_t size = A(4);
    std::vector<std::string> items;
    bool list = !app || !key;
    const bool found = file && ini_lookup(file, app, key, items);
    if (!found)
    {
        items.clear();
        if (!list) items.push_back(def ? trim(def) : std::string());
    }
    // FNV_INI_TRACE=<substring>: log the lookups whose key contains it (case-sensitive), with the answer
    static const char* tr = getenv("FNV_INI_TRACE");
    if (tr && key && strstr(key, tr))
    {
        char b[400];
        snprintf(b, sizeof b, "[ini] %s:%s = '%s'%s (%s)\n", key, app ? app : "", items.empty() ? "" : items[0].c_str(),
                 found ? "" : " default", file ? file : "");
        fnv_host_log(b);
    }
    RET(ini_copy(out, size, items, list), 6);
}
void k_GetPrivateProfileIntA(FnvCpu& s)
{
    std::vector<std::string> items;
    static const char* tr = getenv("FNV_INI_TRACE");
    if (tr && gstr(A(1)) && strstr(gstr(A(1)), tr))
    {
        char b[300];
        snprintf(b, sizeof b, "[ini] int %s:%s (%s)\n", gstr(A(1)), gstr(A(0)) ? gstr(A(0)) : "", gstr(A(3)) ? gstr(A(3)) : "");
        fnv_host_log(b);
    }
    if (!ini_lookup(gstr(A(3)), gstr(A(0)), gstr(A(1)), items) || items.empty()) RET(A(2), 4);
    RET((uint32_t)strtol(items[0].c_str(), nullptr, 0), 4);
}
// Set (value), delete (value null) or drop a whole section (key null) in an INI file, keeping every other line.
bool ini_write(const std::string& path, const char* app, const char* key, const char* value)
{
    std::string text;
    if (PalFile* f = pal_fs_open(path.c_str(), "rb"))
    {
        char chunk[65536];
        for (size_t n; (n = pal_fs_read(chunk, sizeof chunk, f)) > 0;) text.append(chunk, n);
        pal_fs_close(f);
    }
    std::vector<std::string> lines;
    for (size_t at = 0; at < text.size();)
    {
        size_t eol = text.find('\n', at);
        std::string l = text.substr(at, eol == std::string::npos ? std::string::npos : eol - at);
        if (!l.empty() && l.back() == '\r') l.pop_back();
        lines.push_back(l);
        at = eol == std::string::npos ? text.size() : eol + 1;
    }
    int sec = -1, end = (int)lines.size(), hit = -1;
    for (int i = 0; i < (int)lines.size(); ++i)
    {
        std::string t = trim(lines[i]);
        if (!t.empty() && t[0] == '[')
        {
            if (sec >= 0) { end = i; break; }
            size_t e = t.find(']');
            if (!strcasecmp_portable(trim(t.substr(1, e == std::string::npos ? std::string::npos : e - 1)).c_str(), app)) sec = i;
            continue;
        }
        if (sec < 0 || !key || t.empty() || t[0] == ';') continue;
        size_t eq = t.find('=');
        if (eq != std::string::npos && !strcasecmp_portable(trim(t.substr(0, eq)).c_str(), key)) hit = i;
    }
    if (!key)
    {
        if (sec < 0) return true;
        lines.erase(lines.begin() + sec, lines.begin() + end);
    }
    else if (!value) { if (hit >= 0) lines.erase(lines.begin() + hit); else return true; }
    else
    {
        std::string line = std::string(key) + "=" + value;
        if (hit >= 0) { if (lines[hit] == line) return true; lines[hit] = line; }
        else if (sec >= 0)
        {
            int at = end;                                   // after the section's last non-blank line
            while (at > sec + 1 && trim(lines[at - 1]).empty()) --at;
            lines.insert(lines.begin() + at, line);
        }
        else { lines.push_back("[" + std::string(app) + "]"); lines.push_back(line); }
    }
    std::string out;
    for (auto& l : lines) out += l + "\r\n";
    PalFile* f = pal_fs_open(path.c_str(), "w+b");
    if (!f) return false;
    pal_fs_write(out.data(), out.size(), f);
    pal_fs_close(f);
    g_ini.erase(lower(path));
    return true;
}
// WritePrivateProfileStringA(app, key, value, file): the game saves its settings menu here. The file gets the change,
// and "<file>.port" records it as the player's own choice (it then outranks the front end's preset, see ini_lookup).
void k_WritePrivateProfileStringA(FnvCpu& s)
{
    const char *app = gstr(A(0)), *key = gstr(A(1)), *value = gstr(A(2)), *file = gstr(A(3));
    if (!app || !file) RET(0, 4);
    std::string path = host_path(file);
    bool ok;
    {
        std::lock_guard<std::mutex> lk(g_ini_mx);
        ok = ini_write(path, app, key, value) && ini_write(path + ".port", app, key, value);
    }
    static int logged;
    if (logged < 400)
    {
        ++logged;
        char m[300];
        snprintf(m, sizeof m, "[ini] saved [%s] %s=%s in %s%s\n", app, key ? key : "(section)", value ? value : "(deleted)",
                 file, ok ? "" : " (failed)");
        fnv_host_log(m);
    }
    RET(ok ? 1 : 0, 4);
}

// ---- heaps ------------------------------------------------------------------------------------------------------------
void k_HeapCreate(FnvCpu& s) { Obj* o = new Obj; o->type = OBJ_HEAP; RET(new_handle(o), 3); }
void k_GetProcessHeap(FnvCpu& s)
{
    static uint32_t h = [] { Obj* o = new Obj; o->type = OBJ_HEAP; return new_handle(o); }();
    RET(h, 0);
}
void k_HeapDestroy(FnvCpu& s) { RET(1, 1); }
void k_HeapAlloc(FnvCpu& s) { RET(heap_alloc(A(2), (A(1) & 8) != 0), 3); }
void k_HeapFree(FnvCpu& s) { heap_free(A(2)); RET(1, 3); }
void k_HeapSize(FnvCpu& s) { RET(heap_ours(A(2)) ? heap_size(A(2)) : 0xffffffffu, 3); }
void k_HeapReAlloc(FnvCpu& s)
{
    uint32_t p = A(2), size = A(3);
    if (!p) RET(heap_alloc(size, (A(1) & 8) != 0), 4);
    uint32_t old = heap_ours(p) ? heap_size(p) : 0;
    if (A(1) & 0x10) RET(size <= old ? p : 0, 4);       // HEAP_REALLOC_IN_PLACE_ONLY
    uint32_t q = heap_alloc(size, (A(1) & 8) != 0);
    if (!q) RET(0, 4);
    memcpy((void*)(uintptr_t)q, (void*)(uintptr_t)p, std::min(old, size));
    heap_free(p);
    RET(q, 4);
}
void k_HeapValidate(FnvCpu& s) { RET(1, 3); }
void k_LocalAlloc(FnvCpu& s) { RET(heap_alloc(A(1), (A(0) & 0x40) != 0), 2); }
void k_LocalFree(FnvCpu& s) { heap_free(A(0)); RET(0, 1); }
void k_GlobalAlloc(FnvCpu& s) { RET(heap_alloc(A(1), (A(0) & 0x40) != 0), 2); }
void k_GlobalFree(FnvCpu& s) { heap_free(A(0)); RET(0, 1); }

// ---- strings and code pages -----------------------------------------------------------------------------------------
void k_lstrcpyA(FnvCpu& s) { strcpy(gbuf(A(0)), gstr(A(1))); RET(A(0), 2); }
void k_lstrcatA(FnvCpu& s) { strcat(gbuf(A(0)), gstr(A(1))); RET(A(0), 2); }
void k_lstrlenA(FnvCpu& s) { RET(A(0) ? strlen(gstr(A(0))) : 0, 1); }
void k_lstrcmpiA(FnvCpu& s) { RET((uint32_t)strcasecmp_portable(gstr(A(0)), gstr(A(1))), 2); }
void k_GetACP(FnvCpu& s) { RET(1252, 0); }
void k_GetOEMCP(FnvCpu& s) { RET(437, 0); }
void k_IsValidCodePage(FnvCpu& s) { RET(1, 1); }
void k_GetCPInfo(FnvCpu& s)
{
    uint32_t p = A(1);
    memset((void*)(uintptr_t)p, 0, 20);
    M32(p) = 1;                                          // MaxCharSize
    M8(p + 4) = '?';                                     // DefaultChar
    RET(1, 2);
}
void k_MultiByteToWideChar(FnvCpu& s)
{
    const uint8_t* src = (const uint8_t*)gstr(A(2));
    int32_t n = (int32_t)A(3);
    if (n < 0) n = (int32_t)strlen((const char*)src) + 1;
    uint32_t dst = A(4), cap = A(5);
    if (!cap) RET(n, 6);
    int32_t k = std::min<int32_t>(n, (int32_t)cap);
    for (int32_t i = 0; i < k; ++i) *(uint16_t*)(uintptr_t)(dst + 2 * i) = src[i];
    RET(k, 6);
}
void k_WideCharToMultiByte(FnvCpu& s)
{
    const uint16_t* src = (const uint16_t*)(uintptr_t)A(2);
    int32_t n = (int32_t)A(3);
    if (n < 0) { n = 0; while (src[n]) ++n; ++n; }
    uint32_t dst = A(4), cap = A(5);
    if (!cap) RET(n, 8);
    int32_t k = std::min<int32_t>(n, (int32_t)cap);
    for (int32_t i = 0; i < k; ++i) M8(dst + i) = src[i] < 256 ? (uint8_t)src[i] : '?';
    RET(k, 8);
}
void k_LCMapStringW(FnvCpu& s)
{
    uint32_t flags = A(1);
    const uint16_t* src = (const uint16_t*)(uintptr_t)A(2);
    int32_t n = (int32_t)A(3);
    if (n < 0) { n = 0; while (src[n]) ++n; ++n; }
    uint32_t dst = A(4), cap = A(5);
    if (!cap) RET(n, 6);
    int32_t k = std::min<int32_t>(n, (int32_t)cap);
    for (int32_t i = 0; i < k; ++i)
    {
        uint16_t c = src[i];
        if ((flags & 0x100) && c < 128) c = (uint16_t)tolower(c);
        if ((flags & 0x200) && c < 128) c = (uint16_t)toupper(c);
        *(uint16_t*)(uintptr_t)(dst + 2 * i) = c;
    }
    RET(k, 6);
}
void k_GetStringTypeW(FnvCpu& s)
{
    const uint16_t* src = (const uint16_t*)(uintptr_t)A(1);
    int32_t n = (int32_t)A(2);
    if (n < 0) { n = 0; while (src[n]) ++n; ++n; }
    uint16_t* out = (uint16_t*)(uintptr_t)A(3);
    for (int32_t i = 0; i < n; ++i)
    {
        int c = src[i] < 256 ? src[i] : 0;
        uint16_t t = 0;
        if (isupper(c)) t |= 1;
        if (islower(c)) t |= 2;
        if (isdigit(c)) t |= 4;
        if (isspace(c)) t |= 8;
        if (ispunct(c)) t |= 0x10;
        if (iscntrl(c)) t |= 0x20;
        if (c == ' ' || c == '\t') t |= 0x40;
        if (isxdigit(c)) t |= 0x80;
        if (isalpha(c)) t |= 0x100;
        out[i] = t;
    }
    RET(1, 4);
}

// ---- process information --------------------------------------------------------------------------------------------
void k_GetCommandLineA(FnvCpu& s) { static char cl[] = "\"" FNV_EXE_NAME "\""; RET((uintptr_t)cl, 0); }
void k_GetCommandLineW(FnvCpu& s)
{
    static uint16_t cl[32];
    if (!cl[0]) for (int i = 0; FNV_EXE_NAME[i]; ++i) cl[i] = (uint8_t)FNV_EXE_NAME[i];
    RET((uintptr_t)cl, 0);
}
void k_GetStartupInfoA(FnvCpu& s) { memset((void*)(uintptr_t)A(0), 0, 68); M32(A(0)) = 68; RET(0, 1); }
void k_GetEnvironmentStringsW(FnvCpu& s) { static uint16_t env[2] = {0, 0}; RET((uintptr_t)env, 0); }
void k_GetEnvironmentStringsA(FnvCpu& s) { static char env[2] = {0, 0}; RET((uintptr_t)env, 0); }
void k_GetEnvironmentVariableA(FnvCpu& s) { set_err(203); RET(0, 3); }
void k_SetHandleCount(FnvCpu& s) { RET(A(0), 1); }
void k_GetVersionExA(FnvCpu& s)
{
    uint32_t p = A(0);
    M32(p + 4) = 6; M32(p + 8) = 1; M32(p + 12) = 7601; M32(p + 16) = 2;   // Windows 7 SP1, NT platform
    strcpy(gbuf(p + 20), "Service Pack 1");
    RET(1, 1);
}
void k_GetVersion(FnvCpu& s) { RET(0x1db10106u, 0); }
void k_GetSystemInfo(FnvCpu& s)
{
    uint32_t p = A(0);
    memset((void*)(uintptr_t)p, 0, 36);
    M32(p + 4) = 4096;                                  // page size
    M32(p + 8) = 0x10000; M32(p + 12) = 0x7ffeffff;     // application address range
    M32(p + 16) = 0xf;                                  // active processor mask
    M32(p + 20) = 4;                                    // processors
    M32(p + 24) = 586;
    M32(p + 28) = 0x10000;                              // allocation granularity
    RET(0, 1);
}
void k_GlobalMemoryStatusEx(FnvCpu& s)
{
    uint32_t p = A(0);
    uint64_t v[7] = {4ull << 30, 3ull << 30, 8ull << 30, 6ull << 30, 2ull << 30, 1ull << 30, 0};
    M32(p + 4) = 25;
    memcpy((void*)(uintptr_t)(p + 8), v, sizeof v);
    RET(1, 1);
}
void k_GlobalMemoryStatus(FnvCpu& s)
{
    uint32_t p = A(0);
    uint32_t v[8] = {32, 25, 0x7fffffff, 0x60000000, 0x7fffffff, 0x60000000, 0x7ffe0000, 0x40000000};
    memcpy((void*)(uintptr_t)p, v, sizeof v);
    RET(0, 1);
}
void k_GetUserNameA(FnvCpu& s) { strcpy(gbuf(A(0)), "Player"); if (A(1)) M32(A(1)) = 7; RET(1, 2); }
void k_GetComputerNameA(FnvCpu& s) { strcpy(gbuf(A(0)), "PC"); if (A(1)) M32(A(1)) = 2; RET(1, 2); }
void k_GetCurrentDirectoryA(FnvCpu& s)
{
    std::string d = pal_fs_cwd();
    if (A(0) <= d.size()) RET(d.size() + 1, 2);
    strcpy(gbuf(A(1)), d.c_str());
    RET(d.size(), 2);
}
void k_RaiseException(FnvCpu& s)
{
    if (A(0) == 0x406D1388u)                            // SetThreadName for a debugger: name the OS thread
    {
        // THREADNAME_INFO {0x1000, name, thread id (-1: the caller), flags}
        uint32_t info = A(3);
        if (A(2) >= 3 && info && M32(info) == 0x1000u && M32(info + 4))
        {
            const char* name = gstr(M32(info + 4));
            uint32_t tid = M32(info + 8);
            uintptr_t token = 0;
            bool found = tid == 0xffffffffu || tid == cur_tid();
            if (!found)
            {
                std::lock_guard<std::mutex> lk(g_mx);
                for (Obj* o : g_objs)
                    if (o && o->type == OBJ_THREAD && o->tid == tid && o->os_thread) { token = o->os_thread; found = true; break; }
            }
            if (found) fnv_host_set_thread_name(token, name);
            char buf[128];
            snprintf(buf, sizeof buf, "[thread] %08x named \"%s\"%s\n", tid, name, found ? "" : " (unknown thread)");
            fnv_host_log(buf);
        }
        RET(0, 4);
    }
    char buf[128];
    snprintf(buf, sizeof buf, "RaiseException(%08x): guest SEH dispatch is not implemented yet", A(0));
    fnv_rtrap(s, M32(s.esp), buf);
}
void k_OutputDebugStringA(FnvCpu& s) { fnv_host_log("[dbgstr] "); fnv_host_log(gstr(A(0))); RET(0, 1); }
void k_RegOpenKeyExA(FnvCpu& s) { RET(2, 5); }          // ERROR_FILE_NOT_FOUND: no registry
void k_RegQueryValueExA(FnvCpu& s) { RET(2, 6); }
void k_RegCloseKey(FnvCpu& s) { RET(0, 1); }
void k_RegCreateKeyExA(FnvCpu& s) { RET(5, 9); }
void k_RegSetValueExA(FnvCpu& s) { RET(5, 6); }


#if defined(FNV_GAME_FO3) || defined(FNV_GAME_TES5)   // Skyrim (VS2008) may call some of these too
// ---- Fallout 3 (VS2019's CRT): the wide-character and newer kernel32 calls New Vegas never made --------------------
// Wide strings are converted to 8 bits (the game's paths and names are ASCII) and the call goes to the A version,
// with the converted string put in a slot of a small ring the guest can address (host statics lie below 4 GB).
std::string wstr(uint32_t p)
{
    std::string r;
    if (!p) return r;
    for (uint32_t i = 0; i < 4096; i += 2)
    {
        uint16_t c = M16(p + i);
        if (!c) break;
        r += c < 0x80 ? (char)c : '?';
    }
    return r;
}
uint32_t wput(uint32_t dst, const std::string& v, uint32_t cap)   // cap in characters, with the terminator
{
    uint32_t n = 0;
    for (; n < v.size() && n + 1 < cap; ++n) M16(dst + 2 * n) = (uint8_t)v[n];
    if (cap) M16(dst + 2 * n) = 0;
    return n;
}
char g_wa[16][1024];
std::atomic<unsigned> g_wa_next{0};
uint32_t wa_arg(FnvCpu& s, int i)                // argument i (a wide string) replaced by its 8-bit copy
{
    uint32_t p = A(i);
    if (!p) return 0;
    char* b = g_wa[g_wa_next++ & 15];
    std::string v = wstr(p);
    strncpy(b, v.c_str(), 1023); b[1023] = 0;
    uint32_t g = (uint32_t)(uintptr_t)b;
    M32(s.esp + 4u + 4u * (uint32_t)i) = g;
    return g;
}
void k_GetStartupInfoW(FnvCpu& s) { memset((void*)(uintptr_t)A(0), 0, 68); M32(A(0)) = 68; RET(0, 1); }
void k_IsProcessorFeaturePresent(FnvCpu& s)
{
    // what the emulated cpuid offers: cmpxchg8b, MMX, SSE, SSE2, rdtsc; no SSE3, no __fastfail (int 0x29)
    uint32_t f = A(0);
    RET(f == 2 || f == 3 || f == 6 || f == 8 || f == 10, 1);
}
void k_InitializeCriticalSectionEx(FnvCpu& s) { cs_init(A(0)); RET(1, 3); }
void k_InitializeSListHead(FnvCpu& s) { memset((void*)(uintptr_t)A(0), 0, 8); RET(0, 1); }
void k_EncodePointer(FnvCpu& s) { RET(A(0), 1); }
void k_LoadLibraryExW(FnvCpu& s) { RET(0, 3); }  // the CRT probes api-ms-win-* sets and falls back to kernel32
void k_GetModuleHandleExW(FnvCpu& s) { if (A(2)) M32(A(2)) = fnv_host_image_base(); RET(1, 3); }
void k_CreateFileW(FnvCpu& s) { wa_arg(s, 0); k_CreateFileA(s); }
void k_GetFileAttributesW(FnvCpu& s) { wa_arg(s, 0); k_GetFileAttributesA(s); }
void k_CreateEventW(FnvCpu& s) { wa_arg(s, 3); k_CreateEventA(s); }
// MoveFileExW(from, to, flags): the save game is written to "<name>.fos.tmp" and moved over "<name>.fos" with
// MOVEFILE_REPLACE_EXISTING (1); without that flag an existing target fails with ERROR_ALREADY_EXISTS (183)
void k_MoveFileExW(FnvCpu& s)
{
    std::string from = host_path(wstr(A(0)).c_str()), to = host_path(wstr(A(1)).c_str());
    PalStat st;
    if (!(A(2) & 1u) && stat_path(to, st)) { set_err(183); RET(0, 3); }
    bool ok = pal_fs_rename(from.c_str(), to.c_str());
    if (!ok) set_err(stat_path(from, st) ? 5 : 2);
    RET(ok, 3);
}
// condition variables and SRW locks (Vista): VS2019's C++ library looks them up with GetProcAddress and otherwise falls
// back to the Concurrency Runtime. A condition variable is a generation counter; waiters sleep on one host condition
// variable and wake when their counter moves (or on time-out).
std::mutex g_wcv_mx;
std::condition_variable g_wcv;
bool cv_wait(uint32_t cv, uint32_t gen, uint32_t ms)
{
    std::unique_lock<std::mutex> lk(g_wcv_mx);
    auto moved = [&] { return __atomic_load_n(gp(cv), __ATOMIC_ACQUIRE) != gen; };
    if (ms == 0xffffffffu) { g_wcv.wait(lk, moved); return true; }
    return g_wcv.wait_for(lk, std::chrono::milliseconds(ms), moved);
}
void k_InitializeConditionVariable(FnvCpu& s) { M32(A(0)) = 0; RET(0, 1); }
void k_WakeConditionVariable(FnvCpu& s)
{
    { std::lock_guard<std::mutex> lk(g_wcv_mx); __atomic_add_fetch(gp(A(0)), 1u, __ATOMIC_RELEASE); }
    g_wcv.notify_all();                            // (all wake; those whose counter did not move sleep again)
    RET(0, 1);
}
void k_SleepConditionVariableCS(FnvCpu& s)
{
    uint32_t cv = A(0), cs = A(1), ms = A(2), gen = __atomic_load_n(gp(cv), __ATOMIC_ACQUIRE);
    uint32_t rec = M32(cs + 8);
    M32(cs + 8) = 0; M32(cs + 12) = 0;
    for (uint32_t i = 0; i < rec; ++i) cs_of(cs)->unlock();
    bool ok = cv_wait(cv, gen, ms);
    for (uint32_t i = 0; i < rec; ++i) cs_of(cs)->lock();
    M32(cs + 12) = cur_tid(); M32(cs + 8) = rec;
    if (!ok) set_err(1460);                       // ERROR_TIMEOUT
    RET(ok, 3);
}
std::shared_mutex* srw_of(uint32_t l)
{
    uint32_t m = __atomic_load_n(gp(l), __ATOMIC_ACQUIRE);
    if (m) return (std::shared_mutex*)(uintptr_t)m;
    std::lock_guard<std::mutex> lk(g_cs_init);
    m = M32(l);
    if (!m) { m = low_u32(new (low_alloc(sizeof(std::shared_mutex))) std::shared_mutex); __atomic_store_n(gp(l), m, __ATOMIC_RELEASE); }
    return (std::shared_mutex*)(uintptr_t)m;
}
void k_InitializeSRWLock(FnvCpu& s) { M32(A(0)) = 0; RET(0, 1); }
void k_AcquireSRWLockExclusive(FnvCpu& s) { srw_of(A(0))->lock(); RET(0, 1); }
void k_ReleaseSRWLockExclusive(FnvCpu& s) { srw_of(A(0))->unlock(); RET(0, 1); }
void k_AcquireSRWLockShared(FnvCpu& s) { srw_of(A(0))->lock_shared(); RET(0, 1); }
void k_ReleaseSRWLockShared(FnvCpu& s) { srw_of(A(0))->unlock_shared(); RET(0, 1); }
void k_TryAcquireSRWLockExclusive(FnvCpu& s) { RET(srw_of(A(0))->try_lock(), 1); }
void k_SleepConditionVariableSRW(FnvCpu& s)
{
    uint32_t cv = A(0), l = A(1), ms = A(2), shared = A(3) & 1, gen = __atomic_load_n(gp(cv), __ATOMIC_ACQUIRE);
    if (shared) srw_of(l)->unlock_shared(); else srw_of(l)->unlock();
    bool ok = cv_wait(cv, gen, ms);
    if (shared) srw_of(l)->lock_shared(); else srw_of(l)->lock();
    if (!ok) set_err(1460);
    RET(ok, 4);
}
void k_GetFileInformationByHandle(FnvCpu& s)
{
    // BY_HANDLE_FILE_INFORMATION: attributes, 3 FILETIMEs, volume serial, size high/low, links, index high/low
    Obj* o = file_of(A(0));
    if (!o || !o->f) { set_err(6); RET(0, 2); }
    int64_t cur = pal_fs_tell(o->f);
    pal_fs_seek(o->f, 0, SEEK_END);
    int64_t size = pal_fs_tell(o->f);
    pal_fs_seek(o->f, cur, SEEK_SET);
    uint32_t d = A(1);
    memset((void*)(uintptr_t)d, 0, 52);
    M32(d) = 0x20u;                               // FILE_ATTRIBUTE_ARCHIVE
    M32(d + 28) = 1;                              // volume serial
    M32(d + 32) = (uint32_t)((uint64_t)size >> 32);
    M32(d + 36) = (uint32_t)size;
    M32(d + 40) = 1;                              // links
    M32(d + 48) = A(0);                           // file index: the handle (unique while open)
    RET(1, 2);
}
void k_UnhandledExceptionFilter(FnvCpu& s)
{
    // the CRT's fatal paths (invalid parameter, /GS failure, abort) build an exception record and land here
    uint32_t ep = A(0), rec = ep ? M32(ep) : 0, ctx = ep ? M32(ep + 4) : 0;
    char b[200];
    snprintf(b, sizeof b, "UnhandledExceptionFilter: code %08x at %08x (context eip %08x esp %08x)", rec ? M32(rec) : 0,
             rec ? M32(rec + 12) : 0, ctx ? M32(ctx + 0xb8) : 0, ctx ? M32(ctx + 0xc4) : 0);
    if (getenv("FNV_DIAG_TABLE"))                 // bring-up diagnostic: a guest table (count, entries) and vtable slot 1
    {
        uint32_t t = strtoul(getenv("FNV_DIAG_TABLE"), 0, 16), n = M32(t);
        char l[160];
        snprintf(l, sizeof l, "[diag] table %08x: %u entries\n", t, n); fnv_host_log(l);
        for (uint32_t i = 0; i < n && i < 16; ++i)
        {
            uint32_t o = M32(t + 8 + 4 * i), vt = o ? M32(o) : 0;
            snprintf(l, sizeof l, "[diag]   [%u] obj %08x vtable %08x slot1 %08x\n", i, o, vt, vt ? M32(vt + 4) : 0); fnv_host_log(l);
        }
    }
    fnv_rtrap(s, M32(s.esp), b);
}
void k_GetFileAttributesExW(FnvCpu& s)
{
    // (name, GetFileExInfoStandard, WIN32_FILE_ATTRIBUTE_DATA*): attributes, three FILETIMEs (zero), size high/low
    std::string name = wstr(A(0));
    PalStat st;
    if (!stat_path(host_path(name.c_str()), st)) { set_err(2); RET(0, 3); }
    uint32_t d = A(2);
    memset((void*)(uintptr_t)d, 0, 36);
    M32(d) = st.dir ? 0x10u : 0x20u;
    M32(d + 28) = (uint32_t)(st.size >> 32);
    M32(d + 32) = (uint32_t)st.size;
    RET(1, 3);
}
void k_GetCurrentDirectoryW(FnvCpu& s)
{
    std::string d = pal_fs_cwd();
    if (A(0) <= d.size()) RET(d.size() + 1, 2);
    RET(wput(A(1), d, A(0)), 2);
}
void k_GetFullPathNameW(FnvCpu& s)
{
    std::string v = wstr(A(0));
    if (A(1) <= v.size()) RET(v.size() + 1, 4);
    uint32_t n = wput(A(2), v, A(1));
    if (A(3))
    {
        size_t k = v.find_last_of("\\/");
        M32(A(3)) = A(2) + 2u * (uint32_t)(k == std::string::npos ? 0 : k + 1);
    }
    RET(n, 4);
}
void k_SetFilePointerEx(FnvCpu& s)
{
    // (h, distance low, distance high, new position*, method): SetFilePointer(h, low, &high, method) on the same frame
    static uint32_t hi_slot[16];
    static std::atomic<unsigned> next{0};
    uint32_t* hi = &hi_slot[next++ & 15];
    const uint32_t esp = s.esp, out = A(3), method = A(4);
    *hi = A(2);
    M32(esp + 12) = (uint32_t)(uintptr_t)hi;      // argument 2: the high part's address
    M32(esp + 16) = method;                       // argument 3: the method
    k_SetFilePointer(s);
    const uint32_t lo = s.eax;
    if (out) { M32(out) = lo; M32(out + 4) = *hi; }
    hret(s, 1, 5);
    s.esp = esp + 4u + 20u;                       // (k_SetFilePointer already moved esp: set it from the entry value)
}
#endif

const PalEntry kKernel[] = {
    {"GetLastError", k_GetLastError}, {"SetLastError", k_SetLastError},
    {"GetCurrentThreadId", k_GetCurrentThreadId}, {"GetCurrentProcessId", k_GetCurrentProcessId},
    {"GetCurrentThread", k_GetCurrentThread}, {"GetCurrentProcess", k_GetCurrentProcess},
    {"IsDebuggerPresent", k_IsDebuggerPresent},
    {"InterlockedIncrement", k_InterlockedIncrement}, {"InterlockedDecrement", k_InterlockedDecrement},
    {"InterlockedExchange", k_InterlockedExchange}, {"InterlockedExchangeAdd", k_InterlockedExchangeAdd},
    {"InterlockedCompareExchange", k_InterlockedCompareExchange},
    {"InitializeCriticalSection", k_InitializeCriticalSection},
    {"InitializeCriticalSectionAndSpinCount", k_InitializeCriticalSectionAndSpinCount},
    {"EnterCriticalSection", k_EnterCriticalSection}, {"TryEnterCriticalSection", k_TryEnterCriticalSection},
    {"LeaveCriticalSection", k_LeaveCriticalSection}, {"DeleteCriticalSection", k_DeleteCriticalSection},
    {"TlsAlloc", k_TlsAlloc}, {"TlsFree", k_TlsFree}, {"TlsGetValue", k_TlsGetValue}, {"TlsSetValue", k_TlsSetValue},
    {"CreateEventA", k_CreateEventA}, {"SetEvent", k_SetEvent}, {"ResetEvent", k_ResetEvent}, {"PulseEvent", k_PulseEvent},
    {"CreateSemaphoreA", k_CreateSemaphoreA}, {"ReleaseSemaphore", k_ReleaseSemaphore},
    {"CreateMutexA", k_CreateMutexA}, {"ReleaseMutex", k_ReleaseMutex},
    {"WaitForSingleObject", k_WaitForSingleObject}, {"WaitForSingleObjectEx", k_WaitForSingleObjectEx},
    {"WaitForMultipleObjects", k_WaitForMultipleObjects}, {"CloseHandle", k_CloseHandle},
    {"CreateThread", k_CreateThread}, {"ResumeThread", k_ResumeThread}, {"SuspendThread", k_SuspendThread},
    {"ExitThread", k_ExitThread}, {"GetExitCodeThread", k_GetExitCodeThread},
    {"SetThreadPriority", k_SetThreadPriority}, {"SetThreadAffinityMask", k_true2}, {"SetThreadIdealProcessor", k_SetThreadIdealProcessor},
    {"GetThreadPriority", k_GetThreadPriorityReal}, {"SetPriorityClass", k_true2},
    {"Sleep", k_Sleep}, {"SleepEx", k_SleepEx}, {"SwitchToThread", k_SwitchToThread},
    {"GetTickCount", k_GetTickCount}, {"timeGetTime", k_timeGetTime},
    {"QueryPerformanceCounter", k_QueryPerformanceCounter}, {"QueryPerformanceFrequency", k_QueryPerformanceFrequency},
    {"GetSystemTimeAsFileTime", k_GetSystemTimeAsFileTime}, {"FileTimeToSystemTime", k_FileTimeToSystemTime},
    {"FileTimeToLocalFileTime", k_FileTimeToLocalFileTime}, {"CompareFileTime", k_CompareFileTime},
    {"GetSystemTime", k_GetSystemTime}, {"GetLocalTime", k_GetLocalTime}, {"GetTimeZoneInformation", k_GetTimeZoneInformation},
    {"GetStdHandle", k_GetStdHandle}, {"GetFileType", k_GetFileType}, {"CreateFileA", k_CreateFileA},
    {"ReadFile", k_ReadFile}, {"ReadFileEx", k_ReadFileEx}, {"WriteFile", k_WriteFile}, {"SetFilePointer", k_SetFilePointer},
    {"GetFileSize", k_GetFileSize}, {"GetFileSizeEx", k_GetFileSizeEx}, {"FlushFileBuffers", k_FlushFileBuffers},
    {"SetEndOfFile", k_SetEndOfFile}, {"GetFileTime", k_GetFileTime}, {"GetFileAttributesA", k_GetFileAttributesA},
    {"CreateDirectoryA", k_CreateDirectoryA}, {"DeleteFileA", k_DeleteFileA}, {"MoveFileA", k_MoveFileA},
    {"CopyFileA", k_CopyFileA},
    {"FindFirstFileA", k_FindFirstFileA}, {"FindNextFileA", k_FindNextFileA}, {"FindClose", k_FindClose},
    {"GetPrivateProfileStringA", k_GetPrivateProfileStringA}, {"GetPrivateProfileIntA", k_GetPrivateProfileIntA},
    {"WritePrivateProfileStringA", k_WritePrivateProfileStringA},
    {"HeapCreate", k_HeapCreate}, {"GetProcessHeap", k_GetProcessHeap}, {"HeapDestroy", k_HeapDestroy},
    {"HeapAlloc", k_HeapAlloc}, {"HeapFree", k_HeapFree}, {"HeapSize", k_HeapSize}, {"HeapReAlloc", k_HeapReAlloc},
    {"HeapValidate", k_HeapValidate}, {"LocalAlloc", k_LocalAlloc}, {"LocalFree", k_LocalFree},
    {"GlobalAlloc", k_GlobalAlloc}, {"GlobalFree", k_GlobalFree},
    {"lstrcpyA", k_lstrcpyA}, {"lstrcatA", k_lstrcatA}, {"lstrlenA", k_lstrlenA}, {"lstrcmpiA", k_lstrcmpiA},
    {"GetACP", k_GetACP}, {"GetOEMCP", k_GetOEMCP}, {"IsValidCodePage", k_IsValidCodePage}, {"GetCPInfo", k_GetCPInfo},
    {"MultiByteToWideChar", k_MultiByteToWideChar}, {"WideCharToMultiByte", k_WideCharToMultiByte},
    {"LCMapStringW", k_LCMapStringW}, {"GetStringTypeW", k_GetStringTypeW},
    {"GetCommandLineA", k_GetCommandLineA}, {"GetCommandLineW", k_GetCommandLineW}, {"GetStartupInfoA", k_GetStartupInfoA},
    {"GetEnvironmentStringsW", k_GetEnvironmentStringsW}, {"GetEnvironmentStrings", k_GetEnvironmentStringsA},
    {"FreeEnvironmentStringsW", k_true1}, {"FreeEnvironmentStringsA", k_true1},
    {"GetEnvironmentVariableA", k_GetEnvironmentVariableA}, {"SetHandleCount", k_SetHandleCount},
    {"GetVersionExA", k_GetVersionExA}, {"GetVersion", k_GetVersion}, {"GetSystemInfo", k_GetSystemInfo},
    {"GlobalMemoryStatusEx", k_GlobalMemoryStatusEx}, {"GlobalMemoryStatus", k_GlobalMemoryStatus},
    {"GetUserNameA", k_GetUserNameA}, {"GetComputerNameA", k_GetComputerNameA},
    {"GetCurrentDirectoryA", k_GetCurrentDirectoryA}, {"RaiseException", k_RaiseException},
    {"GetFileAttributesExA", k_GetFileAttributesExA},
#ifdef FNV_GAME_TES5
    {"GetFullPathNameA", k_GetFullPathNameA},
#endif
    {"OutputDebugStringA", k_OutputDebugStringA},
    {"RegOpenKeyExA", k_RegOpenKeyExA}, {"RegQueryValueExA", k_RegQueryValueExA}, {"RegCloseKey", k_RegCloseKey},
    {"RegCreateKeyExA", k_RegCreateKeyExA}, {"RegSetValueExA", k_RegSetValueExA},
#if defined(FNV_GAME_FO3) || defined(FNV_GAME_TES5)
    {"GetStartupInfoW", k_GetStartupInfoW}, {"IsProcessorFeaturePresent", k_IsProcessorFeaturePresent},
    {"InitializeCriticalSectionEx", k_InitializeCriticalSectionEx}, {"InitializeSListHead", k_InitializeSListHead},
    {"EncodePointer", k_EncodePointer}, {"DecodePointer", k_EncodePointer}, {"LoadLibraryExW", k_LoadLibraryExW},
    {"GetModuleHandleExW", k_GetModuleHandleExW}, {"CreateFileW", k_CreateFileW}, {"MoveFileExW", k_MoveFileExW},
    {"GetFileAttributesW", k_GetFileAttributesW}, {"CreateEventW", k_CreateEventW},
    {"GetFileAttributesExW", k_GetFileAttributesExW}, {"UnhandledExceptionFilter", k_UnhandledExceptionFilter},
    {"GetFileInformationByHandle", k_GetFileInformationByHandle},
    {"InitializeConditionVariable", k_InitializeConditionVariable}, {"WakeConditionVariable", k_WakeConditionVariable},
    {"WakeAllConditionVariable", k_WakeConditionVariable}, {"SleepConditionVariableCS", k_SleepConditionVariableCS},
    {"SleepConditionVariableSRW", k_SleepConditionVariableSRW}, {"InitializeSRWLock", k_InitializeSRWLock},
    {"AcquireSRWLockExclusive", k_AcquireSRWLockExclusive}, {"ReleaseSRWLockExclusive", k_ReleaseSRWLockExclusive},
    {"AcquireSRWLockShared", k_AcquireSRWLockShared}, {"ReleaseSRWLockShared", k_ReleaseSRWLockShared},
    {"TryAcquireSRWLockExclusive", k_TryAcquireSRWLockExclusive},
    {"GetCurrentDirectoryW", k_GetCurrentDirectoryW}, {"GetFullPathNameW", k_GetFullPathNameW},
    {"SetFilePointerEx", k_SetFilePointerEx},
#endif
    {nullptr, nullptr}};
} // namespace

const char* pal_media_last_open() { return t_last_media.c_str(); }
const PalEntry* pal_kernel_entries() { return kKernel; }
