// PAL Direct3D 9 (pal_d3d9.h): the device, its resources and the command ring.
#include "pal_occlusion.h"
#include "pal_d3d9.h"
#include "pal_fs.h"
#include <strings.h>
#include <algorithm>
#include <array>
#include <set>
#include <string>

#include <math.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#include <atomic>
#include <chrono>
#include <map>
#include "pal_compat.h"
#include <unordered_map>
#include <unordered_set>
#include <mutex>
#include <thread>
#include <vector>
#ifdef FNV_MESHOPT
#include "meshoptimizer.h"   // FNV_DECIMATE
#include <cmath>
#include <condition_variable>
#include <deque>
#endif

#ifdef __EMSCRIPTEN__
#include <emscripten/threading.h>
#endif

#include "../../out/recomp/d3d9_caps.inc"

uint32_t g_device_obj;          // the game's device (one per game)
// frame pacing (web/recomp/debug.js perf(), the Linux fps overlay): frames, microseconds between Presents, microseconds
// of that spent waiting for the renderer (at Present, and on a full command ring). Frame time minus wait is the game thread's own work per frame.
volatile uint64_t g_present_stats[3];
volatile uint32_t g_present_count;
uint64_t g_pal_vb_creates;           // CreateVertexBuffer calls (FNV_HOOK_STATS diagnosis)
volatile uint32_t g_draw_stats[2];  // draw calls and primitives (DrawPrimitive/DrawIndexedPrimitive), for host logs  // every Present, renderer or not (host_linux.cpp's benchmark reads it)
volatile uint32_t g_frame_draws = 0;   // submitted draws in the last finished frame (gfx backends): loading detection
void waitstats_frame(uint64_t frames, uint64_t frame_us, uint64_t render_wait_us);   // pal_kernel.cpp
// set by an engine hook around a pass whose draws should not reach the GPU (Skyrim: the shadow passes, tes5_hooks.cpp);
// the draws return D3D_OK, clears and state changes still go through
volatile bool g_pal_skip_draws = false;
bool g_pal_skip_rt = false;   // draws into render target 0 dropped: the R32F depth copy (below) or FNV_SKIP_RT_FMT (test)
uint32_t g_pal_dropped_rt = 0;   // draws dropped by g_pal_skip_rt (diagnostics; FNV_SKIP_RT_FMT=<D3DFORMAT>: draws into such a target 0 dropped, test)

// ---- Skyrim's R32F depth pass replaced by a depth copy (FNV_DEPTH_COPY, default on for Skyrim) -------------------------
// After its opaque pass Skyrim draws the whole scene again into a full-size R32F target (~1,650 draws), whose pixel
// shader writes clip z / clip w: the D3D depth the main view's depth buffer already holds. Soft particles and water
// read it. Here the draws into it are dropped and, when the game leaves the target, the renderer copies the main depth
// into it (OP_DEPTH_COPY). The main depth: the depth surface with the most draws this frame (a 1-draw pass binds
// another just before), of the target's size.
static uint32_t g_ds_run = 0, g_ds_best = 0, g_ds_best_n = 0;   // draws since the depth surface changed; the busiest this frame
static uint32_t g_dc_dst = 0, g_dc_src = 0;                      // an R32F depth target is bound: copy into it on leaving
static bool g_dc_done = false;                                   // copied this frame: later binds draw as usual (the game
                                                                 // clears the main depth for first-person, then adds ~14 draws)
static bool depth_copy_on()
{
#ifdef FNV_GAME_TES5
    static const bool on = !(getenv("FNV_DEPTH_COPY") && !atoi(getenv("FNV_DEPTH_COPY")));
#else
    static const bool on = getenv("FNV_DEPTH_COPY") && atoi(getenv("FNV_DEPTH_COPY"));
#endif
    return on;
}
static void ds_changed(uint32_t old_ds)
{
    if (g_ds_run > g_ds_best_n) { g_ds_best_n = g_ds_run; g_ds_best = old_ds; }
    g_ds_run = 0;
}
void fnv_host_dump_guest_stack(FnvCpu& s, int max);   // host_linux.cpp (FNV_RT_BT)
int fnv_fps_cap();                          // fnv_hooks.cpp: Settings > Display > FPS Cap (0 = none)
extern bool fnv_loading_screen() __attribute__((weak));   // per-game hooks: LoadingMenu singleton present
extern "C" uint64_t* fnv_present_stats() { return (uint64_t*)g_present_stats; }

