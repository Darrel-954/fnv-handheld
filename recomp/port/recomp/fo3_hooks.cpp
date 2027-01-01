// Fallout 3 (FNV_GAME=fo3): the engine hooks for Fallout3.exe, the counterpart of fnv_hooks.cpp. Each address listed in
// fo3_hooks.txt is lifted as f_X_orig and gets its replacement f_X here. Empty while the game is brought up: the
// runtime symbols the PAL/host expect from the New Vegas hooks get neutral definitions below.
#include "fnv_recomp.h"
#include "fnv_recomp_host.h"
#include "pal_display.h"
#include <stdlib.h>
#include <math.h>
#include <unistd.h>
#include <stdio.h>

// ---- port settings (My Games/Fallout3/port.ini: key=value lines; New Vegas: My Games/FalloutNV/port.ini) -------------
#include <map>
#include <mutex>
#include <string>
#include <string.h>
namespace portini {
std::string path() { return std::string(fnv_host_docs()) + "/My Games/Fallout3/port.ini"; }
std::map<std::string, std::string>& values()
{
    static std::map<std::string, std::string> v = [] {
        std::map<std::string, std::string> m;
        if (FILE* f = fopen(path().c_str(), "r"))
        {
            char line[256];
            while (fgets(line, sizeof line, f))
            {
                line[strcspn(line, "\r\n")] = 0;
                if (char* eq = strchr(line, '=')) { *eq = 0; m[line] = eq + 1; }
            }
            fclose(f);
        }
        return m;
    }();
    return v;
}
const char* get(const char* key)
{
    auto it = values().find(key);
    return it == values().end() ? nullptr : it->second.c_str();
}
void set(const char* key, const char* value)
{
    values()[key] = value;
    if (FILE* f = fopen(path().c_str(), "w"))
    {
        for (auto& kv : values()) fprintf(f, "%s=%s\n", kv.first.c_str(), kv.second.c_str());
        fclose(f);
    }
}
}  // namespace portini

volatile bool g_fnv_mem_pressure = false;   // the reclaim GC's signal (New Vegas: fnv_hooks.cpp f_00878110)
void animpar_flush() {}                      // New Vegas's parallel animation update: not hooked here
void packmt_present() {}                     // New Vegas's worker repacking: not hooked here

// renderer options the graphics build reads (New Vegas: Settings > Display through fnv_hooks.cpp)
#include "pal_occlusion.h"
PalHiZ g_pal_hiz;                                  // occlusion culling's depth map (namespace occ below)
bool g_pal_occlusion = false;               // host_linux_gfx.cpp sets it unless FNV_OCCLUSION=0

// temporary bring-up probe (FO3_AFTER entries call it): tagged values, the first 40 then every 2000th per tag
#include <atomic>
#include <stdio.h>
extern "C" void fo3_dbg(uint32_t tag, uint32_t a, uint32_t b)
{
    static std::atomic<uint32_t> n[8];
    uint32_t k = n[tag & 7]++;
    if (k < 40 || k % 2000 == 0)
    {
        char m[120];
        snprintf(m, sizeof m, "[dbg] %u #%u: %08x %08x\n", tag, k, a, b);
        fnv_host_log(m);
    }
}

// ---- parallel culling (FNV_PCULL=<threads incl. the game thread>, default 3; FNV_PCULL_DEPTH, FNV_PCULL_LOG) ----------
// The port of fnv_hooks.cpp's parcul (same design, see there) with Fallout 3's addresses (recomp/tools/fo3map + checks
// of the disassembly, 2026-12-22): BSCullingProcess::Process 0x00b22d20 (thiscall(object), ret 4; cull mode +0x90,
// compound frustum +0xC0, node flags +0x30, OnVisible = vtable +0xD4, as in New Vegas), NiCullingProcess::Process
// (camera, scene, set) 0x00b22df0 (ret 0xC; camera -> +0xC, visible set -> +0x8), AppendVirtual 0x00b22ee0 (ret 4),
// BSMultiBoundRoom::OnVisible 0x00b31700 (ret 4). Worker-safe OnVisible: NiNode 0x00c8ee40, NiGeometry 0x00c8d900,
// BSMultiBoundNode 0x00b20060, BSFadeNode 0x00b748d0 (NiRTTI vtable slot 53) only when its reference (+0xCC) is null or a
// plain TESObjectREFR (vtable 0x00f762e8): Fallout 3 asks the actor alpha through a function pointer (0x0131aee4), so
// unlike New Vegas no actor fade node runs on a worker. FaceGen heads stay on the game thread (their accumulator calls
// are not mapped yet). ShadowSceneNode vtable 0x0100b7d0 (portal graph +0x1E0, flag +0x1DC); world scene graph
// [0x0123c70c], camera +0xAC; BSCompoundFrustum 0xA4 bytes, entries of 100 bytes at +0x08, count +0x10, used +0x24.
#include "pal.h"
#include <pthread.h>
#include <sched.h>
#include <string.h>
#include <algorithm>
#include <chrono>
#include <vector>
extern volatile uint32_t g_present_count;
extern volatile uint32_t g_draw_stats[2];   // pal_d3d9.cpp: draw calls, primitives
FnvCpu* fnv_host_guest_thread_cpu(uint32_t stack_size) __attribute__((weak));
void f_00b22d20(FnvCpu& s);
void f_00b22d20_orig(FnvCpu& s);
void f_00b22df0_orig(FnvCpu& s);
void f_00b22ee0_orig(FnvCpu& s);
void f_00b31700_orig(FnvCpu& s);
namespace parcul
{
int nthreads = [] { const char* e = getenv("FNV_PCULL"); int n = e ? atoi(e) : 3; return n > 8 ? 8 : n; }();
int depth = [] { const char* e = getenv("FNV_PCULL_DEPTH"); int d = e ? atoi(e) : 2; return d < 1 ? 1 : d > 8 ? 8 : d; }();
const bool slog = getenv("FNV_PCULL_LOG") != nullptr;
constexpr uint32_t kVisNode = 0x00c8ee40u, kVisGeom = 0x00c8d900u, kVisMulti = 0x00b20060u, kVisFade = 0x00b748d0u;
constexpr uint32_t kShadowSceneNode = 0x0100b7d0u, kRefrVt = 0x00f762e8u, kSceneGraph = 0x0123c70cu;
constexpr uint32_t kCullerBytes = 0x160;   // copied per participant (Fallout 3's culler ends before it)
constexpr uint64_t kTask = 1ull << 32;
struct alignas(64) W
{
    uint32_t clone = 0;
    FnvCpu* cpu = nullptr;
    std::vector<uint64_t> out;          // geometry, or kTask | mode << 40 | object
    uint64_t busy_ns = 0, nitems = 0;
};
W wk[8];
int nwk = 0;
uint32_t culler = 0, olr = 0;
bool deferring = false, split_done = false;
struct Item { uint32_t obj, mode; int w; uint32_t start, count, rm; };
constexpr uint32_t kMaxItems = 16384;
std::vector<Item> items;
uint32_t nitems = 0;
std::atomic<uint32_t> published{ 0 };
std::atomic<bool> walk_done{ false };
bool woken = false;
std::vector<uint64_t> seq;              // geometry, or kTask | item index
std::atomic<uint32_t> next_item{ 0 };
pthread_mutex_t mx = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t cv = PTHREAD_COND_INITIALIZER, done_cv = PTHREAD_COND_INITIALIZER;
int done_count = 0;
uint32_t generation = 0;
uint64_t st_items = 0, st_tasks = 0, st_geoms = 0, st_frames = 0, st_ns = 0, st_par_ns = 0, st_rooms = 0, st_room_items = 0;
int clone_id(uint32_t ecx) { for (int i = 0; i < nwk; ++i) if (wk[i].clone == ecx) return i; return -1; }
bool worker_safe(uint32_t o)
{
    uint32_t ov = M32(M32(o) + 0xd4);
    if (ov == kVisGeom || ov == kVisNode || ov == kVisMulti) return true;
    if (ov == kVisFade) { uint32_t ref = M32(o + 0xcc); return !ref || M32(ref) == kRefrVt; }
    return false;
}
// interior rooms (FNV_PCULL_ROOMS, default 1; FNV_PCULL_ROOM_MIN children, default 16): see fnv_hooks.cpp
const bool rooms_on = [] { const char* e = getenv("FNV_PCULL_ROOMS"); return !e || atoi(e) != 0; }();
const uint32_t room_min = [] { const char* e = getenv("FNV_PCULL_ROOM_MIN"); return e ? (uint32_t)atoi(e) : 16u; }();
constexpr uint32_t kCfPool = 1u << 19;
constexpr uint32_t kNoRoom = ~0u;
struct RoomSlot { uint32_t ctrl; uint32_t copy[8]; };
std::vector<RoomSlot> rslots;
uint32_t cfpool[8], cfused = 0;
uint32_t ssn_split = 0;
bool session = false;
uint32_t room = 0, room_slot = kNoRoom;
bool is_item(uint32_t o)
{
    if (session) return room && room_slot != kNoRoom && M32(o + 0x18) == room;
    uint32_t p = o;
    for (int i = 0; i < depth; ++i) { p = M32(p + 0x18); if (!p) return false; }
    return p == olr;
}
void call_process(FnvCpu& c, uint32_t ecx, uint32_t obj)
{
    c.esp -= 8; M32(c.esp) = 0; M32(c.esp + 4) = obj; c.ecx = ecx;
    f_00b22d20(c);                      // thiscall(object), ret 4
}
void call_append(FnvCpu& c, uint32_t ecx, uint32_t geom)
{
    c.esp -= 8; M32(c.esp) = 0; M32(c.esp + 4) = geom; c.ecx = ecx;
    f_00b22ee0_orig(c);                 // thiscall(geometry), ret 4
}
void work(int id)
{
    W& w = wk[id];
    for (;;)
    {
        uint32_t i = next_item.fetch_add(1, std::memory_order_relaxed);
        for (;;)
        {
            if (i < published.load(std::memory_order_acquire)) break;
            if (walk_done.load(std::memory_order_acquire))
            {
                if (i < published.load(std::memory_order_acquire)) break;
                return;
            }
            sched_yield();
        }
        Item& it = items[i];
        it.w = id; it.start = (uint32_t)w.out.size();
        M32(w.clone + 0x90) = it.mode;
        if (it.rm != kNoRoom) M32(w.clone + 0xc0) = rslots[it.rm].copy[id];
        auto a = slog ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        call_process(*w.cpu, w.clone, it.obj);
        it.count = (uint32_t)w.out.size() - it.start;
        if (slog) { w.busy_ns += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - a).count(); ++w.nitems; }
    }
}
void wfn(void* p)
{
    int id = (int)(intptr_t)p;
    fnv_host_set_thread_name(0, "pcull");
    wk[id].cpu = fnv_host_guest_thread_cpu(1u << 20);
    uint32_t mygen = 0;
    for (;;)
    {
        pthread_mutex_lock(&mx);
        while (generation == mygen) pthread_cond_wait(&cv, &mx);
        mygen = generation;
        pthread_mutex_unlock(&mx);
        work(id);
        pthread_mutex_lock(&mx);
        if (++done_count >= nwk - 1) pthread_cond_signal(&done_cv);
        pthread_mutex_unlock(&mx);
    }
}
bool ensure_pool()
{
    static int state = 0;
    if (state) return state == 1;
    state = 2;
    if (nthreads < 1 || !fnv_host_guest_thread_cpu) return false;
    for (int i = 0; i < nthreads; ++i)
    {
        if (!(wk[i].clone = (uint32_t)(uintptr_t)low_calloc(0x200, 1))) return false;
        if (rooms_on && !(cfpool[i] = (uint32_t)(uintptr_t)low_calloc(kCfPool, 1))) return false;
    }
    items.resize(kMaxItems);
    nwk = nthreads;
    for (int i = 1; i < nwk; ++i) fnv_host_spawn(wfn, (void*)(intptr_t)i);
    char b[96];
    snprintf(b, sizeof b, "[pcull] parallel culling: %d threads, items %d levels below ObjectLODRoot\n", nwk, depth);
    fnv_host_log(b);
    state = 1;
    return true;
}
void begin(uint32_t c, uint32_t scene, uint32_t visset)
{
    culler = olr = 0; deferring = split_done = false;
    if (nthreads < 1 || visset || M32(c + 8) || M32(c + 0x90)) return;
    uint32_t ctrl = M32(c + 0xc0);
    if (ctrl && M32(ctrl + 0x28)) return;
    if (!scene || !ensure_pool()) return;
    uint32_t kids = M32(scene + 0xa0), n = M16(scene + 0xa6);
    for (uint32_t i = 0; kids && i < n && i < 16 && !olr; ++i)
    {
        uint32_t ssn = M32(kids + 4 * i);
        if (!ssn || M32(ssn) != kShadowSceneNode) continue;
        uint32_t k2 = M32(ssn + 0xa0), n2 = M16(ssn + 0xa6);
        for (uint32_t j = 0; k2 && j < n2 && j < 32; ++j)
        {
            uint32_t c2 = M32(k2 + 4 * j), nm = c2 ? M32(c2 + 8) : 0;
            if (nm && !strcmp((const char*)(uintptr_t)nm, "ObjectLODRoot")) { olr = c2; break; }
        }
    }
    ssn_split = 0;
    for (uint32_t i = 0; rooms_on && kids && i < n && i < 16; ++i)
    {
        uint32_t ssn = M32(kids + 4 * i);
        if (ssn && M32(ssn) == kShadowSceneNode && M32(ssn + 0x1e0) && !M8(ssn + 0x1dc)) { ssn_split = ssn; break; }
    }
    if (!olr && !ssn_split) return;
    culler = c;
    nitems = 0; seq.clear();
    published.store(0, std::memory_order_relaxed);
    walk_done.store(false, std::memory_order_relaxed);
    next_item.store(0, std::memory_order_relaxed);
    for (int i = 0; i < nwk; ++i) wk[i].out.clear();
    woken = false;
}
void wake()
{
    woken = nwk > 1;
    if (!woken) return;
    pthread_mutex_lock(&mx);
    done_count = 0; ++generation;
    pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&mx);
}
void join()
{
    if (!woken) return;
    walk_done.store(true, std::memory_order_release);
    pthread_mutex_lock(&mx);
    while (done_count < nwk - 1) pthread_cond_wait(&done_cv, &mx);
    pthread_mutex_unlock(&mx);
    woken = false;
}
void end() { join(); culler = olr = ssn_split = 0; deferring = session = false; room = 0; room_slot = kNoRoom; }
void replay(FnvCpu& s, uint64_t& tasks, uint64_t& geoms)
{
    for (uint64_t e : seq)
    {
        if (!(e & kTask)) { call_append(s, culler, (uint32_t)e); ++geoms; continue; }
        const Item& it = items[(uint32_t)e];
        const W& w = wk[it.w];
        for (uint32_t j = it.start; j < it.start + it.count; ++j)
        {
            uint64_t x = w.out[j];
            if (x & kTask)
            {
                uint32_t m0 = M32(culler + 0x90), c0 = M32(culler + 0xc0);
                M32(culler + 0x90) = (uint32_t)(x >> 40) & 0xff;
                if (it.rm != kNoRoom) M32(culler + 0xc0) = rslots[it.rm].ctrl;
                call_process(s, culler, (uint32_t)x);
                M32(culler + 0x90) = m0; M32(culler + 0xc0) = c0;
                ++tasks;
            }
            else { call_append(s, culler, (uint32_t)x); ++geoms; }
        }
    }
}
bool room_eligible(uint32_t r, uint32_t c) { return session && c == culler && !room && M16(r + 0xa6) >= room_min; }
void room_open()
{
    uint32_t ctrl = M32(culler + 0xc0), n = 0, need = 0;
    if (ctrl)
    {
        n = M32(ctrl + 0x10);
        uint32_t u = M32(ctrl + 0x24) + 1;
        if (u > n) n = u;
        need = (0xa4 + n * 100 + 63) & ~63u;
        if (n > 4096 || (n && !M32(ctrl + 8)) || cfused + need > kCfPool || rslots.size() >= 256) { room = 0; return; }
    }
    RoomSlot rs{ ctrl, {} };
    for (int i = 0; i < nwk && ctrl; ++i)
    {
        uint32_t d = cfpool[i] + cfused;
        memcpy((void*)(uintptr_t)d, (void*)(uintptr_t)ctrl, 0xa4);
        if (n) { memcpy((void*)(uintptr_t)(d + 0xa4), (void*)(uintptr_t)M32(ctrl + 8), n * 100); M32(d + 8) = d + 0xa4; }
        rs.copy[i] = d;
    }
    cfused += need;
    room_slot = (uint32_t)rslots.size();
    rslots.push_back(rs);
    ++st_rooms;
}
void run_session(FnvCpu& s)
{
    split_done = true;
    rslots.clear(); cfused = 0; room = 0; room_slot = kNoRoom;
    for (int i = 0; i < nwk; ++i) memcpy((void*)(uintptr_t)wk[i].clone, (void*)(uintptr_t)culler, kCullerBytes);
    wake();
    session = deferring = true;
    f_00b22d20_orig(s);                 // ShadowSceneNode: rooms (children deferred), lights and particles live; pops the argument
    session = deferring = false;
    room = 0; room_slot = kNoRoom;
    FnvCpu saved = s;
    walk_done.store(true, std::memory_order_release);
    wk[0].cpu = &s;
    work(0);
    join();
    uint64_t tasks = 0, geoms = 0;
    st_room_items += nitems;
    replay(s, tasks, geoms);
    s = saved;
    if (!slog) return;
    static uint64_t sess, s_tasks, s_geoms;
    ++sess; s_tasks += tasks; s_geoms += geoms;
    if (sess % 300 == 0)
    {
        char b[300];
        int len = snprintf(b, sizeof b, "[pcull] interior sessions: %.2f rooms, %.0f items, %.0f geometries, %.1f game-thread tasks per pass; "
                           "per thread ms/items:", st_rooms / 300.0, st_room_items / 300.0, s_geoms / 300.0, s_tasks / 300.0);
        for (int i = 0; i < nwk && len < (int)sizeof b - 30; ++i)
        {
            len += snprintf(b + len, sizeof b - len, " %.2f/%.0f", wk[i].busy_ns / 300e6, wk[i].nitems / 300.0);
            wk[i].busy_ns = wk[i].nitems = 0;
        }
        snprintf(b + len, sizeof b - len, "\n");
        fnv_host_log(b);
        st_rooms = st_room_items = s_tasks = s_geoms = 0;
    }
}
void split(FnvCpu& s)
{
    auto t0 = std::chrono::steady_clock::now();
    split_done = true;
    for (int i = 0; i < nwk; ++i) memcpy((void*)(uintptr_t)wk[i].clone, (void*)(uintptr_t)culler, kCullerBytes);
    wake();
    deferring = true;
    f_00b22d20_orig(s);                 // the bound test + OnVisible walk, publishing items; pops the argument
    deferring = false;
    FnvCpu saved = s;
    auto t1 = std::chrono::steady_clock::now();
    walk_done.store(true, std::memory_order_release);
    wk[0].cpu = &s;
    work(0);
    join();
    auto t2 = std::chrono::steady_clock::now();
    uint64_t tasks = 0, geoms = 0;
    replay(s, tasks, geoms);
    s = saved;
    if (!slog) return;
    auto t3 = std::chrono::steady_clock::now();
    st_items += nitems; st_tasks += tasks; st_geoms += geoms; ++st_frames;
    st_ns += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(t3 - t0).count();
    st_par_ns += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(t2 - t1).count();
    if (st_frames == 300)
    {
        char b[300];
        int len = snprintf(b, sizeof b, "[pcull] per frame: %.0f items, %.0f geometries, %.1f game-thread tasks; ObjectLODRoot %.2f ms "
                           "(after the walk %.2f); rooms %.2f (%.0f items); per thread ms/items:", st_items / 300.0, st_geoms / 300.0,
                           st_tasks / 300.0, st_ns / 300e6, st_par_ns / 300e6, st_rooms / 300.0, st_room_items / 300.0);
        for (int i = 0; i < nwk && len < (int)sizeof b - 30; ++i)
        {
            len += snprintf(b + len, sizeof b - len, " %.2f/%.0f", wk[i].busy_ns / 300e6, wk[i].nitems / 300.0);
            wk[i].busy_ns = wk[i].nitems = 0;
        }
        snprintf(b + len, sizeof b - len, "\n");
        fnv_host_log(b);
        st_items = st_tasks = st_geoms = st_frames = st_ns = st_par_ns = st_rooms = st_room_items = 0;
    }
}
}  // namespace parcul

