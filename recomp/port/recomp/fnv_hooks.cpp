#include <array>
// Hand-written hooks around lifted functions (addresses in fnv_hooks.txt; tools/recomp.py renames each lifted body
// to f_XXXXXXXX_orig). A hook receives the guest state at the call, exactly as the original would, and normally
// adjusts something and calls the original.
#include "fnv_recomp.h"
#include "fnv_recomp_host.h"
#include "pal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <mutex>

#include <algorithm>
#include <map>
#include <set>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <time.h>
#include <string>

// ---- MT rendering (bMTRendering:Display) ------------------------------------------------------------------------
// Renderer_Init copies the setting to this byte. With it set, "Rendering Task Thread 2" culls into accumulators with
// batch-renderer index 1 (MTRenderingSystem_TaskThreadCallback stores the task's index in TLS); the Xbox build made
// every BSShaderAccumulator with two batch renderers, the PC build passes one, so index 1 is a null group.
// The setting object (bMTRendering:Display at 0x011c710c, value at +4) is read from the INI before the renderer
// makes its first accumulators; the copy at 0x011f94b4 comes later (Renderer_Init), too late for those.
static inline bool mt_rendering() { return M8(0x011f94b4u) != 0 || M8(0x011c710cu + 4) != 0; }

void f_00b660d0_orig(FnvCpu& s);
// BSShaderAccumulator::BSShaderAccumulator(aeBatchRendererCreationType, auiBatchRendererCount, auiPassesPerBatchRenderer)
// thiscall: [esp] return, [esp+4] creation type, [esp+8] count, [esp+12] passes
void f_00b660d0(FnvCpu& s)
{
    static const bool log = getenv("FNV_HOOK_LOG") != nullptr;
    uint32_t self = s.ecx, ret = M32(s.esp), count = M32(s.esp + 8);
    if (mt_rendering() && count == 1)
        M32(s.esp + 8) = 2;
    f_00b660d0_orig(s);
    if (log)
    {
        char b[160];
        snprintf(b, sizeof b, "[hook] BSShaderAccumulator %08x from %08x: count %u -> %u (MT %d), batch %08x %08x\n", self, ret,
                 count, M32(self + 0x18c), mt_rendering(), M32(self + 0x174), M32(self + 0x178));
        fnv_host_log(b);
    }
}

// ---- ModelLoader::ProcessQueuedTasks (0x00448cc0) -----------------------------------------------------------------
// Called every frame from IOManager::UpdateQueue on the main thread; walks every bucket of the queued-task LockFreeMap
// (m_pPrimaryTaskProcessor at +0xc, bucket count at +0x8) even when nothing is queued: ~4.8% of the main thread in the
// bench PC profile. FNV_HOOK_STATS=1 logs the bucket count and the time per call (to size a fix).
#include <chrono>
void f_00448cc0_orig(FnvCpu& s);
// The fix: the bucket heads are at [map+0xc] + 4*i, all null when nothing is queued (dumped on the bench PC: 5039 of
// 5039 zero), and a queued task makes its bucket's head non-null (a logically deleted node too, which only means the
// walk runs). So when every head is null the walk would find nothing: return "finished" (true) at once. A task queued
// during the check is taken next frame, as one queued behind the walk's iterator would be. FNV_QUEUE_WALK=1 restores
// the walk every frame.
static bool queue_empty(uint32_t self)
{
    uint32_t map = M32(self + 0xc);
    if (!map) return false;
    uint32_t n = M32(map + 8), arr = M32(map + 0xc);
    if (!arr || (arr & 3u) || n > 1u << 20) return false;
    const uint32_t* heads = (const uint32_t*)(uintptr_t)arr;    // guest memory is mapped 1:1 on 32-bit hosts
    for (uint32_t i = 0; i < n; ++i)
        if (__atomic_load_n(&heads[i], __ATOMIC_RELAXED)) return false;
    return true;
}
void f_00448cc0(FnvCpu& s)
{
    static const bool stats = getenv("FNV_HOOK_STATS") != nullptr;
    static const bool walk = getenv("FNV_QUEUE_WALK") != nullptr;
    if (!walk && queue_empty(s.ecx))
    {
        static uint64_t skipped;
        if (stats && ++skipped % 1000 == 0)
        {
            char b[96];
            snprintf(b, sizeof b, "[hook] ProcessQueuedTasks: %llu empty walks skipped\n", (unsigned long long)skipped);
            fnv_host_log(b);
        }
        s.eax = (s.eax & ~0xffu) | 1u;     // bool true: the queue is finished
        s.esp += 4;                        // thiscall, no arguments: plain ret
        return;
    }
    if (!stats) return f_00448cc0_orig(s);
    static uint64_t calls, ns, done;
    uint32_t self = s.ecx;
    auto t0 = std::chrono::steady_clock::now();
    f_00448cc0_orig(s);
    ns += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
    done += (s.eax & 0xff) != 0;
    if (++calls % 1000 == 0)
    {
        uint32_t map = M32(self + 0xc);
        char b[400];
        snprintf(b, sizeof b, "[hook] ProcessQueuedTasks: %llu calls, %.1f us/call, finished %llu, map %08x buckets %u\n",
                 (unsigned long long)calls, ns / 1000.0 / calls, (unsigned long long)done, map, map ? M32(map + 8) : 0);
        fnv_host_log(b);
        if (map && calls % 3000 == 0)     // the map's layout: fields, and what its two arrays hold
        {
            uint32_t n = M32(map + 8);
            snprintf(b, sizeof b, "[hook]   map fields: %08x %08x %08x %08x %08x %08x %08x %08x %08x\n", M32(map), M32(map + 4),
                     M32(map + 8), M32(map + 12), M32(map + 16), M32(map + 20), M32(map + 24), M32(map + 28), M32(map + 32));
            fnv_host_log(b);
            static const uint32_t kOffs[] = {4u, 12u};
            for (uint32_t off : kOffs)
            {
                uint32_t arr = M32(map + off), nz = 0, first = 0, v0 = 0, distinct = 0, last = 1;
                if (arr < 0x10000) continue;
                for (uint32_t i = 0; i < n && i < 100000; ++i)
                {
                    uint32_t v = M32(arr + 4 * i);
                    if (v) { ++nz; if (!first) { first = i + 1; v0 = v; } }
                    if (v != last) { ++distinct; last = v; }
                }
                snprintf(b, sizeof b, "[hook]   array +%u at %08x: %u of %u non-zero, first #%u = %08x (%08x %08x), runs %u\n", off,
                         arr, nz, n, first ? first - 1 : 0, v0, v0 > 0x10000 ? M32(v0) : 0, v0 > 0x10000 ? M32(v0 + 4) : 0,
                         distinct);
                fnv_host_log(b);
            }
        }
    }
}

// ---- FaceGen tint generation timing (FNV_FACE_STATS) ----------------------------------------------------------------
// ApplyCoordinateTexturingToMesh (0x0065b410, thiscall, ret 12) blends the EGT basis images into a full
// per-NPC texture on the CPU; PrepareHeadForShaders (0x00655fa0, __cdecl, ret 8) is its head-appearance caller;
// LoadEGTData (0x00652040, __cdecl, ret 4) loads/touches the basis data; GetCompressedImage (0x0064ceb0,
// thiscall, ret 16) compresses the blended result. All four are passthrough timing hooks: calls, total/max
// time, result, and a caller histogram, reported every 25 calls (FaceGen calls are rare). The first 40 calls
// of ApplyCoordinateTexturingToMesh also log individually.
namespace facestats {
struct Stats {
    uint64_t calls = 0, ns = 0, max_ns = 0, ok = 0;
    uint32_t caller[8] = {};
    uint64_t caller_n[8] = {};
};
inline void note(Stats& st, uint32_t retaddr, uint64_t took, uint32_t result)
{
    __atomic_add_fetch(&st.calls, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&st.ns, took, __ATOMIC_RELAXED);
    uint64_t m = __atomic_load_n(&st.max_ns, __ATOMIC_RELAXED);
    while (took > m && !__atomic_compare_exchange_n(&st.max_ns, &m, took, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    if (result) __atomic_add_fetch(&st.ok, 1, __ATOMIC_RELAXED);
    for (int i = 0; i < 8; ++i)
        if (__atomic_load_n(&st.caller[i], __ATOMIC_RELAXED) == retaddr) { __atomic_add_fetch(&st.caller_n[i], 1, __ATOMIC_RELAXED); break; }
    else if (!__atomic_load_n(&st.caller[i], __ATOMIC_RELAXED)) {
        uint32_t exp = 0;
        if (__atomic_compare_exchange_n(&st.caller[i], &exp, retaddr, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
    { __atomic_add_fetch(&st.caller_n[i], 1, __ATOMIC_RELAXED); break; }
}
} // note
inline void report(const char* name, Stats& st)
{
    uint64_t c = __atomic_load_n(&st.calls, __ATOMIC_RELAXED);
    char b[512];
    int n = snprintf(b, sizeof b, "[face] %s: %llu calls, %.1f us/call, max %.1f us, ok %llu\n", name,
                     (unsigned long long)c, c ? __atomic_load_n(&st.ns, __ATOMIC_RELAXED) / 1000.0 / c : 0.0,
                     __atomic_load_n(&st.max_ns, __ATOMIC_RELAXED) / 1000.0, (unsigned long long)__atomic_load_n(&st.ok, __ATOMIC_RELAXED));
    for (int i = 0; i < 8 && __atomic_load_n(&st.caller[i], __ATOMIC_RELAXED); ++i)
        n += snprintf(b + n, sizeof b - n, "  caller %08x x%llu\n", __atomic_load_n(&st.caller[i], __ATOMIC_RELAXED),
                      (unsigned long long)__atomic_load_n(&st.caller_n[i], __ATOMIC_RELAXED));
    fnv_host_log(b);
}
} // namespace facestats

void f_0065b410_orig(FnvCpu& s);
void f_0065b410(FnvCpu& s)
{
    static const bool stats = getenv("FNV_FACE_STATS") != nullptr;
    if (!stats) return f_0065b410_orig(s);
    static facestats::Stats st;
    uint32_t ret = M32(s.esp), model = s.ecx, force = M32(s.esp + 12);
    auto t0 = std::chrono::steady_clock::now();
    f_0065b410_orig(s);
    uint64_t took = (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
    facestats::note(st, ret, took, s.eax & 0xffu);
    if (__atomic_load_n(&st.calls, __ATOMIC_RELAXED) <= 40)
    {
        char b[160];
        snprintf(b, sizeof b, "[face] ApplyCoordinateTexturingToMesh model %08x force %u from %08x: %.1f us, ok %d\n",
                 model, force, ret, took / 1000.0, (s.eax & 0xff) != 0);
        fnv_host_log(b);
    }
    if (__atomic_load_n(&st.calls, __ATOMIC_RELAXED) % 25 == 0) facestats::report("ApplyCoordinateTexturingToMesh", st);
}

void f_00655fa0_orig(FnvCpu& s);
void f_00655fa0(FnvCpu& s)
{
    static const bool stats = getenv("FNV_FACE_STATS") != nullptr;
    if (!stats) return f_00655fa0_orig(s);
    static facestats::Stats st;
    uint32_t ret = M32(s.esp);
    auto t0 = std::chrono::steady_clock::now();
    f_00655fa0_orig(s);
    facestats::note(st, ret, (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count(), 1);
    if (__atomic_load_n(&st.calls, __ATOMIC_RELAXED) % 25 == 0) facestats::report("PrepareHeadForShaders", st);
}

void f_00652040_orig(FnvCpu& s);
void f_00652040(FnvCpu& s)
{
    static const bool stats = getenv("FNV_FACE_STATS") != nullptr;
    if (!stats) return f_00652040_orig(s);
    static facestats::Stats st;
    uint32_t ret = M32(s.esp);
    auto t0 = std::chrono::steady_clock::now();
    f_00652040_orig(s);
    uint64_t took = (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
    facestats::note(st, ret, took, s.eax & 0xffu);
    if (__atomic_load_n(&st.calls, __ATOMIC_RELAXED) <= 40)
    {
        char b[120];
        snprintf(b, sizeof b, "[face] LoadEGTData model %u from %08x: %.1f us, ok %d\n", M32(s.esp + 4), ret, took / 1000.0, (s.eax & 0xff) != 0);
        fnv_host_log(b);
    }
    if (__atomic_load_n(&st.calls, __ATOMIC_RELAXED) % 25 == 0) facestats::report("LoadEGTData", st);
}

void f_0064ceb0_orig(FnvCpu& s);
void f_0064ceb0(FnvCpu& s)
{
    static const bool stats = getenv("FNV_FACE_STATS") != nullptr;
    if (!stats) return f_0064ceb0_orig(s);
    static facestats::Stats st;
    uint32_t ret = M32(s.esp);
    auto t0 = std::chrono::steady_clock::now();
    f_0064ceb0_orig(s);
    uint64_t took = (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
    facestats::note(st, ret, took, s.eax != 0);
    if (__atomic_load_n(&st.calls, __ATOMIC_RELAXED) <= 40)
    {
        char b[120];
        snprintf(b, sizeof b, "[face] GetCompressedImage tex %08x from %08x: %.1f us, result %08x\n", s.ecx, ret, took / 1000.0, s.eax);
        fnv_host_log(b);
    }
    if (__atomic_load_n(&st.calls, __ATOMIC_RELAXED) % 25 == 0) facestats::report("GetCompressedImage", st);
}

// ---- Sun glare occlusion diagnostic (FNV_SUN_DIAG) ---------------------------------------------------------
// Sun::Sun_GetSunOcclusionPercent (0x006427c0, thiscall, float return on the x87 stack) reads the
// NiPick result stored at this+0x28 (+0x44 = occlusion percent). UpdateSun scales the sun-glare
// billboard by pow(1 - percent, k), so a percent of 0 while geometry blocks the sun means the pick
// missed and the glare renders through walls. Log every 30th call.
void f_006427c0_orig(FnvCpu& s);
void f_006427c0(FnvCpu& s)
{
    static const bool diag = getenv("FNV_SUN_DIAG") != nullptr;
    if (!diag) return f_006427c0_orig(s);
    uint32_t self = s.ecx;
    f_006427c0_orig(s);
    static uint32_t n = 0;
    if ((++n % 30) == 0)
    {
        float pct = (float)s.st[s.depth - 1];
        uint32_t pick = M32(self + 0x28);
        char b[160];
        snprintf(b, sizeof b, "[sun] occlusion percent %.4f (pick %08x, this %08x)\n", pct, pick, self);
        fnv_host_log(b);
    }
}

// ---- FORenderedMenu::SetScreenTexture (0x007fae70) ------------------------------------------------------------------
// thiscall (menu), [esp+4] the NiTexture (0: the default screen.dds). Diagnosis of the blank Pip-Boy screen: which
// callers run and with what (FNV_HOOK_LOG; the first 40 calls).
void f_007fae70_orig(FnvCpu& s);
void f_007fae70(FnvCpu& s)
{
    static const bool log = getenv("FNV_HOOK_LOG") != nullptr;
    static int n;
    if (log && n < 40)
    {
        ++n;
        char b[128];
        snprintf(b, sizeof b, "[hook] SetScreenTexture(menu %08x, texture %08x) from %08x\n", s.ecx, M32(s.esp + 4), M32(s.esp));
        fnv_host_log(b);
    }
    f_007fae70_orig(s);
}

// ---- BSParallelTaskManager::RunTask (0x00c44c40) ------------------------------------------------------------------
// thiscall (the manager at *0x01202df4), [esp+4] the work function (always RunWorkItems, 0x00c44d90), [esp+8] its
// argument (a task record on the caller's stack: function, context, item count, next-item counter); ret 8.
// RunTask stores the argument in the manager, wakes the workers, runs items itself and waits on the workers'
// completion semaphores. Three threads call it: the main thread (ParallelUpdateAnimationScenegraph, temp effects),
// the AI linear-task threads (ParallelActorAnimationMovementUpdates) and the task-queue thread (TaskUnpackFunc, e.g.
// after the models of a fired shot load). Two at once overwrite each other's argument and take each other's
// completions: one returns early, a worker keeps reading its dead task record and calls a null function (the
// crash on firing a gun: dispatch to 00000000 from 0x00c44de2). Serialised here; a caller that finds the manager busy
// runs all of its items on its own thread (the items are taken from the record's counter, so the result is the same,
// and nothing waits, so no deadlock).
#include <atomic>
#include <mutex>
namespace parworkers { bool run_splitter(FnvCpu& s, uint32_t fn, uint32_t arg); }
namespace havoklock { extern std::recursive_mutex mu; extern const bool on; }
void f_00c44c40_orig(FnvCpu& s);
void f_00c44c40(FnvCpu& s)
{
    static std::mutex busy;
    static const bool log = getenv("FNV_HOOK_LOG") != nullptr;
    if (busy.try_lock())
    {
        // FNV_PAR_WORKERS: split the range splitter across a guest-thread pool instead of the manager's one worker.
        // All four work functions pool: MarkNodeIfCheckFails (0x00974960), UpdateAnimSceneGraph (0x0096cb20),
        // UpdateAnimObjFromTask (0x0087cf50), BSParallelTask_UpdateHavokSync (0x0087cfb0). Pool workers
        // replicate OnStartup's EnsureArenaAllocated, which is what makes the Havok functions safe on bare
        // guest threads. FNV_HAVOK_LOCK additionally serializes Havok access against StepSimulation but
        // costs more than it gains (mutex contention), so it stays opt-in.
        uint32_t workfn = M32(M32(s.esp + 8));
        bool safe = workfn == 0x00974960u || workfn == 0x0096cb20u ||
                    workfn == 0x0087cf50u || workfn == 0x0087cfb0u;
        if (M32(s.esp + 4) == 0x00c44d90u && safe &&
            parworkers::run_splitter(s, M32(s.esp + 4), M32(s.esp + 8)))
        {
            busy.unlock();
            return;
        }
        f_00c44c40_orig(s);
        busy.unlock();
        return;
    }
    uint32_t fn = M32(s.esp + 4), arg = M32(s.esp + 8), ret = M32(s.esp);
    static std::atomic<uint32_t> inline_runs;
    uint32_t n = ++inline_runs;
    if (log && (n <= 20 || (n & (n - 1)) == 0))
    {
        char b[128];
        snprintf(b, sizeof b, "[hook] parallel task manager busy: task %08x(%08x) from %08x runs inline (%u so far)\n", fn, arg, ret, n);
        fnv_host_log(b);
    }
    s.esp -= 4; M32(s.esp) = arg;                     // fn(arg), cdecl
    s.esp -= 4; M32(s.esp) = 0x00c44c70u;             // return address: after RunTask's own call of the function
    fnv_dispatch(s, fn);
    s.esp += 4;                                       // the argument
    s.esp += 4 + 8;                                   // ret 8
}

// ---- occlusion culling (pal_occlusion.h) ---------------------------------------------------------------------------
// NiCullingProcess::Process(camera, scene, visibleSet) (0x00c4f070, BSCullingProcess's override of the pass entry,
// thiscall, ret 0xc) and BSCullingProcess::Process(NiAVObject*) (0x00c4ee90, called for each object the pass visits,
// thiscall, ret 4; skipping it skips the object and its subtree). Layouts: NiAVObject+0x20 the world bound (x, y, z,
// radius); NiCamera+0x9c m_aafWorldToCam (rows x, y, z, w applied to (p, 1); w = view depth), +0xdc the frustum
// (left, right, top, bottom, near, far); the main camera: *(*0x011deb7c SceneGraph + 0xac).
#include "pal_occlusion.h"
#include "pal_display.h"
#include <math.h>
#include <pthread.h>
#include <string.h>
#include <vector>
PalHiZ g_pal_hiz;
bool g_pal_occlusion = [] { const char* e = getenv("FNV_OCCLUSION"); return e && atoi(e) != 0; }();
// screen-size cull: objects whose projected bounds are smaller than this pixel diagonal are culled too (0 = off)
int g_screen_cull_px = [] { const char* e = getenv("FNV_SCREEN_CULL"); return e ? atoi(e) : 0; }();
extern volatile uint32_t g_present_count;
namespace portini { const char* get(const char* key); void set(const char* key, const char* value); }
// Draw distance (Settings > Display > Draw Distance; port.ini drawdist=full|far|medium|near|verynear; FNV_DRAW_DIST=<units>
// overrides): the main culling pass skips any object whose bounding sphere lies wholly beyond the distance from the
// camera. The engine has no such limit (only per-category fades, distant LOD and a far plane at ~354k units).
// Large terrain/LOD blocks stay while any part of them is inside. Takes effect at once.
namespace drawdist {
const char* const kNames[] = {"full", "far", "medium", "near", "verynear"};
const float kUnits[] = {0.f, 40000.f, 20000.f, 10000.f, 5000.f};   // 4096 units = one cell (~58 m); verynear = half of near
int g_level = -1;                                           // -1: not read yet (port.ini needs the docs path)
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
// Strip Draw Distance (Settings > Display): a second distance applied only while the player is in the Strip
// worldspace (TheStripWorldNew, form 0x0013b308). Low = 3000 units; High = whatever the regular setting gives.
const char* const kStripNames[] = {"low", "high"};
const float kStripUnits = 3000.f;
int g_strip = -1;                                           // -1: not read yet; 0=Low, 1=High (default)
int strip_level()
{
    if (g_strip < 0)
    {
        g_strip = 1;
        if (const char* v = portini::get("stripdraw"))
            for (int i = 0; i < 2; ++i) if (!strcmp(v, kStripNames[i])) g_strip = i;
    }
    return g_strip;
}
bool in_strip()
{
    const uint32_t tes = M32(0x011dea10u), w = tes ? M32(tes + 0x88) : 0u;   // current worldspace (see the LOD-water hook)
    // exterior only: interior cells belong to the Strip worldspace too, but TES+0x34 (pInteriorCell) is set inside
    return w && M32(w + 0xc) == 0x0013b308u && !M32(tes + 0x34);
}
float effective()
{
    static const float env = getenv("FNV_DRAW_DIST_STRIP") ? (float)atof(getenv("FNV_DRAW_DIST_STRIP")) : -1.f;
    if (!in_strip()) return dist();
    if (env >= 0.f) return env;
    return strip_level() == 0 ? kStripUnits : dist();
}
// Radius-tiered clutter cull (NVForever-NewVitas SMALL_DISTANCE): small objects (bound radius < 150) are drawn
// only within FNV_SMALL_DIST units, medium ones (< 500) within 1.8x; big objects/terrain/LOD unaffected.
// Their measurement: worst Goodsprings view 461k -> 307k triangles, 0.11% of pixels changed. Default off.
float small_dist() { static const float v = getenv("FNV_SMALL_DIST") ? (float)atof(getenv("FNV_SMALL_DIST")) : 3500.f; return v; }  // default on: H700 A/B porch +17%, firetest +3% (2026-12-20)
float dd_cur = 0.f;                                          // the distance in force this frame (set by the culling hook)
uint32_t proc = 0, root = 0, last = ~0u, tested = 0, culled = 0, frames = 0;
float cx = 0, cy = 0, cz = 0;
}  // namespace drawdist
namespace occ
{
struct Cam { uint32_t frame = ~0u; float m[16]; float n = 0, f = 0; };
Cam cams[16];                                 // the main camera of each frame (frame & 15)
std::vector<float> lv[10];                    // the depth map as a max pyramid (level 0: as published)
uint32_t lw[10], lh[10], nlv = 0, map_frame = ~0u;
std::vector<float> tmp;
const Cam* cam = nullptr;                     // the camera of map_frame
uint32_t proc = 0, last_main = ~0u;           // the main pass's culling process while it runs
uint32_t root = 0;                            // its scene root: never culled
uint32_t dump_proc = 0, dump_frame = 0;       // FNV_OBJ_DUMP
float last_dn = 0; char last_why[96];
pthread_t main_tid{};                         // the thread of the main culling pass (owns the map state below)
    uint32_t tested = 0, culled = 0, culled_tiny = 0, frames = 0, used = 0;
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
    if (g_pal_hiz.seq.load(std::memory_order_relaxed) != q1) return nlv != 0;   // written meanwhile: keep the old one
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
    // bounds the engine never maintains stay at the origin with radius 1 (ShadowSceneNode, the parent of the whole
    // world: culling it blanked every frame at the porch, where the origin is on screen behind the terrain)
    if (!(r > 1.5f) || !(r < 60000.f) || (cx == 0.f && cy == 0.f && cz == 0.f)) return false;
    float wc = m[12] * cx + m[13] * cy + m[14] * cz + m[15];      // view depth of the centre
    float dn = wc - r;                                             // of the nearest point
    if (dn < k.n * 4.f + 32.f) return false;
    float x0 = 1e30f, x1 = -1e30f, y0 = 1e30f, y1 = -1e30f;
    for (int i = 0; i < 8; ++i)                                    // the corners of the sphere's box
    {
        float px = cx + (i & 1 ? r : -r), py = cy + (i & 2 ? r : -r), pz = cz + (i & 4 ? r : -r);
        float W = m[12] * px + m[13] * py + m[14] * pz + m[15];
        if (W < k.n) return false;
        float X = (m[0] * px + m[1] * py + m[2] * pz + m[3]) / W, Y = (m[4] * px + m[5] * py + m[6] * pz + m[7]) / W;
        x0 = fminf(x0, X); x1 = fmaxf(x1, X); y0 = fminf(y0, Y); y1 = fmaxf(y1, Y);
    }
    if (x0 < -1.f || x1 > 1.f || y0 < -1.f || y1 > 1.f) return false;   // (partly) off-screen in that frame
    int W0 = (int)lw[0], H0 = (int)lh[0];
    int ix0 = (int)((x0 * 0.5f + 0.5f) * W0), ix1 = (int)((x1 * 0.5f + 0.5f) * W0);
    int iy0 = (int)((0.5f - y1 * 0.5f) * H0), iy1 = (int)((0.5f - y0 * 0.5f) * H0);   // NDC y up, rows top first
    ix1 = ix1 < W0 ? ix1 : W0 - 1; iy1 = iy1 < H0 ? iy1 : H0 - 1;
    uint32_t L = 0;
    while (L + 1 < nlv && (ix1 - ix0 > 3 || iy1 - iy0 > 3)) { ix0 >>= 1; ix1 >>= 1; iy0 >>= 1; iy1 >>= 1; ++L; }
    float zmax = 0.f;
    const float* z = lv[L].data();
    for (int y = iy0; y <= iy1; ++y)
        for (int x = ix0; x <= ix1; ++x) zmax = fmaxf(zmax, z[y * (int)lw[L] + x]);
    if (zmax >= 0.99999f) return false;                            // sky somewhere in the rectangle
    float dmax = k.n * k.f / (k.f - zmax * (k.f - k.n));            // D3D depth -> view depth
    // the reason is only read by the FNV_OCC_LOG culled-object lines; formatting it on every test cost ~12% of the
    // game thread (vfprintf with floats, tens of thousands of tests per second on the Strip)
    static const bool why = getenv("FNV_OCC_LOG") != nullptr;
    if (why)
    {
        last_dn = dn;
        snprintf(last_why, sizeof last_why, "rect %d,%d-%d,%d level %u zmax %.6f -> depth %.0f", ix0, iy0, ix1, iy1, L, zmax, dmax);
    }
    return dn > dmax * 1.02f + 16.f;
}
// Screen-size cull: an object whose projected bounds are smaller than g_screen_cull_px (pixel diagonal) is a distant
// speck — few primitives each, but there are many, and every one costs Mali geometry memory and per-draw driver work.
// Off by default (FNV_SCREEN_CULL=<px>); never culls near the camera, behind the near plane, or partly off-screen.
bool tiny(uint32_t b)
{
    if (!g_screen_cull_px || !lw[0] || !lh[0]) return false;
    const Cam& k = *cam;
    const float* m = k.m;
    float cx = F(b), cy = F(b + 4), cz = F(b + 8), r = F(b + 12);
    if (!(r > 1.5f) || !(r < 60000.f) || (cx == 0.f && cy == 0.f && cz == 0.f)) return false;
    float wc = m[12] * cx + m[13] * cy + m[14] * cz + m[15];      // view depth of the centre
    if (wc - r < k.n * 4.f + 32.f) return false;                   // close to the camera: keep whatever it is
    float x0 = 1e30f, x1 = -1e30f, y0 = 1e30f, y1 = -1e30f;
    for (int i = 0; i < 8; ++i)                                    // the corners of the sphere's box
    {
        float px = cx + (i & 1 ? r : -r), py = cy + (i & 2 ? r : -r), pz = cz + (i & 4 ? r : -r);
        float W = m[12] * px + m[13] * py + m[14] * pz + m[15];
        if (W < k.n) return false;                                 // a corner behind the near plane: keep
        float X = (m[0] * px + m[1] * py + m[2] * pz + m[3]) / W, Y = (m[4] * px + m[5] * py + m[6] * pz + m[7]) / W;
        x0 = fminf(x0, X); x1 = fmaxf(x1, X); y0 = fminf(y0, Y); y1 = fmaxf(y1, Y);
    }
    if (x0 < -1.f || x1 > 1.f || y0 < -1.f || y1 > 1.f) return false;   // (partly) off-screen: it is being drawn
    // lw/lh are the HiZ map, a 4x4-reduced depth map (gfx_gles.cpp occ_capture: W = (gw+3)/4), so *4 for screen px
    float pw = (x1 - x0) * 2.f * (float)lw[0], ph = (y1 - y0) * 2.f * (float)lh[0];
    return sqrtf(pw * pw + ph * ph) < (float)g_screen_cull_px;
}
}  // namespace occ

// ---- off-screen particle culling (FNV_PART_CULL=1): skip NiParticleSystem::UpdateSystem for emitters clearly
// outside the main camera frustum, so interiors' ambient particles don't cost per-frame update time when not in view.
namespace partcull
{
int on() { static const int v = getenv("FNV_PART_CULL") ? atoi(getenv("FNV_PART_CULL")) : 0; return v != 0; }   // default off since 2026-12-16 (fps-neutral)   // bound-sphere test (fixed); =0 disables
uint32_t cam = 0;   // main camera, refreshed by the culling hook each frame
bool offscreen(uint32_t psys)
{
    uint32_t c = cam;
    if (!c || !psys) return false;
    float px = occ::F(psys + 0x8cu), py = occ::F(psys + 0x90u), pz = occ::F(psys + 0x94u);   // world translate
    float xx = occ::F(c + 0x9cu), xy = occ::F(c + 0xa0u), xz = occ::F(c + 0xa4u), xw = occ::F(c + 0xa8u);
    float yx = occ::F(c + 0xacu), yy = occ::F(c + 0xb0u), yz = occ::F(c + 0xb4u), yw = occ::F(c + 0xb8u);
    float wx = occ::F(c + 0xccu), wy = occ::F(c + 0xd0u), wz = occ::F(c + 0xd4u), ww = occ::F(c + 0xd8u);
    float depth = wx * px + wy * py + wz * pz + ww;               // w row of m_aafWorldToCam: view depth
    if (depth < 5.f) return true;                                 // behind the near plane
    float sx = xx * px + xy * py + xz * pz + xw;
    float sy = yx * px + yy * py + yz * pz + yw;
    return fabs(sx) > depth * 0.9f || fabs(sy) > depth * 0.7f;    // generous cone: only clearly-off counts
}
}  // namespace partcull

// Sphere-wholly-outside test for a scene-graph node using its merged world bound (m_kWorldBound +0x20 -> NiBound
// {center +0/+4/+8, radius +0xc}). The bound covers the node's children/extent, so a node whose origin is off-screen
// but whose geometry/particles reach into view is NOT skipped. Null/unmaintained bound => never skip. This replaced
// the origin point-test that froze visible particles (FNV_PART_CULL) and subtrees (FNV_REF_SKIP).
static bool bound_offscreen(uint32_t node)
{
    uint32_t b = M32(node + 0x20u);
    if (!b) return false;
    float r = occ::F(b + 0xcu);
    if (!(r > 0.f)) return false;
    uint32_t c = partcull::cam;
    if (!c) return false;
    float cx = occ::F(b), cy = occ::F(b + 4), cz = occ::F(b + 8);
    float xx = occ::F(c + 0x9cu), xy = occ::F(c + 0xa0u), xz = occ::F(c + 0xa4u), xw = occ::F(c + 0xa8u);
    float yx = occ::F(c + 0xacu), yy = occ::F(c + 0xb0u), yz = occ::F(c + 0xb4u), yw = occ::F(c + 0xb8u);
    float wx = occ::F(c + 0xccu), wy = occ::F(c + 0xd0u), wz = occ::F(c + 0xd4u), ww = occ::F(c + 0xd8u);
    float depth = wx * cx + wy * cy + wz * cz + ww;              // w row: view depth of the centre
    if (depth < 5.f - r) return true;                            // wholly behind the near plane
    float sx = xx * cx + xy * cy + xz * cz + xw;
    float sy = yx * cx + yy * cy + yz * cz + yw;
    return fabs(sx) > depth * 0.9f + r || fabs(sy) > depth * 0.7f + r;   // wholly outside the cone, radius included
}

// FNV_LEVER_STATS=1 (review instrumentation): per-hook counts of calls and skips as the levers decide them, and what
// the same test decides with the real this (s.ecx) and with an exact sphere-vs-frustum test (clip-space side planes)
namespace levstat
{
bool on() { static const bool v = getenv("FNV_LEVER_STATS") && atoi(getenv("FNV_LEVER_STATS")); return v; }
enum { kPartCalls, kPartSkip, kPartSkipThis, kPartSkipExact, kRefCalls, kRefSkip, kRefSkipThis, kRefSkipExact,
       kRefVisSkip, kUpCalls, kUpSkip, kUpSkipThis, kMbCalls, kMbSkip, kPartVisSkip, kN };
std::atomic<uint32_t> c[kN];
inline void add(int i) { c[i].fetch_add(1, std::memory_order_relaxed); }
// exact: the bounding sphere is wholly outside one side plane (or the near plane) of the clip-space frustum
bool exact_offscreen(uint32_t node)
{
    uint32_t b = node ? M32(node + 0x20u) : 0, cam = partcull::cam;
    if (!b || !cam) return false;
    float r = occ::F(b + 0xcu);
    if (!(r > 0.f)) return false;
    float p[3] = {occ::F(b), occ::F(b + 4), occ::F(b + 8)};
    float X[4], Y[4], W[4];
    for (int i = 0; i < 4; ++i) { X[i] = occ::F(cam + 0x9cu + 4 * i); Y[i] = occ::F(cam + 0xacu + 4 * i); W[i] = occ::F(cam + 0xccu + 4 * i); }
    auto plane = [&](float sx, const float* A) {   // outside if (W + sx*A).p < -r * |W + sx*A|xyz
        float a = W[0] + sx * A[0], bb = W[1] + sx * A[1], cc = W[2] + sx * A[2], d = W[3] + sx * A[3];
        return a * p[0] + bb * p[1] + cc * p[2] + d < -r * sqrtf(a * a + bb * bb + cc * cc);
    };
    float depth = W[0] * p[0] + W[1] * p[1] + W[2] * p[2] + W[3];
    return depth < -r || plane(1.f, X) || plane(-1.f, X) || plane(1.f, Y) || plane(-1.f, Y);
}
void report()
{
    if (!on()) return;
    static uint32_t last;
    if (g_present_count - last < 300) return;
    last = g_present_count;
    uint32_t v[kN];
    for (int i = 0; i < kN; ++i) v[i] = c[i].exchange(0, std::memory_order_relaxed);
    char m[600];
    snprintf(m, sizeof m, "[levstat] frame %u part calls %u skip %u (this-fixed %u, exact %u, skipped-but-visible %u); "
             "ref calls %u skip %u (this-fixed %u, exact %u, skipped-but-visible %u); upward calls %u skip %u (this-fixed %u); "
             "mb calls-in-pass %u suppressed %u\n", g_present_count, v[kPartCalls], v[kPartSkip], v[kPartSkipThis],
             v[kPartSkipExact], v[kPartVisSkip], v[kRefCalls], v[kRefSkip], v[kRefSkipThis], v[kRefSkipExact], v[kRefVisSkip],
             v[kUpCalls], v[kUpSkip], v[kUpSkipThis], v[kMbCalls], v[kMbSkip]);
    fnv_host_log(m);
}
}  // namespace levstat

namespace navcache { extern std::atomic<uint32_t> hits, misses, mismatches; }
namespace animthr { extern std::atomic<uint32_t> calls, skipped, abs_bad, coll, nobound, onscreen; }
// FNV_MOVE_STATS=1 (diagnostics): which references go through MobileObject::Move each frame, and how many
// NavMesh::FindClosestTriangleForLocation searches (and how much time) each causes. Logged every 300 frames.
namespace movestat
{
bool on() { static const bool v = getenv("FNV_MOVE_STATS") && atoi(getenv("FNV_MOVE_STATS")); return v; }
struct Ref
{
    uint32_t moves = 0, finds = 0; double move_ms = 0, find_ms = 0; uint32_t base = 0, navmesh = 0;
    // where it went (TESObjectREFR +0x30 position, after each Move): path walked vs where it got (stuck = much
    // walking, little progress); game units (~70 per metre)
    bool have = false; float x0 = 0, y0 = 0, z0 = 0, x = 0, y = 0, z = 0; double path = 0;
};
std::mutex mx;
std::map<uint32_t, Ref> refs;   // by form id
std::map<uint32_t, double> first_seen;   // form id -> first Move (ms): arrival times ("new ref" lines)
// after a jump (door travel): how long until the reference is 3 m (210 units) from where it landed ("cleared" lines)
struct Arrival { double t; float x, y; double path; double next_trace; };
// FNV_MOVE_TRACE=1: every 0.25 s until cleared, the arriving actor's movement state (offsets from the decomp's Xbox
// PDB layouts; checked: mover+0x28 == actor, handler+0x8 == mover): Actor+0x190 ActorMover {+0x24 path handler, +0x6c
// eState, +0x70 bPathingFailed, +0x74 bWaitingForPath, +0x84 failures}, DetailedActorPathHandler {+0x60 MoveMode,
// +0x74 fActorAvoidanceTimer, +0x7c iUnblockDirection, +0x88 fBlockTime, +0x98 fWaitTime, +0xd0 eAvoidState,
// +0xd4 eDoorState, +0xde bMovementBlocked, +0x58 ActorAvoidList (count of the simple list)}
// FNV_MOVE_TRACE call counters, by actor (mover +0x28 / handler +0x4): UpdateMovement, NoPathUpdate, UpdateRotation
std::mutex cmx;
std::map<uint32_t, std::array<uint32_t, 3>> calls;
void count_call(uint32_t actor, int i) { if (actor) { std::lock_guard<std::mutex> lk(cmx); ++calls[actor][i]; } }
void event(uint32_t actor, char kind, uint32_t a, uint32_t b);
bool traced_actor(uint32_t actor);
// from a hook inside HighProcess::Update (0x8eeec0..0x8f2100): that frame's actor ([ebp-0x18]) and procedure switch
// value ([ebp-0x154]); returns false if it is not on the guest frame chain
uint32_t g_hpu_ebp;   // the last HighProcess::Update frame found (for extra reads in the caller)
inline bool hpu_frame(uint32_t ebp, uint32_t& actor, uint32_t& kase)
{
    for (int i = 0; i < 12 && ebp >= 0x10000u; ++i)
    {
        uint32_t r = M32(ebp + 4), n = M32(ebp);
        if (r >= 0x008eeec0u && r < 0x008f2100u) { actor = M32(n - 0x18); kase = M32(n - 0x154); g_hpu_ebp = n; return true; }
        if (n <= ebp) break;
        ebp = n;
    }
    return false;
}
// FNV_MOVE_TRACE: per (issuer, kind) the procedure case seen in HighProcess::Update, logged when it changes, with time
inline void case_seen(uint32_t issuer, char kind, uint32_t kase, uint32_t target)
{
    static std::mutex m; static std::map<std::pair<uint32_t, char>, std::pair<uint32_t, double>> last;
    timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    const double now = t.tv_sec + t.tv_nsec * 1e-9;
    std::lock_guard<std::mutex> lk(m);
    auto& l = last[{issuer, kind}];
    if (l.first != kase + 1 || now - l.second > 1.0)
    {
        char b[200];
        snprintf(b, sizeof b, "[movetrace] case %c: %08x case %u (target %08x)%s\n", kind, M32(issuer + 0xc), kase, M32(target + 0xc),
                 l.first == kase + 1 ? " (again after >1 s gap)" : "");
        fnv_host_log(b);
    }
    l = {kase + 1, now};
}
bool trace() { static const bool v = getenv("FNV_MOVE_TRACE") && atoi(getenv("FNV_MOVE_TRACE")); return v; }
void log_settings_once()   // live values of the conversation/greeting game settings (Setting: +4 value, +8 name)
{
    static bool done; if (done) return; done = true;
    static const char* const want[] = {"fAIGreetingTimer", "fAItalktoNPCtimer", "fAItalktosameNPCtimer", "fAIConversationExploreTime",
        "fAISocialTimerForConversationsMin", "fAISocialTimerForConversationsMax", "fHelloCooldownTime", "fAIMinGreetingDistance",
        "fAISocialchanceForConversation", "fAIDefaultSpeechMult", "fAISocialRadiusToTriggerConversation", "fAIRadiusToTriggerConversation"};
    for (uint32_t a = 0x01180000u; a < 0x01220000u; a += 4)
    {
        uint32_t n = M32(a + 8);
        if (n < 0x00f00000u || n >= 0x01100000u) continue;
        const char* nm = (const char*)(uintptr_t)n;
        for (const char* w : want)
            if (!strcmp(nm, w))
            {
                char m[160]; snprintf(m, sizeof m, "[movetrace] setting %s at %08x = %.4f\n", nm, a, occ::F(a + 4));
                fnv_host_log(m);
            }
    }
}
// ActorMover +0x1c PathingRequest (origin PathingLocation at +0xc, destination at +0x34: point at +4, worldspace +0x1c),
// +0x20 PathingSolution (node array: buffer +0x24, count +0x28; PathingGraphNode 0x3c bytes, flags +0, point +8),
// +0x40/+0x42 previous/next node. Logged when the request or solution pointer changes (same format as tools/origtrace).
void trace_path(FnvCpu& s, uint32_t form, uint32_t mv)
{
    static std::mutex pm; static std::map<uint32_t, std::pair<uint32_t, uint32_t>> seen;
    const uint32_t rq = M32(mv + 0x1c), sol = M32(mv + 0x20);
    { std::lock_guard<std::mutex> lk(pm); auto& ps = seen[form]; if (ps.first == rq && ps.second == sol) return; ps = {rq, sol}; }
    char b[400]; int n = 0;
    n += snprintf(b + n, sizeof b - n, "[path] %08x req %08x", form, rq);
    if (rq >= 0x10000u)
        n += snprintf(b + n, sizeof b - n, " from %.0f %.0f %.0f nm %08x tri %u fl %02x ws %08x to %.0f %.0f %.0f ws %08x", occ::F(rq + 0x10), occ::F(rq + 0x14),
                      occ::F(rq + 0x18), M32(rq + 0x1c), M32(rq + 0x30) & 0xffff, M8(rq + 0x32), M32(rq + 0x28), occ::F(rq + 0x38), occ::F(rq + 0x3c), occ::F(rq + 0x40), M32(rq + 0x50));
    n += snprintf(b + n, sizeof b - n, " | sol %08x", sol);
    if (sol >= 0x10000u)
    {
        const uint32_t buf = M32(sol + 0x24), cnt = M32(sol + 0x28);
        n += snprintf(b + n, sizeof b - n, " nodes %u (prev %u next %u) incomplete %u:", cnt, M32(mv + 0x40) & 0xffff,
                      M32(mv + 0x40) >> 16, M32(sol + 0x40) & 0xff);
        for (uint32_t i = 0; i < cnt && i < 10 && buf >= 0x10000u; ++i)
            n += snprintf(b + n, sizeof b - n, " [%x %.0f %.0f %.0f]", M32(buf + i * 0x3c) & 7, occ::F(buf + i * 0x3c + 8),
                          occ::F(buf + i * 0x3c + 12), occ::F(buf + i * 0x3c + 16));
    }
    snprintf(b + n, sizeof b - n, "\n");
    fnv_host_log(b);
    if (rq >= 0x10000u && M32(rq + 0x28))
    {   // the cell's navmesh list as PathingLocation::SetLocationData sees it: key = 0x587440(&point), list = 0x6d6f60(ws, key)
        const uint32_t eax = s.eax, ecx = s.ecx, edx = s.edx;
        uint32_t a1 = rq + 0x10; const uint32_t key = fnv_guest_call(s, 0x00587440u, &a1, 1);
        uint32_t a2[2] = {M32(rq + 0x28), key}; const uint32_t L = fnv_guest_call(s, 0x006d6f60u, a2, 2);
        s.ecx = M32(rq + 0x28); uint32_t a3 = key; const uint32_t cell = fnv_guest_call(s, 0x00587630u, &a3, 1);   // GetCellFromKey
        uint32_t outd = 9; if (cell) { s.ecx = cell; outd = fnv_guest_call(s, 0x00450ff0u, nullptr, 0) & 0xff; }    // IsOutdoorCell
        s.eax = eax; s.ecx = ecx; s.edx = edx;
        char c[400]; int k = snprintf(c, sizeof c, "[path] %08x cell key %08x cell %08x outdoor %u navmesh list %08x", form, key, cell, outd, L);
        if (L >= 0x10000u)
        {
            const uint32_t buf = M32(L + 4), cnt = M32(L + 8);
            k += snprintf(c + k, sizeof c - k, " size %u:", cnt);
            for (uint32_t i = 0; i < cnt && i < 12 && buf >= 0x10000u; ++i)
            {
                const uint32_t inf = M32(buf + 4 * i);
                k += snprintf(c + k, sizeof c - k, " %08x(%08x %08x)", inf, inf >= 0x10000u ? M32(inf + 4) : 0, inf >= 0x10000u ? M32(inf + 8) : 0);
            }
        }
        snprintf(c + k, sizeof c - k, "\n");
        fnv_host_log(c);
    }
}
void trace_actor(FnvCpu& s, uint32_t ref, uint32_t form, double t_since, float x, float y)
{
    log_settings_once();
    if (M32(ref + 0x190) >= 0x10000u) trace_path(s, form, M32(ref + 0x190));
    char m[320];
    {   // the game's own answers: Actor::CanMove (0x008843a0) and Actor::GetAnimAction (0x008a7570), thiscall, no args;
        // eax/ecx/edx (Move's return value) saved around the calls
        const uint32_t eax = s.eax, ecx = s.ecx, edx = s.edx;
        s.ecx = ref; uint32_t can = fnv_guest_call(s, 0x008843a0u, nullptr, 0) & 0xff;
        s.ecx = ref; int act = (int)fnv_guest_call(s, 0x008a7570u, nullptr, 0);
        uint32_t ph0a = M32(ref + 0x190) >= 0x10000u ? M32(M32(ref + 0x190) + 0x24) : 0, g1 = 9, g2 = 9, g3 = 9;
        if (ph0a >= 0x10000u)   // NoPathUpdate's guards (0x009e1708..0x009e1744): any true skips the state switch
        {
            s.ecx = ref; g1 = fnv_guest_call(s, 0x0087eeb0u, nullptr, 0) & 0xff;
            s.ecx = M32(ph0a + 8); g2 = fnv_guest_call(s, 0x0097f2f0u, nullptr, 0) & 0xff;
            s.ecx = M32(ph0a + 8); g3 = fnv_guest_call(s, 0x0097fb20u, nullptr, 0) & 0xff;
        }
        s.eax = eax; s.ecx = ecx; s.edx = edx;
        std::array<uint32_t, 3> c{};
        { std::lock_guard<std::mutex> lk(cmx); auto it = calls.find(ref); if (it != calls.end()) { c = it->second; it->second = {}; } }
        snprintf(m, sizeof m, "[movetrace] %08x   calls since last: UpdateMovement %u NoPathUpdate %u UpdateRotation %u\n", form,
                 c[0], c[1], c[2]);
        fnv_host_log(m);
        snprintf(m, sizeof m, "[movetrace] %08x   indialog %u guards 87eeb0 %u 97f2f0 %u 97fb20 %u (handler+8 %08x, mover %08x)\n", form,
                 M32(ref + 0x190) >= 0x10000u ? M8(M32(ref + 0x190) + 0x76) : 9, g1, g2, g3,
                 ph0a >= 0x10000u ? M32(ph0a + 8) : 0, M32(ref + 0x190));
        fnv_host_log(m);
        uint32_t ph0 = M32(ref + 0x190) >= 0x10000u ? M32(M32(ref + 0x190) + 0x24) : 0;
        snprintf(m, sizeof m, "[movetrace] %08x   canmove %u animaction %d handler-substate(+0xc8) %d\n", form, can, act,
                 ph0 >= 0x10000u ? (int)M32(ph0 + 0xc8) : -1);
        fnv_host_log(m);
    }
    uint32_t mv = M32(ref + 0x190);
    if (mv < 0x10000u) { snprintf(m, sizeof m, "[movetrace] %08x +%.2f s at %.0f %.0f: no mover\n", form, t_since, x, y); fnv_host_log(m); return; }
    uint32_t ph = M32(mv + 0x24);
    bool ok_mv = M32(mv + 0x28) == ref, ok_ph = ph >= 0x10000u && M32(ph + 0x8) == mv;
    int avoid_n = 0;
    if (ok_ph)
        for (uint32_t n = ph + 0x58; n >= 0x10000u && avoid_n < 16; n = M32(n + 4))
            if (M32(n)) ++avoid_n;
    snprintf(m, sizeof m, "[movetrace] %08x +%.2f s at %.0f %.0f: mover%s state %d failed %u wait %u fails %d | handler%s mode %u "
             "avoid %d (timer %.2f, list %d) unblock %d block %.2f wait %.2f door %d blocked %u\n", form, t_since, x, y,
             ok_mv ? "" : "(?)", (int)M32(mv + 0x6c), M8(mv + 0x70), M8(mv + 0x74), (int)M32(mv + 0x84), ok_ph ? "" : "(?)",
             ok_ph ? M32(ph + 0x60) : 0, ok_ph ? (int)M32(ph + 0xd0) : -1, ok_ph ? occ::F(ph + 0x74) : 0.f, avoid_n,
             ok_ph ? (int)M32(ph + 0x7c) : 0, ok_ph ? occ::F(ph + 0x88) : 0.f, ok_ph ? occ::F(ph + 0x98) : 0.f,
             ok_ph ? (int)M32(ph + 0xd4) : -1, ok_ph ? M8(ph + 0xde) : 0);
    fnv_host_log(m);
    if (ok_ph)   // rotation: heading (REFR +0x2c, radians), handler fRotateGoal +0x68, fAlternateFacingAngle +0x80,
    {            // fMinRotateTime +0x94, fLastRotationApplied +0xbc, bRotateMode +0xdc, bRotateCCW +0xdd
        snprintf(m, sizeof m, "[movetrace] %08x   heading %.4f goal %.4f alt %.4f minrot %.3f lastrot %.5f rotmode %u ccw %u\n",
                 form, occ::F(ref + 0x2c), occ::F(ph + 0x68), occ::F(ph + 0x80), occ::F(ph + 0x94), occ::F(ph + 0xbc),
                 M8(ph + 0xdc), M8(ph + 0xdd));
        fnv_host_log(m);
    }
}
std::map<uint32_t, Arrival> arrivals;
thread_local uint32_t cur_form = 0;
uint32_t frame0 = 0;
inline double now_ms() { timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec * 1e-6; }
void report()
{
    if (!on() || g_present_count - frame0 < 300) return;
    uint32_t frames = g_present_count - frame0;
    frame0 = g_present_count;
    std::lock_guard<std::mutex> lk(mx);
    char m[256];
    snprintf(m, sizeof m, "[movestat] %u frames, %zu references moved; navmesh cache %u hits %u misses %u mismatches\n", frames,
             refs.size(), navcache::hits.exchange(0), navcache::misses.exchange(0), navcache::mismatches.load());
    fnv_host_log(m);
    snprintf(m, sizeof m, "[movestat] cell animations: %u updates, %u skipped by FNV_ANIM_THROTTLE, %u without absolute time, "
             "%u with collision, %u without bound, %u on screen and near\n", animthr::calls.exchange(0), animthr::skipped.exchange(0),
             animthr::abs_bad.exchange(0), animthr::coll.exchange(0), animthr::nobound.exchange(0), animthr::onscreen.exchange(0));
    fnv_host_log(m);
    for (auto& [form, r] : refs)
    {
        float dx = r.x - r.x0, dy = r.y - r.y0;
        snprintf(m, sizeof m, "[movestat]   ref %08x base %08x: %.2f moves/frame %.3f ms/frame; %.2f navmesh searches/frame "
                 "%.3f ms/frame (navmesh %08x); walked %.1f m, got %.1f m, at %.0f %.0f %.0f\n", form, r.base,
                 (double)r.moves / frames, r.move_ms / frames, (double)r.finds / frames, r.find_ms / frames, r.navmesh,
                 r.path / 70.0, sqrtf(dx * dx + dy * dy) / 70.0, r.x, r.y, r.z);
        fnv_host_log(m);
    }
    refs.clear();
}
}  // namespace movestat

void f_009dc590_orig(FnvCpu& s);
void f_009dc590(FnvCpu& s)   // ActorMover::UpdateMovement (thiscall, float): FNV_MOVE_TRACE count
{
    if (movestat::trace() && s.ecx) movestat::count_call(M32(s.ecx + 0x28), 0);
    f_009dc590_orig(s);
}
void f_009e16e0_orig(FnvCpu& s);
void f_009e16e0(FnvCpu& s)   // DetailedActorPathHandler::NoPathUpdate (thiscall, float): FNV_MOVE_TRACE count
{
    if (!movestat::trace() || !s.ecx) { f_009e16e0_orig(s); return; }
    const uint32_t h = s.ecx, actor = M32(h + 0x4);
    movestat::count_call(actor, 1);
    const uint32_t sub = M32(h + 0xc8);
    const float minrot = occ::F(h + 0x94);
    uint32_t g[3] = {9, 9, 9};
    if (sub == 6)
    {   // the guards in the real call's context (0x009e1708..0x009e1744)
        const uint32_t ecx = s.ecx, edx = s.edx, eax = s.eax;
        s.ecx = actor; g[0] = fnv_guest_call(s, 0x0087eeb0u, nullptr, 0) & 0xff;
        s.ecx = M32(h + 8); g[1] = fnv_guest_call(s, 0x0097f2f0u, nullptr, 0) & 0xff;
        s.ecx = M32(h + 8); g[2] = fnv_guest_call(s, 0x0097fb20u, nullptr, 0) & 0xff;
        s.ecx = ecx; s.edx = edx; s.eax = eax;
    }
    if (sub == 6)
    {   // who calls it (return addresses on the guest stack: values in .text preceded by a call rel32)
        static std::mutex sm; static std::map<uint32_t, int> sn;
        std::lock_guard<std::mutex> lk(sm);
        if (sn[actor]++ % 60 == 0)
        {
            char m[400]; int o = snprintf(m, sizeof m, "[movetrace] %08x   NoPathUpdate(sub 6) callers:", M32(actor + 0xc));
            int shown = 0;
            for (uint32_t p = s.esp; p < s.esp + 0x400 && shown < 10 && o < 360; p += 4)
            {
                uint32_t v = M32(p);
                if (v >= 0x00401005u && v < 0x00fdf000u && M8(v - 5) == 0xe8) { o += snprintf(m + o, sizeof m - o, " %08x", v); ++shown; }
            }
            snprintf(m + o, sizeof m - o, "\n");
            fnv_host_log(m);
        }
    }
    if (sub == 5)
    {   // who runs it while the state reads "done": exact guest EBP frame chain and the host thread
        static std::mutex fm; static std::map<uint32_t, int> fn;
        std::lock_guard<std::mutex> lk(fm);
        if (fn[actor]++ % 120 == 0)
        {
            char c[320]; int o = snprintf(c, sizeof c, "[movetrace] %08x   NoPathUpdate(sub 5) thread %lx chain: %08x", M32(actor + 0xc),
                                          (unsigned long)pthread_self() & 0xffffff, M32(s.esp));
            uint32_t fp = s.ebp;
            for (int i = 0; i < 10 && fp >= 0x10000u && o < 300; ++i)
            {
                o += snprintf(c + o, sizeof c - o, " %08x", M32(fp + 4));
                uint32_t nfp = M32(fp); if (nfp <= fp) break; fp = nfp;
            }
            snprintf(c + o, sizeof c - o, "\n");
            fnv_host_log(c);
        }
    }
    const float dt = occ::F(s.esp + 4), hd0 = occ::F(actor + 0x2c), goal0 = occ::F(h + 0x68);
    f_009e16e0_orig(s);
    if (movestat::traced_actor(actor)) movestat::event(actor, 'N', sub, M32(h + 0xc8));
    {
        static std::mutex em; static std::map<uint32_t, int> en;
        std::lock_guard<std::mutex> lk(em);
        if (en[actor]++ % 8 == 0)
        {
            char m[200];
            snprintf(m, sizeof m, "[movetrace] %08x   NoPathUpdate h %08x sub %u -> %u result %d rotmode %u minrot %.3f -> %.3f heading %.4f\n",
                     M32(actor + 0xc), h, sub, M32(h + 0xc8), (int)s.eax, M8(h + 0xdc), minrot, occ::F(h + 0x94), occ::F(actor + 0x2c));
            fnv_host_log(m);
        }
    }
    if (sub == 6)
    {
        static std::mutex dm; static std::map<uint32_t, int> dn;
        std::lock_guard<std::mutex> lk(dm);
        if (dn[actor]++ % 15 == 0)
        {
            auto sname = [](uint32_t setting) -> const char* {
                uint32_t n = M32(setting + 8);
                return n >= 0x00400000u && n < 0x02000000u ? (const char*)(uintptr_t)n : "?";
            };
            char m[400];
            snprintf(m, sizeof m, "[movetrace] %08x   sub6 dt %.5f heading %.4f -> %.4f goal %.4f minrot %.3f -> %.3f sub -> %u | "
                     "%s %.3f, %s %.3f, const %.5f\n", M32(actor + 0xc), dt, hd0, occ::F(actor + 0x2c), goal0, minrot,
                     occ::F(h + 0x94), M32(h + 0xc8), sname(0x011f2ad8u), occ::F(0x011f2ad8u + 4), sname(0x011f2ac4u),
                     occ::F(0x011f2ac4u + 4), *(const double*)(uintptr_t)0x01023128u);
            fnv_host_log(m);
        }
    }
    if (sub == 6 && occ::F(h + 0x94) == minrot)
    {
        static std::mutex lm; static std::map<uint32_t, int> n;
        std::lock_guard<std::mutex> lk(lm);
        if (n[actor]++ % 30 == 0)
        {
            char m[200];
            snprintf(m, sizeof m, "[movetrace] %08x   NoPathUpdate sub 6 did not rotate: guards %u %u %u, result %d, sub after %u\n",
                     M32(actor + 0xc), g[0], g[1], g[2], (int)s.eax, M32(h + 0xc8));
            fnv_host_log(m);
        }
    }
}
namespace movestat {
// per-actor event sequence (FNV_MOVE_TRACE): "T<in><out>" TurnToAngle, "N<in><out>" NoPathUpdate, "|" frame boundary
std::mutex evm; std::map<uint32_t, std::string> ev; std::map<uint32_t, uint32_t> evframe;
void event(uint32_t actor, char kind, uint32_t a, uint32_t b)
{
    std::lock_guard<std::mutex> lk(evm);
    std::string& e = ev[actor];
    uint32_t f = g_present_count;
    if (evframe[actor] != f) { evframe[actor] = f; e += '|'; }
    e += kind; e += char('0' + (a % 10)); e += char('0' + (b % 10)); e += ' ';
    if (e.size() > 240)
    {
        char m[300]; snprintf(m, sizeof m, "[movetrace] %08x   events (frame %u): %s\n", M32(actor + 0xc), f, e.c_str());
        fnv_host_log(m); e.clear();
    }
}
bool traced_actor(uint32_t actor)   // an arrival being traced (the first 60 s after a jump)
{
    if (!trace() || !actor) return false;
    std::lock_guard<std::mutex> lk(mx);
    return arrivals.count(M32(actor + 0xc)) != 0;
}
}
void f_009e0930_orig(FnvCpu& s);
void f_009e0930(FnvCpu& s)   // DetailedActorPathHandler::TurnToAngle (thiscall, float angle, bool force; ret 8)
{
    const uint32_t h = s.ecx, actor = h ? M32(h + 4) : 0;
    if (!movestat::traced_actor(actor)) { f_009e0930_orig(s); return; }
    const uint32_t ret = M32(s.esp), sub0 = M32(h + 0xc8);
    const float ang = occ::F(s.esp + 4); const uint32_t force = M8(s.esp + 8);
    uint32_t hpa = 0, hpk = 0; const bool hp = movestat::hpu_frame(s.ebp, hpa, hpk);
    f_009e0930_orig(s);
    movestat::event(actor, 'T', sub0, M32(h + 0xc8));
    if (hp) movestat::case_seen(hpa, 'T', hpk, actor);
    {
        static std::mutex pm; static std::map<uint32_t, int> pn;
        std::lock_guard<std::mutex> lk(pm);
        if (pn[actor]++ % 60 == 0)
        {
            char m[260]; snprintf(m, sizeof m, "[movetrace] %08x   TurnToAngle issued by HighProcess::Update of %08x case %d%s; "
                                  "speaker soundfiledone %u voicefiledone %u, listener %u %u\n",
                                  M32(actor + 0xc), hp ? M32(hpa + 0xc) : 0, hp ? (int)hpk : -1, hp ? "" : " (not found)",
                                  hp ? M8(hpa + 0x7f) : 9, hp ? M8(hpa + 0x80) : 9, M8(actor + 0x7f), M8(actor + 0x80));
            fnv_host_log(m);
        }
    }
    static std::mutex tm; static std::map<uint32_t, int> tn;
    std::lock_guard<std::mutex> lk(tm);
    if (tn[actor]++ % 10 == 0)
    {
        char m[200];
        snprintf(m, sizeof m, "[movetrace] %08x   TurnToAngle h %08x mover.h %08x %.4f force %u from %08x: sub %u -> %u result %u heading %.4f (call %d)\n",
                 M32(actor + 0xc), h, M32(M32(actor + 0x190) + 0x24), ang, force, ret, sub0, M32(h + 0xc8), s.eax & 0xff, occ::F(actor + 0x2c), tn[actor]);
        fnv_host_log(m);
        if (tn[actor] % 100 == 1)
        {   // the guest EBP frame chain (exact for framed callers): return addresses up the stack
            char c[300]; int o = snprintf(c, sizeof c, "[movetrace] %08x   TurnToAngle thread %lx chain:", M32(actor + 0xc),
                                (unsigned long)pthread_self() & 0xffffff);
            uint32_t fp = s.ebp;
            for (int i = 0; i < 12 && fp >= 0x10000u && o < 280; ++i)
            {
                uint32_t r = M32(fp + 4);
                o += snprintf(c + o, sizeof c - o, " %08x", r);
                uint32_t nfp = M32(fp);
                if (nfp <= fp) break;
                fp = nfp;
            }
            snprintf(c + o, sizeof c - o, "\n");
            fnv_host_log(c);
        }
    }
}
void f_009e0a00_orig(FnvCpu& s);
void f_009e0a00(FnvCpu& s)   // DetailedActorPathHandler::UpdateMovementState (thiscall, float)
{
    const uint32_t h = s.ecx, actor = h ? M32(h + 4) : 0;
    if (!movestat::traced_actor(actor)) { f_009e0a00_orig(s); return; }
    const uint32_t ret = M32(s.esp), sub0 = M32(h + 0xc8);
    f_009e0a00_orig(s);
    if (sub0 != M32(h + 0xc8))
    {
        static std::mutex um; static std::map<uint32_t, int> un;
        std::lock_guard<std::mutex> lk(um);
        if (un[actor]++ % 10 == 0)
        {
            char m[200];
            snprintf(m, sizeof m, "[movetrace] %08x   UpdateMovementState from %08x: sub %u -> %u result %d (call %d)\n",
                     M32(actor + 0xc), ret, sub0, M32(h + 0xc8), (int)s.eax, un[actor]);
            fnv_host_log(m);
        }
    }
}
// FNV_MOVE_TRACE event recorders: sub-state (handler +0xc8) in/out; mover functions find the handler at mover +0x24
#define MOVETRACE_MOVER_EVENT(ADDR, KIND)                                                                              \
    void f_##ADDR##_orig(FnvCpu& s);                                                                                   \
    void f_##ADDR(FnvCpu& s)                                                                                           \
    {                                                                                                                  \
        const uint32_t mv = s.ecx, actor = mv ? M32(mv + 0x28) : 0;                                                    \
        if (!movestat::traced_actor(actor)) { f_##ADDR##_orig(s); return; }                                            \
        const uint32_t h = M32(mv + 0x24), a = h ? M32(h + 0xc8) : 9, stop = M8(mv + 0x72);                            \
        f_##ADDR##_orig(s);                                                                                            \
        const uint32_t h2 = M32(mv + 0x24);                                                                            \
        movestat::event(actor, KIND, a, h2 ? M32(h2 + 0xc8) : 9);                                                      \
        if (h2 != h) movestat::event(actor, '!', 0, 0);                                                                \
        (void)stop;                                                                                                    \
    }
#define MOVETRACE_HANDLER_EVENT(ADDR, KIND)                                                                            \
    void f_##ADDR##_orig(FnvCpu& s);                                                                                   \
    void f_##ADDR(FnvCpu& s)                                                                                           \
    {                                                                                                                  \
        const uint32_t h = s.ecx, actor = h ? M32(h + 4) : 0;                                                          \
        if (!movestat::traced_actor(actor)) { f_##ADDR##_orig(s); return; }                                            \
        const uint32_t a = M32(h + 0xc8);                                                                              \
        f_##ADDR##_orig(s);                                                                                            \
        movestat::event(actor, KIND, a, M32(h + 0xc8));                                                                \
    }
void f_009dd150_orig(FnvCpu& s);
void f_009dd150(FnvCpu& s)   // ActorMover::ClearMovementPath (thiscall)
{
    const uint32_t mv = s.ecx, actor = mv ? M32(mv + 0x28) : 0;
    static const bool turnfix = getenv("FNV_TURNFIX") && atoi(getenv("FNV_TURNFIX"));
    if (turnfix && mv && M32(mv + 0x6c) == 4)   // TEST: a turn in progress is not cancelled by the listener's own stop
    {
        uint32_t h = M32(mv + 0x24), hpa = 0, hpk = 0;
        if (h && M32(h + 0xc8) == 6 && movestat::hpu_frame(s.ebp, hpa, hpk) && hpk == 13 && hpa == actor)
        {
            s.esp += 4;   // thiscall, no arguments: plain ret
            return;
        }
    }
    if (!movestat::traced_actor(actor)) { f_009dd150_orig(s); return; }
    const uint32_t ret = M32(s.esp), h = M32(mv + 0x24), a = h ? M32(h + 0xc8) : 9, st0 = M32(mv + 0x6c);
    uint32_t chain[8] = {}; int nc = 0;
    for (uint32_t fp = s.ebp; nc < 8 && fp >= 0x10000u;) { chain[nc++] = M32(fp + 4); uint32_t n = M32(fp); if (n <= fp) break; fp = n; }
    uint32_t hpa = 0, hpk = 0; const bool hp = movestat::hpu_frame(s.ebp, hpa, hpk);
    f_009dd150_orig(s);
    movestat::event(actor, 'C', a, h ? M32(h + 0xc8) : 9);
    if (hp) movestat::case_seen(hpa, 'C', hpk, actor);
    {
        static std::mutex pm; static std::map<uint32_t, int> pn;
        std::lock_guard<std::mutex> lk(pm);
        if (pn[actor]++ % 60 == 0)
        {
            uint32_t proc = hp ? M32(movestat::g_hpu_ebp - 0x12c) : 0, pk = proc ? M32(proc + 0x40) : 0;
            char m[260]; snprintf(m, sizeof m, "[movetrace] %08x   ClearMovementPath issued by HighProcess::Update of %08x case %d%s; "
                                  "process %08x package %08x (form %08x type %u)\n",
                                  M32(actor + 0xc), hp ? M32(hpa + 0xc) : 0, hp ? (int)hpk : -1, hp ? "" : " (not found)", proc, pk,
                                  pk ? M32(pk + 0xc) : 0, pk ? M8(pk + 0x1c) : 0);
            fnv_host_log(m);
        }
    }
    static std::mutex cm; static std::map<uint32_t, int> cn;
    std::lock_guard<std::mutex> lk(cm);
    if (cn[actor]++ % 200 == 0)
    {
        char m[300]; int o = snprintf(m, sizeof m, "[movetrace] %08x   ClearMovementPath eState %u -> %u stop %u, from %08x chain:", M32(actor + 0xc),
                                      st0, M32(mv + 0x6c), M8(mv + 0x72), ret);
        for (int i = 0; i < nc && o < 280; ++i) o += snprintf(m + o, sizeof m - o, " %08x", chain[i]);
        snprintf(m + o, sizeof m - o, "\n");
        fnv_host_log(m);
    }
}
// FNV_MOVE_TRACE: pathing near the Strip gate (same lines as tools/origtrace): PathBuilder::AddNodesFromNavMesh entry,
// TryBuildStraightPath result (from 0x6cc66b), Pathing::CheckLineOfSight results from TryBuildStraightPath's three calls.
// PathingLocation: point +4, navmesh info +0x10, cell +0x18, worldspace +0x1c, triangle +0x24, flags +0x26.
namespace pathb {
bool near_gate(uint32_t loc)
{
    if (loc < 0x10000u) return false;
    const float dx = occ::F(loc + 4) + 255.f, dy = occ::F(loc + 8) - 4502.f;
    return dx * dx + dy * dy < 400.f * 400.f;
}
int locstr(char* b, int n, uint32_t loc)
{
    if (loc < 0x10000u) return snprintf(b, n, "(bad %08x)", loc);
    return snprintf(b, n, "(%.1f %.1f %.1f nm %08x tri %u fl %02x cell %08x ws %08x)", occ::F(loc + 4), occ::F(loc + 8),
                    occ::F(loc + 12), M32(loc + 0x10), M32(loc + 0x24) & 0xffff, M8(loc + 0x26), M32(loc + 0x18), M32(loc + 0x1c));
}
// FNV_MOVE_TRACE: every PathBuilder stage call for 0.5 s after an NPC jump (door travel): entry (this, 3 stack words)
// and result, indented by nesting depth per thread
inline double mono() { timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
std::atomic<double> jump_t{-1e9};
std::atomic<int> lines{0};
thread_local int depth = 0;
bool window() { return movestat::trace() && mono() - jump_t.load() < 0.5 && lines.load() < 400; }
void stage(FnvCpu& s, const char* name, void (*orig)(FnvCpu&))
{
    if (!window()) { ++depth; orig(s); --depth; return; }
    const uint32_t th = s.ecx, a1 = M32(s.esp + 4), a2 = M32(s.esp + 8), a3 = M32(s.esp + 12);
    char b[200];
    snprintf(b, sizeof b, "[pstage] %lx %*s> %s this %08x args %08x %08x %08x\n", (unsigned long)pthread_self() & 0xffff, depth * 2, "",
             name, th, a1, a2, a3);
    fnv_host_log(b); ++lines;
    ++depth; orig(s); --depth;
    snprintf(b, sizeof b, "[pstage] %lx %*s< %s = %08x\n", (unsigned long)pthread_self() & 0xffff, depth * 2, "", name, s.eax);
    fnv_host_log(b); ++lines;
}
}  // namespace pathb
#define PSTAGE(ADDR, NAME)                                                                                             \
    void f_##ADDR##_orig(FnvCpu& s);                                                                                   \
    void f_##ADDR(FnvCpu& s) { pathb::stage(s, NAME, f_##ADDR##_orig); }
PSTAGE(006c8e10, "BuildPath")
PSTAGE(006c8f50, "BuildHighLevelPath")
PSTAGE(006c9170, "UpdateDetailedPath")
PSTAGE(006c94c0, "BuildNavMeshInfoPath")
PSTAGE(006c9fc0, "FindLoadedNodeIndices")
PSTAGE(006ca0e0, "BuildDetailedPath")
PSTAGE(006caa40, "BuildStartPath_6caa40")
PSTAGE(006cac90, "BuildPathFromNavMeshSearchGoal")
PSTAGE(006cb050, "BuildPathToValidNavMeshTriangle")
PSTAGE(006cb4c0, "BuildStraightPathUsingRayCasts")
PSTAGE(006cb950, "BuildNavMeshPathForVirtualNodes")
PSTAGE(006cd8a0, "RunPathSmoother")
PSTAGE(006cdb40, "FindClosestOpenEdge")
PSTAGE(006cde50, "FindEntryPoint")
PSTAGE(006ce2d0, "FindExitPoint")
void f_006cd670_orig(FnvCpu& s);
void f_006cd670(FnvCpu& s)   // PathBuilder::FindPath (thiscall start, goal, bad nodes, nodes, links, first, last)
{
    const uint32_t nd = M32(s.esp + 16), ln = M32(s.esp + 20);
    const bool w = pathb::window();
    pathb::stage(s, "FindPath", f_006cd670_orig);
    if (w) { char b[120]; snprintf(b, sizeof b, "[pstage] FindPath = %u nodes %u links %u\n", s.eax & 0xff, M32(nd + 8), M32(ln + 8)); fnv_host_log(b); }
}
void f_006cc5e0_orig(FnvCpu& s);
void f_006cc5e0(FnvCpu& s)   // PathBuilder::AddNodesFromNavMesh (thiscall start, goal, first, last)
{
    if (movestat::trace() && (pathb::near_gate(M32(s.esp + 4)) || pathb::window()))
    {
        char b[400]; int n = snprintf(b, sizeof b, "[pathb] AddNodesFromNavMesh builder %08x start ", s.ecx);
        n += pathb::locstr(b + n, sizeof b - n, M32(s.esp + 4)); n += snprintf(b + n, sizeof b - n, " goal ");
        n += pathb::locstr(b + n, sizeof b - n, M32(s.esp + 8)); snprintf(b + n, sizeof b - n, "\n");
        fnv_host_log(b);
    }
    pathb::stage(s, "AddNodesFromNavMesh", f_006cc5e0_orig);
}
void f_00696a50_orig(FnvCpu& s);
void f_00696a50(FnvCpu& s)   // NavMesh::FindTriangleForLocation (thiscall point&, filter): FNV_MOVE_TRACE near the Strip gate
{
    const uint32_t nm = s.ecx, pt = M32(s.esp + 4), ret = M32(s.esp);
    const bool show = movestat::trace() && pathb::near_gate(pt - 4);
    f_00696a50_orig(s);
    if (show)
    {
        char b[200]; snprintf(b, sizeof b, "[pathb] FindTriangleForLocation navmesh %08x (form %08x) at %.2f %.2f %.2f from %08x = %u\n", nm,
                              M32(nm + 0xc), occ::F(pt), occ::F(pt + 4), occ::F(pt + 8), ret, s.eax & 0xffff);
        fnv_host_log(b);
    }
}
void f_0069d370_orig(FnvCpu& s);
void f_0069d370(FnvCpu& s)   // NavMeshGrid::GetTriangleData (thiscall point&, list** out): FNV_MOVE_TRACE near the Strip gate
{
    const uint32_t g = s.ecx, pt = M32(s.esp + 4), out = M32(s.esp + 8);
    const bool show = movestat::trace() && pathb::near_gate(pt - 4);
    f_0069d370_orig(s);
    if (show)
    {
        const uint32_t L = M32(out);
        char b[300]; snprintf(b, sizeof b, "[pathb]   GetTriangleData grid %08x n %u cell %.4f %.4f min %.4f %.4f max %.4f %.4f at %.4f %.4f -> list %08x size %u\n",
                              g, M32(g), occ::F(g + 4), occ::F(g + 8), occ::F(g + 0xc), occ::F(g + 0x10), occ::F(g + 0x18), occ::F(g + 0x1c),
                              occ::F(pt), occ::F(pt + 4), L, L >= 0x10000u ? M32(L + 8) : 0);
        fnv_host_log(b);
        const uint32_t base = M32(g + 0x24), n = M32(g);
        int k = snprintf(b, sizeof b, "[pathb]     cell index %d; cell sizes:", L >= base ? (int)((L - base) / 16) : -1);
        for (uint32_t i = 0; i < n * n && i < 16; ++i) k += snprintf(b + k, sizeof b - k, " %u", M32(base + i * 16 + 8));
        snprintf(b + k, sizeof b - k, "\n");
        fnv_host_log(b);
    }
}
void f_00697810_orig(FnvCpu& s);
void f_00697810(FnvCpu& s)   // NavMesh::TestPointOnTriangle (thiscall tri, point&, float* dist, filter): from FindTriangleForLocation near the gate
{
    const uint32_t ret = M32(s.esp), tri = M32(s.esp + 4) & 0xffff, pt = M32(s.esp + 8), dp = M32(s.esp + 12);
    const bool show = ret == 0x00696b68u && movestat::trace() && pathb::near_gate(pt - 4);
    f_00697810_orig(s);
    if (show)
    {
        char b[160]; snprintf(b, sizeof b, "[pathb]   TestPointOnTriangle tri %u = %u dist %.4f\n", tri, s.eax & 0xff, occ::F(dp));
        fnv_host_log(b);
    }
}
void f_006cd1f0_orig(FnvCpu& s);
void f_006cd1f0(FnvCpu& s)   // PathBuilder::TryBuildStraightPath (thiscall start, goal)
{
    const bool show = movestat::trace() && pathb::near_gate(M32(s.esp + 4));
    pathb::stage(s, "TryBuildStraightPath", f_006cd1f0_orig);
    if (show) { char b[80]; snprintf(b, sizeof b, "[pathb] TryBuildStraightPath -> %u\n", s.eax & 0xff); fnv_host_log(b); }
}
void f_006d7350_orig(FnvCpu& s);
void f_006d7350(FnvCpu& s)   // Pathing::CheckLineOfSight (cdecl start, goal, intersection out, filter)
{
    const uint32_t ret = M32(s.esp), st = M32(s.esp + 4), go = M32(s.esp + 8);
    const int k = ret == 0x006cd284u ? 1 : ret == 0x006cd429u ? 2 : ret == 0x006cd4deu ? 3 : 0;
    const bool show = k && movestat::trace() && pathb::near_gate(st);
    char b[400]; int n = 0;
    if (show)
    {   // the locations before the call (the call may resolve their triangles)
        n = snprintf(b, sizeof b, "[pathb] LOS%d -> %%u: ", k);
        n += pathb::locstr(b + n, sizeof b - n, st); n += snprintf(b + n, sizeof b - n, " to "); n += pathb::locstr(b + n, sizeof b - n, go);
    }
    f_006d7350_orig(s);
    if (show)
    {
        char o[460]; snprintf(o, sizeof o, b, s.eax & 0xff);
        int m = (int)strlen(o); m += snprintf(o + m, sizeof o - m, " | after: ");
        m += pathb::locstr(o + m, sizeof o - m, st); m += snprintf(o + m, sizeof o - m, " to "); pathb::locstr(o + m, sizeof o - m, go);
        strncat(o, "\n", sizeof o - strlen(o) - 1);
        fnv_host_log(o);
    }
}
void f_00936a20_orig(FnvCpu& s);
void f_00936a20(FnvCpu& s)   // MobileObject::SayToCallBack (cdecl: ref id, bool succeeded)
{
    if (movestat::trace())
    {
        char m[120]; snprintf(m, sizeof m, "[movetrace] SayToCallBack %08x succeeded %u\n", M32(s.esp + 4), M8(s.esp + 8));
        fnv_host_log(m);
    }
    f_00936a20_orig(s);
}
MOVETRACE_MOVER_EVENT(009dd1c0, 'S')
MOVETRACE_MOVER_EVENT(009dd2d0, 'L')
MOVETRACE_HANDLER_EVENT(009e0470, 'P')
MOVETRACE_HANDLER_EVENT(009e1d50, 'W')
MOVETRACE_HANDLER_EVENT(009e39c0, 'I')
void f_009e7d70_orig(FnvCpu& s);
void f_009e7d70(FnvCpu& s)   // DetailedActorPathHandler::UpdateRotation (thiscall, float): FNV_MOVE_TRACE count
{
    if (movestat::trace() && s.ecx) movestat::count_call(M32(s.ecx + 0x4), 2);
    f_009e7d70_orig(s);
}
void f_0092f260_orig(FnvCpu& s);
void f_0092f260(FnvCpu& s)   // MobileObject::Move (thiscall): FNV_MOVE_STATS
{
    if (!movestat::on()) { f_0092f260_orig(s); return; }
    uint32_t ref = s.ecx, form = ref ? M32(ref + 0xc) : 0, base = ref && M32(ref + 0x20) ? M32(M32(ref + 0x20) + 0xc) : 0;
    uint32_t prev = movestat::cur_form;
    movestat::cur_form = form;
    double t0 = movestat::now_ms();
    f_0092f260_orig(s);
    double dt = movestat::now_ms() - t0;
    movestat::cur_form = prev;
    std::lock_guard<std::mutex> lk(movestat::mx);
    auto& r = movestat::refs[form];
    ++r.moves; r.move_ms += dt; r.base = base;
    if (ref)
    {
        float x = occ::F(ref + 0x30), y = occ::F(ref + 0x34), z = occ::F(ref + 0x38);
        if (!r.have) { r.have = true; r.x0 = r.x = x; r.y0 = r.y = y; r.z0 = r.z = z; }
        if (movestat::first_seen.emplace(form, t0).second)
        {
            static const double start = t0;
            char m[160];
            snprintf(m, sizeof m, "[movestat] new ref %08x base %08x at %.2f s, frame %u, at %.0f %.0f %.0f\n", form, base,
                     (t0 - start) / 1e3, g_present_count, x, y, z);
            fnv_host_log(m);
        }
        float dx = x - r.x, dy = y - r.y;
        float d = sqrtf(dx * dx + dy * dy);
        auto ar = movestat::arrivals.find(form);
        if (ar != movestat::arrivals.end())
        {
            if (d < 500.f) ar->second.path += d;
            if (movestat::trace() && t0 >= ar->second.next_trace && t0 - ar->second.t < 60e3)
            {
                ar->second.next_trace = t0 + 250.0;
                movestat::trace_actor(s, ref, form, (t0 - ar->second.t) / 1e3, x, y);
            }
            float ax = x - ar->second.x, ay = y - ar->second.y;
            if (ax * ax + ay * ay > 210.f * 210.f)
            {
                char m[160];
                snprintf(m, sizeof m, "[movestat] cleared ref %08x after %.2f s, walked %.1f m\n", form,
                         (t0 - ar->second.t) / 1e3, ar->second.path / 70.0);
                fnv_host_log(m);
                movestat::arrivals.erase(ar);
            }
        }
        if (d < 500.f) r.path += d;                 // (a teleport is not walking)
        else
        {
            movestat::arrivals[form] = {t0, x, y, 0.0, t0};
            pathb::jump_t = pathb::mono();
            char m[160];   // a jump (door travel, MoveTo): when and where, for arrival spacing
            snprintf(m, sizeof m, "[movestat] jump ref %08x base %08x frame %u from %.0f %.0f to %.0f %.0f %.0f\n", form, base,
                     g_present_count, r.x, r.y, x, y, z);
            fnv_host_log(m);
        }
        r.x = x; r.y = y; r.z = z;
    }
}

void f_00696cf0_orig(FnvCpu& s);
// NavMesh::FindClosestTriangleForLocation(const NiPoint3* pos, uint16_t* tri, bool* inside) -> bool (thiscall, ret 0xc):
// a linear scan of the navmesh's triangles. Actors that stand still (corpses, idle NPCs) ask the same question for the
// same position every frame (REPCONN basement: 6 ghouls x 7 searches x ~0.16 ms = ~6.6 ms per frame on AI thread 2).
// FNV_NAV_CACHE (default 1): a per-thread cache keyed by the navmesh, its triangle and vertex arrays (data pointer and
// count, so a freed or rebuilt navmesh never matches) and the exact position bits; a hit replays the result.
// FNV_NAV_CACHE=2: also run the original on every hit and count mismatches (validation). 0 = off.
namespace navcache
{
int mode() { static const int v = getenv("FNV_NAV_CACHE") ? atoi(getenv("FNV_NAV_CACHE")) : 1; return v; }
struct Entry { uint32_t nav, tris, ntris, verts, x, y, z; uint16_t tri; uint8_t inside, ret, valid; };
thread_local Entry cache[256];
std::atomic<uint32_t> hits, misses, mismatches;
}

void f_00696cf0(FnvCpu& s)   // NavMesh::FindClosestTriangleForLocation: FNV_NAV_CACHE, FNV_MOVE_STATS
{
    const uint32_t nav = s.ecx, pos = M32(s.esp + 4), tri_out = M32(s.esp + 8), in_out = M32(s.esp + 12);
    const int mode = navcache::mode();
    const bool stats = movestat::on();
    double t0 = stats ? movestat::now_ms() : 0;
    navcache::Entry key{};
    navcache::Entry* e = nullptr;
    if (mode && nav && pos && tri_out && in_out)
    {
        key.nav = nav; key.tris = M32(nav + 0x3c); key.ntris = M32(nav + 0x40); key.verts = M32(nav + 0x2c);
        key.x = M32(pos); key.y = M32(pos + 4); key.z = M32(pos + 8);
        uint32_t h = (key.nav ^ key.x * 2654435761u ^ key.y * 40503u ^ key.z * 2246822519u) * 2654435761u;
        e = &navcache::cache[h >> 24];
        if (e->valid && e->nav == key.nav && e->tris == key.tris && e->ntris == key.ntris && e->verts == key.verts &&
            e->x == key.x && e->y == key.y && e->z == key.z)
        {
            if (mode == 2)
            {
                f_00696cf0_orig(s);
                if ((s.eax & 0xff) != e->ret || M16(tri_out) != e->tri || M8(in_out) != e->inside)
                {
                    navcache::mismatches.fetch_add(1, std::memory_order_relaxed);
                    e->valid = 0;
                }
            }
            else
            {
                M16(tri_out) = e->tri;
                M8(in_out) = e->inside;
                s.eax = (s.eax & ~0xffu) | e->ret;
                s.esp += 16;                                  // ret 0xc
            }
            navcache::hits.fetch_add(1, std::memory_order_relaxed);
            goto done;
        }
    }
    f_00696cf0_orig(s);
    if (e)
    {
        *e = key;
        e->tri = M16(tri_out); e->inside = M8(in_out); e->ret = s.eax & 0xff; e->valid = 1;
        navcache::misses.fetch_add(1, std::memory_order_relaxed);
    }
done:
    if (stats)
    {
        double dt = movestat::now_ms() - t0;
        std::lock_guard<std::mutex> lk(movestat::mx);
        auto& r = movestat::refs[movestat::cur_form];
        ++r.finds; r.find_ms += dt; r.navmesh = nav ? M32(nav + 0xc) : 0;
    }
}

// ---- cell animation throttle (FNV_ANIM_THROTTLE=<Hz>, default 10; 0 = off) ---------------------------------------
// TES::UpdateCellAnimations -> TESObjectCELL::UpdateManagedNodes updates every animated object of the loaded cells each
// frame (REPCONN basement: ~40% of AI thread 2) through BSFadeNode::UpdateSelectedDownwardPass(NiUpdateData*, flags),
// which stores the update's absolute time at +0xc0. Inside that pass, a node that is wholly off-screen or farther than
// FNV_ANIM_FAR units (default 4000) from the camera is updated only once 1/Hz seconds have passed since its own last
// update; controllers run on absolute time, so the next update lands on the right pose. Nodes with a collision object
// (+0x1c: doors, lifts, moving platforms) always update. Counted under FNV_MOVE_STATS.
namespace animthr
{
float interval()
{
    static const float v = [] { float hz = getenv("FNV_ANIM_THROTTLE") ? (float)atof(getenv("FNV_ANIM_THROTTLE")) : 10.f;
                                return hz > 0.f ? 1.f / hz : 0.f; }();
    return v;
}
float far_units() { static const float v = getenv("FNV_ANIM_FAR") ? (float)atof(getenv("FNV_ANIM_FAR")) : 4000.f; return v; }
thread_local int in_cell = 0;
// last time each node was let through (open-addressed by node pointer; races only cost an extra update)
struct Slot { std::atomic<uint32_t> node; std::atomic<float> t; std::atomic<int8_t> coll; };   // coll: -1 unknown, 0/1
Slot table[1 << 14];
float* last_of(uint32_t node)
{
    uint32_t h = (node * 2654435761u) >> 18;
    for (int i = 0; i < 16; ++i)
    {
        Slot& e = table[(h + i) & ((1 << 14) - 1)];
        uint32_t k = e.node.load(std::memory_order_relaxed);
        if (k == node) return reinterpret_cast<float*>(&e.t);
        if (!k) { uint32_t z = 0; if (e.node.compare_exchange_strong(z, node) || z == node) { if (!z) { e.t.store(-1e9f); e.coll.store(-1); } return reinterpret_cast<float*>(&e.t); } }
    }
    return nullptr;   // full: never throttle
}
// Collision that follows the animation. Every NiAVObject has its collision object at +0x1c (bhkNiCollisionObject: world
// object +0x10 -> bhkRefObject's Havok object +0x8 -> hkpEntity motion type byte +0xE8, as hkpEntity::isFixedOrKeyframed
// 0x00c761f0 reads it: 4 keyframed, 5 fixed). A FIXED body never moves with its node, so skipping the node's visual update
// cannot put physics out of step; anything else (keyframed door panels and trap jaws, dynamic parts, or a body that
// cannot be read) means "never throttle". Only NiNode-derived objects have children (array +0xa0, u16 count +0xa6);
// node test: vtable slot 3 (GetAsNiNode) is the "return this" stub 0x006815c0 (geometry has "return null" 0x00acbb70).
int motion_type(uint32_t obj)   // -1 no collision, 0..8 Havok motion type, 99 unreadable
{
    const uint32_t c = M32(obj + 0x1cu);
    if (!c) return -1;
    const uint32_t w = M32(c + 0x10u), hk = w ? M32(w + 0x8u) : 0;
    if (!hk) return 99;
    return M8(hk + 0xe8u);
}
bool subtree_collision(uint32_t node, int depth = 0)   // true = has collision that is not FIXED (never throttle)
{
    if (!node || depth > 12) return depth > 12;
    const int mt = motion_type(node);
    if (mt >= 0 && mt != 5) return true;
    const uint32_t vt = M32(node);
    if (!vt || M32(vt + 0xcu) != 0x006815c0u) return false;
    const uint32_t arr = M32(node + 0xa0u), n = M16(node + 0xa6u);
    if (!arr || n > 512) return false;
    for (uint32_t i = 0; i < n; ++i)
        if (subtree_collision(M32(arr + 4 * i), depth + 1)) return true;
    return false;
}
// FNV_ANIM_LOG: the motion types found in a subtree, for the log
void subtree_types(uint32_t node, uint32_t& mask, int depth = 0)
{
    if (!node || depth > 12) return;
    const int mt = motion_type(node);
    if (mt >= 0) mask |= 1u << (mt > 30 ? 31 : mt);
    const uint32_t vt = M32(node);
    if (!vt || M32(vt + 0xcu) != 0x006815c0u) return;
    const uint32_t arr = M32(node + 0xa0u), n = M16(node + 0xa6u);
    if (!arr || n > 512) return;
    for (uint32_t i = 0; i < n; ++i) subtree_types(M32(arr + 4 * i), mask, depth + 1);
}
bool has_collision(uint32_t node)   // cached per node in its slot
{
    uint32_t h = (node * 2654435761u) >> 18;
    for (int i = 0; i < 16; ++i)
    {
        Slot& e = table[(h + i) & ((1 << 14) - 1)];
        if (e.node.load(std::memory_order_relaxed) == node)
        {
            int8_t c = e.coll.load(std::memory_order_relaxed);
            if (c < 0)
            {
                c = subtree_collision(node) ? 1 : 0;
                e.coll.store(c, std::memory_order_relaxed);
                static const bool lg = getenv("FNV_ANIM_LOG") && atoi(getenv("FNV_ANIM_LOG"));
                static std::atomic<int> logged;
                uint32_t mask = 0;
                if (lg && (subtree_types(node, mask), mask) && logged.fetch_add(1) < 120)
                {
                    uint32_t nm = M32(node + 8);
                    char m[200];
                    snprintf(m, sizeof m, "[anim] %s '%s' collision motion types mask %#x (4 keyframed, 5 fixed, 31 unreadable)\n",
                             c ? "kept" : "throttleable", nm ? (const char*)(uintptr_t)nm : "", mask);
                    fnv_host_log(m);
                }
            }
            return c != 0;
        }
    }
    return true;   // not tracked: treat as collision (never throttle)
}
std::atomic<uint32_t> calls, skipped, abs_bad, coll, nobound, onscreen;
}
namespace levstat { bool exact_offscreen(uint32_t node); }

void f_00551890_orig(FnvCpu& s);
void f_00551890(FnvCpu& s)   // TESObjectCELL::UpdateManagedNodes: marks the pass for FNV_ANIM_THROTTLE
{
    ++animthr::in_cell;
    f_00551890_orig(s);
    --animthr::in_cell;
}

void f_00b4ea20_orig(FnvCpu& s);
void f_00b4ea20(FnvCpu& s)   // BSFadeNode::UpdateSelectedDownwardPass (thiscall, ret 8): FNV_ANIM_THROTTLE
{
    const float iv = animthr::interval();
    if (iv > 0.f && animthr::in_cell)
    {
        const uint32_t node = s.ecx, ud = M32(s.esp + 4);
        animthr::calls.fetch_add(1, std::memory_order_relaxed);
        if (node && M32(node + 0x1cu)) animthr::coll.fetch_add(1, std::memory_order_relaxed);
        if (node && !M32(node + 0x20u)) animthr::nobound.fetch_add(1, std::memory_order_relaxed);
        float* lastp = node && ud ? animthr::last_of(node) : nullptr;
        if (lastp && animthr::has_collision(node)) animthr::coll.fetch_add(1, std::memory_order_relaxed);
        if (lastp && !animthr::has_collision(node))
        {
            const float now = occ::F(ud);
            const float last = lastp ? *lastp : -1e9f;
            if (!(now > 1.f) || now < last) { animthr::abs_bad.fetch_add(1, std::memory_order_relaxed); if (lastp) *lastp = now; }   // not absolute time / reset
            else if (now - last < iv)
            {
                bool cull = levstat::exact_offscreen(node);
                if (!cull)
                {
                    const uint32_t b = M32(node + 0x20u), cam = partcull::cam;   // main camera world position +0x8c
                    if (b && cam)
                    {
                        float dx = occ::F(b) - occ::F(cam + 0x8cu), dy = occ::F(b + 4) - occ::F(cam + 0x90u),
                              dz = occ::F(b + 8) - occ::F(cam + 0x94u);
                        cull = sqrtf(dx * dx + dy * dy + dz * dz) - occ::F(b + 12) > animthr::far_units();
                    }
                }
                if (!cull) animthr::onscreen.fetch_add(1, std::memory_order_relaxed);
                if (cull)
                {
                    static const bool lg = getenv("FNV_ANIM_LOG") && atoi(getenv("FNV_ANIM_LOG"));
                    if (lg)   // FNV_ANIM_LOG=1: name each distinct throttled node once (up to 80)
                    {
                        static std::mutex mx; static std::map<uint32_t, int> seen;
                        std::lock_guard<std::mutex> lk(mx);
                        if (seen.size() < 80 && seen.emplace(node, 1).second)
                        {
                            uint32_t nm = M32(node + 8), vt = M32(node), par = M32(node + 0x18);
                            char m[200];
                            snprintf(m, sizeof m, "[anim] throttled %08x '%s' vtable %08x parent %08x '%s'\n", node,
                                     nm ? (const char*)(uintptr_t)nm : "", vt, par, par && M32(par + 8) ? (const char*)(uintptr_t)M32(par + 8) : "");
                            fnv_host_log(m);
                        }
                    }
                    animthr::skipped.fetch_add(1, std::memory_order_relaxed);
                    s.esp += 12;                              // ret 8
                    return;
                }
            }
        }
    }
    if (iv > 0.f && animthr::in_cell && s.ecx && M32(s.esp + 4))
        if (float* lastp = animthr::last_of(s.ecx)) *lastp = occ::F(M32(s.esp + 4));
    f_00b4ea20_orig(s);
}

// ---- NPC pose throttle (FNV_POSE_THROTTLE=<Hz>, 0 = off; the Skyrim pose throttle's idea) ----------------------------
// Actor::UpdateAnimationMovement -> UpdateMovementNoWorldUpdate (0x004939d0, thiscall(Animation*), arg Actor*, ret 4)
// -> UpdateControls (0x004f0040, thiscall(root NiObjectNET*), arg float time, ret 4; called at 0x00493b57) runs the
// actor's controllers: the NiControllerManager blends its sequences into the bone local transforms (and the root
// motion). The time is the animation's own absolute clock (Animation+0xd0, advanced by the frame delta), so when a
// frame is skipped the next update samples the pose at the right time and the sequence's accumulated root motion covers
// the whole interval. Only this pose sampling is skipped: the skeleton / scene-graph update, collision, ragdoll and hit
// bodies still run every frame on the held local pose (the earlier NPC throttles skipped UpdateQueuedScenegraph and
// crashed: docs/levers.md). Throttled: not the player, not in combat (Actor+0x104), alive (life state +0x108 == 0),
// and wholly off-screen or farther than FNV_POSE_FAR units (default 2500) from the camera; at most FNV_POSE_THROTTLE
// updates a second (default 0 = off). FNV_POSE_LOG=1: counters every 2048 sampled calls.
namespace posethr
{
float interval()
{
    static const float v = [] { float hz = getenv("FNV_POSE_THROTTLE") ? (float)atof(getenv("FNV_POSE_THROTTLE")) : 0.f;
                                return hz > 0.f ? 1.f / hz : 0.f; }();
    return v;
}
float far_units() { static const float v = getenv("FNV_POSE_FAR") ? (float)atof(getenv("FNV_POSE_FAR")) : 2500.f; return v; }
thread_local uint32_t cur_actor = 0;
struct Slot { std::atomic<uint32_t> node; std::atomic<float> t; };
Slot table[1 << 12];
float* last_of(uint32_t node)
{
    uint32_t h = (node * 2654435761u) >> 20;
    for (int i = 0; i < 16; ++i)
    {
        Slot& e = table[(h + i) & ((1 << 12) - 1)];
        uint32_t k = e.node.load(std::memory_order_relaxed);
        if (k == node) return reinterpret_cast<float*>(&e.t);
        if (!k) { uint32_t z = 0; if (e.node.compare_exchange_strong(z, node) || z == node) { if (!z) e.t.store(-1e9f); return reinterpret_cast<float*>(&e.t); } }
    }
    return nullptr;   // full: never throttle
}
std::atomic<uint32_t> calls, eligible, skipped, offscr;
}

void f_004939d0_orig(FnvCpu& s);
void f_004939d0(FnvCpu& s)   // Animation::UpdateMovementNoWorldUpdate (thiscall, arg Actor*, ret 4): the actor for FNV_POSE_THROTTLE
{
    const uint32_t prev = posethr::cur_actor;
    posethr::cur_actor = M32(s.esp + 4);
    f_004939d0_orig(s);
    posethr::cur_actor = prev;
}

void f_004f0040_orig(FnvCpu& s);
void f_004f0040(FnvCpu& s)   // UpdateControls (thiscall(root), arg float absolute time, ret 4): FNV_POSE_THROTTLE
{
    const float iv = posethr::interval();
    const uint32_t actor = posethr::cur_actor, node = s.ecx;
    if (iv > 0.f && actor && node && M32(s.esp) == 0x00493b5cu)
    {
        const uint32_t n = posethr::calls.fetch_add(1, std::memory_order_relaxed);
        if (actor != M32(0x011dea3cu) && !M8(actor + 0x104u) && M32(actor + 0x108u) == 0)
        {
            if (float* lastp = posethr::last_of(node))
            {
                posethr::eligible.fetch_add(1, std::memory_order_relaxed);
                const float now = occ::F(s.esp + 4), last = *lastp;
                if (now >= last && now - last < iv)
                {
                    bool cut = levstat::exact_offscreen(node);
                    if (cut) posethr::offscr.fetch_add(1, std::memory_order_relaxed);
                    const uint32_t cam = partcull::cam;   // main camera world position +0x8c; the root's world translate +0x8c
                    if (!cut && cam)
                    {
                        const float dx = occ::F(node + 0x8cu) - occ::F(cam + 0x8cu), dy = occ::F(node + 0x90u) - occ::F(cam + 0x90u),
                                    dz = occ::F(node + 0x94u) - occ::F(cam + 0x94u);
                        cut = dx * dx + dy * dy + dz * dz > posethr::far_units() * posethr::far_units();
                    }
                    if (cut)
                    {
                        posethr::skipped.fetch_add(1, std::memory_order_relaxed);
                        s.esp += 8;   // ret 4: the bones keep the pose of the last sampled frame
                        return;
                    }
                }
                *lastp = now;
            }
        }
        static const bool lg = getenv("FNV_POSE_LOG") && atoi(getenv("FNV_POSE_LOG"));
        if (lg && (n & 2047) == 2047)
        {
            char m[200];
            snprintf(m, sizeof m, "[anim] pose throttle: %u calls, %u eligible, %u skipped (%u off-screen)\n", n + 1,
                     posethr::eligible.load(), posethr::skipped.load(), posethr::offscr.load());
            fnv_host_log(m);
        }
    }
    f_004f0040_orig(s);
}

void pal_d3d9_occ_mark();   // pal_d3d9.cpp
// BSShaderAccumulator::SortAlphaPasses (fastcall, accumulator in ecx, camera at +0x8): called by
// FinishAccumulating_Standard_PreResolveDepth after the opaque groups, blended decals and fixed groups, right before
// the sorted transparent passes. For the main camera it marks that point in the command stream (OP_OCC_MARK) so the
// renderer takes the occlusion depth map there: glass and other blended surfaces that write depth no longer occlude.
void f_00b63a50_orig(FnvCpu& s);
void f_00b63a50(FnvCpu& s)
{
    const uint32_t sg = M32(0x011deb7cu), mcam = sg ? M32(sg + 0xac) : 0;
    if (g_pal_occlusion && s.ecx && mcam && M32(s.ecx + 8) == mcam) pal_d3d9_occ_mark();
    f_00b63a50_orig(s);
}

// Draw-distance fog (FNV_DD_FOG: 1 = the Strip's Low draw distance only (default), 2 = any port draw distance, 0 = off).
// BSFogProperty::SetDistance (0x005bf9a0, thiscall (start, end), ret 8: start at +0x2c, end at +0x30) is called by
// Atmosphere::Update every frame with the weather's fog. While a port draw distance culls objects (the Strip Low
// setting: 3000 units), the fog is pulled in to end before that distance, so objects reach the full fog color before
// they are culled and do not pop (interiors already use short cell fog the same way). Fractions of the distance:
// FNV_DD_FOG_START (default 0.45) and FNV_DD_FOG_END (default 0.8: the shader fog may use view depth, which is shorter
// than the culling's radial distance toward the screen edges). Never pushes the weather's own fog farther out.
void f_005bf9a0_orig(FnvCpu& s);
void f_005bf9a0(FnvCpu& s)
{
    static const int mode = getenv("FNV_DD_FOG") ? atoi(getenv("FNV_DD_FOG")) : 1;
    static const float fs = getenv("FNV_DD_FOG_START") ? (float)atof(getenv("FNV_DD_FOG_START")) : 0.45f;
    static const float fe = getenv("FNV_DD_FOG_END") ? (float)atof(getenv("FNV_DD_FOG_END")) : 0.8f;
    static const bool lg = getenv("FNV_DD_FOG_LOG") && atoi(getenv("FNV_DD_FOG_LOG"));
    float dd = 0.f;
    if (mode == 1 && drawdist::in_strip() && drawdist::effective() != drawdist::dist()) dd = drawdist::effective();   // Strip Low
    else if (mode == 2) dd = drawdist::effective();
    const float start = occ::F(s.esp + 4), end = occ::F(s.esp + 8);
    float ns = start, ne = end;
    if (dd > 0.f && end > dd * fe)
    {
        ne = dd * fe;
        ns = std::min(start, dd * fs);
        { uint32_t v; memcpy(&v, &ns, 4); M32(s.esp + 4) = v; }
        { uint32_t v; memcpy(&v, &ne, 4); M32(s.esp + 8) = v; }
    }
    if (lg)
    {
        static uint32_t last;
        if (g_present_count - last >= 300)
        {
            last = g_present_count;
            char m[160];
            snprintf(m, sizeof m, "[fog] fog %08x weather %.0f..%.0f -> %.0f..%.0f (draw distance %.0f)\n", s.ecx, start, end, ns, ne, dd);
            fnv_host_log(m);
        }
    }
    f_005bf9a0_orig(s);
}

static bool obj_dump_frame(uint32_t frame);
void packdiag_mark(const char* what, uint32_t a);
void packmt_dispatch(FnvCpu& s);
void f_00c4f070_orig(FnvCpu& s);
// ---- parallel culling (FNV_PCULL=<threads incl. the game thread>, default 0 = off since 2026-12-16 (was 2); FNV_PCULL_DEPTH, FNV_PCULL_LOG)
// The main culling pass (BSCullingProcess, 0x00c4f070 -> scene Cull -> Process 0x00c4ee90 per object -> OnVisible)
// appends every visible geometry straight to the shader accumulator (AppendVirtual 0x00c4f1d0 -> RegisterObject); on the
// Strip it is ~16% of the game thread, ~4.5% of that the registration. Design (2026-12-15, decomp-checked):
//  - the game thread walks the pass as usual down to ObjectLODRoot (the loaded cells, under the shadow scene node);
//    inside it, objects FNV_PCULL_DEPTH levels below (default 2: the objects / sub-nodes of each cell) are recorded as
//    work items instead of processed, and geometry appended on the way is recorded too (the walk order: `seq`);
//  - after ObjectLODRoot, the items are culled on copies of the culler (0x160 bytes) by n-1 worker guest threads plus
//    the game thread (an atomic item counter); every append from a copy goes to that thread's list instead of the
//    accumulator;
//  - only OnVisible implementations checked safe run on the copies: NiNode 0x00a5dbe0 (children), NiGeometry 0x00a7fd90
//    (Append), BSMultiBoundNode 0x00c46f60 (its own bound + the copy's cull mode), BSFadeNode 0x00b4e490 when its
//    reference (+0xCC) is not an actor (form type +4: 0x3B/0x3C): the actor branch calls actor code and opens an alpha
//    group on the global accumulator (RenderBound ... DispatchBatchRenderer around its children). Anything else
//    (face nodes, particles, unknown classes) is recorded as a game-thread task (with the copy's cull mode);
//  - the game thread then replays `seq` in order: geometry -> RegisterObject on the real culler, items -> their list
//    (geometry registered, tasks processed on the real culler, appending directly). Registration order = serial order.
// Workers are guest threads (fnv_host_guest_thread_cpu: own TEB, stack, TLS). The previous version (FNV_PAR_CULL,
// visible-set only) never engaged: the main pass has no visible set.
#include "pal.h"
void f_00c4ee90(FnvCpu& s);
void f_00c4f1d0_orig(FnvCpu& s);
FnvCpu* fnv_host_guest_thread_cpu(uint32_t stack_size) __attribute__((weak));
void f_0043d450(FnvCpu& s);
void f_00b63500(FnvCpu& s);
void f_00b63090(FnvCpu& s);
void f_00a5dbe0(FnvCpu& s);
namespace parcul
{
int nthreads = [] { const char* e = getenv("FNV_PCULL"); int n = e ? atoi(e) : 3; return n > 8 ? 8 : n; }();   // default 3 (game thread + 2 workers; user request 2026-12-17, with rooms and heads); 0 off
int depth = [] { const char* e = getenv("FNV_PCULL_DEPTH"); int d = e ? atoi(e) : 2; return d < 1 ? 1 : d > 8 ? 8 : d; }();
const bool slog = getenv("FNV_PCULL_LOG") != nullptr;
uint64_t st_sess_n = 0, st_sess_ns = 0, st_sess_par_ns = 0, st_reg = 0, st_face_reg = 0, st_face_n = 0;
int in_face = 0;   // st_reg: geometry registered on the main culler (FNV_PCULL_LOG)
constexpr uint32_t kVisNode = 0x00a5dbe0u, kVisGeom = 0x00a7fd90u, kVisMulti = 0x00c46f60u, kVisFade = 0x00b4e490u;
constexpr uint64_t kTask = 1ull << 32;
// FaceGen nodes (BSFaceGenNiNode::OnVisible 0x00663ae0: accumulator RenderBound(world bound) 0x00b63500, NiNode::OnVisible,
// DispatchBatchRenderer 0x00b63090, both only when the accumulator's mode +0x19C is 0) on a worker: the subtree is culled
// there between two markers, the replay makes the two accumulator calls in order (FNV_PCULL_FACES, default 1)
constexpr uint64_t kFace = 1ull << 33, kFaceEnd = 1ull << 34;
const bool faces = [] { const char* e = getenv("FNV_PCULL_FACES"); return !e || atoi(e) != 0; }();
constexpr uint32_t kVisFace = 0x00663ae0u;
struct alignas(64) W                    // a cache line each: every recorded append writes out's end pointer
{
    uint32_t clone = 0;                 // this participant's copy of the culler
    FnvCpu* cpu = nullptr;              // workers: their guest thread; id 0: the game thread's live state, per pass
    std::vector<uint64_t> out;          // geometry, or kTask | mode << 40 | object
    uint64_t busy_ns = 0, nitems = 0, max_item_ns = 0;   // FNV_PCULL_LOG: this thread's share
};
W wk[8];
int nwk = 0;                            // participants 0..nwk-1, 0 = the game thread
uint32_t culler = 0, olr = 0;           // set while a main pass runs
bool deferring = false, split_done = false;
struct Item { uint32_t obj, mode; int w; uint32_t start, count, rm = ~0u; };
// items stream to the workers while the game thread walks (published = how many are complete); fixed capacity, so no
// reallocation under the workers' feet (past it, objects are simply culled on the game thread)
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
uint64_t st_items = 0, st_tasks = 0, st_geoms = 0, st_frames = 0, st_ns = 0, st_par_ns = 0, st_task_ns = 0;
uint64_t st_pass_ns = 0, st_pass_n = 0, st_pass_frames = 0, st_pass_split_ns = 0, st_pass_split_n = 0;   // FNV_PCULL_LOG: main-camera passes (0x00c4f070)
int clone_id(uint32_t ecx)
{
    for (int i = 0; i < nwk; ++i) if (wk[i].clone == ecx) return i;
    return -1;
}
bool is_clone(uint32_t ecx) { return culler && clone_id(ecx) >= 0; }
// Actor fade nodes (FNV_PCULL_ACTORS, default 1): BSFadeNode::OnVisible asks the linked-actor alpha callback (0x0086a050:
// ref = node +0xCC, IsActor, then the actor's vtable +0x420 = 0x008c47f0: process +0x68, 1.0 when the process's +0x28 is
// set, else the float at process +0x2B0) - plain reads. Only an alpha strictly between 0 and 1 opens an alpha group on the
// global accumulator (RenderBound ... DispatchBatchRenderer); any other value culls exactly like a non-actor fade node.
// So an actor's fade node runs on a worker unless it is partly transparent or its class has another alpha function.
const bool actors = [] { const char* e = getenv("FNV_PCULL_ACTORS"); return !e || atoi(e) != 0; }();
uint32_t st_task_kind[4];               // FNV_PCULL_LOG: tasks by kind: 0 actor fade, 1 other class, 2 partial alpha, 3 unknown alpha fn
bool worker_safe(uint32_t o, int* kind = nullptr)
{
    uint32_t ov = M32(M32(o) + 0xd4);
    if (ov == kVisGeom || ov == kVisNode || ov == kVisMulti) return true;
    if (ov == kVisFace && faces) return true;
    if (ov == kVisFade)
    {
        uint32_t ref = M32(o + 0xcc);
        if (!ref) return true;
        uint8_t t = M8(ref + 4);
        if (t != 0x3b && t != 0x3c) return true;
        if (!actors) { if (kind) *kind = 0; return false; }
        if (M32(M32(ref) + 0x420) != 0x008c47f0u) { if (kind) *kind = 3; return false; }
        uint32_t proc = M32(ref + 0x68);
        float a = 1.f;
        if (proc && !M32(proc + 0x28)) a = occ::F(proc + 0x2b0);
        if (a > 0.f && a < 1.f) { if (kind) *kind = 2; return false; }
        return true;
    }
    if (kind) *kind = 1;
    return false;
}
// Adaptive split (FNV_PCULL_SPLIT=<children>, default 0 = off): an item that is a plain NiNode with at least that many
// children (a cell's static node can hold most of the visible objects: one item took 6 ms while the threads' whole share
// was 3-4 ms) is not handed out; the game thread culls it (bound test + OnVisible, cheap) and its children become the
// items instead, recursively. Order is kept: the children are recorded in the walk order where the node would have been.
const uint32_t split_kids = [] { const char* e = getenv("FNV_PCULL_SPLIT"); return e ? (uint32_t)atoi(e) : 0u; }();   // default off: slower than plain items (H700 A/B 2026-12-17)
std::vector<uint32_t> expanded;         // nodes split this pass (the game thread walks them)
uint64_t st_expanded = 0;
// Interior rooms (FNV_PCULL_ROOMS, default 1; FNV_PCULL_ROOM_MIN children, default 16): indoors ShadowSceneNode::OnVisible
// (0x00b5f9b0) walks the portal graph's rooms (BSMultiBoundRoom::OnVisible 0x00c39890: the room's compound frustum into
// the culler +0xC0, its cull mode into +0x90, then Cull each child), then each room's lights, then the scene node's
// children from index 4 (particles, grass). Process (0x00c4ee90) tests objects against the frustum and saves/restores its
// active-plane state around each object, so that state lives in the frustum: every participant gets its own copy per
// room (BSCompoundFrustum, 0xA4 bytes; TreeEntry array of 100 bytes at +0x08, count +0x10, used +0x24; root entry inline
// at +0x30; the decision nodes at +0x18 are only read). One session per pass (workers woken once): Process(ShadowSceneNode)
// runs deferring, the rooms' children become items (with their room's slot), everything else (lights, particles) runs
// live on the game thread with its registrations recorded in order; one join and replay at the end.
const bool rooms_on = [] { const char* e = getenv("FNV_PCULL_ROOMS"); return !e || atoi(e) != 0; }();
const uint32_t room_min = [] { const char* e = getenv("FNV_PCULL_ROOM_MIN"); return e ? (uint32_t)atoi(e) : 16u; }();
constexpr uint32_t kCfPool = 1u << 19;  // per participant, frustum copies of one pass
constexpr uint32_t kNoRoom = ~0u;
struct RoomSlot { uint32_t ctrl; uint32_t copy[8]; };
std::vector<RoomSlot> rslots;
uint32_t cfpool[8], cfused = 0;
uint32_t ssn_split = 0;                 // the interior ShadowSceneNode of this pass (0: none)
bool session = false;
uint32_t room = 0, room_slot = kNoRoom; // the room whose OnVisible runs, its slot (kNoRoom: culled live)
uint64_t st_room_n = 0, st_room_items = 0, st_room_skip = 0, st_room_ns = 0, st_room_replay_ns = 0, st_room_tasks = 0, st_room_geoms = 0, st_room_task_ns = 0;
bool is_item(uint32_t o)
{
    if (session) return room && room_slot != kNoRoom && M32(o + 0x18) == room;
    uint32_t parent = M32(o + 0x18);
    bool cand = false;
    if (parent && std::find(expanded.begin(), expanded.end(), parent) != expanded.end()) cand = true;
    else
    {
        uint32_t p = o;
        for (int i = 0; i < depth; ++i) { p = M32(p + 0x18); if (!p) return false; }
        cand = p == olr;
    }
    if (!cand) return false;
    if (split_kids && M32(M32(o) + 0xd4) == kVisNode && M16(o + 0xa6) >= split_kids && expanded.size() < 4096)
    {
        expanded.push_back(o);
        ++st_expanded;
        return false;                   // walked here; its children are the items
    }
    return true;
}
void call_process(FnvCpu& c, uint32_t ecx, uint32_t obj)
{
    c.esp -= 8; M32(c.esp) = 0; M32(c.esp + 4) = obj; c.ecx = ecx;
    f_00c4ee90(c);                      // thiscall(object), ret 4
}
std::vector<uint32_t> face_modes;
bool face_modes_empty() { return face_modes.empty(); }
void face_marker(FnvCpu& c, uint64_t x, std::vector<uint32_t>& modes)
{
    uint32_t ac = M32(culler + 0xc4);
    if (!(x & kFaceEnd))
    {
        uint32_t mode = ac ? M32(ac + 0x19c) : 1;
        modes.push_back(mode);
        if (mode) return;
        c.esp -= 8; M32(c.esp) = 0; M32(c.esp + 4) = 0; c.ecx = (uint32_t)x;
        f_0043d450(c);                  // thiscall(0), ret 4: the node's world bound
        uint32_t bound = c.eax;
        c.esp -= 8; M32(c.esp) = 0; M32(c.esp + 4) = bound; c.ecx = ac;
        f_00b63500(c);                  // RenderBound(bound), ret 4
        return;
    }
    uint32_t mode = modes.empty() ? 1 : modes.back();
    if (!modes.empty()) modes.pop_back();
    if (mode) return;
    c.esp -= 4; M32(c.esp) = 0; c.ecx = ac;
    f_00b63090(c);                      // DispatchBatchRenderer
}
void call_append(FnvCpu& c, uint32_t ecx, uint32_t geom)
{
    if (slog) { ++st_reg; if (in_face || !face_modes_empty()) ++st_face_reg; }
    c.esp -= 8; M32(c.esp) = 0; M32(c.esp + 4) = geom; c.ecx = ecx;
    f_00c4f1d0_orig(c);                 // thiscall(geometry), ret 4: RegisterObject on the accumulator
}
void work(int id)
{
    W& w = wk[id];
    for (;;)
    {
        uint32_t i = next_item.fetch_add(1, std::memory_order_relaxed);
        for (;;)                        // wait for item i to be published, or for the walk to end without it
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
        if (slog)
        {
            uint64_t ns = (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - a).count();
            w.busy_ns += ns; ++w.nitems; if (ns > w.max_item_ns) w.max_item_ns = ns;
        }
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
    static int state = 0;               // 0 untried, 1 ready, 2 unavailable
    if (state) return state == 1;
    state = 2;
    if (nthreads < 1 || !fnv_host_guest_thread_cpu) return false;   // 1: the split and replay on the game thread alone (timing)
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
// the main pass is starting: engage when the culler appends virtually (no visible set), cull mode 0, no compound frustum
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
        if (!ssn || M32(ssn) != 0x010adcf8u) continue;            // ShadowSceneNode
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
        if (ssn && M32(ssn) == 0x010adcf8u && M32(ssn + 0x1e0) && !M8(ssn + 0x1dc)) { ssn_split = ssn; break; }
    }
    if (!olr && !ssn_split) return;
    culler = c;
    nitems = 0; seq.clear(); expanded.clear();
    published.store(0, std::memory_order_relaxed);
    walk_done.store(false, std::memory_order_relaxed);
    next_item.store(0, std::memory_order_relaxed);
    for (int i = 0; i < nwk; ++i) wk[i].out.clear();
    woken = false;
}
// wake the workers when the split starts (ObjectLODRoot reached), not at the pass start: they wait yielding for items,
// and in passes that never split (interiors: the portal graph culls the rooms, ObjectLODRoot is never processed) they
// spun for the whole pass on two cores, slowing the renderer thread (Ultra-Luxe 18.95 -> 18.5 fps, 2026-12-17)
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
void cull_body(FnvCpu& s);
// the recorded results in walk order on the game thread: geometry registered on the real culler, tasks culled by it
// (with the cull mode their worker saw)
void replay(FnvCpu& s, uint64_t& tasks, uint64_t& geoms)
{
    face_modes.clear();
    for (uint64_t e : seq)
    {
        if (!(e & kTask)) { call_append(s, culler, (uint32_t)e); ++geoms; continue; }
        const Item& it = items[(uint32_t)e];
        const W& w = wk[it.w];
        for (uint32_t j = it.start; j < it.start + it.count; ++j)
        {
            uint64_t x = w.out[j];
            if (x & kFace)
            {
                if (slog && !(x & kFaceEnd)) ++st_face_n;
                face_marker(s, x, face_modes);
                continue;
            }
            if (x & kTask)
            {
                uint32_t m0 = M32(culler + 0x90), c0 = M32(culler + 0xc0);
                M32(culler + 0x90) = (uint32_t)(x >> 40) & 0xff;
                if (it.rm != kNoRoom) M32(culler + 0xc0) = rslots[it.rm].ctrl;
                auto ta = slog ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
                call_process(s, culler, (uint32_t)x);
                if (slog) st_task_ns += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - ta).count();
                M32(culler + 0x90) = m0; M32(culler + 0xc0) = c0;
                ++tasks;
            }
            else { call_append(s, culler, (uint32_t)x); ++geoms; }
        }
    }
}
// a room's OnVisible inside the session: its children become items once its frustum is in the culler (room_open)
bool room_eligible(uint32_t r, uint32_t c)
{
    return session && c == culler && !room && M16(r + 0xa6) >= room_min;
}
// the room's first child reached Process: the room's mode and frustum are in the culler now; copy the frustum for
// every participant. Too large for the pool: the room is culled live on the game thread (room_slot stays kNoRoom).
void room_open()
{
    uint32_t ctrl = M32(culler + 0xc0), n = 0, need = 0;
    if (ctrl)
    {
        n = M32(ctrl + 0x10);
        uint32_t u = M32(ctrl + 0x24) + 1;
        if (u > n) n = u;
        need = (0xa4 + n * 100 + 63) & ~63u;
        if (n > 4096 || (n && !M32(ctrl + 8)) || cfused + need > kCfPool || rslots.size() >= 256) { room = 0; ++st_room_skip; return; }
    }
    RoomSlot rs{ ctrl, {} };
    for (int i = 0; i < nwk && ctrl; ++i)
    {
        uint32_t d = cfpool[i] + cfused;
        memcpy((void*)(uintptr_t)d, (void*)(uintptr_t)ctrl, 0xa4);
        if (n)
        {
            memcpy((void*)(uintptr_t)(d + 0xa4), (void*)(uintptr_t)M32(ctrl + 8), n * 100);
            M32(d + 8) = d + 0xa4;
        }
        rs.copy[i] = d;
    }
    cfused += need;
    room_slot = (uint32_t)rslots.size();
    rslots.push_back(rs);
    ++st_room_n;
}
// Process(interior ShadowSceneNode) on the main culler: the whole portal-graph walk as one parallel session
void run_session(FnvCpu& s)
{
    auto t0 = slog ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    split_done = true;
    rslots.clear(); cfused = 0; room = 0; room_slot = kNoRoom;
    for (int i = 0; i < nwk; ++i) memcpy((void*)(uintptr_t)wk[i].clone, (void*)(uintptr_t)culler, 0x160);
    wake();
    session = deferring = true;
    cull_body(s);                       // ShadowSceneNode: rooms (children deferred), lights and particles live; pops the argument
    session = deferring = false;
    room = 0; room_slot = kNoRoom;
    FnvCpu saved = s;
    auto t1 = slog ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    walk_done.store(true, std::memory_order_release);
    wk[0].cpu = &s;
    work(0);
    join();
    auto t2 = slog ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    uint64_t tasks = 0, geoms = 0, task_ns0 = st_task_ns;
    replay(s, tasks, geoms);
    s = saved;
    if (slog)
    {
        auto t3 = std::chrono::steady_clock::now();
        auto ns = [](auto a, auto b) { return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(b - a).count(); };
        st_room_tasks += tasks; st_room_geoms += geoms; st_room_task_ns += st_task_ns - task_ns0; st_task_ns = task_ns0;
        st_room_replay_ns += ns(t2, t3); st_sess_par_ns += ns(t1, t2); st_sess_ns += ns(t0, t3); ++st_sess_n; st_room_items += nitems;
    }
}
// Process(ObjectLODRoot) on the main culler: walk it recording items, cull the items in parallel, replay in order
void split(FnvCpu& s)
{
    auto t0 = std::chrono::steady_clock::now();
    split_done = true;
    for (int i = 0; i < nwk; ++i)       // the copies: camera and frustum are set (Process did it before the scene)
        memcpy((void*)(uintptr_t)wk[i].clone, (void*)(uintptr_t)culler, 0x160);
    wake();
    deferring = true;
    cull_body(s);                       // the bound test + OnVisible walk, publishing items; pops the argument
    deferring = false;
    FnvCpu saved = s;
    auto t1 = std::chrono::steady_clock::now();
    walk_done.store(true, std::memory_order_release);
    wk[0].cpu = &s;
    work(0);                            // the game thread takes what is left
    join();
    auto t2 = std::chrono::steady_clock::now();
    uint64_t tasks = 0, geoms = 0;
    replay(s, tasks, geoms);
    s = saved;
    auto t3 = std::chrono::steady_clock::now();
    if (slog)
    {
        st_items += nitems; st_tasks += tasks; st_geoms += geoms; ++st_frames;
        st_ns += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(t3 - t0).count();
        st_par_ns += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(t2 - t1).count();
        if (st_frames == 300)
        {
            char b[400];
            snprintf(b, sizeof b, "[pcull] per frame: %.0f items, %.0f geometries registered, %.1f game-thread tasks (%.2f ms; actor %.1f other %.1f "
                     "partial-alpha %.1f unknown %.1f); ObjectLODRoot %.2f ms (after the walk %.2f ms)\n",
                     st_items / 300.0, st_geoms / 300.0, st_tasks / 300.0, st_task_ns / 300e6, st_task_kind[0] / 300.0, st_task_kind[1] / 300.0,
                     st_task_kind[2] / 300.0, st_task_kind[3] / 300.0, st_ns / 300e6, st_par_ns / 300e6);
            fnv_host_log(b);
            snprintf(b, sizeof b, "[pcull]   %.1f nodes split further per frame (FNV_PCULL_SPLIT %u)\n", st_expanded / 300.0, split_kids);
            st_expanded = 0;
            for (uint32_t& k : st_task_kind) k = 0;
            fnv_host_log(b);
            int len = snprintf(b, sizeof b, "[pcull]   per thread (ms busy / items / slowest item ms):");
            for (int i = 0; i < nwk && len < (int)sizeof b - 40; ++i)
            {
                len += snprintf(b + len, sizeof b - len, " %.2f/%.0f/%.2f", wk[i].busy_ns / 300e6, wk[i].nitems / 300.0, wk[i].max_item_ns / 1e6);
                wk[i].busy_ns = wk[i].nitems = wk[i].max_item_ns = 0;
            }
            snprintf(b + len, sizeof b - len, "\n");
            fnv_host_log(b);
            st_items = st_tasks = st_geoms = st_frames = st_ns = st_par_ns = st_task_ns = 0;
        }
    }
}
}  // namespace parcul

// ---- FNV_PCULL_DIAG=1: what the main culling pass touches (parallel culling safety review) -------------------------
// Every 300 frames on the main pass: the culler's cull mode (+0x90), +0x8c, compound frustum (+0xC0, empty when its
// +0x28 is 0) and accumulator (+0xC4); the top three levels of the scene tree with child counts; then a histogram of
// the classes (vtables) BSCullingProcess::Process 0x00c4ee90 sees, with each class's OnVisible (vtable +0xD4) -- the
// callbacks a parallel walk would run on worker threads.
namespace pcdiag {
const bool on = getenv("FNV_PCULL_DIAG") && atoi(getenv("FNV_PCULL_DIAG"));
uint32_t proc = 0, arrvt = 0;           // arrvt: the NiNode child array's vtable (+0x9C), read from the scene root
std::unordered_map<uint32_t, uint32_t> hist;
void tree(uint32_t n, int depth)
{
    if (!n || depth > 3) return;
    uint32_t vt = M32(n), nm = M32(n + 8), kids = 0, cnt = 0;
    bool node = M32(n + 0x9c) == arrvt;    // geometry keeps a property pointer there, not this vtable
    if (node && depth < 3) { kids = M32(n + 0xa0); cnt = kids ? M16(n + 0xa6) : 0; }
    char b[200];
    snprintf(b, sizeof b, "[pcull] %*s%08x vt %08x '%.40s' flags %08x children %u\n", depth * 2, "", n, vt, nm ? (const char*)(uintptr_t)nm : "",
             M32(n + 0x30), cnt);
    fnv_host_log(b);
    // only descend into vtables that look like nodes: a child list with a plausible count
    if (cnt && cnt < 4096)
    {
        uint32_t shown = 0;
        for (uint32_t i = 0; i < cnt && shown < 24; ++i) { uint32_t c = M32(kids + 4 * i); if (c) { tree(c, depth + 1); ++shown; } }
    }
}
void begin(uint32_t culler, uint32_t scene)
{
    proc = culler; hist.clear(); arrvt = M32(scene + 0x9c);
    uint32_t ctrl = M32(culler + 0xc0);
    char b[200];
    snprintf(b, sizeof b, "[pcull] frame %u culler %08x vt %08x mode %u +8c %08x ctrl %08x (+28 %u) accum %08x visset %08x virt %u\n", g_present_count,
             culler, M32(culler), M32(culler + 0x90), M32(culler + 0x8c), ctrl, ctrl ? M32(ctrl + 0x28) : 0, M32(culler + 0xc4), M32(culler + 8), M8(culler + 4));
    fnv_host_log(b);
    if (uint32_t ac = M32(culler + 0xc4))
    {
        snprintf(b, sizeof b, "[pcull] accumulator %08x vt %08x RegisterObject (+98) %08x mode %u handler %08x (table %08x %08x %08x %08x)\n", ac, M32(ac), M32(M32(ac) + 0x98), M32(ac + 0x19c), M32(0x011f9f80u + 4 * (M32(ac + 0x19c) & 15)), M32(0x011f9f80u), M32(0x011f9f84u), M32(0x011f9f88u), M32(0x011f9f8cu));
        fnv_host_log(b);
        uint32_t gc = M32(ac + 0x18c);
        int k = snprintf(b, sizeof b, "[pcull] accumulator groups %u:", gc);
        for (uint32_t i = 0; i < 6 && k < 180; ++i) k += snprintf(b + k, sizeof b - k, " %08x", M32(ac + 0x174 + 4 * i));
        snprintf(b + k, sizeof b - k, " | +164 %u +165 %u +3a %u +85 %u\n", M8(ac + 0x164), M8(ac + 0x165), M8(ac + 0x3a), M8(ac + 0x85));
        fnv_host_log(b);
    }
    tree(scene, 0);
    // interiors: ShadowSceneNode::OnVisible (0x00b5f9b0) walks the portal graph (ssn +0x1E0) room list (+0x30: node
    // [0] next, [8] room) calling each room's OnVisible (vtable +0xD4), then the room's lights (+0xB4 list, +0xBC count),
    // unless ssn +0x1DC (visible unbound space) is set or the cull mode is 1/3
    uint32_t kids = M32(scene + 0xa0), n = M16(scene + 0xa6);
    for (uint32_t i = 0; kids && i < n && i < 16; ++i)
    {
        uint32_t ssn = M32(kids + 4 * i);
        if (!ssn || M32(ssn) != 0x010adcf8u) continue;
        uint32_t pg = M32(ssn + 0x1e0);
        snprintf(b, sizeof b, "[pcull] ssn %08x unbound %u portal graph %08x rooms %u\n", ssn, M8(ssn + 0x1dc), pg, pg ? M32(pg + 0x38) : 0);
        fnv_host_log(b);
        int shown = 0;
        for (uint32_t nd = pg ? M32(pg + 0x30) : 0; nd && shown < 40; nd = M32(nd), ++shown)
        {
            uint32_t r = M32(nd + 8);
            if (!r) continue;
            uint32_t rvt = M32(r), nm = M32(r + 8);
            snprintf(b, sizeof b, "[pcull]   room %08x vt %08x onvisible %08x '%.40s' flags %08x children %u lights %u\n", r, rvt, M32(rvt + 0xd4),
                     nm ? (const char*)(uintptr_t)nm : "", M32(r + 0x30), M32(r + 0x9c) == arrvt ? M16(r + 0xa6) : 0, M32(r + 0xbc));
            fnv_host_log(b);
        }
    }
}
void end()
{
    std::vector<std::pair<uint32_t, uint32_t>> v(hist.begin(), hist.end());
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
    for (auto& [vt, n] : v)
    {
        char b[120];
        snprintf(b, sizeof b, "[pcull] class vt %08x onvisible %08x processed %u\n", vt, M32(vt + 0xd4), n);
        fnv_host_log(b);
    }
    proc = 0;
}
}  // namespace pcdiag

// ---- precombine sizing (FNV_PRECOMB_STATS=1) --------------------------------------------------------------------
// Replaces the 2026-12-11 FNV_SCENE_STATS probe (it re-ran the culling pass per scene-root child on the same guest
// state; the pass pops its own arguments, so the second call ran on a broken stack). What merging static meshes per
// cell could save. The main pass appends each visible geometry to the shader accumulator through
// BSCullingProcess::AppendVirtual 0x00c4f1d0 (thiscall(geometry), ret 4; the pass's visible-set argument and the
// culler's +0x08 set are null), so every 150 frames those geometries are collected and classified by scene structure
// (TESObjectREFR::Set3D only ever sees null nodes for cell objects, so no node -> reference map):
// object root = the outermost BSFadeNode (vtable 0x010a8f90) on the parent chain (+0x18); container = its parent.
// Mergeable ("static") = not skinned (NiGeometry+0xBC), no controller (NiObjectNET+0xC) from the geometry up to the root,
// no non-FIXED Havok body in the root's subtree (animthr::subtree_collision). Material: properties inline from +0x9C
// (alpha +0x9C, shader +0xA8); BSShaderPPLightingProperty (vtable 0x010ae0d0, from its constructor 0x00b66f50) has its
// diffuse texture at [prop+0xAC][0] (GetTexture 0x00b67260). Estimate: static geometries grouped by (container,
// shader vtable, diffuse texture, alpha present) -> one draw per group.
namespace precomb
{
const bool on = getenv("FNV_PRECOMB_STATS") && atoi(getenv("FNV_PRECOMB_STATS"));
inline bool plausible(uint32_t a) { return a >= 0x00400000u && a < 0xf7000000u && !(a & 3); }
uint32_t proc = 0;                                          // the main pass being collected (sampled frames)
std::vector<uint32_t> visible;                              // geometries it appended (BSCullingProcess::AppendVirtual)
void analyse()
{
    const uint32_t n = (uint32_t)visible.size();
    if (n == 0) { fnv_host_log("[precomb] no geometries appended\n"); return; }
    std::unordered_map<uint32_t, int> root_moving;              // object root -> has non-FIXED collision
    std::set<uint32_t> roots, static_roots, containers;
    std::set<std::tuple<uint32_t, uint32_t, uint32_t, uint32_t>> groups;
    uint32_t noroot = 0, skinned = 0, ctrl = 0, moving = 0, statg = 0, pp = 0, alpha = 0;
    for (uint32_t i = 0; i < n; ++i)
    {
        const uint32_t g = visible[i];
        if (!plausible(g)) { ++noroot; continue; }
        uint32_t root = 0, node = g;
        bool has_ctrl = false;
        for (int d = 0; d < 32 && plausible(node); ++d)
        {
            if (M32(node + 0xcu)) has_ctrl = has_ctrl || !root;     // controllers between the geometry and the root
            if (M32(node) == 0x010a8f90u) root = node;             // keep the outermost BSFadeNode
            node = M32(node + 0x18u);
        }
        if (!root) { ++noroot; continue; }
        roots.insert(root);
        if (M32(g + 0xbcu)) { ++skinned; continue; }
        if (has_ctrl) { ++ctrl; continue; }
        auto mv = root_moving.find(root);
        if (mv == root_moving.end()) mv = root_moving.emplace(root, animthr::subtree_collision(root) ? 1 : 0).first;
        if (mv->second) { ++moving; continue; }
        ++statg;
        static_roots.insert(root);
        const uint32_t cont = M32(root + 0x18u), prop = M32(g + 0xa8u), vt = plausible(prop) ? M32(prop) : 0;
        containers.insert(cont);
        uint32_t tex = 0;
        if (vt == 0x010ae0d0u) { ++pp; const uint32_t arr = M32(prop + 0xacu); tex = plausible(arr) ? M32(arr) : 0; }
        const uint32_t al = M32(g + 0x9cu) ? 1u : 0u;
        alpha += al;
        groups.insert({cont, vt, tex, al});
    }
    static int dumped = 0;
    if (getenv("FNV_PRECOMB_XFORM") && dumped < 2)
    {   // object roots' local transforms (rotate +0x34 row-major 3x3, translate +0x58, scale +0x64) for the generator
        ++dumped;
        char x[320];
        for (uint32_t r : static_roots)
        {
            const uint32_t nm = M32(r + 8);
            snprintf(x, sizeof x, "[precomb] xform '%s' t %.3f %.3f %.3f s %.4f r %.5f %.5f %.5f %.5f %.5f %.5f %.5f %.5f %.5f\n",
                     plausible(nm) ? (const char*)(uintptr_t)nm : "", occ::F(r + 0x58), occ::F(r + 0x5c), occ::F(r + 0x60), occ::F(r + 0x64),
                     occ::F(r + 0x34), occ::F(r + 0x38), occ::F(r + 0x3c), occ::F(r + 0x40), occ::F(r + 0x44), occ::F(r + 0x48),
                     occ::F(r + 0x4c), occ::F(r + 0x50), occ::F(r + 0x54));
            fnv_host_log(x);
        }
    }
    const uint32_t after = n - statg + (uint32_t)groups.size();
    char m[400];
    snprintf(m, sizeof m, "[precomb] frame %u: %u visible geometries from %zu object roots; %u outside any object root, %u skinned, "
             "%u under a controller, %u with moving collision; %u static from %zu roots in %zu containers (%u PPLighting, %u alpha); "
             "merge groups %zu -> %u geometries (%.0f%% fewer)\n", g_present_count, n, roots.size(), noroot, skinned, ctrl, moving, statg,
             static_roots.size(), containers.size(), pp, alpha, groups.size(), after, 100.0 * (n - after) / n);
    fnv_host_log(m);
}
}  // namespace precomb

void f_00c4f1d0_orig(FnvCpu& s);
void f_00c4f1d0(FnvCpu& s)   // BSCullingProcess::AppendVirtual (thiscall(geometry), ret 4): FNV_PRECOMB_STATS collection
{
    if (parcul::culler)             // parallel culling: record instead of registering (replayed in walk order)
    {
        if (parcul::deferring && s.ecx == parcul::culler) { parcul::seq.push_back(M32(s.esp + 4)); s.esp += 8; return; }
        int id = parcul::clone_id(s.ecx);
        if (id >= 0) { parcul::wk[id].out.push_back(M32(s.esp + 4)); s.esp += 8; return; }
    }
    if (precomb::proc && s.ecx == precomb::proc) precomb::visible.push_back(M32(s.esp + 4));
    if (parcul::slog && parcul::culler && s.ecx == parcul::culler) { ++parcul::st_reg; if (parcul::in_face) ++parcul::st_face_reg; }
    f_00c4f1d0_orig(s);
}


void f_00c4f070(FnvCpu& s)
{
    static const bool gclog = getenv("FNV_TEMPFX_LOG") != nullptr;
    static uint32_t gcn;
    if (gclog && ++gcn % 200 == 0)
    {
        char b[128];
        snprintf(b, sizeof b, "[gc] temp effect garbage lists 828: %u/%u, 858: %u/%u\n", M16(0x011de828u + 0xa), M16(0x011de828u + 0xc),
                 M16(0x011de858u + 0xa), M16(0x011de858u + 0xc));
        fnv_host_log(b);
    }
    bool main = false, dmain = false;
    float dd = drawdist::effective();
    drawdist::dd_cur = dd;
    if (dd > 0.f || drawdist::small_dist() > 0.f)
    {
        uint32_t camera = M32(s.esp + 4), sg = M32(0x011deb7cu), mcam = sg ? M32(sg + 0xac) : 0;
        uint32_t frame = g_present_count;
        if (camera && camera == mcam && !drawdist::proc && drawdist::last != frame)
        {
            dmain = true;
            drawdist::last = frame;
            drawdist::proc = s.ecx;
            drawdist::root = M32(s.esp + 8);
            drawdist::cx = occ::F(camera + 0x8c); drawdist::cy = occ::F(camera + 0x90); drawdist::cz = occ::F(camera + 0x94);
            static const bool dlog = getenv("FNV_DRAW_LOG") != nullptr;
            if (dlog && ++drawdist::frames % 150 == 0)
            {
                char b[160];
                snprintf(b, sizeof b, "[dist] frame %u: distance %.0f, last pass %u tested, %u culled\n", frame, dd, drawdist::tested, drawdist::culled);
                fnv_host_log(b);
            }
            drawdist::tested = drawdist::culled = 0;
        }
    }
    if (g_pal_occlusion)
    {
        uint32_t camera = M32(s.esp + 4), sg = M32(0x011deb7cu), mcam = sg ? M32(sg + 0xac) : 0;
        uint32_t frame = g_present_count;
        uint32_t scene = M32(s.esp + 8);
        static const bool plog = getenv("FNV_OCC_LOG") != nullptr;
        static int npl;
        if (plog && camera == mcam && npl < 60)
        {
            ++npl;
            uint32_t nm = scene ? M32(scene + 8) : 0;
            char b[200];
            snprintf(b, sizeof b, "[occ] pass frame %u process %08x scene %08x '%s' (scene graph %08x) set %08x\n", frame, s.ecx, scene,
                     nm ? (const char*)(uintptr_t)nm : "", sg, M32(s.esp + 12));
            fnv_host_log(b);
        }
        main = camera && camera == mcam && !occ::proc && occ::last_main != frame;
        if (main)
        {
            occ::last_main = frame;
            occ::Cam& c = occ::cams[frame & 15];
            c.frame = frame;
            for (int i = 0; i < 16; ++i) c.m[i] = occ::F(camera + 0x9c + 4 * i);
            c.n = occ::F(camera + 0xdc + 16); c.f = occ::F(camera + 0xdc + 20);
            bool ok = occ::load_map() && occ::cams[occ::map_frame & 15].frame == occ::map_frame && frame - occ::map_frame <= 8 &&
                      c.n > 0.f && c.f > c.n;
            occ::main_tid = pthread_self();
            if (ok) { occ::cam = &occ::cams[occ::map_frame & 15]; occ::proc = s.ecx; occ::root = scene; ++occ::used; }
            static const bool log = getenv("FNV_OCC_LOG") != nullptr;
            static int zlog;
            if (log && zlog++ < 3)
            {                                                     // the camera's depth mapping along its view axis
                float px = occ::F(camera + 0x8c), py = occ::F(camera + 0x90), pz = occ::F(camera + 0x94);
                char b[256];
                int k = snprintf(b, sizeof b, "[occ] camera at %.0f %.0f %.0f, near %.2f far %.0f; z/w at depth", px, py, pz, c.n, c.f);
                for (float d : {c.n, 2 * c.n, 50.f, 500.f, 5000.f, c.f})
                {
                    float qx = px + c.m[12] * d, qy = py + c.m[13] * d, qz = pz + c.m[14] * d;
                    float W = c.m[12] * qx + c.m[13] * qy + c.m[14] * qz + c.m[15], Z = c.m[8] * qx + c.m[9] * qy + c.m[10] * qz + c.m[11];
                    k += snprintf(b + k, sizeof b - k, " %.0f: w %.1f z %.6f;", d, W, Z / W);
                }
                snprintf(b + k, sizeof b - k, "\n");
                fnv_host_log(b);
            }
            if (log && ++occ::frames % 150 == 0)
            {
                char b[200];
                snprintf(b, sizeof b, "[occ] frame %u: map of frame %u (%ux%u), %u/150 passes culled; last pass %u tested, %u culled, %u tiny; "
                         "near %.1f far %.0f, |w row| %.3f\n", frame, occ::map_frame, occ::lw[0], occ::lh[0], occ::used, occ::tested,
                         occ::culled, occ::culled_tiny, c.n, c.f, sqrtf(c.m[12] * c.m[12] + c.m[13] * c.m[13] + c.m[14] * c.m[14]));
                fnv_host_log(b);
                occ::used = 0;
            }
            occ::tested = occ::culled = occ::culled_tiny = 0;
        }
    }
    {
        uint32_t camera = M32(s.esp + 4), sg = M32(0x011deb7cu), mcam = sg ? M32(sg + 0xac) : 0;
        if (camera && camera == mcam && !occ::dump_proc && obj_dump_frame(g_present_count)) { occ::dump_proc = s.ecx; occ::dump_frame = g_present_count; }
    }
    uint32_t dumping = occ::dump_proc == s.ecx ? s.ecx : 0;
    uint32_t camera0 = M32(s.esp + 4), sg0 = M32(0x011deb7cu), mcam0 = sg0 ? M32(sg0 + 0xac) : 0;
    bool pc_main = false;
    if (precomb::on && camera0 && camera0 == mcam0 && g_present_count % 150 == 0 && !precomb::proc)
    {
        static uint32_t last = ~0u;
        if (last != g_present_count) { last = g_present_count; pc_main = true; precomb::proc = s.ecx; precomb::visible.clear(); }
    }
    if (camera0 && camera0 == mcam0) { partcull::cam = mcam0; levstat::report(); movestat::report(); }
    bool pd_main = false;
    if (pcdiag::on && camera0 && camera0 == mcam0 && g_present_count % 300 == 0 && !pcdiag::proc)
    {
        static uint32_t last = ~0u;
        if (last != g_present_count) { last = g_present_count; pd_main = true; pcdiag::begin(s.ecx, M32(s.esp + 8)); }
    }
    bool par = false;
    if (parcul::nthreads > 0 && camera0 && camera0 == mcam0 && !parcul::culler)
    {
        static uint32_t last = ~0u;
        if (last != g_present_count) { last = g_present_count; parcul::begin(s.ecx, M32(s.esp + 8), M32(s.esp + 12)); par = parcul::culler != 0; }
    }
    const bool pkd = camera0 && camera0 == mcam0;
    if (pkd) packdiag_mark("C+", s.ecx);
    if (pkd) packmt_dispatch(s);
    auto pass_t0 = parcul::slog && pkd ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    f_00c4f070_orig(s);
    if (parcul::slog && pkd)
    {
        const uint64_t ns = (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - pass_t0).count();
        parcul::st_pass_ns += ns; ++parcul::st_pass_n;
        if (par && parcul::split_done) { parcul::st_pass_split_ns += ns; ++parcul::st_pass_split_n; }
        static uint32_t last_frame = ~0u;
        if (last_frame != g_present_count) { last_frame = g_present_count; ++parcul::st_pass_frames; }
        if (parcul::st_pass_frames == 300)
        {
            char b[360];
            snprintf(b, sizeof b, "[pcull] main-camera culling %.2f ms per frame (%.2f passes per frame; %.0f split passes, %.2f ms each; threads %d; "
                     "registered %.1f (facegen %.1f nodes %.1f); interior: %.2f rooms per frame, %.0f items, %.0f skipped; in rooms %.2f ms; session %.2f ms, after the walk %.2f, replay %.2f: %.0f geometries, %.0f tasks %.2f ms)\n",
                     parcul::st_pass_ns / 300e6, parcul::st_pass_n / 300.0, (double)parcul::st_pass_split_n,
                     parcul::st_pass_split_n ? parcul::st_pass_split_ns / 1e6 / parcul::st_pass_split_n : 0.0, parcul::nthreads,
                     parcul::st_reg / 300.0, parcul::st_face_reg / 300.0, parcul::st_face_n / 300.0, parcul::st_room_n / 300.0, parcul::st_room_items / 300.0, (double)parcul::st_room_skip,
                     parcul::st_room_ns / 300e6, parcul::st_sess_ns / 300e6, parcul::st_sess_par_ns / 300e6, parcul::st_room_replay_ns / 300e6,
                     parcul::st_room_geoms / 300.0, parcul::st_room_tasks / 300.0, parcul::st_room_task_ns / 300e6);
            parcul::st_sess_n = parcul::st_sess_ns = parcul::st_sess_par_ns = parcul::st_reg = parcul::st_face_reg = parcul::st_face_n = 0;
            parcul::st_room_n = parcul::st_room_items = parcul::st_room_skip = parcul::st_room_ns = parcul::st_room_replay_ns = 0;
            parcul::st_room_tasks = parcul::st_room_geoms = parcul::st_room_task_ns = 0;
            fnv_host_log(b);
            parcul::st_pass_ns = parcul::st_pass_n = parcul::st_pass_frames = parcul::st_pass_split_ns = parcul::st_pass_split_n = 0;
        }
    }
    if (pkd) packdiag_mark("C-", s.ecx);
    if (par) parcul::end();
    if (pc_main) { precomb::proc = 0; precomb::analyse(); }
    if (pd_main) pcdiag::end();
    if (dmain) drawdist::proc = 0;
    if (main) occ::proc = 0;
    if (dumping) occ::dump_proc = 0;
}

// FNV_OBJ_DUMP=<frame>,<frame>,...: every object the main culling pass visits in those frames (name, vtable, parent)
static bool obj_dump_frame(uint32_t frame)
{
    static std::vector<uint32_t> frames = [] {
        std::vector<uint32_t> v;
        if (const char* e = getenv("FNV_OBJ_DUMP"))
            for (const char* p = e; *p;) { v.push_back((uint32_t)strtoul(p, (char**)&p, 10)); if (*p == ',') ++p; else break; }
        return v;
    }();
    for (uint32_t f : frames) if (f == frame) return true;
    return false;
}
void f_00663ae0_orig(FnvCpu& s);
// BSFaceGenNiNode::OnVisible (thiscall(culler), ret 4): on a parallel-culling worker's copy, the subtree between markers
void f_00663ae0(FnvCpu& s)
{
    int id = parcul::culler ? parcul::clone_id(M32(s.esp + 4)) : -1;
    if (id < 0 || !parcul::faces) { f_00663ae0_orig(s); return; }
    parcul::wk[id].out.push_back(parcul::kFace | s.ecx);
    f_00a5dbe0(s);                      // NiNode::OnVisible(culler), same frame and arguments; ret 4
    parcul::wk[id].out.push_back(parcul::kFace | parcul::kFaceEnd | s.ecx);
}
void f_00c39890_orig(FnvCpu& s);
// BSMultiBoundRoom::OnVisible (thiscall(culler), ret 4): interior rooms culled in parallel (parcul rooms)
void f_00c39890(FnvCpu& s)
{
    // FNV_PCULL_LOG: time inside the main culler's rooms, serial (FNV_PCULL=1) or during a session (the deferral walk)
    const bool timed = parcul::slog && parcul::culler && M32(s.esp + 4) == parcul::culler;
    auto t0 = timed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    if (!parcul::room_eligible(s.ecx, M32(s.esp + 4))) f_00c39890_orig(s);
    else
    {
        parcul::room = s.ecx;
        parcul::room_slot = parcul::kNoRoom;
        f_00c39890_orig(s);
        parcul::room = 0;
        parcul::room_slot = parcul::kNoRoom;
    }
    if (timed) parcul::st_room_ns += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
}
void f_00c4ee90_orig(FnvCpu& s);
// BSCullingProcess::Process (thiscall(object), ret 4). Parallel culling (parcul) first: on the main culler it records
// work items below ObjectLODRoot (and splits at ObjectLODRoot); on a worker's copy, objects whose OnVisible is not
// checked safe become game-thread tasks. Then the port's culling tests (cull_body).
void f_00c4ee90(FnvCpu& s)
{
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
            int kind = 1;
            if (id >= 0 && !parcul::worker_safe(o, &kind))
            {
                if (parcul::slog) __atomic_fetch_add(&parcul::st_task_kind[kind], 1u, __ATOMIC_RELAXED);
                parcul::wk[id].out.push_back(parcul::kTask | ((uint64_t)(M32(s.ecx + 0x90) & 0xff) << 40) | o);
                s.esp += 8;
                return;
            }
        }
    }
    if (parcul::slog && parcul::culler && s.ecx == parcul::culler && M32(s.esp + 4) && M32(M32(s.esp + 4)) == 0x010660dcu)
    {
        ++parcul::in_face; ++parcul::st_face_n;
        parcul::cull_body(s);
        --parcul::in_face;
        return;
    }
    parcul::cull_body(s);
}
// FNV_FADE_DIAG=1: once per reference, what BSFadeNode::OnVisible (0x00b4e490) fades it by: fade category (+0xC4,
// index into the per-category multipliers at 0x11ad7b8), fade start (+0xAC, scaled by [0x11ad7f4]) and range (+0xB0),
// with the node's world-bound radius and world translation (+0x8C, the point the fade distance is measured from).
// For matching precombined tiles to the objects they replace (tools/precombine).
namespace fadediag {
const bool on = getenv("FNV_FADE_DIAG") && atoi(getenv("FNV_FADE_DIAG"));
std::mutex mx;
std::unordered_set<uint32_t> seen;
void note(uint32_t o)
{
    if (M32(o) != 0x010a8f90u) return;                 // BSFadeNode
    uint32_t ref = M32(o + 0xcc), b = M32(o + 0x20);
    if (!ref || !b) return;
    uint32_t fid = M32(ref + 0x0c);
    {
        std::lock_guard<std::mutex> lk(mx);
        if (!seen.insert(fid).second) return;
    }
    char m[200];
    snprintf(m, sizeof m, "[fade] ref %08x type %u start %.1f range %.1f r %.1f at %.0f %.0f %.0f k %.3f mult %.3f\n", fid, M32(o + 0xc4),
             occ::F(o + 0xac), occ::F(o + 0xb0), occ::F(b + 12), occ::F(o + 0x8c), occ::F(o + 0x90), occ::F(o + 0x94), occ::F(0x11ad7f4),
             M32(o + 0xc4) < 16 ? occ::F(0x11ad7b8 + 4 * M32(o + 0xc4)) : 0.0f);
    fnv_host_log(m);
}
}  // namespace fadediag
// Grouped precombine tiles (tools/precombine --fade grouped): a tile of small fading objects is named
// pc<region>_<cell>_<x>_<y>_f<start>; its fade start (+0xAC) is set to <start> (the bucket of its members' own starts)
// and the range (+0xB0) scaled with it, before OnVisible tests it. FNV_TILE_FADE=0 off.
namespace tilefade {
const bool on = !getenv("FNV_TILE_FADE") || atoi(getenv("FNV_TILE_FADE"));
inline void apply(uint32_t o)
{
    if (M32(o) != 0x010a8f90u) return;                 // BSFadeNode
    const uint32_t nm = M32(o + 8);
    if (!nm) return;
    const char* n = (const char*)(uintptr_t)nm;
    if (n[0] != 'p' || n[1] != 'c') return;
    const char* f = strrchr(n, '_');
    if (!f || f[1] != 'f' || f[2] < '0' || f[2] > '9') return;
    const float start = (float)atoi(f + 2), cur = occ::F(o + 0xac);
    if (start <= 0.f || cur == start) return;
    const float range = cur > 0.f ? occ::F(o + 0xb0) * (start / cur) : start * 1.8f;
    memcpy((void*)(uintptr_t)(o + 0xac), &start, 4);
    memcpy((void*)(uintptr_t)(o + 0xb0), &range, 4);
}
}  // namespace tilefade
void parcul::cull_body(FnvCpu& s)
{
    if (tilefade::on) { const uint32_t o = M32(s.esp + 4); if (o) tilefade::apply(o); }
    if (fadediag::on)
    {
        uint32_t o = M32(s.esp + 4);
        if (o) fadediag::note(o);
        uint32_t cam = M32(s.ecx + 0xc);                 // the culler's camera (BSFadeNode::OnVisible reads it there)
        static float lx = 1e30f, ly, lz;
        if (cam)
        {
            float x = occ::F(cam + 0x8c), y = occ::F(cam + 0x90), z = occ::F(cam + 0x94);
            if ((x - lx) * (x - lx) + (y - ly) * (y - ly) + (z - lz) * (z - lz) > 100.0f * 100.0f)
            {
                lx = x; ly = y; lz = z;
                char m[120];
                snprintf(m, sizeof m, "[fade] camera %.0f %.0f %.0f fov-scale %.3f\n", x, y, z, occ::F(cam + 0x110));
                fnv_host_log(m);
            }
        }
    }
    if (s.ecx == occ::dump_proc)
    {
        uint32_t o = M32(s.esp + 4);
        if (o)
        {
            uint32_t nm = M32(o + 8), par = M32(o + 0x18), pn = par ? M32(par + 8) : 0, b = M32(o + 0x20);
            char m[220];
            snprintf(m, sizeof m, "[obj] %u %08x rc %u vt %08x '%.40s' parent '%.40s' bound %.0f %.0f %.0f r %.0f flags %08x\n", occ::dump_frame, o, M32(o + 4), M32(o),
                     nm ? (const char*)(uintptr_t)nm : "", pn ? (const char*)(uintptr_t)pn : "", b ? occ::F(b) : 0, b ? occ::F(b + 4) : 0,
                     b ? occ::F(b + 8) : 0, b ? occ::F(b + 12) : 0, M32(o + 0x30));
            fnv_host_log(m);
            if (M32(o) == 0x010c2fb4u)                 // BSMasterParticleSystem: emitter list, live emitters, time
            {
                snprintf(m, sizeof m, "[mps]   list %u live %u cap %u time %.2f +a8 %08x +ac %08x +c0 %08x\n", M32(o + 0xb4), M16(o + 0xb8),
                         M16(o + 0xba), occ::F(o + 0xdc), M32(o + 0xa8), M32(o + 0xac), M32(o + 0xc0));
                fnv_host_log(m);
                for (uint32_t n = M32(o + 0xac), k = 0; n && k < 4; n = M32(n), ++k)   // list nodes: next, ?, object
                {
                    uint32_t e = M32(n + 8), en = e ? M32(e + 8) : 0, ep = e ? M32(e + 0x18) : 0, epn = ep ? M32(ep + 8) : 0;
                    snprintf(m, sizeof m, "[mps]     emitter %08x rc %u vt %08x '%.40s' flags %08x parent %08x '%.40s'\n", e, e ? M32(e + 4) : 0,
                             e ? M32(e) : 0, en ? (const char*)(uintptr_t)en : "", e ? M32(e + 0x30) : 0, ep, epn ? (const char*)(uintptr_t)epn : "");
                    fnv_host_log(m);
                    int k2 = 0, len = snprintf(m, sizeof m, "[mps]       chain:");
                    for (uint32_t a = e; a && k2 < 8 && len < 200; a = M32(a + 0x18), ++k2)
                    {
                        uint32_t an = M32(a + 8);
                        len += snprintf(m + len, sizeof m - len, " %08x(rc %u)'%.24s'", a, M32(a + 4), an ? (const char*)(uintptr_t)an : "");
                    }
                    snprintf(m + len, sizeof m - len, "\n");
                    fnv_host_log(m);
                }
            }
        }
    }
    if (pcdiag::proc && s.ecx == pcdiag::proc) { uint32_t o = M32(s.esp + 4); if (o) ++pcdiag::hist[M32(o)]; }
    if (drawdist::proc && (s.ecx == drawdist::proc || parcul::is_clone(s.ecx)))
    {
        uint32_t o = M32(s.esp + 4), b = o && o != drawdist::root && M32(o) != 0x010adcf8u ? M32(o + 0x20) : 0;   // not ShadowSceneNode
        if (b)
        {
            float x = occ::F(b) - drawdist::cx, y = occ::F(b + 4) - drawdist::cy, z = occ::F(b + 8) - drawdist::cz, r = occ::F(b + 12);
            const bool own = s.ecx == drawdist::proc;   // log counters on the game thread only (parallel culling)
            if (own) ++drawdist::tested;
            // unmaintained bounds sit at the origin with radius ~1 (see occluded()): never culled
            const float d = sqrtf(x * x + y * y + z * z) - r;
            const float sd = drawdist::small_dist();
            const float tier = sd > 0.f ? (r < 150.f ? sd : (r < 500.f ? sd * 1.8f : 0.f)) : 0.f;
            if (r > 1.5f && !(occ::F(b) == 0.f && occ::F(b + 4) == 0.f && occ::F(b + 8) == 0.f) &&
                ((drawdist::dd_cur > 0.f && d > drawdist::dd_cur) || (tier > 0.f && d > tier)))
            {
                if (own) ++drawdist::culled;
                s.esp += 8;                               // ret 4
                return;
            }
        }
    }
    if (occ::proc && (s.ecx == occ::proc || parcul::is_clone(s.ecx)))
    {
        uint32_t o = M32(s.esp + 4), b = o && o != occ::root && M32(o) != 0x010adcf8u ? M32(o + 0x20) : 0;   // not ShadowSceneNode
        const bool own = s.ecx == occ::proc;            // log counters on the game thread only (parallel culling)
        if (own) ++occ::tested;
        if (b && occ::occluded(b))
        {
            if (own) ++occ::culled;
            static const bool clog = getenv("FNV_OCC_LOG") != nullptr;
            static int ncl;
            if (clog && ncl < 40)
            {
                ++ncl;
                uint32_t nm = M32(o + 8);
                char m[220];
                snprintf(m, sizeof m, "[occ] culled %08x '%s' (vtable %08x) bound %.0f %.0f %.0f r %.0f; near depth %.0f, map lag %u, last test: %s\n", o,
                         nm ? (const char*)(uintptr_t)nm : "", M32(o), occ::F(b), occ::F(b + 4), occ::F(b + 8), occ::F(b + 12), occ::last_dn,
                         g_present_count - occ::map_frame, occ::last_why);
                fnv_host_log(m);
            }
            s.esp += 8;                                   // ret 4
            return;
        }
        if (b && occ::tiny(b))
        {
            if (own) ++occ::culled_tiny;
            s.esp += 8;                                   // ret 4
            return;
        }
    }
    f_00c4ee90_orig(s);
}

// ---- UpdateTempEffect (0x00974960): FNV_HOOK_LOG diagnosis of temp effects (impact smoke that never goes away)
// cdecl (apData: BSSimpleArray of {effect, delta, global, finished} at buffer +4, aiIndex)
void f_00974960_orig(FnvCpu& s);
void f_00974960(FnvCpu& s)
{
    static const bool log = getenv("FNV_TEMPFX_LOG") != nullptr;
    uint32_t arr = M32(s.esp + 4), idx = M32(s.esp + 8);
    if (havoklock::on)
    {
        std::lock_guard<std::recursive_mutex> lk(havoklock::mu);
        f_00974960_orig(s);
    }
    else
        f_00974960_orig(s);
    if (!log) return;
    static std::atomic<uint32_t> calls, finished;
    static std::atomic<int64_t> last_ms;
    uint32_t node = M32(arr + 4) + idx * 12, fx = M32(node);
    ++calls;
    if (M8(node + 9)) ++finished;
    int64_t now = (int64_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    int64_t prev = last_ms.load();
    static std::atomic<int> sample;
    if (now - prev > 5000 && last_ms.compare_exchange_strong(prev, now))
    {
        char b[160];
        snprintf(b, sizeof b, "[tempfx] %u updates, %u finished in the last 5 s; garbage lists 828: %u/%u, 858: %u/%u; sampling\n",
                 calls.exchange(0), finished.exchange(0), M16(0x011de828u + 0xa), M16(0x011de828u + 0xc), M16(0x011de858u + 0xa),
                 M16(0x011de858u + 0xc));
        fnv_host_log(b);
        sample = 8;
    }
    if (sample > 0 && sample-- > 0 && fx)
    {
        char b[200];
        snprintf(b, sizeof b, "[tempfx]   effect %08x vtable %08x delta %.4f +08 %.3f +0c %08x +10 %.3f +14 %08x finished %u\n", fx, M32(fx),
                 occ::F(node + 4), occ::F(fx + 8), M32(fx + 0xc), occ::F(fx + 0x10), M32(fx + 0x14), M8(node + 9));
        fnv_host_log(b);
    }
}

// ---- port settings (My Games/FalloutNV/port.ini: key=value lines) --------------------------------------------------
namespace portini {
std::string path() { return std::string(fnv_host_docs()) + "/My Games/FalloutNV/port.ini"; }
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

// ---- Settings > Display options added by the port ----------------------------------------------------------------
// StartMenu::CreateMenuElements (0x007cc6e0, cdecl) builds every Settings entry: operator new(0x30), the variadic
// option constructor 0x007d6350 (cdecl: this, label, callback, page mask (8 gameplay, 0x10 display, 0x20 audio),
// type (0 = choice list), count, 0, then count value labels), appended to the option list at 0x011dab50 (0x007cb2e0,
// thiscall, argument: pointer to the option pointer). The callback (cdecl, option) runs in two ways: with StartMenu
// (*0x011daac0) flag 0x20 (+0x1a8) set it applies the chosen value (option +0x14), otherwise it loads the current
// value into +0x14 and sets +0x18. Values are saved in port.ini; an environment variable overrides each.
//
// "Image Space" On/Menus/Off: On = image space everywhere; Menus = only in menus (the Pip-Boy needs it; the old
// "Off"); Off = offui -- effects off everywhere but the flag stays on so the Pip-Boy/dialog/VATS still composite.
// imagespace=on|menus|offui; FNV_IMAGESPACE=on|menus|offui|off (off = true-off, breaks those menus; debug only).
namespace imgspace {
int g_mode = -1;   // -1 not decided yet, 0 untouched, else kImageSpace*

int parse(const char* v)
{
    if (!v) return 0;
    if (!strcmp(v, "on")) return kImageSpaceOn;
    if (!strcmp(v, "off")) return kImageSpaceOff;
    if (!strcmp(v, "offui")) return kImageSpaceOffUi;
    if (!strcmp(v, "menus")) return kImageSpaceMenus;
    return 0;
}
int mode()
{
    if (g_mode < 0)
    {
        int m = parse(getenv("FNV_IMAGESPACE"));
        if (!m) m = parse(portini::get("imagespace"));
        if (!m) m = parse(getenv("FNV_IMAGESPACE_DEFAULT"));
        g_mode = m;
    }
    return g_mode;
}
void option_callback(FnvCpu& s)   // cdecl(option); values On(0) / Menus(1) / Off(2)=offui
{
    uint32_t opt = M32(s.esp + 4), sm = M32(0x011daac0u);
    if (sm && (M32(sm + 0x1a8) & 0x20))
    {
        int idx = M32(opt + 0x14);
        int m = idx == 0 ? kImageSpaceOn : idx == 1 ? kImageSpaceMenus : kImageSpaceOffUi;
        if (m != mode())
        {
            g_mode = m;
            portini::set("imagespace", m == kImageSpaceOn ? "on" : m == kImageSpaceMenus ? "menus" : "offui");
            fnv_host_log(m == kImageSpaceOn ? "[settings] image space on\n"
                       : m == kImageSpaceMenus ? "[settings] image space in menus only\n"
                                               : "[settings] image space off (UI-safe)\n");
        }
    }
    else
    {
        int cur = mode();
        M32(opt + 0x14) = cur == kImageSpaceOn ? 0 : cur == kImageSpaceMenus ? 1 : 2;
        M32(opt + 0x18) = 1;
    }
    hret(s, 0, 0);
}
}  // namespace imgspace

int fnv_imagespace_mode() { return imgspace::mode(); }

// FNV_IMAGESPACE=offui: keep the image-space flag ON (so the Pip-Boy / dialog / VATS draw path and its render targets
// exist) but empty the end-of-frame effect list, so ImageSpaceManager::RenderEndOfFrameEffects takes its built-in
// plain-blit branch (iLastEffect == -1 -> RenderEffect(34, screen, dest)): no post-processing anywhere, yet the UI --
// already drawn into the screen buffer -- still composites to the destination. OffUi keeps the flag on; Off does not,
// which is why Off blanks those menus. ImageSpaceManager member offsets: iActiveEffectsCount 0x1E8, iLastEffect 0x1EC.
void f_00b8b3f0_orig(FnvCpu& s);
void f_00b8b3f0(FnvCpu& s)
{
    // FNV_IMAGESPACE=offui: keep the image-space flag ON (so the Pip-Boy / dialog / VATS draw path and its render
    // targets exist) but clear m_bHasEndOfFrameEffects (the global byte PrepareEndOfFrameEffects gates on, exe
    // 0x011ad884) so it leaves iLastEffect == -1 and RenderEndOfFrameEffects takes its built-in plain-blit branch:
    // no end-of-frame post-processing anywhere, yet the UI -- already drawn into the screen buffer -- still
    // composites to the destination. OffUi keeps the flag on; Off does not, which is why Off blanks those menus.
    // The byte is a persistent switch (on at start; only the ToggleEOFImageSpace console command and the race menu
    // change it): after a switch from Off to On/Menus in Settings it has to be set again, or the effects stayed off
    // until a restart (user report 2026-12-16).
    static bool cleared = false;
    static const char* at = getenv("FNV_IMAGESPACE_AT");   // test: <frame>:<mode> switches like the Settings option
    if (at && g_present_count >= (uint32_t)atoi(at) && strchr(at, ':'))
    {
        imgspace::g_mode = imgspace::parse(strchr(at, ':') + 1);
        fnv_host_log("[settings] image space switched (FNV_IMAGESPACE_AT)\n");
        at = nullptr;
    }
    if (imgspace::mode() == kImageSpaceOffUi) { M8(0x011ad884u) = 0; cleared = true; }
    else if (cleared) { M8(0x011ad884u) = 1; cleared = false; }
    f_00b8b3f0_orig(s);
}

void f_00c1ae40_orig(FnvCpu& s);
void f_00c1ae40(FnvCpu& s)   // NiParticleSystem::UpdateSystem (thiscall): FNV_PART_CULL skips off-screen emitters
{                           // (bound-sphere test; the old origin point-test froze visible particles).
    bool skip = partcull::on() && bound_offscreen(M32(s.ecx));
    if (levstat::on())
    {
        levstat::add(levstat::kPartCalls);
        if (skip) levstat::add(levstat::kPartSkip);
        if (bound_offscreen(s.ecx)) levstat::add(levstat::kPartSkipThis);
        bool ex = levstat::exact_offscreen(s.ecx);
        if (ex) levstat::add(levstat::kPartSkipExact);
        if (skip && !ex) levstat::add(levstat::kPartVisSkip);
    }
    if (skip) return;
    f_00c1ae40_orig(s);
}

void f_0086f640_orig(FnvCpu& s);
void f_0086f640(FnvCpu& s)   // TESMain_OnIdle_UpdateAudio: FNV_AUDIO_THROTTLE=n updates audio every n-th frame
{
    static const int th = getenv("FNV_AUDIO_THROTTLE") ? atoi(getenv("FNV_AUDIO_THROTTLE")) : 1;   // default off since 2026-12-16 (no measured gain)
    static unsigned n = 0;
    if (th > 1 && (n++ % (unsigned)th)) return;
    f_0086f640_orig(s);
}

void f_006c3640_orig(FnvCpu& s);
void f_006c3640(FnvCpu& s)   // NavMeshObstacleManager::Update (thiscall): FNV_OBS_THROTTLE=n runs every n-th frame.
{                           // It runs on AI-thread-1 AFTER WaitMainRendering and before it signals completion, so it is
    static const int th = getenv("FNV_OBS_THROTTLE") ? atoi(getenv("FNV_OBS_THROTTLE")) : 1;   // default off since 2026-12-16 (no measured gain)   // on main's WaitForThreads critical path.
    static unsigned n = 0;
    // +0x18 = update-all flag set by cell attach (navmesh rebuild): those frames always run.
    if (th > 1 && (M8(s.ecx + 0x18u) & 1) == 0 && (n++ % (unsigned)th)) return;
    f_006c3640_orig(s);
}

// ---- NavMeshObstacleManager AABB recompute diagnosis (FNV_OBS_DIAG) ----------------------------------------------
// UpdateObstacleBounds (0x006c2650, cdecl, arg = Obstacle*) rebuilds an obstacle's position, rotation and
// local/world bounds from its collision body's Havok transform + local AABB. The sky profile put ~45% of the
// AI linear thread in this manager, ~11% in hkPackedNiTriStripsShape_getAabb. This prototype times the whole
// function and bhkRigidBody_GetAabbLocal (0x00c8d390, thiscall) separately: only if the pure-math tail (axis
// selection, corner transforms, min/max) is a real share of the time is a native replacement worth building.
namespace obsdiag {
uint64_t ub_calls, ub_ns, ub_max;
uint64_t ga_calls, ga_ns, ga_max;
uint32_t last_frame;
void report()
{
    uint32_t f = g_present_count;
    if (f - last_frame < 300) return;
    char b[256];
    int n = snprintf(b, sizeof b, "[obs] %u frames: UpdateObstacleBounds %llu calls %.1f us/call max %.1f us; "
                                  "bhkRigidBody_GetAabbLocal %llu calls %.1f us/call max %.1f us\n",
                     f - last_frame, (unsigned long long)ub_calls, ub_calls ? ub_ns / 1000.0 / ub_calls : 0.0,
                     ub_max / 1000.0, (unsigned long long)ga_calls, ga_calls ? ga_ns / 1000.0 / ga_calls : 0.0,
                     ga_max / 1000.0);
    fnv_host_log(b);
    ub_calls = ub_ns = ub_max = ga_calls = ga_ns = ga_max = 0;
    last_frame = f;
}
} // namespace obsdiag

void f_006c2650_orig(FnvCpu& s);
void f_006c2650(FnvCpu& s)
{
    static const bool diag = getenv("FNV_OBS_DIAG") != nullptr;
    if (!diag) return f_006c2650_orig(s);
    auto t0 = std::chrono::steady_clock::now();
    f_006c2650_orig(s);
    uint64_t took = (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
    __atomic_add_fetch(&obsdiag::ub_calls, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&obsdiag::ub_ns, took, __ATOMIC_RELAXED);
    uint64_t m = __atomic_load_n(&obsdiag::ub_max, __ATOMIC_RELAXED);
    while (took > m && !__atomic_compare_exchange_n(&obsdiag::ub_max, &m, took, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    obsdiag::report();
}

// ---- Shape-keyed local-AABB cache (FNV_OBS_AABB_CACHE) -----------------------------------------------------------
// bhkRigidBody_GetAabbLocal (0x00c8d390) calls the collision shape's virtual getAabb with a constant global
// identity transform (0x01268370) and a fixed epsilon, so the result depends only on the shape, never on the
// body's pose. The shape pointer is [[this+8] + 0x10].
// A shape pointer is only an identity while the shape lives: shapes are freed when their cell unloads and the address
// is reused by a later shape (the first version keyed on the pointer alone: 9.5% stale boxes over the 12-stop travel
// route in check mode, 2026-12-21). So an entry is
//   - dropped when the shape is released: hkReferencedObject::removeReference (0x00c905b0, hooked below) with a
//     reference count of 1 is about to delete the object;
//   - and checked against a fingerprint of the shape (vtable + the 40 bytes after the reference count: type, radius,
//     data pointers), so a shape freed some other way and replaced at the same address misses instead of hitting.
// Freed slots are tombstones; the table is cleared when used + tombstones pass 3/4, so probes stay short.
// FNV_OBS_AABB_CACHE=check: run the original and compare against the cache (shadow validation, logs mismatches).
// =1: serve from the cache without calling the original. Unset/0: passthrough.
namespace obsaabb {
const uint32_t kSize = 4096, kTomb = 1;
struct Entry { uint32_t key; uint32_t fp[11]; uint8_t aabb[32]; };
Entry table[kSize];
uint32_t used, tombs;
std::mutex mu;
std::atomic<bool> active{false};      // anything stored yet (the release hook skips the lock before that)
uint64_t hits, misses, mismatches, checks, fp_misses, released, clears;
inline uint32_t slot0(uint32_t key) { return key * 2654435761u >> 20; }
void fingerprint(uint32_t shape, uint32_t* fp)
{
    fp[0] = M32(shape);                                   // vtable: the shape type
    for (int i = 0; i < 10; ++i) fp[1 + i] = M32(shape + 8 + 4 * i);   // skip +4 (size/flags, reference count)
}
Entry* find(uint32_t key)
{
    for (uint32_t i = 0; i < kSize; ++i) {
        Entry& e = table[(slot0(key) + i) & (kSize - 1)];
        if (!e.key) return nullptr;
        if (e.key == key) return &e;
    }
    return nullptr;
}
void store(uint32_t key, const uint32_t* fp, const uint8_t* aabb)
{
    if (used + tombs >= kSize * 3 / 4) { memset(table, 0, sizeof table); used = tombs = 0; ++clears; }
    Entry* tomb = nullptr;
    for (uint32_t i = 0; i < kSize; ++i) {
        Entry& e = table[(slot0(key) + i) & (kSize - 1)];
        if (e.key == key) { memcpy(e.fp, fp, sizeof e.fp); memcpy(e.aabb, aabb, 32); return; }
        if (e.key == kTomb) { if (!tomb) tomb = &e; continue; }
        if (!e.key) {
            Entry& d = tomb ? *tomb : e;
            if (tomb) --tombs;
            d.key = key; memcpy(d.fp, fp, sizeof d.fp); memcpy(d.aabb, aabb, 32); ++used;
            active.store(true, std::memory_order_relaxed);
            return;
        }
    }
}
void erase(uint32_t key)
{
    if (Entry* e = find(key)) { e->key = kTomb; --used; ++tombs; ++released; }
}
} // namespace obsaabb

// hkReferencedObject::removeReference (thiscall, no arguments): a reference count of 1 means the object is deleted
// now. Drop a cached AABB for that address first (the cache only ever holds shapes, so other objects find nothing).
void f_00c905b0_orig(FnvCpu& s);
void f_00c905b0(FnvCpu& s)
{
    if (obsaabb::active.load(std::memory_order_relaxed) && s.ecx && M16(s.ecx + 4u) != 0 && M16(s.ecx + 6u) == 1)
    {
        std::lock_guard<std::mutex> lk(obsaabb::mu);
        obsaabb::erase(s.ecx);
    }
    f_00c905b0_orig(s);
}

void f_00c8d390_orig(FnvCpu& s);
void f_00c8d390(FnvCpu& s)
{
    static const char* mode = getenv("FNV_OBS_AABB_CACHE");
    static const bool diag = getenv("FNV_OBS_DIAG") != nullptr;
    if (!s.ecx) return f_00c8d390_orig(s);   // some callers pass this == 0; the original takes its empty path
    // Cache only for UpdateObstacleBounds (return address 0x006c26ee): other callers (stream loading, body
    // building) run while shapes are being created/destroyed, so a shape pointer can be recycled.
    if (M32(s.esp) != 0x006c26eeu) return f_00c8d390_orig(s);
    uint32_t inner = M32(s.ecx + 8);
    uint32_t shape = inner ? M32(inner + 0x10) : 0;
    uint32_t outp = M32(s.esp + 4);   // capture before _orig moves s.esp
    auto t0 = std::chrono::steady_clock::now();
    if (shape && mode && strcmp(mode, "check") == 0) {
        uint32_t fp[11];
        obsaabb::fingerprint(shape, fp);
        bool have = false, fresh = false;
        uint8_t cached[32];
        {
            std::lock_guard<std::mutex> lk(obsaabb::mu);
            if (const obsaabb::Entry* e = obsaabb::find(shape)) {
                have = true; fresh = !memcmp(e->fp, fp, sizeof fp);
                memcpy(cached, e->aabb, 32);
            }
        }
        f_00c8d390_orig(s);
        if (have && fresh) {
            ++obsaabb::checks;
            if (memcmp(cached, (const void*)(uintptr_t)outp, 32) != 0) {
                ++obsaabb::mismatches;
                char b[160];
                snprintf(b, sizeof b, "[obs] AABB cache MISMATCH shape %08x (checks %llu mismatches %llu)\n",
                         shape, (unsigned long long)obsaabb::checks, (unsigned long long)obsaabb::mismatches);
                fnv_host_log(b);
            }
        } else {
            if (have) ++obsaabb::fp_misses;
            std::lock_guard<std::mutex> lk(obsaabb::mu); obsaabb::store(shape, fp, (const uint8_t*)(uintptr_t)outp);
        }
        static uint32_t last_rep;
        if (g_present_count - last_rep >= 1800) {
            last_rep = g_present_count;
            char b[200];
            snprintf(b, sizeof b, "[obs] AABB cache check: %llu checks, %llu mismatches, %llu fingerprint misses, %llu released, %llu clears\n",
                     (unsigned long long)obsaabb::checks, (unsigned long long)obsaabb::mismatches,
                     (unsigned long long)obsaabb::fp_misses, (unsigned long long)obsaabb::released, (unsigned long long)obsaabb::clears);
            fnv_host_log(b);
        }
    } else if (shape && mode && strcmp(mode, "1") == 0) {
        uint32_t fp[11];
        obsaabb::fingerprint(shape, fp);
        bool hit = false;
        {
            std::lock_guard<std::mutex> lk(obsaabb::mu);
            const obsaabb::Entry* e = obsaabb::find(shape);
            if (e && !memcmp(e->fp, fp, sizeof fp)) { memcpy((void*)(uintptr_t)outp, e->aabb, 32); hit = true; }
            else if (e) ++obsaabb::fp_misses;
        }
        if (hit) {
            ++obsaabb::hits;
            s.eax = outp;
            s.esp += 8;                        // as the original's ret 4: return address + the out pointer
        } else {
            ++obsaabb::misses;
            f_00c8d390_orig(s);
            std::lock_guard<std::mutex> lk(obsaabb::mu); obsaabb::store(shape, fp, (const uint8_t*)(uintptr_t)outp);
        }
    } else {
        f_00c8d390_orig(s);
    }
    if (diag) {
        uint64_t took = (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
        __atomic_add_fetch(&obsdiag::ga_calls, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&obsdiag::ga_ns, took, __ATOMIC_RELAXED);
        uint64_t m = __atomic_load_n(&obsdiag::ga_max, __ATOMIC_RELAXED);
        while (took > m && !__atomic_compare_exchange_n(&obsdiag::ga_max, &m, took, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    }
}

// ---- scenegraph upward/downward-pass skips ------------------------------------------------------------------------
// Flat side table of last-seen world bounds for the upward-pass skip (open-addressed, no dynamic alloc).
struct UpBound { uint32_t key; float b[4]; };
static UpBound g_upbound[1 << 16];
static bool upbound_unchanged(uint32_t node, const float* cur)
{
    uint32_t h = ((node * 2654435761u) >> 16) & ((1 << 16) - 1);
    for (int i = 0; i < 8; ++i)
    {
        UpBound& e = g_upbound[(h + i) & ((1 << 16) - 1)];
        if (e.key == node)
        {
            bool same = true;
            for (int k = 0; k < 4; ++k) if (e.b[k] != cur[k]) same = false;
            for (int k = 0; k < 4; ++k) e.b[k] = cur[k];
            return same;
        }
        if (e.key == 0) { e.key = node; for (int k = 0; k < 4; ++k) e.b[k] = cur[k]; return false; }
    }
    return false;
}

// MB upward-pass dedup state: BSMultiBoundNode::UpdateUpwardPass calls UpdateWorldBound twice; between the two calls
// only ancestors' bounds change, never this node's children's, so the second merge is provably redundant.
static int g_mb_in = 0; static uint32_t g_mb_node = 0; static int g_mb_count = 0;

extern uint32_t g_pal_world_w, g_pal_world_h;   // pal_d3d9.cpp
int g_fnv_ui_window = 0;   // set around InterfaceManager::DrawInterface_Screen (game thread only)

void pal_d3d9_ui_begin();   // pal_d3d9.cpp
void f_007134d0_orig(FnvCpu& s);
void f_007134d0(FnvCpu& s)   // InterfaceManager::DrawInterface_Screen: the interface starts (OP_UI_BEGIN: a renderer with a
{                            // lower world resolution upscales the world here and draws the interface at native size)
    // Always emit: at native resolution g_pal_world_w is 0, but with FXAA on the renderer still routes the world
    // through its stand-in (resize() sets world_w = back-buffer size), and only this packet switches it to the real
    // back buffer before the interface draws. Gated on g_pal_world_w, the UI drew into the stand-in and got FXAA'd
    // with the world at present. The renderers no-op ui_begin() when there is no stand-in.
    pal_d3d9_ui_begin();
    g_fnv_ui_window = 1;
    f_007134d0_orig(s);
    g_fnv_ui_window = 0;
}

void f_00c3a5e0_orig(FnvCpu& s);
void f_00c3a5e0(FnvCpu& s)   // BSMultiBoundNode::UpdateUpwardPass (thiscall): FNV_UPWARD_SKIP (default on) skips the
{                           // pass when this node's world bound is bitwise unchanged since its last call and there is
    static const int on = getenv("FNV_UPWARD_SKIP") ? atoi(getenv("FNV_UPWARD_SKIP")) : 0;   // default off since 2026-12-16 (fps-neutral)   // no portal/room provider at +0xac (ancestors already include an unchanged child). The provider path always runs.
    uint32_t self = M32(s.ecx);
    if (levstat::on())
    {
        levstat::add(levstat::kUpCalls);
        uint32_t t = s.ecx, tb = M32(t + 0x20u);
        if (!M32(t + 0xacu) && tb)
        {
            float cur[4] = {occ::F(tb), occ::F(tb + 4), occ::F(tb + 8), occ::F(tb + 0xc)};
            static UpBound probe[1 << 12];   // separate table: what the skip would decide with the real this
            uint32_t h = ((t * 2654435761u) >> 20) & ((1 << 12) - 1);
            UpBound& e = probe[h];
            if (e.key == t && !memcmp(e.b, cur, 16)) levstat::add(levstat::kUpSkipThis);
            e.key = t; memcpy(e.b, cur, 16);
        }
    }
    if (on && self && !M32(self + 0xacu))
    {
        uint32_t b = M32(self + 0x20u);
        if (b)
        {
            float cur[4] = {occ::F(b), occ::F(b + 4), occ::F(b + 8), occ::F(b + 0xc)};
            if (upbound_unchanged(self, cur)) { if (levstat::on()) levstat::add(levstat::kUpSkip); return; }
        }
    }
    g_mb_in = 1; g_mb_node = self; g_mb_count = 0;
    f_00c3a5e0_orig(s);
    g_mb_in = 0;
}

void f_00c47250_orig(FnvCpu& s);
void f_00c47250(FnvCpu& s)   // BSMultiBoundNode::UpdateWorldBound: FNV_MB_DEDUP (default on) suppresses the REDUNDANT
{                           // second merge within one UpdateUpwardPass invocation (see g_mb_* above).
    static const int on = getenv("FNV_MB_DEDUP") ? atoi(getenv("FNV_MB_DEDUP")) : 0;   // default off since 2026-12-16 (fps-neutral)
    if (levstat::on() && g_mb_in) levstat::add(levstat::kMbCalls);
    if (on && g_mb_in && M32(s.ecx) == g_mb_node && ++g_mb_count >= 2) { if (levstat::on()) levstat::add(levstat::kMbSkip); return; }
    f_00c47250_orig(s);
}

// ---- animation update timing (FNV_ANIM_DIAG=1) -------------------------------------------------------------------
namespace animdiag
{
static const bool on = getenv("FNV_ANIM_DIAG") != nullptr;
__thread uint64_t ns[2] = {};
__thread uint32_t n[2] = {};
__thread uint32_t frame_count = 0;
void timed(int id, FnvCpu& s, void (*orig)(FnvCpu&))
{
    if (!on) { orig(s); return; }
    auto t0 = std::chrono::steady_clock::now();
    orig(s);
    ns[id] += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
    ++n[id];
}
void report()
{
    static uint64_t last_ns[2] = {};
    static uint32_t last_n[2] = {};
    char b[256];
    snprintf(b, sizeof b, "[anim] UpdateSceneGraphNoController %.2f ms/frame (%.1f calls) | ParallelUpdateAnimationScenegraph %.2f ms/frame (%.1f calls)\n",
             (double)(ns[0] - last_ns[0]) / 300.0 / 1e6, (double)(n[0] - last_n[0]) / 300.0,
             (double)(ns[1] - last_ns[1]) / 300.0 / 1e6, (double)(n[1] - last_n[1]) / 300.0);
    fnv_host_log(b);
    memcpy(last_ns, ns, sizeof ns);
    memcpy(last_n, n, sizeof n);
}
}  // namespace animdiag
// ---- AI task timing (FNV_AI_DIAG=1) ---------------------------------------------------------------------------
namespace aidiag
{
static const bool on = getenv("FNV_AI_DIAG") != nullptr;
__thread uint64_t ns[8] = {};
__thread uint32_t n[8] = {};
__thread uint32_t frames = 0;
void timed(int id, FnvCpu& s, void (*orig)(FnvCpu&))
{
    if (!on) { orig(s); return; }
    auto t0 = std::chrono::steady_clock::now();
    orig(s);
    ns[id] += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
    ++n[id];
}
void report()
{
    static uint64_t last_ns[8] = {};
    static uint32_t last_n[8] = {};
    char b[512];
    snprintf(b, sizeof b,
             "[ai] Main_UpdateNonRenderSafeAITasks %.2f | ExecuteTask %.2f (%.1f) | UpdateCellAnimations %.2f (%.1f) | UpdateMagicTempEffects %.2f (%.1f) | ReconcileDetection %.2f (%.1f) | UpdateNonRenderSafeStuff %.2f (%.1f) | TaskQueue_ProcessQueue %.2f (%.1f) | CombatManager_UpdateMainThread %.2f (%.1f)  [ms/frame]\n",
             (double)(ns[0] - last_ns[0]) / 300.0 / 1e6,
             (double)(ns[1] - last_ns[1]) / 300.0 / 1e6, (double)(n[1] - last_n[1]) / 300.0,
             (double)(ns[2] - last_ns[2]) / 300.0 / 1e6, (double)(n[2] - last_n[2]) / 300.0,
             (double)(ns[3] - last_ns[3]) / 300.0 / 1e6, (double)(n[3] - last_n[3]) / 300.0,
             (double)(ns[4] - last_ns[4]) / 300.0 / 1e6, (double)(n[4] - last_n[4]) / 300.0,
             (double)(ns[5] - last_ns[5]) / 300.0 / 1e6, (double)(n[5] - last_n[5]) / 300.0,
             (double)(ns[6] - last_ns[6]) / 300.0 / 1e6, (double)(n[6] - last_n[6]) / 300.0,
             (double)(ns[7] - last_ns[7]) / 300.0 / 1e6, (double)(n[7] - last_n[7]) / 300.0);
    fnv_host_log(b);
    memcpy(last_ns, ns, sizeof ns);
    memcpy(last_n, n, sizeof n);
}
}  // namespace aidiag
void f_0086f6a0_orig(FnvCpu& s);
void f_0086f6a0(FnvCpu& s)
{
    aidiag::timed(0, s, f_0086f6a0_orig);
    if (aidiag::on && ++aidiag::frames % 300 == 0) aidiag::report();
}   // Main_UpdateNonRenderSafeAITasks
void f_008c7190_orig(FnvCpu& s);
void f_008c7190(FnvCpu& s) { aidiag::timed(1, s, f_008c7190_orig); }   // AILinearTaskThread::ExecuteTask
void f_00453550_orig(FnvCpu& s);
void f_00453550(FnvCpu& s) { aidiag::timed(2, s, f_00453550_orig); }   // TES::UpdateCellAnimations
void f_0096c240_orig(FnvCpu& s);
void f_0096c240(FnvCpu& s) { aidiag::timed(3, s, f_0096c240_orig); }   // ProcessLists::UpdateMagicTempEffects
void f_0096c710_orig(FnvCpu& s);
void f_0096c710(FnvCpu& s) { aidiag::timed(4, s, f_0096c710_orig); }   // ProcessLists_ReconcileDetectionDataForActor
void f_009781d0_orig(FnvCpu& s);
void f_009781d0(FnvCpu& s) { aidiag::timed(5, s, f_009781d0_orig); }   // ProcessLists_UpdateNonRenderSafeStuff
void f_0087a790_orig(FnvCpu& s);
void f_0087a790(FnvCpu& s) { aidiag::timed(6, s, f_0087a790_orig); }   // TaskQueueInterface_ProcessQueue
void f_00991600_orig(FnvCpu& s);
void f_00991600(FnvCpu& s) { aidiag::timed(7, s, f_00991600_orig); }   // CombatManager_UpdateMainThread

// ---- packed task unpack timing (FNV_TASK_DIAG=1) ---------------------------------------------------------------
namespace taskdiag
{
static const bool on = getenv("FNV_TASK_DIAG") != nullptr;
__thread uint64_t ns[64] = {};
__thread uint32_t n[64] = {};
__thread uint32_t frames = 0;
void timed(FnvCpu& s, void (*orig)(FnvCpu&))
{
    if (!on) { orig(s); return; }
    uint32_t task = M32(s.esp + 4);
    uint32_t type = task ? M32(task) : 0;
    auto t0 = std::chrono::steady_clock::now();
    orig(s);
    if (type < 64)
    {
        ns[type] += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
        ++n[type];
    }
}
void report()
{
    char b[1024];
    int off = snprintf(b, sizeof b, "[task] per-type ms per 300 unpack calls:");
    for (int i = 0; i < 64 && off < (int)sizeof b - 32; ++i)
        if (n[i]) off += snprintf(b + off, sizeof b - off, " %d:%.2f(%.1f)", i, (double)ns[i] / 300.0 / 1e6, (double)n[i] / 300.0);
    fnv_host_log(b);
    memset(ns, 0, sizeof ns);
    memset(n, 0, sizeof n);
}
}  // namespace taskdiag
void f_0087b990_orig(FnvCpu& s);
void f_0087b990(FnvCpu& s)
{
    taskdiag::timed(s, f_0087b990_orig);
    if (taskdiag::on && ++taskdiag::frames % 300 == 0) taskdiag::report();
}   // TaskQueueInterface::TaskUnpackFunc
void f_0087a7d0_orig(FnvCpu& s);
void f_0087a7d0(FnvCpu& s)
{
    if (!taskdiag::on) { f_0087a7d0_orig(s); return; }
    auto t0 = std::chrono::steady_clock::now();
    f_0087a7d0_orig(s);
    static uint64_t tot = 0;
    static uint32_t cnt = 0;
    tot += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
    if (++cnt % 300 == 0)
    {
        char b[128];
        snprintf(b, sizeof b, "[task] Process %.2f ms/frame (%.1f calls)\n", (double)tot / 300.0 / 1e6, (double)cnt / 300.0);
        fnv_host_log(b);
        tot = 0;
    }
}   // PackedTaskQueueProcessor::Process

// ---- Havok world mutex (FNV_HAVOK_LOCK=1) -------------------------------------------------------------------------------
// World-level serialization, not leaf entry points: the task functions touch shared hkpSimulation state through
// virtual dispatch (UpdateAnimObjFromTask has exactly one indirect call), so locking named leaf functions misses
// most of it. Locking the whole physics step plus both Havok-touching task functions on one recursive mutex
// makes every Havok access from the main thread and the splitter pool mutually exclusive; scene-graph-only
// work (UpdateAnimSceneGraph, MarkNodeIfCheckFails) runs lock-free in parallel with it.
namespace havoklock
{
std::recursive_mutex mu;
const bool on = getenv("FNV_HAVOK_LOCK") != nullptr;
}  // namespace havoklock
void f_00c6ae70_orig(FnvCpu& s);
void f_00c6ae70(FnvCpu& s)
{
    // FNV_HAVOK_MT=1: force the multithreaded step path (flag byte 0x12677a2 == 0). hkpWorld_initMtStep
    // bails if the world is not MT-configured, so this falls back to stepDeltaTime when unsupported.
    static const bool mt = getenv("FNV_HAVOK_MT") && atoi(getenv("FNV_HAVOK_MT")) != 0;
    if (getenv("FNV_HAVOK_MT_LOG"))
    {
        static uint32_t n;
        if (++n % 600 == 0)
        {
            char b[192];
            snprintf(b, sizeof b, "[havok] world=%08x +0x30=%u +0x50=%u flag=%u jobq=%08x\n", s.ecx,
                     M32(s.ecx + 0x30u), M32(s.ecx + 0x50u), M8(0x12677a2u), M32(0x12677d0u));
            fnv_host_log(b);
        }
    }
    if (mt) M8(0x12677a2u) = 0;
    if (!havoklock::on) { f_00c6ae70_orig(s); return; }
    std::lock_guard<std::recursive_mutex> lk(havoklock::mu);
    f_00c6ae70_orig(s);
}
void f_0087cf50_orig(FnvCpu& s);
void f_0087cf50(FnvCpu& s)
{
    if (!havoklock::on) { f_0087cf50_orig(s); return; }
    std::lock_guard<std::recursive_mutex> lk(havoklock::mu);
    f_0087cf50_orig(s);
}
void f_0087cfb0_orig(FnvCpu& s);
void f_0087cfb0(FnvCpu& s)
{
    if (!havoklock::on) { f_0087cfb0_orig(s); return; }
    std::lock_guard<std::recursive_mutex> lk(havoklock::mu);
    f_0087cfb0_orig(s);
}
void f_00c8d1d0_orig(FnvCpu& s);
void f_00c8d1d0(FnvCpu& s)
{
    if (!havoklock::on) { f_00c8d1d0_orig(s); return; }
    static const bool log = getenv("FNV_SETPOSROT_LOG") != nullptr;
    if (log)
    {
        char b[160];
        snprintf(b, sizeof b, "[setposrot] tid=%ld ret=%08x this=%08x\n", (long)pthread_self(), M32(s.esp), s.ecx);
        fnv_host_log(b);
    }
    std::lock_guard<std::recursive_mutex> lk(havoklock::mu);
    f_00c8d1d0_orig(s);
}

// ---- parallel task splitter pool (FNV_PAR_WORKERS=<threads incl. main>, default 1 = original) -------------------
// BSParallelTaskManager is built with exactly one worker thread, so all "parallel" animation/Havok/cell work runs
// on it while the main thread waits. The range splitter (0xc44d90) grabs indices via InterlockedIncrement on the
// work object's +0xc counter, so it is safe to run on several guest threads at once. This hook bypasses the
// manager's worker threads: when RunTask_0 receives the splitter, the work object is split across this pool
// (plus the main thread) instead of StartThreads/CallStoredCallback/WaitForWorkers.
namespace parworkers
{
int want = [] { const char* e = getenv("FNV_PAR_WORKERS"); int n = e ? atoi(e) : 1; return n > 8 ? 8 : n; }();
struct W { FnvCpu* cpu = nullptr; uint32_t arena_owner = 0; };
W wk[8];
int nwk = 0;
pthread_mutex_t mx = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t cv = PTHREAD_COND_INITIALIZER, done_cv = PTHREAD_COND_INITIALIZER;
uint32_t generation = 0, work_fn = 0, work_arg = 0;
int done_count = 0;
void wfn(void* p)
{
    int id = (int)(intptr_t)p;
    fnv_host_set_thread_name(0, "parwork");
    wk[id].cpu = fnv_host_guest_thread_cpu(1u << 20);
    if (!wk[id].cpu) return;
    // Replicate BSParallelTaskThread::OnStartup (0x00c448f0): allocate this thread's Havok TemporaryArena
    // via EnsureArenaAllocated (0x00c80130) — hkBaseSystem_initThread is the per-thread Havok setup the
    // manager worker gets and a bare guest thread lacks; without it Havok task functions corrupt state.
    wk[id].arena_owner = (uint32_t)(uintptr_t)low_calloc(8, 1);
    if (wk[id].arena_owner)
    {
        uint32_t owner = wk[id].arena_owner;
        fnv_guest_call(*wk[id].cpu, 0x00c80130u, &owner, 1);
    }
    uint32_t mygen = 0;
    for (;;)
    {
        pthread_mutex_lock(&mx);
        while (generation == mygen) pthread_cond_wait(&cv, &mx);
        mygen = generation;
        uint32_t fn = work_fn, arg = work_arg;
        pthread_mutex_unlock(&mx);
        FnvCpu& c = *wk[id].cpu;
        fnv_guest_call(c, fn, &arg, 1);
        pthread_mutex_lock(&mx);
        if (++done_count >= nwk) pthread_cond_signal(&done_cv);
        pthread_mutex_unlock(&mx);
    }
}
bool ensure_pool()
{
    static int state = 0;
    if (state) return state == 1;
    state = 2;
    if (want < 2 || !fnv_host_guest_thread_cpu) return false;
    nwk = want - 1;
    for (int i = 0; i < nwk; ++i)
    {
        pthread_t t;
        if (pthread_create(&t, nullptr, [](void* p) -> void* { wfn(p); return nullptr; }, (void*)(intptr_t)i)) return false;
        pthread_detach(t);
    }
    state = 1;
    return true;
}
bool run_splitter(FnvCpu& s, uint32_t fn, uint32_t arg)
{
    if (!ensure_pool()) return false;
    pthread_mutex_lock(&mx);
    work_fn = fn; work_arg = arg; done_count = 0;
    ++generation;
    pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&mx);
    if (!getenv("FNV_PAR_WORKERS_NOHELP"))
        fnv_guest_call(s, fn, &arg, 1);   // main thread helps
    pthread_mutex_lock(&mx);
    while (done_count < nwk) pthread_cond_wait(&done_cv, &mx);
    pthread_mutex_unlock(&mx);
    return true;
}
}  // namespace parworkers

// ---- deferred parallel animation update (FNV_ANIM_PAR=<threads incl. main>, default 0 = off) --------------------
// Animation::UpdateSceneGraphNoController (9.54 ms/frame, 18 calls at the porch) updates one actor's root node and
// is independent per actor, but callers invoke it synchronously. Queue the calls and flush them in parallel on
// worker guest threads at Present (one frame of animation lag); the original still applies its own deferral logic
// when run. Queue cap falls back to synchronous execution so a missing Present cannot stall loading.
namespace animpar
{
int nthreads = [] { const char* e = getenv("FNV_ANIM_PAR"); int n = e ? atoi(e) : 0; return n > 8 ? 8 : n; }();
thread_local bool worker = false;
struct W { FnvCpu* cpu = nullptr; };
W wk[8];
int nwk = 0;
pthread_mutex_t mx = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t cv = PTHREAD_COND_INITIALIZER, done_cv = PTHREAD_COND_INITIALIZER;
uint32_t generation = 0, next_idx = 0, nitems = 0, done_count = 0;
std::vector<uint32_t> pending, items;
void wfn(void* p)
{
    int id = (int)(intptr_t)p;
    fnv_host_set_thread_name(0, "animpar");
    wk[id].cpu = fnv_host_guest_thread_cpu(1u << 20);
    if (!wk[id].cpu) return;
    worker = true;
    uint32_t mygen = 0;
    for (;;)
    {
        pthread_mutex_lock(&mx);
        while (generation == mygen) pthread_cond_wait(&cv, &mx);
        mygen = generation;
        pthread_mutex_unlock(&mx);
        for (;;)
        {
            uint32_t i = __atomic_add_fetch(&next_idx, 1u, __ATOMIC_ACQ_REL) - 1;
            if (i >= nitems) break;
            FnvCpu& c = *wk[id].cpu;
            c.ecx = items[i];
            fnv_guest_call(c, 0x00493bd0u, nullptr, 0);
        }
        pthread_mutex_lock(&mx);
        if (++done_count >= nwk) pthread_cond_signal(&done_cv);
        pthread_mutex_unlock(&mx);
    }
}
bool ensure_pool()
{
    static int state = 0;
    if (state) return state == 1;
    state = 2;
    if (nthreads < 2 || !fnv_host_guest_thread_cpu) return false;
    nwk = nthreads - 1;
    for (int i = 0; i < nwk; ++i)
    {
        pthread_t t;
        if (pthread_create(&t, nullptr, [](void* p) -> void* { wfn(p); return nullptr; }, (void*)(intptr_t)i)) return false;
        pthread_detach(t);
    }
    state = 1;
    return true;
}
bool on() { return nthreads >= 2; }
void enqueue(uint32_t self, void (*orig)(FnvCpu&), FnvCpu& s)
{
    if (!ensure_pool())
    {
        orig(s);
        return;
    }
    pthread_mutex_lock(&mx);
    if (pending.size() < 512) pending.push_back(self);
    else
    {
        pthread_mutex_unlock(&mx);
        orig(s);   // queue full: run now rather than stall
        return;
    }
    pthread_mutex_unlock(&mx);
}
void flush()
{
    if (!nthreads || !ensure_pool()) return;
    pthread_mutex_lock(&mx);
    if (pending.empty()) { pthread_mutex_unlock(&mx); return; }
    items.swap(pending);
    nitems = (uint32_t)items.size(); next_idx = 0; done_count = 0;
    ++generation;
    pthread_cond_broadcast(&cv);
    while (done_count < nwk) pthread_cond_wait(&done_cv, &mx);
    pthread_mutex_unlock(&mx);
}
}  // namespace animpar
void animpar_flush() { animpar::flush(); }
void f_00493bd0_orig(FnvCpu& s);
void f_00493bd0(FnvCpu& s)
{
    if (animpar::on() && !animpar::worker) { animpar::enqueue(s.ecx, f_00493bd0_orig, s); return; }
    // FNV_HAVOK_LOCK: this function reaches Havok through one virtual call (bhkRigidBody::SetPosRot), so pool
    // workers running it concurrently race on shared simulation state. Serialize the whole function.
    if (havoklock::on)
    {
        std::lock_guard<std::recursive_mutex> lk(havoklock::mu);
        animdiag::timed(0, s, f_00493bd0_orig);
    }
    else
        animdiag::timed(0, s, f_00493bd0_orig);
}   // Animation::UpdateSceneGraphNoController
void f_0096c970_orig(FnvCpu& s);
void f_0096c970(FnvCpu& s)
{
    animdiag::timed(1, s, f_0096c970_orig);
    if (animdiag::on && ++animdiag::frame_count % 300 == 0) animdiag::report();
}
static bool refskip(uint32_t node)
{
    static const int on = getenv("FNV_REF_SKIP") ? atoi(getenv("FNV_REF_SKIP")) : 0;   // default off since 2026-12-16 (fps-neutral)   // default ON: hardened bound-sphere test passed the live test
    if (!on || !node) return false;
    if (M32(node + 0x30u) & 4u) return false;        // bit2: controllers / selective update -> always update
    return bound_offscreen(node);                    // merged world bound wholly outside the frustum
}
void f_00a5dd70_orig(FnvCpu& s);
static bool refskip_stat(uint32_t self)   // the lever's decision, plus FNV_LEVER_STATS counts
{
    bool skip = refskip(M32(self));
    if (levstat::on())
    {
        levstat::add(levstat::kRefCalls);
        if (skip) levstat::add(levstat::kRefSkip);
        bool fixed = !(M32(self + 0x30u) & 4u) && bound_offscreen(self);
        if (fixed) levstat::add(levstat::kRefSkipThis);
        bool ex = !(M32(self + 0x30u) & 4u) && levstat::exact_offscreen(self);
        if (ex) levstat::add(levstat::kRefSkipExact);
        if (skip && !levstat::exact_offscreen(self)) levstat::add(levstat::kRefVisSkip);
    }
    return skip;
}
// ---- parallel scene-graph update (FNV_PAR_UPDATE=<threads incl. the game thread>, default 0 = off) ----------------
// NiNode::UpdateDownwardPass (0x00a5dd70) recurses into children serially on the main thread (~10% of frame
// samples at the porch). When the root has no bound-merge flag (bit 19 of m_uFlags), the original's child loop is
// pure recursion with no parent-bound merging, so the root's own work can run first (children detached) and each
// child subtree can update on a worker with a copy of the 12-byte NiUpdateData. Only children whose vtable entry
// for this method is exactly 0x00a5dd70 (base NiNode implementation) are dispatched; anything else falls back to
// the serial original for the whole call.
// Which Havok step path runs (FNV_HAVOK_MT_LOG=1): single-threaded stepDeltaTime vs multithreaded
// stepMultithreaded, counted every 300 calls.
namespace havokmt {
static const bool log = getenv("FNV_HAVOK_MT_LOG") != nullptr;
static std::atomic<uint32_t> single{0}, multi{0};
void note(bool mt)
{
    if (!log) return;
    uint32_t n = mt ? ++multi : ++single;
    if (n % 300 == 0)
    {
        char b[128];
        snprintf(b, sizeof b, "[havok] steps: single %u, multithreaded %u\n", single.load(), multi.load());
        fnv_host_log(b);
    }
}
}  // namespace havokmt
void f_00c91b10_orig(FnvCpu& s);
void f_00c91b10(FnvCpu& s) { havokmt::note(false); f_00c91b10_orig(s); }
void f_00c93ae0_orig(FnvCpu& s);
void f_00c93ae0(FnvCpu& s) { havokmt::note(true); f_00c93ae0_orig(s); }

// Set by the BSParallelTaskThread::OnStartup hook (0x00c448f0): Havok's system exists and worker arenas may be
// allocated. Before that, parupdate stays serial.
std::atomic<bool> g_parupd_havok_ready{false};
void f_00c448f0_orig(FnvCpu& s);
void f_00c448f0(FnvCpu& s)
{
    g_parupd_havok_ready.store(true, std::memory_order_release);
    f_00c448f0_orig(s);
}
namespace parupdate
{
int nthreads = [] { const char* e = getenv("FNV_PAR_UPDATE"); int n = e ? atoi(e) : 0; return n > 8 ? 8 : n; }();
const bool slog = getenv("FNV_PAR_UPDATE_LOG") != nullptr;
thread_local bool worker = false;   // set in worker threads: never re-parallelize from a worker
struct W { FnvCpu* cpu = nullptr; uint32_t udata = 0; };
W wk[8];
int nwk = 0;
pthread_mutex_t mx = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t cv = PTHREAD_COND_INITIALIZER, done_cv = PTHREAD_COND_INITIALIZER;
uint32_t generation = 0, next_child = 0, nchildren = 0, uflags = 0;
uint32_t* kids = nullptr;           // child pointers for the current dispatch
int done_count = 0;
uint64_t st_frames = 0, st_ns = 0, st_fallback = 0;
void wfn(void* p)
{
    int id = (int)(intptr_t)p;
    fnv_host_set_thread_name(0, "pupd");
    wk[id].cpu = fnv_host_guest_thread_cpu(1u << 20);
    if (!wk[id].cpu) return;
    wk[id].udata = (uint32_t)(uintptr_t)low_calloc(16, 1);
    worker = true;
    uint32_t mygen = 0;
    bool arena_done = false;
    for (;;)
    {
        pthread_mutex_lock(&mx);
        while (generation == mygen) pthread_cond_wait(&cv, &mx);
        mygen = generation;
        // Havok thread setup (same as BSParallelTaskThread::OnStartup), deferred to first use: the
        // TemporaryArena must be allocated only after the Havok system exists. UpdateDownwardPass
        // reaches Havok through virtual calls; bare guest threads corrupt state without their arena.
        if (!arena_done)
        {
            arena_done = true;
            uint32_t arena_owner = (uint32_t)(uintptr_t)low_calloc(8, 1);
            if (arena_owner) fnv_guest_call(*wk[id].cpu, 0x00c80130u, &arena_owner, 1);
        }
        uint32_t ud = wk[id].udata;
        pthread_mutex_unlock(&mx);
        for (;;)
        {
            uint32_t i = __atomic_add_fetch(&next_child, 1u, __ATOMIC_ACQ_REL) - 1;
            if (i >= nchildren) break;
            FnvCpu& c = *wk[id].cpu;
            c.ecx = kids[i];
            uint32_t args[2] = { ud, uflags };
            fnv_guest_call(c, 0x00a5dd70u, args, 2);
        }
        pthread_mutex_lock(&mx);
        if (++done_count >= nwk) pthread_cond_signal(&done_cv);
        pthread_mutex_unlock(&mx);
    }
}
bool ensure_pool()
{
    static int state = 0;
    if (state) return state == 1;
    state = 2;
    if (nthreads < 2 || !fnv_host_guest_thread_cpu) return false;
    nwk = nthreads - 1;   // workers only; the game thread does the root's own work, then waits
    for (int i = 0; i < nwk; ++i)
    {
        pthread_t t;
        if (pthread_create(&t, nullptr, [](void* p) -> void* { wfn(p); return nullptr; }, (void*)(intptr_t)i)) return false;
        pthread_detach(t);
    }
    state = 1;
    return true;
}
int slot_of(uint32_t root)
{
    static int slot = -2;
    if (slot != -2) return slot;
    uint32_t vt = M32(root);
    for (int i = 0; i < 64; ++i) if (M32(vt + 4 * i) == 0x00a5dd70u) { slot = i; return slot; }
    return (slot = -1);
}
bool try_parallel(FnvCpu& s)
{
    if (!nthreads || worker || !g_parupd_havok_ready.load(std::memory_order_acquire)) return false;
    uint32_t self = s.ecx;
    if (!self) return false;
    static int diag_done = 0;
    uint16_t count = M16(self + 0xa4u);                  // m_kChildren.m_usSize
    if (count < 6) return false;
    int slot = slot_of(self);
    if (slot < 0) { if (!diag_done) { fnv_host_log("[parupd] reject: vtable slot not found\n"); diag_done = 1; } return false; }
    uint32_t base = M32(self + 0xa0u);                   // m_kChildren.m_pBase
    if (!base) return false;
    for (uint16_t i = 0; i < count; ++i)
    {
        uint32_t child = M32(base + 4 * i);
        if (!child || M32(M32(child) + 4 * slot) != 0x00a5dd70u)
        {
            if (!diag_done) { char b[160]; snprintf(b, sizeof b, "[parupd] reject: child %u/%u vtable fn %08x (want 00a5dd70)\n", i, count, child ? M32(M32(child) + 4 * slot) : 0); fnv_host_log(b); diag_done = 1; }
            return false;
        }
    }
    if (!ensure_pool()) return false;
    uint32_t udata = M32(s.esp + 4), flags = M32(s.esp + 8);
    auto t0 = slog ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    // root's own work only: hide the children, run the original, restore
    M16(self + 0xa4u) = 0;
    f_00a5dd70_orig(s);
    M16(self + 0xa4u) = count;
    // dispatch children (workers copy the UpdateData into their own buffer first)
    kids = new uint32_t[count];
    for (uint16_t i = 0; i < count; ++i) kids[i] = M32(base + 4 * i);
    pthread_mutex_lock(&mx);
    nchildren = count; uflags = flags; next_child = 0; done_count = 0;
    for (int i = 0; i < nwk; ++i)
        memcpy((void*)wk[i].udata, (const void*)udata, 12);
    ++generation;
    pthread_cond_broadcast(&cv);
    while (done_count < nwk) pthread_cond_wait(&done_cv, &mx);
    pthread_mutex_unlock(&mx);
    // BoundFlag19: the original merges child bounds into the parent's (first non-zero bound wins, then Merge
    // the rest). Sphere union is order-independent, so replicate it now that all children have updated.
    if (M32(self + 0x30u) & (1u << 19))
    {
        if (!(M32(self + 0x30u) & (1u << 13)))
        {
            uint32_t pb = M32(self + 0x20u);
            if (pb) { float z = 0.0f; memcpy((void*)(uintptr_t)(pb + 12), &z, 4); }
            int first = -1;
            for (uint16_t i = 0; i < count; ++i)
            {
                uint32_t cb = M32(kids[i] + 0x20u);
                if (cb && occ::F(cb + 12) != 0.0f) { first = i; break; }
            }
            if (first >= 0)
            {
                s.ecx = self;
                fnv_guest_call(s, 0x005467e0u, nullptr, 0);   // EnsureWorldBound
                uint32_t pb2 = M32(self + 0x20u), cb = M32(kids[first] + 0x20u);
                memcpy((void*)pb2, (const void*)cb, 16);
                for (uint16_t j = first + 1; j < count; ++j)
                {
                    uint32_t c2 = M32(kids[j] + 0x20u);
                    if (c2 && occ::F(c2 + 12) != 0.0f) { s.ecx = pb2; fnv_guest_call(s, 0x00a7f3f0u, &c2, 1); }   // NiBound::Merge
                }
            }
        }
        else
        {
            s.ecx = self;
            fnv_guest_call(s, 0x005467e0u, nullptr, 0);
        }
    }
    delete[] kids; kids = nullptr;
    if (slog)
    {
        uint64_t ns = (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
        uint64_t f = __atomic_add_fetch(&st_frames, 1ull, __ATOMIC_RELAXED);
        __atomic_add_fetch(&st_ns, ns, __ATOMIC_RELAXED);
        if (f % 300 == 0)
        {
            char b[160];
            snprintf(b, sizeof b, "[parupd] dispatched %llu calls, avg %.2f ms/call (workers %d)\n",
                     (unsigned long long)f, (double)__atomic_load_n(&st_ns, __ATOMIC_RELAXED) / f / 1e6, nwk);
            fnv_host_log(b);
        }
    }
    return true;
}
}  // namespace parupdate
thread_local int pu_depth = 0;
void f_00a5dd70(FnvCpu& s)
{
    if (refskip_stat(s.ecx)) return;
    if (++pu_depth == 1 && parupdate::try_parallel(s)) { --pu_depth; return; }
    f_00a5dd70_orig(s);
    --pu_depth;
}
void f_00a59f90_orig(FnvCpu& s);
void f_00a59f90(FnvCpu& s) { if (refskip_stat(s.ecx)) return; f_00a59f90_orig(s); }   // NiAVObject::UpdateDownwardPass

// "Interior Lighting" Fast/Full: the light cap of the SM2 pass builder (see f_00bdf790 below). Fast = at most 2
// lights per object where that drops <= 30% of its light (one pass instead of 7-9; Prospector Saloon 17.7 -> 25 fps,
// duller sheen), Full = the game's passes. lighting=fast|full (default fast); FNV_MAX_LIGHTS / FNV_LIGHT_LOSS override.
// The engine caches an object's passes, so a change shows as objects are rebuilt (at the latest on the next load).
namespace lightcap {
int g_fast = -1;                                 // -1: not read yet (port.ini needs the docs path from main)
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
const float kLoss = getenv("FNV_LIGHT_LOSS") ? (float)atof(getenv("FNV_LIGHT_LOSS")) : 0.3f;
int max_lights() { return fast() ? (kMaxEnv > 0 ? kMaxEnv : 2) : 0; }

// Env-map reflections, off by default (FNV_ENVMAP=1 / port.ini reflections=on restore them; clone Saloon 14.9 -> 18.2 fps,
// Strip +2%, no visible change in the test shots): GetRenderPasses_2x adds BSSM_2x_ENVMAP plus a
// BSSM_FOG pass (the fog has to follow the additive env pass) for every object whose property flags (+0x20) have
// 0x80 (doAmbientExtra = flag 0x80 && enabled-pass bit 8). The flag is hidden for the call, so such objects keep their
// single lighting pass. Prospector Saloon: 89 of 429 geometries had these 2 extra passes (~190 of 684 draws).
// Projected env maps (0x20000, which force the env pass) are left alone.
int g_envmap = -1;
bool envmap()
{
    if (g_envmap < 0)
    {
        const char* v = portini::get("reflections");
        g_envmap = getenv("FNV_ENVMAP") ? atoi(getenv("FNV_ENVMAP")) != 0 : (v && !strcmp(v, "on"));   // default off
    }
    return g_envmap;
}
uint64_t env_dropped;

void option_callback(FnvCpu& s)   // cdecl(option); value 0 = Full, 1 = Fast
{
    uint32_t opt = M32(s.esp + 4), sm = M32(0x011daac0u);
    if (sm && (M32(sm + 0x1a8) & 0x20))
    {
        bool want = M32(opt + 0x14) == 1;
        if (want != fast())
        {
            g_fast = want;
            portini::set("lighting", want ? "fast" : "full");
            fnv_host_log(want ? "[settings] interior lighting fast\n" : "[settings] interior lighting full\n");
        }
    }
    else
    {
        M32(opt + 0x14) = fast() ? 1 : 0;
        M32(opt + 0x18) = 1;
    }
    hret(s, 0, 0);
}
}  // namespace lightcap

namespace drawdist {
void option_callback(FnvCpu& s)   // cdecl(option); value 0 Full .. 4 Very Near
{
    uint32_t opt = M32(s.esp + 4), sm = M32(0x011daac0u);
    if (sm && (M32(sm + 0x1a8) & 0x20))
    {
        uint32_t want = M32(opt + 0x14);
        if (want < 5 && (int)want != level())
        {
            g_level = (int)want;
            portini::set("drawdist", kNames[want]);
            char b[64];
            snprintf(b, sizeof b, "[settings] draw distance %s\n", kNames[want]);
            fnv_host_log(b);
        }
    }
    else
    {
        M32(opt + 0x14) = (uint32_t)level();
        M32(opt + 0x18) = 1;
    }
    hret(s, 0, 0);
}
void strip_option_callback(FnvCpu& s)   // cdecl(option); value 0 Low (3000 units in the Strip) .. 1 High (regular setting)
{
    uint32_t opt = M32(s.esp + 4), sm = M32(0x011daac0u);
    if (sm && (M32(sm + 0x1a8) & 0x20))
    {
        uint32_t want = M32(opt + 0x14);
        if (want < 2 && (int)want != g_strip)
        {
            g_strip = (int)want;
            portini::set("stripdraw", kStripNames[want]);
            char b[64];
            snprintf(b, sizeof b, "[settings] strip draw distance %s\n", kStripNames[want]);
            fnv_host_log(b);
        }
    }
    else
    {
        M32(opt + 0x14) = (uint32_t)strip_level();
        M32(opt + 0x18) = 1;
    }
    hret(s, 0, 0);
}
}  // namespace drawdist

// "FPS Cap" (port.ini fpscap=<fps>, 0 = none; default 60; the choices follow the display's refresh rate: pal_display.h;
// FNV_FPS_CAP=<n> overrides, 0 = uncapped; headless benchmarks (FNV_BENCH) are never capped) and "FPS Counter" Off/On
// (port.ini fpscounter, default on; FNV_FPS=0 hides it). The cap is applied at the game thread's Present (pal_d3d9.cpp
// dv_Present).
namespace fpsopt {
std::atomic<int> g_cap{-1}, g_counter{-1};     // -1: not read yet (port.ini needs the docs path from main)
PalChoices g_list;                             // the menu's choices (built with the menu)
int cap()
{
    int c = g_cap.load(std::memory_order_relaxed);
    if (c < 0)
    {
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
        const char* v = portini::get("fpscounter");
        c = !(v && !strcmp(v, "off"));
        g_counter.store(c, std::memory_order_relaxed);
    }
    return c;
}
bool in_menu_change()   // the Settings menu is applying a change (else the game asks for the current value)
{
    uint32_t sm = M32(0x011daac0u);
    return sm && (M32(sm + 0x1a8) & 0x20);
}
void cap_callback(FnvCpu& s)   // cdecl(option); value = an index into g_list
{
    uint32_t opt = M32(s.esp + 4);
    const int cur = g_list.find_fps(cap());
    if (in_menu_change())
    {
        uint32_t want = M32(opt + 0x14);
        if (want < (uint32_t)g_list.n && (int)want != cur)
        {
            g_cap.store(g_list.fps[want], std::memory_order_relaxed);
            char b[64];
            snprintf(b, sizeof b, "%d", g_list.fps[want]);
            portini::set("fpscap", b);
            snprintf(b, sizeof b, "[settings] fps cap %s\n", g_list.label[want]);
            fnv_host_log(b);
        }
    }
    else
    {
        M32(opt + 0x14) = (uint32_t)(cur < 0 ? 0 : cur);
        M32(opt + 0x18) = 1;
    }
    hret(s, 0, 0);
}
void counter_callback(FnvCpu& s)   // cdecl(option); value 0 = Off, 1 = On
{
    uint32_t opt = M32(s.esp + 4);
    if (in_menu_change())
    {
        bool want = M32(opt + 0x14) == 1;
        if (want != counter())
        {
            g_counter.store(want, std::memory_order_relaxed);
            portini::set("fpscounter", want ? "on" : "off");
            fnv_host_log(want ? "[settings] fps counter on\n" : "[settings] fps counter off\n");
        }
    }
    else
    {
        M32(opt + 0x14) = counter() ? 1 : 0;
        M32(opt + 0x18) = 1;
    }
    hret(s, 0, 0);
}
void renderer_callback(FnvCpu& s)   // cdecl(option); value 0 = OpenGL ES, 1 = Vulkan (port.ini renderer, next start)
{
    uint32_t opt = M32(s.esp + 4);
    if (in_menu_change())
    {
        int want = M32(opt + 0x14) == 1;
        if (want != pal_renderer_value()) pal_renderer_set(want);
    }
    else
    {
        M32(opt + 0x14) = (uint32_t)pal_renderer_value();
        M32(opt + 0x18) = 1;
    }
    hret(s, 0, 0);
}
}  // namespace fpsopt

bool fnv_loading_screen() { return M32(0x011da0c0u) != 0; }   // LoadingMenu singleton (pal_d3d9.cpp: cap sleep skip)
int fnv_fps_cap()
{
    static const int env = getenv("FNV_FPS_CAP") ? atoi(getenv("FNV_FPS_CAP")) : getenv("FNV_BENCH") ? 0 : -1;
    return env >= 0 ? env : fpsopt::cap();
}
// "Resolution" (port.ini resolution=WxH; the choices: the display's modes and the interface size's scales, pal_display.h;
// a 640x480 handheld: 640x480 / 480x360 / 400x300 / 320x240; unset: the front end's preset, 480x360 on Linux). The game reads iSize W/H once at start-up, so a change applies at the next start. Answered through the
// INI layer (g_pal_ini_port_hook) ahead of what the player saved in FalloutPrefs.ini; FNV_INI/FNV_INI_EXTRA still win.
// Native interface (default; port.ini ui=scaled or FNV_UI_NATIVE=0 off): the game runs at the interface size (640x480
// unless FNV_WIDTH/HEIGHT; menus, HUD, text native) and the option sets the world's resolution only (a bigger choice: the
// whole game at that size) (g_pal_world_w/h -> OP_RESIZE: the GLES renderer draws the
// world into scaled targets and upscales it under the interface).
// On-screen notice for a setting that applies at the next start, in the base game's own style: the same call shape as
// StartMenu_SaveSettings' restart-required dialog (0x007d6d70 -> ShowButtonDialog -> Interface_CreateMessageMenu
// 0x00703e80 -> a queued MessageMenu, the DLC-warning mechanism pal_start.cpp auto-dismisses): text, icon 0, title 0,
// callback 0, first-button result 0, warning context 0x12, opacity/width 0.0f, the button label (the game's own is
// g_011d38b8; "OK" here), trailing 0. The text buffers live in this file's .bss/.rodata -- guest-readable, below
// 4 GB. fnv_guest_call handles either calling convention (it restores esp) and runs on the game thread.
static void res_notice(FnvCpu& s, const char* what)
{
    static char msg[160];
    snprintf(msg, sizeof msg, "%s -- applies at the next start.", what);
    static const char kLabel[] = "OK";
    FnvCpu c = s;
    const uint32_t args[10] = {(uint32_t)(uintptr_t)msg, 0, 0, 0, 0, 0x12, 0, 0, (uint32_t)(uintptr_t)kLabel, 0};
    fnv_guest_call(c, 0x00703e80u, args, 10);
    char b[224];
    snprintf(b, sizeof b, "[settings] message box raised: %s\n", msg);
    fnv_host_log(b);
}

namespace resopt {
std::atomic<int> g_read{0};                    // port.ini read (after main set the docs folder)
PalRes g_res;                                  // the saved choice ({0,0}: not set)
PalChoices g_list;
PalRes saved()
{
    if (!g_read.load(std::memory_order_acquire))
    {
        const char* d = fnv_host_docs();
        if (!d || !*d) return {0, 0};          // before main set the docs folder: ask again later
        PalRes r = {0, 0};
        if (!pal_parse_res(portini::get("resolution"), r.w, r.h)) r = {0, 0};
        g_res = r;
        g_read.store(1, std::memory_order_release);
    }
    return g_res;
}
// unset: FNV_RES_DEFAULT (the Android app), else the preset's 480x360 world (3/4 of the interface)
PalRes chosen()
{
    PalRes r = saved();
    if (r.w) return r;
    if (pal_parse_res(getenv("FNV_RES_DEFAULT"), r.w, r.h)) return r;
    const PalRes ui = pal_ui_size();
    return {ui.w * 3 / 4 & ~1, ui.h * 3 / 4 & ~1};
}
void callback(FnvCpu& s)   // cdecl(option); value = an index into g_list
{
    uint32_t opt = M32(s.esp + 4);
    const int cur = g_list.find_res(chosen());
    if (fpsopt::in_menu_change())
    {
        uint32_t want = M32(opt + 0x14);
        if (want < (uint32_t)g_list.n && (int)want != cur)
        {
            g_res = g_list.res[want];
            portini::set("resolution", g_list.label[want]);
            char b[96];
            snprintf(b, sizeof b, "[settings] resolution %s (applies at the next start)\n", g_list.label[want]);
            fnv_host_log(b);
            char what[48];
            snprintf(what, sizeof what, "Resolution %s", g_list.label[want]);
            res_notice(s, what);   // tell the player on screen; the change still applies at the next start
        }
    }
    else
    {
        M32(opt + 0x14) = (uint32_t)(cur < 0 ? 0 : cur);
        M32(opt + 0x18) = 1;
    }
    hret(s, 0, 0);
}
const char* ini_value(const char* app, const char* key)
{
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

// "Anti-aliasing" Off / FXAA (port.ini aa=off|fxaa, default fxaa; FNV_FXAA=0/1 overrides): FXAA on the world ->
// native upscale (gfx_gles.cpp / gfx_vk.cpp), read by the renderer every frame, so a change applies at once. With the
// world at the interface's resolution (640x480) there is no upscale and so no FXAA.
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
        if (!d || !*d) return true;                // before main set the docs folder: the default
        const char* v = portini::get("aa");
        c = !(v && !strcmp(v, "off"));
        g_aa.store(c, std::memory_order_relaxed);
    }
    return c;
}
void callback(FnvCpu& s)   // cdecl(option); value 0 = Off, 1 = FXAA
{
    uint32_t opt = M32(s.esp + 4);
    if (fpsopt::in_menu_change())
    {
        bool want = M32(opt + 0x14) == 1;
        if (want != on())
        {
            g_aa.store(want, std::memory_order_relaxed);
            portini::set("aa", want ? "fxaa" : "off");
            fnv_host_log(want ? "[settings] anti-aliasing FXAA\n" : "[settings] anti-aliasing off\n");
        }
    }
    else
    {
        M32(opt + 0x14) = on() ? 1 : 0;
        M32(opt + 0x18) = 1;
    }
    hret(s, 0, 0);
}
}  // namespace aaopt
// Not while the Pip-Boy is up (Inventory 1002, Stats 1003, Map 1023: menu visibility flags 0x011f308f + id): its
// screen (text and lines drawn into a texture on the 3D Pip-Boy) is part of the world image and FXAA blurs the text.
// Read by the renderer once per frame (a byte read from the other thread: at worst a frame late).
bool fnv_fxaa()
{
    if (!aaopt::on()) return false;
    static const bool nopip = getenv("FNV_FXAA_PIPBOY") && atoi(getenv("FNV_FXAA_PIPBOY"));   // test: FXAA in the Pip-Boy too
    const bool pip = M8(0x011f308fu + 1002) || M8(0x011f308fu + 1003) || M8(0x011f308fu + 1023);
    static bool last;
    if (pip != last)
    {
        last = pip;
        fnv_host_log(pip ? "[gfx] Pip-Boy open: FXAA off\n" : "[gfx] Pip-Boy closed: FXAA on\n");
    }
    return nopip || !pip;
}

bool fnv_fps_counter()
{
    static const bool env_off = getenv("FNV_FPS") && !atoi(getenv("FNV_FPS"));
    return !env_off && fpsopt::counter();
}

// appends a Display option with 2-10 values (labels; a null first label = the game's Off/On)
static void add_display_option_n(FnvCpu& s, const char* label, uint32_t callback, const char* const* v, int nv)
{
    const uint32_t esp0 = s.esp, ecx0 = s.ecx, eax0 = s.eax;
    auto guest_str = [&](const char* t) -> uint32_t {
        uint32_t len = (uint32_t)strlen(t) + 1;
        uint32_t m = fnv_guest_call(s, 0x00401000u, &len, 1);   // operator new
        if (m) memcpy((char*)(uintptr_t)m, t, len);
        return m;
    };
    if (nv > 16) nv = 16;
    uint32_t a = 0x30;
    uint32_t opt = fnv_guest_call(s, 0x00401000u, &a, 1);
    a = 8;
    uint32_t slot = fnv_guest_call(s, 0x00401000u, &a, 1);
    uint32_t lab = guest_str(label), l[16] = {};
    bool ok = opt && slot && lab;
    if (v[0]) for (int i = 0; i < nv; ++i) ok &= (l[i] = guest_str(v[i])) != 0;
    else
    {
        nv = 2;
        s.ecx = 0x011d258cu; l[0] = fnv_guest_call(s, 0x00403df0u, nullptr, 0);   // sOff / sOn game settings
        s.ecx = 0x011d4decu; l[1] = fnv_guest_call(s, 0x00403df0u, nullptr, 0);
        ok &= l[0] && l[1];
    }
    if (ok)
    {
        uint32_t args[23] = {opt, lab, callback, 0x10, 0, (uint32_t)nv, 0};
        for (int i = 0; i < nv; ++i) args[7 + i] = l[i];
        M32(slot) = fnv_guest_call(s, 0x007d6350u, args, 7 + nv);   // the constructor copies the nv label pointers
        s.ecx = 0x011dab50u;
        fnv_guest_call(s, 0x007cb2e0u, &slot, 1);
        char b[96];
        snprintf(b, sizeof b, "[settings] added Display > %s (%d values)\n", label, nv);
        fnv_host_log(b);
    }
    s.esp = esp0; s.ecx = ecx0; s.eax = eax0;
}
static void add_display_option(FnvCpu& s, const char* label, const char* v0, const char* v1, uint32_t callback,
                               const char* v2 = nullptr, const char* v3 = nullptr, const char* v4 = nullptr)
{
    const char* v[5] = {v0, v1, v2, v3, v4};
    add_display_option_n(s, label, callback, v, !v0 ? 2 : v4 ? 5 : v3 ? 4 : v2 ? 3 : 2);
}
static void add_choice_option(FnvCpu& s, const char* label, uint32_t callback, const PalChoices& c)
{
    const char* v[PalChoices::kMax];
    for (int i = 0; i < c.n; ++i) v[i] = c.label[i];
    add_display_option_n(s, label, callback, v, c.n);
}

void f_007cc6e0_orig(FnvCpu& s);
void f_007cc6e0(FnvCpu& s)
{
    f_007cc6e0_orig(s);   // pops its own return address
    static uint32_t cb_is, cb_lt, cb_dd, cb_cap, cb_fc, cb_res, cb_sd, cb_aa, cb_api;
    if (!cb_is) cb_is = fnv_host_register("ImageSpaceOption", imgspace::option_callback);
    if (!cb_lt) cb_lt = fnv_host_register("InteriorLightingOption", lightcap::option_callback);
    if (!cb_dd) cb_dd = fnv_host_register("DrawDistanceOption", drawdist::option_callback);
    if (!cb_sd) cb_sd = fnv_host_register("StripDrawDistanceOption", drawdist::strip_option_callback);
    if (!cb_cap) cb_cap = fnv_host_register("FpsCapOption", fpsopt::cap_callback);
    if (!cb_fc) cb_fc = fnv_host_register("FpsCounterOption", fpsopt::counter_callback);
    if (!cb_res) cb_res = fnv_host_register("ResolutionOption", resopt::callback);
    if (!cb_aa) cb_aa = fnv_host_register("AntiAliasingOption", aaopt::callback);
    if (!cb_api) cb_api = fnv_host_register("RendererOption", fpsopt::renderer_callback);
    add_display_option(s, "Image Space", "On", "Menus", cb_is, "Off");
    add_display_option(s, "Interior Lighting", "Full", "Fast", cb_lt);
    add_display_option(s, "Draw Distance", "Full", "Far", cb_dd, "Medium", "Near", "Very Near");
    add_display_option(s, "Strip Draw Distance", "Low", "High", cb_sd);
    fpsopt::g_list.build_fps(fpsopt::cap());
    resopt::g_list.build_res(resopt::chosen());
    add_choice_option(s, "FPS Cap", cb_cap, fpsopt::g_list);
    add_display_option(s, "FPS Counter", nullptr, nullptr, cb_fc);
    add_choice_option(s, "Resolution", cb_res, resopt::g_list);
    add_display_option(s, "Anti-aliasing", "Off", "FXAA", cb_aa);
    if (pal_renderer_offered()) add_display_option(s, "Renderer", "OpenGL ES", "Vulkan", cb_api);   // used at the next start (longer labels overlap the value)
}

// ---- render pass statistics (FNV_PASS_LOG=<frame>) -----------------------------------------------------------------
// BSBatchRenderer::RenderPassImmediately (0x00b994f0, cdecl: pass entry, current pass type, alpha test, alpha pass,
// geometry states) draws one geometry for one shader pass (entry +0 geometry, +4 u16 pass type; it returns at once
// when the types differ). Counts the drawn passes per type over one frame and logs them with their names
// (BSShaderManager::GetPassName 0x00b4f9d0) and how many passes each geometry needed.
namespace passlog {
uint32_t want = getenv("FNV_PASS_LOG") ? (uint32_t)atoi(getenv("FNV_PASS_LOG")) : 0;
uint32_t frame = ~0u;
std::map<uint32_t, uint32_t> by_type;
std::map<uint32_t, uint32_t> by_geom;
struct Info { uint32_t flags, flags2, lights, b4, mode; };
std::map<uint32_t, Info> info;                       // geometry -> what the SM2 pass builder saw (frame `want`)
}  // namespace passlog

// FNV_PC_VIS=1: precombine overlay. Each drawn pass is tinted (OP_DBG_TINT, blended in by the GLES renderer): green
// for a precombined tile (a node named pc<plugin>_<cell 8 hex>_<x>_<y>... on its parent chain, +0x18; names +8; the
// engine renames the tile's root to its form's EDID, the geometry keeps <tile>:<n>), yellow for shapes merged within
// their own model ('pcintra:<n>'), otherwise a colour per object (nearest BSFadeNode; blue..pink); geometry outside
// any object (terrain, sky, water) is untinted. FNV_PC_VIS=2 also logs the counts every 300 frames.
void pal_d3d9_dbg_tint(uint32_t rgba);   // pal_d3d9.cpp
#include <ctype.h>
namespace pcvis {
const bool on = getenv("FNV_PC_VIS") && atoi(getenv("FNV_PC_VIS"));
uint32_t n_draw, n_tile, n_intra, n_other, n_frame = ~0u;            // FNV_PC_VIS=2: per-frame counts in the log
void count(int kind)
{
    static const bool dbg = getenv("FNV_PC_VIS") && atoi(getenv("FNV_PC_VIS")) == 2;
    if (!dbg) return;
    if (n_frame != g_present_count)
    {
        if (n_frame != ~0u && g_present_count % 300 == 0 && n_draw)
        {
            char b[160];
            snprintf(b, sizeof b, "[pcvis] frame %u: %u passes: %u precombined tiles, %u within-model merges, %u other objects, %u not objects\n",
                     n_frame, n_draw, n_tile, n_intra, n_other, n_draw - n_tile - n_intra - n_other);
            fnv_host_log(b);
        }
        n_frame = g_present_count; n_draw = n_tile = n_intra = n_other = 0;
    }
    ++n_draw;
    if (kind == 1) ++n_tile; else if (kind == 2) ++n_intra; else if (kind == 3) ++n_other;
}
bool tile_name(const char* c)                                         // pc<plugin>_<cell 8 hex>_<x>_<y>[...]
{
    const char* u = c[0] == 'p' && c[1] == 'c' ? strchr(c, '_') : nullptr;
    if (!u) return false;
    int hex = 0;
    while (hex < 8 && isxdigit((unsigned char)u[1 + hex])) ++hex;
    return hex == 8 && u[9] == '_';
}
uint32_t tint(uint32_t geom)
{
    uint32_t root = 0;
    for (uint32_t n = geom, d = 0; n && d < 16; n = M32(n + 0x18), ++d)
    {
        uint32_t nm = M32(n + 8);
        if (nm)
        {
            const char* c = (const char*)(uintptr_t)nm;
            if (tile_name(c)) { count(1); return 0xa000ff00u; }             // precombined tile: green, 63%
            if (d == 0 && !strncmp(c, "pcintra", 7)) { count(2); return 0xa000e0ffu; }   // merged within its model: yellow
        }
        if (M32(n) == 0x010a8f90u && !root) root = n;                  // nearest BSFadeNode = the object
    }
    if (!root) { count(0); return 0; }                                   // not an object (terrain, sky, water): untinted
    count(3);
    uint32_t h = root * 2654435761u;
    float hue = 200.f + (h >> 8) % 140;                                  // 200..340 degrees: blue, violet, magenta, pink
    float x = 1.f - fabsf(fmodf(hue / 60.f, 2.f) - 1.f);
    float r, g, b;
    int sct = (int)(hue / 60.f);
    switch (sct) { case 3: r = 0; g = x; b = 1; break; case 4: r = x; g = 0; b = 1; break; default: r = 1; g = 0; b = x; break; }
    return 0x80000000u | (uint32_t)(b * 255) << 16 | (uint32_t)(g * 255) << 8 | (uint32_t)(r * 255);   // 50%
}
}  // namespace pcvis

// ---- texture streaming: how large the textures of a pass can appear (gfx_stream.h, OP_TEX_NEED) ----------------------
// The pass's geometry (RenderPass +0 -> NiGeometry) has its world bound at +0x20 (x, y, z, r); the main camera's
// world-to-clip rows (*(*0x011deb7c + 0xac) + 0x9c, w = view depth) and near plane (+0xdc + 16) give the sphere's
// projected radius. Only the object's size on screen is known, not how often its textures repeat across it: tiled
// surfaces ask for more than they show (budget spent, not detail lost); FNV_TEX_NEED_BIAS (2) covers atlases.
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
        const uint32_t sg = M32(0x011deb7cu), mc = sg ? M32(sg + 0xac) : 0;
        cam_ok = mc != 0;
        if (cam_ok) { for (int i = 0; i < 16; ++i) m[i] = occ::F(mc + 0x9c + 4 * i); nearz = occ::F(mc + 0xdc + 16); }
    }
    const uint32_t geom = entry ? M32(entry) : 0, b = geom ? M32(geom + 0x20) : 0;
    if (!cam_ok || !b) { pal_d3d9_tex_need(-1.f, -1.f); return; }
    const float cx = occ::F(b), cy = occ::F(b + 4), cz = occ::F(b + 8), r = occ::F(b + 12);
    const float w = m[12] * cx + m[13] * cy + m[14] * cz + m[15];
    if (!(r > 0.f) || !(r < 1e6f) || !(w - r > nearz)) { pal_d3d9_tex_need(-1.f, -1.f); return; }   // reaches the camera
    const float sx = sqrtf(m[0] * m[0] + m[1] * m[1] + m[2] * m[2]), sy = sqrtf(m[4] * m[4] + m[5] * m[5] + m[6] * m[6]);
    pal_d3d9_tex_need(r * sx / (w - r), r * sy / (w - r));        // the near side of the sphere: the largest it shows
}
}  // namespace texneed

void f_00b994f0_orig(FnvCpu& s);
void f_00b994f0(FnvCpu& s)
{
    if (pcvis::on)
    {
        uint32_t entry = M32(s.esp + 4);
        pal_d3d9_dbg_tint(pcvis::tint(M32(entry)));
        f_00b994f0_orig(s);
        pal_d3d9_dbg_tint(0);
        return;
    }
    if (passlog::want)
    {
        uint32_t entry = M32(s.esp + 4), cur = M32(s.esp + 8);
        uint32_t f = g_present_count;
        if (f == passlog::want && M16(entry + 4) == cur) { ++passlog::by_type[cur]; ++passlog::by_geom[M32(entry)]; passlog::frame = f; }
        else if (f > passlog::want && passlog::frame == passlog::want)
        {
            passlog::frame = f;
            const uint32_t esp0 = s.esp, ecx0 = s.ecx, eax0 = s.eax, edx0 = s.edx;
            uint32_t total = 0;
            for (auto& t : passlog::by_type) total += t.second;
            char b[200];
            snprintf(b, sizeof b, "[pass] frame %u: %u passes, %zu geometries\n", passlog::want, total, passlog::by_geom.size());
            fnv_host_log(b);
            std::string raw = "[pass]   raw:";
            for (auto& t : passlog::by_type) raw += " " + std::to_string(t.first) + "x" + std::to_string(t.second);
            fnv_host_log((raw + "\n").c_str());
            std::map<uint32_t, uint32_t> hist;
            for (auto& g : passlog::by_geom) ++hist[g.second];
            for (auto& h : hist) { snprintf(b, sizeof b, "[pass]   geometries with %u passes: %u\n", h.first, h.second); fnv_host_log(b); }
            int shown = 0;                                   // why multi-pass: what GetRenderPasses_2x saw
            for (auto& g : passlog::by_geom)
            {
                if (g.second < 5 || shown >= 40) continue;
                auto it = passlog::info.find(g.first);
                if (it == passlog::info.end()) continue;
                ++shown;
                snprintf(b, sizeof b, "[pass]   geom %08x '%.30s': %u passes, flags %08x flags2 %08x lights %u b4 %u mode %u\n", g.first,
                         M32(g.first + 8) ? (const char*)(uintptr_t)M32(g.first + 8) : "", g.second, it->second.flags, it->second.flags2,
                         it->second.lights, it->second.b4, it->second.mode);
                fnv_host_log(b);
            }
            s.esp = esp0; s.ecx = ecx0; s.eax = eax0; s.edx = edx0;
        }
    }
    texneed::pass(M32(s.esp + 4));
    f_00b994f0_orig(s);
    pal_d3d9_tex_need(-1.f, -1.f);
}

// ---- light cap for the SM2 pass builder ("Interior Lighting" option; FNV_MAX_LIGHTS / FNV_LIGHT_LOSS) -----------------
// BSShaderPPLightingProperty::GetRenderPasses_2x (0x00bdf790, thiscall: property; geometry, enabled passes, count,
// render mode, accumulator, update list) draws a geometry in one pass (AddPass_Opt: ADT10/ADTS10/ADT4 shaders, the
// pass copies its lights) only while it has at most ~6 active non-shadow lights; with more it builds the old chain
// (AD3 + DIFFUSEPT2/3 + TEXTURE + 2x_SPECULARPT* + FOG ...: 7-9 passes). In light-heavy interiors (Prospector Saloon:
// 1426 passes for 485 geometries) that chain is most of the frame on both threads. Here the property's own light
// list (+0x60: head; node next +0, ShadowSceneLight +8) is cut for the call to its N (2) most significant active lights
// (score: dimmer x diffuse luminance x (1 - distance to the geometry's bound / radius)^2; Bethesda point lights keep
// the radius in the specular colour's red, NiLight +0xe0) and relinked afterwards. Only this object's list changes.
// Objects that would lose more than kLoss of their light keep all lights. Fast pass shaders (ADT4/ADT10) have no
// specular for these materials (ADTS with the ambient term is not allowed), so capped objects lose their sheen: the
// reason for the loss budget and the option. Caps of 3 barely help: with the ambient term the single pass takes only
// 2-3 lights (`extraPass + 2` in GetRenderPasses_2x).
namespace lightcap {
uint64_t calls, capped;
struct CandStore { float s; uint32_t i; } g_cand[64];   // scratch for f_00bdf790 (main thread only)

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
    if (!(radius > 0.f)) return 1e30f;                    // not a point light: always kept
    float dx = occ::F(nl + 0x8c) - c[0], dy = occ::F(nl + 0x90) - c[1], dz = occ::F(nl + 0x94) - c[2];
    float d = sqrtf(dx * dx + dy * dy + dz * dz) - rg;
    if (d < 0.f) d = 0.f;
    float t = 1.f - d / radius;
    return t > 0.f ? lum * t * t : 0.f;
}
}  // namespace lightcap

void f_00bdf790_orig(FnvCpu& s);
void f_00bdf790(FnvCpu& s)
{
    using namespace lightcap;
    const uint32_t prop = s.ecx, geom = M32(s.esp + 4);
    uint32_t nodes[64], next[64], n = 0;
    const int kMax = max_lights();
    if (kMax > 0)
    {
        ++calls;
        int act = 0;
        for (uint32_t p = M32(prop + 0x60); p && n < 64; p = M32(p)) { nodes[n] = p; next[n] = M32(p); act += active(M32(p + 8)); ++n; }
        if (act <= kMax || n >= 64) n = 0;                // nothing to do (or a list too long to handle: left alone)
    }
    uint32_t head0 = 0;
    if (n)
    {
        uint32_t b = geom ? M32(geom + 0x20) : 0;      // world bound (x, y, z, r)
        float c[3] = {0, 0, 0}, rg = 0;
        if (b) { c[0] = occ::F(b); c[1] = occ::F(b + 4); c[2] = occ::F(b + 8); rg = occ::F(b + 12); }
        struct Cand { float s; uint32_t i; };
        Cand* cand = reinterpret_cast<Cand*>(lightcap::g_cand);
        int nc = 0;
        for (uint32_t i = 0; i < n; ++i)
            if (active(M32(nodes[i] + 8))) cand[nc++] = {score(M32(nodes[i] + 8), c, rg), i};
        static int dumped;                                // FNV_LIGHT_DUMP: the light fields used for ranking (first lists)
        static const bool ldump = getenv("FNV_LIGHT_DUMP") != nullptr;
        if (ldump && dumped < 6)
        {
            ++dumped;
            char m[300];
            snprintf(m, sizeof m, "[lights] geom '%.30s' bound %.0f %.0f %.0f r %.0f, %d active\n",
                     M32(geom + 8) ? (const char*)(uintptr_t)M32(geom + 8) : "", c[0], c[1], c[2], rg, nc);
            fnv_host_log(m);
            for (int k = 0; k < nc; ++k)
            {
                uint32_t l = M32(nodes[cand[k].i] + 8), nl = M32(l + 0xf8);
                snprintf(m, sizeof m, "[lights]   %08x vt %08x pos %.0f %.0f %.0f dimmer %.2f amb %.2f %.2f %.2f diff %.2f %.2f %.2f spec %.2f %.2f %.2f f0 %.2f f4 %.2f f8 %.2f fc %.2f score %.3f\n",
                         nl, M32(nl), occ::F(nl + 0x8c), occ::F(nl + 0x90), occ::F(nl + 0x94), occ::F(nl + 0xc4), occ::F(nl + 0xc8), occ::F(nl + 0xcc),
                         occ::F(nl + 0xd0), occ::F(nl + 0xd4), occ::F(nl + 0xd8), occ::F(nl + 0xdc), occ::F(nl + 0xe0), occ::F(nl + 0xe4), occ::F(nl + 0xe8),
                         occ::F(nl + 0xf0), occ::F(nl + 0xf4), occ::F(nl + 0xf8), occ::F(nl + 0xfc), cand[k].s);
                fnv_host_log(m);
            }
        }
        std::partial_sort(cand, cand + kMax, cand + nc, [](const Cand& a, const Cand& b) { return a.s > b.s; });
        float all = 0, kept = 0;
        for (int k = 0; k < nc; ++k) { float v = cand[k].s > 1e29f ? 0.f : cand[k].s; all += v; if (k < kMax) kept += v; }
        if (all > 0 && all - kept > kLoss * all) n = 0;   // too much light would go: leave this object alone
    }
    if (n)
    {
        struct Cand { float s; uint32_t i; };
        Cand* cand = reinterpret_cast<Cand*>(lightcap::g_cand);
        std::sort(cand, cand + kMax, [](const Cand& a, const Cand& b) { return a.i < b.i; });   // keep the list order
        head0 = M32(prop + 0x60);
        M32(prop + 0x60) = nodes[cand[0].i];
        for (int k = 0; k < kMax; ++k) M32(nodes[cand[k].i]) = k + 1 < kMax ? nodes[cand[k + 1].i] : 0;
        ++capped;
    }
    if (passlog::want && g_present_count <= passlog::want)
    {
        uint32_t cnt = 0;
        for (uint32_t p = M32(prop + 0x60); p; p = M32(p)) cnt += active(M32(p + 8));
        uint32_t b4 = M32(prop + 0xb4);
        passlog::info[geom] = {M32(prop + 0x20), M32(prop + 0x24), cnt, b4 ? M32(b4) : 0xffffffffu, M32(s.esp + 16)};
    }
    const uint32_t pflags = M32(prop + 0x20);
    const bool noenv = (pflags & 0x80) && !(pflags & 0x20000) && !envmap();
    if (noenv) { M32(prop + 0x20) = pflags & ~0x80u; ++env_dropped; }
    f_00bdf790_orig(s);
    if (noenv) M32(prop + 0x20) |= 0x80u;
    if (n)
    {
        M32(prop + 0x60) = head0;
        for (uint32_t i = 0; i < n; ++i) M32(nodes[i]) = next[i];
    }
}

// ---- FNV_SUBMIT_AUDIT=<first frame>[,<frames>] (diagnostic): what draw submission writes --------------------------------
// BSShaderManager/ApplyRenderMode (0x00b66520, the game thread's draw submission) runs with the guest's writable memory
// write-protected (host_linux.cpp fnv_audit_*): every first write per page is recorded with the writing host pc, then
// dumped as `[audit] w <addr> pc <pc> lr <lr> main|other`. Groundwork for threading submission: the shared state a
// parallel or pipelined submission would have to privatise. Default 3 frames.
extern "C" void fnv_audit_begin();
extern "C" void fnv_audit_end();
extern "C" void fnv_audit_dump(const char* tag);
void f_00b66520_orig(FnvCpu& s);
void f_00b66520(FnvCpu& s)
{
    static const uint32_t first = getenv("FNV_SUBMIT_AUDIT") ? (uint32_t)atoi(getenv("FNV_SUBMIT_AUDIT")) : 0;
    static const uint32_t nfr = [] { const char* e = getenv("FNV_SUBMIT_AUDIT"); const char* c = e ? strchr(e, ',') : nullptr; return c ? (uint32_t)atoi(c + 1) : 3u; }();
    const bool on = first && g_present_count >= first && g_present_count < first + nfr;
    if (on) fnv_audit_begin();
    f_00b66520_orig(s);
    if (on)
    {
        fnv_audit_end();
        char t[64]; snprintf(t, sizeof t, "frame %u ApplyRenderMode", g_present_count);
        fnv_audit_dump(t);
    }
}

// ---- the game's own memory-reclaim GC, triggered by the port (0x00878110) ------------------------------------------
// MemoryManager_GetMainThreadMemoryProblemPassSignal (thiscall, ecx = the MemoryManager): the per-frame driver runs
// ProcessMemoryProblem passes 0..signal whenever the signal at +0x134 is >0 - pass 5 drops the oldest buffered cell and
// pass 6 frees unused pool pages. Nothing sets the signal in this port (allocations never fail, so the game's own
// low-memory path never fires) and the guest BMEM pool therefore only grows. Two triggers ask the game to run its own
// reclaim, both wall-clock gated (the old 100-present-frame gate could not re-fire during a stall -- that is why the
// 2026-12-13 thrash ran ~12 s before reclaim kicked in):
//   - kernel pressure (g_fnv_mem_pressure from host_linux.cpp MemPressure: PSI, else MemAvailable and swap;
//     FNV_MEM_GC_MB=<n> the old fixed rss+swap rule): at most every FNV_MEM_GC_SECS seconds (default 6);
//   - soft floor (proactive retention control, 2026-12-18): with no kernel pressure, when this process's rss+swap is
//     over FNV_MEM_SOFT_MB (default 650), at most every FNV_MEM_EVERY seconds (default 45; 0 disables) -- reclaim
//     starts before the kernel reaches thrash-level PSI instead of after. The porch baseline (~620 MB rss+swap) stays
//     under the floor, so healthy play reclaims nothing.
// Why not a background GC thread on an idle core: the engine's passes are main-thread gated inside ProcessMemoryProblem
// (decomp src/fallout/misc/appmemory.cpp -- passes 0/5/6 `if (mainThread) ... else break`, passes 2/4 take engine
// locks), the pools are intrusive BMEM addressed by raw guest pointers with no safe points, and pool structures already
// race (the 2026-12-16 clone MemoryPool_SortFreeBlockList corruption). A worker-thread GC would skip every pass that
// frees memory or corrupt the lists; reclaim stays on the game's serialized path, only its scheduling changed.
volatile bool g_fnv_mem_pressure = false;
uint32_t g_fnv_mem_manager = 0;   // the MemoryManager (thiscall ecx), captured in f_00878110 for census GetHeapStats calls
double fnv_host_elapsed();                    // host_linux.cpp: steady seconds since start
void fnv_host_mem_kb(long* rss, long* swap);  // host_linux.cpp: this process's rss and swap (KB)
void f_00878110_orig(FnvCpu& s);
void f_00878110(FnvCpu& s)
{
    if (!g_fnv_mem_manager) g_fnv_mem_manager = s.ecx;   // thiscall: ecx is the MemoryManager (census heap stats)
    // Not while a loading screen exists (LoadingMenu singleton 0x011da0c0, cleared at 0x00788967): the loading-menu
    // thread (LoadingMenu::Update, guest return 0x0078d557) crashed twice right after a reclaim burst.
    if (!M32(0x011da0c0u))
    {
        static const double gc_secs = getenv("FNV_MEM_GC_SECS") ? atof(getenv("FNV_MEM_GC_SECS")) : 6.0;
        static const double every_secs = getenv("FNV_MEM_EVERY") ? atof(getenv("FNV_MEM_EVERY")) : 45.0;
        static const long soft_mb = getenv("FNV_MEM_SOFT_MB") ? atol(getenv("FNV_MEM_SOFT_MB")) : 650;
        const double now = fnv_host_elapsed();
        static double last_gc = 0.0, last_check = 0.0;
        bool fire = false;
        char why[96] = "";
        if (g_fnv_mem_pressure)
        {
            if (now - last_gc >= gc_secs) { fire = true; snprintf(why, sizeof why, "kernel pressure"); }
        }
        else if (every_secs > 0 && now - last_gc >= every_secs && now - last_check >= 1.0)
        {
            last_check = now;
            long rss, swap;
            fnv_host_mem_kb(&rss, &swap);
            const long tot = (rss + swap) >> 10;
            if (tot > soft_mb) { fire = true; snprintf(why, sizeof why, "soft floor: rss+swap %ld MB over %ld MB", tot, soft_mb); }
        }
        if (fire)
        {
            last_gc = now;
            M32(s.ecx + 0x134) = 6;
            static int nlog_p, nlog_f;
            int& nlog = g_fnv_mem_pressure ? nlog_p : nlog_f;
            if (nlog++ < 12)
            {
                char b[192];
                snprintf(b, sizeof b, "[mem] gc: %s, signal 6 (game reclaim: drop oldest cell, free unused pool pages)\n", why);
                fnv_host_log(b);
            }
        }
    }
    f_00878110_orig(s);
}

// ---- working-set reclaim driver (hook on GarbageCollector::Update 0x00868850, 2026-12-18) --------------------------
// Update runs once per frame from Main_OnIdle (main.cpp:8248), outside any critical section. Its else-if chain
// processes ONE queue per call and deletes multiplier*10 (refs/objects), *20 (queued refs, early stop on actors/
// targeted) or *5 (navmesh DecRef) items; the multiplier is 2 only via WasLastCheckedMemLevelCloseToLow (0x00878360,
// reads the MemoryLevelManager singleton, dormant on PC). A cell-drop burst therefore leaves hundreds of refs pending
// for tens of frames -- retaining their memory AND keeping pool pages non-empty so ProcessMemoryProblem pass 6
// (FreeUnusedPagesForAllPools) cannot decommit them. Three env-gated levers ride this hook:
//   FNV_GC_DRAIN=k: k-1 extra Update calls per frame (fresh FnvCpu copies through f_00868850_orig -- never re-dispatch
//     through the hook), converting deferred deletes into emptyable pool pages. Skipped while a loading screen exists.
//   FNV_TEXPURGE_SECS=n + FNV_TEXPURGE_N=m (default m=64): every n seconds set DAT_011a95fc (MaxTexturesToPurge) to m,
//     call BSTexturePalette::PurgeUnusedTextures (0x00a61cd0, cdecl: drops palette entries whose NiTexture refcount is
//     2 -- CPU pixel data + GPU uploads), restore the budget. The engine's own per-frame purge only runs when
//     IsPartiallyPurged (DAT_011f4461), which nothing in the attributed source ever sets; BeginMemoryFree raises the
//     budget to 0x7FFFFFFF for world transitions only.
//   FNV_MEM_CENSUS=<secs>: every that many seconds log the arena split -- pool committed bytes (allocated-page counts
//     << 12 summed over DAT_011f67b8's pools; +0x40 block size, +0x48 page-count array, +0x4C pages, +0x50 reserve,
//     +0x58 allocated pages), how much sits in FULLY EMPTY committed pages (count 0 -- what pass 6 can free vs what one
//     live block pins; FreePage restores 0xFFFF on decommit so 0 is unambiguous), the purge budget/flag state and
//     rss/swap. Read-only guest-memory walk.
void f_00868850_orig(FnvCpu& s);
void f_00868850(FnvCpu& s)
{
    static const int drain = getenv("FNV_GC_DRAIN") ? atoi(getenv("FNV_GC_DRAIN")) : 1;
    static const double purg_secs = getenv("FNV_TEXPURGE_SECS") ? atof(getenv("FNV_TEXPURGE_SECS")) : 0.0;
    static const uint32_t purg_n = getenv("FNV_TEXPURGE_N") ? (uint32_t)atoi(getenv("FNV_TEXPURGE_N")) : 64;
    static const double census_secs = getenv("FNV_MEM_CENSUS") ? atof(getenv("FNV_MEM_CENSUS")) : 0.0;

    const FnvCpu saved = s;
    f_00868850_orig(s);

    const bool loading = M32(0x011da0c0u) != 0;
    if (drain > 1 && !loading)
        for (int i = 1; i < drain; ++i) { FnvCpu c = saved; f_00868850_orig(c); }

    const double now = fnv_host_elapsed();
    // FNV_MSGTEST: fire a resolution-style message box every 20 s while in the world with no menu up -- testing the
    // notice path without navigating Settings
    static const bool msgtest = getenv("FNV_MSGTEST") && *getenv("FNV_MSGTEST");
    if (msgtest && !loading)
    {
        static double next_msg = 0.0;
        const uint32_t player = M32(0x011dea3cu);
        if (player && M32(player + 0x40u) && !M32(0x011daac0u) && now >= next_msg)
        {
            next_msg = now + 20.0;
            res_notice(s, "Resolution test");
        }
    }
    static double last_purge = 0.0, last_census = 0.0;
    if (purg_secs > 0 && !loading && now - last_purge >= purg_secs)
    {
        last_purge = now;
        const uint32_t budget = M32(0x011a95fcu);
        M32(0x011a95fcu) = purg_n;
        fnv_guest_call(s, 0x00a61cd0u, nullptr, 0);
        M32(0x011a95fcu) = budget;
        static int npurg = 0;
        ++npurg;
        long prs, psw;
        fnv_host_mem_kb(&prs, &psw);
        char pb[160];
        snprintf(pb, sizeof pb, "[mem] purge #%d: budget %u->%u, rss %ld MB swap %ld MB\n",
                 npurg, budget, purg_n, prs >> 10, psw >> 10);
        fnv_host_log(pb);
    }
    if (census_secs > 0 && now - last_census >= census_secs)
    {
        last_census = now;
        uint64_t committed = 0, empty = 0, reserved = 0;
        uint32_t top_bs = 0, top_comm = 0, top_empty = 0;
        int npools = 0;
        uint32_t seen[64]; int nseen = 0;
        for (uint32_t i = 0; i < 256 && nseen < 64; ++i)
        {
            const uint32_t p = M32(0x011f67b8u + 4u * i);
            if (!p || p < 0x00400000u || p >= 0xf7000000u) continue;
            bool dup = false;
            for (int j = 0; j < nseen; ++j) if (seen[j] == p) { dup = true; break; }
            if (dup) continue;
            seen[nseen++] = p;
            const uint32_t bs = M32(p + 0x40u);
            const uint32_t npages = M32(p + 0x4cu);
            const uint32_t apages = M32(p + 0x58u);
            committed += (uint64_t)apages << 12;
            reserved += M32(p + 0x50u);
            uint32_t epages = 0;
            const uint32_t counts = M32(p + 0x48u);
            if (counts >= 0x00400000u && counts < 0xf7000000u && npages && npages <= 65536)
                for (uint32_t k = 0; k < npages; ++k)
                    if (*(const uint16_t*)(uintptr_t)(counts + 2u * k) == 0) ++epages;
            empty += (uint64_t)epages << 12;
            if ((uint64_t)apages << 12 > top_comm) { top_comm = apages << 12; top_bs = bs; top_empty = epages << 12; }
            ++npools;
        }
        long rss, swap;
        fnv_host_mem_kb(&rss, &swap);
        // Heap committed/allocated/free via MemoryManager::GetHeapStats(index, full=0, stats) 0x00aa4710 (thiscall,
        // ecx = the manager captured in f_00878110; index 0..2 = ppHeaps: main 200 MB reserve / 85 MB commit floor,
        // shared small 1.5 MB, context-23 64 MB / 2 MB -- the returned iMemHeapSize validates the mapping).
        // MemoryHeapStats: pName@0, iMemHeapSize@4, iCurrentSize (committed)@8, iMemAllocated@12, iNumBlocks@16,
        // iNumFreeBlocks@20, iFreeSize@24. The stats buffer lives in this file's .bss (the binary links at 0x20000000:
        // guest-accessible, below 4 GB). Returns 0 when the index has no heap.
        char heaps[192];
        heaps[0] = 0;
        int hn = 0;
        if (g_fnv_mem_manager)
        {
            static uint32_t stats[3][16];
            for (int h = 0; h < 3; ++h)
            {
                FnvCpu c = s;
                c.ecx = g_fnv_mem_manager;
                const uint32_t args[3] = {(uint32_t)h, 0, (uint32_t)(uintptr_t)&stats[h][0]};
                if (!fnv_guest_call(c, 0x00aa4710u, args, 3)) continue;
                hn += snprintf(heaps + hn, sizeof heaps - (size_t)hn, "%sh%d: reserve %.0f committed %.0f allocated %.0f free %.0f MB",
                               h ? "; " : "", h, stats[h][1] / 1048576.0, stats[h][2] / 1048576.0,
                               (int32_t)stats[h][3] / 1048576.0, (int32_t)stats[h][6] / 1048576.0);
            }
        }
        // Interior-decommit diagnostic (read-only): walk each heap's block chain and total the bytes
        // MemoryHeap::DecommitPages (0x00aa7d60) could return -- free, not-yet-decommitted blocks >= one 64 KiB
        // page, aligned down to whole pages. Heap offsets: iPageSize +0x10, iCurrentSize +0x1c, pMemHeap +0x30,
        // iNumBlocks +0x34, pBlockHead +0x38; block: flags +0, next +4, payload at +8. Chain is walked without
        // the heap lock (census runs on the main thread); every step is bounds-checked and a bad chain is skipped.
        char decomm[160];
        decomm[0] = 0;
        if (g_fnv_mem_manager)
        {
            int dn = 0;
            for (int h = 0; h < 3; ++h)
            {
                if (h == 1) continue;  // ppHeaps[1] is the FUN_00aa7400 heap, not an AbstractHeap
                FnvCpu c = s;
                c.ecx = g_fnv_mem_manager;
                const uint32_t idx = (uint32_t)h;
                const uint32_t heap = fnv_guest_call(c, 0x00aa46a0u, &idx, 1);  // MemoryManager::GetEntryAt
                if (!heap || heap < 0x00400000u || heap >= 0xf7000000u) continue;
                const uint32_t page = M32(heap + 0x10u), mem = M32(heap + 0x30u), cur = M32(heap + 0x1cu);
                uint32_t blk = M32(heap + 0x38u);
                if (!page || !mem || !cur || blk < mem || blk >= mem + cur) continue;
                uint64_t dec = 0, freeb = 0;
                int nblk = 0;
                bool ok = true;
                const uint32_t end = mem + M32(heap + 0x24u);  // iMemAllocated: GetNext() == end terminates the chain
                while (blk && blk != end)
                {
                    if (++nblk > 1000000 || blk < mem || blk >= mem + cur) { ok = false; break; }
                    const uint32_t flags = M32(blk + 4u), size = flags & 0xfffffffu;  // size|flags at +4, payload at +8
                    if (size < 8u || size > cur) { ok = false; break; }
                    if ((flags & 0x40000000u) && !(flags & 0x20000000u))
                    {
                        freeb += size;
                        if (size >= page)
                        {
                            const uint32_t aligned = (blk + 8u + page - 1u) & ~(page - 1u);
                            const uint32_t rem = (size - (aligned - (blk + 8u))) & ~(page - 1u);
                            if (rem >= page) dec += rem;
                        }
                    }
                    blk += size + 8u;  // header is 4 bytes (flags); GetNext() = block + size + 8
                }
                if (!ok) continue;
                dn += snprintf(decomm + dn, sizeof decomm - (size_t)dn, "%sh%d: decommittable %.1f MB of %.1f MB free",
                               h ? "; " : "", h, dec / 1048576.0, freeb / 1048576.0);
            }
        }
        char b[640];
        snprintf(b, sizeof b,
                 "[mem] census: pools %d, committed %.1f MB (%.1f MB in fully empty pages), reserve %.0f MB; top pool bs %u: "
                 "%.1f MB committed, %.1f MB empty; purge budget %u, partially-purged %u; %s; %s; rss %ld MB, swap %ld MB\n",
                 npools, committed / 1048576.0, empty / 1048576.0, reserved / 1048576.0, top_bs,
                 top_comm / 1048576.0, top_empty / 1048576.0, M32(0x011a95fcu), (unsigned)M8(0x011f4461u),
                 heaps[0] ? heaps : "heaps n/a", decomm[0] ? decomm : "decomm n/a", rss >> 10, swap >> 10);
        fnv_host_log(b);
    }
}

namespace packmt { extern thread_local bool worker; extern std::atomic<uint64_t> st_unexpected; }   // FNV_PACK_MT, below
// NiDX9VertexBufferManager::LockVB(source, offset, length, flags) (thiscall, ret 0x10): Gamebryo locks the D3D buffer,
// copies its contents into a private staging buffer (+0x40) unless the lock is DISCARD/NOOVERWRITE, hands the staging
// buffer out, and the matching release (CopyAndRelease 0x00e8c0d0, or the same code inlined) copies [+0x40] back to
// the lock pointer [+0x48] for [+0x4c] bytes and unlocks. On a PC the lock pointer is uncached driver memory; here it is
// the buffer's ordinary shadow copy, so the game writes into it directly: lock pointer out, copy length 0 (every
// release path then copies nothing and unlocks as before). Removes two copies per skinned/dynamic vertex lock
// (2.7% + 0.4% of the game thread in the Ultra-Luxe). FNV_VB_STAGING=1 restores the original.
void f_00e8bff0_orig(FnvCpu& s);
void f_00e8bff0(FnvCpu& s)
{
    static const bool staging = getenv("FNV_VB_STAGING") && atoi(getenv("FNV_VB_STAGING"));
    if (staging && !packmt::worker) return f_00e8bff0_orig(s);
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
    if (packmt::worker) return hret(s, out, 4);       // FNV_PACK_MT: the partition's own buffer, no manager state
    const uint32_t cs = self + 0x80;
    fnv_guest_call(s, M32(0x00fdf05cu), &cs, 1);      // EnterCriticalSection (the release leaves it)
    M32(self + 0x48) = out;
    M32(self + 0x4c) = 0;
    hret(s, out, 4);
}

// NiDX9VertexBufferManager::CopyAndRelease(buffer) (thiscall, ret 4): on a FNV_PACK_MT worker the lock above took no
// critical section and used no staging buffer: just unlock (IDirect3DVertexBuffer9::Unlock, slot 0x30)
void f_00e8c0d0_orig(FnvCpu& s);
void f_00e8c0d0(FnvCpu& s)
{
    if (!packmt::worker) return f_00e8c0d0_orig(s);
    const uint32_t vb = M32(s.esp + 4);
    const uint32_t hr = fnv_guest_call(s, M32(M32(vb) + 0x30), &vb, 1);
    hret(s, (int32_t)hr >= 0 ? 1u : 0u, 1);
}
// NiDX9VertexBufferManager::AllocateBufferSpace (thiscall, ret 8): shared pools; the FNV_PACK_MT pre-check should keep
// it off the workers (a cached packet's buffer is reused) -- counted, and logged, if it ever runs on one
void f_00e8bfa0_orig(FnvCpu& s);
void f_00e8bfa0(FnvCpu& s)
{
    if (packmt::worker && packmt::st_unexpected++ < 5) fnv_host_log("[packmt] AllocateBufferSpace on a worker thread\n");
    f_00e8bfa0_orig(s);
}

// TESWaterSystem::IsWaterNodeVisible(apWaterRef, apCamera) (thiscall, ret 8): the water system's only visibility test
// (reflection setup, LOD/placeable water updates, depth/stencil passes) is the view frustum, so water under the
// terrain is "visible": WastelandNV's LOD water (Lake Mead's plane, under most of the map) made Goodsprings render
// the 512x512 world and sky reflection maps every frame with no water on screen. With the occlusion map
// (pal_occlusion.h) a visible answer is checked against the water's plane (z = the reference's height): every 4x4
// block's farthest point is reconstructed in world space; when none lies below the water (sky blocks: the far
// plane along the ray), terrain covers the water everywhere on screen and the answer becomes "not visible".
// Conservative: the plane is treated as unbounded, the camera under the water or no recent map keeps the answer.
// FNV_WATER_OCC=0 turns it off.
namespace waterocc
{
uint32_t frame = ~0u, tests = 0, hidden = 0, logged = 0;
float last_h = 0; bool last_vis = true;
char why[128];                                // FNV_WATER_LOG: what made the last test "visible"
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
}  // namespace waterocc
void f_004e62e0_orig(FnvCpu& s);
void f_004e62e0(FnvCpu& s)
{
    static const bool on = !getenv("FNV_WATER_OCC") || atoi(getenv("FNV_WATER_OCC"));
    const uint32_t ref = M32(s.esp + 4);
    f_004e62e0_orig(s);
    if (!on || !g_pal_occlusion || !(s.eax & 0xffu) || !ref) return;
    if (!pthread_equal(pthread_self(), occ::main_tid)) return;     // the map state is the main pass thread's
    const float h = occ::F(ref + 0x38);                           // TESObjectREFR position z: the water's height
    const uint32_t fr = g_present_count;
    bool vis;
    if (fr == waterocc::frame && h == waterocc::last_h) vis = waterocc::last_vis;   // several calls a frame
    else
    {
        vis = waterocc::plane_visible(h);
        waterocc::frame = fr; waterocc::last_h = h; waterocc::last_vis = vis;
        ++waterocc::tests;
        if (!vis) ++waterocc::hidden;
        static const bool log = getenv("FNV_WATER_LOG") != nullptr;
        if (log && (waterocc::logged < 8 || waterocc::tests % 300 == 0))
        {
            ++waterocc::logged;
            char b2[300];
            snprintf(b2, sizeof b2, "[water] occlusion: ref %08x height %.0f -> %s%s%s; %u of %u tests hidden\n", ref, h,
                     vis ? "visible (" : "hidden", vis ? waterocc::why : "", vis ? ")" : "", waterocc::hidden, waterocc::tests);
            fnv_host_log(b2);
        }
    }
    if (!vis) s.eax &= ~0xffu;
}

// TESWaterSystem::AddLODWater(apLODWater, apWorldSpace, apWaterLODRoot, apBound, abLODWaterHeight) (thiscall): adds the
// distant (LOD) water of a worldspace unless the worldspace has the "No LOD Water" flag (TESWorldSpace +0x4c bit 0x10,
// checked here for the current and the given worldspace). The walled Strip and Freeside worldspaces inherit
// WastelandNV's LOD water (Lake Mead and the rest under the map) without the flag, so their water passes ran every
// frame for water that is never visible (8-9% of the game thread on the Strip). Same fix as the "Aqua Performa"
// plugin (in the Unofficial Patch NVSE): set the flag on those worldspaces (FalloutNV.esm form IDs). Lucky38World
// already has it; the Fort and Boulder City are left alone (Lake Mead is in view there). FNV_LOD_WATER=1 keeps it.
void f_004e4c80_orig(FnvCpu& s);
void f_004e4c80(FnvCpu& s)
{
    static const bool keep = getenv("FNV_LOD_WATER") && atoi(getenv("FNV_LOD_WATER"));
    // FNV_LOD_WATER=0 (test): no LOD water in any worldspace (is it what draws the reflections away from water?)
    static const bool none = getenv("FNV_LOD_WATER") && !strcmp(getenv("FNV_LOD_WATER"), "0");
    // the given worldspace may be the LOD parent (WastelandNV): check the current one ([TES + 0x88]) too
    const uint32_t tes = M32(0x011dea10u), worlds[2] = {M32(s.esp + 8), tes ? M32(tes + 0x88) : 0u};
    static const uint32_t kWalled[] = {0x0013b308u /* TheStripWorldNew */, 0x0010beeau /* FreesideWorld */,
                                       0x0012d94du /* FreesideNorthWorld */, 0x0012d94eu /* FreesideFortWorld */};
    for (uint32_t w : worlds)
    {
        if (keep || !w) continue;
        const uint32_t id = M32(w + 0xc);
        for (uint32_t k : kWalled)
            if ((id == k || none) && !(M8(w + 0x4c) & 0x10))
            {
                M8(w + 0x4c) |= 0x10;
                char b[96];
                snprintf(b, sizeof b, "[water] no LOD water for worldspace %08x (walled city)\n", id);
                fnv_host_log(b);
            }
    }
    static int nlog;
    if (nlog++ < 4)
    {
        char b[120];
        snprintf(b, sizeof b, "[water] AddLODWater: world %08x, current %08x\n", worlds[0] ? M32(worlds[0] + 0xc) : 0,
                 worlds[1] ? M32(worlds[1] + 0xc) : 0);
        fnv_host_log(b);
    }
    f_004e4c80_orig(s);
}

// Skinned-geometry vertex packing statistics (FNV_HOOK_STATS=1; diagnosis of the casino profile: 13% of the game thread
// in PackingRenderer::UpdatePackingPacket -> NiDX9ShaderDeclaration::PackUntransformedVB). Every 300 frames: packet
// updates, how many asked for a full repack (force), the dirty-flag values seen (NiGeometryData +0xE), and the packs.
extern uint64_t g_pal_vb_creates;
namespace packstats {
uint64_t vb0;
uint64_t updates, forced, packs;
std::map<uint32_t, uint64_t> dirty, packs_by;
uint32_t last_frame;
void report()
{
    uint32_t f = g_present_count;
    if (f - last_frame < 300) return;
    char b[512];
    int n = snprintf(b, sizeof b, "[pack] %u frames: %llu packet updates (%llu forced), %llu vertex packs, %llu vertex buffers created; dirty:",
                     f - last_frame, (unsigned long long)updates, (unsigned long long)forced, (unsigned long long)packs, (unsigned long long)(g_pal_vb_creates - vb0));
    for (auto& kv : dirty)
        if (n < (int)sizeof b - 48)
            n += snprintf(b + n, sizeof b - n, " %04x x%llu (packs %llu)", kv.first, (unsigned long long)kv.second,
                          (unsigned long long)packs_by[kv.first]);
    snprintf(b + n, sizeof b - n, "\n");
    fnv_host_log(b);
    updates = forced = packs = 0;
    dirty.clear();
    packs_by.clear();
    vb0 = g_pal_vb_creates;
    last_frame = f;
}
}  // namespace packstats
// FNV_PACK_DIAG=1: every 300th frame, a timeline of the main culling pass (C+/C-), vertex changes (MarkAsChanged
// 0x00a67090, M) and packet updates that repack (P), with the vertex-buffer locks inside them (L, pal_d3d9.cpp):
// does every vertex change happen before the main culling pass ends, and which buffers does a repack lock?
extern thread_local int g_pal_pack_diag;
namespace packdiag {
const bool on = getenv("FNV_PACK_DIAG") != nullptr;
pthread_t main_tid;
bool active() { return on && g_present_count % 300 == 0 && g_present_count; }
uint64_t us()
{
    return (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
}  // namespace packdiag
void packdiag_mark(const char* what, uint32_t a)
{
    if (!packdiag::active()) return;
    packdiag::main_tid = pthread_self();
    char b[96];
    snprintf(b, sizeof b, "[packdiag] %s frame %u t %llu proc %08x\n", what, g_present_count, (unsigned long long)packdiag::us(), a);
    fnv_host_log(b);
}
// ---- skinned repacking on worker threads (FNV_PACK_MT=<workers>, default 0 = off; FNV_PACK_MT_LOG) ----------------
// Animated faces/morphs change ~4-13 skinned models a frame (NiGeometryData::MarkAsChanged 0x00a67090, flag 1 =
// vertices, all on the game thread before the main culling pass: FNV_PACK_DIAG timelines); at the first draw of each
// skin partition, PrepareShaderAndStreams (0x00e812f0) -> PackingRenderer::UpdatePackingPacket (0x00e6d780) repacks
// that partition's vertex buffer (its own D3D buffer, locked whole) and DrawGeometry clears the dirty flags after.
// Here the repacks start on worker guest threads when the main culling pass starts (~5 ms before the first draw):
//  - registry: the serial hook records every partition repack's arguments (renderer, packet, skin, partition, decl);
//  - dispatch (main culling pass entry, game thread): for each model marked changed since the last dispatch, each
//    partition seen in the last 2 frames becomes a job if the repack is the pure one: packet cached (every stream has a
//    resource), stream counts equal, dirty bits need no index rebuild (0x30) and the consistency is not "static"
//    (0x4000: nothing to pack); partition->+0x28 == packet and the vtables unchanged (no reused memory); the decls'
//    D3D declarations are built here (BuildVertexDeclaration writes only when the decl changed);
//  - workers run the original UpdatePackingPacket; on a worker, LockVB/CopyAndRelease skip the vertex-buffer
//    manager's critical section (it serialises every lock: staging buffer, unused with the direct lock) and lock the
//    partition's own buffer directly; the upload goes into the command ring from the worker (emit is locked; the
//    draws of that buffer this frame come after it: the game thread waits for the job first);
//  - the serial hook, at the first repack call of a job's packet: waits for the job, and if the arguments, force=0 and
//    the dirty flags match and no MarkAsChanged hit the model after the dispatch (stale), returns the job's result;
//    otherwise it repacks serially as before. Present joins the workers (nothing a worker touches outlives a frame).
namespace packmt {
int nthreads = [] { const char* e = getenv("FNV_PACK_MT"); int n = e ? atoi(e) : 0; return n < 0 ? 0 : n > 3 ? 3 : n; }();
const bool slog = getenv("FNV_PACK_MT_LOG") != nullptr;
thread_local bool worker = false;
struct Rec { uint32_t renderer, packet, skin, part, decl, vt_decl, vt_packet, frame; };
std::unordered_map<uint32_t, std::vector<Rec>> reg;     // model -> its partitions (game thread only)
std::vector<uint32_t> changed;                            // models marked changed since the last dispatch (chmx)
std::mutex chmx;                                          // MarkAsChanged also runs on the engine's tasklet threads
constexpr int kMaxJobs = 64;
struct Job { Rec r; uint32_t model; uint16_t dirty; uint8_t result; bool ran, used; std::atomic<bool> stale, done; };
Job jobs[kMaxJobs];
int njobs = 0;
uint32_t batch_frame = ~0u;
bool running = false;
std::atomic<int> next{0};
std::atomic<bool> all_stale{false};
pthread_t main_tid;
bool have_main = false;
pthread_mutex_t mx = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t cv = PTHREAD_COND_INITIALIZER, done_cv = PTHREAD_COND_INITIALIZER;
uint32_t generation = 0;
int done_count = 0, nwk = 0;
FnvCpu* cpus[4];
std::atomic<uint64_t> st_unexpected{0}, st_busy_ns{0};
uint64_t st_jobs, st_used, st_stale, st_miss, st_serial, st_serial_ns, st_wait_ns, st_frames, st_cand;
uint64_t now_ns()
{
    return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
void run_jobs(FnvCpu& c)
{
    for (;;)
    {
        int i = next.fetch_add(1, std::memory_order_relaxed);
        if (i >= njobs) return;
        Job& j = jobs[i];
        if (!j.stale.load(std::memory_order_acquire) && !all_stale.load(std::memory_order_acquire))
        {
            uint64_t t0 = slog ? now_ns() : 0;
            c.ecx = j.r.renderer;
            const uint32_t a[6] = {j.r.packet, j.model, j.r.skin, j.r.part, j.r.decl, 0};
            j.result = (uint8_t)fnv_guest_call(c, 0x00e6d780u, a, 6);
            j.ran = true;
            if (slog) st_busy_ns += now_ns() - t0;
        }
        j.done.store(true, std::memory_order_release);
    }
}
void wfn(void* p)
{
    int id = (int)(intptr_t)p;
    fnv_host_set_thread_name(0, "packmt");
    cpus[id] = fnv_host_guest_thread_cpu(1u << 20);
    worker = true;
    uint32_t mygen = 0;
    for (;;)
    {
        pthread_mutex_lock(&mx);
        while (generation == mygen) pthread_cond_wait(&cv, &mx);
        mygen = generation;
        pthread_mutex_unlock(&mx);
        run_jobs(*cpus[id]);
        pthread_mutex_lock(&mx);
        if (++done_count >= nwk) pthread_cond_signal(&done_cv);
        pthread_mutex_unlock(&mx);
    }
}
bool ensure_pool()
{
    static int state = 0;
    if (state) return state == 1;
    state = 2;
    if (nthreads < 1 || !fnv_host_guest_thread_cpu) return false;
    nwk = nthreads;
    for (int i = 0; i < nwk; ++i) fnv_host_spawn(wfn, (void*)(intptr_t)i);
    char b[96];
    snprintf(b, sizeof b, "[packmt] skinned repacking on %d worker threads\n", nwk);
    fnv_host_log(b);
    state = 1;
    return true;
}
void join()
{
    if (!running) return;
    pthread_mutex_lock(&mx);
    while (done_count < nwk) pthread_cond_wait(&done_cv, &mx);
    pthread_mutex_unlock(&mx);
    std::lock_guard<std::mutex> lk(chmx);
    running = false;
}
void on_present()
{
    join();
    if (slog && have_main && ++st_frames == 300)
    {
        char b[320];
        snprintf(b, sizeof b, "[packmt] per frame: %.1f candidates, %.1f jobs, %.1f used, %.2f stale, %.2f mismatched; serial repacks %.1f "
                 "(%.2f ms); game thread waited %.2f ms; workers busy %.2f ms; unexpected allocations on a worker %llu\n",
                 st_cand / 300.0, st_jobs / 300.0, st_used / 300.0, st_stale / 300.0, st_miss / 300.0, st_serial / 300.0,
                 st_serial_ns / 300e6, st_wait_ns / 300e6, st_busy_ns.load() / 300e6, (unsigned long long)st_unexpected.load());
        fnv_host_log(b);
        st_cand = st_jobs = st_used = st_stale = st_miss = st_serial = st_serial_ns = st_wait_ns = st_frames = 0;
        st_busy_ns = 0;
    }
}
bool pure(const Rec& r)
{
    if (M32(r.part + 0x28) != r.packet || M32(r.decl) != r.vt_decl || M32(r.packet) != r.vt_packet) return false;
    const uint32_t n = M32(r.packet + 0x20), e = M32(r.packet + 0x28);
    if (!n || n > 4 || !e || n != M32(r.decl + 0x20)) return false;
    for (uint32_t i = 0; i < n; ++i)
    {
        const uint32_t x = M32(e + 4 * i);
        if (!x || !M32(x + 8)) return false;
    }
    return true;
}
void dispatch(FnvCpu& s)
{
    join();
    if (!have_main) { main_tid = pthread_self(); have_main = true; }
    njobs = 0;
    std::vector<uint32_t> ch;
    { std::lock_guard<std::mutex> lk(chmx); ch.swap(changed); }
    if (nthreads < 1 || ch.empty() || !ensure_pool()) return;
    const uint32_t frame = g_present_count;
    std::sort(ch.begin(), ch.end());
    ch.erase(std::unique(ch.begin(), ch.end()), ch.end());
    for (uint32_t model : ch)
    {
        auto it = reg.find(model);
        if (it == reg.end()) continue;
        const uint16_t d = M16(model + 0xe);
        if ((d & 0x7000) == 0x4000 || !(d & 0xfef) || (d & 0x30)) continue;
        for (const Rec& r : it->second)
        {
            if (frame - r.frame > 2) continue;
            ++st_cand;
            if (njobs >= kMaxJobs || !pure(r)) continue;
            Job& j = jobs[njobs++];
            j.r = r; j.model = model; j.dirty = d; j.result = 0; j.ran = j.used = false;
            j.stale.store(false, std::memory_order_relaxed);
            j.done.store(false, std::memory_order_relaxed);
        }
    }
    if (reg.size() > 4096 || frame % 600 == 0)
        for (auto it = reg.begin(); it != reg.end();)
        {
            auto& v = it->second;
            v.erase(std::remove_if(v.begin(), v.end(), [&](const Rec& r) { return frame - r.frame > 600; }), v.end());
            it = v.empty() ? reg.erase(it) : std::next(it);
        }
    if (!njobs) return;
    st_jobs += njobs;
    // build each decl's D3D declaration here, so the workers' GetDeclaration only reads
    FnvCpu saved = s;
    s.esp -= 16;
    const uint32_t outp = s.esp;
    uint32_t last = 0;
    for (int i = 0; i < njobs; ++i)
    {
        const uint32_t decl = jobs[i].r.decl;
        if (decl == last) continue;
        last = decl;
        s.ecx = decl;
        const uint32_t a[2] = {outp, outp + 4};
        fnv_guest_call(s, M32(M32(decl) + 0xb0), a, 2);
    }
    s = saved;
    all_stale.store(false, std::memory_order_relaxed);
    next.store(0, std::memory_order_relaxed);
    { std::lock_guard<std::mutex> lk(chmx); batch_frame = frame; running = true; }   // marked() reads these
    pthread_mutex_lock(&mx);
    done_count = 0; ++generation;
    pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&mx);
}
// MarkAsChanged(flags) on model: collect; a job of this model already dispatched this frame is stale
void marked(uint32_t model, uint32_t flags)
{
    if (!(flags & 0xfff)) return;
    std::lock_guard<std::mutex> lk(chmx);
    if (running && batch_frame == g_present_count)
        for (int i = 0; i < njobs; ++i)
            if (jobs[i].model == model) jobs[i].stale.store(true, std::memory_order_release);
    if (flags & 1) changed.push_back(model);
}
// the serial hook: a job for this packet? true = handled (result returned)
bool consume(FnvCpu& s)
{
    if (batch_frame != g_present_count || !njobs) return false;
    const uint32_t packet = M32(s.esp + 4);
    for (int i = 0; i < njobs; ++i)
    {
        Job& j = jobs[i];
        if (j.r.packet != packet || j.used) continue;
        j.used = true;
        if (!j.done.load(std::memory_order_acquire))
        {
            uint64_t t0 = now_ns();
            while (!j.done.load(std::memory_order_acquire)) sched_yield();
            st_wait_ns += now_ns() - t0;
        }
        const uint32_t model = M32(s.esp + 8);
        if (j.stale.load(std::memory_order_acquire) || all_stale.load(std::memory_order_acquire) || !j.ran) { ++st_stale; return false; }
        if (s.ecx != j.r.renderer || model != j.model || M32(s.esp + 12) != j.r.skin || M32(s.esp + 16) != j.r.part ||
            M32(s.esp + 20) != j.r.decl || M8(s.esp + 24) || M16(model + 0xe) != j.dirty) { ++st_miss; return false; }
        ++st_used;
        hret(s, j.result, 6);
        return true;
    }
    return false;
}
// the serial path: remember the partition (repacks add it; every other call of a known model refreshes it, so a model
// whose animation updates only every few frames stays known while it is drawn)
void record(FnvCpu& s, bool add)
{
    const uint32_t model = M32(s.esp + 8), part = M32(s.esp + 16), decl = M32(s.esp + 20), packet = M32(s.esp + 4);
    if (!model || !part || !decl || !packet || M8(s.esp + 24)) return;
    if (!add)
    {
        auto it = reg.find(model);
        if (it == reg.end()) return;
        for (Rec& r : it->second)
            if (r.packet == packet && r.part == part && r.decl == decl && r.renderer == s.ecx && r.skin == M32(s.esp + 12))
            {
                r.frame = g_present_count;
                return;
            }
        return;
    }
    auto& v = reg[model];
    for (Rec& r : v)
        if (r.packet == packet)
        {
            r.renderer = s.ecx; r.skin = M32(s.esp + 12); r.part = part; r.decl = decl; r.vt_decl = M32(decl);
            r.vt_packet = M32(packet); r.frame = g_present_count;
            return;
        }
    if (v.size() < 8) v.push_back({s.ecx, packet, M32(s.esp + 12), part, decl, M32(decl), M32(packet), g_present_count});
}
}  // namespace packmt
void packmt_dispatch(FnvCpu& s)
{
    static uint32_t last = ~0u;
    if (packmt::nthreads < 1 || last == g_present_count) return;
    last = g_present_count;
    packmt::dispatch(s);
}
void packmt_present() { packmt::on_present(); }

// ---- Texture Size = the texture streaming budget (gfx_stream.h) ------------------------------------------------------
// The engine's option (iTexMipMapSkip, Renderer::iTexMipMapSkip 0x011c779c, copied to 0x0126efc4 by Renderer_Init and
// read by the DDS loader 0x00e68a80 to drop top mips: Large 0, Medium 1, Small 2) now sizes the streaming budget
// instead: the loader keeps every level (its minimum mip count 0x0126efc8, iTexMipMapMinimum, held at 32 >= any
// mip count), 0x0126efc4 keeps the choice for the menu and is published as g_pal_tex_pool every frame. Changing it
// in Settings applies at once (SettingsMenu_TextureSize 0x007d1b40 hook: the value is saved as before, the
// restart-required flag StartMenu+0x1a8 bit 0x400000 is left as it was). FNV_TEX_ENGINE_SKIP=1: the old behaviour.
extern std::atomic<uint32_t> g_pal_tex_pool;   // pal_d3d9.cpp
namespace texpool {
const bool engine_skip = [] { const char* e = getenv("FNV_TEX_ENGINE_SKIP"); return e && atoi(e) != 0; }();
}
void texpool_present()
{
    if (texpool::engine_skip) return;
    if (M32(0x0126efc8u) != 32) M32(0x0126efc8u) = 32;
    uint32_t v = M32(0x0126efc4u);
    g_pal_tex_pool.store(v > 2 ? 2 : v, std::memory_order_relaxed);
}
// LoadingMenu::Update (0x00789820, thiscall, no arguments) from LoadingMenuThread::ThreadProc (0x0078d490, return
// 0x0078d557): the loading-screen thread can call it after the main thread has destroyed the menu (singleton
// 0x011da0c0 cleared at 0x00788967), with `this` null: signal 11 reading this+0x5bc (H700 user sessions 2026-12-16,
// twice, and the earlier "known crash" with the same signature). A null menu has nothing to update: plain return.
void f_00789820_orig(FnvCpu& s);
void f_00789820(FnvCpu& s)
{
    if (!s.ecx)
    {
        static int logged;
        if (logged++ < 5) fnv_host_log("[hook] LoadingMenu::Update with no menu (loading thread race): skipped\n");
        s.esp += 4;                                     // thiscall, no arguments: plain ret
        return;
    }
    f_00789820_orig(s);
}
void f_007d1b40_orig(FnvCpu& s);
void f_007d1b40(FnvCpu& s)
{
    if (texpool::engine_skip) { f_007d1b40_orig(s); return; }
    const uint32_t opts = M32(s.esp + 4), menu = M32(0x011daac0u);
    const uint32_t keep = menu ? M32(menu + 0x1a8) & 0x400000u : 0;
    const bool saving = menu && (M32(menu + 0x1a8) & 0x20u);
    f_007d1b40_orig(s);
    if (menu) M32(menu + 0x1a8) = (M32(menu + 0x1a8) & ~0x400000u) | keep;
    if (saving && opts)
    {
        uint32_t v = M32(opts + 20);
        M32(0x0126efc4u) = v;
        g_pal_tex_pool.store(v > 2 ? 2 : v, std::memory_order_relaxed);
    }
}
void f_00a67090_orig(FnvCpu& s);
void f_00a67090(FnvCpu& s)    // NiGeometryData::MarkAsChanged: thiscall(flags), ret 4
{
    if (packmt::nthreads > 0) packmt::marked(s.ecx, M32(s.esp + 4));
    if (packdiag::active())
    {
        char b[160];
        snprintf(b, sizeof b, "[packdiag] M frame %u t %llu model %08x flags %x old %04x caller %08x main %d\n", g_present_count,
                 (unsigned long long)packdiag::us(), s.ecx, M32(s.esp + 4), M16(s.ecx + 0xe), M32(s.esp),
                 pthread_equal(pthread_self(), packdiag::main_tid) != 0);
        fnv_host_log(b);
    }
    f_00a67090_orig(s);
}
void f_00e6d780_orig(FnvCpu& s);
void f_00e6d780(FnvCpu& s)
{
    if (packmt::worker) return f_00e6d780_orig(s);
    if (packmt::nthreads > 0)
    {
        if (packmt::consume(s)) return;
        const uint32_t model = M32(s.esp + 8);
        if (model && M32(s.esp + 16) && !M8(s.esp + 24) && (M16(model + 0xe) & 0xfff) && (M16(model + 0xe) & 0x7000) != 0x4000)
        {
            packmt::record(s, true);
            if (packmt::slog)
            {
                uint64_t t0 = packmt::now_ns();
                f_00e6d780_orig(s);
                ++packmt::st_serial; packmt::st_serial_ns += packmt::now_ns() - t0;
                return;
            }
        }
        else if (model && M32(s.esp + 16) && !M8(s.esp + 24) && !packmt::reg.empty())
            packmt::record(s, false);
    }
    static const bool stats = getenv("FNV_HOOK_STATS") != nullptr;
    if (packdiag::active())
    {
        const uint32_t model = M32(s.esp + 8);
        const uint32_t d = model ? M16(model + 0xe) : 0;
        if (M8(s.esp + 24) || (d & 0x7000) != 0x4000 || (d & 0xfff))
        {
            char b[220];
            snprintf(b, sizeof b, "[packdiag] P frame %u t %llu packet %08x model %08x skin %08x part %08x decl %08x force %u dirty %04x caller %08x main %d\n",
                     g_present_count, (unsigned long long)packdiag::us(), M32(s.esp + 4), model, M32(s.esp + 12), M32(s.esp + 16),
                     M32(s.esp + 20), M8(s.esp + 24), d, M32(s.esp), pthread_equal(pthread_self(), packdiag::main_tid) != 0);
            fnv_host_log(b);
            g_pal_pack_diag = 1;
            f_00e6d780_orig(s);
            g_pal_pack_diag = 0;
            return;
        }
    }
    if (stats)
    {
        const uint32_t model = M32(s.esp + 8), force = M8(s.esp + 24);
        ++packstats::updates;
        packstats::forced += force != 0;
        const uint32_t d = model ? M16(model + 0xe) : 0xffffu;
        ++packstats::dirty[d];
        packstats::report();
        const uint64_t p0 = packstats::packs;
        f_00e6d780_orig(s);
        packstats::packs_by[d] += packstats::packs - p0;   // packs this update caused, by its dirty flags
        return;
    }
    f_00e6d780_orig(s);
}
void f_00e76770_orig(FnvCpu& s);
void f_00e76770(FnvCpu& s)
{
    static const bool stats = getenv("FNV_HOOK_STATS") != nullptr;
    if (stats) ++packstats::packs;
    f_00e76770_orig(s);
}

// ---- TES::LockHavokUpdateMT (0x00453860): serialise the Havok update against cell changes ---------------------------
// The engine serialises the Havok world update (TES::UpdateCellAnimations -> UpdateManagedNodes -> bhkWorld::Update ->
// cleanupDirtyIslands) against cell attach/detach (TESObjectREFR::Unload3D / DetachHavok) with this lock. In
// multi-threaded mode its body is a RecursiveLock Enter/Leave on the ActorTaskManager that does not actually exclude
// the actor/scene-graph tasklet threads, so a cell change can empty a Havok island while a worker is sorting it -- the
// cleanupDirtyIslands null crash, culprited on bTaskletActorSceneGraphUpdates. FNV_HAVOK_SERIALISE replaces the
// thread-count-gated body with a real host mutex so the detach and the managed-nodes/Havok step cannot overlap. Off by
// default (the shipping build keeps the engine behaviour). thiscall: [esp+4] = lock (1 acquire, 0 release).
void f_00453860_orig(FnvCpu& s);
void f_00453860(FnvCpu& s)
{
    static const bool ser = getenv("FNV_HAVOK_SERIALISE") != nullptr;
    if (!ser)
    {
        f_00453860_orig(s);
        return;
    }
    static std::mutex havok;
    if (M32(s.esp + 4))
        havok.lock();
    else
        havok.unlock();
}

// ---- hkpWorldOperationUtil::cleanupDirtyIslands (0x00cb55d0): drop corrupt islands from the dirty list ----------------
// A cell change (TESObjectREFR::Unload3D / DetachHavok) frees an actor's Havok entity; the island that held it can be
// left in the world's dirty-island list (hkpWorld m_40, hkArrayBase { m_data @+0x40, m_iElementCount @+0x44 }) with a
// dangling entity pointer (entities.data[0], data @+0x48) or emptied. cleanupDirtyIslands sorts that list with
// worldOperationUtil_less_hkSimulationIslandPtr (0x00cb3f90), which derefs entities.data[0]->m_uid, and the merge loop
// derefs it->entities.data[0] (hkpworldoperationutil.cpp ~5155) -- both fault on the dangling/empty island. That is the
// intermittent Havok null crash on cell changes (0x00cb3f90 / 0x00cb55fa), culprited on bTaskletActorSceneGraphUpdates:
// TES_LockHavokUpdateMT does not exclude the actor/scene-graph tasklet threads, and skipping the AI physics step during
// the change did not help (the corrupt island persists to the next world step). So the fix is here: before the sort, drop
// any island whose pointer, entity array, count, or first entity is not a plausible guest-heap address, and reset its
// dirtyIndex (@+0x22) to 0xffff so a reused island re-marks itself. A dropped island has nothing valid to simulate, so
// skipping it is inert. FNV_HAVOK_STRIP=0 disables (A/B). cdecl: [esp+4] = owner (hkpWorld*).
void f_00cb55d0_orig(FnvCpu& s);
void f_00cb55d0(FnvCpu& s)
{
    static const int mode = getenv("FNV_HAVOK_STRIP") && getenv("FNV_HAVOK_STRIP")[0] == '0' ? 0 : 1;
    static const bool log = getenv("FNV_HOOK_LOG") != nullptr;
    if (mode)
    {
        uint32_t owner = M32(s.esp + 4);
        uint32_t list = owner ? M32(owner + 0x40) : 0;   // m_40.m_data
        uint32_t count = owner ? M32(owner + 0x44) : 0;  // m_40.m_iElementCount
        if (log)
        {
            static bool once = false;
            if (!once)
            {
                once = true;
                char b[128];
                snprintf(b, sizeof b, "[hook] cleanupDirtyIslands validity filter active: owner %08x count %u\n", owner, count);
                fnv_host_log(b);
            }
        }
        if (owner && list && count > 0 && (int)count < (1 << 20))
        {
            uint32_t w = 0, dropped = 0;
            char reasons[8][24];
            int nreason = 0;
            for (uint32_t i = 0; i < count; ++i)
            {
                uint32_t isl = M32(list + 4 * i);
                // A cell change can free an actor's Havok entity while its island still references it, leaving a
                // dangling entity pointer (data[0]) or an empty island in the dirty list; the comparator derefs
                // data[0]->m_uid and faults. Drop any island whose pointer, entity array, count, or first entity
                // is not a plausible guest-heap address (arena [0x40000000,0xa7000000) / BMEM reserve to 0xf7000000).
                const char* reason = nullptr;
                uint32_t data = 0, cnt = 0, e0 = 0;
                if (isl == 0)
                    reason = nullptr;   // NULL hole in the list: the comparator/cleanup already skip these
                else if (isl < 0x40000000u || isl >= 0xf7000000u)
                    reason = "isl";
                else
                {
                    data = M32(isl + 0x48);  // entities.data
                    cnt = M32(isl + 0x4c);   // entities.count
                    if (data < 0x40000000u || data >= 0xf7000000u)
                        reason = "data";
                    else if (cnt == 0)
                        reason = "cnt0";
                    else if (cnt > 1000000u)
                        reason = "ctnhuge";
                    else
                    {
                        e0 = M32(data);   // entities.data[0] (safe: data is in the arena)
                        if (e0 < 0x40000000u || e0 >= 0xf7000000u)
                            reason = "e0";
                    }
                }
                if (reason)
                {
                    if (nreason < 8)
                        snprintf(reasons[nreason++], 24, "%s isl=%08x d=%08x c=%u e0=%08x", reason, isl, data, cnt, e0);
                    if (isl >= 0x40000000u && isl < 0xf7000000u)
                        M16(isl + 0x22) = 0xffff;   // dirtyIndex: clean (no longer in the dirty list)
                    ++dropped;
                    continue;
                }
                if (w != i)
                    M32(list + 4 * w) = isl;
                ++w;
            }
            if (dropped)
            {
                M32(owner + 0x44) = w;
                if (log)
                {
                    char b[512];
                    int n = snprintf(b, sizeof b, "[hook] CDI owner %08x: dropped %u bad of %u (now %u):", owner, dropped,
                                     count, w);
                    for (int r = 0; r < nreason && n < 480; ++r)
                        n += snprintf(b + n, sizeof b - n, " [%s]", reasons[r]);
                    if (n < (int)sizeof b)
                        b[n++] = '\n';
                    fnv_host_log(b);
                }
            }
        }
    }
    f_00cb55d0_orig(s);
}

// ---- FNV_FASTMATH (default off since 2026-12-16): native versions of hot small math leaves ------------------------------------------
// The lifted bodies are unoptimised x87 code (frame pointer, every value through the stack, helper calls); these are
// called from culling, draw submission and animation tens of thousands of times a frame. Each native version computes
// in double in the original's x87 order and rounds to float exactly where the original stores (fstp dword), so the
// results equal the lifted code's (which runs x87 in double). FNV_FASTMATH=0: the lifted originals.
// FNV_FASTMATH_CHECK=n: every n-th call also runs the original and logs any difference (first 20, then counts).
void f_0043f8d0_orig(FnvCpu& s);   // NiMatrix3::operator*(const NiMatrix3&) (thiscall, result ptr, rhs; ret 8)
void f_004b4500_orig(FnvCpu& s);   // NiMatrix3::operator*(const NiPoint3&) (thiscall, result ptr, v; ret 8)
void f_00439e90_orig(FnvCpu& s);   // NiPoint3::operator+ (thiscall, result ptr, v; ret 8)
void f_00439ef0_orig(FnvCpu& s);   // NiPoint3::operator- (thiscall, result ptr, v; ret 8)
void f_00476930_orig(FnvCpu& s);   // NiMatrix3::GetRow(int, NiPoint3*) (thiscall; ret 8)
void f_004b6160_orig(FnvCpu& s);   // NiPlane::Distance(const NiPoint3&) -> float in st0 (thiscall; ret 4)
void f_004b6100_orig(FnvCpu& s);   // NiBound::WhichSide(const NiPlane&) -> 0/1/2 (thiscall; ret 4)
void f_0049da80_orig(FnvCpu& s);   // NiPlane::WhichSide(const NiPoint3&) -> 0/1/2, against the double at 0x01012060 (ret 4)
namespace fastmath {
const bool on = [] { const char* e = getenv("FNV_FASTMATH"); return e && atoi(e) != 0; }();   // code default off; launchers set 1 (pinned A/B 2026-12-20: +2.6-2.9%, 6/6 pairs)
const uint32_t check = [] { const char* e = getenv("FNV_FASTMATH_CHECK"); return e ? (uint32_t)atoi(e) : 0u; }();
std::atomic<uint32_t> ncall{0}, nbad{0}, nchk{0};
inline float LF(uint32_t a) { float f; memcpy(&f, (const void*)(uintptr_t)a, 4); return f; }
inline void SF(uint32_t a, float f) { memcpy((void*)(uintptr_t)a, &f, 4); }
inline bool due() { return check && ncall.fetch_add(1, std::memory_order_relaxed) % check == 0; }
void report(const char* fn, const float* want, const float* got, int n)
{
    nchk.fetch_add(1, std::memory_order_relaxed);
    if (!memcmp(want, got, 4 * n)) return;
    uint32_t b = nbad.fetch_add(1, std::memory_order_relaxed);
    if (b < 20 || (b & (b - 1)) == 0)
    {
        char m[200];
        snprintf(m, sizeof m, "[fastmath] %s differs (#%u of %u checked): orig %.9g %.9g %.9g native %.9g %.9g %.9g\n", fn, b + 1,
                 nchk.load(), want[0], n > 1 ? want[1] : 0.f, n > 2 ? want[2] : 0.f, got[0], n > 1 ? got[1] : 0.f, n > 2 ? got[2] : 0.f);
        fnv_host_log(m);
    }
}
inline float dot3(uint32_t a, uint32_t b) { return (float)(((double)LF(a) * LF(b) + (double)LF(a + 4) * LF(b + 4)) + (double)LF(a + 8) * LF(b + 8)); }
}  // namespace fastmath

void f_0043f8d0(FnvCpu& s)
{
    using namespace fastmath;
    if (!on) return f_0043f8d0_orig(s);
    const uint32_t A = s.ecx, res = M32(s.esp + 4), B = M32(s.esp + 8);
    float r[9];
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
            r[3 * i + j] = (float)(((double)LF(A + 12 * i) * LF(B + 4 * j) + (double)LF(A + 12 * i + 4) * LF(B + 12 + 4 * j)) +
                                   (double)LF(A + 12 * i + 8) * LF(B + 24 + 4 * j));
    if (due())
    {
        f_0043f8d0_orig(s);
        float w[9]; memcpy(w, (const void*)(uintptr_t)res, 36);
        report("matrix*matrix", w, r, 9);
        return;
    }
    memcpy((void*)(uintptr_t)res, r, 36);
    s.eax = res; s.ecx = 0; s.edx = B; s.esp += 12;
}
void f_004b4500(FnvCpu& s)
{
    using namespace fastmath;
    if (!on) return f_004b4500_orig(s);
    const uint32_t M = s.ecx, res = M32(s.esp + 4), v = M32(s.esp + 8);
    float r[3] = {dot3(M, v), dot3(M + 12, v), dot3(M + 24, v)};
    if (due()) { f_004b4500_orig(s); float w[3]; memcpy(w, (const void*)(uintptr_t)res, 12); report("matrix*point", w, r, 3); return; }
    memcpy((void*)(uintptr_t)res, r, 12);
    s.eax = res; s.ecx = res; s.esp += 12;
}
static inline void fm_addsub(FnvCpu& s, bool sub, void (*orig)(FnvCpu&))
{
    using namespace fastmath;
    const uint32_t a = s.ecx, res = M32(s.esp + 4), b = M32(s.esp + 8);
    float r[3];
    for (int k = 0; k < 3; ++k) r[k] = sub ? (float)((double)LF(a + 4 * k) - LF(b + 4 * k)) : (float)((double)LF(a + 4 * k) + LF(b + 4 * k));
    if (due()) { orig(s); float w[3]; memcpy(w, (const void*)(uintptr_t)res, 12); report(sub ? "point-point" : "point+point", w, r, 3); return; }
    memcpy((void*)(uintptr_t)res, r, 12);
    s.eax = res; s.ecx = res; s.esp += 12;
}
// NiTransform::operator* (thiscall, result at +4, rhs at +8; ret 8): rotation = lhs.rot * rhs.rot,
// translation = lhs.translate + (lhs.rot * rhs.translate) * lhs.scale, scale = lhs.scale * rhs.scale.
// Layout: rotation +0 (36), translation +0x24 (12), scale +0x30. All sub-ops in double, rounded at each store.
void f_0062c250_orig(FnvCpu& s);
void f_0062c250(FnvCpu& s)
{
    using namespace fastmath;
    if (!on) return f_0062c250_orig(s);
    const uint32_t lhs = s.ecx, res = M32(s.esp + 4), rhs = M32(s.esp + 8);
    float r[13];
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
            r[3 * i + j] = (float)(((double)LF(lhs + 12 * i) * LF(rhs + 4 * j) + (double)LF(lhs + 12 * i + 4) * LF(rhs + 12 + 4 * j)) +
                               (double)LF(lhs + 12 * i + 8) * LF(rhs + 24 + 4 * j));
    const float ls = LF(lhs + 0x30u);
    for (int k = 0; k < 3; ++k)
    {
        float rot = dot3(lhs + 12 * k, rhs + 0x24u);
        r[9 + k] = (float)((double)LF(lhs + 0x24u + 4 * k) + (double)((float)((double)rot * (double)ls)));
    }
    r[12] = (float)((double)ls * (double)LF(rhs + 0x30u));
    if (due())
    {
        f_0062c250_orig(s);
        float w[13]; memcpy(w, (const void*)(uintptr_t)res, 52);
        report("transform*transform", w, r, 13);
        return;
    }
    memcpy((void*)(uintptr_t)res, r, 52);
    s.eax = res; s.esp += 12;
}
void f_00439e90(FnvCpu& s) { if (!fastmath::on) return f_00439e90_orig(s); fm_addsub(s, false, f_00439e90_orig); }
void f_00439ef0(FnvCpu& s) { if (!fastmath::on) return f_00439ef0_orig(s); fm_addsub(s, true, f_00439ef0_orig); }
void f_00476930(FnvCpu& s)
{
    using namespace fastmath;
    if (!on) return f_00476930_orig(s);
    const uint32_t M = s.ecx, row = M32(s.esp + 4), out = M32(s.esp + 8);
    const uint32_t src = M + row * 12u;
    float r[3] = {(float)(double)LF(src), (float)(double)LF(src + 4), (float)(double)LF(src + 8)};
    if (due()) { f_00476930_orig(s); float w[3]; memcpy(w, (const void*)(uintptr_t)out, 12); report("GetRow", w, r, 3); return; }
    memcpy((void*)(uintptr_t)out, r, 12);
    s.eax = row * 12u; s.ecx = out; s.edx = M; s.esp += 12;
}
static inline float fm_plane_distance(uint32_t plane, uint32_t p)
{
    using namespace fastmath;
    const float dot = dot3(plane, p);                            // NiPoint3 dot, rounded to float (fstp)
    return (float)((double)dot - LF(plane + 12));               // minus the constant, rounded to float (fstp)
}
void f_004b6160(FnvCpu& s)
{
    using namespace fastmath;
    if (!on) return f_004b6160_orig(s);
    const uint32_t plane = s.ecx, p = M32(s.esp + 4);
    const float d = fm_plane_distance(plane, p);
    if (due()) { f_004b6160_orig(s); float w = (float)s.st[s.depth - 1]; report("NiPlane::Distance", &w, &d, 1); return; }
    s.st[s.depth++] = (double)d;
    s.eax = p; s.ecx = plane; s.esp += 8;
}
void f_004b6100(FnvCpu& s)
{
    using namespace fastmath;
    if (!on) return f_004b6100_orig(s);
    const uint32_t bound = s.ecx, plane = M32(s.esp + 4);
    const double d = fm_plane_distance(plane, bound), r = LF(bound + 12);
    const uint32_t side = d <= -r ? 2u : d >= r ? 1u : 0u;
    if (due()) { f_004b6100_orig(s); float w = (float)s.eax, g = (float)side; report("NiBound::WhichSide", &w, &g, 1); return; }
    s.eax = side; s.esp += 8;
}
void f_0049da80(FnvCpu& s)
{
    using namespace fastmath;
    if (!on) return f_0049da80_orig(s);
    const uint32_t plane = s.ecx, p = M32(s.esp + 4);
    const double d = (float)((((double)LF(plane) * LF(p) + (double)LF(plane + 4) * LF(p + 4)) + (double)LF(plane + 8) * LF(p + 8)) - LF(plane + 12));
    double K; memcpy(&K, (const void*)(uintptr_t)0x01012060u, 8);
    const uint32_t side = d < K ? 2u : d > K ? 1u : 0u;
    if (due()) { f_0049da80_orig(s); float w = (float)s.eax, g = (float)side; report("NiPlane::WhichSide", &w, &g, 1); return; }
    s.eax = side; s.esp += 8;
}
// NiBound::Merge(const NiBound&) (thiscall; ret 4), 0x00a7f3f0: grow this sphere (center +0, radius +0xc) to enclose
// the other. ~1.5% of the clone's Strip main thread (skeleton/scene bound merges). Follows the x87 code exactly:
// delta/radius difference rounded to float at each fstp, squared length summed in double, sqrt via _CIsqrt (double)
// rounded to float, epsilon at 0x011ab3c0, 0.5 at 0x01011588 (double); NaN paths take the same branches.
void f_00a7f3f0_orig(FnvCpu& s);
void f_00a7f3f0(FnvCpu& s)
{
    using namespace fastmath;
    static const bool merge_on = [] { const char* e = getenv("FNV_FASTMATH_MERGE"); return e && atoi(e) != 0; }();   // opt-in (FNV_FASTMATH_MERGE=1): exact, but no fps gain on the clone Strip save (2027-01-01)
    if (!on || !merge_on) return f_00a7f3f0_orig(s);
    const uint32_t a = s.ecx, b = M32(s.esp + 4);
    float c[4]; memcpy(c, (const void*)(uintptr_t)a, 16);                 // result, starts as this
    float bb[4]; memcpy(bb, (const void*)(uintptr_t)b, 16);
    const float d[3] = {(float)((double)c[0] - bb[0]), (float)((double)c[1] - bb[1]), (float)((double)c[2] - bb[2])};
    const float dsq = (float)(((double)d[0] * d[0] + (double)d[1] * d[1]) + (double)d[2] * d[2]);
    const float rd = (float)((double)bb[3] - c[3]);
    const float rd2 = (float)((double)rd * rd);
    bool grow;
    if (rd >= 0.0f)
    {
        if (rd2 >= dsq) { memcpy(c, bb, 16); grow = false; }              // the other contains this
        else grow = true;
    }
    else grow = rd2 < dsq;                                                 // false: this contains the other
    if (grow)
    {
        const float dist = (float)sqrt((double)dsq);
        if (LF(0x011ab3c0u) < dist)
        {
            const float t = (float)(((double)dist - rd) / ((double)dist + dist));
            for (int k = 0; k < 3; ++k) c[k] = (float)((double)bb[k] + (double)(float)((double)d[k] * t));
        }
        double half; memcpy(&half, (const void*)(uintptr_t)0x01011588u, 8);
        c[3] = (float)((((double)dist + bb[3]) + c[3]) * half);          // c[3] is still this radius here
    }
    if (due())
    {
        f_00a7f3f0_orig(s);
        float w[4]; memcpy(w, (const void*)(uintptr_t)a, 16);
        report("NiBound::Merge", w, c, 4);
        return;
    }
    memcpy((void*)(uintptr_t)a, c, 16);
    s.esp += 8;
}

// Interior heap decommit: RebuildFreeLists only trims the trailing free tail, so interior free blocks stay
// committed forever. MemoryHeap::DecommitPages (0x00aa7d60) exists for exactly this but has no call site.
// The hook runs after _orig, still inside InsertFreeBlock's CriticalSectionO, so the block chain is stable;
// it calls the lifted DecommitPages on free, not-yet-decommitted blocks >= one 64 KiB page (main heap only,
// at most FNV_HEAP_DECOMMIT_SECS apart, <= 32 blocks per sweep). On this port MEM_DECOMMIT is MADV_DONTNEED
// and recommit on reuse is a no-op, so RSS drops immediately. Census diagnostic: ~8 MB decommittable at the
// Strip steady state (10 MB during load) of ~16 MB free.
void f_00aa9a70_orig(FnvCpu& s);
void f_00aa9a70(FnvCpu& s)
{
    static const double dec_secs = getenv("FNV_HEAP_DECOMMIT_SECS") ? atof(getenv("FNV_HEAP_DECOMMIT_SECS")) : 0.0;
    const FnvCpu saved = s;
    f_00aa9a70_orig(s);
    if (dec_secs <= 0) return;
    static double last_dec = 0.0;
    const double now = fnv_host_elapsed();
    if (now - last_dec < dec_secs) return;
    const uint32_t heap = saved.ecx;
    if (M32(heap + 0x14u) != 0xc800000u) return;  // MemHeapSize: main heap only
    last_dec = now;
    const uint32_t page = M32(heap + 0x10u), mem = M32(heap + 0x30u), cur = M32(heap + 0x1cu);
    const uint32_t end = mem + M32(heap + 0x24u);
    if (!page || !mem || !cur) return;
    uint32_t blk = M32(heap + 0x38u);
    int done = 0;
    while (blk && blk != end && done < 32)
    {
        if (blk < mem || blk >= mem + cur) break;
        const uint32_t flags = M32(blk + 4u), size = flags & 0xfffffffu;
        if (size < 8u || size > cur) break;
        if ((flags & 0x40000000u) && !(flags & 0x20000000u) && size >= page)
        {
            FnvCpu c = saved;
            c.ecx = heap;
            fnv_guest_call(c, 0x00aa7d60u, &blk, 1);  // DecommitPages(blk)
            ++done;
        }
        blk += size + 8u;
    }
    if (done) { char b[96]; snprintf(b, sizeof b, "[mem] heap decommit: %d blocks\n", done); fnv_host_log(b); }
}