extern volatile uint32_t g_draw_stats[2];
void animpar_flush();   // fnv_hooks.cpp: FNV_ANIM_PAR deferred animation updates
namespace portini { const char* get(const char* key); }   // fnv_hooks.cpp
namespace {
#define A(i) harg(s, (i))
#define RET(v, n) return hret(s, (uint32_t)(v), (n))
const uint32_t D3DERR_NOTAVAILABLE = 0x8876086Au, D3DERR_INVALIDCALL = 0x8876086Cu;

// ---- command ring --------------------------------------------------------------------------------------------------
D3dRing g_ring;
// Every D3D call emits under this lock (tens of thousands a frame). Rarely contended (loader threads create
// resources), so a spinlock with a yield backoff instead of std::mutex: the pthread calls through the PLT were ~7% of
// the game thread in a light-heavy interior.
struct RingLock
{
    std::atomic_flag f = ATOMIC_FLAG_INIT;
    void lock()
    {
        for (int n = 0; f.test_and_set(std::memory_order_acquire); ++n)
            if (n > 32) std::this_thread::yield();
    }
    void unlock() { f.clear(std::memory_order_release); }
};
RingLock g_ring_mx;

uint64_t g_ring_wait_us;            // game thread time blocked on a full ring since the last Present (emit holds g_ring_mx)

void ring_wait_space(uint32_t need)
{
    std::chrono::steady_clock::time_point t0{};
    for (;;)
    {
        uint32_t w = g_ring.write, r = __atomic_load_n(&g_ring.read, __ATOMIC_ACQUIRE);
        uint32_t used = w >= r ? w - r : g_ring.size - (r - w);
        if (g_ring.size - used > need + 64) break;
        if (t0 == std::chrono::steady_clock::time_point{}) t0 = std::chrono::steady_clock::now();
        std::this_thread::sleep_for(std::chrono::microseconds(500));
    }
    if (t0 != std::chrono::steady_clock::time_point{})
        g_ring_wait_us += (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
}

void emit(uint32_t op, std::initializer_list<uint32_t> words, const void* data = nullptr, uint32_t len = 0)
{
    if (!g_ring.enabled) return;
    uint32_t payload = (uint32_t)words.size() * 4 + ((len + 3) & ~3u);
    uint32_t total = 8 + payload;
    std::lock_guard<RingLock> lk(g_ring_mx);
    if (total + 64 > g_ring.size) return;                  // too big for the ring: dropped (logged by the renderer as a gap)
    ring_wait_space(total + 8);
    uint32_t w = g_ring.write;
    if (w + total + 8 > g_ring.size)
    {                                                      // not enough room before the end: wrap
        ring_wait_space(total + 8 + (g_ring.size - w));
        M32(g_ring.data + w) = OP_WRAP;
        M32(g_ring.data + w + 4) = 0;
        w = 0;
        // the reader must have left the start: it is behind the old write position, which is >= total here
        while (__atomic_load_n(&g_ring.read, __ATOMIC_ACQUIRE) <= total + 8 &&
               __atomic_load_n(&g_ring.read, __ATOMIC_ACQUIRE) != g_ring.write)
            std::this_thread::sleep_for(std::chrono::microseconds(500));
    }
    uint32_t p = g_ring.data + w;
    M32(p) = op;
    M32(p + 4) = payload;
    uint32_t q = p + 8;
    for (uint32_t v : words) { M32(q) = v; q += 4; }
    if (len) memcpy((void*)(uintptr_t)q, data, len);
    __atomic_store_n(&g_ring.write, w + total, __ATOMIC_RELEASE);
}

uint32_t fbits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

// ---- formats ---------------------------------------------------------------------------------------------------------
uint32_t fourcc(const char* c) { return (uint32_t)c[0] | ((uint32_t)c[1] << 8) | ((uint32_t)c[2] << 16) | ((uint32_t)c[3] << 24); }
bool is_block(uint32_t f, uint32_t* block_bytes)
{
    if (f == fourcc("DXT1") || f == fourcc("ATI1")) { *block_bytes = 8; return true; }
    if (f == fourcc("DXT2") || f == fourcc("DXT3") || f == fourcc("DXT4") || f == fourcc("DXT5") || f == fourcc("ATI2"))
    { *block_bytes = 16; return true; }
    return false;
}
uint32_t bytes_per_pixel(uint32_t f)
{
    switch (f)
    {
    case 28: case 50: case 41: case 52: case 27: return 1;
    case 23: case 24: case 25: case 26: case 51: case 111: case 80: case 70: case 60: case 81: case 29: case 30: return 2;
    case 20: return 3;
    case 36: case 113: case 115: case 64: return 8;
    case 116: return 16;
    default: return 4;
    }
}
} // namespace

uint32_t pal_d3d_format_bytes(uint32_t fmt, uint32_t w, uint32_t h, uint32_t* row_pitch, uint32_t* rows)
{
    uint32_t bb;
    if (is_block(fmt, &bb))
    {
        uint32_t bw = (w + 3) / 4, bh = (h + 3) / 4;
        if (row_pitch) *row_pitch = bw * bb;
        if (rows) *rows = bh;
        return bw * bb * bh;
    }
    uint32_t bpp = bytes_per_pixel(fmt);
    if (row_pitch) *row_pitch = w * bpp;
    if (rows) *rows = h;
    return w * bpp * h;
}

void packmt_present();
void texpool_present();   // fnv_hooks.cpp: Texture Size -> streaming budget, engine mip skip off
thread_local int g_pal_pack_diag;     // FNV_PACK_DIAG: set by the packing hook around a logged UpdatePackingPacket
// FNV_D3D_DEDUP=0: send every Set* call (default: skip the ones that repeat what the renderer already has; the game
// re-sets the same stream/index buffer/texture/sampler/constants per draw: ~2-3% of the game thread)
const bool g_d3d_dedup = !getenv("FNV_D3D_DEDUP") || atoi(getenv("FNV_D3D_DEDUP"));
namespace {
// ---- resources --------------------------------------------------------------------------------------------------------
std::atomic<uint32_t> g_next_id{16};
struct Device;

struct Level { uint32_t mem = 0, bytes = 0, pitch = 0, rows = 0; bool locked = false; uint32_t lx = 0, ly = 0, lw = 0, lh = 0; };
struct Tex                                  // textures, and standalone surfaces (render targets, depth, offscreen)
{
    uint32_t id, kind, fmt, w, h, depth, levels, usage, pool;
    uint32_t obj = 0;                       // guest object (texture or, standalone, the surface)
    std::vector<Level> lv;                  // faces * levels
    std::vector<uint32_t> surf;             // guest surface objects per face*level (lazily)
    Device* dev;
    uint32_t faces() const { return kind == 1 ? 6 : 1; }
    uint32_t lw(uint32_t l) const { return w >> l ? w >> l : 1; }
    uint32_t lh(uint32_t l) const { return h >> l ? h >> l : 1; }
    uint32_t ld(uint32_t l) const { return depth >> l ? depth >> l : 1; }
};
struct Surf { Tex* tex; uint32_t face, level; };
struct Buf { uint32_t id, size, kind, usage, pool, fvf, fmt, mem; bool locked = false; uint32_t lo = 0, lsize = 0; uint32_t obj; Device* dev; bool keep = false;
             uint32_t lflags = 0; uint32_t ver = 0; };   // ver: Unlocks so far (FNV_DECIMATE keys its copies by it)   // the last Lock's flags (D3DLOCK_DISCARD 0x2000 / NOOVERWRITE 0x1000: OP_UPLOAD_BUFFER id bits)
void dec_forget(uint32_t buf_id);   // FNV_DECIMATE: a released buffer's simplified copies go too
#ifdef FNV_GAME_TES5
static std::unordered_map<std::string, uint8_t> g_lc_ns;   // Skyrim: SHA-1 -> point lights | shadowed lights << 4 of a capped variant
static uint32_t g_lc_cap = 2;
static std::unordered_map<std::string, uint32_t> g_lc_var;   // SHA-1 -> lighting variant | file index << 20 (FNV_PS_VARLOG)
static std::vector<std::string> g_lc_files;
// Specular Off (Display menu, tes5_hooks.cpp; g_pal_spec_off): SHA-1 of a lighting pixel shader with technique bit
// 0x400 (specular) -> its variant without the bit, and without the bit at the light cap (empty when the file set has none)
struct LcNoSpec { std::vector<uint32_t> ns, nscap; };
static std::unordered_map<std::string, LcNoSpec> g_lc_nospec;
#endif
struct Shader { uint32_t id, stage, tokens, bytes; uint32_t obj; Device* dev; const std::string* name = nullptr;
                uint32_t alt = 0;      // alt: Skyrim's capped-light twin (Interior Lighting Fast), 0 none
                // Skyrim's no-specular twins (Specular Off): created on first bind (ns_tok / nscap_tok: their tokens in
                // g_lc_nospec), 0 until then
                uint32_t ns = 0, nscap = 0;
                const std::vector<uint32_t>* ns_tok = nullptr; const std::vector<uint32_t>* nscap_tok = nullptr;
                uint8_t lc_n = 0, lc_s = 0;
                uint32_t twin_flags = 0;   // FNV_PS_TRIV: 0x200 for the twins too (diagnosis)
                uint32_t lvar = ~0u;
                int fog_reg = -1; };   // Fallout 3: the vertex shader's FogParam register (CTAB), -1 none   // Skyrim lighting variant | file << 20 (FNV_PS_VARLOG)   // its game variant's point lights / shadowed lights (FNV_LC_SELECT)
// Shader quality Low (FNV_PS_FLAT=1 / port.ini shaders=low; default off): the lit-object pixel shaders below sample s1
// only as a tangent-space normal map (rgb * 2 - 1, normalised, dotted with the light vectors; alpha never read: checked
// over all SLS2*.pso of shaderpackage017 with the translator). With OP_CREATE_SHADER stage bit 0x400 the renderer
// replaces that fetch by the flat normal, so lighting follows the interpolated light vectors: one texture fetch and a
// normalize less per pixel, no bump detail. SLS2001/SLS2031/SLS2000 carry most of the pixel cost outdoors (psfam.sh).
bool ps_flat(const std::string* name)
{
    static const int on = [] {
        if (const char* e = getenv("FNV_PS_FLAT")) return atoi(e);
        const char* v = portini::get("shaders");
        return v && !strcmp(v, "low") ? 1 : 0;
    }();
    if (!on || !name) return false;
    static const std::set<std::string> list = {"SLS2000.pso", "SLS2001.pso", "SLS2002.pso", "SLS2004.pso", "SLS2005.pso",
        "SLS2007.pso", "SLS2008.pso", "SLS2029.pso", "SLS2030.pso", "SLS2031.pso", "SLS2032.pso", "SLS2033.pso",
        "SLS2062.pso", "SLS2065.pso"};
    return list.count(*name) != 0;
}
// FNV_PS_STATS=1: draws per pixel shader name, logged every 300 frames (game thread; diagnosis only)
const int g_ps_stats = getenv("FNV_PS_STATS") ? atoi(getenv("FNV_PS_STATS")) : 0;
std::map<std::string, uint64_t> g_ps_draws;
void ps_stat(Device* d);
void batch_frame();   // FNV_BATCH_STATS
void dec_frame();     // FNV_DECIMATE
struct Decl { uint32_t id, count, mem; uint32_t obj; Device* dev; bool skinned = false; };   // skinned: BLENDWEIGHT/BLENDINDICES (FNV_BATCH_STATS)
struct Query { uint32_t type; uint32_t obj; Device* dev; uint32_t id = 0, last_seq = 0; bool pending = false; };
struct Block { uint32_t obj; Device* dev; };

struct Device
{
    uint32_t obj = 0, d3d = 0, hwnd = 0, behavior = 0;
    uint32_t bb_w = 1280, bb_h = 720, bb_fmt = 22;
    uint32_t pp[14];
    Tex* backbuffer = nullptr; uint32_t bb_surf = 0;
    Tex* autodepth = nullptr; uint32_t ad_surf = 0;
    uint32_t swapchain = 0;
    uint32_t rs[256] = {};
    uint32_t ss[20][14] = {};
    uint32_t tss[8][33] = {};
    uint32_t tex[20] = {};                  // guest texture objects by stage (0-15, D3DVERTEXTEXTURESAMPLER0.. -> 16-19)
    uint32_t rt[4] = {}, ds = 0;            // guest surface objects
    uint32_t vs = 0, ps = 0, decl = 0, fvf = 0, ib = 0;
    uint32_t stream[16] = {}, stream_off[16] = {}, stream_stride[16] = {}, stream_freq[16] = {};
    float vsf[256 * 4] = {}, psf[224 * 4] = {};
    // what was last sent to the renderer (FNV_D3D_DEDUP): a Set* call that changes nothing emits nothing. Ids, not
    // guest pointers (a released buffer's address comes back for a new one); ~0 = never sent
    uint32_t sent_stream[16][3], sent_ib = ~0u, sent_tex[20], sent_ss[20][14];
    uint8_t vsf_sent[256] = {}, psf_sent[224] = {};
    Device() { memset(sent_stream, 0xff, sizeof sent_stream); memset(sent_tex, 0xff, sizeof sent_tex); memset(sent_ss, 0xff, sizeof sent_ss); }
    int32_t vsi[16 * 4] = {}, psi[16 * 4] = {};
    uint32_t vsb[16] = {}, psb[16] = {};
    uint32_t viewport[6] = {};
    uint32_t scissor[4] = {};
    uint8_t material[68] = {};
    std::map<uint32_t, std::vector<uint8_t>> transforms, lights;
    std::map<uint32_t, uint32_t> light_enable;
    float clip[6][4] = {};
    uint32_t frame = 0;
    bool recording = false;
};

Device* dev_of(uint32_t obj) { return (Device*)com_host(obj); }
uint32_t tex_id_of_surface(uint32_t sobj, uint32_t* face, uint32_t* level)
{
    if (!sobj) { *face = *level = 0; return 0; }
    Surf* sf = (Surf*)com_host(sobj);
    *face = sf->face;
    *level = sf->level;
    return sf->tex->id;
}

ComClass* surface_class();
ComClass* texture_class(uint32_t kind);
uint32_t surface_object(Tex* t, uint32_t face, uint32_t level)
{
    uint32_t i = face * t->levels + level;
    if (!t->surf[i]) t->surf[i] = com_new(surface_class(), new Surf{t, face, level});
    return t->surf[i];
}

Tex* new_tex(Device* d, uint32_t kind, uint32_t w, uint32_t h, uint32_t depth, uint32_t levels, uint32_t usage, uint32_t fmt,
             uint32_t pool)
{
    if (!levels)
    {
        levels = 1;
        for (uint32_t m = w > h ? w : h; m > 1; m >>= 1) ++levels;
    }
    Tex* t = new Tex{g_next_id.fetch_add(1), kind, fmt, w ? w : 1, h ? h : 1, depth ? depth : 1, levels, usage, pool};
    t->dev = d;
    t->lv.resize(t->faces() * levels);
    t->surf.resize(t->faces() * levels);
    emit(OP_CREATE_TEXTURE, {t->id, kind, fmt, t->w, t->h, t->depth, levels, usage});
    return t;
}

uint32_t level_mem(Tex* t, uint32_t face, uint32_t level)
{
    Level& L = t->lv[face * t->levels + level];
    if (!L.mem)
    {
        uint32_t pitch, rows;
        uint32_t bytes = pal_d3d_format_bytes(t->fmt, t->lw(level), t->lh(level), &pitch, &rows) * t->ld(level);
        L.mem = low_u32(low_calloc(1, bytes ? bytes : 4));
        pal_mem_add(PAL_MEM_TEX, bytes);
        L.bytes = bytes; L.pitch = pitch; L.rows = rows;
    }
    return L.mem;
}

void upload_level(Tex* t, uint32_t face, uint32_t level, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    Level& L = t->lv[face * t->levels + level];
    if (!L.mem) return;
    uint32_t bb;
    bool block = is_block(t->fmt, &bb);
    if (block) { x &= ~3u; y &= ~3u; w = (w + 3) & ~3u; h = (h + 3) & ~3u; }
    uint32_t lw = t->lw(level), lh = t->lh(level);
    if (x >= lw || y >= lh) return;
    if (x + w > lw) w = lw - x;
    if (y + h > lh) h = lh - y;
    uint32_t row_bytes, rows;
    pal_d3d_format_bytes(t->fmt, w, h, &row_bytes, &rows);
    uint32_t first_row = block ? y / 4 : y, col = block ? (x / 4) * bb : x * bytes_per_pixel(t->fmt);
    uint32_t slices = t->ld(level);
    std::vector<uint8_t> data((size_t)row_bytes * rows * slices);
    for (uint32_t z = 0; z < slices; ++z)
        for (uint32_t r = 0; r < rows; ++r)
            memcpy(&data[((size_t)z * rows + r) * row_bytes],
                   (const void*)(uintptr_t)(L.mem + z * L.pitch * L.rows + (first_row + r) * L.pitch + col), row_bytes);
    emit(OP_UPLOAD_TEXTURE, {t->id, face, level, x, y, w, h, row_bytes, rows * slices}, data.data(), (uint32_t)data.size());
}

void destroy_tex(Tex* t)
{
    emit(OP_DESTROY, {t->id});
    for (Level& L : t->lv)
        if (L.mem) { low_free((void*)(uintptr_t)L.mem); pal_mem_add(PAL_MEM_TEX, -(int64_t)L.bytes); }
    t->lv.clear();
}

// ---- IUnknown-style release with destruction --------------------------------------------------------------------------
uint32_t release(uint32_t obj) { return M32(obj + 8) ? --M32(obj + 8) : 0; }

// ---- surfaces -----------------------------------------------------------------------------------------------------------
Surf* surf(FnvCpu& s) { return (Surf*)com_host(A(0)); }
void sf_Release(FnvCpu& s)
{
    Surf* sf = surf(s);
    uint32_t r = release(A(0));
    if (!r && sf->tex->kind >= 3) destroy_tex(sf->tex);     // standalone surfaces own their resource
    RET(r, 1);
}
void sf_GetDesc(FnvCpu& s)
{
    Surf* sf = surf(s);
    Tex* t = sf->tex;
    uint32_t d = A(1);
    M32(d) = t->fmt; M32(d + 4) = 1; M32(d + 8) = t->usage; M32(d + 12) = t->pool; M32(d + 16) = 0; M32(d + 20) = 0;
    M32(d + 24) = t->lw(sf->level); M32(d + 28) = t->lh(sf->level);
    RET(0, 2);
}
void lock_rect(Tex* t, uint32_t face, uint32_t level, uint32_t out, uint32_t rect, uint32_t flags)
{
    uint32_t mem = level_mem(t, face, level);
    Level& L = t->lv[face * t->levels + level];
    uint32_t x = 0, y = 0, w = t->lw(level), h = t->lh(level);
    if (rect) { x = M32(rect); y = M32(rect + 4); w = M32(rect + 8) - x; h = M32(rect + 12) - y; }
    L.locked = !(flags & 0x10); L.lx = x; L.ly = y; L.lw = w; L.lh = h;      // D3DLOCK_READONLY: no upload
    uint32_t bb;
    uint32_t off = is_block(t->fmt, &bb) ? (y / 4) * L.pitch + (x / 4) * bb : y * L.pitch + x * bytes_per_pixel(t->fmt);
    M32(out) = L.pitch;
    M32(out + 4) = mem + off;
}
void unlock_rect(Tex* t, uint32_t face, uint32_t level)
{
    Level& L = t->lv[face * t->levels + level];
    if (L.locked && t->kind != 4) upload_level(t, face, level, L.lx, L.ly, L.lw, L.lh);
    L.locked = false;
}
void tex_log(const char* what, const Tex* a, const Tex* b, uint32_t extra, uint32_t caller);
bool tex_log_on();
void sf_LockRect(FnvCpu& s)
{
    Surf* sf = surf(s);
    if (tex_log_on()) tex_log("SurfLockRect", sf->tex, nullptr, A(3), M32(s.esp));
    lock_rect(sf->tex, sf->face, sf->level, A(1), A(2), A(3));
    RET(0, 4);
}
void sf_UnlockRect(FnvCpu& s)
{
    Surf* sf = surf(s);
    if (tex_log_on())
    {
        Level& L = sf->tex->lv[sf->face * sf->tex->levels + sf->level];
        const uint8_t* p = (const uint8_t*)(uintptr_t)L.mem;
        tex_log("SurfUnlockRect", sf->tex, nullptr, p ? p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24 : 0, M32(s.esp));
    }
    unlock_rect(sf->tex, sf->face, sf->level);
    RET(0, 1);
}
void sf_GetContainer(FnvCpu& s)
{
    Surf* sf = surf(s);
    if (sf->tex->kind < 3) { M32(A(2)) = sf->tex->obj; ++M32(sf->tex->obj + 8); RET(0, 3); }
    M32(A(2)) = 0;
    RET(0x80004002u, 3);
}
void any_GetDevice(FnvCpu& s);
void sf_GetDC(FnvCpu& s) { RET(D3DERR_INVALIDCALL, 2); }
void sf_ReleaseDC(FnvCpu& s) { RET(D3DERR_INVALIDCALL, 2); }
void res_GetType_surface(FnvCpu& s) { RET(1, 1); }
void res_ok1(FnvCpu& s) { RET(0, 1); }
void res_zero1(FnvCpu& s) { RET(0, 1); }
void res_ok2(FnvCpu& s) { RET(0, 2); }
void res_ok3(FnvCpu& s) { RET(0, 3); }
void res_ok5(FnvCpu& s) { RET(0, 5); }

ComClass* surface_class()
{
    static ComClass* c = com_class("IDirect3DSurface9", {
        {"Release", sf_Release}, {"GetDevice", any_GetDevice}, {"SetPrivateData", res_ok5}, {"GetPrivateData", [](FnvCpu& s) { hret(s, 0x88760866u, 4); }},
        {"FreePrivateData", res_ok2}, {"SetPriority", res_zero1}, {"GetPriority", res_zero1}, {"PreLoad", res_ok1},
        {"GetType", res_GetType_surface}, {"GetContainer", sf_GetContainer}, {"GetDesc", sf_GetDesc},
        {"LockRect", sf_LockRect}, {"UnlockRect", sf_UnlockRect}, {"GetDC", sf_GetDC}, {"ReleaseDC", sf_ReleaseDC}});
    return c;
}

// ---- textures (2D, cube, volume) --------------------------------------------------------------------------------------------
Tex* tex(FnvCpu& s) { return (Tex*)com_host(A(0)); }
void tx_Release(FnvCpu& s)
{
    uint32_t r = release(A(0));
    if (!r) destroy_tex(tex(s));
    RET(r, 1);
}
void tx_GetLevelCount(FnvCpu& s) { RET(tex(s)->levels, 1); }
void tx_GetType(FnvCpu& s) { Tex* t = tex(s); RET(t->kind == 1 ? 5 : t->kind == 2 ? 4 : 3, 1); }
void tx_GetLevelDesc(FnvCpu& s)
{
    Tex* t = tex(s);
    uint32_t l = A(1), d = A(2);
    if (l >= t->levels) RET(D3DERR_INVALIDCALL, 3);
    M32(d) = t->fmt; M32(d + 4) = t->kind == 2 ? 2 : 1; M32(d + 8) = t->usage; M32(d + 12) = t->pool;
    if (t->kind == 2) { M32(d + 16) = t->lw(l); M32(d + 20) = t->lh(l); M32(d + 24) = t->ld(l); }
    else { M32(d + 16) = 0; M32(d + 20) = 0; M32(d + 24) = t->lw(l); M32(d + 28) = t->lh(l); }
    RET(0, 3);
}
void tx_GetSurfaceLevel(FnvCpu& s)
{
    Tex* t = tex(s);
    if (A(1) >= t->levels) RET(D3DERR_INVALIDCALL, 3);
    uint32_t o = surface_object(t, 0, A(1));
    ++M32(o + 8);
    M32(A(2)) = o;
    RET(0, 3);
}
void tx_GetCubeMapSurface(FnvCpu& s)
{
    Tex* t = tex(s);
    if (A(2) >= t->levels || A(1) > 5) RET(D3DERR_INVALIDCALL, 4);
    uint32_t o = surface_object(t, A(1), A(2));
    ++M32(o + 8);
    M32(A(3)) = o;
    RET(0, 4);
}
// FNV_TEX_LOG=1: texture creation, locks and copies involving 512x512 textures (FaceGen diagnosis), with callers
bool tex_log_on() { static const bool on = getenv("FNV_TEX_LOG") != nullptr; return on; }
void tex_log(const char* what, const Tex* a, const Tex* b, uint32_t extra, uint32_t caller)
{
    static std::atomic<int> n;
    // FNV_TEX_LOG=<width>: textures of that width (an empty or 0 value: 512)
    static const uint32_t lw = getenv("FNV_TEX_LOG") && atoi(getenv("FNV_TEX_LOG")) > 0 ? (uint32_t)atoi(getenv("FNV_TEX_LOG")) : 512;
    if (!tex_log_on() || !((a && a->w == lw) || (b && b->w == lw)) || n++ > 150) return;
    char m[200];
    snprintf(m, sizeof m, "[tex] %s %u(%ux%u fmt %u lv %u use %#x pool %u kind %u)%s%u(%ux%u fmt %u kind %u) x %#x from %08x\n", what,
             a ? a->id : 0, a ? a->w : 0, a ? a->h : 0, a ? a->fmt : 0, a ? a->levels : 0, a ? a->usage : 0, a ? a->pool : 0,
             a ? a->kind : 0, b ? " -> " : " ", b ? b->id : 0, b ? b->w : 0, b ? b->h : 0, b ? b->fmt : 0, b ? b->kind : 0, extra, caller);
    fnv_host_log(m);
}
void tx_LockRect(FnvCpu& s) { Tex* t = tex(s); tex_log("LockRect", t, nullptr, A(1), M32(s.esp)); if (A(1) >= t->levels) RET(D3DERR_INVALIDCALL, 5); lock_rect(t, 0, A(1), A(2), A(3), A(4)); RET(0, 5); }
void tx_UnlockRect(FnvCpu& s)
{
    Tex* t = tex(s);
    if (tex_log_on() && A(1) < t->levels && t->lv[A(1)].mem)
    {
        const uint8_t* p = (const uint8_t*)(uintptr_t)t->lv[A(1)].mem;
        tex_log("UnlockRect", t, nullptr, p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24, M32(s.esp));
    }
    if (A(1) < t->levels) unlock_rect(t, 0, A(1));
    RET(0, 2);
}
void cu_LockRect(FnvCpu& s) { Tex* t = tex(s); if (A(2) >= t->levels) RET(D3DERR_INVALIDCALL, 6); lock_rect(t, A(1), A(2), A(3), A(4), A(5)); RET(0, 6); }
void cu_UnlockRect(FnvCpu& s) { Tex* t = tex(s); if (A(2) < t->levels) unlock_rect(t, A(1), A(2)); RET(0, 3); }
void vt_LockBox(FnvCpu& s)
{
    Tex* t = tex(s);
    uint32_t l = A(1);
    if (l >= t->levels) RET(D3DERR_INVALIDCALL, 5);
    uint32_t mem = level_mem(t, 0, l);
    Level& L = t->lv[l];
    L.locked = !(A(4) & 0x10); L.lx = 0; L.ly = 0; L.lw = t->lw(l); L.lh = t->lh(l);
    M32(A(2)) = L.pitch; M32(A(2) + 4) = L.pitch * L.rows; M32(A(2) + 8) = mem;
    RET(0, 5);
}
void vt_UnlockBox(FnvCpu& s) { Tex* t = tex(s); if (A(1) < t->levels) unlock_rect(t, 0, A(1)); RET(0, 2); }
void tx_SetLOD(FnvCpu& s) { RET(0, 2); }
void tx_GenerateMipSubLevels(FnvCpu& s) { RET(0, 1); }
void tx_AddDirtyRect(FnvCpu& s) { RET(0, 2); }
void tx_AddDirtyRect3(FnvCpu& s) { RET(0, 3); }
void tx_SetAutoGen(FnvCpu& s) { RET(0, 2); }
void tx_GetAutoGen(FnvCpu& s) { RET(2, 1); }

ComClass* texture_class(uint32_t kind)
{
    static ComClass* c2 = com_class("IDirect3DTexture9", {
        {"Release", tx_Release}, {"GetDevice", any_GetDevice}, {"SetPrivateData", res_ok5}, {"FreePrivateData", res_ok2},
        {"SetPriority", res_zero1}, {"GetPriority", res_zero1}, {"PreLoad", res_ok1}, {"GetType", tx_GetType},
        {"SetLOD", tx_SetLOD}, {"GetLOD", res_zero1}, {"GetLevelCount", tx_GetLevelCount},
        {"SetAutoGenFilterType", tx_SetAutoGen}, {"GetAutoGenFilterType", tx_GetAutoGen},
        {"GenerateMipSubLevels", tx_GenerateMipSubLevels}, {"GetLevelDesc", tx_GetLevelDesc},
        {"GetSurfaceLevel", tx_GetSurfaceLevel}, {"LockRect", tx_LockRect}, {"UnlockRect", tx_UnlockRect},
        {"AddDirtyRect", tx_AddDirtyRect}});
    static ComClass* cc = com_class("IDirect3DCubeTexture9", {
        {"Release", tx_Release}, {"GetDevice", any_GetDevice}, {"SetPrivateData", res_ok5}, {"FreePrivateData", res_ok2},
        {"SetPriority", res_zero1}, {"GetPriority", res_zero1}, {"PreLoad", res_ok1}, {"GetType", tx_GetType},
        {"SetLOD", tx_SetLOD}, {"GetLOD", res_zero1}, {"GetLevelCount", tx_GetLevelCount},
        {"SetAutoGenFilterType", tx_SetAutoGen}, {"GetAutoGenFilterType", tx_GetAutoGen},
        {"GenerateMipSubLevels", tx_GenerateMipSubLevels}, {"GetLevelDesc", tx_GetLevelDesc},
        {"GetCubeMapSurface", tx_GetCubeMapSurface}, {"LockRect", cu_LockRect}, {"UnlockRect", cu_UnlockRect},
        {"AddDirtyRect", tx_AddDirtyRect3}});
    static ComClass* cv = com_class("IDirect3DVolumeTexture9", {
        {"Release", tx_Release}, {"GetDevice", any_GetDevice}, {"SetPrivateData", res_ok5}, {"FreePrivateData", res_ok2},
        {"SetPriority", res_zero1}, {"GetPriority", res_zero1}, {"PreLoad", res_ok1}, {"GetType", tx_GetType},
        {"SetLOD", tx_SetLOD}, {"GetLOD", res_zero1}, {"GetLevelCount", tx_GetLevelCount},
        {"SetAutoGenFilterType", tx_SetAutoGen}, {"GetAutoGenFilterType", tx_GetAutoGen},
        {"GenerateMipSubLevels", tx_GenerateMipSubLevels}, {"GetLevelDesc", tx_GetLevelDesc},
        {"LockBox", vt_LockBox}, {"UnlockBox", vt_UnlockBox}, {"AddDirtyBox", tx_AddDirtyRect}});
    return kind == 1 ? cc : kind == 2 ? cv : c2;
}

// ---- buffers --------------------------------------------------------------------------------------------------------------
Buf* bufo(FnvCpu& s) { return (Buf*)com_host(A(0)); }
// A buffer the game made D3DUSAGE_WRITEONLY (0x8) and not DYNAMIC (0x200) keeps no CPU copy once uploaded: every
// write reaches the renderer in the upload (static meshes: ~77 MB at the user's Goodsprings save that also lived on the
// GPU). WRITEONLY does not mean the old contents may be lost: a lock without DISCARD may rewrite part of the vertices
// (FaceGen rewrites a head's positions in place and keeps its texture coordinates: zeroed copies gave flat faces).
// Such a lock of a dropped buffer reads the contents back from the renderer once (OP_READ_BUFFER) and the buffer
// keeps its copy from then on. FNV_BUF_SHADOW=1 keeps every copy; so does a renderer without read-back.
#ifdef FNV_GAME_TES5
// FNV_LC_SELECT needs a mesh's model-space bounds after its vertex data is dropped: at the Unlock that drops it, the
// box of a float3 position at offset 0 for every vertex size 12..128 (step 4), whole buffer; the draw picks its stride's.
struct LcBox { float lo[3], hi[3]; };
static std::unordered_map<uint32_t, std::vector<LcBox>> g_lc_bufbox;   // buffer id -> [ (stride - 12) / 4 ]
static std::mutex g_lc_bufbox_mu;
static void lc_bufbox(const Buf* b)
{
    static const bool on = !(getenv("FNV_LC_SELECT") && !atoi(getenv("FNV_LC_SELECT")));
    if (!on || b->kind || !b->mem || b->size < 12) return;
    std::vector<LcBox> v(30);
    const uint8_t* m = (const uint8_t*)(uintptr_t)b->mem;
    for (uint32_t k = 0; k < 30; ++k)
    {
        const uint32_t st = 12 + 4 * k;
        LcBox x{{1e30f, 1e30f, 1e30f}, {-1e30f, -1e30f, -1e30f}};
        for (uint32_t o = 0; o + 12 <= b->size; o += st)
        {
            float f[3]; memcpy(f, m + o, 12);
            for (int c = 0; c < 3; ++c) { x.lo[c] = f[c] < x.lo[c] ? f[c] : x.lo[c]; x.hi[c] = f[c] > x.hi[c] ? f[c] : x.hi[c]; }
        }
        v[k] = x;
    }
    std::lock_guard<std::mutex> lk(g_lc_bufbox_mu);
    g_lc_bufbox[b->id] = std::move(v);
}
#endif
bool buf_drops(const Buf* b)
{
    static const bool keep = getenv("FNV_BUF_SHADOW") && atoi(getenv("FNV_BUF_SHADOW"));
    return !keep && g_pal_buf_readback && !b->keep && b->mem && (b->usage & 0x8) && !(b->usage & 0x200);
}
std::atomic<uint32_t> g_rb_seq{0};   // OP_READ_BUFFER sequence numbers (g_pal_readback_done follows them in order)
void buf_read_back(Buf* b)
{
    uint32_t n = ++g_rb_seq;
    emit(OP_READ_BUFFER, {b->id, 0, b->size, b->mem, n});
    auto t0 = std::chrono::steady_clock::now();
    while ((int32_t)(g_pal_readback_done.load(std::memory_order_acquire) - n) < 0)
    {
        std::this_thread::sleep_for(std::chrono::microseconds(100));
        if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(5)) { fnv_host_log("[d3d9] buffer read-back timed out\n"); break; }
    }
    static int logged;
    if (logged++ < 10)
    {
        char m[128];
        snprintf(m, sizeof m, "[d3d9] buffer %u (%u bytes) read back for a partial rewrite; kept from now on\n", b->id, b->size);
        fnv_host_log(m);
    }
}
void bf_Release(FnvCpu& s)
{
    Buf* b = bufo(s);
    uint32_t r = release(A(0));
    if (!r)
    {
        dec_forget(b->id);
#ifdef FNV_GAME_TES5
        { std::lock_guard<std::mutex> lk(g_lc_bufbox_mu); g_lc_bufbox.erase(b->id); }
#endif
        emit(OP_DESTROY, {b->id});
        if (b->mem) { low_free((void*)(uintptr_t)b->mem); pal_mem_add(PAL_MEM_BUF, -(int64_t)b->size); }
        b->mem = 0;
    }
    RET(r, 1);
}
void bf_Lock(FnvCpu& s)
{
    Buf* b = bufo(s);
    uint32_t off = A(1), size = A(2), flags = A(4);
    if (g_pal_pack_diag)
    {
        char m[160];
        snprintf(m, sizeof m, "[packdiag] L buf %u size %u usage %x pool %u mem %d off %u len %u flags %x\n", b->id, b->size, b->usage,
                 b->pool, b->mem != 0, off, size, flags);
        fnv_host_log(m);
    }
    if (!size || off + size > b->size) { size = b->size - (off < b->size ? off : 0); }
    b->locked = !(flags & 0x10);
    b->lo = off; b->lsize = size; b->lflags = flags;
    if (!b->mem)
    {                                                 // dropped after its last upload (buf_drops)
        b->mem = low_u32(low_calloc(1, b->size ? b->size : 4));
        pal_mem_add(PAL_MEM_BUF, b->size);
        if (!(flags & 0x2000))                        // not DISCARD: the old contents count
        {
            buf_read_back(b);
            b->keep = true;
        }
    }
    M32(A(3)) = b->mem + off;
    RET(0, 5);
}
void bf_Unlock(FnvCpu& s)
{
    Buf* b = bufo(s);
    if (b->locked && b->lsize)
        emit(OP_UPLOAD_BUFFER, {b->id | (b->lflags & 0x2000 ? kUpDiscard : 0u) | (b->lflags & 0x1000 ? kUpNoOverwrite : 0u), b->lo, b->lsize},
             (const void*)(uintptr_t)(b->mem + b->lo), b->lsize);
    if (b->locked && b->lsize) ++b->ver;
    b->locked = false;
    if (buf_drops(b))
    {
#ifdef FNV_GAME_TES5
        lc_bufbox(b);
#endif
        low_free((void*)(uintptr_t)b->mem);
        b->mem = 0;
        pal_mem_add(PAL_MEM_BUF, -(int64_t)b->size);
    }
    RET(0, 1);
}
void bf_GetDesc(FnvCpu& s)
{
    Buf* b = bufo(s);
    uint32_t d = A(1);
    M32(d) = b->fmt; M32(d + 4) = b->kind ? 7 : 6; M32(d + 8) = b->usage; M32(d + 12) = b->pool; M32(d + 16) = b->size;
    if (!b->kind) M32(d + 20) = b->fvf;
    RET(0, 2);
}
void bf_GetTypeV(FnvCpu& s) { RET(6, 1); }
void bf_GetTypeI(FnvCpu& s) { RET(7, 1); }
ComClass* buffer_class(bool index)
{
    static ComClass* cv = com_class("IDirect3DVertexBuffer9", {
        {"Release", bf_Release}, {"GetDevice", any_GetDevice}, {"SetPrivateData", res_ok5}, {"FreePrivateData", res_ok2},
        {"SetPriority", res_zero1}, {"GetPriority", res_zero1}, {"PreLoad", res_ok1}, {"GetType", bf_GetTypeV},
        {"Lock", bf_Lock}, {"Unlock", bf_Unlock}, {"GetDesc", bf_GetDesc}});
    static ComClass* ci = com_class("IDirect3DIndexBuffer9", {
        {"Release", bf_Release}, {"GetDevice", any_GetDevice}, {"SetPrivateData", res_ok5}, {"FreePrivateData", res_ok2},
        {"SetPriority", res_zero1}, {"GetPriority", res_zero1}, {"PreLoad", res_ok1}, {"GetType", bf_GetTypeI},
        {"Lock", bf_Lock}, {"Unlock", bf_Unlock}, {"GetDesc", bf_GetDesc}});
    return index ? ci : cv;
}

// ---- shaders, declarations, queries, state blocks, swap chain -------------------------------------------------------------
void sh_GetFunction(FnvCpu& s)
{
    Shader* sh = (Shader*)com_host(A(0));
    if (A(1)) memcpy(gbuf(A(1)), (const void*)(uintptr_t)sh->tokens, sh->bytes);
    M32(A(2)) = sh->bytes;
    RET(0, 3);
}
void sh_Release(FnvCpu& s)
{
    Shader* sh = (Shader*)com_host(A(0));
    uint32_t r = release(A(0));
    if (!r) { emit(OP_DESTROY, {sh->id}); if (sh->alt) emit(OP_DESTROY, {sh->alt}); if (sh->ns) emit(OP_DESTROY, {sh->ns}); if (sh->nscap) emit(OP_DESTROY, {sh->nscap}); }
    RET(r, 1);
}
void dc_GetDeclaration(FnvCpu& s)
{
    Decl* d = (Decl*)com_host(A(0));
    if (A(1)) memcpy(gbuf(A(1)), (const void*)(uintptr_t)d->mem, (d->count + 1) * 8);
    M32(A(2)) = d->count + 1;
    RET(0, 3);
}
void q_GetType(FnvCpu& s) { RET(((Query*)com_host(A(0)))->type, 1); }
void q_GetDataSize(FnvCpu& s)
{
    uint32_t t = ((Query*)com_host(A(0)))->type;
    RET(t == 10 ? 8 : t == 11 ? 4 : t == 12 ? 8 : 4, 1);
}
// query use, by type (FNV_QUERY_LOG=1: logged every 2000 GetData calls): which the game relies on
std::atomic<uint32_t> g_query_created[16], g_query_issued[16], g_query_got[16];
void q_count(std::atomic<uint32_t>* a, uint32_t type) { if (type < 16) a[type]++; }
void q_log()
{
    static const bool log = getenv("FNV_QUERY_LOG") != nullptr;
    static std::atomic<uint32_t> n;
    if (!log || ++n % 200) return;
    char b[256];
    int k = snprintf(b, sizeof b, "[d3d9] queries (type: created/issued/GetData):");
    for (int t = 0; t < 16 && k < 230; ++t)
        if (g_query_created[t]) k += snprintf(b + k, sizeof b - k, " %d: %u/%u/%u", t, (uint32_t)g_query_created[t],
                                              (uint32_t)g_query_issued[t], (uint32_t)g_query_got[t]);
    snprintf(b + k, sizeof b - k, "\n");
    fnv_host_log(b);
}
void q_Issue(FnvCpu& s)
{
    Query* q = (Query*)com_host(A(0));
    q_count(g_query_issued, q->type);
    if (q->type == 9 && g_ring.enabled)   // occlusion: bracket the draws with renderer queries
    {
        // D3DISSUE_END = 1, D3DISSUE_BEGIN = 2 (d3d9.h). These were swapped, so each query counted the whole
        // frame between the game's END and its next BEGIN, instead of the sun-test draws inside it.
        if (A(1) & 2) emit(OP_QUERY_BEGIN, {q->id});
        else if (A(1) & 1) { emit(OP_QUERY_END, {q->id}); q->pending = true; }
    }
    RET(0, 2);
}
void q_GetData(FnvCpu& s)
{
    Query* q = (Query*)com_host(A(0));
    uint32_t p = A(1), size = A(2);
    q_count(g_query_got, q->type);
    q_log();
    if (p && size)
    {
        memset(gbuf(p), 0, size);
        if (q->type == 9)   // occlusion: the renderer's sample count for the last completed query
        {
            // Never block waiting for a fresh result: results only land at present(), so polling here
            // stalls the game thread up to 20 ms per call (measured -25% fps at Save 134). The sun-glare
            // occlusion percent is slow-moving; one frame of staleness is invisible, as with a non-FLUSH
            // D3D9 GetData. Initial value 100000 (visible) until the first query completes.
            uint32_t v = 100000;
            if (g_ring.enabled) v = g_pal_query_result[q->id].load(std::memory_order_acquire);
            M32(p) = v;
        }
        else if (q->type == 8) M32(p) = 1;                          // event: done
        else if (q->type == 12 && size >= 8) M32(p) = 1000000;      // timestamp frequency
    }
    RET(0, 4);
}
void sb_ok(FnvCpu& s) { RET(0, 1); }
void any_GetDevice(FnvCpu& s)
{
    // one device per game: every resource answers with it
    M32(A(1)) = g_device_obj;
    ++M32(g_device_obj + 8);
    RET(0, 2);
}
} // namespace