// ---- occlusion culling + small-object distance (fnv_hooks.cpp namespaces occ / drawdist, same tests) --------------------
// The renderer publishes the main view's depth reduced 4x4 (g_pal_hiz, on in every graphics build unless
// FNV_OCCLUSION=0). The main camera's pass (f_00b22df0) records the camera (m_aafWorldToCam +0x9C, frustum near/far
// +0xDC+16/+20, world translate +0x8C: the New Vegas NiCamera layout, checked by FNV_OCC_LOG's depth line) and picks the
// newest map whose camera it has; BSCullingProcess::Process (f_00b22d20) skips objects whose world bound (+0x20) lies
// behind the map, and small objects beyond FNV_SMALL_DIST (radius < 150: 3500 units, < 500: 1.8x; 0 = off).
// Never tested: the pass root, ShadowSceneNode, ObjectLODRoot handled by parallel culling, unmaintained bounds.
namespace occ
{
struct Cam { uint32_t frame = ~0u; float m[16]; float n = 0, f = 0; };
Cam cams[16];
std::vector<float> lv[10];
uint32_t lw[10], lh[10], nlv = 0, map_frame = ~0u;
std::vector<float> tmp;
const Cam* cam = nullptr;
uint32_t proc = 0, last_main = ~0u, root = 0;
uint32_t tested = 0, culled = 0, frames = 0, used = 0;
pthread_t main_tid{};                         // the thread of the main culling pass (owns the map state; water occlusion)
const bool log = getenv("FNV_OCC_LOG") != nullptr;
inline float F(uint32_t a) { uint32_t v = M32(a); float f; memcpy(&f, &v, 4); return f; }
bool load_map()
{
    uint32_t q1 = g_pal_hiz.seq.load(std::memory_order_acquire);
    if (q1 & 1 || !q1) return nlv != 0;
    uint32_t fr = g_pal_hiz.frame, w = g_pal_hiz.w, h = g_pal_hiz.h;
    if (fr == map_frame) return nlv != 0;
    if (!w || !h || w > PalHiZ::kMaxW || h > PalHiZ::kMaxH) return nlv != 0;
    tmp.assign(g_pal_hiz.z, g_pal_hiz.z + w * h);
    std::atomic_thread_fence(std::memory_order_acquire);
    if (g_pal_hiz.seq.load(std::memory_order_relaxed) != q1) return nlv != 0;
    lv[0].swap(tmp); lw[0] = w; lh[0] = h; nlv = 1; map_frame = fr;
    while (nlv < 10 && (lw[nlv - 1] > 1 || lh[nlv - 1] > 1))
    {
        uint32_t pw = lw[nlv - 1], ph = lh[nlv - 1], cw = (pw + 1) / 2, ch = (ph + 1) / 2;
        std::vector<float>& c = lv[nlv];
        const std::vector<float>& p = lv[nlv - 1];
        c.resize(cw * ch);
        for (uint32_t y = 0; y < ch; ++y)
            for (uint32_t x = 0; x < cw; ++x)
            {
                uint32_t x0 = 2 * x, y0 = 2 * y, x1 = x0 + 1 < pw ? x0 + 1 : x0, y1 = y0 + 1 < ph ? y0 + 1 : y0;
                c[y * cw + x] = fmaxf(fmaxf(p[y0 * pw + x0], p[y0 * pw + x1]), fmaxf(p[y1 * pw + x0], p[y1 * pw + x1]));
            }
        lw[nlv] = cw; lh[nlv] = ch; ++nlv;
    }
    return true;
}
bool occluded(uint32_t b)
{
    const Cam& k = *cam;
    const float* m = k.m;
    float cx = F(b), cy = F(b + 4), cz = F(b + 8), r = F(b + 12);
    if (!(r > 1.5f) || !(r < 60000.f) || (cx == 0.f && cy == 0.f && cz == 0.f)) return false;
    float wc = m[12] * cx + m[13] * cy + m[14] * cz + m[15];
    float dn = wc - r;
    if (dn < k.n * 4.f + 32.f) return false;
    float x0 = 1e30f, x1 = -1e30f, y0 = 1e30f, y1 = -1e30f;
    for (int i = 0; i < 8; ++i)
    {
        float px = cx + (i & 1 ? r : -r), py = cy + (i & 2 ? r : -r), pz = cz + (i & 4 ? r : -r);
        float W = m[12] * px + m[13] * py + m[14] * pz + m[15];
        if (W < k.n) return false;
        float X = (m[0] * px + m[1] * py + m[2] * pz + m[3]) / W, Y = (m[4] * px + m[5] * py + m[6] * pz + m[7]) / W;
        x0 = fminf(x0, X); x1 = fmaxf(x1, X); y0 = fminf(y0, Y); y1 = fmaxf(y1, Y);
    }
    if (x0 < -1.f || x1 > 1.f || y0 < -1.f || y1 > 1.f) return false;
    int W0 = (int)lw[0], H0 = (int)lh[0];
    int ix0 = (int)((x0 * 0.5f + 0.5f) * W0), ix1 = (int)((x1 * 0.5f + 0.5f) * W0);
    int iy0 = (int)((0.5f - y1 * 0.5f) * H0), iy1 = (int)((0.5f - y0 * 0.5f) * H0);
    ix1 = ix1 < W0 ? ix1 : W0 - 1; iy1 = iy1 < H0 ? iy1 : H0 - 1;
    uint32_t L = 0;
    while (L + 1 < nlv && (ix1 - ix0 > 3 || iy1 - iy0 > 3)) { ix0 >>= 1; ix1 >>= 1; iy0 >>= 1; iy1 >>= 1; ++L; }
    float zmax = 0.f;
    const float* z = lv[L].data();
    for (int y = iy0; y <= iy1; ++y)
        for (int x = ix0; x <= ix1; ++x) zmax = fmaxf(zmax, z[y * (int)lw[L] + x]);
    if (zmax >= 0.99999f) return false;
    float dmax = k.n * k.f / (k.f - zmax * (k.f - k.n));
    return dn > dmax * 1.02f + 16.f;
}
// the main camera's pass begins: camera of this frame, the newest usable map
bool begin(uint32_t culler, uint32_t camera, uint32_t scene)
{
    uint32_t frame = g_present_count;
    if (proc || last_main == frame) return false;
    last_main = frame;
    main_tid = pthread_self();
    Cam& c = cams[frame & 15];
    c.frame = frame;
    for (int i = 0; i < 16; ++i) c.m[i] = F(camera + 0x9c + 4 * i);
    c.n = F(camera + 0xdc + 16); c.f = F(camera + 0xdc + 20);
    {   // the screen-space water reflection's copy (pal_occlusion.h g_pal_cam)
        PalCamRec& r = g_pal_cam[frame & 15];
        memcpy(r.m, c.m, sizeof r.m);
        r.frame.store(frame, std::memory_order_release);
    }
    static int zlog;
    if (log && zlog++ < 3)
    {
        float px = F(camera + 0x8c), py = F(camera + 0x90), pz = F(camera + 0x94);
        char b[256];
        int k = snprintf(b, sizeof b, "[occ] camera at %.0f %.0f %.0f, near %.2f far %.0f; z/w at depth", px, py, pz, c.n, c.f);
        for (float d : {c.n, 2 * c.n, 50.f, 500.f, 5000.f})
        {
            float qx = px + c.m[12] * d, qy = py + c.m[13] * d, qz = pz + c.m[14] * d;
            float W = c.m[12] * qx + c.m[13] * qy + c.m[14] * qz + c.m[15], Z = c.m[8] * qx + c.m[9] * qy + c.m[10] * qz + c.m[11];
            k += snprintf(b + k, sizeof b - k, " %.0f: w %.1f z %.6f;", d, W, Z / W);
        }
        snprintf(b + k, sizeof b - k, "\n");
        fnv_host_log(b);
    }
    if (!g_pal_occlusion) return false;
    bool ok = load_map() && cams[map_frame & 15].frame == map_frame && frame - map_frame <= 8 && c.n > 0.f && c.f > c.n;
    if (log && ++frames % 150 == 0)
    {
        char b[200];
        snprintf(b, sizeof b, "[occ] frame %u: map of frame %u (%ux%u), %u/150 passes culled; last pass %u tested, %u culled\n", frame, map_frame,
                 lw[0], lh[0], used, tested, culled);
        fnv_host_log(b);
        used = 0;
    }
    tested = culled = 0;
    if (!ok) return false;
    cam = &cams[map_frame & 15]; proc = culler; root = scene; ++used;
    return true;
}
}  // namespace occ
// ---- water occlusion (ported from New Vegas, 2026-12-30) -------------------------------------------------------------
// Fallout 3's TESWaterSystem::IsWaterNodeVisible is 0x007bd590 (found by its body: ref->Get3D via vtable +0x1d0, the
// first-property type check, else the frustum test 0x00606d90(node, camera); ret 8; four water-system callers).
// Clone Save 13 profile: the 256x256 water reflection pass was 610k of the frame's ~920k vertices.
// New Vegas notes follow.
// TESWaterSystem::IsWaterNodeVisible(apWaterRef, apCamera) (thiscall, ret 8): the water system's only visibility test
// (reflection setup, LOD/placeable water updates, depth/stencil passes) is the view frustum, so water under the
// terrain is "visible": WastelandNV's LOD water (Lake Mead's plane, under most of the map) made Goodsprings render
// the 512x512 world and sky reflection maps every frame with no water on screen. With the occlusion map
// (pal_occlusion.h) a visible answer is checked against the water's plane (z = the reference's height): every 4x4
// block's farthest point is reconstructed in world space; when none lies below the water (sky blocks: the far
// plane along the ray), terrain covers the water everywhere on screen and the answer becomes "not visible".
// Conservative: the plane is treated as unbounded, the camera under the water or no recent map keeps the answer.
// FNV_WATER_OCC=0 turns it off.
extern float g_pal_fogparam[4];       // pal_d3d9.cpp: the vertex shaders' FogParam constant, as last set
extern uint32_t g_pal_fog_frame;
extern float g_pal_fogend_prev;
namespace waterocc
{
uint32_t frame = ~0u, tests = 0, hidden = 0, logged = 0;
float last_h = 0; bool last_vis = true;
char why[200];                                // FNV_WATER_LOG: what made the last test "visible"
bool plane_visible(float h)
{
    strcpy(why, "no map");
    if (!occ::load_map()) return true;
    const occ::Cam& k = occ::cams[occ::map_frame & 15];
    if (k.frame != occ::map_frame || g_present_count - occ::map_frame > 8 || !(k.n > 0.f) || !(k.f > k.n)) return true;
    const float* m = k.m;
    // world point p with row0.p + m3 = X W, row1.p + m7 = Y W, row3.p + m15 = W: A p = rhs, A = rows 0, 1, 3 (xyz)
    const float a00 = m[0], a01 = m[1], a02 = m[2], a10 = m[4], a11 = m[5], a12 = m[6], a20 = m[12], a21 = m[13], a22 = m[14];
    const float c00 = a11 * a22 - a12 * a21, c01 = a02 * a21 - a01 * a22, c02 = a01 * a12 - a02 * a11;
    const float c10 = a12 * a20 - a10 * a22, c11 = a00 * a22 - a02 * a20, c12 = a02 * a10 - a00 * a12;
    const float c20 = a10 * a21 - a11 * a20, c21 = a01 * a20 - a00 * a21, c22 = a00 * a11 - a01 * a10;
    const float det = a00 * c00 + a01 * c10 + a02 * c20;
    if (!(fabsf(det) > 1e-20f)) return true;
    const float id = 1.f / det;
    // only the height (z) is needed: z = row 2 of the inverse . rhs
    const float i20 = c20 * id, i21 = c21 * id, i22 = c22 * id;
    const float camz = i20 * -m[3] + i21 * -m[7] + i22 * -m[15];
    if (camz < h + 16.f) { snprintf(why, sizeof why, "camera %.0f under the water", camz); return true; }   // leave it to the game
    // a coarse level of the max pyramid (farthest depth per block: conservative), about 40x30
    uint32_t L = 0;
    while (L + 1 < occ::nlv && occ::lw[L] > 40) ++L;
    const uint32_t W0 = occ::lw[L], H0 = occ::lh[L];
    const float* z = occ::lv[L].data();
    for (uint32_t y = 0; y < H0; ++y)
        for (uint32_t x = 0; x < W0; ++x)
        {
            const float zd = z[y * W0 + x];
            const float Wd = zd >= 0.99999f ? k.f : k.n * k.f / (k.f - zd * (k.f - k.n));   // view depth
            // the block's whole extent: its lower corners in NDC (y up) at its farthest depth, so a terrain block is
            // never too optimistic. A block with sky (farthest = the far plane) mixes sky and the terrain's edge: the
            // sky is in its upper part, so its top corners are tested (the lower ones, carried 354k units out along a
            // slightly downward ray, would put every horizon "below" any water)
            const bool sky = zd >= 0.99999f;
            for (int c = 0; c < 2; ++c)
            {
                const float X = ((float)(x + c) / (float)W0) * 2.f - 1.f, Y = 1.f - ((float)(y + (sky ? 0 : 1)) / (float)H0) * 2.f;
                const float pz = i20 * (X * Wd - m[3]) + i21 * (Y * Wd - m[7]) + i22 * (Wd - m[15]);
                if (pz < h + 64.f)
                {
                    snprintf(why, sizeof why, "block %u,%u of %ux%u%s depth %.0f height %.0f, camera %.0f", x, y, W0, H0,
                             sky ? " (sky)" : "", Wd, pz, camz);
                    return true;
                }
            }
        }
    return false;
}
// Footprint test (2027-01-01, FNV_WATER_FOOT=1). Fallout 3's water is a quadtree of distant-water tiles (16k..131k
// units square, all at z 10500, nodes at world 0,0,0 with the geometry offset inside) plus small placed water, so
// the unbounded plane above says "visible" whenever sky shows under the horizon. Here, once per frame and height,
// every block corner whose ray (camera -> the farthest drawn point; same corners as above) goes under the water
// height gives the point where it crosses it; a water node is visible only if a crossing lies in its world-bound
// square. FNV_WATER_DUMP=<n>: n frames after the first test with a map, the map level and the crossings to
// /tmp/wocc_<frame>.pgm (255 sky, crossings 0) and the log.
struct Cross { float x, y, dist; uint16_t bx, by; bool sky; };
uint32_t cross_fogged = 0;                // crossings dropped by FNV_WATER_FOGCUT in the current list
std::vector<Cross> cross; uint32_t cross_frame = ~0u; float cross_h = 0, cross_camz = 0; int cross_state = 0;   // 0 ok, 1 no map, 2 under
struct Rect { float x0, x1, y0, y1; };
// the water node's leaf meshes (children at +0xa0, count +0xa6, world bound pointer +0x20), 3 levels, at most 64: a
// distant-water tile's bound covers its whole quadtree square, its meshes only the water in it
void leaf_rects(uint32_t node, int depth, std::vector<Rect>& out)
{
    auto heap = [](uint32_t a) { return a >= 0x40000000u && a < 0xf7000000u; };      // plausible guest heap
    auto obj = [&](uint32_t a) { if (!heap(a)) return false; const uint32_t vt = M32(a); return vt >= 0x00400000u && vt < 0x01520000u; };
    if (!obj(node) || out.size() >= 64) return;
    // only NiNodes have children at +0xa0: geometry leaves hold other data there (a first build read it and crashed)
    const bool is_node = M32(M32(node) + 0xcu) == 0x00588dc0u;      // NiObject::IsNode slot 3: "return this" for nodes
    uint32_t kids = depth < 3 && is_node ? M32(node + 0xa0u) : 0u;
    if (!heap(kids)) kids = 0;
    const uint32_t n = kids ? (uint32_t)M16(node + 0xa6u) : 0u;
    bool any = false;
    for (uint32_t i = 0; i < n && i < 256; ++i)
    {
        const uint32_t c = M32(kids + 4 * i);
        if (!obj(c)) continue;
        any = true;
        leaf_rects(c, depth + 1, out);
    }
    if (any) return;
    const uint32_t b = M32(node + 0x20u);
    if (!heap(b)) return;
    const float r = occ::F(b + 12);
    if (!(r > 0.f && r < 1e6f)) return;
    out.push_back({occ::F(b) - r, occ::F(b) + r, occ::F(b + 4) - r, occ::F(b + 4) + r});
}
bool foot_visible(float h, const std::vector<Rect>& rects)
{
    if (cross_frame != g_present_count || cross_h != h)
    {
        cross_frame = g_present_count; cross_h = h; cross.clear(); cross_fogged = 0; cross_state = 1;
        if (!occ::load_map()) return true;
        const occ::Cam& k = occ::cams[occ::map_frame & 15];
        if (k.frame != occ::map_frame || g_present_count - occ::map_frame > 8 || !(k.n > 0.f) || !(k.f > k.n)) return true;
        const float* m = k.m;
        const float a00 = m[0], a01 = m[1], a02 = m[2], a10 = m[4], a11 = m[5], a12 = m[6], a20 = m[12], a21 = m[13], a22 = m[14];
        const float c00 = a11 * a22 - a12 * a21, c01 = a02 * a21 - a01 * a22, c02 = a01 * a12 - a02 * a11;
        const float c10 = a12 * a20 - a10 * a22, c11 = a00 * a22 - a02 * a20, c12 = a02 * a10 - a00 * a12;
        const float c20 = a10 * a21 - a11 * a20, c21 = a01 * a20 - a00 * a21, c22 = a00 * a11 - a01 * a10;
        const float det = a00 * c00 + a01 * c10 + a02 * c20;
        if (!(fabsf(det) > 1e-20f)) return true;
        const float id = 1.f / det;
        const float i00 = c00 * id, i01 = c01 * id, i02 = c02 * id, i10 = c10 * id, i11 = c11 * id, i12 = c12 * id;
        const float i20 = c20 * id, i21 = c21 * id, i22 = c22 * id;
        const float camx = i00 * -m[3] + i01 * -m[7] + i02 * -m[15], camy = i10 * -m[3] + i11 * -m[7] + i12 * -m[15];
        const float camz = i20 * -m[3] + i21 * -m[7] + i22 * -m[15];
        cross_camz = camz;
        if (camz < h + 16.f) { cross_state = 2; return true; }
        cross_state = 0;
        uint32_t L = 0;                                           // a finer level than above: up to ~80 blocks wide
        while (L + 1 < occ::nlv && occ::lw[L] > 80) ++L;
        const uint32_t W0 = occ::lw[L], H0 = occ::lh[L];
        const float* z = occ::lv[L].data();
        for (uint32_t y = 0; y < H0; ++y)
            for (uint32_t x = 0; x < W0; ++x)
            {
                const float zd = z[y * W0 + x];
                const bool sky = zd >= 0.99999f;
                const float Wd = sky ? k.f : k.n * k.f / (k.f - zd * (k.f - k.n));
                for (int c = 0; c < 2; ++c)
                {
                    const float X = ((float)(x + c) / (float)W0) * 2.f - 1.f, Y = 1.f - ((float)(y + (sky ? 0 : 1)) / (float)H0) * 2.f;
                    const float rx = X * Wd - m[3], ry = Y * Wd - m[7], rz = Wd - m[15];
                    const float pz = i20 * rx + i21 * ry + i22 * rz;
                    if (!(pz < h + 64.f)) continue;
                    const float px = i00 * rx + i01 * ry + i02 * rz, py = i10 * rx + i11 * ry + i12 * rz;
                    const float tt = pz < h ? (camz - h) / (camz - pz) : 1.f;
                    const float qx = camx + (px - camx) * tt, qy = camy + (py - camy) * tt, qz = camz + (pz - camz) * tt;
                    const float dist = sqrtf((qx - camx) * (qx - camx) + (qy - camy) * (qy - camy) + (qz - camz) * (qz - camz));
                    // FNV_WATER_FOGCUT=<fraction> (visual trade-off, default off): water seen only beyond that fraction
                    // of the fog end (the largest FogParam.x of the last frame) counts as hidden: it is fogged to
                    // nearly the fog colour, and its reflection with it
                    static const float fogcut = getenv("FNV_WATER_FOGCUT") ? (float)atof(getenv("FNV_WATER_FOGCUT")) : 0.f;
                    if (fogcut > 0.f && g_pal_fogend_prev > 0.f && dist > fogcut * g_pal_fogend_prev) { ++cross_fogged; continue; }
                    cross.push_back({qx, qy, dist, (uint16_t)x, (uint16_t)y, sky});
                }
            }
        static const uint32_t dump_at = getenv("FNV_WATER_DUMP") ? (uint32_t)atoi(getenv("FNV_WATER_DUMP")) : 0;
        static bool dumped = false;
        static uint32_t first = 0;                                // frames counted from the first test with a map
        if (!first) first = g_present_count;
        if (dump_at && !dumped && g_present_count >= first + dump_at)
        {
            dumped = true;
            char fn[64]; snprintf(fn, sizeof fn, "/tmp/wocc_%u.pgm", g_present_count);
            if (FILE* f = fopen(fn, "wb"))
            {
                std::vector<uint8_t> img(W0 * H0);
                for (uint32_t i = 0; i < W0 * H0; ++i)
                {
                    const float zd = z[i];
                    const float d = 5.f / (1.f - zd + 1e-7f);
                    const int v = (int)(log2f(d < 1 ? 1 : d) * 14.f);
                    img[i] = zd >= 0.99999f ? 255 : v > 250 ? 250 : (uint8_t)(v < 8 ? 8 : v);
                }
                for (const Cross& q : cross) img[q.by * W0 + q.bx] = 0;
                fprintf(f, "P5 %u %u 255\n", W0, H0); fwrite(img.data(), 1, img.size(), f); fclose(f);
                char b[260]; snprintf(b, sizeof b, "[water] dump %s: %ux%u, camera %.0f %.0f %.0f, %zu crossings, FogParam %g %g %g %g (frame %u, now %u)\n", fn, W0, H0, camx, camy, camz, cross.size(),
                                      g_pal_fogparam[0], g_pal_fogparam[1], g_pal_fogparam[2], g_pal_fogparam[3], g_pal_fog_frame, (uint32_t)g_present_count);
                fnv_host_log(b);
                for (size_t i = 0; i < cross.size() && i < 24; ++i)
                {
                    snprintf(b, sizeof b, "[water]   crossing block %u,%u%s at %.0f %.0f\n", cross[i].bx, cross[i].by, cross[i].sky ? " (sky)" : "", cross[i].x, cross[i].y);
                    fnv_host_log(b);
                }
            }
        }
    }
    if (cross_state == 1) { strcpy(why, "no map"); return true; }
    if (cross_state == 2) { snprintf(why, sizeof why, "camera %.0f under the water", cross_camz); return true; }
    for (const Cross& q : cross)
        for (const Rect& rc : rects)
        if (q.x >= rc.x0 && q.x <= rc.x1 && q.y >= rc.y0 && q.y <= rc.y1)
        {
            snprintf(why, sizeof why, "crossing at %.0f %.0f dist %.0f, block %u,%u%s; %u fogged out, fog end %.0f", q.x, q.y, q.dist, q.bx, q.by, q.sky ? " (sky)" : "", cross_fogged, g_pal_fogend_prev);
            return true;
        }
    snprintf(why, sizeof why, "%zu crossings (%u fogged out, fog end %.0f), none in its %zu mesh squares", cross.size(), cross_fogged, g_pal_fogend_prev, rects.size());
    return false;
}
}  // namespace waterocc
void f_007bd590_orig(FnvCpu& s);
void f_007bd590(FnvCpu& s)
{
    static const bool on = !getenv("FNV_WATER_OCC") || atoi(getenv("FNV_WATER_OCC"));
    const uint32_t ref = M32(s.esp + 4);
    f_007bd590_orig(s);
    if ((s.eax & 0xffu) && ref)   // the game calls this water visible: its height for the screen-space reflection
    {
        const uint32_t n3 = [&] { const uint32_t e0 = s.ecx, a0 = s.eax, d0 = s.edx; s.ecx = ref; uint32_t n = fnv_guest_call(s, M32(M32(ref) + 0x1d0u), nullptr, 0);
                                  s.ecx = e0; s.eax = a0; s.edx = d0; return n; }();
        const uint32_t b3 = n3 ? M32(n3 + 0x20u) : 0;
        if (b3 && occ::F(b3 + 12) > 1.5f && occ::F(b3 + 12) < 1e6f) g_pal_water_h.store(occ::F(b3 + 8), std::memory_order_relaxed);
    }
    if (!on || !g_pal_occlusion || !(s.eax & 0xffu) || !ref) return;
    if (!pthread_equal(pthread_self(), occ::main_tid)) return;     // the map state is the main pass thread's
    static const bool foot = getenv("FNV_WATER_FOOT") && atoi(getenv("FNV_WATER_FOOT"));
    static const bool log = getenv("FNV_WATER_LOG") != nullptr;
    // TESObjectREFR position in Fallout 3 is +0x2c/+0x30/+0x34 (+0x38 = scale: the port read 1.0 as the water height
    // until 2027-01-01; New Vegas's layout is 4 bytes further on). The water itself: distant-water quadtree tiles
    // (16k..131k units square) at z 10500, nodes at world 0,0,0 with the geometry offset inside.
    float h = occ::F(ref + 0x34);
    // the water's node (ref->Get3D, vtable +0x1d0) for its world position (+0x8c) and world bound (pointer +0x20)
    uint32_t node = 0, wb = 0;
    {
        const uint32_t ecx0 = s.ecx, eax0 = s.eax, edx0 = s.edx;
        s.ecx = ref; node = fnv_guest_call(s, M32(M32(ref) + 0x1d0u), nullptr, 0);
        s.ecx = ecx0; s.eax = eax0; s.edx = edx0;
        if (node) wb = M32(node + 0x20u);
    }
    if (log && node)
    {
        static uint32_t seen[64]; static int nseen = 0;
        bool known = false;
        for (int i = 0; i < nseen; ++i) known |= seen[i] == ref;
        if (!known && nseen < 64)
        {
            seen[nseen++] = ref;
            char b3[400];
            snprintf(b3, sizeof b3, "[water] ref %08x type %02x pos +30 %.0f %.0f %.0f (+24..3c: %.1f %.1f %.1f %.1f %.1f %.1f %.1f) node %08x world %.0f %.0f %.0f bound %s%.0f %.0f %.0f r %.0f\n",
                     ref, (unsigned)(uint8_t)M8(ref + 4), occ::F(ref + 0x30), occ::F(ref + 0x34), occ::F(ref + 0x38), occ::F(ref + 0x24), occ::F(ref + 0x28),
                     occ::F(ref + 0x2c), occ::F(ref + 0x30), occ::F(ref + 0x34), occ::F(ref + 0x38), occ::F(ref + 0x3c), node,
                     occ::F(node + 0x8c), occ::F(node + 0x90), occ::F(node + 0x94), wb ? "" : "none ", wb ? occ::F(wb) : 0.f,
                     wb ? occ::F(wb + 4) : 0.f, wb ? occ::F(wb + 8) : 0.f, wb ? occ::F(wb + 12) : 0.f);
            fnv_host_log(b3);
            std::vector<waterocc::Rect> lr; waterocc::leaf_rects(node, 0, lr);
            std::string m = "[water]   meshes:";
            for (size_t i = 0; i < lr.size() && i < 8; ++i)
            { char q[80]; snprintf(q, sizeof q, " %.0f..%.0f,%.0f..%.0f", lr[i].x0, lr[i].x1, lr[i].y0, lr[i].y1); m += q; }
            m += " (" + std::to_string(lr.size()) + ")\n";
            fnv_host_log(m.c_str());
        }
    }
    bool use_foot = false;
    static std::vector<waterocc::Rect> rects;
    const float wr = wb ? occ::F(wb + 12) : 0.f;
    if (wr > 1.5f && wr < 1e6f)
    {
        h = occ::F(wb + 8);                                       // the water surface: the bound's centre z (flat tiles;
                                                                  // the nodes sit at world 0,0,0 with the offset inside)
        if (foot)
        {
            rects.clear();
            waterocc::leaf_rects(node, 0, rects);
            if (rects.empty()) rects.push_back({occ::F(wb) - wr, occ::F(wb) + wr, occ::F(wb + 4) - wr, occ::F(wb + 4) + wr});
            use_foot = true;
        }
    }
    const uint32_t fr = g_present_count;
    bool vis;
    if (!use_foot && fr == waterocc::frame && h == waterocc::last_h) vis = waterocc::last_vis;   // several calls a frame
    else
    {
        vis = use_foot ? waterocc::foot_visible(h, rects) : waterocc::plane_visible(h);
        waterocc::frame = fr; waterocc::last_h = h; waterocc::last_vis = vis;
        ++waterocc::tests;
        if (!vis) ++waterocc::hidden;
        if (log && (waterocc::logged < 8 || waterocc::tests % 300 == 0))
        {
            ++waterocc::logged;
            char b2[400];
            snprintf(b2, sizeof b2, "[water] occlusion: ref %08x height %.0f -> %s%s%s; %u of %u tests hidden; FogParam %g %g %g %g\n", ref, h,
                     vis ? "visible (" : "hidden (", waterocc::why, ")", waterocc::hidden, waterocc::tests,
                     g_pal_fogparam[0], g_pal_fogparam[1], g_pal_fogparam[2], g_pal_fogparam[3]);
            fnv_host_log(b2);
        }
    }
    // FNV_WATER_FORCEHIDE=1 (test): every water test answers "not visible": the ceiling of this hook
    static const bool force = getenv("FNV_WATER_FORCEHIDE") && atoi(getenv("FNV_WATER_FORCEHIDE"));
    if (force) vis = false;
    // FNV_WATER_QUERY=<pixels> (2027-01-01; default 64, 0 = off): the renderer's count of water surface pixels in the main view
    // (pal_occlusion.h g_pal_water_*, Vulkan, precise counts; measured 2 frames late). The engine draws the water surface
    // whatever this hook answers (only its reflection goes), so the count keeps coming: fewer than <pixels> in the
    // latest measured frame (at most 6 frames old) -> the reflection is skipped (1: only when no water pixel shows).
    // Cost: water coming into view shows the last reflection for ~2-3 frames.
    static const uint32_t wquery = getenv("FNV_WATER_QUERY") ? (uint32_t)atoi(getenv("FNV_WATER_QUERY")) : 64u;   // clone Save 13: 2 px, +42%
    if (wquery && vis)
    {
        const uint32_t wf = g_pal_water_frame.load(std::memory_order_acquire);
        if (wf && fr - wf <= 6 && g_pal_water_samples.load(std::memory_order_relaxed) < wquery)
        {
            vis = false;
            snprintf(waterocc::why, sizeof waterocc::why, "%u water pixels in frame %u (%u water draws)", g_pal_water_samples.load(), wf, g_pal_water_draws.load(std::memory_order_relaxed));
        }
    }
    // per-frame tally for FNV_WATER_LOG: refs answered visible / tested in the previous frame, every 100 frames
    static uint32_t tf = 0, tv = 0, tn = 0;
    if (fr != tf)
    {
        if (log && tn && fr % 100 == 0)
        {
            char b4[200]; snprintf(b4, sizeof b4, "[water] frame %u: %u of %u water tests visible; water pixels %u in %u draws (frame %u)\n", tf, tv, tn,
                                   g_pal_water_samples.load(), g_pal_water_draws.load(), g_pal_water_frame.load());
            fnv_host_log(b4);
        }
        tf = fr; tv = 0; tn = 0;
    }
    ++tn; if (vis) ++tv;
    if (log && fr % 500 == 0)                                     // every test of one frame in 500, with its reason
    {
        char b5[360];
        snprintf(b5, sizeof b5, "[water]   frame %u test %u: ref %08x node %08x height %.0f bound r %.0f foot %d -> %s (%s)\n", fr, tn, ref, node, h, wr,
                 (int)use_foot, vis ? "visible" : "hidden", waterocc::why);
        fnv_host_log(b5);
    }
    if (!vis) s.eax &= ~0xffu;
}
namespace drawdist
{
const float small = getenv("FNV_SMALL_DIST") ? (float)atof(getenv("FNV_SMALL_DIST")) : 3500.f;
// Settings > Display > Draw Distance (port.ini drawdist=full|far|medium|near|verynear; FNV_DRAW_DIST=<units> overrides):
// the main pass skips any object whose bounding sphere lies wholly beyond the distance. Takes effect at once.
const char* const kNames[] = {"full", "far", "medium", "near", "verynear"};
const float kUnits[] = {0.f, 40000.f, 20000.f, 10000.f, 5000.f};
int g_level = -1;
int level()
{
    if (g_level < 0)
    {
        g_level = 0;
        if (const char* v = portini::get("drawdist"))
            for (int i = 0; i < 5; ++i) if (!strcmp(v, kNames[i])) g_level = i;
    }
    return g_level;
}
float dist()
{
    static const float env = getenv("FNV_DRAW_DIST") ? (float)atof(getenv("FNV_DRAW_DIST")) : -1.f;
    return env >= 0.f ? env : kUnits[level()];
}
float far_cur = 0.f;   // the distance in force this frame (set by the main pass)
uint32_t proc = 0, root = 0, last = ~0u, tested = 0, culled = 0, frames = 0;
float cx = 0, cy = 0, cz = 0;
const bool log = getenv("FNV_DRAW_LOG") != nullptr;
}  // namespace drawdist
// the per-object tests (game thread's culler or a parallel-culling worker's copy); true: skip the object
static bool fo3_cull_object(uint32_t ecx, uint32_t o)
{
    if (!o) return false;
    const bool own_d = ecx == drawdist::proc, own_o = ecx == occ::proc;
    const bool clone = parcul::culler && parcul::clone_id(ecx) >= 0;
    if (!(own_d || own_o || clone)) return false;
    if (M32(o) == parcul::kShadowSceneNode) return false;
    uint32_t b = M32(o + 0x20);
    if (!b) return false;
    if (drawdist::proc && o != drawdist::root)
    {
        float x = occ::F(b) - drawdist::cx, y = occ::F(b + 4) - drawdist::cy, z = occ::F(b + 8) - drawdist::cz, r = occ::F(b + 12);
        if (own_d) ++drawdist::tested;
        float tier = drawdist::small <= 0.f ? 0.f : r < 150.f ? drawdist::small : (r < 500.f ? drawdist::small * 1.8f : 0.f);
        if (drawdist::far_cur > 0.f && (tier <= 0.f || tier > drawdist::far_cur)) tier = drawdist::far_cur;
        if (tier > 0.f && r > 1.5f && !(occ::F(b) == 0.f && occ::F(b + 4) == 0.f && occ::F(b + 8) == 0.f) && sqrtf(x * x + y * y + z * z) - r > tier)
        {
            if (own_d) ++drawdist::culled;
            return true;
        }
    }
    if (occ::proc && o != occ::root)
    {
        if (own_o) ++occ::tested;
        if (occ::occluded(b)) { if (own_o) ++occ::culled; return true; }
    }
    return false;
}

