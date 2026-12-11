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
void f_00c44c40_orig(FnvCpu& s);
void f_00c44c40(FnvCpu& s)
{
    static std::mutex busy;
    static const bool log = getenv("FNV_HOOK_LOG") != nullptr;
    if (busy.try_lock())
    {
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
// Draw distance (Settings > Display > Draw Distance; port.ini drawdist=full|far|medium|near; FNV_DRAW_DIST=<units>
// overrides): the main culling pass skips any object whose bounding sphere lies wholly beyond the distance from the
// camera. The engine has no such limit (only per-category fades, distant LOD and a far plane at ~354k units).
// Large terrain/LOD blocks stay while any part of them is inside. Takes effect at once.
namespace drawdist {
const char* const kNames[] = {"full", "far", "medium", "near"};
const float kUnits[] = {0.f, 40000.f, 20000.f, 10000.f};   // 4096 units = one cell (~58 m)
int g_level = -1;                                           // -1: not read yet (port.ini needs the docs path)
int level()
{
    if (g_level < 0)
    {
        g_level = 0;
        if (const char* v = portini::get("drawdist"))
            for (int i = 0; i < 4; ++i) if (!strcmp(v, kNames[i])) g_level = i;
    }
    return g_level;
}
float dist()
{
    static const float env = getenv("FNV_DRAW_DIST") ? (float)atof(getenv("FNV_DRAW_DIST")) : -1.f;
    return env >= 0.f ? env : kUnits[level()];
}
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

static bool obj_dump_frame(uint32_t frame);
void f_00c4f070_orig(FnvCpu& s);
// ---- parallel culling (FNV_PAR_CULL=<threads>, default 0 = off) ----------------------------------------------------
// The main culling pass is a serial DFS (NiCullingProcess::Process 0x00c4f070 -> scene->Cull -> BSCullingProcess::Process
// per object) and is ~23% of the game thread on the Strip. With FNV_PAR_CULL=n a persistent pool of n-1 worker threads
// plus the calling thread cull the scene root's children by dynamic work-stealing (one shared atomic child counter),
// each running the engine's own recursion (f_00c4f070_orig, one call per child) on a CLONED culler -- BSCullingProcess
// is 0x160 bytes, and the clone's visible set at +0x08 points at a per-thread NiVisibleArray { NiGeometry** data; uint
// count; } -- so no appends and no culler state is shared. Every processed child records its visible segment (worker id,
// start, count); the merge copies the segments in child-index order, reproducing the serial DFS order exactly (draw
// order and therefore rendering unchanged). The workers are created once and reused across frames (a generation counter
// + condvar wakes them), so there is no per-frame thread spawn/join, and stealing balances uneven subtrees that
// contiguous chunks leave lopsided. Only the main pass, and only when the culler appends straight to the visible set
// (m_bUseVirtualAppend at +0x04 clear; with a virtual append the accumulator is shared and we stay serial). The port's
// occlusion / draw-distance / screen-cull hooks apply to the clones too (parcul::is_clone).
#include "pal.h"
namespace parcul
{
int nthreads = [] { const char* e = getenv("FNV_PAR_CULL"); return e ? atoi(e) : 0; }();
uint32_t last = ~0u;
struct W { uint32_t clone = 0, set = 0, stack = 0, data = 0; FnvCpu s = {}; };
W wk[8];
int nwk = 0;                        // worker threads created (ids 1..nwk); id 0 is the calling thread
uint32_t g_camera = 0, g_kids = 0, g_n = 0;
std::atomic<uint32_t> next_child{ 0 };
std::vector<uint64_t> child_seg;    // [c] = wid | start<<8 | count<<24; written by the thread that steals child c
pthread_mutex_t mx = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t cv = PTHREAD_COND_INITIALIZER, done_cv = PTHREAD_COND_INITIALIZER;
int done_count = 0;                 // workers that finished this frame (guarded by mx)
uint32_t generation = 0;            // bumped per frame to wake the pool (guarded by mx)
bool is_clone(uint32_t ecx)
{
    for (int i = 1; i <= nwk; ++i) if (wk[i].clone == ecx) return true;
    return false;
}
void process_child(int wid, uint32_t c)
{
    W& w = wk[wid];
    uint32_t child = M32(g_kids + 4 * c), before = M32(w.set + 4);
    if (child)
    {
        FnvCpu& s = w.s;
        M32(s.esp) = 0;
        M32(s.esp + 4) = g_camera;
        M32(s.esp + 8) = child;
        M32(s.esp + 12) = w.set;
        f_00c4f070_orig(s);
    }
    uint32_t after = M32(w.set + 4);
    child_seg[c] = (uint64_t)(uint8_t)wid | ((uint64_t)before << 8) | ((uint64_t)(after - before) << 24);
}
struct WArg { int i; };
WArg wargs[8];
void* wfn(void* p)
{
    int id = ((WArg*)p)->i;
    uint32_t mygen = 0;
    for (;;)
    {
        pthread_mutex_lock(&mx);
        while (generation == mygen) pthread_cond_wait(&cv, &mx);
        pthread_mutex_unlock(&mx);
        for (;;)
        {
            uint32_t c = next_child.fetch_add(1, std::memory_order_relaxed);
            if (c >= g_n) break;
            process_child(id, c);
        }
        pthread_mutex_lock(&mx);
        if (++done_count >= nwk) pthread_cond_signal(&done_cv);
        pthread_mutex_unlock(&mx);
    }
}
bool ensure_pool()
{
    static bool done = false;          // only the calling (culling) thread runs this; attempt once, never re-allocate
    if (done) return nwk > 0;
    done = true;
    int goal = nthreads < 8 ? nthreads - 1 : 7;
    for (int i = 0; i <= goal; ++i)
    {
        W& w = wk[i];
        w.stack = (uint32_t)(uintptr_t)low_alloc(0x20000);
        w.data = (uint32_t)(uintptr_t)low_alloc(65536 * 4);
        w.set = (uint32_t)(uintptr_t)low_calloc(64, 1);
        if (i) w.clone = (uint32_t)(uintptr_t)low_alloc(0x200);
        if (!w.stack || !w.data || !w.set || (i && !w.clone)) { nwk = 0; return false; }
    }
    int created = 0;
    for (int i = 1; i <= goal; ++i)
    {
        wargs[i].i = i;
        pthread_t t;
        if (pthread_create(&t, 0, wfn, &wargs[i]) != 0) break;
        ++created;
    }
    nwk = created;
    return true;
}
bool run(uint32_t culler, uint32_t camera, uint32_t scene, uint32_t realSet)
{
    if (nthreads < 2 || M8(culler + 0x04)) return false;
    uint32_t kids = M32(scene + 0xa0), n = M16(scene + 0xa6);
    if (!kids || n < 2 || !realSet) return false;
    if (!ensure_pool()) return false;
    g_camera = camera; g_kids = kids; g_n = n;
    child_seg.assign(n, 0);
    for (int i = 1; i <= nwk; ++i)   // clone the culler, reset its visible set, fresh FnvCpu on a scratch stack
    {
        W& w = wk[i];
        memcpy((void*)(uintptr_t)w.clone, (void*)(uintptr_t)culler, 0x160);
        M32(w.clone + 0x08) = w.set;
        M32(w.set) = w.data; M32(w.set + 4) = 0;
        w.s = FnvCpu{};
        w.s.ecx = w.clone; w.s.esp = w.stack + 0x20000 - 64;
    }
    {
        W& w = wk[0];                // the calling thread culls on the original culler and its own scratch stack
        M32(w.set) = w.data; M32(w.set + 4) = 0;
        w.s = FnvCpu{};
        w.s.ecx = culler; w.s.esp = w.stack + 0x20000 - 64;
    }
    next_child.store(0, std::memory_order_relaxed);
    pthread_mutex_lock(&mx);
    done_count = 0;
    ++generation;
    pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&mx);
    for (;;)                         // the calling thread steals too
    {
        uint32_t c = next_child.fetch_add(1, std::memory_order_relaxed);
        if (c >= n) break;
        process_child(0, c);
    }
    pthread_mutex_lock(&mx);
    while (done_count < nwk) pthread_cond_wait(&done_cv, &mx);
    pthread_mutex_unlock(&mx);
    uint32_t dst = M32(realSet), off = 0;   // merge in child-index order = serial DFS order
    for (uint32_t c = 0; c < n && off < 65535; ++c)
    {
        uint64_t seg = child_seg[c];
        int wid = (int)(seg & 0xff);
        uint32_t start = (uint32_t)((seg >> 8) & 0xffff), cnt = (uint32_t)((seg >> 24) & 0xffff);
        uint32_t src = wk[wid].data;
        if (off + cnt > 65535) cnt = 65535 - off;
        for (uint32_t j = 0; j < cnt; ++j) M32(dst + 4 * (off + j)) = M32(src + 4 * (start + j));
        off += cnt;
    }
    M32(realSet + 4) = off;
    return true;
}
}  // namespace parcul

// ---- scene-graph sizing diagnostic (FNV_SCENE_STATS=1): objects per top-level scene-root child on the main pass ----
// Precombine sizing for per-cell static merging: how many objects each scene-root child (subcell) contributes to the
// culling pass -- the per-object cost (culling + batching + draws) that merging a subcell's static meshes removes.
static bool g_sc_on = getenv("FNV_SCENE_STATS") != nullptr;
static uint32_t g_sc_cur = ~0u;
static uint64_t g_sc_per[256];
static uint32_t g_sc_nkids = 0;
static void g_sc_reset(uint32_t n) { g_sc_nkids = n < 256 ? n : 256; memset(g_sc_per, 0, sizeof g_sc_per); }
static void g_sc_dump(uint32_t frame)
{
    char b[600];
    int k = snprintf(b, sizeof b, "[scene] frame %u: %u root children, objects per child:", frame, g_sc_nkids);
    for (uint32_t i = 0; i < g_sc_nkids && k < (int)sizeof b - 24; ++i) k += snprintf(b + k, sizeof b - k, " %llu", (unsigned long long)g_sc_per[i]);
    fnv_host_log(b);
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
    if (float dd = drawdist::dist(); dd > 0.f)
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
    bool par = camera0 && camera0 == mcam0 && parcul::last != g_present_count &&
               parcul::run(s.ecx, camera0, M32(s.esp + 8), M32(s.esp + 12));
    if (par) parcul::last = g_present_count;
    if (!par)
    {
        if (g_sc_on && camera0 && camera0 == mcam0)
        {   // sizing diagnostic: cull each root child in order (same visible order as serial), tagging objects to it
            uint32_t scene = M32(s.esp + 8), kids = M32(scene + 0xa0), n = M16(scene + 0xa6);
            g_sc_reset(n);
            g_sc_cur = ~0u;
            for (uint32_t i = 0; i < n; ++i)
            {
                uint32_t child = M32(kids + 4 * i);
                if (!child) continue;
                g_sc_cur = i;
                M32(s.esp + 8) = child;
                f_00c4f070_orig(s);
                g_sc_cur = ~0u;
            }
            M32(s.esp + 8) = scene;
            if (g_present_count % 300 == 0) g_sc_dump(g_present_count);
        }
        else f_00c4f070_orig(s);
    }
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
void f_00c4ee90_orig(FnvCpu& s);
void f_00c4ee90(FnvCpu& s)
{
    if (g_sc_on && g_sc_cur != ~0u && g_sc_cur < 256) ++g_sc_per[g_sc_cur];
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
    if (drawdist::proc && (s.ecx == drawdist::proc || parcul::is_clone(s.ecx)))
    {
        uint32_t o = M32(s.esp + 4), b = o && o != drawdist::root && M32(o) != 0x010adcf8u ? M32(o + 0x20) : 0;   // not ShadowSceneNode
        if (b)
        {
            float x = occ::F(b) - drawdist::cx, y = occ::F(b + 4) - drawdist::cy, z = occ::F(b + 8) - drawdist::cz, r = occ::F(b + 12);
            ++drawdist::tested;
            // unmaintained bounds sit at the origin with radius ~1 (see occluded()): never culled
            if (r > 1.5f && !(occ::F(b) == 0.f && occ::F(b + 4) == 0.f && occ::F(b + 8) == 0.f) &&
                sqrtf(x * x + y * y + z * z) - r > drawdist::dist())
            {
                ++drawdist::culled;
                s.esp += 8;                               // ret 4
                return;
            }
        }
    }
    if (occ::proc && (s.ecx == occ::proc || parcul::is_clone(s.ecx)))
    {
        uint32_t o = M32(s.esp + 4), b = o && o != occ::root && M32(o) != 0x010adcf8u ? M32(o + 0x20) : 0;   // not ShadowSceneNode
        ++occ::tested;
        if (b && occ::occluded(b))
        {
            ++occ::culled;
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
            ++occ::culled_tiny;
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
// "Image Space" Off/On: On = image space everywhere, Off = only in menus (the Pip-Boy needs it). imagespace=on|menus;
// FNV_IMAGESPACE=menus|on|off.
namespace imgspace {
int g_mode = -1;   // -1 not decided yet, 0 untouched, else kImageSpace*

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
        int m = parse(getenv("FNV_IMAGESPACE"));
        if (!m) m = parse(portini::get("imagespace"));
        if (!m) m = parse(getenv("FNV_IMAGESPACE_DEFAULT"));
        g_mode = m;
    }
    return g_mode;
}
void option_callback(FnvCpu& s)   // cdecl(option)
{
    uint32_t opt = M32(s.esp + 4), sm = M32(0x011daac0u);
    if (sm && (M32(sm + 0x1a8) & 0x20))
    {
        int m = M32(opt + 0x14) == 1 ? kImageSpaceOn : kImageSpaceMenus;
        if (m != mode())
        {
            g_mode = m;
            portini::set("imagespace", m == kImageSpaceOn ? "on" : "menus");
            fnv_host_log(m == kImageSpaceOn ? "[settings] image space on\n" : "[settings] image space in menus only\n");
        }
    }
    else
    {
        M32(opt + 0x14) = mode() == kImageSpaceOn ? 1 : 0;
        M32(opt + 0x18) = 1;
    }
    hret(s, 0, 0);
}
}  // namespace imgspace

int fnv_imagespace_mode() { return imgspace::mode(); }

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
void option_callback(FnvCpu& s)   // cdecl(option); value 0 Full .. 3 Near
{
    uint32_t opt = M32(s.esp + 4), sm = M32(0x011daac0u);
    if (sm && (M32(sm + 0x1a8) & 0x20))
    {
        uint32_t want = M32(opt + 0x14);
        if (want < 4 && (int)want != level())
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
}  // namespace drawdist

// "FPS Cap" 20/30/60 (port.ini fpscap, default 60; FNV_FPS_CAP=<n> overrides, 0 = uncapped; headless benchmarks
// (FNV_BENCH) are never capped) and "FPS Counter" Off/On (port.ini fpscounter, default on; FNV_FPS=0 hides it).
// The cap is applied at the game thread's Present (pal_d3d9.cpp dv_Present).
namespace fpsopt {
const int kCaps[] = {20, 30, 60};
std::atomic<int> g_cap{-1}, g_counter{-1};     // -1: not read yet (port.ini needs the docs path from main)
int cap_index()
{
    int c = g_cap.load(std::memory_order_relaxed);
    if (c < 0)
    {
        c = 2;
        if (const char* v = portini::get("fpscap"))
            for (int i = 0; i < 3; ++i) if (atoi(v) == kCaps[i]) c = i;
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
void cap_callback(FnvCpu& s)   // cdecl(option); value 0 = 20 .. 2 = 60
{
    uint32_t opt = M32(s.esp + 4);
    if (in_menu_change())
    {
        uint32_t want = M32(opt + 0x14);
        if (want < 3 && (int)want != cap_index())
        {
            g_cap.store((int)want, std::memory_order_relaxed);
            char b[64];
            snprintf(b, sizeof b, "%d", kCaps[want]);
            portini::set("fpscap", b);
            snprintf(b, sizeof b, "[settings] fps cap %d\n", kCaps[want]);
            fnv_host_log(b);
        }
    }
    else
    {
        M32(opt + 0x14) = (uint32_t)cap_index();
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
}  // namespace fpsopt

int fnv_fps_cap()
{
    static const int env = getenv("FNV_FPS_CAP") ? atoi(getenv("FNV_FPS_CAP")) : getenv("FNV_BENCH") ? 0 : -1;
    return env >= 0 ? env : fpsopt::kCaps[fpsopt::cap_index()];
}
// "Resolution" 640x480 / 480x360 / 400x300 / 320x240 (port.ini resolution=WxH; unset: the front end's preset, 480x360
// on Linux). The game reads iSize W/H once at start-up, so a change applies at the next start. Answered through the
// INI layer (g_pal_ini_port_hook) ahead of what the player saved in FalloutPrefs.ini; FNV_INI/FNV_INI_EXTRA still win.
namespace resopt {
const int kW[] = {640, 480, 400, 320}, kH[] = {480, 360, 300, 240};
const char* const kNames[] = {"640x480", "480x360", "400x300", "320x240"};
std::atomic<int> g_res{-2};                    // -2: not read yet; -1: not set in port.ini
int index()
{
    int r = g_res.load(std::memory_order_relaxed);
    if (r == -2)
    {
        const char* d = fnv_host_docs();
        if (!d || !*d) return -1;                  // before main set the docs folder: ask again later
        r = -1;
        if (const char* v = portini::get("resolution"))
            for (int i = 0; i < 4; ++i) if (!strcmp(v, kNames[i])) r = i;
        g_res.store(r, std::memory_order_relaxed);
    }
    return r;
}
void callback(FnvCpu& s)   // cdecl(option); value 0 = 640x480 .. 3 = 320x240
{
    uint32_t opt = M32(s.esp + 4);
    if (fpsopt::in_menu_change())
    {
        uint32_t want = M32(opt + 0x14);
        if (want < 4 && (int)want != index())
        {
            g_res.store((int)want, std::memory_order_relaxed);
            portini::set("resolution", kNames[want]);
            char b[96];
            snprintf(b, sizeof b, "[settings] resolution %s (applies at the next start)\n", kNames[want]);
            fnv_host_log(b);
        }
    }
    else
    {
        M32(opt + 0x14) = (uint32_t)(index() < 0 ? 1 : index());
        M32(opt + 0x18) = 1;
    }
    hret(s, 0, 0);
}
const char* ini_value(const char* app, const char* key)
{
    if (strcasecmp(app, "Display")) return nullptr;
    bool w = !strcasecmp(key, "iSize W"), h = !strcasecmp(key, "iSize H");
    if (!w && !h) return nullptr;
    int i = index();
    if (i < 0) return nullptr;
    static char bw[8], bh[8];
    snprintf(bw, sizeof bw, "%d", kW[i]);
    snprintf(bh, sizeof bh, "%d", kH[i]);
    return w ? bw : bh;
}
const bool hooked = [] { g_pal_ini_port_hook = ini_value; return true; }();
}  // namespace resopt

bool fnv_fps_counter()
{
    static const bool env_off = getenv("FNV_FPS") && !atoi(getenv("FNV_FPS"));
    return !env_off && fpsopt::counter();
}

// appends a Display option with 2-4 values (labels; a null v0 = the game's Off/On)
static void add_display_option(FnvCpu& s, const char* label, const char* v0, const char* v1, uint32_t callback,
                               const char* v2 = nullptr, const char* v3 = nullptr)
{
    const uint32_t esp0 = s.esp, ecx0 = s.ecx, eax0 = s.eax;
    auto guest_str = [&](const char* t) -> uint32_t {
        uint32_t len = (uint32_t)strlen(t) + 1;
        uint32_t m = fnv_guest_call(s, 0x00401000u, &len, 1);   // operator new
        if (m) memcpy((char*)(uintptr_t)m, t, len);
        return m;
    };
    uint32_t a = 0x30;
    uint32_t opt = fnv_guest_call(s, 0x00401000u, &a, 1);
    a = 8;
    uint32_t slot = fnv_guest_call(s, 0x00401000u, &a, 1);
    uint32_t lab = guest_str(label), l0, l1;
    if (v0) { l0 = guest_str(v0); l1 = guest_str(v1); }
    else
    {
        s.ecx = 0x011d258cu; l0 = fnv_guest_call(s, 0x00403df0u, nullptr, 0);   // sOff / sOn game settings
        s.ecx = 0x011d4decu; l1 = fnv_guest_call(s, 0x00403df0u, nullptr, 0);
    }
    uint32_t l2 = v0 && v2 ? guest_str(v2) : 0, l3 = v0 && v3 ? guest_str(v3) : 0;
    uint32_t n = l3 ? 4 : l2 ? 3 : 2;
    if (opt && slot && lab && l0 && l1)
    {
        const uint32_t args[11] = {opt, lab, callback, 0x10, 0, n, 0, l0, l1, l2, l3};
        M32(slot) = fnv_guest_call(s, 0x007d6350u, args, 7 + n);
        s.ecx = 0x011dab50u;
        fnv_guest_call(s, 0x007cb2e0u, &slot, 1);
        char b[96];
        snprintf(b, sizeof b, "[settings] added Display > %s\n", label);
        fnv_host_log(b);
    }
    s.esp = esp0; s.ecx = ecx0; s.eax = eax0;
}

void f_007cc6e0_orig(FnvCpu& s);
void f_007cc6e0(FnvCpu& s)
{
    f_007cc6e0_orig(s);   // pops its own return address
    static uint32_t cb_is, cb_lt, cb_dd, cb_cap, cb_fc, cb_res;
    if (!cb_is) cb_is = fnv_host_register("ImageSpaceOption", imgspace::option_callback);
    if (!cb_lt) cb_lt = fnv_host_register("InteriorLightingOption", lightcap::option_callback);
    if (!cb_dd) cb_dd = fnv_host_register("DrawDistanceOption", drawdist::option_callback);
    if (!cb_cap) cb_cap = fnv_host_register("FpsCapOption", fpsopt::cap_callback);
    if (!cb_fc) cb_fc = fnv_host_register("FpsCounterOption", fpsopt::counter_callback);
    if (!cb_res) cb_res = fnv_host_register("ResolutionOption", resopt::callback);
    add_display_option(s, "Image Space", nullptr, nullptr, cb_is);
    add_display_option(s, "Interior Lighting", "Full", "Fast", cb_lt);
    add_display_option(s, "Draw Distance", "Full", "Far", cb_dd, "Medium", "Near");
    add_display_option(s, "FPS Cap", "20", "30", cb_cap, "60");
    add_display_option(s, "FPS Counter", nullptr, nullptr, cb_fc);
    add_display_option(s, "Resolution", "640x480", "480x360", cb_res, "400x300", "320x240");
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

void f_00b994f0_orig(FnvCpu& s);
void f_00b994f0(FnvCpu& s)
{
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
    f_00b994f0_orig(s);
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
    f_00bdf790_orig(s);
    if (n)
    {
        M32(prop + 0x60) = head0;
        for (uint32_t i = 0; i < n; ++i) M32(nodes[i]) = next[i];
    }
}

// ---- the game's own memory-reclaim GC, triggered by the port (0x00878110) ------------------------------------------
// MemoryManager_GetMainThreadMemoryProblemPassSignal (thiscall, ecx = the MemoryManager): the per-frame driver runs
// ProcessMemoryProblem passes 0..signal whenever the signal at +0x134 is >0 - pass 5 drops the oldest buffered cell and
// pass 6 frees unused pool pages. Nothing sets the signal in this port (allocations never fail, so the game's own
// low-memory path never fires) and the guest BMEM pool therefore only grows. The status thread raises
// g_fnv_mem_pressure when rss+swap is high (FNV_MEM_GC_MB); this hook then asks the game to run its own reclaim, at
// most about every 100 frames while the pressure lasts.
volatile bool g_fnv_mem_pressure = false;
void f_00878110_orig(FnvCpu& s);
void f_00878110(FnvCpu& s)
{
    if (g_fnv_mem_pressure)
    {
        static uint64_t last_gc = ~0ull;
        if (last_gc == ~0ull || g_present_count - last_gc > 100)
        {
            last_gc = g_present_count;
            M32(s.ecx + 0x134) = 6;
            static int nlog;
            if (nlog++ < 12)
            {
                char b[112];
                snprintf(b, sizeof b, "[mem] gc: rss+swap high, signal 6 (game reclaim: drop oldest cell, free unused pool pages)\n");
                fnv_host_log(b);
            }
        }
    }
    f_00878110_orig(s);
}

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
    if (staging) return f_00e8bff0_orig(s);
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
    fnv_guest_call(s, M32(0x00fdf05cu), &cs, 1);      // EnterCriticalSection (the release leaves it)
    M32(self + 0x48) = out;
    M32(self + 0x4c) = 0;
    hret(s, out, 4);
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
void f_00e6d780_orig(FnvCpu& s);
void f_00e6d780(FnvCpu& s)
{
    static const bool stats = getenv("FNV_HOOK_STATS") != nullptr;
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