namespace {
Device* g_dev;

// ---- device -------------------------------------------------------------------------------------------------------------
Device* D(FnvCpu& s) { return dev_of(A(0)); }
void dv_TestCooperativeLevel(FnvCpu& s) { RET(0, 1); }
void dv_GetAvailableTextureMem(FnvCpu& s) { RET(1024u << 20, 1); }
void dv_GetDirect3D(FnvCpu& s) { Device* d = D(s); M32(A(1)) = d->d3d; ++M32(d->d3d + 8); RET(0, 2); }
void dv_GetDeviceCaps(FnvCpu& s) { memcpy(gbuf(A(1)), kCaps, sizeof kCaps); RET(0, 2); }
void dv_GetDisplayMode(FnvCpu& s)
{
    Device* d = D(s);
    uint32_t m = A(2);
    M32(m) = d->bb_w; M32(m + 4) = d->bb_h; M32(m + 8) = 60; M32(m + 12) = 22;
    RET(0, 3);
}
void dv_GetCreationParameters(FnvCpu& s)
{
    Device* d = D(s);
    uint32_t p = A(1);
    M32(p) = 0; M32(p + 4) = 1; M32(p + 8) = d->hwnd; M32(p + 12) = d->behavior;
    RET(0, 2);
}
void dv_SetCursorProperties(FnvCpu& s) { RET(0, 4); }
void dv_SetCursorPosition(FnvCpu& s) { RET(0, 4); }
void dv_ShowCursor(FnvCpu& s) { RET(0, 2); }
void dv_GetSwapChain(FnvCpu& s) { Device* d = D(s); M32(A(2)) = d->swapchain; ++M32(d->swapchain + 8); RET(0, 3); }
void dv_GetNumberOfSwapChains(FnvCpu& s) { RET(1, 1); }
void make_backbuffer(Device* d)
{
    d->bb_w = d->pp[0] ? d->pp[0] : 1280;
    d->bb_h = d->pp[1] ? d->pp[1] : 720;
    d->bb_fmt = d->pp[2] ? d->pp[2] : 22;
    if (!d->backbuffer)
    {
        d->backbuffer = new Tex{1, 3, d->bb_fmt, d->bb_w, d->bb_h, 1, 1, 1, 0};
        d->backbuffer->dev = d;
        d->backbuffer->lv.resize(1);
        d->backbuffer->surf.resize(1);
        d->bb_surf = surface_object(d->backbuffer, 0, 0);
    }
    d->backbuffer->w = d->bb_w;
    d->backbuffer->h = d->bb_h;
    emit(OP_RESIZE, {d->bb_w, d->bb_h, g_pal_world_w, g_pal_world_h});
    if (d->pp[9] && !d->autodepth)                            // EnableAutoDepthStencil
    {
        d->autodepth = new_tex(d, 4, d->bb_w, d->bb_h, 1, 1, 2, d->pp[10], 0);
        d->ad_surf = surface_object(d->autodepth, 0, 0);
        ++M32(d->ad_surf + 8);
    }
    d->rt[0] = d->bb_surf;
    d->ds = d->ad_surf;
    emit(OP_SET_TARGET, {0, 1, 0, 0});
    emit(OP_SET_DEPTH, {d->autodepth ? d->autodepth->id : 0});
    d->viewport[0] = 0; d->viewport[1] = 0; d->viewport[2] = d->bb_w; d->viewport[3] = d->bb_h;
    d->viewport[4] = fbits(0.f); d->viewport[5] = fbits(1.f);
}
void dv_Reset(FnvCpu& s)
{
    Device* d = D(s);
    memcpy(d->pp, gbuf(A(1)), 56);
    make_backbuffer(d);
    RET(0, 2);
}
void dv_Present(FnvCpu& s)
{
    animpar_flush();
    Device* d = D(s);
    ++d->frame;
    if (g_ring.enabled)
    {
        emit(OP_PRESENT, {d->frame});
        g_ds_run = g_ds_best = g_ds_best_n = 0;
        g_dc_done = false;
        __atomic_add_fetch(&g_ring.frames_sent, 1, __ATOMIC_RELEASE);
        // stay at most one frame ahead of the renderer: the page releases one frame per screen refresh
        // (web/recomp/index.html pace()), and every frame queued beyond that is 17 ms of late input
        auto t0 = std::chrono::steady_clock::now();
        // (woken by the page the moment it shows a frame: a timed sleep here can overrun by a whole operating
        // system timer tick, 15.6 ms on Windows, which is a late frame)
        for (;;)
        {
            uint32_t done = __atomic_load_n(&g_ring.frames_done, __ATOMIC_ACQUIRE);
            if (g_ring.frames_sent - done <= 1) break;
#ifdef __EMSCRIPTEN__
            emscripten_futex_wait(&g_ring.frames_done, done, 4.0);
#else
            std::this_thread::sleep_for(std::chrono::microseconds(500));
#endif
        }
        // FPS cap (Settings > Display, fnv_fps_cap): sleep until this frame's slot; counted as waiting, so the overlay's
        // "CPU" figure still shows what the game thread alone would reach. A late frame restarts the schedule from now.
        // Not while a loading screen is up: cell loads pace per frame, so the cap only stretches load times (measured
        // 85 s capped vs 65 s uncapped on the clone). Both tests must agree: the game's LoadingMenu predicate
        // (fnv_loading_screen, per game) and a low draw count (loading movie ~32-44 draws). The draw count alone also
        // matched small interiors and menus (24-52 draws), which then ran uncapped. FNV_LOAD_CAP=1 keeps the cap.
        static const bool load_cap = getenv("FNV_LOAD_CAP") && atoi(getenv("FNV_LOAD_CAP")) != 0;
        const bool loading = !load_cap && g_frame_draws < 100 && fnv_loading_screen && fnv_loading_screen();
        static bool was_loading = false;
        static int n_logged = 0;
        if (loading != was_loading && n_logged < 40)
        {
            ++n_logged;
            char b[80]; snprintf(b, sizeof b, "[fpscap] %s (frame draws %u)\n", loading ? "paused: loading screen" : "on", g_frame_draws);
            fnv_host_log(b);
        }
        was_loading = loading;
        if (const int cap0 = fnv_fps_cap(); cap0 && !loading)
        {
            const int cap = cap0;
            static std::chrono::steady_clock::time_point next;
            const auto period = std::chrono::microseconds(1000000 / cap);
            auto now = std::chrono::steady_clock::now();
            if (now < next) { std::this_thread::sleep_until(next); now = next; }
            next = (now - next > period ? now : next) + period;
        }
        auto t1 = std::chrono::steady_clock::now();
        static auto last = t1;
        g_present_stats[0]++;
        g_present_stats[1] += (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(t1 - last).count();
        uint64_t ring_wait;
        { std::lock_guard<RingLock> lk(g_ring_mx); ring_wait = g_ring_wait_us; g_ring_wait_us = 0; }
        g_present_stats[2] += (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count() + ring_wait;
        last = t1;
        waitstats_frame(g_present_stats[0], g_present_stats[1], g_present_stats[2]);   // FNV_WAIT_STATS (pal_kernel)
    }
    packmt_present();                                      // fnv_hooks.cpp: FNV_PACK_MT workers finish their frame
    texpool_present();
    __atomic_add_fetch(&g_present_count, 1u, __ATOMIC_RELAXED);
    batch_frame();
    dec_frame();
    static const unsigned ps_period = g_ps_stats > 1 ? (unsigned)g_ps_stats : 300u;   // FNV_PS_STATS=<frames> (1: 300)
    if (g_ps_stats && g_present_count % ps_period == 0)
    {
        std::vector<std::pair<uint64_t, std::string>> v;
        uint64_t all = 0;
        for (auto& e : g_ps_draws) { v.push_back({e.second, e.first}); all += e.second; }
        std::sort(v.rbegin(), v.rend());
        std::string line = "[psstat] draws/frame " + std::to_string(all / ps_period) + ":";
        for (size_t i = 0; i < v.size() && i < 80; ++i)
        {
            char b[80];
            snprintf(b, sizeof b, " %s %.1f", v[i].second.c_str(), v[i].first / (double)ps_period);
            line += b;
        }
        fnv_host_log((line + "\n").c_str());
        g_ps_draws.clear();
    }
    if (d->frame == 1 || d->frame % 600 == 0)
    {
        char buf[96];
        snprintf(buf, sizeof buf, "[d3d9] frame %u presented%c", d->frame, 10);
        fnv_host_log(buf);
    }
    RET(0, 5);
}
void dv_GetBackBuffer(FnvCpu& s) { Device* d = D(s); M32(A(4)) = d->bb_surf; ++M32(d->bb_surf + 8); RET(0, 5); }
void dv_GetRasterStatus(FnvCpu& s) { M32(A(2)) = 0; M32(A(2) + 4) = 0; RET(0, 3); }
void dv_SetDialogBoxMode(FnvCpu& s) { RET(0, 2); }
void dv_SetGammaRamp(FnvCpu& s) { RET(0, 4); }
void dv_GetGammaRamp(FnvCpu& s)
{
    uint16_t* r = (uint16_t*)gbuf(A(2));
    for (int c = 0; c < 3; ++c)
        for (int i = 0; i < 256; ++i) r[c * 256 + i] = (uint16_t)(i * 257);
    RET(0, 3);
}
uint32_t new_texture_obj(Device* d, uint32_t kind, uint32_t w, uint32_t h, uint32_t depth, uint32_t levels, uint32_t usage,
                         uint32_t fmt, uint32_t pool)
{
    Tex* t = new_tex(d, kind, w, h, depth, levels, usage, fmt, pool);
    t->obj = com_new(texture_class(kind), t);
    return t->obj;
}
void dv_CreateTexture(FnvCpu& s)
{
    Device* d = D(s);
    uint32_t usage = A(4);
    M32(A(7)) = new_texture_obj(d, (usage & 1) ? 0 : 0, A(1), A(2), 1, (usage & 0x400) ? 0 : A(3), usage, A(5), A(6));
    if (tex_log_on()) tex_log("CreateTexture", (Tex*)com_host(M32(A(7))), nullptr, A(3), M32(s.esp));
    if (A(8)) M32(A(8)) = 0;
    RET(0, 9);
}
void dv_CreateVolumeTexture(FnvCpu& s)
{
    Device* d = D(s);
    M32(A(8)) = new_texture_obj(d, 2, A(1), A(2), A(3), A(4), A(5), A(6), A(7));
    RET(0, 10);
}
void dv_CreateCubeTexture(FnvCpu& s)
{
    Device* d = D(s);
    M32(A(6)) = new_texture_obj(d, 1, A(1), A(1), 1, A(2), A(3), A(4), A(5));
    RET(0, 8);
}
uint32_t new_buffer(Device* d, uint32_t size, uint32_t kind, uint32_t usage, uint32_t fvf, uint32_t fmt, uint32_t pool)
{
    Buf* b = new Buf{g_next_id.fetch_add(1), size, kind, usage, pool, fvf, fmt, 0};
    b->dev = d;
    b->mem = low_u32(low_calloc(1, size ? size : 4));
    pal_mem_add(PAL_MEM_BUF, size);
    b->obj = com_new(buffer_class(kind != 0), b);
    emit(OP_CREATE_BUFFER, {b->id, size, kind, usage});        // usage: D3DUSAGE_* (the renderer suballocates static buffers)
    return b->obj;
}
void dv_CreateVertexBuffer(FnvCpu& s) { ++g_pal_vb_creates; M32(A(5)) = new_buffer(D(s), A(1), 0, A(2), A(3), 100, A(4)); RET(0, 7); }
void dv_CreateIndexBuffer(FnvCpu& s)
{
    uint32_t fmt = A(3);
    M32(A(5)) = new_buffer(D(s), A(1), fmt == 102 ? 2 : 1, A(2), 0, fmt, A(4));
    RET(0, 7);
}
uint32_t standalone_surface(Device* d, uint32_t kind, uint32_t w, uint32_t h, uint32_t fmt, uint32_t usage, uint32_t pool)
{
    Tex* t = new_tex(d, kind, w, h, 1, 1, usage, fmt, pool);
    t->obj = surface_object(t, 0, 0);
    return t->obj;
}
void dv_CreateRenderTarget(FnvCpu& s) { M32(A(7)) = standalone_surface(D(s), 3, A(1), A(2), A(3), 1, 0); RET(0, 9); }
void dv_CreateDepthStencilSurface(FnvCpu& s) { M32(A(7)) = standalone_surface(D(s), 4, A(1), A(2), A(3), 2, 0); RET(0, 9); }
void dv_CreateOffscreenPlainSurface(FnvCpu& s) { M32(A(5)) = standalone_surface(D(s), 0, A(1), A(2), A(3), 0, A(4)); RET(0, 7); }
void copy_surface_data(uint32_t src, uint32_t dst)
{
    Surf* a = (Surf*)com_host(src);
    Surf* b = (Surf*)com_host(dst);
    uint32_t ma = level_mem(a->tex, a->face, a->level), mb = level_mem(b->tex, b->face, b->level);
    Level& La = a->tex->lv[a->face * a->tex->levels + a->level];
    Level& Lb = b->tex->lv[b->face * b->tex->levels + b->level];
    memcpy((void*)(uintptr_t)mb, (void*)(uintptr_t)ma, La.bytes < Lb.bytes ? La.bytes : Lb.bytes);
    upload_level(b->tex, b->face, b->level, 0, 0, b->tex->lw(b->level), b->tex->lh(b->level));
}
// UpdateSurface(src, const RECT* src_rect, dst, const POINT* dst_point): the source rectangle (null: all of it) to the
// destination point (null: 0,0), row by row with each level's own pitch (block formats in whole 4x4 blocks); only that
// rectangle is uploaded. Skyrim's Scaleform fills its 1024x1024 A8 glyph cache this way, one glyph at a time from a
// 512x512 system-memory surface: copying the whole source to 0,0 left only the newest glyph (no menu text).
void dv_UpdateSurface(FnvCpu& s)
{
    if (tex_log_on()) tex_log("UpdateSurface", ((Surf*)com_host(A(1)))->tex, ((Surf*)com_host(A(3)))->tex, 0, M32(s.esp));
    Surf* a = (Surf*)com_host(A(1));
    Surf* b = (Surf*)com_host(A(3));
    const uint32_t r = A(2), pt = A(4);
    if (!a || !b || a->tex->fmt != b->tex->fmt) { copy_surface_data(A(1), A(3)); RET(0, 5); return; }
    Tex* ta = a->tex; Tex* tb = b->tex;
    uint32_t sx = 0, sy = 0, w = ta->lw(a->level), h = ta->lh(a->level), dx = 0, dy = 0;
    if (r) { sx = M32(r); sy = M32(r + 4); w = M32(r + 8) - sx; h = M32(r + 12) - sy; }
    if (pt) { dx = M32(pt); dy = M32(pt + 4); }
    const uint32_t dw = tb->lw(b->level), dh = tb->lh(b->level), sw = ta->lw(a->level), sh = ta->lh(a->level);
    if (sx >= sw || sy >= sh || dx >= dw || dy >= dh) { RET(0, 5); return; }
    w = std::min({w, sw - sx, dw - dx}); h = std::min({h, sh - sy, dh - dy});
    const uint32_t ma = level_mem(ta, a->face, a->level), mb = level_mem(tb, b->face, b->level);
    Level& La = ta->lv[a->face * ta->levels + a->level];
    Level& Lb = tb->lv[b->face * tb->levels + b->level];
    uint32_t bb;
    const bool block = is_block(ta->fmt, &bb);
    const uint32_t unit = block ? 4 : 1, ub = block ? bb : bytes_per_pixel(ta->fmt);
    const uint32_t cols = (w + unit - 1) / unit, rows = (h + unit - 1) / unit;
    for (uint32_t k = 0; k < rows; ++k)
        memcpy((void*)(uintptr_t)(mb + (dy / unit + k) * Lb.pitch + (dx / unit) * ub),
               (const void*)(uintptr_t)(ma + (sy / unit + k) * La.pitch + (sx / unit) * ub), (size_t)cols * ub);
    upload_level(tb, b->face, b->level, dx, dy, w, h);
    RET(0, 5);
}
// D3DXLoadSurfaceFromMemory(dst surface, dst palette, dst rect, src memory, src format, src pitch, src palette,
// src rect, filter, colour key): Skyrim's Scaleform fills its gradient textures (256x1, default pool: the console's
// background, menu fills) this way; it was an unimplemented import, so they kept no pixels (GLES drew them
// transparent, Vulkan opaque black). Same-format copies and the 32-bit / A8 conversions, point-sampled when the
// rectangles differ in size; palettes and colour keys are not supported (logged).
void d3dx_load_surface_from_memory(FnvCpu& s)
{
    Surf* d = A(0) ? (Surf*)com_host(A(0)) : nullptr;
    const uint32_t drect = A(2), src = A(3), sfmt = A(4), spitch = A(5), srect = A(7), key = A(9);
    static int logged;
    if (!d || !src || !srect) { RET(D3DERR_INVALIDCALL, 10); return; }
    Tex* t = d->tex;
    const uint32_t dfmt = t->fmt, lw = t->lw(d->level), lh = t->lh(d->level);
    uint32_t dx = 0, dy = 0, dw = lw, dh = lh;
    if (drect) { dx = M32(drect); dy = M32(drect + 4); dw = M32(drect + 8) - dx; dh = M32(drect + 12) - dy; }
    const uint32_t sx = M32(srect), sy = M32(srect + 4), sw = M32(srect + 8) - sx, sh = M32(srect + 12) - sy;
    uint32_t bb;
    // block-compressed, same format and size, 4-aligned (Scaleform's DDS images, e.g. the HUD meters' DXT3 overlays:
    // left empty they drew the health / magicka / stamina bars black): rows of blocks copied as they are
    if (sfmt == dfmt && is_block(dfmt, &bb) && !key && sw == dw && sh == dh && sw && sh && dx + dw <= lw && dy + dh <= lh &&
        !((dx | dy | sx | sy) & 3))
    {
        const uint32_t mem = level_mem(t, d->face, d->level);
        Level& L = t->lv[d->face * t->levels + d->level];
        const uint32_t cols = (dw + 3) / 4, rows = (dh + 3) / 4;
        for (uint32_t k = 0; k < rows; ++k)
            memcpy((void*)(uintptr_t)(mem + (dy / 4 + k) * L.pitch + (dx / 4) * bb),
                   (const void*)(uintptr_t)(src + (sy / 4 + k) * spitch + (sx / 4) * bb), (size_t)cols * bb);
        upload_level(t, d->face, d->level, dx, dy, dw, dh);
        if (tex_log_on() && logged++ < 40)
        {
            char m[160];
            snprintf(m, sizeof m, "[d3dx] LoadSurfaceFromMemory tex %u %ux%u block format %#x (copied)\n", t->id, dw, dh, dfmt);
            fnv_host_log(m);
        }
        RET(0, 10);
        return;
    }
    const bool ok_fmt = !is_block(dfmt, &bb) && !is_block(sfmt, &bb) &&
                        (sfmt == dfmt || ((sfmt == 21 || sfmt == 22 || sfmt == 32) && (dfmt == 21 || dfmt == 22 || dfmt == 28)) ||
                         (sfmt == 28 && (dfmt == 21 || dfmt == 22)));
    if (!ok_fmt || key || !dw || !dh || !sw || !sh || dx + dw > lw || dy + dh > lh)
    {
        if (logged++ < 10)
        {
            char m[200];
            snprintf(m, sizeof m, "[d3dx] LoadSurfaceFromMemory %u -> %u (%ux%u -> %ux%u, key %#x): not supported\n", sfmt, dfmt, sw, sh, dw, dh, key);
            fnv_host_log(m);
        }
        RET(0, 10);
        return;
    }
    const uint32_t mem = level_mem(t, d->face, d->level);
    Level& L = t->lv[d->face * t->levels + d->level];
    const uint32_t sb = bytes_per_pixel(sfmt), db = bytes_per_pixel(dfmt);
    for (uint32_t y = 0; y < dh; ++y)
    {
        const uint32_t yy = sy + (uint32_t)((uint64_t)y * sh / dh);
        const uint8_t* srow = (const uint8_t*)(uintptr_t)(src + yy * spitch);
        uint8_t* drow = (uint8_t*)(uintptr_t)(mem + (dy + y) * L.pitch) + dx * db;
        for (uint32_t x = 0; x < dw; ++x)
        {
            const uint8_t* sp = srow + (sx + (uint32_t)((uint64_t)x * sw / dw)) * sb;
            uint8_t* dp = drow + x * db;
            if (sfmt == dfmt) memcpy(dp, sp, db);
            else if (dfmt == 28) dp[0] = sfmt == 22 ? 255 : sp[3];                              // ARGB / ABGR -> A8
            else if (sfmt == 28) { dp[0] = dp[1] = dp[2] = 0; dp[3] = sp[0]; }                // A8 -> ARGB
            else if (sfmt == 32) { dp[0] = sp[2]; dp[1] = sp[1]; dp[2] = sp[0]; dp[3] = dfmt == 22 ? 255 : sp[3]; }   // ABGR (R,G,B,A bytes) -> ARGB
            else { memcpy(dp, sp, 3); dp[3] = sfmt == 22 ? 255 : sp[3]; }                       // ARGB <-> XRGB
        }
    }
    upload_level(t, d->face, d->level, dx, dy, dw, dh);
    if (tex_log_on() && logged++ < 40)
    {
        char m[200];
        snprintf(m, sizeof m, "[d3dx] LoadSurfaceFromMemory tex %u %ux%u fmt %u <- fmt %u %ux%u, first texel %08x, last %08x\n", t->id, dw, dh,
                 dfmt, sfmt, sw, sh, M32(mem + dy * L.pitch + dx * db), M32(mem + (dy + dh - 1) * L.pitch + (dx + dw - 1) * db));
        fnv_host_log(m);
    }
    RET(0, 10);
}
void dv_UpdateTexture(FnvCpu& s)
{
    Tex* a = (Tex*)com_host(A(1));
    Tex* b = (Tex*)com_host(A(2));
    tex_log("UpdateTexture", a, b, 0, M32(s.esp));
    for (uint32_t f = 0; f < a->faces() && f < b->faces(); ++f)
        for (uint32_t l = 0; l < a->levels && l < b->levels; ++l)
        {
            uint32_t ma = level_mem(a, f, l), mb = level_mem(b, f, l);
            Level& La = a->lv[f * a->levels + l];
            memcpy((void*)(uintptr_t)mb, (void*)(uintptr_t)ma, La.bytes);
            upload_level(b, f, l, 0, 0, b->lw(l), b->lh(l));
        }
    RET(0, 3);
}
void dv_GetRenderTargetData(FnvCpu& s)
{
    if (tex_log_on()) tex_log("GetRenderTargetData", ((Surf*)com_host(A(1)))->tex, ((Surf*)com_host(A(2)))->tex, 0, M32(s.esp));
    RET(0, 3);
}       // read-back: the system-memory copy keeps its contents
void dv_GetFrontBufferData(FnvCpu& s) { RET(0, 3); }
void rect_words(uint32_t r, uint32_t out[4])
{
    if (r) { out[0] = M32(r); out[1] = M32(r + 4); out[2] = M32(r + 8); out[3] = M32(r + 12); }
    else out[0] = out[1] = out[2] = out[3] = 0xffffffffu;
}
void dv_StretchRect(FnvCpu& s)
{
    uint32_t sf, sl, df, dl, sr[4], dr[4];
    uint32_t si = tex_id_of_surface(A(1), &sf, &sl), di = tex_id_of_surface(A(3), &df, &dl);
    if (tex_log_on() && A(1) && A(3)) tex_log("StretchRect", ((Surf*)com_host(A(1)))->tex, ((Surf*)com_host(A(3)))->tex, A(5), M32(s.esp));
    rect_words(A(2), sr);
    rect_words(A(4), dr);
    emit(OP_STRETCH, {si, sf, sl, sr[0], sr[1], sr[2], sr[3], di, df, dl, dr[0], dr[1], dr[2], dr[3], A(5)});
    RET(0, 6);
}
void dv_ColorFill(FnvCpu& s)
{
    uint32_t f, l, r[4];
    uint32_t id = tex_id_of_surface(A(1), &f, &l);
    rect_words(A(2), r);
    emit(OP_COLOR_FILL, {id, f, l, r[0], r[1], r[2], r[3], A(3)});
    RET(0, 4);
}
void dv_SetRenderTarget(FnvCpu& s)
{
    Device* d = D(s);
    uint32_t i = A(1);
    if (i > 3) RET(D3DERR_INVALIDCALL, 3);
    uint32_t o = A(2);
    if (o) ++M32(o + 8);
    if (d->rt[i]) release(d->rt[i]);
    d->rt[i] = o;
    uint32_t f, l, id = tex_id_of_surface(o, &f, &l);
    // FNV_RT_BT=<texture id>: the guest call stack of the first binds of that render target (which engine pass draws it)
    static const std::string rt_bt = getenv("FNV_RT_BT") ? std::string(",") + getenv("FNV_RT_BT") + "," : std::string();
    if (!rt_bt.empty() && rt_bt.find("," + std::to_string(id) + ",") != std::string::npos)
    {
        static std::map<uint32_t, int> shown;
        if (shown[id]++ < 2)
        {
            char b[80];
            snprintf(b, sizeof b, "[d3d9] SetRenderTarget(%u, texture %u): guest stack\n", i, id);
            fnv_host_log(b);
            // exact chain: host return addresses (lifted functions are host functions; symbolize offline)
            void* bt[40];
            int nb = backtrace(bt, 40);
            std::string l = "[d3d9]   host pcs";
            for (int k = 1; k < nb; ++k) { char h[24]; snprintf(h, sizeof h, " %p", bt[k]); l += h; }
            l += "\n";
            fnv_host_log(l.c_str());
        }
    }
    if (i == 0 && g_dc_dst) { emit(OP_DEPTH_COPY, {g_dc_dst, g_dc_src}); g_dc_dst = 0; }   // leaving the R32F depth target
    emit(OP_SET_TARGET, {i, id, f, l});
    if (i == 0)
    {
        static const int skip_fmt = getenv("FNV_SKIP_RT_FMT") ? atoi(getenv("FNV_SKIP_RT_FMT")) : -1;
        g_pal_skip_rt = skip_fmt >= 0 && o && (int)((Surf*)com_host(o))->tex->fmt == skip_fmt;
        if (o && depth_copy_on() && !g_dc_done && ((Surf*)com_host(o))->tex->fmt == 114u)   // D3DFMT_R32F
        {
            if (g_ds_run > g_ds_best_n) { g_ds_best_n = g_ds_run; g_ds_best = d->ds; }
            Tex* t = ((Surf*)com_host(o))->tex;
            Tex* z = g_ds_best ? ((Surf*)com_host(g_ds_best))->tex : nullptr;
            if (z && z->w == t->w && z->h == t->h && g_ds_best_n >= 100)
            {
                g_dc_dst = id; g_dc_src = z->id;
                g_pal_skip_rt = true;
                g_dc_done = true;
            }
        }
    }
    if (i == 0 && o)
    {                                                          // D3D9 resets the viewport to the new target
        Surf* sf = (Surf*)com_host(o);
        d->viewport[0] = 0; d->viewport[1] = 0; d->viewport[2] = sf->tex->lw(sf->level); d->viewport[3] = sf->tex->lh(sf->level);
        d->viewport[4] = fbits(0.f); d->viewport[5] = fbits(1.f);
        emit(OP_VIEWPORT, {d->viewport[0], d->viewport[1], d->viewport[2], d->viewport[3], d->viewport[4], d->viewport[5]});
    }
    RET(0, 3);
}
void dv_GetRenderTarget(FnvCpu& s)
{
    Device* d = D(s);
    uint32_t o = A(1) < 4 ? d->rt[A(1)] : 0;
    M32(A(2)) = o;
    if (!o) RET(0x8876086Cu, 3);
    ++M32(o + 8);
    RET(0, 3);
}
void dv_SetDepthStencilSurface(FnvCpu& s)
{
    Device* d = D(s);
    uint32_t o = A(1);
    if (o) ++M32(o + 8);
    if (d->ds) release(d->ds);
    if (o != d->ds) ds_changed(d->ds);
    d->ds = o;
    uint32_t f, l;
    emit(OP_SET_DEPTH, {tex_id_of_surface(o, &f, &l)});
    RET(0, 2);
}
void dv_GetDepthStencilSurface(FnvCpu& s)
{
    Device* d = D(s);
    M32(A(1)) = d->ds;
    if (!d->ds) RET(0x8876086Cu, 2);
    ++M32(d->ds + 8);
    RET(0, 2);
}
void dv_ok1(FnvCpu& s) { RET(0, 1); }
void dv_Clear(FnvCpu& s) { emit(OP_CLEAR, {A(3), A(4), A(5), A(6)}); RET(0, 7); }
void dv_SetTransform(FnvCpu& s)
{
    Device* d = D(s);
    std::vector<uint8_t>& m = d->transforms[A(1)];
    m.assign(gbuf(A(2)), gbuf(A(2)) + 64);
    emit(OP_SET_TRANSFORM, {A(1)}, gbuf(A(2)), 64);
    RET(0, 3);
}
void dv_GetTransform(FnvCpu& s)
{
    Device* d = D(s);
    auto it = d->transforms.find(A(1));
    if (it == d->transforms.end())
    {
        float id[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        memcpy(gbuf(A(2)), id, 64);
    }
    else memcpy(gbuf(A(2)), it->second.data(), 64);
    RET(0, 3);
}
void dv_MultiplyTransform(FnvCpu& s) { RET(0, 3); }
void dv_SetViewport(FnvCpu& s)
{
    Device* d = D(s);
    memcpy(d->viewport, gbuf(A(1)), 24);
    emit(OP_VIEWPORT, {d->viewport[0], d->viewport[1], d->viewport[2], d->viewport[3], d->viewport[4], d->viewport[5]});
    RET(0, 2);
}
void dv_GetViewport(FnvCpu& s) { memcpy(gbuf(A(1)), D(s)->viewport, 24); RET(0, 2); }
void dv_SetMaterial(FnvCpu& s) { memcpy(D(s)->material, gbuf(A(1)), 68); RET(0, 2); }
void dv_GetMaterial(FnvCpu& s) { memcpy(gbuf(A(1)), D(s)->material, 68); RET(0, 2); }
void dv_SetLight(FnvCpu& s) { D(s)->lights[A(1)].assign(gbuf(A(2)), gbuf(A(2)) + 104); RET(0, 3); }
void dv_GetLight(FnvCpu& s)
{
    auto& l = D(s)->lights;
    auto it = l.find(A(1));
    if (it == l.end()) RET(D3DERR_INVALIDCALL, 3);
    memcpy(gbuf(A(2)), it->second.data(), 104);
    RET(0, 3);
}
void dv_LightEnable(FnvCpu& s) { D(s)->light_enable[A(1)] = A(2); RET(0, 3); }
void dv_GetLightEnable(FnvCpu& s) { M32(A(2)) = D(s)->light_enable[A(1)]; RET(0, 3); }
// user clip planes are stored, not applied by the renderers: say once when a game first sets or enables one
void dv_SetClipPlane(FnvCpu& s)
{
    static std::atomic<bool> said{false};
    if (!said.exchange(true)) { char b[96]; snprintf(b, sizeof b, "[d3d9] SetClipPlane %u first called (clip planes are not applied)\n", A(1)); fnv_host_log(b); }
    if (A(1) < 6) memcpy(D(s)->clip[A(1)], gbuf(A(2)), 16);
    RET(0, 3);
}
void dv_GetClipPlane(FnvCpu& s) { if (A(1) < 6) memcpy(gbuf(A(2)), D(s)->clip[A(1)], 16); RET(0, 3); }
void dv_SetRenderState(FnvCpu& s)
{
    Device* d = D(s);
    uint32_t st = A(1);
    if (st < 256)
    {
        if (st == 152 && A(2))                         // D3DRS_CLIPPLANEENABLE
        {
            static std::atomic<bool> said{false};
            if (!said.exchange(true)) { char b[96]; snprintf(b, sizeof b, "[d3d9] clip planes enabled (mask %x): not applied\n", A(2)); fnv_host_log(b); }
        }
        if (d->rs[st] != A(2) || true) emit(OP_RENDER_STATE, {st, A(2)});
        d->rs[st] = A(2);
    }
    RET(0, 3);
}
void dv_GetRenderState(FnvCpu& s) { Device* d = D(s); M32(A(2)) = A(1) < 256 ? d->rs[A(1)] : 0; RET(0, 3); }
uint32_t new_block(Device* d)
{
    static ComClass* c = com_class("IDirect3DStateBlock9", {
        {"GetDevice", any_GetDevice}, {"Capture", sb_ok}, {"Apply", sb_ok}});
    Block* b = new Block{0, d};
    b->obj = com_new(c, b);
    return b->obj;
}
void dv_CreateStateBlock(FnvCpu& s) { M32(A(2)) = new_block(D(s)); RET(0, 3); }
void dv_BeginStateBlock(FnvCpu& s) { D(s)->recording = true; RET(0, 1); }
void dv_EndStateBlock(FnvCpu& s) { D(s)->recording = false; M32(A(1)) = new_block(D(s)); RET(0, 2); }
void dv_SetClipStatus(FnvCpu& s) { RET(0, 2); }
void dv_GetClipStatus(FnvCpu& s) { memset(gbuf(A(1)), 0, 24); RET(0, 2); }
uint32_t stage_index(uint32_t st) { return st >= 257 && st <= 260 ? 16 + (st - 257) : st < 16 ? st : 0xffffffffu; }
void dv_GetTexture(FnvCpu& s)
{
    Device* d = D(s);
    uint32_t i = stage_index(A(1));
    uint32_t o = i < 20 ? d->tex[i] : 0;
    M32(A(2)) = o;
    if (o) ++M32(o + 8);
    RET(0, 3);
}
void dv_SetTexture(FnvCpu& s)
{
    Device* d = D(s);
    uint32_t i = stage_index(A(1));
    if (i >= 20) RET(D3DERR_INVALIDCALL, 3);
    uint32_t o = A(2);
    if (o) ++M32(o + 8);
    if (d->tex[i]) { uint32_t old = d->tex[i]; if (!release(old)) { Tex* t = (Tex*)com_host(old); destroy_tex(t); } }
    d->tex[i] = o;
    const uint32_t id = o ? ((Tex*)com_host(o))->id : 0;
    if (g_d3d_dedup && d->sent_tex[i] == id) RET(0, 3);
    d->sent_tex[i] = id;
    emit(OP_SET_TEXTURE, {i, id});
    RET(0, 3);
}
void dv_GetTextureStageState(FnvCpu& s) { Device* d = D(s); M32(A(3)) = A(1) < 8 && A(2) < 33 ? d->tss[A(1)][A(2)] : 0; RET(0, 4); }
void dv_SetTextureStageState(FnvCpu& s)
{
    Device* d = D(s);
    if (A(1) < 8 && A(2) < 33) { d->tss[A(1)][A(2)] = A(3); emit(OP_TEX_STAGE_STATE, {A(1), A(2), A(3)}); }
    RET(0, 4);
}
void dv_GetSamplerState(FnvCpu& s) { Device* d = D(s); uint32_t i = stage_index(A(1)); M32(A(3)) = i < 20 && A(2) < 14 ? d->ss[i][A(2)] : 0; RET(0, 4); }
void dv_SetSamplerState(FnvCpu& s)
{
    Device* d = D(s);
    uint32_t i = stage_index(A(1));
    if (i < 20 && A(2) < 14)
    {
        d->ss[i][A(2)] = A(3);
        if (!g_d3d_dedup || d->sent_ss[i][A(2)] != A(3)) { d->sent_ss[i][A(2)] = A(3); emit(OP_SAMPLER_STATE, {i, A(2), A(3)}); }
    }
    RET(0, 4);
}
void dv_ValidateDevice(FnvCpu& s) { if (A(1)) M32(A(1)) = 1; RET(0, 2); }
void dv_ok3(FnvCpu& s) { RET(0, 3); }
void dv_ok2(FnvCpu& s) { RET(0, 2); }
void dv_zero1(FnvCpu& s) { RET(0, 1); }
void dv_SetScissorRect(FnvCpu& s)
{
    Device* d = D(s);
    memcpy(d->scissor, gbuf(A(1)), 16);
    emit(OP_SCISSOR, {d->scissor[0], d->scissor[1], d->scissor[2], d->scissor[3]});
    RET(0, 2);
}
void dv_GetScissorRect(FnvCpu& s) { memcpy(gbuf(A(1)), D(s)->scissor, 16); RET(0, 2); }
uint32_t prim_vertices(uint32_t type, uint32_t count)
{
    switch (type)
    {
    case 1: return count;                // point list
    case 2: return count * 2;            // line list
    case 3: return count + 1;            // line strip
    case 4: return count * 3;            // triangle list
    case 5: case 6: return count + 2;    // strip, fan
    default: return 0;
    }
}
// FNV_BATCH_STATS=1: how far draw-call batching could go (diagnosis). Per indexed draw two keys from the device state:
// the state key (shaders, declaration, textures of stages 0-7, the render states that change how a draw blends,
// tests or culls) and the mesh key (state key + vertex/index buffers, offsets, strides and the draw's range). Draws
// that share a mesh key differ only in shader constants (instancing could merge them); draws that share a state key
// could be merged into shared buffers by pre-transforming them. Logged every 300 frames: per-frame averages of draws
// and distinct keys (all draws, and the opaque ones: no alpha blending), plus the share of draws in groups of >= 4.
const bool g_batch_stats = getenv("FNV_BATCH_STATS") && atoi(getenv("FNV_BATCH_STATS"));
std::unordered_map<uint64_t, uint32_t> g_bk_state, g_bk_mesh, g_bk_state_op, g_bk_mesh_op, g_bk_real;
uint64_t g_bs_draws, g_bs_opaque, g_bs_state, g_bs_mesh, g_bs_state_op, g_bs_mesh_op, g_bs_g4_state, g_bs_g4_mesh, g_bs_frames;
uint64_t g_bs_static, g_bs_real, g_bs_g4_real, g_bs_g8_real;
static uint64_t fnv1a(uint64_t h, uint32_t v) { for (int i = 0; i < 4; ++i) { h ^= (v >> (i * 8)) & 0xff; h *= 1099511628211ull; } return h; }
void batch_stat(Device* d, uint32_t type, int32_t base, uint32_t minidx, uint32_t nverts, uint32_t start, uint32_t prims)
{
    static const int kRs[] = {7, 14, 15, 19, 20, 22, 23, 24, 25, 27, 52, 168, 171};   // Z, ZWRITE, ATEST, blend, cull, ZFUNC, AREF, AFUNC, ABLEND, STENCIL, COLORWRITE, SEPARATEALPHA
    uint64_t h = 1469598103934665603ull;
    h = fnv1a(h, d->vs); h = fnv1a(h, d->ps); h = fnv1a(h, d->decl); h = fnv1a(h, d->fvf); h = fnv1a(h, type);
    for (int i = 0; i < 8; ++i) h = fnv1a(h, d->tex[i]);
    for (int r : kRs) h = fnv1a(h, d->rs[r]);
    uint64_t m = h;
    for (int i = 0; i < 3; ++i) { m = fnv1a(m, d->stream[i]); m = fnv1a(m, d->stream_off[i]); m = fnv1a(m, d->stream_stride[i]); }
    m = fnv1a(m, d->ib); m = fnv1a(m, (uint32_t)base); m = fnv1a(m, minidx); m = fnv1a(m, nverts); m = fnv1a(m, start); m = fnv1a(m, prims);
    const bool opaque = !d->rs[27];
    ++g_bs_draws; ++g_bk_state[h]; ++g_bk_mesh[m];
    if (opaque) { ++g_bs_opaque; ++g_bk_state_op[h]; ++g_bk_mesh_op[m]; }
    // realistic: opaque, static (no skinning in the declaration), equal pixel-shader constants c0-c31
    const Decl* dc = d->decl ? (const Decl*)com_host(d->decl) : nullptr;
    if (opaque && dc && !dc->skinned)
    {
        uint64_t r = h;
        const uint32_t* pc = (const uint32_t*)d->psf;
        for (int i = 0; i < 32 * 4; ++i) r = fnv1a(r, pc[i]);
        ++g_bs_static; ++g_bk_real[r];
    }
}
// FNV_BATCH_SIM=1: the ceiling of draw batching (diagnosis; the picture is wrong). Of all opaque static indexed draws
// with the same realistic key (state + pixel constants c0-c31) in a frame only the first is sent; the rest are dropped,
// as if a perfect batcher had merged them into it (overstated: their GPU work goes too).
const bool g_batch_sim = getenv("FNV_BATCH_SIM") && atoi(getenv("FNV_BATCH_SIM"));
std::unordered_set<uint64_t> g_sim_seen;
uint64_t g_sim_dropped, g_sim_frames;
bool batch_skip(Device* d, uint32_t type)
{
    if (d->rs[27]) return false;
    const Decl* dc = d->decl ? (const Decl*)com_host(d->decl) : nullptr;
    if (!dc || dc->skinned) return false;
    static const int kRs[] = {7, 14, 15, 19, 20, 22, 23, 24, 25, 27, 52, 168, 171};
    uint64_t h = 1469598103934665603ull;
    h = fnv1a(h, d->vs); h = fnv1a(h, d->ps); h = fnv1a(h, d->decl); h = fnv1a(h, d->fvf); h = fnv1a(h, type);
    for (int i = 0; i < 8; ++i) h = fnv1a(h, d->tex[i]);
    for (int r : kRs) h = fnv1a(h, d->rs[r]);
    const uint32_t* pc = (const uint32_t*)d->psf;
    for (int i = 0; i < 32 * 4; ++i) h = fnv1a(h, pc[i]);
    if (g_sim_seen.insert(h).second) return false;
    ++g_sim_dropped;
    return true;
}
void batch_frame()
{
    if (g_batch_sim)
    {
        g_sim_seen.clear();
        if (++g_sim_frames == 300)
        {
            char b[96];
            snprintf(b, sizeof b, "[batch] sim: %.0f draws dropped per frame\n", g_sim_dropped / 300.0);
            fnv_host_log(b);
            g_sim_dropped = g_sim_frames = 0;
        }
    }
    if (!g_batch_stats) return;
    g_bs_state += g_bk_state.size(); g_bs_mesh += g_bk_mesh.size(); g_bs_state_op += g_bk_state_op.size(); g_bs_mesh_op += g_bk_mesh_op.size();
    for (auto& e : g_bk_state_op) if (e.second >= 4) g_bs_g4_state += e.second;
    for (auto& e : g_bk_mesh_op) if (e.second >= 4) g_bs_g4_mesh += e.second;
    g_bs_real += g_bk_real.size();
    for (auto& e : g_bk_real) { if (e.second >= 4) g_bs_g4_real += e.second; if (e.second >= 8) g_bs_g8_real += e.second; }
    g_bk_real.clear();
    g_bk_state.clear(); g_bk_mesh.clear(); g_bk_state_op.clear(); g_bk_mesh_op.clear();
    if (++g_bs_frames == 300)
    {
        char b[400];
        double f = (double)g_bs_frames;
        snprintf(b, sizeof b, "[batch] per frame: %.0f indexed draws (%.0f opaque); distinct state keys %.0f (opaque %.0f), mesh keys %.0f (opaque %.0f); "
                 "opaque draws in groups of >= 4: same state %.0f, same mesh %.0f\n",
                 g_bs_draws / f, g_bs_opaque / f, g_bs_state / f, g_bs_state_op / f, g_bs_mesh / f, g_bs_mesh_op / f, g_bs_g4_state / f, g_bs_g4_mesh / f);
        fnv_host_log(b);
        snprintf(b, sizeof b, "[batch] realistic: %.0f opaque static draws, %.0f distinct (state + pixel constants); in groups of >= 4: %.0f, >= 8: %.0f\n",
                 g_bs_static / f, g_bs_real / f, g_bs_g4_real / f, g_bs_g8_real / f);
        fnv_host_log(b);
        g_bs_static = g_bs_real = g_bs_g4_real = g_bs_g8_real = 0;
        g_bs_draws = g_bs_opaque = g_bs_state = g_bs_mesh = g_bs_state_op = g_bs_mesh_op = g_bs_g4_state = g_bs_g4_mesh = g_bs_frames = 0;
    }
}
void ps_stat(Device* d)
{
    const std::string* n = d->ps ? ((Shader*)com_host(d->ps))->name : nullptr;
    static const std::string none = "(none)", unnamed = "(unnamed)";
    ++g_ps_draws[!d->ps ? none : n ? *n : unnamed];
}
void count_draw(uint32_t prims)
{
    ++g_ds_run;
    __atomic_add_fetch(&g_draw_stats[0], 1u, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_draw_stats[1], prims, __ATOMIC_RELAXED);
}
// OP_TEX_NEED (pal_d3d9.h): the hook sets g_tex_need for a pass; every draw sends it when it differs from what the
// renderer has, so draws outside passes go back to 0 (unknown)
uint32_t g_tex_need = 0, g_tex_need_sent = 0;
inline void sync_tex_need() { if (g_tex_need != g_tex_need_sent) { emit(OP_TEX_NEED, {g_tex_need}); g_tex_need_sent = g_tex_need; } }
// ---- decimated draws (FNV_DECIMATE=<pixels>; off by default) ---------------------------------------------------------
// A renderer-side LOD for static indexed meshes. The first draw of a mesh (index range + vertex range of static
// buffers, >= FNV_DECIMATE_MIN triangles) reads its indices and positions back from the renderer (OP_READ_BUFFER, in
// ring order, no wait); a worker thread simplifies the triangles with meshoptimizer (positions only, open borders
// locked so neighbouring pieces do not crack) to ~1/2, 1/4 and 1/8 of the triangles and records each level's error
// relative to the mesh size. The levels go into one index buffer of their own (same index values, so the draw's base
// vertex and vertex range still apply). A later draw of the mesh uses the coarsest level whose error, times the
// object's projected diameter (the OP_TEX_NEED hook's sphere), is at most FNV_DECIMATE pixels; strips come back as
// lists. Draws with an unknown size, dynamic buffers, instancing or position formats other than float3/4 are untouched.
// FNV_DECIMATE_FORCE=<level 1-3>: that level everywhere (an A/B ceiling, ignores the size).
float g_obj_px = 0.f;                       // pal_d3d9_tex_need: the current object's projected diameter, world pixels
const float g_dec_px = [] { const char* e = getenv("FNV_DECIMATE"); return e ? (float)atof(e) : 0.f; }();
const int g_dec_force = [] { const char* e = getenv("FNV_DECIMATE_FORCE"); return e ? atoi(e) : 0; }();
const uint32_t g_dec_min = [] { const char* e = getenv("FNV_DECIMATE_MIN"); return e ? (uint32_t)atoi(e) : 96u; }();
#ifdef FNV_MESHOPT
struct DecKey
{
    uint32_t ib, ibver, vb, vbver, type, base, minidx, nverts, start, prims, voff, stride;
    bool operator==(const DecKey& o) const { return !memcmp(this, &o, sizeof *this); }
};
struct DecKeyHash { size_t operator()(const DecKey& k) const { uint64_t h = 1469598103934665603ull; const uint32_t* p = &k.ib;
    for (size_t i = 0; i < sizeof k / 4; ++i) h = (h ^ p[i]) * 1099511628211ull; return (size_t)h; } };
struct DecEntry
{
    uint8_t state = 0;                      // 0 reading back, 1 simplifying, 2 ready, 3 nothing useful
    uint32_t seq = 0, stage = 0, ibytes = 0, isz = 2, posoff = 0, posfmt = 2;
    uint32_t buf = 0;                       // the levels' index buffer
    uint32_t lstart[3] = {}, lprims[3] = {}; float lerr[3] = {}; uint32_t levels = 0;
};
struct DecJob { DecKey k; std::vector<uint8_t> data; uint32_t ibytes, isz, posoff, posfmt; };
struct DecResult { DecKey k; std::vector<uint8_t> idx; uint32_t isz, levels, lstart[3], lprims[3]; float lerr[3]; };
std::unordered_map<DecKey, DecEntry, DecKeyHash> g_dec;
std::unordered_map<uint32_t, std::vector<DecKey>> g_dec_by_buf;
std::vector<DecKey> g_dec_pending;           // reading back
std::mutex g_dec_mx; std::condition_variable g_dec_cv;
std::deque<DecJob> g_dec_jobs; std::vector<DecResult> g_dec_done;
uint32_t g_dec_rb_frame = 0;                 // read-backs started this frame (capped)
uint64_t g_dec_st[6];                        // draws: decimated, full (size), full (not ready); meshes ready, useless; tris saved
bool g_dec_ib_swapped = false;               // the renderer's index buffer may be one of ours

static inline float half_to_float(uint16_t h)
{
    uint32_t s = (h & 0x8000u) << 16, e = (h >> 10) & 31, m = h & 1023, f;
    if (!e) { if (!m) f = s; else { e = 113; while (!(m & 1024)) { m <<= 1; --e; } f = s | (e << 23) | ((m & 1023) << 13); } }
    else if (e == 31) f = s | 0x7f800000u | (m << 13);
    else f = s | ((e + 112) << 23) | (m << 13);
    float r; memcpy(&r, &f, 4); return r;
}
void dec_worker()
{
    for (;;)
    {
        DecJob j;
        {
            std::unique_lock<std::mutex> lk(g_dec_mx);
            g_dec_cv.wait(lk, [] { return !g_dec_jobs.empty(); });
            j = std::move(g_dec_jobs.front()); g_dec_jobs.pop_front();
        }
        const DecKey& k = j.k;
        // triangles as a list of local vertex numbers (index - minidx)
        const uint32_t nidx = k.type == 5 ? k.prims + 2 : k.prims * 3;
        auto idx_at = [&](uint32_t i) -> uint32_t { return j.isz == 4 ? ((const uint32_t*)j.data.data())[i] : ((const uint16_t*)j.data.data())[i]; };
        std::vector<uint32_t> tri; tri.reserve(k.prims * 3);
        bool bad = false;
        for (uint32_t t = 0; t < k.prims && !bad; ++t)
        {
            uint32_t a, b, c;
            if (k.type == 5) { a = idx_at(t); b = idx_at(t + 1); c = idx_at(t + 2); if (t & 1) std::swap(a, b); }
            else { a = idx_at(t * 3); b = idx_at(t * 3 + 1); c = idx_at(t * 3 + 2); }
            if (a == b || b == c || a == c) continue;               // strip joins
            if (a < k.minidx || b < k.minidx || c < k.minidx) { bad = true; break; }
            a -= k.minidx; b -= k.minidx; c -= k.minidx;
            if (a >= k.nverts || b >= k.nverts || c >= k.nverts) { bad = true; break; }
            tri.push_back(a); tri.push_back(b); tri.push_back(c);
        }
        (void)nidx;
        std::vector<float> pos((size_t)k.nverts * 3);
        const uint8_t* vb = j.data.data() + ((j.ibytes + 3) & ~3u);
        for (uint32_t v = 0; v < k.nverts; ++v)
        {
            const uint8_t* p = vb + (size_t)v * k.stride + j.posoff;
            if (j.posfmt == 16) { uint16_t h[3]; memcpy(h, p, 6); for (int c = 0; c < 3; ++c) pos[v * 3 + c] = half_to_float(h[c]); }
            else memcpy(&pos[v * 3], p, 12);
            for (int c = 0; c < 3; ++c) if (!std::isfinite(pos[v * 3 + c]) || fabsf(pos[v * 3 + c]) > 1e7f) bad = true;
        }
        DecResult r; r.k = k; r.isz = j.isz; r.levels = 0;
        if (!bad && tri.size() >= 3 * 32)
        {
            std::vector<uint32_t> out(tri.size());
            static const float frac[3] = {0.5f, 0.25f, 0.125f};
            size_t prev = tri.size();
            for (int l = 0; l < 3; ++l)
            {
                float err = 0.f;
                size_t target = (size_t)(tri.size() * frac[l]) / 3 * 3;
                size_t n = meshopt_simplify(out.data(), tri.data(), tri.size(), pos.data(), k.nverts, 12, target, 1.f,
                                            meshopt_SimplifyLockBorder, &err);
                if (n < 3 || n * 10 > prev * 9) break;          // < 10% fewer than the level before: stop
                r.lstart[r.levels] = (uint32_t)(r.idx.size() / j.isz);
                r.lprims[r.levels] = (uint32_t)(n / 3);
                r.lerr[r.levels] = err;
                for (size_t i = 0; i < n; ++i)
                {
                    uint32_t v = out[i] + k.minidx;
                    if (j.isz == 4) r.idx.insert(r.idx.end(), (uint8_t*)&v, (uint8_t*)&v + 4);
                    else { uint16_t v16 = (uint16_t)v; r.idx.insert(r.idx.end(), (uint8_t*)&v16, (uint8_t*)&v16 + 2); }
                }
                ++r.levels; prev = n;
            }
        }
        std::lock_guard<std::mutex> lk(g_dec_mx);
        g_dec_done.push_back(std::move(r));
    }
}
// position element of stream 0: offset and type (2 FLOAT3, 3 FLOAT4, 16 FLOAT16_4); false = not usable
bool dec_position(Device* d, uint32_t* off, uint32_t* fmt)
{
    if (d->decl)
    {
        const Decl* dc = (const Decl*)com_host(d->decl);
        for (uint32_t i = 0; i < dc->count; ++i)
        {
            const uint32_t e = dc->mem + i * 8;
            if (M8(e + 6) == 0 && M8(e + 7) == 0)                        // POSITION0
            {
                if (M16(e) != 0) return false;
                uint32_t t = M8(e + 4);
                if (t != 2 && t != 3 && t != 16) return false;
                *off = M16(e + 2); *fmt = t == 16 ? 16 : 2; return true;
            }
        }
        return false;
    }
    if ((d->fvf & 0xe) != 0x2) return false;                            // D3DFVF_XYZ (not XYZRHW, not with weights)
    *off = 0; *fmt = 2; return true;
}
void dec_forget(uint32_t id)
{
    if (!g_dec_px && !g_dec_force) return;
    auto it = g_dec_by_buf.find(id);
    if (it == g_dec_by_buf.end()) return;
    for (const DecKey& k : it->second)
    {
        auto e = g_dec.find(k);
        if (e == g_dec.end()) continue;
        if (e->second.state == 0) continue;                             // read-back in flight: frame() frees it
        if (e->second.buf) emit(OP_DESTROY, {e->second.buf});
        g_dec.erase(e);
    }
    g_dec_by_buf.erase(it);
}
// once per Present: finished read-backs to the worker, finished simplifications to the renderer
void dec_frame()
{
    if (!g_dec_px && !g_dec_force) return;
    g_dec_rb_frame = 0;
    const uint32_t done = g_pal_readback_done.load(std::memory_order_acquire);
    for (size_t i = 0; i < g_dec_pending.size();)
    {
        auto e = g_dec.find(g_dec_pending[i]);
        if (e == g_dec.end()) { g_dec_pending[i] = g_dec_pending.back(); g_dec_pending.pop_back(); continue; }
        DecEntry& d = e->second;
        if ((int32_t)(done - d.seq) < 0) { ++i; continue; }
        const DecKey& k = e->first;
        DecJob j{k, {}, d.ibytes, d.isz, d.posoff, d.posfmt};
        const uint32_t vbytes = k.nverts * k.stride;
        j.data.assign((const uint8_t*)(uintptr_t)d.stage, (const uint8_t*)(uintptr_t)d.stage + ((d.ibytes + 3) & ~3u) + vbytes);
        low_free((void*)(uintptr_t)d.stage); d.stage = 0;
        const bool alive = g_dec_by_buf.count(k.ib) && g_dec_by_buf.count(k.vb);
        if (alive) { d.state = 1; std::lock_guard<std::mutex> lk(g_dec_mx); g_dec_jobs.push_back(std::move(j)); g_dec_cv.notify_one(); }
        else g_dec.erase(e);
        g_dec_pending[i] = g_dec_pending.back(); g_dec_pending.pop_back();
    }
    std::vector<DecResult> res;
    { std::lock_guard<std::mutex> lk(g_dec_mx); res.swap(g_dec_done); }
    for (DecResult& r : res)
    {
        auto e = g_dec.find(r.k);
        if (e == g_dec.end()) continue;                                 // released meanwhile
        DecEntry& d = e->second;
        if (!r.levels) { d.state = 3; ++g_dec_st[4]; continue; }
        d.buf = g_next_id.fetch_add(1);
        const uint32_t bytes = (uint32_t)r.idx.size();
        emit(OP_CREATE_BUFFER, {d.buf, bytes, r.isz == 4 ? 2u : 1u, 0x8u});
        emit(OP_UPLOAD_BUFFER, {d.buf, 0, bytes}, r.idx.data(), bytes);
        d.levels = r.levels;
        for (uint32_t l = 0; l < r.levels; ++l) { d.lstart[l] = r.lstart[l]; d.lprims[l] = r.lprims[l]; d.lerr[l] = r.lerr[l]; }
        d.state = 2; ++g_dec_st[3];
    }
    static uint32_t n;
    if (++n % 300 == 0)
    {
        char m[256];
        snprintf(m, sizeof m, "[dec] per 300 frames: %llu draws decimated, %llu full (size), %llu full (not ready); meshes %llu ready, %llu not reducible, %zu known; %llu triangles saved\n",
                 (unsigned long long)g_dec_st[0], (unsigned long long)g_dec_st[1], (unsigned long long)g_dec_st[2],
                 (unsigned long long)g_dec_st[3], (unsigned long long)g_dec_st[4], g_dec.size(), (unsigned long long)g_dec_st[5]);
        fnv_host_log(m);
        g_dec_st[0] = g_dec_st[1] = g_dec_st[2] = g_dec_st[5] = 0;
    }
}
// true: the draw went out decimated
bool dec_draw(Device* d, uint32_t type, uint32_t base, uint32_t minidx, uint32_t nverts, uint32_t start, uint32_t prims)
{
    if ((type != 4 && type != 5) || prims < g_dec_min || !d->ib || !d->stream[0] || (d->stream_freq[0] & 0xc0000000u)) return false;
    Buf* ib = (Buf*)com_host(d->ib);
    Buf* vb = (Buf*)com_host(d->stream[0]);
    if ((ib->usage | vb->usage) & 0x200) return false;                  // dynamic
    if (!g_pal_buf_readback) return false;
    if (!g_dec_force && !(g_obj_px > 0.f)) return false;               // size unknown
    DecKey k{ib->id, ib->ver, vb->id, vb->ver, type, base, minidx, nverts, start, prims, d->stream_off[0], d->stream_stride[0]};
    auto it = g_dec.find(k);
    if (it == g_dec.end())
    {
        static std::once_flag once;
        std::call_once(once, [] { std::thread(dec_worker).detach(); });
        uint32_t posoff, posfmt;
        const uint32_t isz = ib->kind == 2 ? 4 : 2, nidx = type == 5 ? prims + 2 : prims * 3, ibytes = nidx * isz;
        const uint64_t voff = (uint64_t)d->stream_off[0] + (uint64_t)(base + minidx) * k.stride, vbytes = (uint64_t)nverts * k.stride;
        DecEntry e;
        if (!k.stride || !dec_position(d, &posoff, &posfmt) || posoff + (posfmt == 16 ? 6 : 12) > k.stride ||
            (uint64_t)start * isz + ibytes > ib->size || voff + vbytes > vb->size || nverts > 65535 * 4)
        { e.state = 3; g_dec.emplace(k, e); g_dec_by_buf[ib->id].push_back(k); g_dec_by_buf[vb->id].push_back(k); return false; }
        if (g_dec_rb_frame >= 16) { ++g_dec_st[2]; return false; }      // a few new meshes per frame
        ++g_dec_rb_frame;
        e.ibytes = ibytes; e.isz = isz; e.posoff = posoff; e.posfmt = posfmt;
        e.stage = low_u32(low_calloc(1, ((ibytes + 3) & ~3u) + vbytes));   // zeros if a read-back has nothing
        emit(OP_READ_BUFFER, {ib->id, start * isz, ibytes, e.stage, ++g_rb_seq});
        e.seq = ++g_rb_seq;
        emit(OP_READ_BUFFER, {vb->id, (uint32_t)voff, (uint32_t)vbytes, e.stage + ((ibytes + 3) & ~3u), e.seq});
        g_dec.emplace(k, e); g_dec_by_buf[ib->id].push_back(k); g_dec_by_buf[vb->id].push_back(k); g_dec_pending.push_back(k);
        ++g_dec_st[2];
        return false;
    }
    DecEntry& e = it->second;
    if (e.state != 2) { if (e.state < 2) ++g_dec_st[2]; return false; }
    int l = -1;
    if (g_dec_force) l = std::min<int>(g_dec_force, (int)e.levels) - 1;
    else for (int i = (int)e.levels - 1; i >= 0; --i) if (e.lerr[i] * g_obj_px <= g_dec_px) { l = i; break; }
    if (l < 0) { ++g_dec_st[1]; return false; }
    emit(OP_SET_INDICES, {e.buf});
    d->sent_ib = e.buf; g_dec_ib_swapped = true;
    count_draw(e.lprims[l]);
    emit(OP_DRAW_INDEXED, {4, base, minidx, nverts, e.lstart[l], e.lprims[l]});
    ++g_dec_st[0]; g_dec_st[5] += prims - e.lprims[l];
    return true;
}
// a full draw after a decimated one: the game's index buffer back
inline void dec_restore_ib(Device* d)
{
    if (!g_dec_ib_swapped) return;
    const uint32_t id = d->ib ? ((Buf*)com_host(d->ib))->id : 0;
    if (d->sent_ib != id) { emit(OP_SET_INDICES, {id}); d->sent_ib = id; }
    g_dec_ib_swapped = false;
}
#else
void dec_forget(uint32_t) {}
void dec_frame() {}
inline bool dec_draw(Device*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) { return false; }
inline void dec_restore_ib(Device*) {}
#endif

void sha1(const uint8_t* p, uint32_t n, uint32_t out[5]);
// the renderer id a pixel shader binds as: the game's, its capped twin (Interior Lighting Fast in an interior), or with
// Specular Off its no-specular twin (capped too when Fast applies; created here on first use: emit is in command order)
bool ps_trivial(const std::string* name);
static uint32_t create_twin(const std::vector<uint32_t>& t, uint32_t flags = 0)
{
    const uint32_t id = g_next_id.fetch_add(1), an = (uint32_t)t.size();
    uint32_t ah[5];
    sha1((const uint8_t*)t.data(), an * 4, ah);
    emit(OP_CREATE_SHADER, {id, 1u | flags, ah[0], ah[1], ah[2], ah[3], ah[4], an * 4}, t.data(), an * 4);
    return id;
}
static uint32_t ps_bind_id(Shader* sh, bool create)
{
    const bool cap = sh->alt && g_pal_lightcap_on;
#ifdef FNV_GAME_TES5
    if (g_pal_spec_off)
    {
        if (cap && sh->nscap_tok) { if (!sh->nscap && create) sh->nscap = create_twin(*sh->nscap_tok, sh->twin_flags); if (sh->nscap) return sh->nscap; }
        else if (!cap && sh->ns_tok) { if (!sh->ns && create) sh->ns = create_twin(*sh->ns_tok, sh->twin_flags); if (sh->ns) return sh->ns; }
    }
#endif
    return cap ? sh->alt : sh->id;
}

#ifdef FNV_GAME_TES5
// Smarter Interior Lighting Fast (FNV_LC_SELECT, default on; 2026-12-30, user): a capped twin reads only the first
// 2 entries of PointLightPosition (c0..cN-1: model-space xyz, radius w) and PointLightColor (cN..c2N-1) of the game's
// N-light variant, and the game's list order is not by importance (Helgen Keep: a torch dropped; Dragonsreach: the bare
// floor, one big mesh, lost the light that lights it). Per draw, the non-shadowed lights are scored by brightness x
// falloff (1 - (d/r)^2) at the mesh's model-space bounding box (from the vertices the draw uses, cached per buffer
// version), and the best take slots S..cap-1 (the S shadowed lights keep theirs: their shadow-mask channels) for this
// draw only; the game's values are sent again after it. Skinned meshes (bone-space positions) keep the game's order.
// FNV_LC_LOG=1: one line per 500 swaps.
namespace lcsel
{
static const bool on = !(getenv("FNV_LC_SELECT") && !atoi(getenv("FNV_LC_SELECT")));
static const bool log = getenv("FNV_LC_LOG") != nullptr;
struct Box { float lo[3], hi[3]; bool ok; };
static std::unordered_map<uint64_t, Box> boxes;
static uint64_t n_draws = 0, n_swaps = 0, n_nobox = 0;
static float h2f(uint16_t h)
{
    const uint32_t sgn = (h & 0x8000u) << 16, e = (h >> 10) & 31, m = h & 1023;
    uint32_t f;
    if (e == 0) { if (!m) f = sgn; else { float v = std::ldexp((float)m, -24); return sgn ? -v : v; } }
    else if (e == 31) f = sgn | 0x7f800000u | (m << 13);
    else f = sgn | ((e + 112) << 23) | (m << 13);
    float r; memcpy(&r, &f, 4); return r;
}
static const Box* box(Device* d, uint32_t first, uint32_t count)
{
    if (!d->decl || !count || count > 200000) return nullptr;
    const Decl* dc = (const Decl*)com_host(d->decl);
    if (dc->skinned) return nullptr;
    int el = -1;
    for (uint32_t i = 0; i < dc->count; ++i) if (M8(dc->mem + i * 8 + 6) == 0 && M8(dc->mem + i * 8 + 7) == 0) { el = (int)i; break; }
    if (el < 0) return nullptr;
    const uint32_t st = M16(dc->mem + el * 8), off = M16(dc->mem + el * 8 + 2), ty = M8(dc->mem + el * 8 + 4);
    if (st >= 16 || !d->stream[st] || (ty != 2 && ty != 3 && ty != 16)) return nullptr;
    const Buf* b = (const Buf*)com_host(d->stream[st]);
    const uint32_t stride = d->stream_stride[st], base = d->stream_off[st] + first * stride + off;
    const uint64_t key = ((uint64_t)b->id << 40) ^ ((uint64_t)b->ver << 28) ^ ((uint64_t)base << 4) ^ ((uint64_t)count << 20) ^ stride;
    auto it = boxes.find(key);
    if (it != boxes.end()) return it->second.ok ? &it->second : nullptr;
    Box x{{1e30f, 1e30f, 1e30f}, {-1e30f, -1e30f, -1e30f}, false};
    if (!b->mem)
    {   // dropped buffer: the box stored at its last Unlock for this vertex size (float3 position at offset 0 only)
        if (ty == 16 || off || stride < 12 || stride > 128 || (stride & 3)) return nullptr;
        std::lock_guard<std::mutex> lk(g_lc_bufbox_mu);
        auto bi = g_lc_bufbox.find(b->id);
        if (bi == g_lc_bufbox.end()) return nullptr;
        const LcBox& q = bi->second[(stride - 12) / 4];
        static Box tmp; memcpy(tmp.lo, q.lo, 12); memcpy(tmp.hi, q.hi, 12);
        tmp.ok = std::isfinite(tmp.lo[0]) && std::isfinite(tmp.hi[0]) && tmp.hi[0] >= tmp.lo[0] && tmp.hi[0] - tmp.lo[0] < 1e6f;
        return tmp.ok ? &tmp : nullptr;
    }
    if (stride && b->mem && base + (uint64_t)(count - 1) * stride + (ty == 16 ? 6 : 12) <= b->size)
    {
        for (uint32_t i = 0; i < count; ++i)
        {
            const uint32_t a = b->mem + base + i * stride;
            float v[3];
            if (ty == 16) for (int k = 0; k < 3; ++k) v[k] = h2f(M16(a + 2 * k));
            else for (int k = 0; k < 3; ++k) { uint32_t u = M32(a + 4 * k); memcpy(&v[k], &u, 4); }
            for (int k = 0; k < 3; ++k) { x.lo[k] = std::min(x.lo[k], v[k]); x.hi[k] = std::max(x.hi[k], v[k]); }
        }
        x.ok = std::isfinite(x.lo[0]) && x.hi[0] >= x.lo[0];
    }
    if (boxes.size() > 200000) boxes.clear();
    auto& r = boxes[key] = x;
    return r.ok ? &r : nullptr;
}
// before a draw: returns true when slots were swapped (restore() after the draw)
static bool apply(Device* d, uint32_t first, uint32_t count)
{
    if (!on || !d->ps) return false;
    const Shader* sh = (const Shader*)com_host(d->ps);
    const uint32_t N = sh->lc_n, S = sh->lc_s, cap = g_lc_cap;
    if (N <= cap || S >= cap || !(getenv("FNV_PS_LIGHTCAP") || (sh->alt && g_pal_lightcap_on))) return false;
    ++n_draws;
    const Box* bx = box(d, first, count);
    if (!bx) { ++n_nobox; return false; }
    float sc[8] = {};
    for (uint32_t i = S; i < N; ++i)
    {
        const float* p = d->psf + i * 4; const float* c = d->psf + (N + i) * 4;
        float dd = 0;
        for (int k = 0; k < 3; ++k) { const float q = p[k] < bx->lo[k] ? bx->lo[k] - p[k] : p[k] > bx->hi[k] ? p[k] - bx->hi[k] : 0.f; dd += q * q; }
        const float r2 = p[3] * p[3];
        const float att = r2 > 0 ? std::max(0.f, 1.f - dd / r2) : 0.f;
        sc[i] = att * (0.2126f * std::fabs(c[0]) + 0.7152f * std::fabs(c[1]) + 0.0722f * std::fabs(c[2]));
    }
    uint32_t order[8]; for (uint32_t i = 0; i < N; ++i) order[i] = i;
    std::stable_sort(order + S, order + N, [&](uint32_t a, uint32_t b) { return sc[a] > sc[b]; });
    bool same = true;
    for (uint32_t i = S; i < cap; ++i) if (order[i] != i) same = false;
    if (same) return false;
    ++n_swaps;
    float pos[8 * 4], col[8 * 4];
    for (uint32_t i = S; i < cap; ++i) { memcpy(pos + i * 4, d->psf + order[i] * 4, 16); memcpy(col + i * 4, d->psf + (N + order[i]) * 4, 16); }
    emit(OP_SHADER_CONST, {1u, S, cap - S}, pos + S * 4, (cap - S) * 16);
    emit(OP_SHADER_CONST, {1u, N + S, cap - S}, col + S * 4, (cap - S) * 16);
    if (log && n_swaps % 500 == 1)
    {
        char b[400]; int o = snprintf(b, sizeof b, "[lcsel] %llu swaps / %llu capped draws (%llu without bounds); N %u S %u box %.0f %.0f %.0f .. %.0f %.0f %.0f; lights",
                                      (unsigned long long)n_swaps, (unsigned long long)n_draws, (unsigned long long)n_nobox, N, S, bx->lo[0], bx->lo[1], bx->lo[2], bx->hi[0], bx->hi[1], bx->hi[2]);
        for (uint32_t i = S; i < N && o < 380; ++i) { const float* p = d->psf + i * 4; o += snprintf(b + o, sizeof b - o, " [%u %.0f %.0f %.0f r%.0f s%.2f]", i, p[0], p[1], p[2], p[3], sc[i]); }
        snprintf(b + o, sizeof b - o, "\n"); fnv_host_log(b);
    }
    return true;
}
static void restore(Device* d)
{
    const Shader* sh = (const Shader*)com_host(d->ps);
    const uint32_t N = sh->lc_n, S = sh->lc_s, cap = g_lc_cap;
    emit(OP_SHADER_CONST, {1u, S, cap - S}, d->psf + S * 4, (cap - S) * 16);
    emit(OP_SHADER_CONST, {1u, N + S, cap - S}, d->psf + (N + S) * 4, (cap - S) * 16);
}
}
#endif
void dv_DrawPrimitive(FnvCpu& s) { if (g_pal_skip_draws || g_pal_skip_rt) { g_pal_dropped_rt += g_pal_skip_rt; RET(0, 4); return; } sync_tex_need(); if (g_ps_stats) ps_stat(D(s)); count_draw(A(3));
#ifdef FNV_GAME_TES5
    const bool lcs = lcsel::apply(D(s), A(2), 0);   // non-indexed: no bounds (count 0)
#endif
    emit(OP_DRAW, {A(1), A(2), A(3)});
#ifdef FNV_GAME_TES5
    if (lcs) lcsel::restore(D(s));
#endif
    RET(0, 4); }
// FNV_DRAW_BT=<texture ids>: the host call chain of the first draws into those render targets (symbolize offline)
static void draw_bt(Device* d)
{
    static const std::string want = getenv("FNV_DRAW_BT") ? std::string(",") + getenv("FNV_DRAW_BT") + "," : std::string();
    if (want.empty() || !d->rt[0]) return;
    uint32_t f, l, id = tex_id_of_surface(d->rt[0], &f, &l);
    if (want.find("," + std::to_string(id) + ",") == std::string::npos) return;
    static std::map<uint32_t, int> shown;
    if (shown[id]++ >= 6) return;
    void* bt[40];
    int nb = backtrace(bt, 40);
    std::string m = "[d3d9] draw into texture " + std::to_string(id) + ": host pcs";
    for (int k = 1; k < nb; ++k) { char h[24]; snprintf(h, sizeof h, " %p", bt[k]); m += h; }
    m += "\n";
    fnv_host_log(m.c_str());
}
void dv_DrawIndexedPrimitive(FnvCpu& s) { if (g_pal_skip_draws || g_pal_skip_rt) { g_pal_dropped_rt += g_pal_skip_rt; RET(0, 7); return; } draw_bt(D(s)); if (g_batch_sim && batch_skip(D(s), A(1))) { RET(0, 7); return; } sync_tex_need(); if (g_ps_stats) ps_stat(D(s)); if (g_batch_stats) batch_stat(D(s), A(1), A(2), A(3), A(4), A(5), A(6)); if ((g_dec_px || g_dec_force) && dec_draw(D(s), A(1), A(2), A(3), A(4), A(5), A(6))) { RET(0, 7); return; } dec_restore_ib(D(s)); count_draw(A(6));
#ifdef FNV_GAME_TES5
    const bool lcs = lcsel::apply(D(s), A(2) + A(3), A(4));
#endif
    emit(OP_DRAW_INDEXED, {A(1), A(2), A(3), A(4), A(5), A(6)});
#ifdef FNV_GAME_TES5
    if (lcs) lcsel::restore(D(s));
#endif
    RET(0, 7); }
void dv_DrawPrimitiveUP(FnvCpu& s)
{
    if (g_pal_skip_draws || g_pal_skip_rt) { g_pal_dropped_rt += g_pal_skip_rt; RET(0, 5); return; }
    uint32_t type = A(1), count = A(2), data = A(3), stride = A(4);
    uint32_t bytes = prim_vertices(type, count) * stride;
    sync_tex_need();
    emit(OP_DRAW_UP, {type, count, stride, bytes}, (const void*)(uintptr_t)data, bytes);
    // D3D9 unsets stream 0 after an UP draw
    Device* d = D(s);
    d->stream[0] = 0; d->stream_off[0] = 0; d->stream_stride[0] = 0;
    RET(0, 5);
}
void dv_DrawIndexedPrimitiveUP(FnvCpu& s)
{
    if (g_pal_skip_draws || g_pal_skip_rt) { g_pal_dropped_rt += g_pal_skip_rt; RET(0, 9); return; }
    uint32_t type = A(1), minidx = A(2), nverts = A(3), count = A(4), idx = A(5), fmt = A(6), verts = A(7), stride = A(8);
    uint32_t isz = fmt == 102 ? 4 : 2;
    uint32_t ibytes = prim_vertices(type, count) * isz, vbytes = (minidx + nverts) * stride;
    std::vector<uint8_t> data(((ibytes + 3) & ~3u) + vbytes);
    memcpy(data.data(), (const void*)(uintptr_t)idx, ibytes);
    memcpy(data.data() + ((ibytes + 3) & ~3u), (const void*)(uintptr_t)verts, vbytes);
    sync_tex_need();
    emit(OP_DRAW_INDEXED_UP, {type, minidx, nverts, count, isz == 4, stride, ibytes, vbytes}, data.data(), (uint32_t)data.size());
    Device* d = D(s);
    d->stream[0] = 0; d->ib = 0;
    RET(0, 9);
}
void dv_ProcessVertices(FnvCpu& s) { RET(D3DERR_INVALIDCALL, 7); }
void dv_CreateVertexDeclaration(FnvCpu& s)
{
    static ComClass* c = com_class("IDirect3DVertexDeclaration9", {{"GetDevice", any_GetDevice}, {"GetDeclaration", dc_GetDeclaration}});
    uint32_t e = A(1), n = 0;
    while (M16(e + n * 8) != 0xff && n < 64) ++n;
    Decl* d = new Decl{g_next_id.fetch_add(1), n, 0, 0, D(s)};
    d->mem = low_u32(low_alloc((n + 1) * 8));
    memcpy((void*)(uintptr_t)d->mem, gbuf(e), (n + 1) * 8);
    for (uint32_t i = 0; i < n; ++i) { uint8_t usage = M8(e + i * 8 + 6); if (usage == 1 || usage == 2) d->skinned = true; }
    d->obj = com_new(c, d);
    emit(OP_CREATE_DECL, {d->id, n}, gbuf(e), n * 8);
    M32(A(2)) = d->obj;
    RET(0, 3);
}
void dv_SetVertexDeclaration(FnvCpu& s)
{
    Device* d = D(s);
    d->decl = A(1);
    if (A(1)) d->fvf = 0;
    emit(OP_SET_DECL, {A(1) ? ((Decl*)com_host(A(1)))->id : 0});
    RET(0, 2);
}
void dv_GetVertexDeclaration(FnvCpu& s) { Device* d = D(s); M32(A(1)) = d->decl; if (d->decl) ++M32(d->decl + 8); RET(0, 2); }
void dv_SetFVF(FnvCpu& s) { Device* d = D(s); d->fvf = A(1); d->decl = 0; emit(OP_SET_FVF, {A(1)}); RET(0, 2); }
void dv_GetFVF(FnvCpu& s) { M32(A(1)) = D(s)->fvf; RET(0, 2); }

// SHA-1 of a shader's token stream through its end token (the browser's WGSL bundle is keyed by it)
void sha1(const uint8_t* p, uint32_t n, uint32_t out[5])
{
    uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    std::vector<uint8_t> m(p, p + n);
    uint64_t bits = (uint64_t)n * 8;
    m.push_back(0x80);
    while (m.size() % 64 != 56) m.push_back(0);
    for (int i = 7; i >= 0; --i) m.push_back((uint8_t)(bits >> (i * 8)));
    for (size_t c = 0; c < m.size(); c += 64)
    {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i)
            w[i] = ((uint32_t)m[c + 4 * i] << 24) | ((uint32_t)m[c + 4 * i + 1] << 16) | ((uint32_t)m[c + 4 * i + 2] << 8) | m[c + 4 * i + 3];
        for (int i = 16; i < 80; ++i) { uint32_t v = w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16]; w[i] = (v << 1) | (v >> 31); }
        uint32_t a = h[0], b = h[1], cc = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; ++i)
        {
            uint32_t f, k;
            if (i < 20) { f = (b & cc) | (~b & d); k = 0x5A827999; }
            else if (i < 40) { f = b ^ cc ^ d; k = 0x6ED9EBA1; }
            else if (i < 60) { f = (b & cc) | (b & d) | (cc & d); k = 0x8F1BBCDC; }
            else { f = b ^ cc ^ d; k = 0xCA62C1D6; }
            uint32_t t = ((a << 5) | (a >> 27)) + f + e + k + w[i];
            e = d; d = cc; cc = (b << 30) | (b >> 2); b = a; a = t;
        }
        h[0] += a; h[1] += b; h[2] += cc; h[3] += d; h[4] += e;
    }
    memcpy(out, h, 20);
}
// Water surface pixel shaders (WATER*.pso in Data/Shaders/shaderpackage0NN.sdp, read when the game opens the package):
// their SHA-1s, so the renderer can draw the water opaque (OP_CREATE_SHADER stage bit 0x100; FNV_WATER_OPAQUE).
std::mutex g_water_mx;
std::set<std::array<uint32_t, 5>> g_water_ps;
std::map<std::array<uint32_t, 5>, std::string> g_shader_names;   // every shader of the package, by SHA-1 (diagnostics)
bool is_water_ps(const uint32_t h[5])
{
    std::lock_guard<std::mutex> lk(g_water_mx);
    return g_water_ps.count({h[0], h[1], h[2], h[3], h[4]}) != 0;
}
const std::string* shader_name(const uint32_t h[5])
{
    std::lock_guard<std::mutex> lk(g_water_mx);
    auto it = g_shader_names.find({h[0], h[1], h[2], h[3], h[4]});
    return it == g_shader_names.end() ? nullptr : &it->second;
}
// FNV_PS_TRIV=<prefix>,<prefix>,...: pixel shaders whose package name starts with one of them (case ignored) are
// drawn with a trivial pixel shader (OP_CREATE_SHADER stage bit 0x200): what that family costs the GPU. Diagnosis only.
bool ps_trivial(const std::string* name)
{
    static const char* list = getenv("FNV_PS_TRIV");
    if (!list || !name) return false;
    for (const char* p = list; *p;)
    {
        const char* e = strchr(p, ',');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        if (n && name->size() >= n && !strncasecmp(name->c_str(), p, n)) return true;
        p += n + (e ? 1 : 0);
    }
    return false;
}
#ifdef FNV_GAME_TES5
// Interior Lighting Fast (Display menu, tes5_hooks.cpp intlight; user 2026-12-25) and FNV_PS_LIGHTCAP=N: Skyrim's lighting pixel shaders (Skyrim - Shaders.bsa, shadersfx\lighting\NNN\
// p<technique>.fxp: "BSFX" header, then "BSPS" <u32 variant> <u32 size> <bytecode> chunks) come in variants by point
// light count, variant bits 4-6 (0-7 lights, ~22 instructions each; bits 7-9 the shadowed lights, higher bits
// technique flags). A shader the game creates with more than 2 lights gets a twin: the same variant with 2 lights,
// bound instead while g_pal_lightcap_on (interiors with Fast; the objects ignore their lights past the first two in the
// game's list; H700, a Riverwood house: +37%). FNV_PS_LIGHTCAP=N (diagnosis)
// replaces with the N-light variant everywhere instead.
// Each variant packs its constants differently (DirLightColor c4 with 0 lights, c6 with 1, c8 with 2), and the game
// fills the registers of the shader it asked for: the replacement's float constants and samplers are renumbered to the
// original's by name and element (CTAB), its def constants moved to registers the original does not use.
// Returns SHA-1 hex -> replacement token stream, built once from the BSA's lighting folders; null when unset.
struct LcCtab { std::map<std::string, std::pair<uint32_t, uint32_t>> f, s; bool ok = false; };   // name -> (reg, count)
static LcCtab lc_ctab(const uint32_t* w, uint32_t nw)
{
    LcCtab c;
    if (nw < 3 || (w[1] & 0xffff) != 0xfffe) return c;
    const uint32_t L = (w[1] >> 16) & 0x7fff;
    if (2 + L > nw || L < 8) return c;
    const uint8_t* t = (const uint8_t*)(w + 2);
    if (memcmp(t, "CTAB", 4)) return c;
    t += 4;
    const uint32_t tb = L * 4 - 4;
    uint32_t hd[5];
    memcpy(hd, t, 20);
    for (uint32_t i = 0; i < hd[3]; ++i)
    {
        const uint32_t o = hd[4] + i * 20;
        if (o + 20 > tb) return c;
        uint32_t nm;
        uint16_t rs, ri, rc;
        memcpy(&nm, t + o, 4); memcpy(&rs, t + o + 4, 2); memcpy(&ri, t + o + 6, 2); memcpy(&rc, t + o + 8, 2);
        if (nm >= tb) return c;
        std::string name((const char*)t + nm, strnlen((const char*)t + nm, tb - nm));
        if (rs == 2) c.f[name] = {ri, rc};
        else if (rs == 3) c.s[name] = {ri, rc};
    }
    c.ok = true;
    return c;
}
static bool lc_remap(std::vector<uint32_t>& w, const LcCtab& to, const LcCtab& from)   // w uses 'from'; rewrite for 'to'
{
    if (!to.ok || !from.ok) return false;
    std::map<uint32_t, uint32_t> fm, sm;
    std::vector<bool> used(256, false);
    for (auto& [n, r] : to.f) for (uint32_t k = 0; k < r.second && r.first + k < 256; ++k) used[r.first + k] = true;
    for (auto& [n, r] : from.f)
    {
        auto it = to.f.find(n);
        if (it == to.f.end() || r.second > it->second.second) return false;
        for (uint32_t k = 0; k < r.second; ++k) fm[r.first + k] = it->second.first + k;
    }
    for (auto& [n, r] : from.s)
    {
        auto it = to.s.find(n);
        if (it == to.s.end()) return false;
        sm[r.first] = it->second.first;
    }
    auto type = [](uint32_t t) { return ((t >> 28) & 7) | ((t >> 8) & 0x18); };
    uint32_t next = 0;
    auto fix = [&](uint32_t& t) {
        const uint32_t ty = type(t), n = t & 0x7ff;
        std::map<uint32_t, uint32_t>* mp = ty == 2 ? &fm : ty == 10 ? &sm : nullptr;
        if (!mp) return true;
        auto it = mp->find(n);
        if (it == mp->end()) return false;
        t = (t & ~0x7ffu) | it->second;
        return true;
    };
    // def'd registers first: each gets a register the original's constants do not occupy
    for (size_t i = 1; i < w.size();)
    {
        const uint32_t op = w[i] & 0xffff;
        if (op == 0xffff) break;
        if (op == 0xfffe) { i += 1 + ((w[i] >> 16) & 0x7fff); continue; }
        const size_t len = (w[i] >> 24) & 0xf;
        if (op == 81 && i + 1 < w.size() && type(w[i + 1]) == 2)
        {
            const uint32_t n = w[i + 1] & 0x7ff;
            if (fm.count(n)) return false;   // a def over a CTAB constant: not expected
            while (next < 256 && used[next]) ++next;
            if (next >= 224) return false;
            used[next] = true;
            fm[n] = next;
        }
        i += 1 + len;
    }
    for (size_t i = 1; i < w.size();)
    {
        const uint32_t op = w[i] & 0xffff;
        if (op == 0xffff) break;
        if (op == 0xfffe) { i += 1 + ((w[i] >> 16) & 0x7fff); continue; }
        const size_t len = (w[i] >> 24) & 0xf;
        if (i + 1 + len > w.size()) return false;
        uint32_t* a = w.data() + i + 1;
        if (op == 31) { if (!fix(a[1])) return false; }                       // dcl: usage token, register
        else if (op == 81 || op == 47 || op == 48) { if (!fix(a[0])) return false; }   // def/defb/defi: register, values
        else
            for (size_t k = 0; k < len; ++k)
            {
                if ((a[k] & 0x2000) && type(a[k]) == 2) return false;          // relative constant addressing
                if (!fix(a[k])) return false;
                if (a[k] & 0x2000) ++k;                                         // the relative-address token
            }
        i += 1 + len;
    }
    return true;
}
static const std::unordered_map<std::string, std::vector<uint32_t>>* lightcap_map()
{
    static const char* e = getenv("FNV_PS_LIGHTCAP");
    static std::unordered_map<std::string, std::vector<uint32_t>> m;
    static std::once_flag once;
    std::call_once(once, [] {
        const uint32_t cap = e ? (uint32_t)atoi(e) & 7 : 2u;
        g_lc_cap = cap;
        const auto t0 = std::chrono::steady_clock::now();
        FILE* f = nullptr;
        for (const char* p : {"Data/Skyrim - Shaders.bsa", "data/Skyrim - Shaders.bsa", "Data/skyrim - shaders.bsa"})
            if ((f = fopen(p, "rb"))) break;
        if (!f) { fnv_host_log("[shader] FNV_PS_LIGHTCAP: Skyrim - Shaders.bsa not found\n"); return; }
        auto rd = [&](long off, void* p, size_t n) { return fseek(f, off, SEEK_SET) == 0 && fread(p, 1, n, f) == n; };
        uint32_t hd[9];
        if (!rd(0, hd, sizeof hd) || memcmp(hd, "BSA\0", 4) || hd[1] != 104) { fclose(f); return; }
        const uint32_t folders = hd[4], aflags = hd[3];
        std::vector<uint8_t> fr(folders * 16u);
        if (!rd(hd[2], fr.data(), fr.size())) { fclose(f); return; }
        long pos = (long)hd[2] + (long)fr.size();   // file record blocks follow the folder records, in folder order
        uint32_t files = 0, replaced = 0, unmapped = 0, nospec = 0;
        std::map<uint32_t, std::pair<uint32_t, std::vector<uint32_t>>> allv;   // variant -> (file index, tokens)
        for (uint32_t i = 0; i < folders; ++i)
        {
            uint32_t count;
            memcpy(&count, fr.data() + i * 16 + 8, 4);
            std::string name;
            if (aflags & 1)
            {
                uint8_t len = 0;
                rd(pos, &len, 1);
                name.resize(len);
                rd(pos + 1, &name[0], len);
                pos += 1 + len;
                if (!name.empty() && name.back() == 0) name.pop_back();
            }
            std::vector<uint8_t> recs(count * 16u);
            rd(pos, recs.data(), recs.size());
            pos += (long)recs.size();
            if (name.find("lighting") == std::string::npos) continue;
            for (uint32_t k = 0; k < count; ++k)
            {
                uint32_t sz, off;
                memcpy(&sz, recs.data() + k * 16 + 8, 4);
                memcpy(&off, recs.data() + k * 16 + 12, 4);
                if (((aflags & 4) != 0) != ((sz & 0x40000000u) != 0)) continue;   // compressed: not expected here
                sz &= 0x3fffffffu;
                std::vector<uint8_t> d(sz);
                if (!rd(off, d.data(), sz)) continue;
                size_t b = 0;
                if (aflags & 0x100) b = 1 + (size_t)d[0];   // embedded file name
                std::map<uint32_t, std::pair<size_t, uint32_t>> ps;   // variant -> (byte offset, words)
                for (size_t o = b; o + 16 <= d.size(); ++o)
                {
                    if (memcmp(d.data() + o, "BSPS", 4)) continue;
                    uint32_t var, len, w0;
                    memcpy(&var, d.data() + o + 4, 4);
                    memcpy(&len, d.data() + o + 8, 4);
                    memcpy(&w0, d.data() + o + 12, 4);
                    if (w0 != 0xFFFF0300u || o + 12 + len > d.size()) continue;
                    uint32_t nw = 1;
                    while (nw * 4 <= len) { uint32_t w; memcpy(&w, d.data() + o + 12 + (nw - 1) * 4, 4); if (w == 0x0000FFFFu) break; ++nw; }
                    ps[var] = {o + 12, nw};
                    o += 11 + len;
                }
                ++files;
                g_lc_files.push_back(name);
                for (auto& [var, at] : ps)
                {
                    std::vector<uint32_t> tw(at.second);
                    memcpy(tw.data(), d.data() + at.first, tw.size() * 4);
                    allv[var] = {(uint32_t)(g_lc_files.size() - 1), std::move(tw)};
                }
            }
        }
        // every lighting variant, all technique files: the variant number carries the technique bits too (p401.fxp's
        // are 0x4xx), so a target may live in another file (FNV_PS_DROPBITS=400: p401 -> p1)
        static const uint32_t drop = getenv("FNV_PS_DROPBITS") ? (uint32_t)strtoul(getenv("FNV_PS_DROPBITS"), nullptr, 16) : 0u;
        for (auto& [var, fv] : allv)
        {
            const std::vector<uint32_t>& ow = fv.second;
            uint32_t h[5];
            sha1((const uint8_t*)ow.data(), (uint32_t)ow.size() * 4, h);
            char key[48];
            snprintf(key, sizeof key, "%08x%08x%08x%08x%08x", h[0], h[1], h[2], h[3], h[4]);
            g_lc_var[key] = (var & 0xfffffu) | (fv.first << 20);
            uint32_t tc = var;                           // the light cap alone
            if (((var >> 4) & 7) > cap) tc = (tc & ~0x70u) | (cap << 4);
            if (var & 0x400u)                            // Specular Off: the same variant without technique bit 0x400
            {
                const LcCtab oc = lc_ctab(ow.data(), (uint32_t)ow.size());
                auto twin = [&](uint32_t v, std::vector<uint32_t>& out) {
                    auto t = allv.find(v);
                    if (t == allv.end()) return;
                    std::vector<uint32_t> r = t->second.second;
                    if (lc_remap(r, oc, lc_ctab(r.data(), (uint32_t)r.size()))) out = std::move(r);
                };
                LcNoSpec n;
                twin(var & ~0x400u, n.ns);
                if (tc != var) twin(tc & ~0x400u, n.nscap);
                if (!n.ns.empty() || !n.nscap.empty()) { g_lc_nospec[key] = std::move(n); ++nospec; }
            }
            uint32_t tv = e ? tc & ~drop : tc;           // FNV_PS_DROPBITS (with FNV_PS_LIGHTCAP: diagnosis, everywhere)
            auto t = tv != var ? allv.find(tv) : allv.end();
            if (t == allv.end() && tc != var && tc != tv) { tv = tc; t = allv.find(tv); }   // no such variant: the cap alone
            if (tv == var || t == allv.end()) continue;
            std::vector<uint32_t> r = t->second.second;
            if (!lc_remap(r, lc_ctab(ow.data(), (uint32_t)ow.size()), lc_ctab(r.data(), (uint32_t)r.size()))) { ++unmapped; continue; }
            m[key] = std::move(r);
            g_lc_ns[key] = (uint8_t)(((var >> 4) & 7) | (((var >> 7) & 7) << 4));
            ++replaced;
        }
        fclose(f);
        char b[200];
        snprintf(b, sizeof b, "[shader] light cap %u%s: %u lighting files, %u pixel shaders get a %u-light variant (%u not remappable), %u a no-specular one, %.0f ms\n",
                 cap, e ? " (FNV_PS_LIGHTCAP: everywhere)" : "", files, replaced, cap, unmapped, nospec,
                 std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        fnv_host_log(b);
        // FNV_LC_DUMP=<file> (diagnostics): "cap|ns|nscap <game shader SHA-1> <variant SHA-1>" for every variant made here
        if (const char* dp = getenv("FNV_LC_DUMP"))
            if (FILE* df = fopen(dp, "w"))
            {
                auto hx = [](const std::vector<uint32_t>& t) {
                    uint32_t h[5]; sha1((const uint8_t*)t.data(), (uint32_t)t.size() * 4, h);
                    char k[48]; snprintf(k, sizeof k, "%08x%08x%08x%08x%08x", h[0], h[1], h[2], h[3], h[4]); return std::string(k);
                };
                for (auto& kv : m) fprintf(df, "cap %s %s\n", kv.first.c_str(), hx(kv.second).c_str());
                for (auto& kv : g_lc_nospec)
                {
                    if (!kv.second.ns.empty()) fprintf(df, "ns %s %s\n", kv.first.c_str(), hx(kv.second.ns).c_str());
                    if (!kv.second.nscap.empty()) fprintf(df, "nscap %s %s\n", kv.first.c_str(), hx(kv.second.nscap).c_str());
                }
                fclose(df);
            }
    });
    return &m;
}
#endif
#ifdef FNV_GAME_FO3
// FogParam (2027-01-01, the water occlusion's fog cut): the vertex shaders' constant tables (CTAB comment) name the
// fog register; its value is copied when such a shader is bound or the register is set. Read by fo3_hooks.cpp.
}  // namespace (the globals below are read by fo3_hooks.cpp)
float g_pal_fogparam[4] = {0, 0, 0, 0};
uint32_t g_pal_fog_frame = 0;
float g_pal_fogend_prev = 0;           // the largest FogParam.x (fog end) set during the last complete frame
namespace {
static int ctab_reg(const uint8_t* src, uint32_t n, const char* want)
{
    const uint32_t* w = (const uint32_t*)src;
    for (uint32_t i = 1; i < n;)
    {
        const uint32_t tok = w[i];
        if ((tok & 0xffffu) != 0xfffeu) break;                  // comments come before the instructions
        const uint32_t len = tok >> 16;
        if (len >= 8 && i + 1 + len <= n && w[i + 1] == 0x42415443u)   // 'CTAB'
        {
            const uint8_t* base = (const uint8_t*)&w[i + 2];
            const uint32_t bytes = (len - 1) * 4;
            uint32_t cnt, info; memcpy(&cnt, base + 12, 4); memcpy(&info, base + 16, 4);
            for (uint32_t c = 0; c < cnt && info + c * 20 + 20 <= bytes; ++c)
            {
                const uint8_t* e = base + info + c * 20;
                uint32_t nm; uint16_t set, reg; memcpy(&nm, e, 4); memcpy(&set, e + 4, 2); memcpy(&reg, e + 6, 2);
                if (set == 2 && nm < bytes && !strncmp((const char*)base + nm, want, bytes - nm) ) return reg;   // 2: float4
            }
        }
        i += 1 + len;
    }
    return -1;
}
static void ctab_log(const uint8_t* src, uint32_t n, uint32_t id, uint32_t stage)   // FNV_FOG_LOG: a shader's constants
{
    const uint32_t* w = (const uint32_t*)src;
    std::string out = "[fog] " + std::string(stage ? "ps " : "vs ") + std::to_string(id) + ":";
    for (uint32_t i = 1; i < n;)
    {
        const uint32_t tok = w[i];
        if ((tok & 0xffffu) != 0xfffeu) break;
        const uint32_t len = tok >> 16;
        if (len >= 8 && i + 1 + len <= n && w[i + 1] == 0x42415443u)
        {
            const uint8_t* base = (const uint8_t*)&w[i + 2];
            const uint32_t bytes = (len - 1) * 4;
            uint32_t cnt, info; memcpy(&cnt, base + 12, 4); memcpy(&info, base + 16, 4);
            for (uint32_t c = 0; c < cnt && info + c * 20 + 20 <= bytes; ++c)
            {
                const uint8_t* e = base + info + c * 20;
                uint32_t nm; uint16_t set, reg; memcpy(&nm, e, 4); memcpy(&set, e + 4, 2); memcpy(&reg, e + 6, 2);
                if (nm < bytes) out += " " + std::string((const char*)base + nm, strnlen((const char*)base + nm, bytes - nm)) + (set == 2 ? "@c" : set == 3 ? "@s" : "@") + std::to_string(reg);
            }
        }
        i += 1 + len;
    }
    out += "\n";
    fnv_host_log(out.c_str());
}
static inline void fog_grab(Device* d, int reg)
{
    memcpy(g_pal_fogparam, d->vsf + reg * 4, 16);
    static const bool flog = getenv("FNV_FOG_LOG") != nullptr;   // each distinct (vertex shader, FogParam) once
    if (flog && d->vs)
    {
        static std::vector<std::pair<uint32_t, float>> seen;
        const uint32_t id = ((Shader*)com_host(d->vs))->id;
        bool known = false;
        for (auto& q : seen) known |= q.first == id && q.second == g_pal_fogparam[0];
        if (!known && seen.size() < 400)
        {
            seen.push_back({id, g_pal_fogparam[0]});
            char b[160];
            snprintf(b, sizeof b, "[fog] vs %u FogParam %.0f %.0f %.3f %.3f (frame %u)\n", id, g_pal_fogparam[0], g_pal_fogparam[1], g_pal_fogparam[2],
                     g_pal_fogparam[3], g_present_count);
            fnv_host_log(b);
        }
    }
    static uint32_t cur_frame = 0; static float cur_max = 0;
    if (g_present_count != cur_frame) { g_pal_fogend_prev = cur_max; cur_max = 0; cur_frame = g_present_count; }
    if (g_pal_fogparam[0] > cur_max) cur_max = g_pal_fogparam[0];
    g_pal_fog_frame = g_present_count;
}
#endif
uint32_t new_shader(Device* d, uint32_t stage, uint32_t tokens)
{
    static ComClass* cv = com_class("IDirect3DVertexShader9", {{"Release", sh_Release}, {"GetDevice", any_GetDevice}, {"GetFunction", sh_GetFunction}});
    static ComClass* cp = com_class("IDirect3DPixelShader9", {{"Release", sh_Release}, {"GetDevice", any_GetDevice}, {"GetFunction", sh_GetFunction}});
    uint32_t n = 1;
    while (n < (1u << 18) && M32(tokens + (n - 1) * 4) != 0x0000FFFFu) ++n;
    const uint8_t* src = (const uint8_t*)gbuf(tokens);
    uint32_t alt = 0;
    uint8_t lc_ns = 0;
    uint32_t twin_flags = 0;
    const uint8_t* src0 = src; const uint32_t n0 = n;   // the game's tokens (before a replacement)
#ifdef FNV_GAME_TES5
    if (stage == 1)
        if (auto* lc = lightcap_map())
        {
            uint32_t h0[5];
            sha1(src, n * 4, h0);
            char key[48];
            snprintf(key, sizeof key, "%08x%08x%08x%08x%08x", h0[0], h0[1], h0[2], h0[3], h0[4]);
            auto it = lc->find(key);
            if (it != lc->end())
            {
                lc_ns = g_lc_ns[key];
                if (g_ps_stats)   // FNV_PS_TRIV on lighting names (L<variant>.<sha1>, as named below): the twins too
                {
                    auto vi = g_lc_var.find(key);
                    if (vi != g_lc_var.end())
                    {
                        char nm[32]; snprintf(nm, sizeof nm, "L%05x.%08x", vi->second & 0xfffffu, h0[0]);
                        const std::string ns(nm);
                        if (ps_trivial(&ns)) twin_flags = 0x200u;
                    }
                }
                if (getenv("FNV_PS_LIGHTCAP")) { src = (const uint8_t*)it->second.data(); n = (uint32_t)it->second.size(); }
                else
                {   // the twin: created next to the game's shader, bound by set_shader while g_pal_lightcap_on
                    alt = g_next_id.fetch_add(1);
                    const uint32_t an = (uint32_t)it->second.size();
                    uint32_t ah[5];
                    sha1((const uint8_t*)it->second.data(), an * 4, ah);
                    emit(OP_CREATE_SHADER, {alt, 1u | twin_flags, ah[0], ah[1], ah[2], ah[3], ah[4], an * 4}, it->second.data(), an * 4);
                }
            }
        }
#endif
    Shader* sh = new Shader{g_next_id.fetch_add(1), stage, 0, n * 4, 0, d};
    sh->alt = alt;
    sh->twin_flags = twin_flags;
    sh->lc_n = lc_ns & 15; sh->lc_s = lc_ns >> 4;
#ifdef FNV_GAME_TES5
    if (stage == 1 && lightcap_map()) { uint32_t hh[5]; sha1(src0, n0 * 4, hh); char k2[48]; snprintf(k2, sizeof k2, "%08x%08x%08x%08x%08x", hh[0], hh[1], hh[2], hh[3], hh[4]); auto vi = g_lc_var.find(k2); if (vi != g_lc_var.end()) sh->lvar = vi->second;
        auto ni = g_lc_nospec.find(k2); if (ni != g_lc_nospec.end()) { if (!ni->second.ns.empty()) sh->ns_tok = &ni->second.ns; if (!ni->second.nscap.empty()) sh->nscap_tok = &ni->second.nscap; } }
#endif
#ifdef FNV_GAME_FO3
    if (stage == 0) sh->fog_reg = ctab_reg(src0, n0, "FogParam");
    { static const bool flog = getenv("FNV_FOG_LOG") != nullptr; if (flog) ctab_log(src0, n0, sh->id, stage); }
#endif
    sh->tokens = low_u32(low_alloc(n * 4));
    memcpy((void*)(uintptr_t)sh->tokens, src, n * 4);
    uint32_t h[5];
    sha1(src, n * 4, h);
    sh->obj = com_new(stage ? cp : cv, sh);
    sh->name = shader_name(h);
    if (!sh->name && g_ps_stats && stage == 1)   // FNV_PS_STATS: unnamed pixel shaders (Skyrim) by their SHA-1 prefix
    {
        char hx[32];
#ifdef FNV_GAME_TES5
        // lighting shaders "L<variant hex>.<sha1>" (FNV_PS_TRIV=L: all of them; L<variant prefix>: a technique group)
        if (sh->lvar != ~0u) snprintf(hx, sizeof hx, "L%05x.%08x", sh->lvar & 0xfffffu, h[0]);
        else
#endif
        snprintf(hx, sizeof hx, "%08x", h[0]);
        sh->name = new std::string(hx);
    }
    uint32_t flags = stage == 1 && is_water_ps(h) ? 0x100u : 0u;   // water surface pixel shader
    if (stage == 1 && ps_trivial(sh->name)) flags |= 0x200u;
    if (stage == 1 && ps_flat(sh->name)) flags |= 0x400u;
    emit(OP_CREATE_SHADER, {sh->id, stage | flags, h[0], h[1], h[2], h[3], h[4], n * 4}, src, n * 4);
    static const bool names = getenv("FNV_SHADER_NAMES") != nullptr;   // the renderer's shader ids ([vkt] "vs N ps N") -> package names
    if (names)
    {
        char b[160];
        snprintf(b, sizeof b, "[shader] id %u %s %s (%u tokens)\n", sh->id, stage ? "ps" : "vs", sh->name ? sh->name->c_str() : "?", n);
        fnv_host_log(b);
    }
    return sh->obj;
}
void dv_CreateVertexShader(FnvCpu& s) { M32(A(2)) = new_shader(D(s), 0, A(1)); RET(0, 3); }
void dv_CreatePixelShader(FnvCpu& s) { M32(A(2)) = new_shader(D(s), 1, A(1)); RET(0, 3); }
void set_shader(FnvCpu& s, uint32_t stage)
{
    Device* d = D(s);
    (stage ? d->ps : d->vs) = A(1);
    uint32_t id = 0;
    if (A(1)) { Shader* sh = (Shader*)com_host(A(1)); id = stage ? ps_bind_id(sh, true) : sh->id;
#ifdef FNV_GAME_FO3
        if (!stage && sh->fog_reg >= 0) fog_grab(d, sh->fog_reg);
#endif
    }
    emit(OP_SET_SHADER, {stage, id});
    if (g_ps_stats && stage && A(1))
    {
        Shader* sh = (Shader*)com_host(A(1));
        static std::set<uint32_t> named;
        if (named.insert(sh->id).second)
            fnv_host_log((std::string("[psname] ") + std::to_string(sh->id) + " " + (sh->name ? *sh->name : "?") + "\n").c_str());
    }
}
void dv_SetVertexShader(FnvCpu& s) { set_shader(s, 0); RET(0, 2); }
void dv_SetPixelShader(FnvCpu& s) { set_shader(s, 1); RET(0, 2); }
void dv_GetVertexShader(FnvCpu& s) { Device* d = D(s); M32(A(1)) = d->vs; if (d->vs) ++M32(d->vs + 8); RET(0, 2); }
void dv_GetPixelShader(FnvCpu& s) { Device* d = D(s); M32(A(1)) = d->ps; if (d->ps) ++M32(d->ps + 8); RET(0, 2); }
void const_f(FnvCpu& s, uint32_t stage, bool set)
{
    Device* d = D(s);
    float* arr = stage ? d->psf : d->vsf;
    uint32_t max = stage ? 224 : 256, start = A(1), count = A(3);
    if (start >= max) return;
    if (start + count > max) count = max - start;
    if (set)
    {
        const void* src = gbuf(A(2));
        uint8_t* sent = stage ? d->psf_sent : d->vsf_sent;
        if (g_d3d_dedup && !memcmp(arr + start * 4, src, count * 16))
        {
            uint32_t k = 0;
            while (k < count && sent[start + k]) ++k;
            if (k == count) return;                         // the renderer has exactly these values
        }
        memcpy(arr + start * 4, src, count * 16);
        memset(sent + start, 1, count);
#ifdef FNV_GAME_FO3
        if (!stage && d->vs)
        {
            const int fr = ((Shader*)com_host(d->vs))->fog_reg;
            if (fr >= (int)start && fr < (int)(start + count)) fog_grab(d, fr);
        }
#endif
        emit(OP_SHADER_CONST, {stage, start, count}, src, count * 16);
    }
    else memcpy(gbuf(A(2)), arr + start * 4, count * 16);
}
void dv_SetVSConstF(FnvCpu& s) { const_f(s, 0, true); RET(0, 4); }
void dv_GetVSConstF(FnvCpu& s) { const_f(s, 0, false); RET(0, 4); }
void dv_SetPSConstF(FnvCpu& s) { const_f(s, 1, true); RET(0, 4); }
void dv_GetPSConstF(FnvCpu& s) { const_f(s, 1, false); RET(0, 4); }
void const_ib(FnvCpu& s, void* arr, uint32_t elem, bool set, uint32_t op = 0, uint32_t stage = 0)
{
    uint32_t start = A(1), count = A(3);
    if (start + count > 16) return;
    if (set)
    {
        memcpy((uint8_t*)arr + start * elem, gbuf(A(2)), count * elem);
        emit(op, {stage, start, count}, gbuf(A(2)), count * elem);
    }
    else memcpy(gbuf(A(2)), (uint8_t*)arr + start * elem, count * elem);
}
void dv_SetVSConstI(FnvCpu& s) { const_ib(s, D(s)->vsi, 16, true, OP_SHADER_CONST_I, 0); RET(0, 4); }
void dv_GetVSConstI(FnvCpu& s) { const_ib(s, D(s)->vsi, 16, false); RET(0, 4); }
void dv_SetVSConstB(FnvCpu& s) { const_ib(s, D(s)->vsb, 4, true, OP_SHADER_CONST_B, 0); RET(0, 4); }
void dv_GetVSConstB(FnvCpu& s) { const_ib(s, D(s)->vsb, 4, false); RET(0, 4); }
void dv_SetPSConstI(FnvCpu& s) { const_ib(s, D(s)->psi, 16, true, OP_SHADER_CONST_I, 1); RET(0, 4); }
void dv_GetPSConstI(FnvCpu& s) { const_ib(s, D(s)->psi, 16, false); RET(0, 4); }
void dv_SetPSConstB(FnvCpu& s) { const_ib(s, D(s)->psb, 4, true, OP_SHADER_CONST_B, 1); RET(0, 4); }
void dv_GetPSConstB(FnvCpu& s) { const_ib(s, D(s)->psb, 4, false); RET(0, 4); }
void dv_SetStreamSource(FnvCpu& s)
{
    Device* d = D(s);
    uint32_t i = A(1);
    if (i >= 16) RET(D3DERR_INVALIDCALL, 5);
    d->stream[i] = A(2); d->stream_off[i] = A(3); d->stream_stride[i] = A(4);
    const uint32_t id = A(2) ? ((Buf*)com_host(A(2)))->id : 0;
    if (g_d3d_dedup && d->sent_stream[i][0] == id && d->sent_stream[i][1] == A(3) && d->sent_stream[i][2] == A(4)) RET(0, 5);
    d->sent_stream[i][0] = id; d->sent_stream[i][1] = A(3); d->sent_stream[i][2] = A(4);
    emit(OP_SET_STREAM, {i, id, A(3), A(4)});
    RET(0, 5);
}
void dv_GetStreamSource(FnvCpu& s)
{
    Device* d = D(s);
    uint32_t i = A(1) < 16 ? A(1) : 0;
    M32(A(2)) = d->stream[i]; if (d->stream[i]) ++M32(d->stream[i] + 8);
    M32(A(3)) = d->stream_off[i]; M32(A(4)) = d->stream_stride[i];
    RET(0, 5);
}
void dv_SetStreamSourceFreq(FnvCpu& s)
{
    Device* d = D(s);
    if (A(1) < 16) { d->stream_freq[A(1)] = A(2); emit(OP_STREAM_FREQ, {A(1), A(2)}); }
    RET(0, 3);
}
void dv_GetStreamSourceFreq(FnvCpu& s) { M32(A(2)) = A(1) < 16 ? D(s)->stream_freq[A(1)] : 1; RET(0, 3); }
void dv_SetIndices(FnvCpu& s)
{
    Device* d = D(s);
    d->ib = A(1);
    const uint32_t id = A(1) ? ((Buf*)com_host(A(1)))->id : 0;
    if (g_d3d_dedup && d->sent_ib == id) RET(0, 2);
    d->sent_ib = id;
    emit(OP_SET_INDICES, {id});
    RET(0, 2);
}
void dv_GetIndices(FnvCpu& s) { Device* d = D(s); M32(A(1)) = d->ib; if (d->ib) ++M32(d->ib + 8); RET(0, 2); }
void dv_CreateQuery(FnvCpu& s)
{
    static ComClass* c = com_class("IDirect3DQuery9", {
        {"GetDevice", any_GetDevice}, {"GetType", q_GetType}, {"GetDataSize", q_GetDataSize}, {"Issue", q_Issue},
        {"GetData", q_GetData}});
    uint32_t type = A(1);
    if (!A(2)) RET(type == 8 || type == 9 || type == 10 || type == 11 || type == 12 ? 0 : D3DERR_NOTAVAILABLE, 3);
    Query* q = new Query{type, 0, D(s)};
    static uint32_t next_id = 0;
    q->id = (++next_id) & 63;   // renderer result slot (only a handful of queries are ever live)
    if (type == 9) g_pal_query_result[q->id].store(100000, std::memory_order_release);   // "visible" until its first result
    q_count(g_query_created, type);
    if (getenv("FNV_QUERY_LOG"))
    {
        static int logged;
        if (logged++ < 20) { char b[96]; snprintf(b, sizeof b, "[d3d9] CreateQuery type %u from %08x\n", type, M32(s.esp)); fnv_host_log(b); }
    }
    q->obj = com_new(c, q);
    M32(A(2)) = q->obj;
    RET(0, 3);
}
void dv_Release(FnvCpu& s) { RET(release(A(0)), 1); }
void dv_EvictManagedResources(FnvCpu& s) { RET(0, 1); }
void dv_CreateAdditionalSwapChain(FnvCpu& s) { RET(D3DERR_NOTAVAILABLE, 3); }
void dv_SetSoftwareVertexProcessing(FnvCpu& s) { RET(0, 2); }
void dv_GetSoftwareVertexProcessing(FnvCpu& s) { RET(0, 1); }
void dv_SetNPatchMode(FnvCpu& s) { RET(0, 2); }
void dv_GetNPatchMode(FnvCpu& s) { RET(0, 1); }

// ---- swap chain -----------------------------------------------------------------------------------------------------
void sc_Present(FnvCpu& s) { RET(0, 6); }
void sc_GetBackBuffer(FnvCpu& s) { M32(A(3)) = g_dev->bb_surf; ++M32(g_dev->bb_surf + 8); RET(0, 4); }
void sc_GetPresentParameters(FnvCpu& s) { memcpy(gbuf(A(1)), g_dev->pp, 56); RET(0, 2); }
void sc_GetDisplayMode(FnvCpu& s)
{
    uint32_t m = A(1);
    M32(m) = g_dev->bb_w; M32(m + 4) = g_dev->bb_h; M32(m + 8) = 60; M32(m + 12) = 22;
    RET(0, 2);
}

ComClass* device_class()
{
    static ComClass* c = com_class("IDirect3DDevice9", {
        {"Release", dv_Release}, {"TestCooperativeLevel", dv_TestCooperativeLevel},
        {"GetAvailableTextureMem", dv_GetAvailableTextureMem}, {"EvictManagedResources", dv_EvictManagedResources},
        {"GetDirect3D", dv_GetDirect3D}, {"GetDeviceCaps", dv_GetDeviceCaps}, {"GetDisplayMode", dv_GetDisplayMode},
        {"GetCreationParameters", dv_GetCreationParameters}, {"SetCursorProperties", dv_SetCursorProperties},
        {"SetCursorPosition", dv_SetCursorPosition}, {"ShowCursor", dv_ShowCursor},
        {"CreateAdditionalSwapChain", dv_CreateAdditionalSwapChain}, {"GetSwapChain", dv_GetSwapChain},
        {"GetNumberOfSwapChains", dv_GetNumberOfSwapChains}, {"Reset", dv_Reset}, {"Present", dv_Present},
        {"GetBackBuffer", dv_GetBackBuffer}, {"GetRasterStatus", dv_GetRasterStatus},
        {"SetDialogBoxMode", dv_SetDialogBoxMode}, {"SetGammaRamp", dv_SetGammaRamp}, {"GetGammaRamp", dv_GetGammaRamp},
        {"CreateTexture", dv_CreateTexture}, {"CreateVolumeTexture", dv_CreateVolumeTexture},
        {"CreateCubeTexture", dv_CreateCubeTexture}, {"CreateVertexBuffer", dv_CreateVertexBuffer},
        {"CreateIndexBuffer", dv_CreateIndexBuffer}, {"CreateRenderTarget", dv_CreateRenderTarget},
        {"CreateDepthStencilSurface", dv_CreateDepthStencilSurface}, {"UpdateSurface", dv_UpdateSurface},
        {"UpdateTexture", dv_UpdateTexture}, {"GetRenderTargetData", dv_GetRenderTargetData},
        {"GetFrontBufferData", dv_GetFrontBufferData}, {"StretchRect", dv_StretchRect}, {"ColorFill", dv_ColorFill},
        {"CreateOffscreenPlainSurface", dv_CreateOffscreenPlainSurface}, {"SetRenderTarget", dv_SetRenderTarget},
        {"GetRenderTarget", dv_GetRenderTarget}, {"SetDepthStencilSurface", dv_SetDepthStencilSurface},
        {"GetDepthStencilSurface", dv_GetDepthStencilSurface}, {"BeginScene", dv_ok1}, {"EndScene", dv_ok1},
        {"Clear", dv_Clear}, {"SetTransform", dv_SetTransform}, {"GetTransform", dv_GetTransform},
        {"MultiplyTransform", dv_MultiplyTransform}, {"SetViewport", dv_SetViewport}, {"GetViewport", dv_GetViewport},
        {"SetMaterial", dv_SetMaterial}, {"GetMaterial", dv_GetMaterial}, {"SetLight", dv_SetLight},
        {"GetLight", dv_GetLight}, {"LightEnable", dv_LightEnable}, {"GetLightEnable", dv_GetLightEnable},
        {"SetClipPlane", dv_SetClipPlane}, {"GetClipPlane", dv_GetClipPlane}, {"SetRenderState", dv_SetRenderState},
        {"GetRenderState", dv_GetRenderState}, {"CreateStateBlock", dv_CreateStateBlock},
        {"BeginStateBlock", dv_BeginStateBlock}, {"EndStateBlock", dv_EndStateBlock},
        {"SetClipStatus", dv_SetClipStatus}, {"GetClipStatus", dv_GetClipStatus}, {"GetTexture", dv_GetTexture},
        {"SetTexture", dv_SetTexture}, {"GetTextureStageState", dv_GetTextureStageState},
        {"SetTextureStageState", dv_SetTextureStageState}, {"GetSamplerState", dv_GetSamplerState},
        {"SetSamplerState", dv_SetSamplerState}, {"ValidateDevice", dv_ValidateDevice},
        {"SetPaletteEntries", dv_ok3}, {"GetPaletteEntries", dv_ok3}, {"SetCurrentTexturePalette", dv_ok2},
        {"GetCurrentTexturePalette", dv_ok2}, {"SetScissorRect", dv_SetScissorRect}, {"GetScissorRect", dv_GetScissorRect},
        {"SetSoftwareVertexProcessing", dv_SetSoftwareVertexProcessing},
        {"GetSoftwareVertexProcessing", dv_GetSoftwareVertexProcessing}, {"SetNPatchMode", dv_SetNPatchMode},
        {"GetNPatchMode", dv_GetNPatchMode}, {"DrawPrimitive", dv_DrawPrimitive},
        {"DrawIndexedPrimitive", dv_DrawIndexedPrimitive}, {"DrawPrimitiveUP", dv_DrawPrimitiveUP},
        {"DrawIndexedPrimitiveUP", dv_DrawIndexedPrimitiveUP}, {"ProcessVertices", dv_ProcessVertices},
        {"CreateVertexDeclaration", dv_CreateVertexDeclaration}, {"SetVertexDeclaration", dv_SetVertexDeclaration},
        {"GetVertexDeclaration", dv_GetVertexDeclaration}, {"SetFVF", dv_SetFVF}, {"GetFVF", dv_GetFVF},
        {"CreateVertexShader", dv_CreateVertexShader}, {"SetVertexShader", dv_SetVertexShader},
        {"GetVertexShader", dv_GetVertexShader}, {"SetVertexShaderConstantF", dv_SetVSConstF},
        {"GetVertexShaderConstantF", dv_GetVSConstF}, {"SetVertexShaderConstantI", dv_SetVSConstI},
        {"GetVertexShaderConstantI", dv_GetVSConstI}, {"SetVertexShaderConstantB", dv_SetVSConstB},
        {"GetVertexShaderConstantB", dv_GetVSConstB}, {"SetStreamSource", dv_SetStreamSource},
        {"GetStreamSource", dv_GetStreamSource}, {"SetStreamSourceFreq", dv_SetStreamSourceFreq},
        {"GetStreamSourceFreq", dv_GetStreamSourceFreq}, {"SetIndices", dv_SetIndices}, {"GetIndices", dv_GetIndices},
        {"CreatePixelShader", dv_CreatePixelShader}, {"SetPixelShader", dv_SetPixelShader},
        {"GetPixelShader", dv_GetPixelShader}, {"SetPixelShaderConstantF", dv_SetPSConstF},
        {"GetPixelShaderConstantF", dv_GetPSConstF}, {"SetPixelShaderConstantI", dv_SetPSConstI},
        {"GetPixelShaderConstantI", dv_GetPSConstI}, {"SetPixelShaderConstantB", dv_SetPSConstB},
        {"GetPixelShaderConstantB", dv_GetPSConstB}, {"CreateQuery", dv_CreateQuery}});
    return c;
}

// ---- IDirect3D9 ---------------------------------------------------------------------------------------------------------
void d9_GetAdapterCount(FnvCpu& s) { RET(1, 1); }
void d9_GetAdapterIdentifier(FnvCpu& s) { memcpy(gbuf(A(3)), kIdentifier, sizeof kIdentifier); RET(0, 4); }
void d9_GetAdapterModeCount(FnvCpu& s)
{
    uint32_t n = 0;
    for (const CapsMode& m : kModes) n += m.fmt == A(2);
    RET(n, 3);
}
void d9_EnumAdapterModes(FnvCpu& s)
{
    uint32_t i = 0;
    for (const CapsMode& m : kModes)
        if (m.fmt == A(2) && i++ == A(3))
        {
            uint32_t o = A(4);
            M32(o) = m.w; M32(o + 4) = m.h; M32(o + 8) = m.refresh; M32(o + 12) = m.fmt;
            RET(0, 5);
        }
    RET(D3DERR_INVALIDCALL, 5);
}
void d9_GetAdapterDisplayMode(FnvCpu& s) { memcpy(gbuf(A(2)), kCurrentMode, sizeof kCurrentMode); RET(0, 3); }
void d9_CheckDeviceType(FnvCpu& s) { RET(0, 6); }
void d9_CheckDeviceFormat(FnvCpu& s)
{
    uint32_t usage = A(4), rtype = A(5), fmt = A(6);
    for (const CapsFormat& f : kFormats)
        if (f.ok && f.fmt == fmt && f.rtype == rtype && f.usage == usage) RET(0, 7);
    // depth formats are queried as surfaces with usage DEPTHSTENCIL; anything not in the table is not available
    RET(D3DERR_NOTAVAILABLE, 7);
}
void d9_CheckDeviceMultiSampleType(FnvCpu& s)
{
    if (A(6)) M32(A(6)) = 1;
    RET(A(5) == 0 ? 0 : D3DERR_NOTAVAILABLE, 7);                 // no multisampling (yet)
}
void d9_CheckDepthStencilMatch(FnvCpu& s) { RET(0, 6); }
void d9_CheckDeviceFormatConversion(FnvCpu& s) { RET(0, 5); }
void d9_GetDeviceCaps(FnvCpu& s) { memcpy(gbuf(A(3)), kCaps, sizeof kCaps); RET(0, 4); }
void d9_GetAdapterMonitor(FnvCpu& s) { RET(0x00050001, 2); }
void d9_CreateDevice(FnvCpu& s)
{
    Device* d = new Device;
    g_dev = d;
    d->d3d = A(0);
    d->hwnd = A(3);
    d->behavior = A(4);
    memcpy(d->pp, gbuf(A(5)), 56);
    d->obj = com_new(device_class(), d);
    g_device_obj = d->obj;
    static ComClass* sc = com_class("IDirect3DSwapChain9", {
        {"Present", sc_Present}, {"GetBackBuffer", sc_GetBackBuffer}, {"GetPresentParameters", sc_GetPresentParameters},
        {"GetDisplayMode", sc_GetDisplayMode}, {"GetDevice", any_GetDevice}});
    d->swapchain = com_new(sc, d);
    // D3D9 defaults that differ from zero
    d->rs[7] = 1;            // ZENABLE
    d->rs[8] = 3;            // FILLMODE solid
    d->rs[9] = 2;            // SHADEMODE gouraud
    d->rs[14] = 1;           // ZWRITEENABLE
    d->rs[19] = 2;           // SRCBLEND one
    d->rs[20] = 1;           // DESTBLEND zero
    d->rs[22] = 3;           // CULLMODE ccw
    d->rs[23] = 4;           // ZFUNC lessequal
    d->rs[25] = 8;           // ALPHAFUNC always
    d->rs[168] = 0xf;        // COLORWRITEENABLE
    d->rs[171] = 1;          // BLENDOP add
    for (int i = 0; i < 20; ++i)
    {
        d->ss[i][1] = 1; d->ss[i][2] = 1; d->ss[i][3] = 1;           // address wrap
        d->ss[i][5] = 1; d->ss[i][6] = 1;                            // mag/min point
        d->ss[i][10] = 1;                                            // max anisotropy
    }
    for (int i = 0; i < 16; ++i) d->stream_freq[i] = 1;
    char buf[160];
    snprintf(buf, sizeof buf, "[d3d9] CreateDevice: %ux%u format %u, %s, behaviour %08x%c", d->pp[0], d->pp[1], d->pp[2],
             d->pp[8] ? "windowed" : "full screen", d->behavior, 10);
    fnv_host_log(buf);
    make_backbuffer(d);
    M32(A(6)) = d->obj;
    RET(0, 7);
}

void p_Direct3DCreate9(FnvCpu& s)
{
    static ComClass* c = com_class("IDirect3D9", {
        {"GetAdapterCount", d9_GetAdapterCount}, {"GetAdapterIdentifier", d9_GetAdapterIdentifier},
        {"GetAdapterModeCount", d9_GetAdapterModeCount}, {"EnumAdapterModes", d9_EnumAdapterModes},
        {"GetAdapterDisplayMode", d9_GetAdapterDisplayMode}, {"CheckDeviceType", d9_CheckDeviceType},
        {"CheckDeviceFormat", d9_CheckDeviceFormat}, {"CheckDeviceMultiSampleType", d9_CheckDeviceMultiSampleType},
        {"CheckDepthStencilMatch", d9_CheckDepthStencilMatch},
        {"CheckDeviceFormatConversion", d9_CheckDeviceFormatConversion}, {"GetDeviceCaps", d9_GetDeviceCaps},
        {"GetAdapterMonitor", d9_GetAdapterMonitor}, {"CreateDevice", d9_CreateDevice}});
    RET(com_new(c, nullptr), 1);
}

const PalEntry kD3d9[] = {{"Direct3DCreate9", p_Direct3DCreate9}, {nullptr, nullptr}};
} // namespace

const PalEntry* pal_d3d9_entries() { return kD3d9; }
const char* pal_d3d9_adapter_name()
{
    // D3DADAPTER_IDENTIFIER9 starts with Driver[512], followed by Description[512].
    return reinterpret_cast<const char*>(kIdentifier + 512);
}
D3dRing* pal_d3d_ring() { return &g_ring; }
void pal_d3d_enable_ring(uint32_t bytes)
{
    g_ring.size = bytes;
    g_ring.data = low_u32(low_calloc(1, bytes));
    g_ring.write = g_ring.read = 0;
    g_ring.enabled = 1;
}
uint32_t pal_d3d_create_texture(uint32_t device, uint32_t kind, uint32_t w, uint32_t h, uint32_t depth, uint32_t levels,
                                uint32_t usage, uint32_t fmt, uint32_t pool)
{
    return new_texture_obj(dev_of(device), kind, w, h, depth, levels, usage, fmt, pool);
}
void pal_d3d_fill_level(uint32_t texture, uint32_t face, uint32_t level, const uint8_t* data, uint32_t bytes)
{
    Tex* t = (Tex*)com_host(texture);
    if (level >= t->levels || face >= t->faces()) return;
    // Textures loaded by D3DX (nearly all of the game's) are never read back and almost never locked again: upload
    // straight from the file's bytes and keep no CPU copy for the texture's life (it doubled texture memory on top of
    // the GL copy, which on Mali is system RAM too). A later lock gets a zeroed buffer (fine for write locks).
    // FNV_TEX_SHADOW=1 keeps the copy.
    static const bool shadow = getenv("FNV_TEX_SHADOW") && atoi(getenv("FNV_TEX_SHADOW"));
    if (!shadow && !t->lv[face * t->levels + level].mem)
    {
        uint32_t row_bytes, rows, lw = t->lw(level), lh = t->lh(level), slices = t->ld(level);
        uint32_t need = pal_d3d_format_bytes(t->fmt, lw, lh, &row_bytes, &rows) * slices;
        if (bytes >= need)
        {
            emit(OP_UPLOAD_TEXTURE, {t->id, face, level, 0, 0, lw, lh, row_bytes, rows * slices}, data, need);
            return;
        }
    }
    uint32_t mem = level_mem(t, face, level);
    Level& L = t->lv[face * t->levels + level];
    memcpy((void*)(uintptr_t)mem, data, bytes < L.bytes ? bytes : L.bytes);
    upload_level(t, face, level, 0, 0, t->lw(level), t->lh(level));
}

// buffer read-back state (pal_d3d9.h), outside the file's namespace
std::atomic<bool> g_pal_buf_readback{false};
std::atomic<uint32_t> g_pal_tex_pool{1};   // Texture Size -> streaming budget (pal_d3d9.h)
std::atomic<uint32_t> g_pal_readback_done{0};
// Simple water (gfx_d3dbc.cpp d3dbc_water_look): the game answers it (Fallout 3: fo3_hooks.cpp, port.ini water=); other games
// leave the hook unset: off
bool (*g_pal_simple_water_fn)() = nullptr;
bool pal_simple_water() { return g_pal_simple_water_fn && g_pal_simple_water_fn(); }
bool (*g_pal_water_ssr_fn)() = nullptr;        // the screen-space water reflection (gfx_vk.cpp): the game's choice
bool pal_water_ssr()
{
    if (g_pal_water_ssr_fn) return g_pal_water_ssr_fn();
    const char* e = getenv("FNV_WATER_SSR");
    return e && atoi(e) != 0;
}
PalCamRec g_pal_cam[16];                  // pal_occlusion.h
std::atomic<float> g_pal_water_h{0.f};
std::atomic<uint32_t> g_pal_water_frame{0}, g_pal_water_samples{0}, g_pal_water_draws{0};   // pal_occlusion.h
std::atomic<uint32_t> g_pal_query_result[64];
std::atomic<uint32_t> g_pal_query_seq[64];

// A shader package (shaderpackage0NN.sdp: u32 version 100, count, data bytes; then per shader a 256-byte name, u32 size,
// bytecode): remember the SHA-1 of every water surface pixel shader (WATER000.pso ..). Called by CreateFileA.
void pal_d3d9_shader_package(const char* path)
{
    PalFile* f = pal_fs_open(path, "rb");
    if (!f) return;
    std::vector<uint8_t> d;
    uint8_t buf[65536];
    for (size_t n; (n = pal_fs_read(buf, sizeof buf, f)) > 0;) d.insert(d.end(), buf, buf + n);
    pal_fs_close(f);
    uint32_t found = 0;
    for (size_t o = 12; o + 0x104 <= d.size();)
    {
        char name[0x101];
        memcpy(name, d.data() + o, 0x100);
        name[0x100] = 0;
        uint32_t sz;
        memcpy(&sz, d.data() + o + 0x100, 4);
        if (o + 0x104 + sz > d.size()) break;
        const size_t len = strlen(name);
        {
            uint32_t hn[5];
            sha1(d.data() + o + 0x104, sz, hn);
            std::lock_guard<std::mutex> lk(g_water_mx);
            g_shader_names.emplace(std::array<uint32_t, 5>{hn[0], hn[1], hn[2], hn[3], hn[4]}, std::string(name));
        }
        if (!strncasecmp(name, "WATER", 5) && len > 4 && !strcasecmp(name + len - 4, ".pso"))
        {
            uint32_t h[5];
            sha1(d.data() + o + 0x104, sz, h);
            std::lock_guard<std::mutex> lk(g_water_mx);
            if (g_water_ps.insert({h[0], h[1], h[2], h[3], h[4]}).second) ++found;
        }
        o += 0x104 + sz;
    }
    char b[300];
    snprintf(b, sizeof b, "[d3d9] shader package %s: %u water pixel shaders\n", path, found);
    fnv_host_log(b);
}

// OP_OCC_MARK: see pal_d3d9.h; the occlusion depth map is taken here instead of after the transparent passes (glass)
uint32_t g_pal_world_w, g_pal_world_h;
bool g_pal_lightcap_on = false;
bool g_pal_spec_off = false;
#include "pal_display.h"
PalDisplay g_pal_display;   // pal_display.h: filled by the front end when its window opens
std::atomic<int> g_pal_gfx_api{-1};   // pal_display.h: the running renderer (0 GLES, 1 Vulkan; -1 no choice here)
void pal_d3d9_dbg_tint(uint32_t rgba)
{
#ifndef __EMSCRIPTEN__
    emit(OP_DBG_TINT, {rgba});
#endif
}
void pal_d3d9_tex_need(float rx, float ry)
{
    static const float bias = [] { const char* e = getenv("FNV_TEX_NEED_BIAS"); return e ? (float)atof(e) : 2.f; }();
    static const bool on = [] { const char* e = getenv("FNV_TEX_NEED"); return !e || atoi(e) != 0; }();
    {   // FNV_DECIMATE: the object's projected diameter in world pixels (0 = unknown)
        float w = (float)(g_pal_world_w ? g_pal_world_w : 640), h = (float)(g_pal_world_h ? g_pal_world_h : 480);
        float px = rx < 0 || ry < 0 ? 0.f : (rx * w > ry * h ? rx * w : ry * h);   // NDC radius * size = diameter
        g_obj_px = px >= 65535.f ? 0.f : px;
    }
    if (!on || rx < 0 || ry < 0) { g_tex_need = 0; return; }
    // the world's render size (lower than the back buffer with a world resolution set): what textures are sampled at
    float w = (float)(g_pal_world_w ? g_pal_world_w : 640), h = (float)(g_pal_world_h ? g_pal_world_h : 480);
    float px = (rx * w > ry * h ? rx * w : ry * h) * bias;      // NDC radius * size = projected diameter in pixels
    g_tex_need = px >= 65535.f ? 0 : px < 1.f ? 1 : (uint32_t)px;
}
void pal_d3d9_ui_begin()
{
#ifndef __EMSCRIPTEN__
    emit(OP_UI_BEGIN, {});
#endif
}
// a setting that changes which shaders are drawn (Skyrim's Interior Lighting / Specular): the renderer compiles what the
// new settings need at its next Present, under the "Compiling shaders" screen
void pal_d3d9_shader_settings() { emit(OP_SHADER_SETTINGS, {}); }
void pal_d3d9_world()
{
#ifndef __EMSCRIPTEN__
    emit(OP_WORLD, {});
#endif
}
void pal_d3d9_occ_mark()
{
#ifndef __EMSCRIPTEN__   // the browser renderer has no occlusion map
    emit(OP_OCC_MARK, {});
#endif
}

void pal_d3dx_load_surface_from_memory(FnvCpu& s) { d3dx_load_surface_from_memory(s); }   // pal_d3dx.cpp table

// the OP_CREATE_SHADER key, for the warm-up's scan of the game's shader files (gfx_shsrc.cpp)
void pal_sha1(const uint8_t* p, uint32_t n, uint32_t out[5]) { sha1(p, n, out); }
// The pixel-shader variants made here from the game's shaders (Skyrim): Interior Lighting Fast's capped-light twin,
// Specular Off's no-specular one, and both together. gfx_shsrc's scan of the shader files never finds them, so the
// renderers' warm-up asks here. ps_bind_id() above picks, per draw: outdoors the no-specular variant with Specular Off
// (if the shader has one), else the shader; indoors with Fast the no-specular capped one with Specular Off (if any),
// else the capped twin (if any), else as outdoors. From those rules, for the current settings: pal_ps_variants() maps
// any lighting shader of a list record (the game's, or a variant recorded under other settings) to the shaders drawn
// in its place, pal_ps_variant_unused() says a lighting shader is never drawn, pal_lightcap_twin() gives a variant's
// bytecode. Rebuilt when the settings change (renderer thread only).
#ifdef FNV_GAME_TES5
namespace intlight { bool fast(); bool specular(); }   // tes5_hooks.cpp: port.ini lighting= / specular=
namespace {
struct PsVariants
{
    std::unordered_map<std::string, const std::vector<uint32_t>*> by_key;   // variant SHA-1 -> its tokens
    std::unordered_map<std::string, std::vector<std::string>> of;          // lighting shader -> the shaders drawn for it
    std::unordered_set<std::string> unused;                                 // lighting shaders never drawn
    int fast = -1, spec_off = -1;                                           // the settings it was built for
};
std::mutex g_psv_mx;   // the table below: renderer and GLES link threads read it, a settings change rebuilds it
const PsVariants& ps_variants()   // with g_psv_mx held
{
    static PsVariants v;
    const bool fast = intlight::fast(), spec_off = !intlight::specular();
    if (v.fast == (int)fast && v.spec_off == (int)spec_off) return v;
    v = PsVariants{};
    v.fast = fast; v.spec_off = spec_off;
    auto* lc = lightcap_map();
    if (!lc) return v;
    auto key = [](const std::vector<uint32_t>& t) {
        uint32_t h[5];
        sha1((const uint8_t*)t.data(), (uint32_t)t.size() * 4, h);
        char k[48];
        snprintf(k, sizeof k, "%08x%08x%08x%08x%08x", h[0], h[1], h[2], h[3], h[4]);
        return std::string(k);
    };
    struct Roles { std::string alt, ns, nscap; };
    std::unordered_map<std::string, Roles> game;   // every lighting shader of the game with its variants
    for (auto& kv : *lc) { game[kv.first].alt = key(kv.second); v.by_key[game[kv.first].alt] = &kv.second; }
    for (auto& kv : g_lc_nospec)
    {
        Roles& r = game[kv.first];
        if (!kv.second.ns.empty()) { r.ns = key(kv.second.ns); v.by_key[r.ns] = &kv.second.ns; }
        if (!kv.second.nscap.empty()) { r.nscap = key(kv.second.nscap); v.by_key[r.nscap] = &kv.second.nscap; }
    }
    std::unordered_set<std::string> known, drawn;
    auto add = [&](const std::string& from, const std::string& to) {
        auto& o = v.of[from];
        if (to != from && std::find(o.begin(), o.end(), to) == o.end()) o.push_back(to);
    };
    for (auto& kv : game)
    {
        const std::string& g = kv.first; const Roles& r = kv.second;
        const std::string out = spec_off && !r.ns.empty() ? r.ns : g;
        const std::string in = fast && !r.alt.empty() ? (spec_off && !r.nscap.empty() ? r.nscap : r.alt) : out;
        drawn.insert(out); drawn.insert(in);
        known.insert(g);
        add(g, out); add(g, in);
        if (!r.alt.empty()) { known.insert(r.alt); add(r.alt, in); }
        if (!r.ns.empty()) { known.insert(r.ns); add(r.ns, out); }
        if (!r.nscap.empty()) { known.insert(r.nscap); add(r.nscap, in); }
    }
    for (const std::string& k : known) if (!drawn.count(k)) v.unused.insert(k);
    for (auto it = v.of.begin(); it != v.of.end();) it = it->second.empty() ? v.of.erase(it) : std::next(it);
    char b[200];
    snprintf(b, sizeof b, "[shader] variants for the warm-up lists: %zu lighting shaders, %zu drawn, %zu never drawn (Interior Lighting %s, Specular %s)\n",
             known.size(), drawn.size(), v.unused.size(), fast ? "Fast" : "Full", spec_off ? "Off" : "On");
    fnv_host_log(b);
    return v;
}
}  // namespace
#endif
const std::vector<uint32_t>* pal_lightcap_twin(const std::string& key)   // the tokens live as long as the process
{
#ifdef FNV_GAME_TES5
    std::lock_guard<std::mutex> lk(g_psv_mx);
    const auto& v = ps_variants();
    auto it = v.by_key.find(key);
    return it != v.by_key.end() ? it->second : nullptr;
#else
    (void)key;
    return nullptr;
#endif
}
// a lighting shader the current settings never draw (a list record naming it is not built)
bool pal_ps_variant_unused(const std::string& key)
{
#ifdef FNV_GAME_TES5
    std::lock_guard<std::mutex> lk(g_psv_mx);
    return ps_variants().unused.count(key) != 0;
#else
    (void)key;
    return false;
#endif
}
// the shaders the current settings draw in place of a list record's lighting shader (empty: itself, or not lighting)
std::vector<std::string> pal_ps_variants(const std::string& key)
{
#ifdef FNV_GAME_TES5
    std::lock_guard<std::mutex> lk(g_psv_mx);
    const auto& v = ps_variants();
    auto it = v.of.find(key);
    if (it != v.of.end()) return it->second;
#else
    (void)key;
#endif
    return {};
}