// BSCullingProcess::AppendVirtual (thiscall(geometry), ret 4): recorded instead of registered during a parallel pass
void f_00b22ee0(FnvCpu& s)
{
    if (parcul::culler)
    {
        if (parcul::deferring && s.ecx == parcul::culler) { parcul::seq.push_back(M32(s.esp + 4)); s.esp += 8; return; }
        int id = parcul::clone_id(s.ecx);
        if (id >= 0) { parcul::wk[id].out.push_back(M32(s.esp + 4)); s.esp += 8; return; }
    }
    f_00b22ee0_orig(s);
}
// FNV_REFL_LOG: draws and primitives issued inside each water-system function (inclusive), per frame every 300 frames
// (diagnosis 2026-12-30: which one sends the reflection pass's geometry)
namespace waterprof
{
const uint32_t kAddr[] = {0x007bd600u, 0x007bd8b0u, 0x007bdb70u, 0x007bde70u, 0x007be2e0u, 0x007beac0u, 0x007bf400u, 0x007bf6b0u, 0x007c0a00u, 0x007c2120u, 0x007bc190u, 0x007c1480u, 0x007c3400u, 0x007c2b60u};
constexpr int kN = sizeof(kAddr) / sizeof(kAddr[0]);
uint64_t calls[kN], draws[kN], prims[kN];
uint32_t last_frame = 0;
void report()
{
    static const bool on = getenv("FNV_REFL_LOG") != nullptr;
    if (!on) return;
    const uint32_t fr = g_present_count;
    if (!last_frame) { last_frame = fr; return; }
    if (fr - last_frame < 300) return;
    const double n = fr - last_frame;
    std::string b = "[refl] water functions per frame (calls, draws, prims):";
    char t[96];
    for (int i = 0; i < kN; ++i)
        if (calls[i]) { snprintf(t, sizeof t, " %06x %.2f/%.1f/%.0f;", kAddr[i] & 0xffffff, calls[i] / n, draws[i] / n, prims[i] / n); b += t; calls[i] = draws[i] = prims[i] = 0; }
    b += "\n";
    fnv_host_log(b.c_str());
    last_frame = fr;
}
}  // namespace waterprof
namespace waterprof { uint32_t in_refl = 0, cull_calls = 0; void log_node(); }
#define WATERPROF(I, A) void f_##A##_orig(FnvCpu& s); void f_##A(FnvCpu& s) { \
    if (0x##A##u == 0x007bde70u) { waterprof::log_node(); ++waterprof::in_refl; } \
    struct Out { uint32_t a; ~Out() { if (a == 0x007bde70u) --waterprof::in_refl; } } out_{0x##A##u}; \
    const bool main = pthread_equal(pthread_self(), occ::main_tid); \
    const uint32_t d0 = g_draw_stats[0], p0 = g_draw_stats[1]; f_##A##_orig(s); \
    if (main) { waterprof::calls[I]++; waterprof::draws[I] += g_draw_stats[0] - d0; waterprof::prims[I] += g_draw_stats[1] - p0; waterprof::report(); } }
WATERPROF(0, 007bd600)
WATERPROF(1, 007bd8b0)
WATERPROF(2, 007bdb70)
WATERPROF(3, 007bde70)
WATERPROF(4, 007be2e0)
WATERPROF(5, 007beac0)
WATERPROF(6, 007bf400)
WATERPROF(7, 007bf6b0)
WATERPROF(8, 007c0a00)
WATERPROF(9, 007c2120)
WATERPROF(10, 007bc190)
WATERPROF(11, 007c1480)
WATERPROF(12, 007c3400)
WATERPROF(13, 007c2b60)
namespace waterprof
{
// the node 0x007bde70 reflects ([0x12263b4]): name, children (name, child count), a few times
void log_node()
{
    static const bool on = getenv("FNV_REFL_LOG") != nullptr;
    static int n = 0;
    if (!on) return;
    if (n == 0 && g_present_count < 1200) return;
    if (n++ >= 3 && n % 600) return;
    uint32_t node = M32(0x012263b4u);
    auto nm = [](uint32_t o) { uint32_t p = o ? M32(o + 8) : 0; return p ? (const char*)(uintptr_t)p : "-"; };
    char t[200];
    snprintf(t, sizeof t, "[refl] 7bde70 frame %u: node %08x '%s' vt %08x parent %08x '%s'; cull calls in the last call %u\n", g_present_count,
             node, nm(node), node ? M32(node) : 0, node ? M32(node + 0x18) : 0, nm(node ? M32(node + 0x18) : 0), cull_calls);
    std::string b = t;
    uint32_t kids = node ? M32(node + 0xa0) : 0, k = node ? M16(node + 0xa6) : 0;
    for (uint32_t i = 0; kids && i < k && i < 24; ++i)
    {
        uint32_t c = M32(kids + 4 * i);
        if (!c) { b += "[refl]   (null)\n"; continue; }
        snprintf(t, sizeof t, "[refl]   %u: %08x vt %08x '%s' (%u children)\n", i, c, M32(c), nm(c), (uint32_t)M16(c + 0xa6));
        b += t;
    }
    fnv_host_log(b.c_str());
}
}  // namespace waterprof
// the water reflection's node list (0x01226370, filled by 0x007bf6b0 through this push, culled by 0x00bd3850):
// FNV_REFL_LOG names each node added; FNV_REFL_SKIP=<bits> (test) leaves out the adds whose index (0-based, per
// fill) has its bit set
void f_007bb3b0_orig(FnvCpu& s);
void f_007bb3b0(FnvCpu& s)
{
    if (s.ecx == 0x01226370u)
    {
        static const bool log = getenv("FNV_REFL_LOG") != nullptr;
        static const uint32_t skip = getenv("FNV_REFL_SKIP") ? (uint32_t)strtoul(getenv("FNV_REFL_SKIP"), nullptr, 0) : 0;
        static uint32_t frame = ~0u, idx = 0, logged = 0;
        if (frame != g_present_count) { frame = g_present_count; idx = 0; }
        const uint32_t node = M32(M32(s.esp + 4)), i = idx++;
        if (log && (logged < 12 || (g_present_count % 600 == 0)))
        {
            ++logged;
            uint32_t nm = node ? M32(node + 8) : 0;
            char t[200];
            snprintf(t, sizeof t, "[refl] list add %u frame %u: node %08x vt %08x '%s' (%u children)%s\n", i, g_present_count, node,
                     node ? M32(node) : 0, nm ? (const char*)(uintptr_t)nm : "-", node ? (uint32_t)M16(node + 0xa6) : 0,
                     (skip >> i) & 1 ? " SKIPPED" : "");
            fnv_host_log(t);
            if (logged <= 4 && node)
            {
                std::string c = "[refl]     children:";
                uint32_t kids = M32(node + 0xa0), n = M16(node + 0xa6);
                for (uint32_t j = 0; kids && j < n && j < 10; ++j)
                {
                    uint32_t k = M32(kids + 4 * j), kn = k ? M32(k + 8) : 0;
                    char u[96];
                    snprintf(u, sizeof u, " '%s' vt %08x (%u) at %.0f %.0f %.0f r %.0f;", kn ? (const char*)(uintptr_t)kn : "-", k ? M32(k) : 0,
                             k ? (uint32_t)M16(k + 0xa6) : 0, k ? occ::F(k + 0x58) : 0.f, k ? occ::F(k + 0x5c) : 0.f, k ? occ::F(k + 0x60) : 0.f,
                             k ? occ::F(k + 0x2c) : 0.f);
                    c += u;
                }
                c += "\n";
                fnv_host_log(c.c_str());
            }
        }
        // FNV_REFL_TREE=<frame> (diagnosis, 2027-01-01): once, at that frame, WorldRoot's tree (3 levels, names, child
        // counts, world bound) to find the loaded cells' land nodes (New Vegas reflects those instead of the LOD)
        static const uint32_t tree_at = getenv("FNV_REFL_TREE") ? (uint32_t)atoi(getenv("FNV_REFL_TREE")) : 0;
        static bool tree_done = false;
        if (tree_at && !tree_done && g_present_count >= tree_at)
        {
            tree_done = true;
            struct D
            {
                static void go(uint32_t n, int depth, std::string& out)
                {
                    if (!n || n < 0x400000u) return;
                    const uint32_t nm = M32(n + 8);
                    const bool isnode = M32(M32(n) + 0xc) == 0x00588dc0u;
                    const uint32_t kids = isnode ? M32(n + 0xa0) : 0, cnt = isnode ? M16(n + 0xa6) : 0;
                    char t[200];
                    snprintf(t, sizeof t, "[refltree] %*s%08x vt %08x '%s' %u children, at %.0f %.0f %.0f r %.0f, flags %08x\n", depth * 2, "", n, M32(n),
                             nm ? (const char*)(uintptr_t)nm : "-", cnt, occ::F(n + 0x58), occ::F(n + 0x5c), occ::F(n + 0x60), occ::F(n + 0x2c), M32(n + 0x30));
                    fnv_host_log(t);
                    if (depth >= 4 || (nm && (!strcmp((const char*)(uintptr_t)nm, "Master Particle Systems") || !strcmp((const char*)(uintptr_t)nm, "WaterLOD") || !strcmp((const char*)(uintptr_t)nm, "Sky"))))
                        return;
                    for (uint32_t j = 0; kids && j < cnt && j < 12; ++j) go(M32(kids + 4 * j), depth + 1, out);
                    (void)0;
                }
            };
            std::string out;
            char g[200];
            snprintf(g, sizeof g, "[refltree] land LOD [0x01221480] %08x, object LOD [0x01221474] %08x, trees [0x01221478] %08x\n", M32(0x01221480u),
                     M32(0x01221474u), M32(0x01221478u));
            fnv_host_log(g);
            D::go(M32(0x0123c70cu), 0, out);
        }
        if (i < 32 && ((skip >> i) & 1)) { s.esp += 8; return; }   // ret 4
        // FNV_REFL_MODE=nv (2027-01-01, user: "port New Vegas's reflection setup to FO3"): New Vegas's water types
        // (BGSPlaceableWater flags; FalloutNV.esm's big water WaterP2048x2048 0x10070fc7) reflect the sky and the
        // loaded cells' terrain, not the distant LOD (TESWaterSystem::MTSetupSelectiveReflectionTexture: LOD land /
        // buildings / trees only with their flags, land = the grid cells' 4 land quads). Here: the sky stays, the
        // terrain LOD entry becomes the loaded cells' land nodes (cell roots under 'ObjectLODRoot', 9 children each,
        // child 2 = the 4 land quads), object LOD and LOD trees are left out.
        static const bool nvmode = getenv("FNV_REFL_MODE") && !strcmp(getenv("FNV_REFL_MODE"), "nv");
        if (nvmode && node && (node == M32(0x01221474u) || node == M32(0x01221478u))) { s.esp += 8; return; }
        if (nvmode && node && node == M32(0x01221480u))
        {
            uint32_t cells = 0;
            const uint32_t wr = M32(0x0123c70cu);
            const uint32_t ssn = wr && M16(wr + 0xa6) >= 2 ? M32(M32(wr + 0xa0) + 4) : 0;
            for (uint32_t j = 0; ssn && j < M16(ssn + 0xa6) && !cells; ++j)
            {
                const uint32_t c = M32(M32(ssn + 0xa0) + 4 * j), nm = c ? M32(c + 8) : 0;
                if (nm && !strcmp((const char*)(uintptr_t)nm, "ObjectLODRoot")) cells = c;
            }
            const uint32_t esp0 = s.esp, slot = M32(esp0 + 4), keep = M32(slot);
            static uint32_t pushed_log = 0;
            uint32_t pushed = 0;
            for (uint32_t j = 0; cells && j < M16(cells + 0xa6); ++j)
            {
                const uint32_t c = M32(M32(cells + 0xa0) + 4 * j);
                if (!c || M32(M32(c) + 0xc) != 0x00588dc0u || M16(c + 0xa6) != 9) continue;
                const uint32_t land = M32(M32(c + 0xa0) + 8);
                if (!land || M32(M32(land) + 0xc) != 0x00588dc0u || !M16(land + 0xa6)) continue;
                M32(slot) = land;                          // the push takes a reference to the node pointer
                s.esp = esp0; s.ecx = 0x01226370u;         // thiscall: the list (the previous push clobbered ecx)
                f_007bb3b0_orig(s);
                ++pushed;
            }
            M32(slot) = keep;
            s.esp = esp0 + 8;                              // ret 4 (the LOD root itself is not pushed)
            if (pushed_log < 4 || g_present_count % 1200 == 0)
            {
                ++pushed_log;
                char t[120]; snprintf(t, sizeof t, "[refl] nv mode: %u loaded land nodes instead of the terrain LOD (frame %u)\n", pushed, g_present_count);
                fnv_host_log(t);
            }
            return;
        }
        // FNV_REFL_DROP=land,objects,trees (test): leave those LOD roots out of the reflection (the list's other
        // entries: the sky). land = [0x01221480] (the terrain LOD quadtree), objects = [0x01221474] (object LOD blocks),
        // trees = [0x01221478] ('LOD Trees')
        static const char* drop = getenv("FNV_REFL_DROP");
        if (drop && node && ((strstr(drop, "land") && node == M32(0x01221480u)) || (strstr(drop, "objects") && node == M32(0x01221474u)) ||
                             (strstr(drop, "trees") && node == M32(0x01221478u))))
        { s.esp += 8; return; }
    }
    f_007bb3b0_orig(s);
}
// FNV_REFL_LOG=1 (diagnosis, 2026-12-30): culling passes of cameras other than the main one (the water reflection is
// one): camera, scene root, two levels of child names (with child counts), the first 12 such passes and every 600th
namespace refl
{
uint32_t passes = 0;
const char* nm(uint32_t o) { uint32_t n = o ? M32(o + 8) : 0; return n ? (const char*)(uintptr_t)n : "-"; }
void log_pass(uint32_t culler, uint32_t camera, uint32_t scene)
{
    static const bool on = getenv("FNV_REFL_LOG") != nullptr;
    if (!on || !(passes < 12 || passes % 600 == 0)) { ++passes; return; }
    ++passes;
    std::string b;
    char t[200];
    snprintf(t, sizeof t, "[refl] pass %u frame %u: culler %08x (vt %08x) camera %08x scene %08x '%s' (vt %08x)\n", passes, g_present_count,
             culler, culler ? M32(culler) : 0, camera, scene, nm(scene), scene ? M32(scene) : 0);
    b += t;
    uint32_t kids = scene ? M32(scene + 0xa0) : 0, n = scene ? M16(scene + 0xa6) : 0;
    for (uint32_t i = 0; kids && i < n && i < 24; ++i)
    {
        uint32_t c = M32(kids + 4 * i);
        if (!c) continue;
        uint32_t k2 = M32(c + 0xa0), n2 = M16(c + 0xa6);
        snprintf(t, sizeof t, "[refl]   %u: %08x vt %08x '%s' (%u children)", i, c, M32(c), nm(c), n2);
        b += t;
        for (uint32_t j = 0; k2 && j < n2 && j < 12; ++j)
        {
            uint32_t c2 = M32(k2 + 4 * j);
            if (!c2) continue;
            snprintf(t, sizeof t, " | '%s' %u", nm(c2), (uint32_t)M16(c2 + 0xa6));
            b += t;
        }
        b += "\n";
    }
    fnv_host_log(b.c_str());
}
// every main-camera pass of frames 1200..1203 (after the load): is the reflection a second pass with the main camera?
void log_main(uint32_t culler, uint32_t camera, uint32_t scene, uint32_t set)
{
    static const bool on = getenv("FNV_REFL_LOG") != nullptr;
    static uint32_t first = 0;
    if (!on) return;
    if (!first && g_present_count >= 1200) first = g_present_count;
    if (!first || g_present_count > first + 3) return;
    char t[300];
    snprintf(t, sizeof t, "[refl] main-camera pass frame %u: culler %08x vt %08x scene %08x '%s' set %08x; camera at %.0f %.0f %.0f, "
             "view row %.3f %.3f %.3f\n", g_present_count, culler, M32(culler), scene, nm(scene), set,
             occ::F(camera + 0x8c), occ::F(camera + 0x90), occ::F(camera + 0x94),
             occ::F(camera + 0x9c + 48), occ::F(camera + 0x9c + 52), occ::F(camera + 0x9c + 56));
    fnv_host_log(t);
    uint32_t kids = scene ? M32(scene + 0xa0) : 0, n = scene ? M16(scene + 0xa6) : 0;
    std::string b;
    for (uint32_t i = 0; kids && i < n && i < 24; ++i)
    {
        uint32_t c = M32(kids + 4 * i);
        if (!c) continue;
        uint32_t k2 = M32(c + 0xa0), n2 = M16(c + 0xa6);
        snprintf(t, sizeof t, "[refl]   %u: '%s' (%u)", i, nm(c), n2); b += t;
        for (uint32_t j = 0; k2 && j < n2 && j < 16; ++j)
        {
            uint32_t c2 = M32(k2 + 4 * j);
            if (c2) { snprintf(t, sizeof t, " | '%s' %u", nm(c2), (uint32_t)M16(c2 + 0xa6)); b += t; }
        }
        b += "\n";
    }
    fnv_host_log(b.c_str());
}
}  // namespace refl
// NiCullingProcess::Process(camera, scene, set) (thiscall, ret 0xC): the main camera's pass, once per frame, engages
void f_00b22df0(FnvCpu& s)
{
    bool par = false, omain = false, dmain = false;
    {
        uint32_t camera = M32(s.esp + 4), sg = M32(parcul::kSceneGraph), mcam = sg ? M32(sg + 0xac) : 0;
        if (camera && camera == mcam)
        {
            omain = occ::begin(s.ecx, camera, M32(s.esp + 8));
            if ((drawdist::small > 0.f || drawdist::dist() > 0.f) && !drawdist::proc && drawdist::last != g_present_count)
            {
                dmain = true;
                drawdist::last = g_present_count; drawdist::proc = s.ecx; drawdist::root = M32(s.esp + 8);
                drawdist::far_cur = drawdist::dist();
                drawdist::cx = occ::F(camera + 0x8c); drawdist::cy = occ::F(camera + 0x90); drawdist::cz = occ::F(camera + 0x94);
                if (drawdist::log && ++drawdist::frames % 150 == 0)
                {
                    char b[160];
                    snprintf(b, sizeof b, "[dist] small-object distance %.0f, last pass %u tested, %u culled\n", drawdist::small, drawdist::tested, drawdist::culled);
                    fnv_host_log(b);
                }
                drawdist::tested = drawdist::culled = 0;
            }
        }
    }
    if (parcul::nthreads > 0 && !parcul::culler)
    {
        uint32_t camera = M32(s.esp + 4), sg = M32(parcul::kSceneGraph), mcam = sg ? M32(sg + 0xac) : 0;
        static uint32_t last = ~0u;
        if (camera && camera == mcam && last != g_present_count)
        {
            last = g_present_count;
            parcul::begin(s.ecx, M32(s.esp + 8), M32(s.esp + 12));
            par = parcul::culler != 0;
        }
    }
    f_00b22df0_orig(s);
    if (par) parcul::end();
    if (omain) occ::proc = 0;
    if (dmain) drawdist::proc = 0;
}
// BSMultiBoundRoom::OnVisible (thiscall(culler), ret 4): interior rooms culled in parallel
void f_00b31700(FnvCpu& s)
{
    if (!parcul::room_eligible(s.ecx, M32(s.esp + 4))) { f_00b31700_orig(s); return; }
    parcul::room = s.ecx;
    parcul::room_slot = parcul::kNoRoom;
    f_00b31700_orig(s);
    parcul::room = 0;
    parcul::room_slot = parcul::kNoRoom;
}
// BSCullingProcess::Process (thiscall(object), ret 4): records work items on the main culler, sends objects whose
// OnVisible is not worker-safe back to the game thread from a worker's copy
void f_00b22d20(FnvCpu& s)
{
    if (waterprof::in_refl) ++waterprof::cull_calls;
    if (parcul::culler)
    {
        uint32_t o = M32(s.esp + 4);
        if (s.ecx == parcul::culler)
        {
            if (parcul::session && parcul::room && parcul::room_slot == parcul::kNoRoom && o && M32(o + 0x18) == parcul::room) parcul::room_open();
            if (parcul::deferring)
            {
                if (o && parcul::nitems < parcul::kMaxItems && parcul::is_item(o))
                {
                    uint32_t i = parcul::nitems++;
                    parcul::items[i] = {o, M32(s.ecx + 0x90), 0, 0, 0, parcul::session ? parcul::room_slot : parcul::kNoRoom};
                    parcul::seq.push_back(parcul::kTask | (uint64_t)i);
                    parcul::published.store(parcul::nitems, std::memory_order_release);
                    s.esp += 8;
                    return;
                }
            }
            else if (o && o == parcul::olr && !parcul::split_done) { parcul::split(s); return; }
            else if (o && o == parcul::ssn_split && !parcul::split_done && parcul::nwk > 1) { parcul::run_session(s); return; }
        }
        else if (o)
        {
            int id = parcul::clone_id(s.ecx);
            if (id >= 0 && !parcul::worker_safe(o))
            {
                parcul::wk[id].out.push_back(parcul::kTask | ((uint64_t)(M32(s.ecx + 0x90) & 0xff) << 40) | o);
                s.esp += 8;
                return;
            }
        }
    }
    if (fo3_cull_object(s.ecx, M32(s.esp + 4))) { s.esp += 8; return; }   // ret 4
    f_00b22d20_orig(s);
}

// Fast exit (2026-12-22): the main loop (0x009b31a0) leaves on the quit byte [[0x0123c5d4]+1] into its shutdown at
// 0x009b3ff8, which tears down managers while game threads still run (see the quit crash below: after fixing one
// thread, another, 0x00b310ee, polls closed handles next). Nothing is written during the teardown (checked: no file
// opened, saves and INIs are written earlier), so the process ends there, as ExitProcess does here (_exit).
// FNV_FAST_EXIT=0: run the game's teardown.
extern "C" void fo3_fast_exit()
{
    if (getenv("FNV_FAST_EXIT") && !atoi(getenv("FNV_FAST_EXIT"))) return;
    fnv_host_log("[quit] the game is quitting: process ends before its teardown\n");
    fflush(nullptr);
    _exit(0);
}

// Quit crash (2026-12-22): a game thread (thread proc 0x009405e0, a vtable method of the thread object [0x0123a93c],
// vtable 0x00f9ad24) wakes every 50 ms and calls 0x009406b0 (ecx = the singleton [0x0123a938]) and 0x009403f0. At quit
// the main thread runs that thread object's deleting destructor (0x0093ecc0: closes its semaphores +0x40 and +0x34,
// then frees it) without stopping the thread, which is blocked in WaitForSingleObject(+0x34, INFINITE) (0x00940660): the
// wait fails on the closed handle and the thread runs on into freed objects (signal 11 at [0+0xF8] or [0+0xAC] on every
// quit; reproduced on the PC by quitting from the main menu; the game's own race, Fallout 3 on Windows is known for
// crashing on exit). Fix: before that destructor, set the thread's stop flag (+0x4A, checked at the end of each tick),
// make its ticks no-ops, release +0x34 so the wait returns, and wait (up to 1 s) for the thread procedure to return.
// The singleton's destructor (0x0093e9b0) also marks quitting, for a quit path that runs it first.
bool pal_release_semaphore(uint32_t h);
std::atomic<bool> g_fo3_quitting{false}, g_fo3_upd_exited{false};
void f_009405e0_orig(FnvCpu& s);
void f_009405e0(FnvCpu& s)
{
    f_009405e0_orig(s);
    g_fo3_upd_exited.store(true, std::memory_order_release);
}
void f_0093ecc0_orig(FnvCpu& s);
void f_0093ecc0(FnvCpu& s)
{
    const uint32_t t = s.ecx;
    if (t && t == M32(0x0123a93cu) && !g_fo3_upd_exited.load(std::memory_order_acquire))
    {
        g_fo3_quitting.store(true, std::memory_order_release);
        M8(t + 0x4a) = 1;
        int ms = 0;
        for (; ms < 1000 && !g_fo3_upd_exited.load(std::memory_order_acquire); ms += 5)
        {
            if (ms % 50 == 0) pal_release_semaphore(M32(t + 0x34));
            usleep(5000);
        }
        char b[120];
        snprintf(b, sizeof b, "[quit] update thread %s (%d ms) before its object is destroyed\n",
                 g_fo3_upd_exited.load() ? "stopped" : "did not stop", ms);
        fnv_host_log(b);
    }
    f_0093ecc0_orig(s);
}
void f_0093e9b0_orig(FnvCpu& s);
void f_0093e9b0(FnvCpu& s)
{
    g_fo3_quitting.store(true, std::memory_order_release);
    f_0093e9b0_orig(s);
}
void f_009406b0_orig(FnvCpu& s);
void f_009406b0(FnvCpu& s)
{
    if (!s.ecx || g_fo3_quitting.load(std::memory_order_acquire)) { s.esp += 4; return; }   // ret
    f_009406b0_orig(s);
}
void f_009403f0_orig(FnvCpu& s);
void f_009403f0(FnvCpu& s)
{
    if (g_fo3_quitting.load(std::memory_order_acquire)) { s.esp += 4; return; }             // ret
    f_009403f0_orig(s);
}

// ---- light cap for the SM2 pass builder (fnv_hooks.cpp lightcap, same design and defaults) -------------------------------
// BSShaderPPLightingProperty::GetRenderPasses_2x is 0x00bffd90 here (vtable 0x0100c3f8 slot 68; New Vegas 0x00bdf790,
// slot 70: the same flag tests in the same order, ret 0x18). Its active-light count 0x00b7d720 is New Vegas's
// 0x00b707d0 instruction for instruction: light list +0x60 (node next +0, ShadowSceneLight +8), light +0x110 != 0xff,
// +0xEC clear, NiLight +0xF8 not culled (+0x30 & 1); NiLight colours as New Vegas (specular +0xE0, read by the builder).
// An object with more than FNV_MAX_LIGHTS (default 2; 0 = off) active lights gets its list cut to the most significant
// ones for the call, unless that drops more than FNV_LIGHT_LOSS (0.3) of its light: one pass instead of the 7-9 pass
// chain. Env-map passes (property flag 0x80 without projected 0x20000) are dropped unless FNV_ENVMAP=1.
namespace lightcap {
// Settings > Display > Interior Lighting Full/Fast (port.ini lighting=fast|full, default fast; FNV_MAX_LIGHTS overrides)
int g_fast = -1;
bool fast()
{
    if (g_fast < 0)
    {
        const char* v = portini::get("lighting");
        g_fast = getenv("FNV_MAX_LIGHTS") ? atoi(getenv("FNV_MAX_LIGHTS")) > 0 : !(v && !strcmp(v, "full"));
    }
    return g_fast;
}
const int kMaxEnv = getenv("FNV_MAX_LIGHTS") ? atoi(getenv("FNV_MAX_LIGHTS")) : 2;
int max_lights() { return fast() ? (kMaxEnv > 0 ? kMaxEnv : 2) : 0; }
const float kLoss = getenv("FNV_LIGHT_LOSS") ? (float)atof(getenv("FNV_LIGHT_LOSS")) : 0.3f;
int g_envmap = -1;   // port.ini reflections=on / FNV_ENVMAP=1 restore the env-map passes (default off)
bool envmap()
{
    if (g_envmap < 0)
    {
        const char* v = portini::get("reflections");
        g_envmap = getenv("FNV_ENVMAP") ? atoi(getenv("FNV_ENVMAP")) != 0 : (v && !strcmp(v, "on"));
    }
    return g_envmap;
}
uint64_t calls, capped, env_dropped;
struct Cand { float s; uint32_t i; };
bool active(uint32_t l)
{
    if (!l || M16(l + 0x110) == 0xff || M8(l + 0xec)) return false;
    uint32_t nl = M32(l + 0xf8);
    return nl && !(M8(nl + 0x30) & 1);
}
float score(uint32_t l, const float* c, float rg)
{
    uint32_t nl = M32(l + 0xf8);
    float radius = occ::F(nl + 0xe0);
    float lum = (occ::F(nl + 0xd4) * 0.3f + occ::F(nl + 0xd8) * 0.59f + occ::F(nl + 0xdc) * 0.11f) * occ::F(nl + 0xc4);
    if (!(radius > 0.f)) return 1e30f;
    float dx = occ::F(nl + 0x8c) - c[0], dy = occ::F(nl + 0x90) - c[1], dz = occ::F(nl + 0x94) - c[2];
    float d = sqrtf(dx * dx + dy * dy + dz * dz) - rg;
    if (d < 0.f) d = 0.f;
    float t = 1.f - d / radius;
    return t > 0.f ? lum * t * t : 0.f;
}
}  // namespace lightcap
void f_00bffd90_orig(FnvCpu& s);
void f_00bffd90(FnvCpu& s)
{
    using namespace lightcap;
    const int kMax = max_lights();
    const uint32_t prop = s.ecx, geom = M32(s.esp + 4);
    uint32_t nodes[64], next[64], n = 0;
    Cand cand[64];
    int nc = 0;
    if (kMax > 0)
    {
        ++calls;
        int act = 0;
        for (uint32_t p = M32(prop + 0x60); p && n < 64; p = M32(p)) { nodes[n] = p; next[n] = M32(p); act += active(M32(p + 8)); ++n; }
        if (act <= kMax || n >= 64) n = 0;
    }
    uint32_t head0 = 0;
    if (n)
    {
        uint32_t b = geom ? M32(geom + 0x20) : 0;
        float c[3] = {0, 0, 0}, rg = 0;
        if (b) { c[0] = occ::F(b); c[1] = occ::F(b + 4); c[2] = occ::F(b + 8); rg = occ::F(b + 12); }
        for (uint32_t i = 0; i < n; ++i)
            if (active(M32(nodes[i] + 8))) cand[nc++] = {score(M32(nodes[i] + 8), c, rg), i};
        std::partial_sort(cand, cand + kMax, cand + nc, [](const Cand& a, const Cand& b) { return a.s > b.s; });
        float all = 0, kept = 0;
        for (int k = 0; k < nc; ++k) { float v = cand[k].s > 1e29f ? 0.f : cand[k].s; all += v; if (k < kMax) kept += v; }
        if (all > 0 && all - kept > kLoss * all) n = 0;
    }
    if (n)
    {
        std::sort(cand, cand + kMax, [](const Cand& a, const Cand& b) { return a.i < b.i; });
        head0 = M32(prop + 0x60);
        M32(prop + 0x60) = nodes[cand[0].i];
        for (int k = 0; k < kMax; ++k) M32(nodes[cand[k].i]) = k + 1 < kMax ? nodes[cand[k + 1].i] : 0;
        ++capped;
    }
    const uint32_t pflags = M32(prop + 0x20);
    const bool noenv = (pflags & 0x80) && !(pflags & 0x20000) && !envmap();
    if (noenv) { M32(prop + 0x20) = pflags & ~0x80u; ++env_dropped; }
    f_00bffd90_orig(s);
    if (noenv) M32(prop + 0x20) |= 0x80u;
    if (n)
    {
        M32(prop + 0x60) = head0;
        for (uint32_t i = 0; i < n; ++i) M32(nodes[i]) = next[i];
    }
    static const bool llog = getenv("FNV_LIGHT_LOG") != nullptr;
    if (llog && calls % 2000 == 0)
    {
        char b[160];
        snprintf(b, sizeof b, "[lights] %llu pass builds, %llu capped, %llu env passes dropped\n", (unsigned long long)calls,
                 (unsigned long long)capped, (unsigned long long)env_dropped);
        fnv_host_log(b);
    }
}

// ---- memory reclaim (New Vegas: fnv_hooks.cpp f_00878110, the same triggers) --------------------------------------------
// Fallout 3 runs its reclaim (ProcessMemoryProblem 0x009a66a0: thiscall on the MemoryManager 0x011165dc (globmap: 108
// mapped functions), (0, pass, bool* first), returns the next pass) only when an allocation fails (0x009d9f01, VirtualAlloc
// retries 0x009daad0/0x009dabd0), which never happens here, so the pools only grow. Passes (jump table 0x009a6838):
// 0 player-side cleanup (main thread), 1 heap compaction (0x009dac30), 2 buffered cells (TES data 0x012216f0), 3/4 cache
// purges (0x00b2d620), 5 a heavy main-thread purge through the player, 6/7 sleep-and-retry for a failing allocation. The
// port runs passes 0..FNV_MEM_PASSES (default 4) from the main thread's input poll (pal_start.cpp, the console's safe
// point) on kernel pressure (g_fnv_mem_pressure, host_linux.cpp) at most every FNV_MEM_GC_SECS (6), or when rss+swap is
// over FNV_MEM_SOFT_MB (650) at most every FNV_MEM_EVERY (45; 0 = off); never while the loading menu exists (its
// singleton [0x0123a938]: New Vegas's loading thread crashed after a reclaim burst).
double fnv_host_elapsed();
void fnv_host_mem_kb(long* rss, long* swap);
void fo3_mem_tick(FnvCpu& s)
{
    static const int passes = getenv("FNV_MEM_PASSES") ? atoi(getenv("FNV_MEM_PASSES")) : 4;
    if (passes < 0 || M32(0x0123a938u)) return;
    static const double gc_secs = getenv("FNV_MEM_GC_SECS") ? atof(getenv("FNV_MEM_GC_SECS")) : 6.0;
    static const double every_secs = getenv("FNV_MEM_EVERY") ? atof(getenv("FNV_MEM_EVERY")) : 45.0;
    static const long soft_mb = getenv("FNV_MEM_SOFT_MB") ? atol(getenv("FNV_MEM_SOFT_MB")) : 650;
    const double now = fnv_host_elapsed();
    static double last_gc = 0.0, last_check = 0.0;
    char why[96] = "";
    if (g_fnv_mem_pressure) { if (now - last_gc < gc_secs) return; snprintf(why, sizeof why, "kernel pressure"); }
    else
    {
        if (every_secs <= 0 || now - last_gc < every_secs || now - last_check < 1.0) return;
        last_check = now;
        long rss, swap;
        fnv_host_mem_kb(&rss, &swap);
        const long tot = (rss + swap) >> 10;
        if (tot <= soft_mb) return;
        snprintf(why, sizeof why, "soft floor: rss+swap %ld MB over %ld MB", tot, soft_mb);
    }
    last_gc = now;
    long rss0, swap0;
    fnv_host_mem_kb(&rss0, &swap0);
    uint32_t eax = s.eax, ecx = s.ecx, edx = s.edx;
    uint8_t* first = (uint8_t*)low_calloc(1, 4);
    const uint32_t fp = low_u32(first);
    for (int p = 0; p <= passes && p <= 4; ++p)
    {
        M8(fp) = 1;
        s.ecx = 0x011165dcu;
        const uint32_t a[3] = {0, (uint32_t)p, fp};
        fnv_guest_call(s, 0x009a66a0u, a, 3);
    }
    low_free(first);
    s.eax = eax; s.ecx = ecx; s.edx = edx;
    long rss1, swap1;
    fnv_host_mem_kb(&rss1, &swap1);
    static int nlog;
    if (nlog++ < 20)
    {
        char b[200];
        snprintf(b, sizeof b, "[mem] gc: %s; passes 0-%d: rss %ld -> %ld MB, swap %ld -> %ld MB\n", why, passes > 4 ? 4 : passes,
                 rss0 >> 10, rss1 >> 10, swap0 >> 10, swap1 >> 10);
        fnv_host_log(b);
    }
}

// ---- navmesh lookup cache (fnv_hooks.cpp navcache: +16% in New Vegas's REPCONN basement) ---------------------------------
// NavMesh::FindClosestTriangleForLocation(const NiPoint3* pos, uint16_t* tri, bool* inside) -> bool (thiscall, ret 0xC) is
// 0x00681a10 here (New Vegas 0x00696cf0: the same steps: grid lookup at +0xA8, the cell's u16 triangle list, 16-byte
// triangles at +0x3C with the flag test at +0xC, the full scan over +0x40 triangles as fallback, vertices +0x2C). Actors
// standing still ask the same question every frame. A per-thread cache keyed by the navmesh, its triangle/vertex arrays
// and count (a rebuilt or freed navmesh never matches) and the exact position bits replays the result.
// FNV_NAV_CACHE=0 off, =2 validates every hit against the original (mismatches logged).
namespace navcache
{
const int mode = getenv("FNV_NAV_CACHE") ? atoi(getenv("FNV_NAV_CACHE")) : 0;   // default off: Fallout 3 calls it rarely (<200 lookups a minute in the vault and outdoors), no gain to measure
struct Entry { uint32_t nav, tris, ntris, verts, x, y, z; uint16_t tri; uint8_t inside, ret, valid; };
thread_local Entry cache[256];
std::atomic<uint32_t> hits, misses, mismatches;
}
void f_00681a10_orig(FnvCpu& s);
void f_00681a10(FnvCpu& s)
{
    const uint32_t nav = s.ecx, pos = M32(s.esp + 4), tri_out = M32(s.esp + 8), in_out = M32(s.esp + 12);
    static const bool clog = getenv("FNV_NAV_LOG") != nullptr;
    static std::atomic<int> ncl;
    if (clog && ncl.fetch_add(1) < 3) { char b[96]; snprintf(b, sizeof b, "[navcache] call: navmesh %08x from %08x\n", nav, M32(s.esp)); fnv_host_log(b); }
    navcache::Entry key{};
    navcache::Entry* e = nullptr;
    if (navcache::mode && nav && pos && tri_out && in_out)
    {
        key.nav = nav; key.tris = M32(nav + 0x3c); key.ntris = M32(nav + 0x40); key.verts = M32(nav + 0x2c);
        key.x = M32(pos); key.y = M32(pos + 4); key.z = M32(pos + 8);
        uint32_t h = (key.nav ^ key.x * 2654435761u ^ key.y * 40503u ^ key.z * 2246822519u) * 2654435761u;
        e = &navcache::cache[h >> 24];
        if (e->valid && e->nav == key.nav && e->tris == key.tris && e->ntris == key.ntris && e->verts == key.verts &&
            e->x == key.x && e->y == key.y && e->z == key.z)
        {
            navcache::hits.fetch_add(1, std::memory_order_relaxed);
            if (navcache::mode == 2)
            {
                f_00681a10_orig(s);
                if ((s.eax & 0xff) != e->ret || M16(tri_out) != e->tri || M8(in_out) != e->inside)
                {
                    if (navcache::mismatches.fetch_add(1, std::memory_order_relaxed) < 10) fnv_host_log("[navcache] mismatch\n");
                    e->valid = 0;
                }
                return;
            }
            M16(tri_out) = e->tri;
            M8(in_out) = e->inside;
            s.eax = (s.eax & ~0xffu) | e->ret;
            s.esp += 16;                                  // ret 0xc
            return;
        }
    }
    f_00681a10_orig(s);
    if (e)
    {
        *e = key;
        e->tri = M16(tri_out); e->inside = M8(in_out); e->ret = s.eax & 0xff; e->valid = 1;
        uint32_t m = navcache::misses.fetch_add(1, std::memory_order_relaxed) + 1;
        static const bool nlog = getenv("FNV_NAV_LOG") != nullptr;
        if (nlog && m % 200 == 0)
        {
            char b[128];
            snprintf(b, sizeof b, "[navcache] %u hits, %u misses, %u mismatches\n", navcache::hits.load(), m, navcache::mismatches.load());
            fnv_host_log(b);
        }
    }
}

// ---- fast maths: native versions of hot SSE leaf functions (FNV_FASTMATH, default 1; FNV_FASTMATH_CHECK=n compares every
// n-th call against the lifted original, byte for byte, and logs differences). The lifted SSE code moves every lane
// through memory; these do the same single-precision operations in the same order (the build has -ffp-contract=off, so
// no fused multiply-add) with every load and store at the same point relative to the others, so results are bit-identical
// even when the result aliases an input. Profile: PC headless, outdoor save, game thread (perf, 2026-12-22).
namespace fastmath {
const bool on = !getenv("FNV_FASTMATH") || atoi(getenv("FNV_FASTMATH"));
const uint32_t check = getenv("FNV_FASTMATH_CHECK") ? (uint32_t)atoi(getenv("FNV_FASTMATH_CHECK")) : 0u;
std::atomic<uint32_t> ncall{0}, nbad{0}, nchk{0};
inline float LF(uint32_t a) { float f; memcpy(&f, (const void*)(uintptr_t)a, 4); return f; }
inline void SF(uint32_t a, float f) { memcpy((void*)(uintptr_t)a, &f, 4); }
inline bool due() { return check && ncall.fetch_add(1, std::memory_order_relaxed) % check == 0; }
void report(const char* fn, const uint8_t* want, const uint8_t* got, int n)
{
    uint32_t c = nchk.fetch_add(1, std::memory_order_relaxed) + 1;
    if (!memcmp(want, got, n)) { if ((c & (c - 1)) == 0) { char m[96]; snprintf(m, sizeof m, "[fastmath] %u checks, %u differ\n", c, nbad.load()); fnv_host_log(m); } return; }
    uint32_t b = nbad.fetch_add(1, std::memory_order_relaxed);
    if (b < 20)
    {
        char m[160];
        snprintf(m, sizeof m, "[fastmath] %s differs (#%u of %u checked)\n", fn, b + 1, c);
        fnv_host_log(m);
    }
}
// NiTransform::operator*(const NiTransform& b) (thiscall: a = ecx; result, b; ret 8): rotation +0..+0x20 (row major),
// translation +0x24, scale +0x30. Mirrors 0x00613320's order (see the disassembly: the result's scale and rotation are
// stored before some of a's fields are read again).
void transform_mul(uint32_t a, uint32_t out, uint32_t b)
{
    const float As = LF(a + 0x30);
    const float b0 = LF(b), b3 = LF(b + 0xc), b6 = LF(b + 0x18);
    SF(out + 0x30, As * LF(b + 0x30));
    const float a0 = LF(a), a1 = LF(a + 4), a2 = LF(a + 8), a3 = LF(a + 0xc), a4 = LF(a + 0x10), a5 = LF(a + 0x14);
    const float a6 = LF(a + 0x18), a7 = LF(a + 0x1c), a8 = LF(a + 0x20);
    const float r0 = (b0 * a0 + a1 * b3) + a2 * b6;
    const float r3 = (a3 * b0 + a4 * b3) + a5 * b6;
    const float r6 = (a6 * b0 + a7 * b3) + a8 * b6;
    const float b1 = LF(b + 4), b4 = LF(b + 0x10), b7 = LF(b + 0x1c);
    const float r1 = (a0 * b1 + a1 * b4) + a2 * b7;
    const float r4 = (a3 * b1 + a4 * b4) + a5 * b7;
    const float r7 = (a6 * b1 + a7 * b4) + a8 * b7;
    const float b2 = LF(b + 8), b5 = LF(b + 0x14), b8 = LF(b + 0x20);
    const float r2 = (a0 * b2 + a1 * b5) + a2 * b8;
    const float r5 = (a3 * b2 + a4 * b5) + a5 * b8;
    const float bt1 = LF(b + 0x28);
    const float x6 = a7 * bt1;
    const float a1b = LF(a + 4);                       // read again (0x006134ef)
    const float x3 = a1b * bt1;
    const float r8 = (a6 * b2 + a7 * b5) + a8 * b8;
    SF(out, r0); SF(out + 4, r1); SF(out + 8, r2); SF(out + 0xc, r3);
    const float bt2 = LF(b + 0x2c);
    SF(out + 0x10, r4); SF(out + 0x14, r5); SF(out + 0x18, r6); SF(out + 0x1c, r7);
    const float bt0 = LF(b + 0x24);
    SF(out + 0x20, r8);
    float t0 = a0 * bt0;
    const float x7 = a5 * bt2, x5 = a8 * bt2;
    t0 = t0 + x3;
    t0 = t0 + LF(a + 8) * bt2;                         // a's fields from here on are read after the result's stores
    const float y3 = LF(a + 0x10) * bt1;
    t0 = t0 * LF(a + 0x30);
    t0 = t0 + LF(a + 0x24);
    float t1 = LF(a + 0xc) * bt0;
    t1 = t1 + y3;
    float t2 = LF(a + 0x18) * bt0;
    t2 = t2 + x6;
    t1 = t1 + x7;
    t2 = t2 + x5;
    t1 = t1 * As;
    t2 = t2 * As;
    t1 = t1 + LF(a + 0x28);
    t2 = t2 + LF(a + 0x2c);
    SF(out + 0x24, t0); SF(out + 0x28, t1); SF(out + 0x2c, t2);
}
// NiBound::Merge(const NiBound* o) (thiscall: t = ecx; ret 4): sphere (x, y, z, r). Mirrors 0x00cb5090: comparisons with
// the same unordered (NaN) outcomes as comiss/jb/jbe, the distance as (float)sqrt((double)d2) (cvtps2pd, sqrtsd,
// cvtsd2ss), the constants read from the game (0x00f3c610, 0x01201e40, 0x00f3ed74).
void bound_merge(uint32_t t, uint32_t o)
{
    const float dx = LF(t) - LF(o);
    const float oy = LF(o + 4);
    const float dy = LF(t + 4) - oy;
    const float dz = LF(t + 8) - LF(o + 8);
    const float d2 = (dy * dy + dx * dx) + dz * dz;
    const float tr = LF(t + 0xc), orr = LF(o + 0xc);
    const float dr = orr - tr, dr2 = dr * dr;
    if (dr >= LF(0x00f3c610u))
    {
        if (dr2 >= d2) { memmove((void*)(uintptr_t)t, (const void*)(uintptr_t)o, 16); return; }   // o encloses t
    }
    else if (!(d2 > dr2)) return;                         // t encloses o
    const float d = (float)sqrt((double)d2);
    float r0;
    if (d > LF(0x01201e40u))
    {
        const float k = (d - dr) / (d + d);
        const float x = k * dx + LF(o), y = k * dy + oy, z = k * dz + LF(o + 8);
        SF(t, x); SF(t + 4, y); SF(t + 8, z);
        r0 = LF(o + 0xc);
    }
    else r0 = orr;
    SF(t + 0xc, ((r0 + d) + tr) * LF(0x00f3ed74u));
}
}  // namespace fastmath
void f_00cb5090_orig(FnvCpu& s);
void f_00cb5090(FnvCpu& s)
{
    if (!fastmath::on) return f_00cb5090_orig(s);
    const uint32_t t = s.ecx, o = M32(s.esp + 4);
    if (fastmath::due())
    {
        uint8_t save[16], want[16], got[16];
        memcpy(save, (void*)(uintptr_t)t, 16);
        const uint32_t esp0 = s.esp, eax0 = s.eax;
        f_00cb5090_orig(s);
        s.esp = esp0; s.eax = eax0;
        memcpy(want, (void*)(uintptr_t)t, 16);
        memcpy((void*)(uintptr_t)t, save, 16);
        fastmath::bound_merge(t, o);
        memcpy(got, (void*)(uintptr_t)t, 16);
        fastmath::report("NiBound::Merge 0x00cb5090", want, got, 16);
        memcpy((void*)(uintptr_t)t, want, 16);
    }
    else fastmath::bound_merge(t, o);
    s.esp += 8;                                           // ret 4
}
void f_00613320_orig(FnvCpu& s);
void f_00613320(FnvCpu& s)
{
    if (!fastmath::on) return f_00613320_orig(s);
    const uint32_t a = s.ecx, out = M32(s.esp + 4), b = M32(s.esp + 8);
    if (fastmath::due())
    {
        uint8_t save[0x34], want[0x34], got[0x34];
        memcpy(save, (void*)(uintptr_t)out, 0x34);
        const uint32_t esp0 = s.esp;
        f_00613320_orig(s);
        s.esp = esp0;
        memcpy(want, (void*)(uintptr_t)out, 0x34);
        memcpy((void*)(uintptr_t)out, save, 0x34);
        fastmath::transform_mul(a, out, b);
        memcpy(got, (void*)(uintptr_t)out, 0x34);
        fastmath::report("NiTransform::operator* 0x00613320", want, got, 0x34);
        memcpy((void*)(uintptr_t)out, want, 0x34);
    }
    else fastmath::transform_mul(a, out, b);
    s.eax = out;
    s.esp += 12;                                          // ret 8
}

// ---- cell animation throttle (New Vegas: fnv_hooks.cpp namespace animthr, FNV_ANIM_THROTTLE=<Hz>, default 10) -------
// BSFadeNode::UpdateSelectedDownwardPass (0x00b74dd0, thiscall (NiUpdateData*, flags), ret 8; the update data starts
// with the absolute time) updates a cell's animated objects each frame. Inside the cell pass (the caller, see
// kCellPassRet), a node wholly off-screen or farther than FNV_ANIM_FAR (4000) is updated only once 1/Hz s have passed
// since its own last update; controllers run on absolute time, so the next update lands on the right pose. Never
// throttled: a subtree with collision whose Havok body is not FIXED (doors, traps, loose clutter) or cannot be read.
// Fallout 3 has Havok 5.5 (New Vegas 7.1): the motion object's place in hkpEntity is kMotionOff (FNV_ANIM_PROBE=1 found
// it), its type byte +8 (7 fixed, 6 keyframed, 1..5 and 8 dynamic). NiNode test: vtable slot 3 is the "return this" stub 0x00588dc0.
// FNV_ANIM_PROBE=1 logs the callers of the pass and where motion vtables sit in the Havok bodies.
#include <map>
#include <mutex>
namespace animthr
{
constexpr uint32_t kMotionOff = 0xd0;   // FNV_ANIM_PROBE: hkpFixedRigidMotion / hkpBoxMotion vtables at +0xd0
constexpr uint8_t kFixed = 7;          // Havok 5.5 enum (New Vegas's 7.1: 5); type 4 is box inertia (dynamic)
const uint32_t kCellPassRet[] = {0x00750266u};   // the cell's managed-node loop (the only caller outdoors; the Atrium adds 0x00c8fa88, a plain NiNode child update)
float interval()
{
    static const float v = [] { float hz = getenv("FNV_ANIM_THROTTLE") ? (float)atof(getenv("FNV_ANIM_THROTTLE")) : 10.f;
                                return hz > 0.f ? 1.f / hz : 0.f; }();
    return v;
}
float far_units() { static const float v = getenv("FNV_ANIM_FAR") ? (float)atof(getenv("FNV_ANIM_FAR")) : 4000.f; return v; }
const bool probe = getenv("FNV_ANIM_PROBE") && atoi(getenv("FNV_ANIM_PROBE"));
const bool log = getenv("FNV_ANIM_LOG") && atoi(getenv("FNV_ANIM_LOG"));
struct Slot { std::atomic<uint32_t> node; std::atomic<float> t; std::atomic<int8_t> coll; };
Slot table[1 << 14];
Slot* slot_of(uint32_t node)
{
    uint32_t h = (node * 2654435761u) >> 18;
    for (int i = 0; i < 16; ++i)
    {
        Slot& e = table[(h + i) & ((1 << 14) - 1)];
        uint32_t k = e.node.load(std::memory_order_relaxed);
        if (k == node) return &e;
        if (!k) { uint32_t z = 0; if (e.node.compare_exchange_strong(z, node)) { e.t.store(-1e9f); e.coll.store(-1); return &e; }
                  if (z == node) return &e; }
    }
    return nullptr;   // full: never throttle
}
bool is_node(uint32_t o) { uint32_t vt = M32(o); return vt && M32(vt + 0xcu) == 0x00588dc0u; }
int motion_type(uint32_t obj)   // -1 no collision, 0..8 Havok motion type, 99 unreadable
{
    const uint32_t c = M32(obj + 0x1cu);
    if (!c) return -1;
    const uint32_t w = M32(c + 0x10u), hk = w ? M32(w + 0x8u) : 0;
    if (!hk) return 99;
    return M8(hk + kMotionOff + 8u);
}
bool subtree_collision(uint32_t node, int depth = 0)   // true = collision that is not FIXED: never throttle
{
    if (!node || depth > 12) return depth > 12;
    const int mt = motion_type(node);
    if (mt >= 0 && mt != kFixed) return true;
    if (!is_node(node)) return false;
    const uint32_t arr = M32(node + 0xa0u), n = M16(node + 0xa6u);
    if (!arr || n > 512) return false;
    for (uint32_t i = 0; i < n; ++i)
        if (subtree_collision(M32(arr + 4 * i), depth + 1)) return true;
    return false;
}
// the bounding sphere is wholly outside a side plane or behind the near plane of the camera's clip-space frustum
bool offscreen(uint32_t node, uint32_t cam)
{
    uint32_t b = M32(node + 0x20u);
    if (!b || !cam) return false;
    float r = occ::F(b + 0xcu);
    if (!(r > 0.f)) return false;
    float p[3] = {occ::F(b), occ::F(b + 4), occ::F(b + 8)};
    float X[4], Y[4], W[4];
    for (int i = 0; i < 4; ++i) { X[i] = occ::F(cam + 0x9cu + 4 * i); Y[i] = occ::F(cam + 0xacu + 4 * i); W[i] = occ::F(cam + 0xccu + 4 * i); }
    auto plane = [&](float sx, const float* A) {
        float a = W[0] + sx * A[0], bb = W[1] + sx * A[1], cc = W[2] + sx * A[2], d = W[3] + sx * A[3];
        return a * p[0] + bb * p[1] + cc * p[2] + d < -r * sqrtf(a * a + bb * bb + cc * cc);
    };
    float depth = W[0] * p[0] + W[1] * p[1] + W[2] * p[2] + W[3];
    if (depth < -r || plane(1.f, X) || plane(-1.f, X) || plane(1.f, Y) || plane(-1.f, Y)) return true;
    float dx = p[0] - occ::F(cam + 0x8cu), dy = p[1] - occ::F(cam + 0x90u), dz = p[2] - occ::F(cam + 0x94u);
    return sqrtf(dx * dx + dy * dy + dz * dz) - r > far_units();
}
std::atomic<uint32_t> calls, skipped;
// FNV_ANIM_PROBE: callers and motion-vtable offsets
std::mutex pmx; std::map<uint32_t, uint32_t> callers, offs; uint32_t plast = 0;
void probe_note(uint32_t node, uint32_t ret)
{
    static const uint32_t mvt[] = {0xfa7118, 0xfa7f64, 0xfa7fd4, 0xfa8060, 0xfa80c8, 0xfa8130, 0xfa8198, 0xfa8200, 0xfa8274, 0xfa82dc};
    std::lock_guard<std::mutex> lk(pmx);
    ++callers[ret];
    uint32_t c = M32(node + 0x1cu), w = c ? M32(c + 0x10u) : 0, hk = w ? M32(w + 0x8u) : 0;
    if (hk)
        for (uint32_t o = 0; o < 0x200; o += 4)
            for (uint32_t j = 0; j < 10; ++j) if (M32(hk + o) == mvt[j]) { ++offs[o | (M8(hk + o + 8) << 16) | (j << 24)]; }
    if (g_present_count - plast >= 300)
    {
        plast = g_present_count;
        char m[1024]; int k = snprintf(m, sizeof m, "[anim] probe frame %u callers:", g_present_count);
        for (auto& e : callers) if (k < 900) k += snprintf(m + k, sizeof m - k, " %08x x%u", e.first, e.second);
        k += snprintf(m + k, sizeof m - k, "; motion at (offset|type<<16):");
        for (auto& e : offs) if (k < 1000) k += snprintf(m + k, sizeof m - k, " %x x%u", e.first, e.second);
        snprintf(m + k, sizeof m - k, "\n");
        fnv_host_log(m);
        callers.clear(); offs.clear();
    }
}
}  // namespace animthr

void f_00b74dd0_orig(FnvCpu& s);
void f_00b74dd0(FnvCpu& s)   // BSFadeNode::UpdateSelectedDownwardPass (thiscall, ret 8): cell animation throttle
{
    const uint32_t node = s.ecx, ud = M32(s.esp + 4), ret = M32(s.esp);
    if (animthr::probe && node) animthr::probe_note(node, ret);
    const float iv = animthr::interval();
    bool cellpass = false;
    for (uint32_t r : animthr::kCellPassRet) cellpass |= r && r == ret;
    if (iv > 0.f && cellpass && node && ud)
        if (animthr::Slot* sl = animthr::slot_of(node))
        {
            animthr::calls.fetch_add(1, std::memory_order_relaxed);
            int8_t c = sl->coll.load(std::memory_order_relaxed);
            if (c < 0)
            {
                c = animthr::subtree_collision(node) ? 1 : 0;
                sl->coll.store(c, std::memory_order_relaxed);
                if (animthr::log && c)
                {
                    static std::atomic<int> n;
                    uint32_t nm = M32(node + 8);
                    char m[200];
                    if (n.fetch_add(1) < 60) { snprintf(m, sizeof m, "[anim] kept (moving collision) %08x '%s'\n", node, nm ? (const char*)(uintptr_t)nm : ""); fnv_host_log(m); }
                }
            }
            if (animthr::log)
            {
                static std::atomic<uint32_t> lastf;
                uint32_t f = g_present_count, lf = lastf.load();
                if (f - lf >= 300 && lastf.compare_exchange_strong(lf, f))
                {
                    char m[160];
                    snprintf(m, sizeof m, "[anim] frame %u: %u cell-pass updates, %u throttled\n", f, animthr::calls.exchange(0), animthr::skipped.exchange(0));
                    fnv_host_log(m);
                }
            }
            const float now = occ::F(ud), last = sl->t.load(std::memory_order_relaxed);
            if (!c && now > 1.f && now >= last && now - last < iv)
            {
                const uint32_t sg = M32(parcul::kSceneGraph), cam = sg ? M32(sg + 0xac) : 0;
                if (animthr::offscreen(node, cam))
                {
                    animthr::skipped.fetch_add(1, std::memory_order_relaxed);
                    if (animthr::log)
                    {
                        static std::mutex mx; static std::map<uint32_t, int> seen;
                        std::lock_guard<std::mutex> lk(mx);
                        if (seen.size() < 80 && seen.emplace(node, 1).second)
                        {
                            uint32_t nm = M32(node + 8);
                            char m[200];
                            snprintf(m, sizeof m, "[anim] throttled %08x '%s'\n", node, nm ? (const char*)(uintptr_t)nm : "");
                            fnv_host_log(m);
                        }
                    }
                    s.esp += 12;   // ret 8
                    return;
                }
            }
            sl->t.store(now, std::memory_order_relaxed);
        }
    f_00b74dd0_orig(s);
}

// ---- Settings > Display options added by the port (New Vegas: fnv_hooks.cpp f_007cc6e0) ----------------------------
// StartMenu::CreateMenuElements (0x009677f0, cdecl) builds every Settings entry: MemoryManager::Allocate (0x009d9e20,
// thiscall on 0x011165dc) of 0x30 bytes, the variadic option constructor 0x00964e40 (cdecl: this, label, callback,
// page mask (8 gameplay, 0x10 display, 0x20 audio, 0x40 controls), type (0 = choice list), count, 0, value labels),
// appended to the option list 0x011154b0 (0x00598b70, thiscall, argument: pointer to the option pointer). The callback
// (cdecl, option) applies the chosen value (option +0x14) when StartMenu (*0x0123af3c) has flag 0x20 at +0x1a0, else
// loads the current value into +0x14 and sets +0x18 (as the game's own callbacks, e.g. 0x0096fa00). Values are saved
// in port.ini; an environment variable overrides each.
namespace settings {
bool in_menu_change()
{
    uint32_t sm = M32(0x0123af3cu);
    return sm && (M32(sm + 0x1a0) & 0x20);
}
// an n-value option: the callback gets the index to apply, or returns the current one
void choice_n(FnvCpu& s, int N, int cur, void (*apply)(int))
{
    uint32_t opt = M32(s.esp + 4);
    static const bool lg = getenv("FNV_SETTINGS_LOG") != nullptr;
    if (lg)
    {
        char b[128];
        snprintf(b, sizeof b, "[settings] callback option %08x %s, value %u, current %d\n", opt, in_menu_change() ? "apply" : "query", M32(opt + 0x14), cur);
        fnv_host_log(b);
    }
    if (in_menu_change())
    {
        uint32_t want = M32(opt + 0x14);
        if (want < (uint32_t)N && (int)want != cur) apply((int)want);
    }
    else
    {
        M32(opt + 0x14) = (uint32_t)cur;
        M32(opt + 0x18) = 1;
    }
    hret(s, 0, 0);
}
template <int N> void choice(FnvCpu& s, int cur, void (*apply)(int)) { choice_n(s, N, cur, apply); }
void note(const char* what, const char* value)
{
    char b[128];
    snprintf(b, sizeof b, "[settings] %s %s\n", what, value);
    fnv_host_log(b);
}
}  // namespace settings

// "FPS Cap" (port.ini fpscap=<fps>, 0 = none; default 60; the choices follow the display's refresh rate: pal_display.h;
// FNV_FPS_CAP=<n> overrides, 0 = uncapped; FNV_BENCH and headless runs are never capped) and "FPS Counter" Off/On
// (port.ini fpscounter, default on; FNV_FPS=0 / FNV_FPS_COUNTER=0 hide it).
namespace fpsopt {
std::atomic<int> g_cap{-1}, g_counter{-1};
PalChoices g_list;
int cap()
{
    int c = g_cap.load(std::memory_order_relaxed);
    if (c < 0)
    {
        const char* d = fnv_host_docs();
        if (!d || !*d) return 60;
        c = 60;
        if (const char* v = portini::get("fpscap")) if (*v >= '0' && *v <= '9') c = atoi(v);
        g_cap.store(c, std::memory_order_relaxed);
    }
    return c;
}
bool counter()
{
    int c = g_counter.load(std::memory_order_relaxed);
    if (c < 0)
    {
        const char* d = fnv_host_docs();
        if (!d || !*d) return true;
        const char* v = portini::get("fpscounter");
        c = !(v && !strcmp(v, "off"));
        g_counter.store(c, std::memory_order_relaxed);
    }
    return c;
}
void cap_callback(FnvCpu& s)
{
    const int cur = g_list.find_fps(cap());
    settings::choice_n(s, g_list.n, cur < 0 ? 0 : cur, [](int i) {
        g_cap.store(g_list.fps[i], std::memory_order_relaxed);
        char b[16]; snprintf(b, sizeof b, "%d", g_list.fps[i]);
        portini::set("fpscap", b); settings::note("fps cap", g_list.label[i]);
    });
}
void counter_callback(FnvCpu& s)
{
    settings::choice<2>(s, counter() ? 1 : 0, [](int i) {
        g_counter.store(i, std::memory_order_relaxed);
        portini::set("fpscounter", i ? "on" : "off"); settings::note("fps counter", i ? "on" : "off");
    });
}
void renderer_callback(FnvCpu& s)   // 0 = OpenGL ES, 1 = Vulkan (port.ini renderer, next start: pal_display.h)
{
    settings::choice<2>(s, pal_renderer_value(), [](int i) { if (i != pal_renderer_value()) pal_renderer_set(i); });
}
}  // namespace fpsopt
bool fnv_loading_screen() { return M32(0x0123a938u) != 0; }   // LoadingMenu singleton (pal_d3d9.cpp: cap sleep skip)
int fnv_fps_cap()
{
    static const int env = getenv("FNV_FPS_CAP") ? atoi(getenv("FNV_FPS_CAP")) : (getenv("FNV_BENCH") || getenv("FNV_HEADLESS")) ? 0 : -1;
    return env >= 0 ? env : fpsopt::cap();
}
bool fnv_fps_counter()
{
    static const bool env_off = [] {
        static const char* const vars[] = {"FNV_FPS", "FNV_FPS_COUNTER"};
        for (const char* v : vars)
            if (getenv(v) && !atoi(getenv(v))) return true;
        return false;
    }();
    return !env_off && fpsopt::counter();
}

// "Resolution" (port.ini resolution=WxH; the choices: pal_display.h, a 640x480 handheld's 640x480 / 480x360 / 400x300 /
// 320x240; unset: the interface size, New Vegas's is 3/4 of it). The game reads iSize W/H
// once at start-up, so a change applies at the next start. Answered through the INI layer (g_pal_ini_port_hook) ahead
// of FalloutPrefs.ini. Native interface (default; port.ini ui=scaled or FNV_UI_NATIVE=0 off): the game runs at 640x480
// (menus, HUD, text native) and the option sets the world's resolution only (g_pal_world_w/h -> OP_RESIZE).
#include "pal.h"
#include "pal_d3d9.h"
bool pal_simple_water();   // pal_d3d9.cpp (Simple water: wateropt below)
namespace resopt {
std::atomic<int> g_read{0};
PalRes g_res;                                  // the saved choice ({0,0}: not set)
PalChoices g_list;
PalRes saved()
{
    if (!g_read.load(std::memory_order_acquire))
    {
        const char* d = fnv_host_docs();
        if (!d || !*d) return {0, 0};
        PalRes r = {0, 0};
        if (!pal_parse_res(portini::get("resolution"), r.w, r.h)) r = {0, 0};
        g_res = r;
        g_read.store(1, std::memory_order_release);
    }
    return g_res;
}
// unset: FNV_RES_DEFAULT (the Android app), else the world at the interface size (what Fallout 3 ran at before the option)
PalRes chosen()
{
    PalRes r = saved();
    if (r.w) return r;
    if (pal_parse_res(getenv("FNV_RES_DEFAULT"), r.w, r.h)) return r;
    return pal_ui_size();
}
void callback(FnvCpu& s)
{
    const int cur = g_list.find_res(chosen());
    settings::choice_n(s, g_list.n, cur < 0 ? 0 : cur, [](int i) {
        g_res = g_list.res[i];
        portini::set("resolution", g_list.label[i]); settings::note("resolution (applies at the next start)", g_list.label[i]);
    });
}
const char* ini_value(const char* app, const char* key)
{
    if (!strcasecmp(app, "Water") && !strcasecmp(key, "bUseWaterShader") && pal_simple_water()) return "0";   // Simple water
    if (strcasecmp(app, "Display")) return nullptr;
    bool w = !strcasecmp(key, "iSize W"), h = !strcasecmp(key, "iSize H");
    if (!w && !h) return nullptr;
    const PalRes r = saved();
    static const bool native = [] {
        if (const char* e = getenv("FNV_UI_NATIVE")) return atoi(e) != 0;
        const char* v = portini::get("ui");
        return !(v && !strcmp(v, "scaled"));
    }();
    static char bw[8], bh[8];
    if (native && !getenv("FNV_HEADLESS"))
    {
        int ww, wh;
        const PalRes is = pal_res_apply(chosen(), true, ww, wh);
        g_pal_world_w = (uint32_t)ww;
        g_pal_world_h = (uint32_t)wh;
        snprintf(bw, sizeof bw, "%d", is.w);
        snprintf(bh, sizeof bh, "%d", is.h);
        return w ? bw : bh;
    }
    if (!r.w) return nullptr;
    snprintf(bw, sizeof bw, "%d", r.w);
    snprintf(bh, sizeof bh, "%d", r.h);
    return w ? bw : bh;
}
const bool hooked = [] { g_pal_ini_port_hook = ini_value; return true; }();
}  // namespace resopt

// "Anti-aliasing" Off / FXAA (port.ini aa=off|fxaa, default fxaa; FNV_FXAA=0/1 overrides): FXAA on the world before the
// native upscale, read by the renderer every frame. Not while the Pip-Boy is up (Inventory 1002, Stats 1003, Map 1023:
// menu visibility bytes 0x01319c5f + id): its screen text is part of the world image.
namespace aaopt {
std::atomic<int> g_aa{-1};
bool on()
{
    static const int env = getenv("FNV_FXAA") ? (atoi(getenv("FNV_FXAA")) != 0) : -1;
    if (env >= 0) return env;
    int c = g_aa.load(std::memory_order_relaxed);
    if (c < 0)
    {
        const char* d = fnv_host_docs();
        if (!d || !*d) return true;
        const char* v = portini::get("aa");
        c = !(v && !strcmp(v, "off"));
        g_aa.store(c, std::memory_order_relaxed);
    }
    return c;
}
void callback(FnvCpu& s)
{
    settings::choice<2>(s, on() ? 1 : 0, [](int i) {
        g_aa.store(i, std::memory_order_relaxed);
        portini::set("aa", i ? "fxaa" : "off"); settings::note("anti-aliasing", i ? "FXAA" : "off");
    });
}
}  // namespace aaopt
bool fnv_fxaa()
{
    if (!aaopt::on()) return false;
    return !(M8(0x01319c5fu + 1002) || M8(0x01319c5fu + 1003) || M8(0x01319c5fu + 1023));
}

namespace lightopt {
void callback(FnvCpu& s)
{
    settings::choice<2>(s, lightcap::fast() ? 1 : 0, [](int i) {
        lightcap::g_fast = i;
        portini::set("lighting", i ? "fast" : "full"); settings::note("interior lighting", i ? "fast" : "full");
    });
}
}  // namespace lightopt
namespace drawopt {
void callback(FnvCpu& s)
{
    settings::choice<5>(s, drawdist::level(), [](int i) {
        drawdist::g_level = i;
        portini::set("drawdist", drawdist::kNames[i]); settings::note("draw distance", drawdist::kNames[i]);
    });
}
}  // namespace drawopt

// "Water" Full / Simple / Fastest (port.ini water=full|simple|fastest, default simple; user, 2027-01-01: "make it a
// Simple water setting and enable it by default", then "enable SSR by default with Simple water ... add a fastest preset
// that turns it off"; FNV_SIMPLE_WATER=0/1 and FNV_WATER_SSR=0/1 override; applies at the next start).
// Simple: the engine's water shader switch off (bUseWaterShader=0 through the INI layer: no reflection pass), the water
// surface shaders rewritten to a smooth dark water that lets the riverbed show faintly (gfx_d3dbc.cpp d3dbc_water_look)
// and the quarter-res screen-space reflection (gfx_vk.cpp FNV_WATER_SSR; Vulkan only). Fastest: the same without the
// reflection. Clone, the user's water save by the Anchorage walkway: full 17.3 fps, simple ~28, fastest ~28.5.
namespace wateropt {
int g_level = -1;   // 0 full, 1 simple, 2 fastest
int level()
{
    if (g_level < 0)
    {
        const char* d = fnv_host_docs();
        if (!d || !*d) return 1;   // not yet known: simple (the default); cached once the docs are set
        const char* v = portini::get("water");
        g_level = v && !strcmp(v, "full") ? 0 : v && !strcmp(v, "fastest") ? 2 : 1;
    }
    return g_level;
}
bool on()
{
    if (const char* e = getenv("FNV_SIMPLE_WATER")) return atoi(e) != 0;
    return level() != 0;
}
bool ssr()
{
    if (const char* e = getenv("FNV_WATER_SSR")) return atoi(e) != 0;
    return level() == 1;
}
int g_menu = -1;   // the choice made in the menu this session (applies at the next start)
void callback(FnvCpu& s)
{
    settings::choice<3>(s, g_menu >= 0 ? g_menu : level(), [](int i) {
        static const char* const names[3] = {"full", "simple", "fastest"};
        g_menu = i;
        portini::set("water", names[i]); settings::note("water (applies at the next start)", names[i]);
    });
}
}  // namespace wateropt
extern bool (*g_pal_simple_water_fn)();   // pal_d3d9.cpp
extern bool (*g_pal_water_ssr_fn)();
static const bool g_simple_water_hooked = [] { g_pal_simple_water_fn = wateropt::on; g_pal_water_ssr_fn = wateropt::ssr; return true; }();

void imgspace_callback(FnvCpu& s);   // below
// appends a Display option with 2-5 values
static void add_display_option_n(FnvCpu& s, const char* label, uint32_t callback, const char* const* v, int nv)
{
    const uint32_t esp0 = s.esp, ecx0 = s.ecx, eax0 = s.eax;
    auto alloc = [&](uint32_t n) -> uint32_t { s.ecx = 0x011165dcu; return fnv_guest_call(s, 0x009d9e20u, &n, 1); };
    auto guest_str = [&](const char* t) -> uint32_t {
        if (!t) return 0;
        uint32_t len = (uint32_t)strlen(t) + 1, m = alloc(len);
        if (m) memcpy((char*)(uintptr_t)m, t, len);
        return m;
    };
    if (nv > 16) nv = 16;
    uint32_t opt = alloc(0x30), slot = alloc(8), lab = guest_str(label), l[16] = {};
    bool ok = opt && slot && lab && nv >= 2;
    for (int i = 0; i < nv; ++i) ok &= (l[i] = guest_str(v[i])) != 0;
    if (ok)
    {
        uint32_t args[23] = {opt, lab, callback, 0x10, 0, (uint32_t)nv, 0};
        for (int i = 0; i < nv; ++i) args[7 + i] = l[i];
        M32(slot) = fnv_guest_call(s, 0x00964e40u, args, 7 + nv);
        s.ecx = 0x011154b0u;
        fnv_guest_call(s, 0x00598b70u, &slot, 1);
        settings::note("added Display >", label);
    }
    s.esp = esp0; s.ecx = ecx0; s.eax = eax0;
}
static void add_display_option(FnvCpu& s, const char* label, uint32_t callback, const char* v0, const char* v1,
                               const char* v2 = nullptr, const char* v3 = nullptr, const char* v4 = nullptr)
{
    const char* v[5] = {v0, v1, v2, v3, v4};
    add_display_option_n(s, label, callback, v, v4 ? 5 : v3 ? 4 : v2 ? 3 : 2);
}
static void add_choice_option(FnvCpu& s, const char* label, uint32_t callback, const PalChoices& c)
{
    const char* v[PalChoices::kMax];
    for (int i = 0; i < c.n; ++i) v[i] = c.label[i];
    add_display_option_n(s, label, callback, v, c.n);
}
void f_009677f0_orig(FnvCpu& s);
void f_009677f0(FnvCpu& s)   // StartMenu::CreateMenuElements (cdecl): the port's Display options after the game's
{
    f_009677f0_orig(s);      // pops its own return address
    static const uint32_t cb_lt = fnv_host_register("FO3InteriorLightingOption", lightopt::callback),
                          cb_dd = fnv_host_register("FO3DrawDistanceOption", drawopt::callback),
                          cb_cap = fnv_host_register("FO3FpsCapOption", fpsopt::cap_callback),
                          cb_fc = fnv_host_register("FO3FpsCounterOption", fpsopt::counter_callback),
                          cb_res = fnv_host_register("FO3ResolutionOption", resopt::callback),
                          cb_aa = fnv_host_register("FO3AntiAliasingOption", aaopt::callback),
                          cb_is = fnv_host_register("FO3ImageSpaceOption", imgspace_callback),
                          cb_api = fnv_host_register("FO3RendererOption", fpsopt::renderer_callback),
                          cb_wt = fnv_host_register("FO3WaterOption", wateropt::callback);
    add_display_option(s, "Interior Lighting", cb_lt, "Full", "Fast");
    add_display_option(s, "Draw Distance", cb_dd, "Full", "Far", "Medium", "Near", "Very Near");
    fpsopt::g_list.build_fps(fpsopt::cap());
    resopt::g_list.build_res(resopt::chosen());
    add_choice_option(s, "FPS Cap", cb_cap, fpsopt::g_list);
    add_display_option(s, "FPS Counter", cb_fc, "Off", "On");
    add_choice_option(s, "Resolution", cb_res, resopt::g_list);
    add_display_option(s, "Anti-aliasing", cb_aa, "Off", "FXAA");
    add_display_option(s, "Water", cb_wt, "Full", "Simple", "Fastest");   // used at the next start
    if (pal_renderer_offered()) add_display_option(s, "Renderer", cb_api, "OpenGL ES", "Vulkan");   // used at the next start
}

// ---- Texture Size = the texture streaming budget (gfx_stream.h; New Vegas: fnv_hooks.cpp texpool) -------------------
// The engine's option (iTexMipMapSkip: setting 0x01104a24, copied to 0x013286f8 by the renderer's start-up 0x006ba597
// and read with the minimum mip count 0x013286fc by the DDS loader 0x00d5276a to drop top mips: Large 0, Medium 1,
// Small 2) now sizes the streaming budget instead: the loader keeps every level (minimum mip count held at 32),
// 0x013286f8 keeps the choice for the menu and is published as g_pal_tex_pool every frame. The option's callback
// (0x00970090) applies at once: the value is saved as before, the restart-required flag StartMenu+0x1a0 bit 0x400000
// is left as it was; the choice is noted in port.ini (texsize=large|medium|small). Without it the budget is Medium (the
// engine's own default, Large, would raise the 64 MB Fallout 3 had before). FNV_TEX_ENGINE_SKIP=1: the old behaviour.
extern std::atomic<uint32_t> g_pal_tex_pool;   // pal_d3d9.cpp
namespace texpool {
const bool engine_skip = [] { const char* e = getenv("FNV_TEX_ENGINE_SKIP"); return e && atoi(e) != 0; }();
}
void texpool_present()
{
    if (texpool::engine_skip) return;
    if (M32(0x013286fcu) != 32) M32(0x013286fcu) = 32;
    static bool chosen = false;
    if (!chosen)   // until the player picks a size (port.ini texsize), Medium: the 64 MB Fallout 3 had before the option
    {
        const char* d = fnv_host_docs();
        if (d && *d)
        {
            chosen = true;
            if (!portini::get("texsize")) { M32(0x013286f8u) = 1; M32(0x01104a24u) = 1; }
        }
    }
    uint32_t v = M32(0x013286f8u);
    g_pal_tex_pool.store(v > 2 ? 2 : v, std::memory_order_relaxed);
}
void f_00970090_orig(FnvCpu& s);
void f_00970090(FnvCpu& s)   // the Texture Size option's callback (cdecl(option))
{
    if (texpool::engine_skip) return f_00970090_orig(s);
    const uint32_t opt = M32(s.esp + 4), menu = M32(0x0123af3cu);
    const uint32_t keep = menu ? M32(menu + 0x1a0) & 0x400000u : 0;
    const bool applying = settings::in_menu_change();
    f_00970090_orig(s);
    if (menu) M32(menu + 0x1a0) = (M32(menu + 0x1a0) & ~0x400000u) | keep;
    if (applying && opt)
    {
        uint32_t v = M32(opt + 0x14);
        M32(0x013286f8u) = v;
        g_pal_tex_pool.store(v > 2 ? 2 : v, std::memory_order_relaxed);
        const char* nm = v == 0 ? "large" : v == 1 ? "medium" : "small";
        portini::set("texsize", nm);
        settings::note("texture size (streaming budget)", nm);
    }
}

// ---- Settings > Display > Image Space On / Menus (New Vegas: fnv_hooks.cpp imgspace; its third value, Off-but-menus,
// needs the end-of-frame effect list and is not ported). imagespace=on|menus in port.ini; FNV_IMAGESPACE=on|menus|off;
// the low preset's FNV_IMAGESPACE_DEFAULT=menus. Applied per frame by pal_start.cpp (the flag 0x0131a3b7).
namespace imgspace {
int g_mode = -1;
int parse(const char* v)
{
    if (!v) return 0;
    if (!strcmp(v, "on")) return kImageSpaceOn;
    if (!strcmp(v, "off")) return kImageSpaceOff;
    if (!strcmp(v, "menus")) return kImageSpaceMenus;
    return 0;
}
int mode()
{
    if (g_mode < 0)
    {
        const char* d = fnv_host_docs();
        if (!d || !*d) return 0;
        int m = parse(getenv("FNV_IMAGESPACE"));
        if (!m) m = parse(portini::get("imagespace"));
        if (!m) m = parse(getenv("FNV_IMAGESPACE_DEFAULT"));
        g_mode = m;
    }
    return g_mode;
}
void callback(FnvCpu& s)   // 0 On, 1 Menus
{
    const int m = mode();
    settings::choice<2>(s, m == kImageSpaceMenus ? 1 : 0, [](int i) {
        g_mode = i ? kImageSpaceMenus : kImageSpaceOn;
        portini::set("imagespace", i ? "menus" : "on"); settings::note("image space", i ? "in menus only" : "on");
    });
}
}  // namespace imgspace
// H700 screenshots 2026-12-22: FNV_IMAGESPACE=on and menus look the same in the world at the same frame rate -- this
// flag does not switch Fallout 3's world post-processing. The menu entry is not added; FNV_IMAGESPACE still selects it.
int fnv_imagespace_mode() { return getenv("FNV_IMAGESPACE") ? imgspace::mode() : 0; }
void imgspace_callback(FnvCpu& s) { imgspace::callback(s); }

// ---- texture streaming: how large the textures of a pass can appear (gfx_stream.h, OP_TEX_NEED; New Vegas: texneed) --
// BSBatchRenderer::RenderPassImmediately (0x00bcf3b0, cdecl: pass entry, pass type, ...; entry +0 -> NiGeometry, +4
// u16 pass type) draws one geometry for one pass. The geometry's world bound (+0x20) and the main camera's
// world-to-clip rows (*(*0x0123c70c + 0xac) + 0x9c, w = view depth) and near plane (+0xdc + 16) give the sphere's
// projected radius, the largest its textures can show.
void pal_d3d9_tex_need(float rx, float ry);   // pal_d3d9.cpp
namespace texneed {
uint32_t frame = ~0u;
float m[16], nearz;
bool cam_ok = false;
void pass(uint32_t entry)
{
    if (frame != g_present_count)
    {
        frame = g_present_count;
        const uint32_t sg = M32(parcul::kSceneGraph), mc = sg ? M32(sg + 0xac) : 0;
        cam_ok = mc != 0;
        if (cam_ok) { for (int i = 0; i < 16; ++i) m[i] = occ::F(mc + 0x9c + 4 * i); nearz = occ::F(mc + 0xdc + 16); }
    }
    const uint32_t geom = entry ? M32(entry) : 0, b = geom ? M32(geom + 0x20) : 0;
    if (!cam_ok || !b) { pal_d3d9_tex_need(-1.f, -1.f); return; }
    const float cx = occ::F(b), cy = occ::F(b + 4), cz = occ::F(b + 8), r = occ::F(b + 12);
    const float w = m[12] * cx + m[13] * cy + m[14] * cz + m[15];
    if (!(r > 0.f) || !(r < 1e6f) || !(w - r > nearz)) { pal_d3d9_tex_need(-1.f, -1.f); return; }
    const float sx = sqrtf(m[0] * m[0] + m[1] * m[1] + m[2] * m[2]), sy = sqrtf(m[4] * m[4] + m[5] * m[5] + m[6] * m[6]);
    pal_d3d9_tex_need(r * sx / (w - r), r * sy / (w - r));
}
}  // namespace texneed
void f_00bcf3b0_orig(FnvCpu& s);
void f_00bcf3b0(FnvCpu& s)
{
    texneed::pass(M32(s.esp + 4));
    f_00bcf3b0_orig(s);
    pal_d3d9_tex_need(-1.f, -1.f);
}

// ---- direct vertex-buffer writes (New Vegas: fnv_hooks.cpp f_00e8bff0) ----------------------------------------------
// NiDX9VertexBufferManager::LockVB(source, offset, length, flags) (0x00d6b9a0, thiscall, ret 0x10): Gamebryo locks the
// D3D buffer, copies it into a private staging buffer (+0x40) unless the lock is DISCARD/NOOVERWRITE, hands that out,
// and the release copies [+0x40] back to the lock pointer [+0x48] for [+0x4c] bytes and unlocks. Here the lock
// pointer is the buffer's ordinary shadow copy, so the game writes into it directly: lock pointer out, copy length 0
// (every release path then copies nothing and unlocks as before). FNV_VB_STAGING=1 restores the original.
void f_00d6b9a0_orig(FnvCpu& s);
void f_00d6b9a0(FnvCpu& s)
{
    static const bool staging = getenv("FNV_VB_STAGING") && atoi(getenv("FNV_VB_STAGING"));
    if (staging) return f_00d6b9a0_orig(s);
    const uint32_t self = s.ecx, src = M32(s.esp + 4), off = M32(s.esp + 8), len = M32(s.esp + 12),
                   flags = M32(s.esp + 16), esp0 = s.esp;
    s.esp -= 16;                                      // guest local for the lock pointer
    const uint32_t outp = s.esp;
    M32(outp) = 0;
    const uint32_t la[5] = {src, off, len, outp, flags};
    const uint32_t hr = fnv_guest_call(s, M32(M32(src) + 0x2c), la, 5);   // IDirect3DVertexBuffer9::Lock
    const uint32_t out = M32(outp);
    s.esp = esp0;
    if ((int32_t)hr < 0) return hret(s, 0, 4);
    const uint32_t cs = self + 0x80;
    fnv_guest_call(s, M32(0x00f2420cu), &cs, 1);      // EnterCriticalSection (the release leaves it)
    M32(self + 0x48) = out;
    M32(self + 0x4c) = 0;
    hret(s, out, 4);
}

// ---- BSParallelTaskManager with several workers (New Vegas: FNV_PTM_WORKERS through tools/recomp.py RUNTIME_IMM) -----
// The PC build has one worker compiled in, and Fallout 3's optimiser unrolled the loops, so there is no count to patch.
// Manager (thiscall, created once by 0x006dc38f): +0 array of worker pointers (1 entry), +4 function, +8 argument, +0xc
// busy. Constructor 0x00b38520: worker = Allocate(0x50), BSThread ctor 0x009db180, start semaphore {count +0x30, handle
// +0x34}, done semaphore {+0x3c, +0x40} (CreateSemaphoreA import 0x00f2405c (0, 0, 1, 0)), quit flag +0x48, vtable
// 0x01004af4 (its work slot 0x00b38510 runs manager->fn(manager->arg)), manager +0x4c; then the name "Parallel Task
// Thread %i" (sprintf 0x0057c020), thread creation 0x009db2e0(0x8000 stack, name), priority 0x009db350(15).
// The parallel-for RunTask 0x00b38780 (thiscall(desc), ret 4; desc {fn, ctx, count, next index}; 5 callers: animation,
// Havok, cell updates) sets fn = 0x00b38870, which takes items with lock xadd, so more workers are safe: the hook wakes
// workers 1..n-1, lets the original wake worker 0 and run its own share, then waits for 1..n-1. Other users wake only
// worker 0 (inlined; they keep one worker). fnv_ptm_workers (host: FNV_PTM_WORKERS, default 3); 1 = the original.
namespace ptm {
uint32_t mgr = 0, n = 1, workers[8];
std::atomic<uint64_t> runs{0};
}
void f_00b38520_orig(FnvCpu& s);
void f_00b38520(FnvCpu& s)
{
    const uint32_t self = s.ecx;
    f_00b38520_orig(s);
    const uint32_t want = fnv_ptm_workers < 1 ? 1 : fnv_ptm_workers > 8 ? 8 : fnv_ptm_workers;
    if (want < 2 || ptm::mgr) return;
    const uint32_t esp0 = s.esp, eax0 = s.eax, ecx0 = s.ecx, edx0 = s.edx;
    auto alloc = [&](uint32_t sz) { s.ecx = 0x011165dcu; return fnv_guest_call(s, 0x009d9e20u, &sz, 1); };
    const uint32_t w0 = M32(M32(self));
    uint32_t arr = alloc(4 * want);
    if (!arr || !w0) { s.esp = esp0; s.eax = eax0; s.ecx = ecx0; s.edx = edx0; return; }
    M32(arr) = w0;
    ptm::workers[0] = w0;
    uint32_t made = 1;
    static char name[64];
    for (uint32_t i = 1; i < want; ++i)
    {
        const uint32_t w = alloc(0x50);
        if (!w) break;
        s.ecx = w; fnv_guest_call(s, 0x009db180u, nullptr, 0);            // BSThread
        M32(w) = 0x00f892c8u; M32(w + 0x30) = 0; M32(w + 0x38) = 1;
        const uint32_t sa[4] = {0, 0, 1, 0};
        M32(w + 0x34) = fnv_guest_call(s, M32(0x00f2405cu), sa, 4);       // CreateSemaphoreA
        M32(w + 0x3c) = 0; M32(w + 0x44) = 1;
        M32(w + 0x40) = fnv_guest_call(s, M32(0x00f2405cu), sa, 4);
        M8(w + 0x48) = 0; M32(w) = 0x01004af4u; M32(w + 0x4c) = self;
        snprintf(name, sizeof name, "Parallel Task Thread %u", i);
        const uint32_t ca[2] = {0x8000, (uint32_t)(uintptr_t)name};
        s.ecx = w; fnv_guest_call(s, 0x009db2e0u, ca, 2);                // create the thread
        const uint32_t pr = 15;
        s.ecx = w; fnv_guest_call(s, 0x009db350u, &pr, 1);
        M32(arr + 4 * i) = w;
        ptm::workers[i] = w;
        ++made;
    }
    M32(self) = arr;   // the old 1-entry array stays allocated (a few bytes, once)
    ptm::mgr = self; ptm::n = made;
    s.esp = esp0; s.eax = eax0; s.ecx = ecx0; s.edx = edx0;
    char b[96];
    snprintf(b, sizeof b, "[ptm] parallel task manager: %u workers\n", made);
    fnv_host_log(b);
}
// Serialised as in New Vegas (fnv_hooks.cpp f_00c44c40: two callers at once overwrite each other's task record and take
// each other's completions -- New Vegas's crash on firing a gun): a caller that finds the manager busy runs all of its
// items itself through 0x00b38870 (the items come from the record's counter: same result, nothing waits).
void f_00b38780_orig(FnvCpu& s);
static void ptm_run(FnvCpu& s);
void f_00b38780(FnvCpu& s)
{
    static std::mutex busy;
    if (!busy.try_lock())
    {
        static std::atomic<uint32_t> inl;
        const uint32_t desc = M32(s.esp + 4), k = ++inl;
        if (getenv("FNV_PTM_LOG") && (k <= 10 || (k & (k - 1)) == 0))
        {
            char b[128];
            snprintf(b, sizeof b, "[ptm] manager busy: task %08x from %08x runs on its caller (%u so far)\n", desc, M32(s.esp), k);
            fnv_host_log(b);
        }
        const uint32_t esp0 = s.esp;
        fnv_guest_call(s, 0x00b38870u, &desc, 1);
        s.esp = esp0;
        hret(s, 0, 1);                                                     // thiscall, ret 4
        return;
    }
    ptm_run(s);
    busy.unlock();
}
static void ptm_run(FnvCpu& s)
{
    if (s.ecx != ptm::mgr || ptm::n < 2) return f_00b38780_orig(s);
    const uint32_t self = s.ecx, desc = M32(s.esp + 4), esp0 = s.esp;
    M32(self + 8) = desc; M8(self + 0xc) = 1; M32(self + 4) = 0x00b38870u;   // what the original sets before its wake
    for (uint32_t i = 1; i < ptm::n; ++i)
    {
        const uint32_t w = ptm::workers[i], ra[3] = {M32(w + 0x34), 1, 0};
        fnv_guest_call(s, M32(0x00f24078u), ra, 3);                        // ReleaseSemaphore
        __atomic_add_fetch((uint32_t*)(uintptr_t)(w + 0x30), 1, __ATOMIC_SEQ_CST);
    }
    s.esp = esp0;
    f_00b38780_orig(s);                                                    // worker 0 + the caller's share, waits for 0
    const uint32_t esp1 = s.esp, eax1 = s.eax;
    for (uint32_t i = 1; i < ptm::n; ++i)
    {
        const uint32_t w = ptm::workers[i], wa[2] = {M32(w + 0x40), 0xffffffffu};
        fnv_guest_call(s, M32(0x00f2407cu), wa, 2);                        // WaitForSingleObject
        __atomic_sub_fetch((uint32_t*)(uintptr_t)(w + 0x3c), 1, __ATOMIC_SEQ_CST);
    }
    s.esp = esp1; s.eax = eax1;
    ptm::runs.fetch_add(1, std::memory_order_relaxed);
    static const bool lg = getenv("FNV_PTM_LOG") != nullptr;
    static uint32_t lastf;
    if (lg && g_present_count - lastf >= 300)
    {
        lastf = g_present_count;
        char b[96];
        snprintf(b, sizeof b, "[ptm] frame %u: %llu parallel-for runs so far\n", g_present_count, (unsigned long long)ptm::runs.load());
        fnv_host_log(b);
    }
}

// ---- the interface starts (New Vegas: fnv_hooks.cpp f_007134d0) ------------------------------------------------------
// InterfaceManager::DrawInterface_Screen (0x009026c0; same shape as New Vegas's 0x007134d0: the culling helper
// 0x00b22f20 first, then the interface-active and menu checks). OP_UI_BEGIN: a renderer drawing the world at a lower
// resolution (or through FXAA) finishes the world here (FXAA, upscale) and draws the interface into the real back
// buffer. Without it the world's stand-in also took the HUD, so FXAA and the upscale blurred the interface (user
// report 2026-12-22, Resolution 480x360).
void pal_d3d9_ui_begin();   // pal_d3d9.cpp
void f_009026c0_orig(FnvCpu& s);
void f_009026c0(FnvCpu& s)
{
    pal_d3d9_ui_begin();
    f_009026c0_orig(s);
}
