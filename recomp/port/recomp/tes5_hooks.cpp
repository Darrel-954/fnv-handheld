#include <thread>
// Skyrim (FNV_GAME=tes5, TESV.exe 2011 edition, final 2013 patch; feasibility test 2026-12-22): the engine hooks for
// TESV.exe, the counterpart of fnv_hooks.cpp / fo3_hooks.cpp. None yet: the runtime symbols the PAL and host expect
// from the other games' hooks get neutral definitions here.
#include "fnv_recomp.h"
#include "fnv_recomp_host.h"
#include "pal.h"
#include "pal_d3d9.h"
#include "pal_display.h"
#include <mutex>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <string>
#include <map>
#include <set>
#include "pal_occlusion.h"
#include <math.h>
#include <cmath>
#include <vector>
#include <atomic>
#include <sched.h>
#include <chrono>
#include <unistd.h>
#include <sys/uio.h>
#include <sys/mman.h>
#include <time.h>

// ---- port settings (My Games/Skyrim/port.ini: key=value lines, as Fallout 3's / New Vegas's port.ini) ---------------
namespace portini {
std::string path() { return std::string(fnv_host_docs()) + "/My Games/Skyrim/port.ini"; }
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

volatile bool g_fnv_mem_pressure = false;
void animpar_flush() {}
void packmt_present() {}
void texpool_present();
int fnv_imagespace_mode() { return 0; }
PalHiZ g_pal_hiz;
bool g_pal_occlusion = false;
bool fnv_fxaa() { return getenv("FNV_FXAA") && atoi(getenv("FNV_FXAA")); }

// ---- frame cap and fps counter (as fo3_hooks.cpp: port.ini fpscap=20|30|60, fpscounter=off) ---------------------------
// Default cap 60: Skyrim's physics and scripts misbehave above 60 fps. FNV_FPS_CAP=<n> overrides (0 = none; benchmarks
// and headless runs default to 0).
namespace fpsopt {
// the cap in frames per second (0 none); the choices come from the display's refresh rate (pal_display.h)
std::atomic<int> g_cap{-1};
int cap()
{
    int c = g_cap.load(std::memory_order_relaxed);
    if (c < 0)
    {
        c = 60;
        if (const char* v = portini::get("fpscap")) if (*v >= '0' && *v <= '9' && atoi(v) >= 0) c = atoi(v);
        g_cap.store(c, std::memory_order_relaxed);
    }
    return c;
}
void set_cap(int c) { g_cap.store(c, std::memory_order_relaxed); char b[12]; snprintf(b, sizeof b, "%d", c); portini::set("fpscap", b); }
}  // namespace fpsopt
int fnv_fps_cap()
{
    static const int env = getenv("FNV_FPS_CAP") ? atoi(getenv("FNV_FPS_CAP")) : (getenv("FNV_BENCH") || getenv("FNV_HEADLESS")) ? 0 : -1;
    return env >= 0 ? env : fpsopt::cap();
}
extern std::atomic<uint32_t> g_pal_tex_pool;   // pal_d3d9.cpp
// each Present, on the game thread; only for the menu's cap (FNV_FPS_CAP, benchmarks and headless runs keep the step).
// Skyrim has no Texture Size option global to publish (unlike New Vegas / Fallout 3), so the Display menu's Texture
// Size entry (dispopt) writes port.ini texsize=large|medium|small here; default Small (32 MB) unless
// FNV_TEX_BUDGET_MB overrides it.
namespace dispopt { void apply(int k, int v); }   // below: the Display menu's entries
namespace intlight { bool specular(); }
double fnv_host_elapsed();
void texpool_present()
{
    // FNV_TEST_SPECULAR_FLIP=<s> (tests): Specular flips once, s seconds after start, as the Display menu would
    static const double flip_at = getenv("FNV_TEST_SPECULAR_FLIP") ? atof(getenv("FNV_TEST_SPECULAR_FLIP")) : 0;
    static bool flipped = false;
    if (flip_at > 0 && !flipped && fnv_host_elapsed() >= flip_at) { flipped = true; dispopt::apply(9, intlight::specular() ? 0 : 1); }
    if (!getenv("FNV_TEX_BUDGET_MB"))
    {
        const char* v = portini::get("texsize");
        g_pal_tex_pool.store(v && !strcmp(v, "large") ? 0u : v && !strcmp(v, "medium") ? 1u : 2u, std::memory_order_relaxed);
    }
}
bool fnv_fps_counter()
{
    if (getenv("FNV_FPS") && !atoi(getenv("FNV_FPS"))) return false;
    const char* v = portini::get("fpscounter");
    return !(v && !strcmp(v, "off"));
}

// bring-up probe (TES5_AFTER entries call it): tagged values, the first 40 then every 2000th per tag
#include <atomic>
#include "pal_compat.h"
extern "C" void tes5_dbg(uint32_t tag, uint32_t a, uint32_t b)
{
    static std::atomic<uint32_t> n[8];
    uint32_t k = n[tag & 7]++;
    if (k < 40 || k % 2000 == 0)
    {
        char m[120];
        snprintf(m, sizeof m, "[dbg] %u #%u: %08x %08x\n", tag, k, a, b);
        fnv_host_log(m);
        if (getenv("FNV_DBG_BT"))   // the lifted call chain (function symbols f_XXXXXXXX)
        {
            void* bt[48];
            int nb = backtrace(bt, 48);
            char** sy = backtrace_symbols(bt, nb);
            for (int i = 1; i < nb && sy; ++i) { std::string l = std::string("[dbg]   ") + sy[i] + "\n"; fnv_host_log(l.c_str()); }
            free(sy);
        }
    }
}

// ---- shadows (FNV_SHADOWS=1 keeps them; default off) ------------------------------------------------------------------
// A frame (0x0069b810) draws the scene geometry four times: the shadow-map atlas, a 3/4-size shadow-mask pre-pass, the
// main pass and a full-size R32F depth pass. With the stock Low settings the shadow map and the mask were 55% of the
// draws and 56% of the primitives (PC trace, community save outdoors: 3,152 + 1,613 of 8,684 draws), and no INI key
// turns them off (bDrawShadows / bDeferredShadows / iShadowMode / fShadowDistance=0 are read and change nothing).
// Both passes run inside 0x0069a9f0 (thiscall(arg), ret 4). Skipping engine calls in it hangs the game (its light loop
// walks lists the skipped calls fill: 0x0069af84 spun forever), so the engine runs unchanged and only its draws are
// dropped (g_pal_skip_draws, pal_d3d9.cpp): the shadow map is never drawn and the mask keeps its clear colour, "lit".
extern volatile bool g_pal_skip_draws;
void f_0069a9f0_orig(FnvCpu& s);
static bool tes5_shadows() { static const bool v = getenv("FNV_SHADOWS") && atoi(getenv("FNV_SHADOWS")); return v; }
bool g_tes5_in_shadow = false;   // inside 0x0069a9f0 with shadows off: Process(object) skips everything (FNV_SHADOW_CULL=0: not)
void f_0069a9f0(FnvCpu& s)
{
    if (tes5_shadows()) { f_0069a9f0_orig(s); return; }
    static const bool cull = !(getenv("FNV_SHADOW_CULL") && !atoi(getenv("FNV_SHADOW_CULL")));
    g_pal_skip_draws = true;
    g_tes5_in_shadow = cull;
    f_0069a9f0_orig(s);
    g_tes5_in_shadow = false;
    g_pal_skip_draws = false;
}

// ---- the full-size R32F depth pass (FNV_DEPTHPASS=0 drops its draws; default kept) ------------------------------------
// After the main pass, 0x0069b810 calls 0x00692290 (thiscall(3 args), ret 0xC), which draws the scene again into an
// R32F target (1,794 draws, 0.94M primitives in the trace above). Not separable this way: with FNV_DEPTHPASS=0 the H700
// showed an empty grey world (76 draws a frame): the call also issues the main pass's world geometry. Keep it.
void f_00692290_orig(FnvCpu& s);
void f_00692290(FnvCpu& s)
{
    static const bool drop = getenv("FNV_DEPTHPASS") && !atoi(getenv("FNV_DEPTHPASS"));
    if (!drop) { f_00692290_orig(s); return; }
    g_pal_skip_draws = true;
    f_00692290_orig(s);
    g_pal_skip_draws = false;
}

// ---- occlusion culling + draw distance (fo3_hooks.cpp / fnv_hooks.cpp namespaces occ / drawdist, same tests) ----------
// BSCullingProcess (vtable 0x0111ea6c; the main camera's cullers are BSGeometryListCullingProcess, vtable 0x010cdfb4,
// same Process): Process(object) 0x00b07c80 (thiscall, ret 4; cull mode +0x134), Process(camera, scene, set) 0x00b07e70
// (ret 0xC; camera -> +0xC, kept after the call; visible set -> +0x8; frustum from camera +0xE8). NiAVObject: world
// translate +0x78, world bound +0x88 (x, y, z, r), flags +0x98. NiCamera: m_aafWorldToCam +0xA8, frustum +0xE8 (near
// +0xF8, far +0xFC). (PC log FNV_CULL_DISC, 2026-12-23, community save outdoors.)
// Unlike New Vegas, most of the world is not culled inside Process(camera, scene, set): the scene-root list helper
// (0x00c8d8xx) culls the first root through it and the others through Process(object) with the camera already set, and
// cell/portal code does the same: of ~6,000 objects a frame on the two main cullers, ~20 were tested inside a pass. So
// the tests key on the culler's camera (+0xC) being "WorldRoot Camera" (the main view) and mode 0, whatever the caller.
// The sky's pass is never tested (its dome is drawn at the camera position behind everything).
extern volatile uint32_t g_present_count;
void f_00b07e70_orig(FnvCpu& s);
void f_00b07c80_orig(FnvCpu& s);
inline float LF32(uint32_t a) { uint32_t v = M32(a); float f; memcpy(&f, &v, 4); return f; }
static std::string tes5_name(uint32_t o)
{
    if (o < 0x10000) return "";
    uint32_t p = M32(o + 8);
    if (p < 0x10000) return "";
    std::string r;
    for (int i = 0; i < 48; ++i) { char c = (char)M8(p + i); if (!c) break; r += c; }
    return r;
}
namespace occ
{
constexpr uint32_t kCamM = 0xa8, kCamNear = 0xf8, kCamFar = 0xfc, kXlate = 0x78, kBound = 0x88;
struct Cam { uint32_t frame = ~0u; float m[16]; float n = 0, f = 0; };
Cam cams[16];
std::vector<float> lv[10];
uint32_t lw[10], lh[10], nlv = 0, map_frame = ~0u;
std::vector<float> tmp;
const Cam* cam = nullptr;
bool active = false;
uint32_t last_main = ~0u;
uint32_t tested = 0, culled = 0, frames = 0, used = 0;
const bool log = getenv("FNV_OCC_LOG") != nullptr;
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
// The bound's box corners projected (2026-12-25): the projection is linear, so the centre's clip x / y / w plus the
// three per-axis steps give the 8 corners by additions and one reciprocal each, instead of 8 matrix products and 16
// divisions (the culling wrapper was 6.4% of the clone's main thread, ~6,000 objects a frame). Rounding can differ from
// the per-corner form in the last bits; FNV_OCC_CHECK=1 runs both and counts differing decisions.
const bool occ_check = getenv("FNV_OCC_CHECK") && atoi(getenv("FNV_OCC_CHECK"));
uint32_t check_n = 0, check_diff = 0;
bool occluded_impl(uint32_t b, bool ref)
{
    const Cam& k = *cam;
    const float* m = k.m;
    float cx = LF32(b), cy = LF32(b + 4), cz = LF32(b + 8), r = LF32(b + 12);
    if (!(r > 1.5f) || !(r < 60000.f) || (cx == 0.f && cy == 0.f && cz == 0.f)) return false;
    float wc = m[12] * cx + m[13] * cy + m[14] * cz + m[15];
    float dn = wc - r;
    if (dn < k.n * 4.f + 32.f) return false;
    float x0 = 1e30f, x1 = -1e30f, y0 = 1e30f, y1 = -1e30f;
    if (ref)
        for (int i = 0; i < 8; ++i)
        {
            float px = cx + (i & 1 ? r : -r), py = cy + (i & 2 ? r : -r), pz = cz + (i & 4 ? r : -r);
            float W = m[12] * px + m[13] * py + m[14] * pz + m[15];
            if (W < k.n) return false;
            float X = (m[0] * px + m[1] * py + m[2] * pz + m[3]) / W, Y = (m[4] * px + m[5] * py + m[6] * pz + m[7]) / W;
            x0 = fminf(x0, X); x1 = fmaxf(x1, X); y0 = fminf(y0, Y); y1 = fmaxf(y1, Y);
        }
    else
    {
        // nearest corner first: if any corner is behind the near plane the test gives up, as the per-corner loop does
        const float aw = r * (fabsf(m[12]) + fabsf(m[13]) + fabsf(m[14]));
        if (wc - aw < k.n) return false;
        const float xc = m[0] * cx + m[1] * cy + m[2] * cz + m[3], yc = m[4] * cx + m[5] * cy + m[6] * cz + m[7];
        const float dx[3] = {r * m[0], r * m[1], r * m[2]}, dy[3] = {r * m[4], r * m[5], r * m[6]}, dw[3] = {r * m[12], r * m[13], r * m[14]};
        for (int i = 0; i < 8; ++i)
        {
            const float s0 = i & 1 ? 1.f : -1.f, s1 = i & 2 ? 1.f : -1.f, s2 = i & 4 ? 1.f : -1.f;
            const float W = wc + s0 * dw[0] + s1 * dw[1] + s2 * dw[2];
            const float iw = 1.f / W;
            const float X = (xc + s0 * dx[0] + s1 * dx[1] + s2 * dx[2]) * iw, Y = (yc + s0 * dy[0] + s1 * dy[1] + s2 * dy[2]) * iw;
            x0 = fminf(x0, X); x1 = fmaxf(x1, X); y0 = fminf(y0, Y); y1 = fmaxf(y1, Y);
        }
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
    static const bool dlog = getenv("FNV_OCC_LOG") && atoi(getenv("FNV_OCC_LOG")) >= 2;
    static uint32_t dn_logged = 0;
    if (dlog && g_present_count % 600 == 0 && dn_logged++ < 4000)
    {
        char b[220];
        snprintf(b, sizeof b, "[occ]   r %.0f dn %.0f rect %d..%d x %d..%d L%u zmax %.5f dmax %.0f -> %s\n", r, dn, ix0, ix1, iy0, iy1, L, zmax, dmax,
                 dn > dmax * 1.02f + 16.f ? "culled" : "kept");
        fnv_host_log(b);
    }
    return dn > dmax * 1.02f + 16.f;
}
bool occluded(uint32_t b)
{
    const bool r = occluded_impl(b, false);
    if (occ_check)
    {
        ++check_n;
        if (occluded_impl(b, true) != r) ++check_diff;
        if ((check_n & 0xfffff) == 0)
        {
            char t[120];
            snprintf(t, sizeof t, "[occ] check: %u tests, %u decisions differ from the per-corner form\n", check_n, check_diff);
            fnv_host_log(t);
        }
    }
    return r;
}
// the main camera's first test of a frame: camera of this frame, the newest usable map
void begin(uint32_t camera)
{
    uint32_t frame = g_present_count;
    if (last_main == frame) return;
    last_main = frame;
    active = false;
    Cam& c = cams[frame & 15];
    c.frame = frame;
    for (int i = 0; i < 16; ++i) c.m[i] = LF32(camera + kCamM + 4 * i);
    c.n = LF32(camera + kCamNear); c.f = LF32(camera + kCamFar);
    static int zlog;
    if (log && zlog++ < 3)
    {
        float px = LF32(camera + kXlate), py = LF32(camera + kXlate + 4), pz = LF32(camera + kXlate + 8);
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
    if (log && ++frames % 150 == 0)
    {
        char b[200];
        uint32_t nfar = 0; float zmin = 2.f, zsum = 0.f;
        for (float z : lv[0]) { nfar += z >= 0.99999f; zmin = fminf(zmin, z); zsum += z; }
        snprintf(b, sizeof b, "[occ] frame %u: map of frame %u (%ux%u: %u far, min %.5f mean %.5f), %u/150 frames culled; last frame %u tested, %u culled\n", frame, map_frame,
                 lw[0], lh[0], nfar, zmin, lv[0].empty() ? 0.f : zsum / lv[0].size(), used, tested, culled);
        fnv_host_log(b);
        used = 0;
    }
    tested = culled = 0;
    if (!g_pal_occlusion) return;
    bool ok = load_map() && cams[map_frame & 15].frame == map_frame && frame - map_frame <= 8 && c.n > 0.f && c.f > c.n;
    if (!ok) return;
    cam = &cams[map_frame & 15]; active = true; ++used;
}
}  // namespace occ
// ---- "Interior Lighting" Fast/Full (Display menu; user 2026-12-25, New Vegas's option by name) -------------------------
// Fast: in interiors, lighting pixel shaders with more than 2 point lights are bound as their 2-light twin
// (pal_d3d9.cpp lightcap_map / g_pal_lightcap_on): the extra lights are dropped, not merged (the first two of the game's
// list stay). H700, a Riverwood house at 480x360: 14.1 -> 19.3 fps. Interior =
// what the IsInInterior condition (0x0050bb10) reads: the player [0x01b2e8e4], its cell +0x40, the cell's flags +0x2c
// bit 0. Takes effect at once (per SetPixelShader). lighting=fast|full in port.ini, default fast (as New Vegas).
namespace intlight {
int g_fast = -1;   // -1: not read yet (port.ini needs the docs path from main)
bool fast()
{
    if (g_fast < 0) { const char* v = portini::get("lighting"); g_fast = !(v && !strcmp(v, "full")); }
    return g_fast;
}
// Specular On/Off (Display menu; user 2026-12-31): Off binds every lighting pixel shader with technique bit 0x400
// (Blinn-Phong for the directional and point lights, mask = normal map alpha) as the same variant without it
// (pal_d3d9.cpp ps_bind_id / g_pal_spec_off), interiors and exteriors. H700 Save 42 (Helgen Keep, Fast): +35%, only
// faint glints lost. port.ini specular=on|off, default on.
int g_spec = -1;   // -1: not read yet
bool specular()
{
    if (g_spec < 0) { const char* v = portini::get("specular"); g_spec = !(v && !strcmp(v, "off")); }
    return g_spec;
}
void frame()   // once a frame, game thread (drawdist::begin)
{
    bool in = false;
    if (uint32_t pl = M32(0x01b2e8e4u))
        if (uint32_t cell = M32(pl + 0x40)) in = (M8(cell + 0x2c) & 1) != 0;
    const bool on = in && fast();
    g_pal_spec_off = !specular();   // from the next SetPixelShader
    if (on != g_pal_lightcap_on)
    {
        g_pal_lightcap_on = on;
        static const bool log = getenv("FNV_LIGHT_LOG") != nullptr;
        if (log) fnv_host_log(on ? "[intlight] interior, Fast: 2-light shaders\n" : "[intlight] full lighting\n");
    }
}
}  // namespace intlight

// Object Fade (fLODFadeOutMultObjects, Display menu): the preset's Low (1) collapses BSFadeNode fade distances, so
// interior geometry in adjacent cells (4096 units away on the world grid) fades out indoors. Force at least 5 -- the
// vanilla default -- while the player is in an interior; exteriors keep the user's value. The multiplier lives in
// descriptor slot 0x123e520, copied by f_00434880 into five settings-struct slots (see fadefix::store).
namespace fadefix {
// fLODFadeOutMultObjects' live value: descriptor slot 0x123e520, copied by f_00434880 into five settings-struct
// slots (memory-diffed 2026-12-27: mult 1 vs 5 changes exactly these). BSFadeNode reads one of the struct copies.
// Only the struct copies are forced: the descriptor keeps the user's value, so a settings recompute indoors and the
// SkyrimPrefs.ini save both see the user's choice, not the forced 5.
const uint32_t kStruct[] = { 0x12cf4b8u, 0x12cf4bcu, 0x12cf4c8u, 0x12cf4ccu, 0x12cf4d8u };
void apply(bool interior)
{
    const float user = LF32(0x123e520u);
    const float want = interior ? fmaxf(user, 5.f) : user;
    static bool last_in = false, first = true;
    static const bool log = getenv("FNV_FADEFIX_LOG") != nullptr;
    if (log && (first || interior != last_in))
    {
        char b[160];
        snprintf(b, sizeof b, "[fadefix] interior %d user %.1f -> %.1f (struct %.1f)\n", (int)interior, user, want, LF32(kStruct[0]));
        fnv_host_log(b);
    }
    first = false; last_in = interior;
    if (LF32(kStruct[0]) != want)
    {
        uint32_t u; memcpy(&u, &want, 4);
        for (uint32_t a : kStruct) M32(a) = u;
    }
}
bool player_interior()
{
    if (uint32_t pl = M32(0x01b2e8e4u))
        if (uint32_t cell = M32(pl + 0x40)) return (M8(cell + 0x2c) & 1) != 0;
    return false;
}
}  // namespace fadefix
void f_00434880_orig(FnvCpu& s);
void f_00434880(FnvCpu& s)
{
    f_00434880_orig(s);   // settings (re)compute: descriptor -> struct copies; fadefix::apply re-forces them next frame
}
// Localized-string file loader (0x468660): loads Strings/<stem>_<lang>.STRINGS for a plugin stem ("Skyrim.esm" ->
// skyrim_english.strings, id 0x10797). After the first load, patch the character-creation prompt in place: the loaded
// table packs entries back-to-back as a 16-byte header (length incl. NUL at -4) + text, so a replacement must fit the
// original 30 bytes. FNV_KB_HINT=0 disables.
namespace kbhint {
// Resident pages only (mincore: no fault-in of the untouched arena), memmem per resident run (any alignment). Retried
// on the next few string-file loads when the prompt's table is not loaded yet. English text only: other languages log
// "not found" and keep the stock prompt.
static int tries = 0;
static bool done = false;
bool scan(uint32_t lo, uint32_t hi)
{
    static const char orig[] = "Finish and name your character?";
    static const char repl[] = "Finish & name? SEL+RStick=KB";
    static_assert(sizeof repl <= sizeof orig, "replacement must fit");
    const uint32_t pg = (uint32_t)sysconf(_SC_PAGESIZE);
    const uint32_t chunk = 64u << 20;
    std::vector<unsigned char> vec(chunk / pg);
    for (uint32_t c = lo; c < hi; c += chunk)
    {
        const uint32_t len = std::min(chunk, hi - c);
        if (mincore((void*)(uintptr_t)c, len, vec.data()) != 0) continue;
        for (uint32_t i = 0, n = len / pg; i < n;)
        {
            if (!(vec[i] & 1)) { ++i; continue; }
            uint32_t j = i;
            while (j < n && (vec[j] & 1)) ++j;
            const char* run = (const char*)(uintptr_t)(c + i * pg);
            size_t left = (size_t)(j - i) * pg;
            while (const char* hit = (const char*)memmem(run, left, orig, sizeof orig - 1))
            {
                const uint32_t a = (uint32_t)(uintptr_t)hit;
                // the loaded table's entry: 16-byte header, char count at -4; skips raw file-buffer copies
                if (a - 4 >= lo && M32(a - 4) == sizeof orig - 1)
                {
                    memcpy((void*)(uintptr_t)a, repl, sizeof repl);   // includes the NUL
                    M32(a - 4) = (uint32_t)sizeof repl - 1;
                    char b[128];
                    snprintf(b, sizeof b, "[kbhint] patched character-creation prompt at %08x\n", a);
                    fnv_host_log(b);
                    return true;
                }
                left -= (size_t)(hit + 1 - run);
                run = hit + 1;
            }
            i = j;
        }
    }
    return false;
}
void patch()
{
    if (done) return;
    if (scan(0x40000000u, 0xa7000000u)) { done = true; return; }
    if (++tries >= 8) { done = true; fnv_host_log("[kbhint] target string not found in loaded tables\n"); }
}
}  // namespace kbhint
void f_00468660_orig(FnvCpu& s);
void f_00468660(FnvCpu& s)
{
    f_00468660_orig(s);
    if (getenv("FNV_KB_HINT") == nullptr || atoi(getenv("FNV_KB_HINT")) != 0) kbhint::patch();
}
void pal_d3d9_world();   // pal_d3d9.cpp
namespace drawdist
{
const float small = getenv("FNV_SMALL_DIST") ? (float)atof(getenv("FNV_SMALL_DIST")) : 3500.f;
// port.ini drawdist=full|far|medium|near|verynear (FNV_DRAW_DIST=<units> overrides): the main view skips any object
// whose bounding sphere lies wholly beyond the distance. Skyrim's default: verynear (user, 2026-12-23).
const char* const kNames[] = {"full", "far", "medium", "near", "verynear"};
const float kUnits[] = {0.f, 40000.f, 20000.f, 10000.f, 5000.f};
int g_level = -1;
int level()
{
    if (g_level < 0)
    {
        g_level = 4;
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
float far_cur = 0.f, cx = 0, cy = 0, cz = 0;
uint32_t last = ~0u, tested = 0, culled = 0, frames = 0;
bool active = false;
// The world map's camera hangs tens of thousands of units above the player: from there the distance cull (5000 at
// verynear) removed every terrain block but the nearest and left the map fog-grey (user report and tablet screenshots
// 2026-12-24; FNV_CULL=0 showed the terrain). No distance or occlusion tests while the main camera is that far from the
// player (the player's position: [0x01b2e8e4] +0x34).
bool mapview = false;
bool interior = false;   // the player's cell is an interior (IsInInterior, 0x0050bb10): world-space distance is
                         // meaningless there (interior cells sit 4096 units apart on the world grid), so the distance
                         // test must not run indoors -- the small-object tier survived "Full" and culled neighbours
const bool log = getenv("FNV_DRAW_LOG") != nullptr;
void begin(uint32_t camera)
{
    if (last == g_present_count) return;
    last = g_present_count;
    pal_d3d9_world();   // the world is drawn this frame (texture eviction pauses while a menu hides it)
    intlight::frame();
    far_cur = dist();
    active = small > 0.f || far_cur > 0.f;
    cx = LF32(camera + occ::kXlate); cy = LF32(camera + occ::kXlate + 4); cz = LF32(camera + occ::kXlate + 8);
    interior = false;
    if (uint32_t pl = M32(0x01b2e8e4u))
        if (uint32_t cell = M32(pl + 0x40)) interior = (M8(cell + 0x2c) & 1) != 0;
    const bool was = mapview;
    mapview = false;
    if (uint32_t pl = M32(0x01b2e8e4u))
    {
        const float dx = cx - LF32(pl + 0x34), dy = cy - LF32(pl + 0x38), dz = cz - LF32(pl + 0x3c);
        mapview = dx * dx + dy * dy + dz * dz > 15000.f * 15000.f;
    }
    if (mapview) active = false;
    if (log && mapview != was) fnv_host_log(mapview ? "[dist] far camera (map): culling off\n" : "[dist] camera back near the player: culling on\n");
    if (log && ++frames % 150 == 0)
    {
        char b[160];
        snprintf(b, sizeof b, "[dist] distance %.0f, small-object distance %.0f, interior %d, last frame %u tested, %u culled\n", far_cur, small, (int)interior, tested, culled);
        fnv_host_log(b);
    }
    tested = culled = 0;
}
}  // namespace drawdist
namespace maincam
{
uint32_t cam = 0, checked = 0, sky_scene = 0;
bool in_sky = false;
const bool off = getenv("FNV_CULL") && !atoi(getenv("FNV_CULL"));   // FNV_CULL=0: no occlusion / distance tests
// the cameras found not to be the main view: several alternate (shadow, water, portal cameras), and a single "last
// checked" slot made every alternation rebuild and compare the camera's name (2026-12-25)
uint32_t others[8] = {};
uint32_t others_next = 0, others_frame = ~0u;
inline bool is_main(uint32_t c)
{
    if (c == cam) return true;
    if (!c) return false;
    if (others_frame != g_present_count)              // forgotten every frame: a freed camera's address can be reused
    {
        others_frame = g_present_count;
        for (uint32_t& o : others) o = 0;
    }
    for (uint32_t o : others) if (o == c) return false;
    if (tes5_name(c) == "WorldRoot Camera") { cam = c; return true; }
    others[others_next++ & 7] = c;
    return false;
}
}  // namespace maincam
// Objects the main view's occlusion test hid, for the actor 3D update throttle (FNV_ACTOR_OCC, default on): one 64-bit
// slot per hash of the node, node << 32 | frame, written here by the game thread and read by the AI workers without
// locks (a stale or overwritten slot only means "not known occluded": the actor updates at the full rate)
namespace occmark
{
const bool on = !getenv("FNV_ACTOR_OCC") || atoi(getenv("FNV_ACTOR_OCC"));
std::atomic<uint64_t> slot[4096];
inline uint32_t h(uint32_t node) { return (node * 2654435761u) >> 20; }
inline void mark(uint32_t node) { slot[h(node)].store((uint64_t)node << 32 | g_present_count, std::memory_order_relaxed); }
// occluded in the newest frame's (or the one before) main-view test
inline bool occluded(uint32_t node)
{
    const uint64_t v = slot[h(node)].load(std::memory_order_relaxed);
    return (uint32_t)(v >> 32) == node && g_present_count - (uint32_t)v <= 1;
}
}
// the per-object tests; true: skip the object (and its subtree)
static bool tes5_cull_object(uint32_t ecx, uint32_t o)
{
    if (maincam::off || !o || maincam::in_sky) return false;
    uint32_t c = M32(ecx + 0xc);
    if (!maincam::is_main(c) || M32(ecx + 0x134) != 0) return false;
    drawdist::begin(c);
    if (drawdist::mapview) return false;              // the world map (see drawdist::mapview)
    occ::begin(c);
    uint32_t b = o + occ::kBound;
    float bx = LF32(b), by = LF32(b + 4), bz = LF32(b + 8), r = LF32(b + 12);
    if (drawdist::active && !drawdist::interior && r > 1.5f && !(bx == 0.f && by == 0.f && bz == 0.f))
    {
        float x = bx - drawdist::cx, y = by - drawdist::cy, z = bz - drawdist::cz;
        ++drawdist::tested;
        float tier = drawdist::small <= 0.f ? 0.f : r < 150.f ? drawdist::small : (r < 500.f ? drawdist::small * 1.8f : 0.f);
        if (drawdist::far_cur > 0.f && (tier <= 0.f || tier > drawdist::far_cur)) tier = drawdist::far_cur;
        if (tier > 0.f && sqrtf(x * x + y * y + z * z) - r > tier) { ++drawdist::culled; return true; }
    }
    if (occ::active)
    {
        ++occ::tested;
        if (occ::occluded(b)) { ++occ::culled; if (occmark::on) occmark::mark(o); return true; }
    }
    return false;
}
namespace lcdump { void dump_player(); }   // defined below (diagnostic)
void f_00b07e70(FnvCpu& s)
{
    uint32_t sc = M32(s.esp + 8);
    bool sky = false;
    if (sc && maincam::is_main(M32(s.esp + 4)))
    {
        if (!maincam::sky_scene && tes5_name(sc) == "Sky") maincam::sky_scene = sc;
        sky = sc == maincam::sky_scene;
    }
    bool prev = maincam::in_sky;
    if (sky) maincam::in_sky = true;
    f_00b07e70_orig(s);
    lcdump::dump_player();
    maincam::in_sky = prev;
}
namespace culltree   // FNV_CULL_TREE=<frame>: the main view's objects of that frame, nesting depth <= 4 (diagnostics)
{
const uint32_t at = getenv("FNV_CULL_TREE") ? (uint32_t)atoi(getenv("FNV_CULL_TREE")) : 0;
int depth = 0;
uint32_t logged = 0;
void log(uint32_t c, uint32_t o, const char* via)
{
    if (!at || g_present_count != at || depth > 4 || logged > 3000 || !maincam::is_main(M32(c + 0xc))) return;
    ++logged;
    char b[200];
    snprintf(b, sizeof b, "[tree] %*s%s %08x vt %08x '%s' r %.0f wscale %.3f lscale %.3f wpos %.0f %.0f %.0f bc %.0f %.0f %.0f\n", depth * 2, "", via, o, M32(o),
             tes5_name(o).c_str(), LF32(o + 0x94), LF32(o + 0x84), LF32(o + 0x50), LF32(o + 0x78), LF32(o + 0x7c), LF32(o + 0x80), LF32(o + 0x88), LF32(o + 0x8c), LF32(o + 0x90));
    uint32_t dt = (M32(o) == 0x01117e6cu || M32(o) == 0x0111b7b4u) ? M32(o + 0xb0) : 0;   // NiTriShape, BSLODTriShape
    if (dt > 0x10000 && dt < 0xf0000000u)
    {
        snprintf(b, sizeof b, "[tree] %*s  data %08x vt %08x bound %.1f %.1f %.1f r %.1f\n", depth * 2, "", dt, M32(dt), LF32(dt + 0x10), LF32(dt + 0x14), LF32(dt + 0x18), LF32(dt + 0x1c));
        fnv_host_log(b);
    }
    fnv_host_log(b);
}
}  // namespace culltree
namespace bounddbg { extern const bool on; void arm(); }
void f_00b07c80(FnvCpu& s)
{
    if (bounddbg::on) bounddbg::arm();
    if (g_tes5_in_shadow || tes5_cull_object(s.ecx, M32(s.esp + 4))) { s.esp += 8; return; }   // ret 4
    if (culltree::at) { culltree::log(s.ecx, M32(s.esp + 4), "P"); ++culltree::depth; f_00b07c80_orig(s); --culltree::depth; return; }
    f_00b07c80_orig(s);
}

// ---- render-pass list insert (0x00cafd70) -----------------------------------------------------------------------------
// The shader accumulator files each render pass (0x00cb0f30: group entry of 24 bytes = 5 list heads + a non-empty mask
// at +0x14) through 0x00cafd70 (thiscall(list index, pass), ret 8): a sorted insert into a singly linked list (next at
// pass +0x1C) before the first pass whose key [[pass+4]+0x3C] is >= the new one's. The walk starts at the head every
// time: ~3,400 inserts a frame into lists of hundreds of passes, 15.6% of the H700 game thread (perf, community save,
// lowest settings). Here each list is mirrored by a native sorted array of (key, pass), the insertion point found by
// binary search: the same list results. The mirror is rebuilt from the list whenever the head is not the pass it
// expects (the list was emptied or changed elsewhere) and dropped at every frame. FNV_SORT_FAST=0: the original walk;
// FNV_SORT_CHECK=1: every insertion point compared with a full walk; FNV_SORT_LOG: counts.
#include <unordered_map>
#include <condition_variable>
#include <algorithm>
namespace passsort
{
const bool fast = !(getenv("FNV_SORT_FAST") && !atoi(getenv("FNV_SORT_FAST")));
const bool check = getenv("FNV_SORT_CHECK") && atoi(getenv("FNV_SORT_CHECK"));
const bool slog = getenv("FNV_SORT_LOG") != nullptr;
typedef std::vector<std::pair<uint32_t, uint32_t>> List;   // (key, pass) in list order
thread_local std::unordered_map<uint32_t, List> lists;
thread_local uint32_t frame = ~0u;
thread_local uint64_t n_ins = 0, n_rebuild = 0, n_len = 0, n_bad = 0;
inline uint32_t key(uint32_t pass) { return M32(M32(pass + 4) + 0x3c); }
}  // namespace passsort
void f_00cafd70_orig(FnvCpu& s);
void f_00cafd70(FnvCpu& s)
{
    using namespace passsort;
    if (!fast) { f_00cafd70_orig(s); return; }
    if (frame != g_present_count)
    {
        if (slog && n_ins && g_present_count % 300 == 0)
        {
            char b[200];
            snprintf(b, sizeof b, "[sort] frame %u: %llu inserts, lists of %.0f on average, %llu rebuilds, %llu check failures\n", g_present_count,
                     (unsigned long long)n_ins, (double)n_len / n_ins, (unsigned long long)n_rebuild, (unsigned long long)n_bad);
            fnv_host_log(b);
        }
        if (g_present_count % 300 == 0) n_ins = n_rebuild = n_len = 0;
        for (auto& kv : lists) kv.second.clear();
        frame = g_present_count;
    }
    const uint32_t self = s.ecx, idx = M32(s.esp + 4), node = M32(s.esp + 8);
    const uint32_t K = key(node), head = self + 4 * idx;
    List& v = lists[head];
    const uint32_t h0 = M32(head);
    if (v.empty() ? h0 != 0 : h0 != v[0].second)
    {
        ++n_rebuild;
        v.clear();
        for (uint32_t c = h0; c; c = M32(c + 0x1c))
        {
            v.emplace_back(key(c), c);
            if (v.size() > 1000000) { v.clear(); v.shrink_to_fit(); f_00cafd70_orig(s); return; }   // a cycle: not ours to fix
        }
    }
    size_t pos = std::lower_bound(v.begin(), v.end(), K, [](const std::pair<uint32_t, uint32_t>& e, uint32_t k) { return e.first < k; }) - v.begin();
    uint32_t link = pos ? v[pos - 1].second + 0x1c : head;
    uint32_t cur = M32(link);
    if (check)
    {
        uint32_t l2 = head, c2 = M32(l2);
        while (c2 && key(c2) < K) { l2 = c2 + 0x1c; c2 = M32(l2); }
        if (l2 != link && ++n_bad < 20) fnv_host_log("[sort] mirror gave a different insertion point\n");
        if (l2 != link) { link = l2; cur = c2; v.clear(); }
    }
    ++n_ins; n_len += v.size();
    M32(link) = node;
    M32(node + 0x1c) = cur;
    M32(self + 0x14) |= 1u << (idx & 31);
    if (!(check && v.empty() && M32(head) != node)) v.insert(v.begin() + pos, {K, node});
    s.eax = cur; s.ecx = idx; s.edx = 1u << (idx & 31);
    s.esp += 12;   // ret 8
}

// ---- 0x00c95070 (accumulator sub-pass, thiscall(camera, 0, accumulator list), ret 0xC): diagnostics (FNV_SUBPASS_LOG) --
// Its call returning to 0x00c95344 (mode bytes [0x01ba75fd], [0x01ba75ff] both 0: 0x00c94c30) issues the whole R32F
// depth pass (~1,650 draws, PC log). Not skippable: skipping it (tried 2026-12-23) left its passes linked in the
// accumulator lists, the next frame linked them again into a cycle and the game hung (host memory without bound in the
// pass-sort mirror's rebuild). Its draws are replaced by a depth copy in pal_d3d9.cpp instead.
extern uint32_t g_pal_dropped_rt;
extern volatile uint32_t g_draw_stats[2];
void f_00c95070_orig(FnvCpu& s);
void f_00c95070(FnvCpu& s)
{
    static const bool slog = getenv("FNV_SUBPASS_LOG") != nullptr;
    if (!slog) { f_00c95070_orig(s); return; }
    static uint32_t frame = ~0u, idx = 0;
    if (frame != g_present_count) { frame = g_present_count; idx = 0; }
    uint32_t ret = M32(s.esp), a1 = M32(s.esp + 4), a2 = M32(s.esp + 8), a3 = M32(s.esp + 12);
    uint32_t d0 = g_pal_dropped_rt, k0 = g_draw_stats[0];
    f_00c95070_orig(s);
    if (g_present_count % 600 == 0)
    {
        char b[200];
        snprintf(b, sizeof b, "[sub] frame %u call %u from %08x (%08x %08x %08x): %u dropped, %u drawn\n", g_present_count, idx, ret, a1, a2, a3,
                 g_pal_dropped_rt - d0, g_draw_stats[0] - k0);
        fnv_host_log(b);
    }
    ++idx;
}

// ---- one render pass (0x00cb0090, cdecl(pass, a, b)): skipped while its draws would be dropped ------------------------
// 0x00cb10c0 walks an accumulator list (and unlinks it) calling 0x00cb0090 per pass: technique switch (cache
// [0x01ba9348]), then 0x00cafdf0 / 0x00caf950 / 0x00cafee0 (state, constants, the draw). While the R32F depth target's
// first bind is current (g_pal_skip_rt: its draws are replaced by a depth copy, pal_d3d9.cpp) the whole pass is skipped:
// the engine's technique cache and the D3D state both stay as they were, so they still agree. The R32F pass cost
// ~12% of the H700 game thread for draws that were dropped. FNV_PASS_SKIP=0: run them.
extern bool g_pal_skip_rt;
void f_00cb0090_orig(FnvCpu& s);
void f_00cb0090(FnvCpu& s)
{
    static const bool skip = !(getenv("FNV_PASS_SKIP") && !atoi(getenv("FNV_PASS_SKIP")));
    if (skip && g_pal_skip_rt) { s.esp += 4; return; }   // cdecl: the caller pops the arguments
    f_00cb0090_orig(s);
}

// ---- native frustum test (fnv_hooks.cpp namespace fastmath's idea: hot leaves in C++) -----------------------------------
// Culling was ~22% of the H700 game thread, a third of it the self time of the frustum test 0x00ace100 and
// NiBound::WhichSide 0x00472580 (perf). Both mirror the lifted code exactly:
// WhichSide (thiscall(bound: x, y, z, r), (plane: n.xyz, constant)), ret 4: the x87 dot product (the port's x87 is
// double; products of floats are exact in double) stored to float, minus the constant stored to float; then
// d <= -r -> 2 (outside), d >= r -> 1 (inside), else 0; NaN -> 0 (the x87 compare flags as unordered).
// 0x00ace100 (thiscall(culler), (object)), ret 4: radius bits 0 -> nothing; for each of the 6 planes still active in
// the culler's mask (+0x8C, planes at +0x2C, 16 bytes each) WhichSide; 2 -> culled, 1 -> the plane's bit cleared for
// the subtree; all passed -> OnVisible (vtable +0xC4); the object's flag 0x4000000 (+0x98) set / cleared when the culler's
// byte +0x10D is set; the mask restored. FNV_FAST_CULL=0: the lifted code; FNV_FAST_CULL_CHECK=1: WhichSide compared.
void f_00472580_orig(FnvCpu& s);
void f_00ace100_orig(FnvCpu& s);
namespace fastcull
{
const bool on = !(getenv("FNV_FAST_CULL") && !atoi(getenv("FNV_FAST_CULL")));
const bool check = getenv("FNV_FAST_CULL_CHECK") && atoi(getenv("FNV_FAST_CULL_CHECK"));
uint32_t n_checked = 0, n_bad = 0;
inline uint32_t which_side(uint32_t bound, uint32_t plane)
{
    const double t0 = (double)LF32(plane + 4) * (double)LF32(bound + 4);
    const double t1 = (double)LF32(plane) * (double)LF32(bound);
    const double t2 = (double)LF32(plane + 8) * (double)LF32(bound + 8);
    const float dot = (float)((t0 + t1) + t2);
    const float d = (float)((double)dot - (double)LF32(plane + 12));
    const double r = (double)LF32(bound + 12), dd = d;
    if (!(-r < dd) && !std::isnan(dd) && !std::isnan(r)) return 2;
    if (std::isnan(dd) || std::isnan(r)) return 0;
    return dd >= r ? 1 : 0;
}
}  // namespace fastcull
void f_00472580(FnvCpu& s)
{
    if (!fastcull::on) { f_00472580_orig(s); return; }
    uint32_t r = fastcull::which_side(s.ecx, M32(s.esp + 4));
    if (fastcull::check)
    {
        uint32_t esp0 = s.esp, ecx0 = s.ecx;
        f_00472580_orig(s);
        uint32_t want = s.eax;
        s.esp = esp0; s.ecx = ecx0;
        ++fastcull::n_checked;
        if (want != r && ++fastcull::n_bad <= 20)
        {
            char b[160];
            snprintf(b, sizeof b, "[fastcull] WhichSide mismatch: lifted %u native %u (%u of %u)\n", want, r, fastcull::n_bad, fastcull::n_checked);
            fnv_host_log(b);
        }
        if (fastcull::n_checked % 2000000 == 0)
        {
            char b[120];
            snprintf(b, sizeof b, "[fastcull] %u WhichSide calls checked, %u mismatches\n", fastcull::n_checked, fastcull::n_bad);
            fnv_host_log(b);
        }
    }
    s.eax = r;
    s.esp += 8;   // ret 4
}
void f_00ace100(FnvCpu& s)
{
    if (!fastcull::on || fastcull::check) { f_00ace100_orig(s); return; }
    const uint32_t c = s.ecx, o = M32(s.esp + 4);
    if (M32(o + 0x94) != 0)
    {
        const uint32_t saved = M32(c + 0x8c);
        int i = 0;
        for (; i < 6; ++i)
        {
            const uint32_t bit = 1u << i;
            if (!(M32(c + 0x8c) & bit)) continue;
            const uint32_t r = fastcull::which_side(o + 0x88, c + 0x2c + 16 * i);
            if (r == 2) break;
            if (r == 1) M32(c + 0x8c) = M32(c + 0x8c) & ~bit;
        }
        if (i == 6)
        {
            uint32_t a = c;
            s.ecx = o;
            fnv_guest_call(s, M32(M32(o) + 0xc4), &a, 1);   // OnVisible(culler)
            if (M8(c + 0x10d)) M32(o + 0x98) = M32(o + 0x98) | 0x4000000u;
        }
        else if (M8(c + 0x10d)) M32(o + 0x98) = M32(o + 0x98) & ~0x4000000u;
        M32(c + 0x8c) = saved;
    }
    s.eax = o;
    s.esp += 8;   // ret 4
}

// ---- vector blend (0x004c1570, thiscall(this, out*, uint16 index), ret 8) ---------------------------------------------
// Picks three vec3s from the array at this+8 by the record's three words (record = this+0x14 + index*16) and writes
// out[i] = ((p1[i] + p0[i]) + p2[i]) * [0x1087c4c], each step rounded to float32 as the x87 stores did.
// FNV_FAST_4C1570=0: lifted; FNV_FAST_4C1570_CHECK=1: native vs lifted output bits compared.
void f_004c1570_orig(FnvCpu& s);
namespace fast4c1570
{
const bool on = !(getenv("FNV_FAST_4C1570") && !atoi(getenv("FNV_FAST_4C1570")));
const bool check = getenv("FNV_FAST_4C1570_CHECK") && atoi(getenv("FNV_FAST_4C1570_CHECK"));
uint32_t n_checked = 0, n_bad = 0;
inline void blend(uint32_t self, uint32_t out, uint32_t idx)
{
    const uint32_t rec = M32(self + 0x14) + idx * 16;
    const uint32_t base = M32(self + 0x8);
    const uint32_t p[3] = {base + 12u * M16(rec), base + 12u * M16(rec + 2), base + 12u * M16(rec + 4)};
    const float c = LF32(0x1087c4cu);
    for (int i = 0; i < 3; ++i)
    {
        const float v = (LF32(p[1] + 4 * i) + LF32(p[0] + 4 * i)) + LF32(p[2] + 4 * i);
        MF(out + 4 * i) = v * c;
    }
}
}  // namespace fast4c1570
void f_004c1570(FnvCpu& s)
{
    if (!fast4c1570::on) { f_004c1570_orig(s); return; }
    const uint32_t self = s.ecx, out = M32(s.esp + 4), idx = M16(s.esp + 8);
    if (!fast4c1570::check)
    {
        fast4c1570::blend(self, out, idx);
        s.eax = out;       // the lifted code leaves eax = out (loaded at 004c15a0); callers use it
        s.esp += 12;       // ret 8
        return;
    }
    uint32_t pre[3] = {M32(out), M32(out + 4), M32(out + 8)};
    fast4c1570::blend(self, out, idx);
    uint32_t nat[3] = {M32(out), M32(out + 4), M32(out + 8)};
    M32(out) = pre[0]; M32(out + 4) = pre[1]; M32(out + 8) = pre[2];
    const uint32_t esp0 = s.esp, ecx0 = s.ecx;
    f_004c1570_orig(s);
    ++fast4c1570::n_checked;
    if (M32(out) != nat[0] || M32(out + 4) != nat[1] || M32(out + 8) != nat[2])
    {
        if (++fast4c1570::n_bad <= 20)
        {
            char b[200];
            snprintf(b, sizeof b, "[fast4c1570] mismatch self=%08x out=%08x idx=%u: native %08x %08x %08x; lifted %08x %08x %08x (%u of %u)\n",
                     self, out, idx, nat[0], nat[1], nat[2], M32(out), M32(out + 4), M32(out + 8),
                     fast4c1570::n_bad, fast4c1570::n_checked);
            fnv_host_log(b);
        }
    }
    if (fast4c1570::n_checked % 2000000 == 0)
    {
        char b[120];
        snprintf(b, sizeof b, "[fast4c1570] %u calls checked, %u mismatches\n", fast4c1570::n_checked, fast4c1570::n_bad);
        fnv_host_log(b);
    }
    s.esp = esp0 + 12;   // orig already added 8 (ret 8); restore to the native convention
    s.ecx = ecx0;
}

// ---- hash-table lookup (0x00458550, thiscall(this, table, mask, key_ptr, out*), ret 0x10) -------------------------------
// Bucket = table + 12 * ((this[1] - 1) & mask); walk the chain at bucket+8 comparing node[0] to **key_ptr until a
// match (write node[4] to *out, return 1) or the chain ends at this[4] / an empty bucket (return 0).
// FNV_FAST_458550=0: lifted; FNV_FAST_458550_CHECK=1: native vs lifted eax/out compared.
void f_00458550_orig(FnvCpu& s);
namespace fast458550
{
const bool on = !(getenv("FNV_FAST_458550") && !atoi(getenv("FNV_FAST_458550")));
const bool check = getenv("FNV_FAST_458550_CHECK") && atoi(getenv("FNV_FAST_458550_CHECK"));
uint32_t n_checked = 0, n_bad = 0;
// Returns the low byte for eax; edx/ecx end-state mimics the lifted body (callers reuse eax's upper bytes).
inline uint32_t lookup(uint32_t self, uint32_t table, uint32_t mask, uint32_t key_ptr, uint32_t out, uint32_t& edx, uint32_t& ecx)
{
    if (table == 0) return 0;
    uint32_t node = table + 12u * ((M32(self + 4) - 1) & mask);
    edx = node;
    if (M32(node + 8) == 0) return 0;
    const uint32_t key = M32(key_ptr);   // arg3 points directly at the key value
    for (;;)
    {
        if (M32(node) == key) { M32(out) = M32(node + 4); ecx = out; edx = node; return 1; }
        node = M32(node + 8);
        edx = node;
        if (node == M32(self + 0x10)) return 0;
    }
}
}  // namespace fast458550
void f_00458550(FnvCpu& s)
{
    if (!fast458550::on) { f_00458550_orig(s); return; }
    const uint32_t self = s.ecx, table = M32(s.esp + 4), mask = M32(s.esp + 8), key_ptr = M32(s.esp + 12), out = M32(s.esp + 16);
    if (!fast458550::check)
    {
        uint32_t edx = s.edx, ecx = s.ecx;
        const uint32_t r = fast458550::lookup(self, table, mask, key_ptr, out, edx, ecx);
        s.eax = (s.eax & ~0xffu) | r;   // only al is set by the lifted body
        s.edx = edx; s.ecx = ecx;
        s.esp += 20;   // ret 0x10
        return;
    }
    const uint32_t pre_out = M32(out), pre_eax = s.eax, pre_edx = s.edx, pre_ecx = s.ecx;
    uint32_t edx = pre_edx, ecx = pre_ecx;
    const uint32_t nat = fast458550::lookup(self, table, mask, key_ptr, out, edx, ecx);
    const uint32_t nat_out = M32(out), nat_eax = (pre_eax & ~0xffu) | nat;
    M32(out) = pre_out;
    s.eax = pre_eax; s.edx = pre_edx; s.ecx = pre_ecx;
    const uint32_t esp0 = s.esp, ecx0 = s.ecx;
    f_00458550_orig(s);
    ++fast458550::n_checked;
    if ((s.eax & 0xffu) != nat || M32(out) != nat_out)
    {
        if (++fast458550::n_bad <= 20)
        {
            char b[200];
            snprintf(b, sizeof b, "[fast458550] mismatch self=%08x table=%08x mask=%08x key_ptr=%08x out=%08x: native al=%u out=%08x; lifted al=%u out=%08x (%u of %u)\n",
                     self, table, mask, key_ptr, out, nat, nat_out, s.eax & 0xffu, M32(out), fast458550::n_bad, fast458550::n_checked);
            fnv_host_log(b);
        }
    }
    if (fast458550::n_checked % 2000000 == 0)
    {
        char b[120];
        snprintf(b, sizeof b, "[fast458550] %u calls checked, %u mismatches\n", fast458550::n_checked, fast458550::n_bad);
        fnv_host_log(b);
    }
    s.esp = esp0 + 20;   // orig already added 0x10 (ret 0x10); restore to the native convention
    s.ecx = ecx0;
}

// ---- the culler's other Process (0x00b07f40, thiscall(object), ret 4): same tests -------------------------------------
// A non-virtual twin of Process(object) (same mode / flag tests, then the culler's vtable +0x54: geometry appended
// directly) that the scene-root helper 0x00c8d8d0 calls for some objects: shadow work and the main view's draw
// distance / occlusion went past it (H700: 3.5% of the game thread, part of it inside the shadow function).
void f_00b07f40_orig(FnvCpu& s);
void f_00b07f40(FnvCpu& s)
{
    if (g_tes5_in_shadow || tes5_cull_object(s.ecx, M32(s.esp + 4))) { s.esp += 8; return; }   // ret 4
    if (culltree::at) culltree::log(s.ecx, M32(s.esp + 4), "T");
    f_00b07f40_orig(s);
}

// ---- geometry list -> accumulator (0x00b1f790, thiscall(list), ret 4): skipped inside the shadow function -------------
// The shadow function's 0x00691fe0 files the main view's culled geometry list (it is walked, not consumed: the main
// pass files it again in 0x00692290) into two accumulators for the shadow-mask pre-pass, whose draws are dropped with
// shadows off: 5.5% of the H700 game thread for nothing. With shadows off it returns at once inside 0x0069a9f0.
void f_00b1f790_orig(FnvCpu& s);
void f_00b1f790(FnvCpu& s)
{
    if (g_tes5_in_shadow) { s.esp += 8; return; }   // ret 4
    f_00b1f790_orig(s);
}

// ---- NiBound::LoadBinary (0x00ac42f0, thiscall(stream), ret 4): diagnostics for the squared-radius bug ----------------
#include <signal.h>
#include <ucontext.h>
#include <sys/mman.h>
namespace bounddbg
{
const bool on = getenv("FNV_BOUND_LOG") != nullptr;
uint32_t watch = 0;          // the radius word of the first thicket bound
volatile bool armed = false, found = false;
struct sigaction old_sa;
inline uintptr_t page() { return (uintptr_t)watch & ~(uintptr_t)4095; }
void arm() { if (watch && !found && !armed) { armed = true; mprotect((void*)page(), 4096, PROT_READ); } }
#ifdef __x86_64__
struct sigaction old_trap;
void trap(int, siginfo_t*, void* uc)   // after the single step: protect the page again
{
    ((ucontext_t*)uc)->uc_mcontext.gregs[REG_EFL] &= ~0x100;
    if (!found) { armed = true; mprotect((void*)page(), 4096, PROT_READ); }
}
#endif
void handler(int sig, siginfo_t* si, void* uc)
{
    uintptr_t a = (uintptr_t)si->si_addr;
    if (watch && a >= page() && a < page() + 4096)
    {
        mprotect((void*)page(), 4096, PROT_READ | PROT_WRITE);
        armed = false;
#ifdef __x86_64__
        if (!(a + 12 >= watch && a < (uintptr_t)watch + 4))   // another write in the page: step it, then protect again
        {
            ((ucontext_t*)uc)->uc_mcontext.gregs[REG_EFL] |= 0x100;
            return;
        }
#endif
        if (a + 12 >= watch && a < (uintptr_t)watch + 4)
        {
            found = true;
            void* bt[40];
            int nb = backtrace(bt, 40);
            char m[1200];
            int k = snprintf(m, sizeof m, "[bound] radius written (was %.4f): host pcs", LF32(watch));
            for (int i = 0; i < nb && k < (int)sizeof m - 24; ++i) k += snprintf(m + k, sizeof m - k, " %p", bt[i]);
            snprintf(m + k, sizeof m - k, "\n");
            fnv_host_log(m);
        }
        return;
    }
    if (old_sa.sa_flags & SA_SIGINFO) old_sa.sa_sigaction(sig, si, uc);
    else if (old_sa.sa_handler != SIG_DFL && old_sa.sa_handler != SIG_IGN) old_sa.sa_handler(sig);
    else { signal(sig, SIG_DFL); raise(sig); }
}
}
void f_00ac42f0_orig(FnvCpu& s);
void f_00ac42f0(FnvCpu& s)
{
    uint32_t b = s.ecx;
    f_00ac42f0_orig(s);
    if (!bounddbg::on) return;
    static uint32_t n = 0;
    float z = LF32(b + 8), r = LF32(b + 12);
    if (fabsf(z - 63.2105f) < 0.01f && n++ < 4)
    {
        char m[160];
        snprintf(m, sizeof m, "[bound] loaded at %08x: center z %.4f radius %.4f\n", b, z, r);
        fnv_host_log(m);
        if (!bounddbg::watch)
        {
            bounddbg::watch = b + 12;
            struct sigaction sa{};
            sa.sa_sigaction = bounddbg::handler;
            sa.sa_flags = SA_SIGINFO | SA_NODEFER;
            sigaction(SIGSEGV, &sa, &bounddbg::old_sa);
#ifdef __x86_64__
            struct sigaction st{};
            st.sa_sigaction = bounddbg::trap;
            st.sa_flags = SA_SIGINFO | SA_NODEFER;
            sigaction(SIGTRAP, &st, &bounddbg::old_trap);
#endif
        }
    }
    bounddbg::arm();
}

// ---- memory reclaim (New Vegas fnv_hooks.cpp f_00878110 / Fallout 3 fo3_mem_tick: the same triggers) -------------------
// Skyrim frees memory only on its own schedule (fast travel, its allocator's failure path, which never fails here), so
// on the 1 GB handhelds rss + zram grow with every cell visited. The console's PurgeCellBuffers ("pcb", CommandInfo at
// 0x012525c0, execute 0x0051bcf0) calls TES::PurgeBufferedCells 0x00436740 (thiscall on TES [0x01b2e864]): it unloads
// the buffered (not the attached) cells, then compacts the memory manager (0x00a481c0 on 0x01b418b0). The port calls it
// from the main thread's input poll (pal_start_tick: where the console's commands run) on kernel pressure
// (g_fnv_mem_pressure, host_linux.cpp) at most every FNV_MEM_GC_SECS (6), or when rss+swap is over FNV_MEM_SOFT_MB
// (Skyrim default 750: a loaded exterior sits at ~700) at most every FNV_MEM_EVERY (45; 0 = off); never while a
// loading menu is open (LoadingMenu, found by its constructor 0x0086f010, flag 0x40: New Vegas's loading thread
// crashed after a reclaim burst). FNV_MEM_GC=0 off; FNV_MEM_FORCE=<s> purges every s seconds (tests).
double fnv_host_elapsed();
void fnv_host_mem_kb(long* rss, long* swap);
namespace memgc
{
uint32_t menu = 0;   // the LoadingMenu: made once and kept (its flags +0x10 have 0x2, do not delete on close)
// open: menu flag 0x40 (what the menu manager's open test 0x00a5ce90 reads; seen set exactly while a load runs)
bool loading() { return menu && (M32(menu + 0x10) & 0x40u); }
}
bool fnv_loading_screen() { return memgc::loading(); }   // pal_d3d9.cpp: no FPS cap on loading screens (pal_kernel.cpp: FNV_LOAD_UNCAP)
void f_0086f010_orig(FnvCpu& s);
void f_0086f010(FnvCpu& s) { const uint32_t self = s.ecx; f_0086f010_orig(s); memgc::menu = self; }   // LoadingMenu::LoadingMenu
void f_0086f290_orig(FnvCpu& s);
void f_0086f290(FnvCpu& s) { f_0086f290_orig(s); if (s.eax >= 0x10000u) memgc::menu = s.eax; }   // LoadingMenu accessor: the factory path
void f_0086f0a0_orig(FnvCpu& s);
void f_0086f0a0(FnvCpu& s) { if (s.ecx == memgc::menu) memgc::menu = 0; f_0086f0a0_orig(s); }        // LoadingMenu::~LoadingMenu
// ---- teleport (tests): FNV_INPUT_FIFO lines "coc <cell>" (or "con <any command>") are typed into the console by the main-thread tick below,
// driven by the console's real state (its menu flag 0x40, as the LoadingMenu's; the Console is made by 0x00846f50):
// open it if closed (key 0x29), type the command one key per frame, Enter. Calling CenterOnCell (0x007475f0 on the
// player [0x01b2e8e4], what the console's execute 0x00536dd0 does) from the input poll instead froze the game: the
// console runs commands from the menu system's message processing. Typing blind failed when the console's state
// was not what the script assumed.
void pal_input_key(int dik, bool down);
namespace tele
{
std::mutex mx;
std::string pending;
uint32_t console = 0;
int state = 0, wait = 0; size_t pos = 0; std::string cmd; bool key_up = false; int up_key = 0;
bool open() { return console && (M32(console + 0x10) & 0x40u); }
int scan(char c)
{
    static const char* rows[] = {"1234567890", "qwertyuiop", "asdfghjkl", "zxcvbnm"};
    static const int base[] = {0x02, 0x10, 0x1e, 0x2c};
    if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    if (c == ' ') return 0x39;
    for (int r = 0; r < 4; ++r) if (const char* q = strchr(rows[r], c)) return base[r] + (int)(q - rows[r]);
    return 0;
}
}
void f_00846f50_orig(FnvCpu& s);
void f_00846f50(FnvCpu& s) { const uint32_t self = s.ecx; f_00846f50_orig(s); tele::console = self; }   // Console::Console
void fnv_console_request(const char* cmd)   // FNV_INPUT_FIFO "con <command>": any console command (e.g. tdetect)
{
    { std::lock_guard<std::mutex> lk(tele::mx); tele::pending = cmd; }
    char b[200]; snprintf(b, sizeof b, "[tele] request: %s\n", cmd); fnv_host_log(b);
}
void fnv_teleport_request(const char* name) { fnv_console_request(("coc " + std::string(name)).c_str()); }
// FNV_INPUT_FIFO "con edid <EditorID>" (diagnostics): the editor-ID map (TESForm lookup 0x00653dc0: capacity
// [0x01270854], 12-byte entries {key, form, next} at [0x01270868]) fill and the lookup's answer, instead of typing it
static void edid_probe(FnvCpu& s, const std::string& name)
{
    uint32_t cap = M32(0x01270854u), ent = M32(0x01270868u), used = 0;
    for (uint32_t i = 0; ent && i < cap; ++i) if (M32(ent + 12 * i + 8)) ++used;
    void* str = low_alloc(name.size() + 1);
    memcpy(str, name.c_str(), name.size() + 1);
    uint32_t a[1] = {(uint32_t)(uintptr_t)str};
    uint32_t form = fnv_guest_call(s, 0x00653dc0u, a, 1);
    char b[220];
    snprintf(b, sizeof b, "[edid] map %u of %u slots used; %s -> form %08x (type %02x, id %08x)\n", used, cap, name.c_str(), form,
             form ? M8(form + 0x12) : 0, form ? M32(form + 0xc) : 0);
    fnv_host_log(b);
    low_free(str);
    if (form && M8(form + 0x12) == 0x80)
    {   // play it as the animation-event handler 0x004587f0 does: BuildSoundDataFromDescriptor 0x00b9cb60(handle,
        // descriptor + 0x14, 0x10) on the audio manager, then BSSoundHandle::Play 0x00b99ed0
        uint32_t h = (uint32_t)(uintptr_t)low_calloc(1, 16);
        M32(h) = 0xffffffffu;
        uint32_t ecx0 = s.ecx;
        s.ecx = fnv_guest_call(s, 0x00b9a5d0u, nullptr, 0);
        uint32_t args[3] = {h, form + 0x14, 0x10};
        uint32_t built = fnv_guest_call(s, 0x00b9cb60u, args, 3) & 0xff;
        uint32_t id = M32(h);
        s.ecx = h;
        uint32_t played = fnv_guest_call(s, 0x00b99ed0u, nullptr, 0) & 0xff;
        s.ecx = ecx0;
        snprintf(b, sizeof b, "[edid] %s: build %u (sound id %08x, state %u), play %u\n", name.c_str(), built, id, M32(h + 8), played);
        fnv_host_log(b);
    }
    // the audio manager's listener (0x00b9a660 -> 0x00ba0ad0 on [0x01b9ed0c], what the sound audibility box test 0x00653af0 uses)
    // and the player's position (TESObjectREFR +0x34)
    uint32_t am = M32(0x01b9ed0cu), lp = 0;
    if (am) lp = fnv_guest_call(s, 0x00b9a660u, nullptr, 0);   // loads [0x01b9ed0c], tail-jumps to 0x00ba0ad0
    uint32_t pl = M32(0x01b2e8e4u);
    auto f = [](uint32_t a) { float v; uint32_t u = M32(a); memcpy(&v, &u, 4); return v; };
    snprintf(b, sizeof b, "[edid] audio manager %08x listener %08x: %.0f %.0f %.0f; player %.0f %.0f %.0f\n", am, lp,
             lp ? f(lp) : 0.f, lp ? f(lp + 4) : 0.f, lp ? f(lp + 8) : 0.f, pl ? f(pl + 0x34) : 0.f, pl ? f(pl + 0x38) : 0.f, pl ? f(pl + 0x3c) : 0.f);
    fnv_host_log(b);
    if (pl)
    {   // the node a SoundPlay animation event follows (0x004587f0: the reference's vtable +0x1c0) and its world
        // translate (NiAVObject +0x7c); and the local translate (+0x48)
        uint32_t ecx0 = s.ecx;
        s.ecx = pl;
        uint32_t node = fnv_guest_call(s, M32(M32(pl) + 0x1c0), nullptr, 0);
        s.ecx = ecx0;
        snprintf(b, sizeof b, "[edid] player 3D %08x: world %.0f %.0f %.0f (+0x7c), local %.0f %.0f %.0f (+0x48)\n", node,
                 node ? f(node + 0x7c) : 0.f, node ? f(node + 0x80) : 0.f, node ? f(node + 0x84) : 0.f, node ? f(node + 0x48) : 0.f,
                 node ? f(node + 0x4c) : 0.f, node ? f(node + 0x50) : 0.f);
        fnv_host_log(b);
    }
}
// FNV_SOUNDEV_LOG=3: per frame, the player's 3D root (the node its sounds follow, vtable +0x1c0) and how often its
// world translate (+0x78) reads as the origin
static void node_watch(FnvCpu& s)
{
    static const bool on = getenv("FNV_SOUNDEV_LOG") && atoi(getenv("FNV_SOUNDEV_LOG")) >= 3;
    if (!on) return;
    uint32_t pl = M32(0x01b2e8e4u);
    if (!pl) return;
    static uint32_t frames, zero, last_node, changes;
    uint32_t ecx0 = s.ecx;
    s.ecx = pl;
    uint32_t node = fnv_guest_call(s, M32(M32(pl) + 0x1c0), nullptr, 0);
    s.ecx = ecx0;
    if (!node) return;
    if (node != last_node) { ++changes; last_node = node; }
    ++frames;
    if (M32(node + 0x78) == 0 && M32(node + 0x7c) == 0) ++zero;
    if (frames % 300 == 0)
    {
        char b[160];
        snprintf(b, sizeof b, "[nodewatch] player root %08x: world at the origin in %u of %u frames, %u node changes\n", node, zero, frames, changes);
        fnv_host_log(b);
    }
}
static void tele_tick(FnvCpu& s)
{
    node_watch(s);
    using namespace tele;
    if (key_up) { pal_input_key(up_key, false); key_up = false; return; }   // a tap: down this frame, up the next
    auto tap = [](int k) { pal_input_key(k, true); key_up = true; up_key = k; };
    switch (state)
    {
    case 0:
    {
        std::string n;
        { std::lock_guard<std::mutex> lk(mx); n.swap(pending); }
        if (n.empty()) return;
        if (n.rfind("edid ", 0) == 0) { edid_probe(s, n.substr(5)); return; }
        cmd = n; pos = 0; wait = 0;
        if (open()) state = 2;
        else { tap(0x29); state = 1; }
        return;
    }
    case 1:   // waiting for the console to open
        if (open()) { state = 2; return; }
        if (++wait > 90) { fnv_host_log("[tele] console did not open\n"); state = 0; }
        else if (wait % 30 == 0) tap(0x29);
        return;
    case 2:   // typing
        if (pos < cmd.size()) { if (int k = scan(cmd[pos++])) tap(k); return; }
        tap(0x1c); state = 3; wait = 0;
        { char b[160]; snprintf(b, sizeof b, "[tele] typed: %s\n", cmd.c_str()); fnv_host_log(b); }
        return;
    case 3:   // after Enter: close the console if the command left it open (a load closes it)
        if (++wait < 20) return;
        if (open()) tap(0x29);
        state = 0;
        return;
    }
}
void tes5_mem_tick(FnvCpu& s)
{
    static const bool on = !getenv("FNV_MEM_GC") || atoi(getenv("FNV_MEM_GC"));
    static const bool mlog = getenv("FNV_MEM_LOG") != nullptr;
    if (mlog && memgc::menu)
    {
        static uint32_t prev = ~0u; const uint32_t f = M32(memgc::menu + 0x10);
        if (f != prev) { prev = f; char b[96]; snprintf(b, sizeof b, "[mem] loading menu flags %08x\n", f); fnv_host_log(b); }
    }
    // the controller: Skyrim looks for one (XInputGetCapabilities on pads 0-3, 0x00a6b5c0) only while bGamepadEnable
    // (a setting without an INI section, value byte 0x012c3650; its launcher normally turns it on) is set: on during
    // the first frames when the device has a pad (FNV_PAD=0: keyboard only); a later change in the game's menu stands
    {
        extern bool pal_gamepad_connected();
        static int pad_ticks;
        static const bool pad_ok = !(getenv("FNV_PAD") && !atoi(getenv("FNV_PAD")));
        if (pad_ok && pad_ticks < 600 && pal_gamepad_connected()) { ++pad_ticks; M8(0x012c3650u) = 1; }
    }
    // FNV_GOD=1 (unattended walk tests): god mode, the byte the console's tgm (ToggleGodMode, execute 0x0053c9d0) flips
    static const bool god = getenv("FNV_GOD") && atoi(getenv("FNV_GOD"));
    if (god) M8(0x01b398c5u) = 1;
    if (!memgc::loading()) tele_tick(s);
    if (!on || memgc::loading()) return;
    const uint32_t tes = M32(0x01b2e864u);
    if (!tes) return;
    static const double gc_secs = getenv("FNV_MEM_GC_SECS") ? atof(getenv("FNV_MEM_GC_SECS")) : 6.0;
    // the soft floor is off by default (FNV_MEM_EVERY=45 turns it on): on the 10-stop teleport route (routes 7, 8, 12)
    // every soft-floor purge, with or without the engine passes, freed 0-3 MB and half of them stalled 1.0-1.8 s; the
    // game's own heap stops growing at ~300 MB (it reuses its memory); the growth is the GL driver's (docs/skyrim.md)
    static const double every_secs = getenv("FNV_MEM_EVERY") ? atof(getenv("FNV_MEM_EVERY")) : 0.0;
    static const long soft_mb = getenv("FNV_MEM_SOFT_MB") ? atol(getenv("FNV_MEM_SOFT_MB")) : 750;
    static const double force = getenv("FNV_MEM_FORCE") ? atof(getenv("FNV_MEM_FORCE")) : 0.0;
    const double now = fnv_host_elapsed();
    static double last_gc = 0.0, last_check = 0.0;
    char why[96] = "";
    if (force > 0) { if (now - last_gc < force) return; snprintf(why, sizeof why, "forced (FNV_MEM_FORCE)"); }
    else if (g_fnv_mem_pressure) { if (now - last_gc < gc_secs) return; snprintf(why, sizeof why, "kernel pressure"); }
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
    const uint32_t eax = s.eax, ecx = s.ecx, edx = s.edx;
    // the engine's own reclaim, which it runs only when an allocation fails (0x00a48cfc; never here, the arena has room):
    // 0x00687b10 thiscall on the MemoryManager 0x01b418b0, (heap, pass, bool* first) -> next pass, jump table 0x00687dec:
    // 0 main-thread TES step (0x00431400), 1 releases the virtual-memory block cache (0x00a49450 -> 0x00a49800,
    // MEM_RELEASE = pages back here), 2 0x005a3ec0/0x005a2ec0, 4 0x00690280 then 3 = cache flushes + heap trims
    // (0x00a481a0/0x00a481c0), 5 heavy (purge buffered cells, then 4), 6/7 sleep-and-retry. FNV_MEM_PASSES (0-4;
    // -1 = none, the default: they freed nothing measurable on the route) picks the last pass run; buffered cells are
    // purged after them.
    static const int passes = getenv("FNV_MEM_PASSES") ? atoi(getenv("FNV_MEM_PASSES")) : -1;
    if (passes >= 0)
    {
        uint8_t* first = (uint8_t*)low_calloc(1, 4);
        const uint32_t fp = low_u32(first);
        for (int p = 0; p <= passes && p <= 4; ++p)
        {
            M8(fp) = 1;
            s.ecx = 0x01b418b0u;
            const uint32_t a[3] = {0, (uint32_t)p, fp};
            fnv_guest_call(s, 0x00687b10u, a, 3);
        }
        low_free(first);
    }
    s.ecx = tes;
    fnv_guest_call(s, 0x00436740u, nullptr, 0);
    s.eax = eax; s.ecx = ecx; s.edx = edx;
    long rss1, swap1;
    fnv_host_mem_kb(&rss1, &swap1);
    static int nlog;
    if (nlog++ < 40)
    {
        char b[220];
        snprintf(b, sizeof b, "[mem] gc: %s; passes + purge buffered cells in %.0f ms: rss %ld -> %ld MB, swap %ld -> %ld MB\n", why,
                 (fnv_host_elapsed() - now) * 1000.0, rss0 >> 10, rss1 >> 10, swap0 >> 10, swap1 >> 10);
        fnv_host_log(b);
    }
}

// ---- cold mesh arrays (FNV_MESH_COLD=2 by default since 2027-01-01; 1 = MADV_COLD, 0 = off) ---------------------------
// Skyrim keeps every loaded NiTriShapeData's arrays (positions, normals + tangents + bitangents, colours, UVs,
// indices: ~54 MB on PC Save 32) next to the GPU buffers made from them, and re-reads them only now and then (mesh
// particle emitters, decal picks, re-instancing from the model cache: FNV_MESH_TRACE). Scattered through the engine
// heaps they share pages with hot data, so the kernel never swaps them. NiTriShapeData::LoadBinary (0x00ac3290, vtable
// slot 20) is hooked: once it has read a mesh, its arrays are copied into one region of their own (a guest-addressable
// block from the port's low arena, own allocator) and the engine copies freed (DoHeapFree 0x00a487b0 on the
// MemoryManager 0x01b418b0). Nothing else holds the pointers yet, so there is no race. DoHeapFree of a region block
// goes to the region's allocator. Every FNV_MESH_COLD_SECS (20) the region gets MADV_COLD (FNV_MESH_COLD=2:
// MADV_PAGEOUT), so idle pages go to zram first; a read pages them back in. "[meshcold]" lines: live MB, blocks, frees.
#ifndef MADV_COLD
#define MADV_COLD 20
#endif
#ifndef MADV_PAGEOUT
#define MADV_PAGEOUT 21
#endif
namespace meshcold
{
const int mode = [] { const char* e = getenv("FNV_MESH_COLD"); return e ? atoi(e) : 2; }();
constexpr uint32_t kSize = 256u << 20;
uint32_t base = 0, bump = 0;
std::mutex mx;
std::map<uint32_t, std::vector<uint32_t>> freel;   // block size -> offsets
std::unordered_map<uint32_t, uint32_t> live;       // offset -> block size
uint64_t live_bytes = 0, n_alloc = 0, n_free = 0, n_full = 0, n_meshes = 0, moved_bytes = 0;
inline bool owns(uint32_t a) { return base && a >= base && a < base + kSize; }
uint32_t size_of(uint32_t a)   // a live block's size (rounded), 0 if a is not one
{
    std::lock_guard<std::mutex> lk(mx);
    auto it = live.find(a - base);
    return it == live.end() ? 0 : it->second;
}
uint32_t round_size(uint32_t n) { return n <= 4096 ? (n + 63) & ~63u : (n + 4095) & ~4095u; }
uint32_t alloc(uint32_t n)
{
    const uint32_t sz = round_size(n);
    std::lock_guard<std::mutex> lk(mx);
    uint32_t off;
    auto it = freel.find(sz);
    if (it != freel.end() && !it->second.empty()) { off = it->second.back(); it->second.pop_back(); }
    else
    {
        if (bump + sz > kSize) { ++n_full; return 0; }
        off = bump; bump += sz;
    }
    live[off] = sz; live_bytes += sz; ++n_alloc;
    return base + off;
}
bool free_(uint32_t a)
{
    std::lock_guard<std::mutex> lk(mx);
    auto it = live.find(a - base);
    if (it == live.end()) return false;
    const uint32_t off = it->first, sz = it->second;
    live.erase(it); live_bytes -= sz; ++n_free;
    if (sz >= 4096) madvise((void*)(uintptr_t)(base + off), sz, MADV_DONTNEED);   // its pages go back now
    freel[sz].push_back(off);
    return true;
}
void engine_free(FnvCpu& s, uint32_t p)
{
    const uint32_t ecx = s.ecx;
    s.ecx = 0x01b418b0u;
    const uint32_t a[2] = {p, 0};
    fnv_guest_call(s, 0x00a487b0u, a, 2);
    s.ecx = ecx;
}
void move(FnvCpu& s, uint32_t field, uint32_t bytes)
{
    const uint32_t p = M32(field);
    if (p < 0x10000u || owns(p) || !bytes) return;
    const uint32_t d = alloc(bytes);
    if (!d) return;
    memcpy((void*)(uintptr_t)d, (const void*)(uintptr_t)p, bytes);
    M32(field) = d;
    engine_free(s, p);
    std::lock_guard<std::mutex> lk(mx); moved_bytes += bytes;
}
void reporter()
{
    const char* e = getenv("FNV_MESH_COLD_SECS");
    const int secs = e ? std::max(1, atoi(e)) : 20;
    for (;;)
    {
        std::this_thread::sleep_for(std::chrono::seconds(secs));
        uint32_t used; uint64_t lb, na, nf, nfull, nm, mb;
        { std::lock_guard<std::mutex> lk(mx); used = bump; lb = live_bytes; na = n_alloc; nf = n_free; nfull = n_full; nm = n_meshes; mb = moved_bytes; }
        int r = used ? madvise((void*)(uintptr_t)base, (used + 4095) & ~4095u, mode == 2 ? MADV_PAGEOUT : MADV_COLD) : 0;
        // resident share of the used part
        size_t res = 0;
        if (used)
        {
            std::vector<unsigned char> v((used + 4095) / 4096);
            if (mincore((void*)(uintptr_t)base, (used + 4095) & ~4095u, v.data()) == 0) for (unsigned char c : v) res += c & 1;
        }
        char b[256];
        snprintf(b, sizeof b, "[meshcold] %llu meshes moved (%.1f MB), live %.1f MB in %llu blocks (%llu freed), region %.1f MB used, %.1f MB resident%s%s\n",
                 (unsigned long long)nm, mb / 1048576.0, lb / 1048576.0, (unsigned long long)(na - nf), (unsigned long long)nf, used / 1048576.0,
                 res * 4096 / 1048576.0, r ? ", madvise failed" : "", nfull ? ", REGION FULL" : "");
        fnv_host_log(b);
    }
}
bool init()
{
    if (!mode) return false;
    base = fnv_host_low_map(kSize);
    if (base) std::thread(reporter).detach();
    char b[96]; snprintf(b, sizeof b, "[meshcold] region %08x (%u MB), mode %d\n", base, kSize >> 20, mode); fnv_host_log(b);
    return base != 0;
}
}  // namespace meshcold

void f_00ac3290_orig(FnvCpu& s);
void f_00ac3290(FnvCpu& s)   // NiTriShapeData::LoadBinary (thiscall(this, stream))
{
    const uint32_t obj = s.ecx;
    f_00ac3290_orig(s);
    static const bool ready = meshcold::init();
    if (!ready) return;
    const uint32_t nv = M16(obj + 8), flags = M16(obj + 0xe);
    if (!nv) return;
    const uint32_t nuv = flags & 0x3f ? flags & 0x3f : 1, nb = (flags & 0x1000) ? 36 : 12;
    meshcold::move(s, obj + 0x20, nv * 12);
    meshcold::move(s, obj + 0x24, nv * nb);
    meshcold::move(s, obj + 0x28, nv * 16);
    meshcold::move(s, obj + 0x2c, nv * 8 * nuv);
    for (uint32_t k = 0x44; k <= 0x54; k += 4)   // u16 triangle count, then 3 x it, then the index pointer
    {
        const uint32_t cnt = M32(obj + k);
        if (cnt && cnt == 3 * (M32(obj + k - 4) & 0xffff)) { meshcold::move(s, obj + k + 4, cnt * 2); break; }
    }
    std::lock_guard<std::mutex> lk(meshcold::mx); ++meshcold::n_meshes;
}


// The engine frees mesh arrays through DoHeapFree (0x00a487b0, thiscall on the MemoryManager: ptr, flag; ret 8): a
// region block goes back to the region. MemoryManager::Reallocate (0x00a48f60) asks the block's size first
// (0x00a48640, thiscall: ptr; ret 4), which for a pointer outside the game's heaps falls through to the C runtime's
// _msize: a region block answers with its own size, so a reallocated mesh array would copy and free correctly (none was
// seen; the hook is the safety net). Both are one range compare for every other pointer.
void f_00a487b0_orig(FnvCpu& s);
void f_00a487b0(FnvCpu& s)
{
    if (meshcold::owns(M32(s.esp + 4u))) { meshcold::free_(M32(s.esp + 4u)); s.esp += 12; return; }
    f_00a487b0_orig(s);
}
void f_00a48640_orig(FnvCpu& s);
void f_00a48640(FnvCpu& s)
{
    const uint32_t p = M32(s.esp + 4u);
    if (meshcold::owns(p))
    {
        static std::atomic<int> said{0};
        if (said.fetch_add(1) < 5) { char b[96]; snprintf(b, sizeof b, "[meshcold] size query for region block %08x\n", p); fnv_host_log(b); }
        s.eax = meshcold::size_of(p);
        s.esp += 8;   // ret 4
        return;
    }
    f_00a48640_orig(s);
}

// ---- the AI job phases (FNV_JOB_LOG=1: timing) -------------------------------------------------------------------------
// The main loop (0x0069cbd0) starts a phase on the AI linear task threads with 0x006f3ea0(phase) (phase -> [0x01b39120],
// job index [0x01b39128] = 0, each worker woken) and later blocks in 0x006f3f00(phase) until each worker is done. The
// workers run 0x006f3a10: claim jobs from the table 0x01277130 (85 entries, null-ended) by an atomic index, with
// per-worker fence/barrier copies (docs/skyrim.md). Logged every 300 phases: wall time start -> wait return, and the
// part of it the main thread spent blocked in the wait.
namespace jobt
{
const bool on = getenv("FNV_JOB_LOG") && atoi(getenv("FNV_JOB_LOG"));
double t_start[4];
double sum_phase[4], sum_wait[4], sum_frame;
uint32_t n[4];
}
// FNV_JOB_LOG=2 adds the job events (sync object [0x01b2e9b8]: per thread group (TLS +0x5c0, set by 0x00a58e20: the
// AI workers 0, the main thread 1) an array of Win32 events; 0x00a58ff0(n) sets event n of the caller's group,
// 0x00a59070(g, n) waits for event n of group g): per waiting thread and event, the blocked time per phase, and per
// event the time after the phase start when it was set.
namespace jobev
{
const bool on = getenv("FNV_JOB_LOG") && atoi(getenv("FNV_JOB_LOG")) >= 2;
std::atomic<uint32_t> main_tid{0};
thread_local int slot = -1;                 // 0 main, 1.. other threads in order of first wait
std::atomic<int> next_slot{1};
double wait_ms[8][2][32];                    // [thread slot][group][event]
uint32_t wait_n[8][2][32];
double sig_ms[2][32]; uint32_t sig_n[2][32];
double phase_t0 = 0;
std::mutex mx;
int my_slot()
{
    if (slot < 0) slot = (uint32_t)gettid() == main_tid.load() ? 0 : std::min(next_slot.fetch_add(1), 7);
    return slot;
}
void report(uint32_t phases)
{
    std::lock_guard<std::mutex> lk(mx);
    std::string out = "[jobs] blocked per phase:";
    for (int t = 0; t < 8; ++t)
        for (int g = 0; g < 2; ++g)
            for (int e = 0; e < 32; ++e)
                if (wait_ms[t][g][e] / phases >= 0.2)
                {
                    char b[64]; snprintf(b, sizeof b, " %s%d waits g%d.e%d %.1f ms", t ? "T" : "main", t, g, e, wait_ms[t][g][e] / phases);
                    out += b;
                }
    out += "\n[jobs] events set at (ms after phase start):";
    for (int g = 0; g < 2; ++g)
        for (int e = 0; e < 32; ++e)
            if (sig_n[g][e]) { char b[48]; snprintf(b, sizeof b, " g%d.e%d %.1f", g, e, sig_ms[g][e] / sig_n[g][e]); out += b; }
    fnv_host_log((out + "\n").c_str());
    memset(wait_ms, 0, sizeof wait_ms); memset(wait_n, 0, sizeof wait_n); memset(sig_ms, 0, sizeof sig_ms); memset(sig_n, 0, sizeof sig_n);
}
}
void f_00a59070_orig(FnvCpu& s);
void f_00a59070(FnvCpu& s)
{
    if (!jobev::on) { f_00a59070_orig(s); return; }
    const uint32_t g = M32(s.esp + 4), e = M32(s.esp + 8);
    const double t0 = fnv_host_elapsed();
    f_00a59070_orig(s);
    if (g < 2 && e < 32) { std::lock_guard<std::mutex> lk(jobev::mx); jobev::wait_ms[jobev::my_slot()][g][e] += (fnv_host_elapsed() - t0) * 1000; ++jobev::wait_n[jobev::my_slot()][g][e]; }
}
void f_00a58ff0_orig(FnvCpu& s);
void f_00a58ff0(FnvCpu& s)
{
    if (jobev::on)
    {
        const uint32_t e = M32(s.esp + 4);
        const uint32_t g = (uint32_t)gettid() == jobev::main_tid.load() ? 1 : 0;
        if (e < 32 && jobev::phase_t0 > 0)
        {
            std::lock_guard<std::mutex> lk(jobev::mx);
            jobev::sig_ms[g][e] += (fnv_host_elapsed() - jobev::phase_t0) * 1000; ++jobev::sig_n[g][e];
        }
    }
    f_00a58ff0_orig(s);
}
namespace jobhelp { extern bool started; }
// ---- the UI job on a helper thread (FNV_JOB_OFFLOAD=1, 2026-12-25) -----------------------------------------------------
// The AI phase is paced by long single jobs (gantt, docs/skyrim.md 33). The UI job 0x006f40e0 (~8 ms on the H700: the
// HUD update incl. the compass, then each menu's movie advance) is a plain entry (9) whose segment up to the barrier at
// entries 20/21 is work-bound on the two workers. Here the worker that claims it hands it to a helper guest thread in
// the workers' thread group (0x00a58e20(0): its events are the workers' ones) and goes on with the next entries; every
// synchronization entry waits until the helper is idle, so a barrier still means "everything before it is done".
// If the helper is still busy (it never is at entry 9), the job runs inline.
FnvCpu* fnv_host_guest_thread_cpu(uint32_t stack_size) __attribute__((weak));
uintptr_t fnv_host_spawn(void (*fn)(void*), void* arg);
namespace joboff
{
// The Display menu's "Extra Worker Thread" (port.ini worker=on|off, default off; user 2026-12-25) = mode 2, applied from
// the next job phase; FNV_JOB_OFFLOAD=<mode> overrides. `mode` / `on` are a snapshot taken at each phase start (main
// thread, before the workers run): one phase never mixes modes, and a phase that used the helper waits for it at its
// final barriers, so switching off between phases leaves nothing in flight.
const int env_mode = getenv("FNV_JOB_OFFLOAD") ? atoi(getenv("FNV_JOB_OFFLOAD")) : -1;
std::atomic<int> g_setting{-1};          // port.ini worker: -1 not read yet, 0 off, 1 on
bool setting()
{
    int v = g_setting.load(std::memory_order_relaxed);
    if (v < 0)
    {
        const char* w = portini::get("worker");
        v = w && !strcmp(w, "on");
        g_setting.store(v, std::memory_order_relaxed);
    }
    return v;
}
int mode = 0;
bool on = false;
void phase_snapshot() { mode = env_mode >= 0 ? env_mode : setting() ? 2 : 0; on = mode != 0; }
// mode 1: every synchronization entry waits for the helper (H700 CPU side: phase 24.3 -> 28.6 ms, -11%: the fences at
// entries 11/12 and 15/16, which the UI job used to run across, now stalled the workers); mode 2: only the table's final
// barriers (entries >= 82): the UI job's output is used after the phase (the interface render on the main thread)
constexpr uint32_t kUiJob = 0x006f40e0u;
std::mutex mx;
std::condition_variable cv;
uint32_t pending = 0;
std::atomic<int> busy{0};
bool started = false;
uint64_t sent = 0, inline_ = 0;
void run(void*)
{
    FnvCpu* c = fnv_host_guest_thread_cpu(4u << 20);
    uint32_t g = 0;
    fnv_guest_call(*c, 0x00a58e20u, &g, 1);           // the workers' thread group
    // Havok's per-thread memory router (TLS slot [0x01bb6b08]; the UI job reaches Havok through animation code): the
    // game's per-thread holder, as 0x00584ab0 makes one: 0x54 bytes from the heap (0x00a48d60 on 0x01b418b0), then
    // 0x00d572a0(name 0x01b11560, 0x5000, deferred 0 = set up now via 0x00d57170, 1). Without it: a fault at 0x2c.
    c->ecx = 0x01b418b0u;
    const uint32_t a1[3] = {0x54, 0, 0};
    const uint32_t holder = fnv_guest_call(*c, 0x00a48d60u, a1, 3);
    if (holder)
    {
        c->ecx = holder;
        const uint32_t a2[4] = {0x01b11560u, 0x5000, 0, 1};
        fnv_guest_call(*c, 0x00d572a0u, a2, 4);
    }
    char b[96]; snprintf(b, sizeof b, "[jobs] UI job helper ready (Havok thread holder %08x)\n", holder);
    fnv_host_log(b);
    for (;;)
    {
        uint32_t fn;
        {
            std::unique_lock<std::mutex> lk(mx);
            cv.wait(lk, [] { return pending != 0; });
            fn = pending; pending = 0;
        }
        fnv_guest_call(*c, fn, nullptr, 0);
        busy.store(0, std::memory_order_release);
    }
}
bool submit(uint32_t fn)
{
    if (!fnv_host_guest_thread_cpu) return false;
    if (!started) { started = true; fnv_host_spawn(run, nullptr); }
    int expect = 0;
    if (!busy.compare_exchange_strong(expect, 1, std::memory_order_acq_rel)) { ++inline_; return false; }
    { std::lock_guard<std::mutex> lk(mx); pending = fn; }
    cv.notify_one();
    if (++sent % 3000 == 0)
    {
        char b[120]; snprintf(b, sizeof b, "[jobs] UI job offloaded %llu times, inline %llu\n", (unsigned long long)sent, (unsigned long long)inline_);
        fnv_host_log(b);
    }
    return true;
}
inline void wait_idle() { for (int k = 0; busy.load(std::memory_order_acquire); ++k) if (k > 64) { sched_yield(); k = 0; } }
}
void jobhelp_phase_start();
void f_006f3ea0_orig(FnvCpu& s);
void f_006f3ea0(FnvCpu& s)
{
    const uint32_t ph = M32(s.esp + 4);
    if (jobev::on && ph == 1) { jobev::main_tid.store((uint32_t)gettid()); jobev::phase_t0 = fnv_host_elapsed(); }
    if (jobt::on && ph < 4) jobt::t_start[ph] = fnv_host_elapsed();
    if (ph == 1) { jobhelp_phase_start(); joboff::phase_snapshot(); }
    f_006f3ea0_orig(s);
    if (ph == 1) jobhelp::started = true;
}
// ---- the main thread helps the AI workers while it waits (FNV_JOB_HELP=1) ----------------------------------------------
// H700 (2026-12-24, FNV_JOB_LOG): phase 1 spans ~40 ms of a ~41 ms frame and the main thread blocks ~20 ms of it in
// 0x006f3f00 while the two AI workers run the job table. The table is a fixed sequence: plain jobs (claimed once, by
// whoever takes the index) and synchronization entries, each listed twice in a row (one copy per worker: fences and
// barriers), ending with 0x006f39d0 / 0x006f4480 / 0x006f39d0 (a barrier for exactly 2 with a job inside).
// With FNV_JOB_HELP the main thread, at the wait, claims plain jobs below entry 82 by compare-and-swap on the index
// (never a synchronization entry; it waits for the index to move past one), runs them in the workers' thread group
// (TLS +0x5c0 = 0, 0x00a58e20) and restores its own. The workers' loop (0x006f3a10, native here, the same claims)
// waits before a synchronization entry until no main-thread job is in flight, so nothing after a fence starts before
// everything before it is done.
namespace jobhelp
{
const bool on = getenv("FNV_JOB_HELP") && atoi(getenv("FNV_JOB_HELP"));
// FNV_JOB_GANTT=1: per table entry, the mean start (from the phase start) and length, and who ran it (worker / main),
// logged every 300 phases; the native worker loop runs for it even without FNV_JOB_HELP
const bool gantt = getenv("FNV_JOB_GANTT") && atoi(getenv("FNV_JOB_GANTT"));
double g_t0 = 0, g_start[96], g_len[96]; uint32_t g_n[96], g_main[96]; uint32_t g_phases = 0;
std::mutex g_mx;
inline void gantt_add(uint32_t i, double t0, double t1, bool main_)
{
    if (i >= 96) return;
    std::lock_guard<std::mutex> lk(g_mx);
    g_start[i] += t0 - g_t0; g_len[i] += t1 - t0; ++g_n[i]; if (main_) ++g_main[i];
}
void gantt_report();
constexpr uint32_t kTable = 0x01277130u, kIdx = 0x01b39128u, kActive = 0x01b3912cu, kLast = 82;
std::atomic<int> inflight{0};
bool started = false;   // phase 1 was started by 0x006f3ea0 since the last wait (the menu waits without starting it:
                        // the index then holds another phase's value)
bool sync_[96];
bool sync_init = false;
uint64_t jobs_run = 0, phases = 0; double ms_run = 0;
inline uint32_t* idx() { return (uint32_t*)(uintptr_t)kIdx; }
inline uint32_t entry(uint32_t i) { return M32(kTable + 4 * i); }
void init()
{
    sync_init = true;
    for (uint32_t i = 0; i < 96; ++i) sync_[i] = false;
    for (uint32_t i = 0; i < 85; ++i)
    {
        const uint32_t e = entry(i);
        if (!e) break;
        if ((i > 0 && entry(i - 1) == e) || entry(i + 1) == e || i >= kLast) sync_[i] = true;
    }
}
void help(FnvCpu& s)
{
    if (!sync_init) init();
    const double t0 = fnv_host_elapsed();
    int spins = 0; uint32_t ran = 0;
    for (;;)
    {
        uint32_t i = __atomic_load_n(idx(), __ATOMIC_SEQ_CST);
        if (i >= kLast || !entry(i)) break;
        if (sync_[i])
        {   // wait for the workers to take the synchronization entry
            if (++spins > 64) { sched_yield(); spins = 0; }
            continue;
        }
        inflight.store(1);
        if (!__atomic_compare_exchange_n(idx(), &i, i + 1, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
        {
            inflight.store(0);
            continue;
        }
        uint32_t g = 0;
        fnv_guest_call(s, 0x00a58e20u, &g, 1);            // the workers' thread group
        const double j0 = gantt ? fnv_host_elapsed() : 0;
        fnv_guest_call(s, entry(i), nullptr, 0);
        if (gantt) gantt_add(i, j0, fnv_host_elapsed(), true);
        g = 1;
        fnv_guest_call(s, 0x00a58e20u, &g, 1);            // the main thread's again
        inflight.store(0);
        ++ran;
    }
    jobs_run += ran; ms_run += (fnv_host_elapsed() - t0) * 1000.0; ++phases;
    if (phases % 300 == 0)
    {
        char b[160];
        snprintf(b, sizeof b, "[jobs] main-thread help: %.1f jobs and %.1f ms per phase (last 300)\n", jobs_run / 300.0, ms_run / 300.0);
        fnv_host_log(b);
        jobs_run = 0; ms_run = 0;
    }
}
}
void jobhelp_phase_start()
{
    if (!jobhelp::gantt) return;
    jobhelp::g_t0 = fnv_host_elapsed();
    if (++jobhelp::g_phases % 300 == 0) jobhelp::gantt_report();
}
void f_006f3a10_orig(FnvCpu& s);
void f_006f3a10(FnvCpu& s)   // AI worker job loop (phase 1)
{
    if (!jobhelp::on && !jobhelp::gantt && !joboff::on) { f_006f3a10_orig(s); return; }
    if (!jobhelp::sync_init) jobhelp::init();
    __atomic_fetch_add((uint32_t*)(uintptr_t)jobhelp::kActive, 1u, __ATOMIC_SEQ_CST);
    for (;;)
    {
        const uint32_t i = __atomic_fetch_add(jobhelp::idx(), 1u, __ATOMIC_SEQ_CST);
        const uint32_t fn = jobhelp::entry(i);
        if (!fn) break;
        if (i < 96 && jobhelp::sync_[i])
        {
            for (int k = 0; jobhelp::inflight.load(); ++k) if (k > 64) { sched_yield(); k = 0; }
            if (joboff::on && (joboff::mode == 1 || i >= jobhelp::kLast)) joboff::wait_idle();
        }
        if (joboff::on && fn == joboff::kUiJob && joboff::submit(fn)) continue;
        const double j0 = jobhelp::gantt ? fnv_host_elapsed() : 0;
        fnv_guest_call(s, fn, nullptr, 0);
        if (jobhelp::gantt) jobhelp::gantt_add(i, j0, fnv_host_elapsed(), false);
    }
    __atomic_fetch_sub((uint32_t*)(uintptr_t)jobhelp::kActive, 1u, __ATOMIC_SEQ_CST);
    hret(s, s.eax, 0);
}
void jobhelp::gantt_report()
{
    std::lock_guard<std::mutex> lk(g_mx);
    std::string out = "[jobs] gantt (entry fn: start-end ms from the phase start, main share), last 300 phases:";
    for (uint32_t i = 0; i < 96; ++i)
    {
        if (!g_n[i]) continue;
        const double st = g_start[i] / g_n[i] * 1000, ln = g_len[i] / g_n[i] * 1000;
        if (ln < 0.15 && !sync_[i]) continue;
        char b[96]; snprintf(b, sizeof b, " %u %06x: %.1f-%.1f%s", i, entry(i), st, st + ln, g_main[i] ? (std::string(" m") + std::to_string(100 * g_main[i] / g_n[i]) + "%").c_str() : "");
        out += b;
    }
    fnv_host_log((out + "\n").c_str());
    for (uint32_t i = 0; i < 96; ++i) { g_start[i] = g_len[i] = 0; g_n[i] = g_main[i] = 0; }
}
void f_006f3f00_orig(FnvCpu& s);
void f_006f3f00(FnvCpu& s)
{
    if (jobhelp::on && jobhelp::started && (M32(s.esp + 4) ? M32(s.esp + 4) : M32(0x01b39120u)) == 1) jobhelp::help(s);
    jobhelp::started = false;
    if (!jobt::on) { f_006f3f00_orig(s); return; }
    const uint32_t ph = M32(s.esp + 4) ? M32(s.esp + 4) : M32(0x01b39120u);
    const double t0 = fnv_host_elapsed();
    f_006f3f00_orig(s);
    if (ph >= 4 || !jobt::t_start[ph]) return;
    const double t1 = fnv_host_elapsed();
    jobt::sum_phase[ph] += t1 - jobt::t_start[ph];
    jobt::sum_wait[ph] += t1 - t0;
    jobt::t_start[ph] = 0;
    if (++jobt::n[ph] % 300 == 0)
    {
        char b[200];
        snprintf(b, sizeof b, "[jobs] phase %u: %.1f ms start-to-done, main blocked %.1f ms of it (per phase, last 300)\n", ph,
                 jobt::sum_phase[ph] / 300 * 1000, jobt::sum_wait[ph] / 300 * 1000);
        fnv_host_log(b);
        jobt::sum_phase[ph] = jobt::sum_wait[ph] = 0;
        if (jobev::on && ph == 1) jobev::report(300);
    }
}


// ---- native-resolution interface over a lower-resolution world (as fo3_hooks.cpp resopt / f_009026c0) -----------------
// The UI's render 0x00a5c9c0 (thiscall on the UI singleton [0x012e3548]; draws only while +0x118, the console's `tm`
// toggle, is set; called by the main loop at 0x0069ca2a) draws every open menu, the HUD included: OP_UI_BEGIN there makes
// the renderer upscale the world (drawn at the world size) into the native back buffer before the interface. The game
// runs at 640x480 (iSize answered through the INI layer, ahead of the preset and SkyrimPrefs.ini): menus and text native;
// the world at port.ini resolution=640x480|480x360|400x300|320x240 (default 320x240, the measured H700 setting;
// FNV_WORLD_RES=WxH overrides). port.ini ui=scaled (or FNV_UI_NATIVE=0): the old way, everything at the world size.
void pal_d3d9_ui_begin();   // pal_d3d9.cpp
void f_00a5c9c0_orig(FnvCpu& s);
void f_00a5c9c0(FnvCpu& s)
{
    pal_d3d9_ui_begin();
    f_00a5c9c0_orig(s);
}
namespace resopt
{
// Resolution (port.ini resolution=WxH, any size; the menu offers pal_display.h's choices). Unset: FNV_RES_DEFAULT
// (the Android app: the screen's shape, 1200 lines), else half the interface size (320x240 under a 640x480 interface).
PalRes chosen()
{
    PalRes r;
    if (pal_parse_res(portini::get("resolution"), r.w, r.h)) return r;
    if (pal_parse_res(getenv("FNV_RES_DEFAULT"), r.w, r.h)) return r;
    const PalRes ui = pal_ui_size();
    return {ui.w / 2 & ~1, ui.h / 2 & ~1};
}
const char* ini_value(const char* app, const char* key)
{
    if (strcasecmp(app, "Display")) return nullptr;
    const bool w = !strcasecmp(key, "iSize W"), h = !strcasecmp(key, "iSize H");
    if (!w && !h) return nullptr;
    static char bw[8], bh[8];
    // FNV_ISIZE=WxH: the game's own resolution, any aspect, the world at that size too (FNV_WIDTH/FNV_HEIGHT: the window)
    int iw, ih;
    if (pal_parse_res(getenv("FNV_ISIZE"), iw, ih))
    {
        g_pal_world_w = g_pal_world_h = 0;
        snprintf(bw, sizeof bw, "%d", iw); snprintf(bh, sizeof bh, "%d", ih);
        return w ? bw : bh;
    }
    const char* d = fnv_host_docs();
    if (!d || !*d) return nullptr;        // too early (no docs folder yet): the next read decides
    static const bool native = [] {
        if (const char* e = getenv("FNV_UI_NATIVE")) return atoi(e) != 0;
        const char* v = portini::get("ui");
        return !(v && !strcmp(v, "scaled"));
    }() && !getenv("FNV_HEADLESS");
    int ww, wh;
    const PalRes is = pal_res_apply(chosen(), native, ww, wh);
    g_pal_world_w = (uint32_t)ww; g_pal_world_h = (uint32_t)wh;
    snprintf(bw, sizeof bw, "%d", is.w); snprintf(bh, sizeof bh, "%d", is.h);
    static bool said;
    if (!said) { said = true; char b[112]; snprintf(b, sizeof b, "[settings] game resolution %dx%d, world %dx%d\n", is.w, is.h, ww ? ww : is.w, wh ? wh : is.h); fnv_host_log(b); }
    return w ? bw : bh;
}
const bool hooked = [] { g_pal_ini_port_hook = ini_value; return true; }();
}  // namespace resopt

// FNV_JOB_LOG=3: wall time of the UI's two per-frame steps run by the AI job 0x006f40e0 (0x00a5d370, then 0x00a5cd90:
// each open menu's movie advance with the interval at UI+0xfc), per frame, logged every 300 frames
namespace uit
{
const bool on = getenv("FNV_JOB_LOG") && atoi(getenv("FNV_JOB_LOG")) >= 3;
double a, b; uint32_t n;
}
void f_00a5d370_orig(FnvCpu& s);
// FNV_UI_SKIP=<n> (experiment, default 1 = every frame): run the interface's per-frame step 1 (thiscall, no arguments;
// the HUD menu's update: crosshair target, compass, meters, subtitles) only every n-th frame. Profile (H700, pa3): the
// UI job 0x006f40e0 is ~12% of each AI worker, 80% of it in this step.
static const uint32_t ui_skip = [] { const char* e = getenv("FNV_UI_SKIP"); int n = e ? atoi(e) : 1; return (uint32_t)(n < 1 ? 1 : n); }();
static uint32_t ui_skip_n;
void f_00a5d370(FnvCpu& s)
{
    if (ui_skip > 1 && ++ui_skip_n % ui_skip) { hret(s, 0, 0); return; }
    if (!uit::on) { f_00a5d370_orig(s); return; }
    const double t0 = fnv_host_elapsed(); f_00a5d370_orig(s); uit::a += fnv_host_elapsed() - t0;
}
void f_00a5cd90_orig(FnvCpu& s);
void f_00a5cd90(FnvCpu& s)
{
    if (!uit::on) { f_00a5cd90_orig(s); return; }
    const double t0 = fnv_host_elapsed(); f_00a5cd90_orig(s); uit::b += fnv_host_elapsed() - t0;
    if (++uit::n % 300 == 0)
    {
        char buf[160];
        snprintf(buf, sizeof buf, "[ui] per frame: step 1 (0x00a5d370) %.2f ms, movie advance (0x00a5cd90) %.2f ms\n", uit::a / 300 * 1000, uit::b / 300 * 1000);
        fnv_host_log(buf); uit::a = uit::b = 0;
    }
}

// ---- compass quest targets every n-th frame (FNV_COMPASS_EVERY, default 2) --------------------------------------------
// The HUD update 0x00863b40 (UI job 0x006f40e0, AI worker, every frame) calls 0x0074ffc0 (thiscall on the player
// [0x01b2e8e4], no arguments, result unused): it walks the player's quest-target list (+0x338, 12-byte entries, count
// +0x340), finds the target references (0x00571340 / 0x00571370) and rebuilds the marker sets (CRC32 map at +0x348,
// static set 0x01b39df0). Clone call graph (2026-12-25, Riverwood): 54% of the UI step, which is ~10-14% of each AI
// worker and one of the jobs that pace the AI phase. Markers move slowly: a skipped frame keeps the previous sets.
// FNV_COMPASS_EVERY=1: every frame.
void f_0074ffc0_orig(FnvCpu& s);
static const uint32_t compass_every = [] { const char* e = getenv("FNV_COMPASS_EVERY"); int n = e ? atoi(e) : 2; return (uint32_t)(n < 1 ? 1 : n); }();
static uint32_t compass_n;
void f_0074ffc0(FnvCpu& s)
{
    if (compass_every > 1 && ++compass_n % compass_every) { hret(s, 0, 0); return; }
    f_0074ffc0_orig(s);
}

// ---- cell animation throttle: discovery (FNV_ANIM_LOG=2) -----------------------------------------------------------
// NiNode::UpdateSelectedDownwardPass (0x00aadb00, vtable slot 42 as in New Vegas; Skyrim's fade node does not override
// it): FNV_ANIM_LOG=2 logs, every 300 frames, the calls per frame by guest return address, to find the per-frame pass
// over the cells' animated objects (New Vegas: TESObjectCELL::UpdateManagedNodes).
namespace animdisc {
static const bool on = [] { const char* e = getenv("FNV_ANIM_LOG"); return e && atoi(e) == 2; }();
std::mutex mx; std::map<uint32_t, uint32_t> by_ret; uint32_t last_frame;
}
void f_00aadb00_orig(FnvCpu& s);
void f_00aadb00(FnvCpu& s)
{
    if (animdisc::on)
    {
        const uint32_t ret = M32(s.esp);
        std::lock_guard<std::mutex> lk(animdisc::mx);
        ++animdisc::by_ret[ret];
        if (g_present_count - animdisc::last_frame >= 300)
        {
            const uint32_t frames = g_present_count - animdisc::last_frame;
            animdisc::last_frame = g_present_count;
            std::vector<std::pair<uint32_t, uint32_t>> v(animdisc::by_ret.begin(), animdisc::by_ret.end());
            std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
            std::string m = "[anim] NiNode::UpdateSelectedDownwardPass calls per frame by return address:";
            for (size_t i = 0; i < v.size() && i < 12; ++i) { char b[40]; snprintf(b, sizeof b, " %08x:%.1f", v[i].first, (double)v[i].second / frames); m += b; }
            m += "\n"; fnv_host_log(m.c_str());
            animdisc::by_ret.clear();
        }
    }
    f_00aadb00_orig(s);
}
// BSFadeNode::UpdateSelectedDownwardPass (0x00c6c140: stores the update time at +0xc8, then the NiNode pass; New Vegas
// 0x00b4ea20 stores it at +0xc0): its callers, and their callers (guest stack walk: the first two return addresses)
namespace animdisc { std::map<uint64_t, uint32_t> fade_by_ret; uint32_t fade_last; }
// ---- cell animation throttle (FNV_ANIM_THROTTLE=<Hz>, default 10 Hz in Skyrim (user, 2026-12-24: kept on for the worker time it frees; no fps change in H700 A/Bs); New Vegas: animthr) -----
// Inside the cell update (0x004cddd0), a fade node that is wholly off-screen (the previous frame's main-camera
// world-to-clip matrix, occ::cams) or farther than FNV_ANIM_FAR units (default 4000) is updated only once 1/Hz seconds
// have passed since its own last update; controllers run on absolute time (NiUpdateData +0), so the next update lands on
// the right pose. Never throttled: a subtree with a collision body that is not FIXED (doors, traps, loose clutter:
// physics moves them) or cannot be read. NiNode test: vtable slot 3 = "return this" 0x00c707b0; children
// +0xac, count u16 +0xb2; world bound +0x88 (x, y, z, r). FNV_ANIM_LOG=1 names throttled / kept nodes.
namespace animthr
{
thread_local int in_cell = 0;
const float iv = [] { const char* e = getenv("FNV_ANIM_THROTTLE"); float hz = e ? (float)atof(e) : 10.f; return hz > 0.f ? 1.f / hz : 0.f; }();
const float far_units = [] { const char* e = getenv("FNV_ANIM_FAR"); return e ? (float)atof(e) : 4000.f; }();
const bool lg = [] { const char* e = getenv("FNV_ANIM_LOG"); return e && atoi(e) == 1; }();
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
        if (!k) { uint32_t z = 0; if (e.node.compare_exchange_strong(z, node)) { e.t.store(-1e9f); e.coll.store(-1); return &e; } if (z == node) return &e; }
    }
    return nullptr;   // full: never throttle
}
// collision object +0x1c -> body (bhkWorldObject) +0x10 -> Havok object +0x8 -> motion type byte +0xE8 (the inline
// hkpMotion at +0xE0, its type at +8; as New Vegas): 5 fixed, 4 keyframed, 1-3/6/7 dynamic (PC log FNV_ANIM_LOG=1,
// 2026-12-23: waterfall FX bodies 5; buckets, tankards, food, baskets, dropped weapons, bear traps 2-3)
int motion_type(uint32_t obj)   // -1 no collision, else the type; 99 unreadable
{
    const uint32_t c = M32(obj + 0x1cu);
    if (!c) return -1;
    const uint32_t w = c >= 0x10000 ? M32(c + 0x10u) : 0, hk = w >= 0x10000 ? M32(w + 0x8u) : 0;
    if (hk < 0x10000) return 99;
    return M8(hk + 0xe8u);
}
bool subtree_collision(uint32_t node, int depth = 0)   // true: collision that is not FIXED somewhere (never throttle)
{
    if (!node || depth > 12) return depth > 12;
    const int mt = motion_type(node);
    if (mt >= 0 && mt != 5) return true;
    const uint32_t vt = M32(node);
    if (!vt || M32(vt + 0xcu) != 0x00c707b0u) return false;
    const uint32_t arr = M32(node + 0xacu), n = M16(node + 0xb2u);
    if (!arr || n > 512) return false;
    for (uint32_t i = 0; i < n; ++i) if (subtree_collision(M32(arr + 4 * i), depth + 1)) return true;
    return false;
}
bool offscreen_or_far(uint32_t node, bool use_far = true)
{
    const uint32_t b = node + 0x88u;
    const float r = LF32(b + 12), p[3] = {LF32(b), LF32(b + 4), LF32(b + 8)};
    if (!(r > 0.f) || !(r < 1e6f)) return false;
    const occ::Cam& c = occ::cams[(g_present_count - 1) & 15];
    if (c.frame != g_present_count - 1) return false;
    const float* m = c.m;
    float W[4] = {m[12], m[13], m[14], m[15]}, X[4] = {m[0], m[1], m[2], m[3]}, Y[4] = {m[4], m[5], m[6], m[7]};
    auto plane = [&](float sx, const float* A) {   // outside if (W + sx*A).p < -r * |(W + sx*A).xyz|
        float a = W[0] + sx * A[0], bb = W[1] + sx * A[1], cc = W[2] + sx * A[2], d = W[3] + sx * A[3];
        return a * p[0] + bb * p[1] + cc * p[2] + d < -r * sqrtf(a * a + bb * bb + cc * cc);
    };
    const float wl = sqrtf(W[0] * W[0] + W[1] * W[1] + W[2] * W[2]);
    const float depth = W[0] * p[0] + W[1] * p[1] + W[2] * p[2] + W[3];
    if (depth < -r * wl || plane(1.f, X) || plane(-1.f, X) || plane(1.f, Y) || plane(-1.f, Y)) return true;
    return use_far && wl > 0.f && depth / wl - r > far_units;   // distance along the view axis beyond FNV_ANIM_FAR
}
std::atomic<uint32_t> calls{0}, skipped{0}, kept_coll{0};
uint32_t last_report;
}
void f_00c6c140_orig(FnvCpu& s);
namespace actthr { bool cart_loaded(); }   // below
void f_00c6c140(FnvCpu& s)
{
    if (animthr::iv > 0.f && animthr::in_cell)
    {
        const uint32_t node = s.ecx, ud = M32(s.esp + 4);
        animthr::calls.fetch_add(1, std::memory_order_relaxed);
        animthr::Slot* e = node && ud ? animthr::slot_of(node) : nullptr;
        if (e)
        {
            int8_t c = e->coll.load(std::memory_order_relaxed);
            if (c < 0) { c = animthr::subtree_collision(node) ? 1 : 0; e->coll.store(c, std::memory_order_relaxed); }
            if (c) animthr::kept_coll.fetch_add(1, std::memory_order_relaxed);
            if (c && animthr::lg)   // FNV_ANIM_LOG=1: the root collision chain's Havok bytes, to map the motion type
            {
                static std::mutex mx; static std::set<uint32_t> seen;
                std::lock_guard<std::mutex> lk(mx);
                const uint32_t co = M32(node + 0x1cu), body = co ? M32(co + 0x10u) : 0, hk = body ? M32(body + 0x8u) : 0;
                if (seen.size() < 60 && seen.insert(node).second)
                {
                    std::string m = "[anim] kept '" + tes5_name(node) + "' coll " + std::to_string(co != 0);
                    char b[16];
                    if (hk >= 0x10000) { m += " hk+d0:"; for (uint32_t o = 0xd0; o < 0x130; ++o) { snprintf(b, sizeof b, "%s%02x", o % 16 ? "" : " ", M8(hk + o)); m += b; } }
                    m += "\n"; fnv_host_log(m.c_str());
                }
            }
            else
            {
                const float now = LF32(ud), last = e->t.load(std::memory_order_relaxed);
                if (!(now > 1.f) || now < last) e->t.store(now, std::memory_order_relaxed);
                else if (now - last < animthr::iv && !actthr::cart_loaded() && animthr::offscreen_or_far(node))
                {
                    animthr::skipped.fetch_add(1, std::memory_order_relaxed);
                    if (animthr::lg)
                    {
                        static std::mutex mx; static std::set<uint32_t> seen;
                        std::lock_guard<std::mutex> lk(mx);
                        if (seen.size() < 80 && seen.insert(node).second)
                        {
                            char m[160]; snprintf(m, sizeof m, "[anim] throttled %08x '%s'\n", node, tes5_name(node).c_str()); fnv_host_log(m);
                        }
                    }
                    hret(s, s.eax, 2); return;          // thiscall, ret 8
                }
                else e->t.store(now, std::memory_order_relaxed);
            }
        }
        if (g_present_count - animthr::last_report >= 300)
        {
            const uint32_t frames = g_present_count - animthr::last_report;
            animthr::last_report = g_present_count;
            char m[200];
            snprintf(m, sizeof m, "[anim] throttle: %.1f fade-node updates a frame in cell updates, %.1f skipped, %.1f kept for collision\n",
                     (double)animthr::calls.exchange(0) / frames, (double)animthr::skipped.exchange(0) / frames, (double)animthr::kept_coll.exchange(0) / frames);
            fnv_host_log(m);
        }
    }
    if (animdisc::on)
    {
        // the caller's own return address: scan the next 64 stack words for a value inside the exe's code
        const uint32_t ret = M32(s.esp);
        uint32_t up = 0;
        for (uint32_t k = 1; k < 64 && !up; ++k) { uint32_t v = M32(s.esp + 4 * k); if (v >= 0x00401000u && v < 0x01000000u) up = v; }
        std::lock_guard<std::mutex> lk(animdisc::mx);
        ++animdisc::fade_by_ret[((uint64_t)ret << 32) | up];
        if (g_present_count - animdisc::fade_last >= 300)
        {
            const uint32_t frames = g_present_count - animdisc::fade_last;
            animdisc::fade_last = g_present_count;
            std::vector<std::pair<uint64_t, uint32_t>> v(animdisc::fade_by_ret.begin(), animdisc::fade_by_ret.end());
            std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
            std::string m = "[anim] BSFadeNode pass calls per frame by return address<-next code word:";
            for (size_t i = 0; i < v.size() && i < 12; ++i) { char b[48]; snprintf(b, sizeof b, " %08x<-%08x:%.1f", (uint32_t)(v[i].first >> 32), (uint32_t)v[i].first, (double)v[i].second / frames); m += b; }
            m += "\n"; fnv_host_log(m.c_str());
            animdisc::fade_by_ret.clear();
        }
    }
    f_00c6c140_orig(s);
}
// TESObjectCELL per-frame update (0x004cddd0, from the loaded-grid loop 0x004747f0: the static node's pass and the
// animated references' fade-node passes): FNV_ANIM_LOG=2 (with the caller histograms) or 3 (alone) times it (ms per frame, main thread or not)
namespace animdisc { std::atomic<uint64_t> cell_ns{0}, cell_calls{0}; std::atomic<uint32_t> cell_main{0}, cell_other{0}; uint32_t cell_last;
static const bool timing = [] { const char* e = getenv("FNV_ANIM_LOG"); return e && atoi(e) >= 2; }(); }   // =3: timing only
bool fnv_host_is_main_thread();
void f_004cddd0_orig(FnvCpu& s);
// ---- actor 3D update throttle (FNV_ACTOR_THROTTLE=<Hz>, default 10 Hz: H700 outdoor +9.5%, Riverwood neutral, 2026-12-24; =0 off) ----------------------------------
// AI job 63 (0x006f3c70 -> 0x00694770 -> 0x0075cfb0 -> 0x00755ee0) calls 0x006aec80 for each actor: when the actor's
// "3D needs an update" bit ([ref + 0x7c] bit 0) is set, 0x006a9ea0 runs the 3D root's UpdateDownwardPass (vtable
// +0xa4; NiNode / BSFlattenedBoneTree: the skeleton's world transforms) and the bit is cleared. H700 (2026-12-24): job
// 63 is ~6 ms of the AI phase and alone bounds its segment; 84% of it is these updates. With the throttle an actor
// (not the player) whose root was off screen or beyond FNV_ANIM_FAR in the last frame, or hidden by the main view's
// occlusion test (FNV_ACTOR_OCC=0: not that), is updated at most <Hz> times a second: the call returns "not updated" with the bit still set, as 0x006a9ea0 itself defers an update. Effects: the
// bones of hidden or distant actors are up to 1/Hz old (hit tests against them); an off-screen ragdoll pauses.
namespace actthr
{
const float iv = [] { const char* e = getenv("FNV_ACTOR_THROTTLE"); float hz = e ? (float)atof(e) : 10.f; return hz > 0.f ? 1.f / hz : 0.f; }();
std::atomic<uint32_t> calls{0}, skipped{0}, skipped_occ{0};
uint32_t last_report = 0;
// While a cart is loaded nothing is throttled, here or in animthr (issue #4, 2026-12-29). The cart hangs from a keyframed
// body that follows the horse's skeleton, and the driver's and passengers' bodies follow theirs inside it: at 10 updates a
// second they moved in jumps and threw the cart over (30-60 fps, the horses behind the camera in the intro: within 2 s;
// horses alone, or everyone within 800 units, exempt: still now and then). Horses are noted at 0x00581690, the only
// place that tethers one, by form ID; a cart is loaded while one of them asked for an update in the last second.
std::atomic<uint32_t> cart_horse[32];
std::atomic<float> cart_seen{-1e9f};
void add_cart_horse(uint32_t id)
{
    static uint32_t n = 0;           // script thread, one at a time
    cart_seen.store((float)fnv_host_elapsed());
    for (auto& e : cart_horse) if (e.load(std::memory_order_relaxed) == id) return;
    cart_horse[n++ % 32].store(id, std::memory_order_relaxed);
}
bool cart_loaded() { return (float)fnv_host_elapsed() - cart_seen.load(std::memory_order_relaxed) < 1.f; }
bool cart_near(uint32_t ref)         // an actor's update call: note a cart horse
{
    static const bool off = getenv("FNV_CART_EXEMPT") && !atoi(getenv("FNV_CART_EXEMPT"));   // tests: the old behaviour
    if (off || !cart_horse[0].load(std::memory_order_relaxed)) return false;
    const uint32_t id = M32(ref + 0xc);
    for (auto& e : cart_horse)
    {
        const uint32_t v = e.load(std::memory_order_relaxed);
        if (!v) break;
        if (v == id) { cart_seen.store((float)fnv_host_elapsed(), std::memory_order_relaxed); return true; }
    }
    return cart_loaded();
}
}
void f_006aec80_orig(FnvCpu& s);
void f_006aec80(FnvCpu& s)   // per-actor 3D update if marked (thiscall, returns al = updated)
{
    const uint32_t ref = s.ecx;
    if (actthr::iv <= 0.f || !(M32(ref + 0x7c) & 1) || ref == M32(0x01b2e8e4u) || actthr::cart_near(ref)) { f_006aec80_orig(s); return; }
    actthr::calls.fetch_add(1, std::memory_order_relaxed);
    {
        const uint32_t save_ecx = s.ecx;
        const uint32_t root = fnv_guest_call(s, M32(M32(ref) + 0x1c0), nullptr, 0);   // GetCurrent3D (thiscall, ecx = ref)
        s.ecx = save_ecx;
        animthr::Slot* e = root ? animthr::slot_of(ref) : nullptr;
        if (e)
        {
            const float now = (float)fnv_host_elapsed();
            bool hid = false;
            if (now - e->t.load(std::memory_order_relaxed) < actthr::iv &&
                (animthr::offscreen_or_far(root) || (hid = occmark::on && occmark::occluded(root))))
            {
                actthr::skipped.fetch_add(1, std::memory_order_relaxed);
                if (hid) actthr::skipped_occ.fetch_add(1, std::memory_order_relaxed);
                s.eax &= ~0xffu;                      // al = 0: not updated, the bit stays set
                hret(s, s.eax, 0);
                return;
            }
            e->t.store(now, std::memory_order_relaxed);
        }
    }
    f_006aec80_orig(s);
    if (g_present_count - actthr::last_report >= 600)
    {
        actthr::last_report = g_present_count;
        char b[160];
        snprintf(b, sizeof b, "[anim] actor throttle: %.1f actor 3D updates a frame, %.1f skipped (%.1f of them occluded)\n",
                 actthr::calls.exchange(0) / 600.0, actthr::skipped.exchange(0) / 600.0, actthr::skipped_occ.exchange(0) / 600.0);
        fnv_host_log(b);
    }
}
// ---- pose-sampling throttle (2026-12-31; FNV_POSE_THROTTLE=<Hz>, default 10, 0 = off; FNV_POSE_FADE default 0.5) -------
// Default since 2027-01-01: clone Save 33 Whiterun 14.54 / 14.77 -> 15.50 / 15.80 fps (+6.8%); distant NPCs animate at
// 10 Hz in exchange (docs/skyrim.md).
// AI job 23 (0x006f41f0 -> 0x00ba7820) drains the bone-update queue [0x01b9f01c]: each item is an animation graph
// manager (graphs: small array, flags +0x20, data +0x24, count +0x28; lock +0x4c), and 0x00ba7380 calls 0x00bb1b70
// (thiscall(graph), (bool*), ret 4) per graph: with graph +0x13e set the full Havok Behavior generate (0x00bb14f0 -> the
// spline decoders), else the cheap 0x00bb1430 that the engine's own update gate (0x00baff60, fAnimInterp*) picks on the
// frames it skips. 16% of the clone's AI-worker time in Whiterun (2026-12-31). With the throttle a graph whose root
// (+0x120) was off screen in the last frame (animthr::offscreen_or_far without the distance) or is past the actor fade
// distance (beyond_fade below),
// and is more than FNV_POSE_NEAR units (default 1000) from the player, gets the full generate at most <Hz> times a
// second: on the other calls +0x13e is cleared for the call and put back, so the engine takes its own cheap path. Not
// while a cart is loaded (actthr::cart_loaded). FNV_POSE_LOG=1: counts every 600 frames.
namespace posethr
{
const float iv = [] { const char* e = getenv("FNV_POSE_THROTTLE"); float hz = e ? (float)atof(e) : 10.f; return hz > 0.f ? 1.f / hz : 0.f; }();
const float near2 = [] { const char* e = getenv("FNV_POSE_NEAR"); float d = e ? (float)atof(e) : 1000.f; return d * d; }();
const int log = getenv("FNV_POSE_LOG") ? atoi(getenv("FNV_POSE_LOG")) : 1;   // 1: counts every 600 frames, 2: + fade tests, 0: none
// A cut frame (FNV_POSE_HOLD=1, default): undo the gate's pose-buffer swap and return like 0x00bb1b70's own early-out
// (no graph / no behaviour): the current buffer stays the last generated pose (an early-out alone still T-posed). FNV_POSE_HOLD=0: the cheap path 0x00bb1430 (pose buffer to bones), which on these
// frames writes the bind pose: NPCs flicker to a T-pose (user report on the clone, 2027-01-01).
const bool hold = !getenv("FNV_POSE_HOLD") || atoi(getenv("FNV_POSE_HOLD"));
std::atomic<uint32_t> calls{0}, full{0}, skipped{0}, faded{0};
std::atomic<uint32_t> last_report{0};
// On screen, a graph is throttled only once its root is past the actor fade distance (FNV_POSE_FADE x it, default 0.5):
// the engine's own test 0x00c6b680 (thiscall(fade node), (camera, distance factor), ret 8; al = 1 while within the
// node's fade distance +0xbc x [0x012cf4f8], the distance scaled by the camera's LOD scale and divided by
// fLODFadeOutMultActors for actor nodes), as the actor code at 0x006a8eb2 calls it (main camera from 0x00691b30,
// factor 0.8 = 1.25 x the fade distance). Roots that are not a BSFadeNode are never throttled on screen.
const float fade_factor = [] { const char* e = getenv("FNV_POSE_FADE"); float m = e ? (float)atof(e) : 0.5f; return m > 0.f ? 1.f / m : 1.f; }();
bool beyond_fade(FnvCpu& s, uint32_t root)
{
    // BSFadeNode vtable (0x0114d988, as the per-object colour mode below); pathlog::cls_safe reads host addresses and
    // finds nothing on builds whose guest memory is not at host address 0.
    static std::atomic<int> said{0};
    if (log >= 2 && said.fetch_add(1) < 3) { char b[96]; snprintf(b, sizeof b, "[anim] pose throttle: graph root %08x vtable %08x\n", root, M32(root)); fnv_host_log(b); }
    if (M32(root) != 0x0114d988u) return false;
    const uint32_t ecx = s.ecx;
    const uint32_t cam = fnv_guest_call(s, 0x00691b30u, nullptr, 0);
    bool beyond = false;
    if (cam)
    {
        uint32_t fb; memcpy(&fb, &fade_factor, 4);
        const uint32_t a[2] = {cam, fb};
        s.ecx = root;
        const uint32_t r = fnv_guest_call(s, 0x00c6b680u, a, 2);
        beyond = (r & 0xffu) == 0;
        static std::atomic<int> said2{0};
        if (log >= 2 && (said2.fetch_add(1) & 2047) == 0)
        {
            const float dx = LF32(root + 0x78) - LF32(cam + 0x78), dy = LF32(root + 0x7c) - LF32(cam + 0x7c), dz = LF32(root + 0x80) - LF32(cam + 0x80);
            char b[200]; snprintf(b, sizeof b, "[anim] pose throttle: fade test root %08x -> %u (fade +bc %.1f, type %u, cam dist %.0f, cam lod %.2f)\n", root, r & 0xffu,
                                  LF32(root + 0xbc), (unsigned)(M8(root + 0xe3) & 0xf), sqrtf(dx * dx + dy * dy + dz * dz), LF32(cam + 0x11c)); fnv_host_log(b);
        }
    }
    s.ecx = ecx;
    return beyond;
}
}
void f_00bb1b70_orig(FnvCpu& s);
void f_00bb1b70(FnvCpu& s)
{
    if (posethr::iv <= 0.f) { f_00bb1b70_orig(s); return; }
    const uint32_t g = s.ecx;
    posethr::calls.fetch_add(1, std::memory_order_relaxed);
    const uint32_t root = M32(g + 0x120);
    bool cut = false;
    if (M8(g + 0x13e) && root > 0x10000u && !actthr::cart_loaded())
    {
        posethr::full.fetch_add(1, std::memory_order_relaxed);
        const uint32_t pl = M32(0x01b2e8e4u);
        const float dx = LF32(root + 0x78) - LF32(pl + 0x34), dy = LF32(root + 0x7c) - LF32(pl + 0x38), dz = LF32(root + 0x80) - LF32(pl + 0x3c);
        bool cand = false;
        if (pl && dx * dx + dy * dy + dz * dz > posethr::near2)
        {
            if (animthr::offscreen_or_far(root, false)) cand = true;
            else if (posethr::beyond_fade(s, root)) { cand = true; posethr::faded.fetch_add(1, std::memory_order_relaxed); }
        }
        if (cand)
        {
            if (animthr::Slot* e = animthr::slot_of(g))
            {
                const float now = (float)fnv_host_elapsed();
                if (now - e->t.load(std::memory_order_relaxed) < posethr::iv) cut = true;
                else e->t.store(now, std::memory_order_relaxed);
            }
        }
    }
    if (cut && posethr::hold)
    {
        // The gate 0x00baff60 swapped the two pose buffers (+0x124 current, +0x128 previous) for this frame's full
        // generate; swap them back so the current one is still the last generated pose (without it later readers get
        // the stale or never-filled buffer: T-poses), then return like the function's own early-out.
        posethr::skipped.fetch_add(1, std::memory_order_relaxed);
        const uint32_t cur = M32(g + 0x124);
        M32(g + 0x124) = M32(g + 0x128);
        M32(g + 0x128) = cur;
        s.esp += 8;   // ret 4
    }
    else if (cut)
    {
        posethr::skipped.fetch_add(1, std::memory_order_relaxed);
        const uint8_t o = (uint8_t)M8(g + 0x13e);
        M8(g + 0x13e) = 0;
        f_00bb1b70_orig(s);
        M8(g + 0x13e) = o;
    }
    else f_00bb1b70_orig(s);
    if (posethr::log)
    {
        uint32_t last = posethr::last_report.load(std::memory_order_relaxed);
        if (g_present_count - last >= 600 && posethr::last_report.compare_exchange_strong(last, g_present_count))
        {
            char b[160];
            snprintf(b, sizeof b, "[anim] pose throttle: %.1f graph pose calls a frame, %.1f full generates due, %.1f cut to the cheap path; %.1f on screen past the fade\n",
                     posethr::calls.exchange(0) / 600.0, posethr::full.exchange(0) / 600.0, posethr::skipped.exchange(0) / 600.0, posethr::faded.exchange(0) / 600.0);
            fnv_host_log(b);
        }
    }
}
namespace animthr { extern thread_local int in_cell; }
namespace lcdump {
inline bool ok(uint32_t p) { return p > 0x40000000u && p < 0xa7000000u; }
static bool done = false;
void dump_player()
{
    if (!getenv("FNV_LC_DUMP") || done) return;
    uint32_t pl = M32(0x01b2e8e4u);
    if (!ok(pl) || !ok(M32(pl + 0x40))) return;   // in-world only
    done = true;
    char b[512];
    snprintf(b, sizeof b, "[lc] player %08x formID %08x vt %08x\n", pl, M32(pl + 8), M32(pl));
    fnv_host_log(b);
    for (uint32_t off = 0; off < 0xd0; off += 4)
    {
        uint32_t v = M32(pl + off);
        snprintf(b, sizeof b, "[lc]   pl+%02x %08x%s\n", off, v, ok(v) ? " PTR" : "");
        fnv_host_log(b);
    }
    for (uint32_t off : {0x10u, 0x24u, 0x48u, 0x4cu, 0x88u, 0xccu})
    {
        uint32_t t = M32(pl + off);
        if (!ok(t)) continue;
        snprintf(b, sizeof b, "[lc] pl+%02x -> %08x vt %08x +8 %08x +10 %08x +14 %08x\n", off, t, M32(t), M32(t + 8), M32(t + 0x10), M32(t + 0x14));
        fnv_host_log(b);
    }
}
}  // namespace lcdump
void f_004cddd0(FnvCpu& s)
{
    fadefix::apply(fadefix::player_interior());   // per-frame (cell update): Object Fade >= 5 indoors
    lcdump::dump_player();
    struct Mark { Mark() { ++animthr::in_cell; } ~Mark() { --animthr::in_cell; } } mark;
    if (!animdisc::timing) { f_004cddd0_orig(s); return; }
    auto t0 = std::chrono::steady_clock::now();
    f_004cddd0_orig(s);
    animdisc::cell_ns += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
    ++animdisc::cell_calls;
    (fnv_host_is_main_thread() ? animdisc::cell_main : animdisc::cell_other)++;
    if (g_present_count - animdisc::cell_last >= 300)
    {
        const uint32_t frames = g_present_count - animdisc::cell_last;
        animdisc::cell_last = g_present_count;
        char m[200];
        snprintf(m, sizeof m, "[anim] cell update 0x004cddd0: %.3f ms and %.1f calls per frame (main thread %u, other %u)\n",
                 animdisc::cell_ns.exchange(0) / 1e6 / frames, (double)animdisc::cell_calls.exchange(0) / frames,
                 animdisc::cell_main.exchange(0), animdisc::cell_other.exchange(0));
        fnv_host_log(m);
    }
}

// ---- animation sound events (diagnostics): FNV_SOUNDEV_LOG=1 logs every event the SoundPlay sink 0x004587e0 gets
// (thiscall; [esp+4] = the event: +0 tag, +0xc payload, both pooled strings)
void f_004587e0_orig(FnvCpu& s);
void f_004587e0(FnvCpu& s)
{
    static const bool on = getenv("FNV_SOUNDEV_LOG") && atoi(getenv("FNV_SOUNDEV_LOG"));
    if (on)
    {
        uint32_t ev = M32(s.esp + 4);
        uint32_t tag = ev ? M32(ev) : 0, pay = ev ? M32(ev + 0xc) : 0;
        char b[200];
        snprintf(b, sizeof b, "[soundev] %s.%s\n", tag ? (const char*)(uintptr_t)tag : "?", pay ? (const char*)(uintptr_t)pay : "");
        fnv_host_log(b);
    }
    f_004587e0_orig(s);
}
// the actor's own sink (thiscall, ecx = actor + 0x1c; [esp+4] = the event: +0 tag, +4 holder, +8 payload)
void f_004e8d90_orig(FnvCpu& s);
void f_004e8d90(FnvCpu& s)
{
    static const bool on = getenv("FNV_SOUNDEV_LOG") && atoi(getenv("FNV_SOUNDEV_LOG"));
    if (on)
    {
        uint32_t ev = M32(s.esp + 4);
        uint32_t tag = ev ? M32(ev) : 0, pay = ev ? M32(ev + 8) : 0;
        const char* t = tag ? (const char*)(uintptr_t)tag : "?";
        if (!strncmp(t, "Sound", 5) || !strncmp(t, "weapon", 6) || !strncmp(t, "Weapon", 6))
        {
            char b[220];
            snprintf(b, sizeof b, "[actorev] actor %08x%s: %s.%s\n", s.ecx - 0x1c, s.ecx - 0x1c == M32(0x01b2e8e4u) ? " (player)" : "", t,
                     pay ? (const char*)(uintptr_t)pay : "");
            fnv_host_log(b);
        }
    }
    f_004e8d90_orig(s);
}
// FNV_SOUNDEV_LOG=2: every sound built from a descriptor (thiscall on the audio manager; [esp+4] handle, [esp+8] the
// descriptor interface = form + 0x14, [esp+12] flags): form id, caller, the handle's sound id after
void f_00b9cb60_orig(FnvCpu& s);
void f_00b9cb60(FnvCpu& s)
{
    static const bool on = getenv("FNV_SOUNDEV_LOG") && atoi(getenv("FNV_SOUNDEV_LOG")) >= 2;
    if (!on) { f_00b9cb60_orig(s); return; }
    uint32_t ret = M32(s.esp), h = M32(s.esp + 4), d = M32(s.esp + 8), fl = M32(s.esp + 12);
    uint32_t form = d ? d - 0x14 : 0;
    f_00b9cb60_orig(s);
    char b[160];
    snprintf(b, sizeof b, "[sndbuild] form %08x flags %x from %08x -> %u, id %08x\n", form ? M32(form + 0xc) : 0, fl, ret, s.eax & 0xff, h ? M32(h) : 0);
    fnv_host_log(b);
}
// FNV_SOUNDEV_LOG=2: the audibility box test (cdecl: [esp+4] descriptor form, [esp+8] position) with its answer
void f_00653af0_orig(FnvCpu& s);
void f_00653af0(FnvCpu& s)
{
    static const bool on = getenv("FNV_SOUNDEV_LOG") && atoi(getenv("FNV_SOUNDEV_LOG")) >= 2;
    if (!on) { f_00653af0_orig(s); return; }
    uint32_t ret = M32(s.esp), form = M32(s.esp + 4), p = M32(s.esp + 8);
    auto f = [](uint32_t a) { float v; uint32_t u = M32(a); memcpy(&v, &u, 4); return v; };
    float x = p ? f(p) : 0, y = p ? f(p + 4) : 0, z = p ? f(p + 8) : 0;
    f_00653af0_orig(s);
    char b[180];
    snprintf(b, sizeof b, "[sndbox] form %08x at %.0f %.0f %.0f from %08x -> %u\n", form ? M32(form + 0xc) : 0, x, y, z, ret, s.eax & 0xff);
    fnv_host_log(b);
}
// FNV_SOUNDEV_LOG=2: the fire-and-forget sound helper (cdecl: descriptor form, flags, position*, follow node)
void f_00653a60_orig(FnvCpu& s);
void f_00653a60(FnvCpu& s)
{
    static const bool on = getenv("FNV_SOUNDEV_LOG") && atoi(getenv("FNV_SOUNDEV_LOG")) >= 2;
    if (on)
    {
        uint32_t ret = M32(s.esp), form = M32(s.esp + 4), fl = M32(s.esp + 8), p = M32(s.esp + 12), node = M32(s.esp + 16);
        auto f = [](uint32_t a) { float v; uint32_t u = M32(a); memcpy(&v, &u, 4); return v; };
        char b[200];
        snprintf(b, sizeof b, "[sndplay] form %08x pos %s%.0f %.0f %.0f node %08x (world %.0f %.0f %.0f) flags %x from %08x\n",
                 form ? M32(form + 0xc) : 0, p ? "" : "none ", p ? f(p) : 0.f, p ? f(p + 4) : 0.f, p ? f(p + 8) : 0.f, node,
                 node ? f(node + 0x78) : 0.f, node ? f(node + 0x7c) : 0.f, node ? f(node + 0x80) : 0.f, fl, ret);
        fnv_host_log(b);
    }
    f_00653a60_orig(s);
}
// FNV_SOUNDEV_LOG=2: the XAudio2 sound's voice creation (thiscall; the data source at +0x94, its WAVEFORMATEX at +0x14):
// the data source's vtable, reference count and format before the call, and the result
void f_00ba3a70_orig(FnvCpu& s);
void f_00ba3a70(FnvCpu& s)
{
    static const bool on = getenv("FNV_SOUNDEV_LOG") && atoi(getenv("FNV_SOUNDEV_LOG")) >= 2;
    if (!on) { f_00ba3a70_orig(s); return; }
    uint32_t snd = s.ecx, ret = M32(s.esp), ds = M32(snd + 0x94);
    char b[260];
    snprintf(b, sizeof b, "[sndvoice] sound %08x (vt %08x, id %08x) data %08x vt %08x ref %08x +8 %08x fmt %08x %08x %08x %08x from %08x\n",
             snd, M32(snd), M32(snd + 4), ds, ds ? M32(ds) : 0, ds ? M32(ds + 4) : 0, ds ? M32(ds + 8) : 0,
             ds ? M32(ds + 0x14) : 0, ds ? M32(ds + 0x18) : 0, ds ? M32(ds + 0x1c) : 0, ds ? M32(ds + 0x20) : 0, ret);
    fnv_host_log(b);
    if (ds)
    {
        std::string h = "[sndvoice]   data";
        for (uint32_t o = 0; o < 0x60; o += 4) { char w[12]; snprintf(w, sizeof w, " %08x", M32(ds + o)); h += w; }
        h += " |";
        for (uint32_t o = 0x1f0; o < 0x220; o += 4) { char w[12]; snprintf(w, sizeof w, " %08x", M32(ds + o)); h += w; }
        h += "\n";
        fnv_host_log(h.c_str());
    }
    f_00ba3a70_orig(s);
}
// Bigger interface on 4:3 screens: every Scaleform movie is loaded by 0x00a60c80 (thiscall: menu, view&, name, scale
// mode, background alpha; modes 0 no scale, 1 show all, 2 exact fit, 3 no border). The movies are 16:9: "show all"
// fits them to the screen's width (half size on 640x480, bands above and below), "no border" to its height (2/3 size,
// the sides cropped: the inventory, dialogue, start menu and message boxes already use it). By default the
// show-all movies (HUD, favourites, map, journal, tween, sleep/wait, ...) as no-border too, except the cursor and
// the loading screen. FNV_UI_LOG=1 lists every movie load with its mode.
void f_00a60c80_orig(FnvCpu& s);
void f_00a60c80(FnvCpu& s)
{
    // default: bigger (no border; user 2026-12-24); port.ini uiscale=normal or FNV_UI_SCALEMODE=1 keeps the game's modes
    static const int force = [] {
        if (const char* e = getenv("FNV_UI_SCALEMODE")) return atoi(e) == 1 ? -1 : atoi(e);
        const char* v = portini::get("uiscale");
        return v && !strcmp(v, "normal") ? -1 : 3;
    }();
    static const bool log = getenv("FNV_UI_LOG") && atoi(getenv("FNV_UI_LOG"));
    uint32_t namep = M32(s.esp + 12), mode = M32(s.esp + 16);
    char name[64] = "?";
    if (namep) { int i = 0; for (; i < 63 && M8(namep + i); ++i) name[i] = (char)M8(namep + i); name[i] = 0; }
    if (force >= 0 && mode == 1 && strcmp(name, "CursorMenu") && strcmp(name, "LoadingMenu"))
        M32(s.esp + 16) = (uint32_t)force;
    if (log)
    {
        char b[128];
        snprintf(b, sizeof b, "[ui] movie %s: scale mode %u -> %u\n", name, mode, M32(s.esp + 16));
        fnv_host_log(b);
    }
    f_00a60c80_orig(s);
}

// ---- the port's options in System > Settings > Display (user 2026-12-24) ---------------------------------------------
// scripts/tes5/patch_journal.py (run by the install from the player's Interface archive) appends four entries to the
// Journal movie's Display list after the game's 13: Resolution (next start), Interface Size (next start), FPS Limit,
// FPS Counter. The movie asks the game for values with RequestDisplayOptions (handler 0x008a9a00, cdecl
// (FxDelegateArgs&): args at +0x18, [0] = the entry list) and sends OptionChange [ID, value] (0x008aa940). Our hook on the
// first fills entries 13.. with ID 1000.., value and defaultVal (Scaleform 3 GFxValue {object interface, type, 8-byte
// value}; type 3 number, 6 object, 7 array, 0x40 managed; the game's own calls: GetElement 0x00923ad0 (iface: data,
// index, out*), SetMember 0x00920d20 (iface: data, name, value*, is display object), ObjectRelease 0x00922660 (iface:
// value*, data)); the second handles IDs 1000.. (port.ini) and passes the rest on. Without the patched movie the list has
// 13 entries and nothing changes.
namespace dispopt {
const int kGame = 13, kFirstId = 1000, kCount = 10;   // + Draw Distance, Renderer, Extra Worker Thread, Interior Lighting, Texture Size, Specular (movies patched
                                                     // before them have fewer entries: the missing ones are skipped)
// Resolution and FPS Limit list the display's choices (pal_display.h), built once when the menu first asks; the
// movie's own option arrays (the handhelds' four sizes and 20/30/60) are rewritten with them (fill_options). The labels
// live in this file's .bss (PalChoices): guest-readable, below 4 GB.
PalChoices g_res, g_fps;
void build()
{
    if (g_res.n) return;
    g_res.build_res(resopt::chosen());
    g_fps.build_fps(fpsopt::cap());
    std::string b = "[settings] display choices (display " + std::to_string(pal_display_hz()) + " Hz): resolution";
    for (int i = 0; i < g_res.n; ++i) b += std::string(" ") + g_res.label[i];
    b += "; fps cap";
    for (int i = 0; i < g_fps.n; ++i) b += std::string(" ") + g_fps.label[i];
    fnv_host_log((b + "\n").c_str());
}
int value(int k)
{
    build();
    switch (k)
    {
    case 0: { const int i = g_res.find_res(resopt::chosen()); return i < 0 ? 0 : i; }
    case 1: { const char* v = portini::get("uiscale"); return v && !strcmp(v, "normal") ? 0 : 1; }
    case 2: { const int i = g_fps.find_fps(fpsopt::cap()); return i < 0 ? 0 : i; }
    case 3: return fnv_fps_counter() ? 1 : 0;
    case 4: return drawdist::level();
    case 5: return pal_renderer_value();
    case 6: return joboff::setting() ? 1 : 0;
    case 7: return intlight::fast() ? 1 : 0;
    case 9: return intlight::specular() ? 1 : 0;
    default: { const char* v = portini::get("texsize"); return v && !strcmp(v, "large") ? 0 : v && !strcmp(v, "medium") ? 1 : 2; }
    }
}
int default_value(int k)
{
    switch (k)
    {
    case 0: { const PalRes u = pal_ui_size(); const int i = g_res.find_res({u.w / 2 & ~1, u.h / 2 & ~1}); return i < 0 ? g_res.n - 1 : i; }
    case 1: return 1;
    case 2: { const int i = g_fps.find_fps(60); return i < 0 ? 0 : i; }
    case 3: return 1;
    case 4: return 4;                      // Very Near (the handhelds' setting)
    case 5: return pal_renderer_value();   // the device's default is whatever the launcher picked
    case 6: return 0;                      // the extra worker: off (no gain measured on the H700 or the R36S)
    case 7: return 1;                      // Interior Lighting: Fast
    case 9: return 1;                      // Specular: on
    default: return 2;                     // Texture Size: Small (16 MB, matching the launcher's old env pin)
    }
}
void apply(int k, int v)
{
    build();
    const char* what = "";
    switch (k)
    {
    case 0: if (v >= 0 && v < g_res.n) { portini::set("resolution", g_res.label[v]); what = g_res.label[v]; } break;
    case 1: portini::set("uiscale", v ? "large" : "normal"); what = v ? "large" : "normal"; break;
    case 2: if (v >= 0 && v < g_fps.n) { fpsopt::set_cap(g_fps.fps[v]); what = g_fps.label[v]; } break;
    case 3: portini::set("fpscounter", v ? "on" : "off"); what = v ? "fps counter on" : "fps counter off"; break;
    case 4:                                // applies at once (drawdist::units reads the level every object)
        if (v >= 0 && v < 5) { drawdist::g_level = v; portini::set("drawdist", drawdist::kNames[v]); what = drawdist::kNames[v]; }
        break;
    case 5: if (v != pal_renderer_value()) pal_renderer_set(v ? 1 : 0); what = v ? "vulkan (next start)" : "gles (next start)"; break;
    case 6:                                // from the next job phase (joboff::phase_snapshot)
        joboff::g_setting.store(v ? 1 : 0, std::memory_order_relaxed);
        portini::set("worker", v ? "on" : "off");
        what = v ? "extra worker on" : "extra worker off";
        break;
    case 7:                                // from the next frame (intlight::frame); the renderer compiles the new shaders
        if (intlight::fast() != (v != 0)) { intlight::g_fast = v ? 1 : 0; pal_d3d9_shader_settings(); }
        portini::set("lighting", v ? "fast" : "full");
        what = v ? "interior lighting fast" : "interior lighting full";
        break;
    case 9:                                // from the next frame (intlight::frame); the renderer compiles the new shaders
        if (intlight::specular() != (v != 0)) { intlight::g_spec = v ? 1 : 0; pal_d3d9_shader_settings(); }
        portini::set("specular", v ? "on" : "off");
        what = v ? "specular on" : "specular off";
        break;
    default:                               // Texture Size: publish at once (texpool_present also reads port.ini)
        if (v >= 0 && v <= 2) { g_pal_tex_pool.store((uint32_t)v, std::memory_order_relaxed); portini::set("texsize", v == 0 ? "large" : v == 1 ? "medium" : "small"); what = v == 0 ? "texture size large (96 MB)" : v == 1 ? "texture size medium (64 MB)" : "texture size small (32 MB)"; }
        break;
    }
    char b[96];
    snprintf(b, sizeof b, "[settings] display option %d = %d (%s)\n", k, v, what);
    fnv_host_log(b);
}
double gnum(uint32_t gv) { double d; uint32_t lo = M32(gv + 8), hi = M32(gv + 12); uint64_t u = (uint64_t)hi << 32 | lo; memcpy(&d, &u, 8); return d; }
void set_num(uint32_t gv, double d) { uint64_t u; memcpy(&u, &d, 8); M32(gv) = 0; M32(gv + 4) = 3; M32(gv + 8) = (uint32_t)u; M32(gv + 12) = (uint32_t)(u >> 32); }
// the entry's "options" array (GetMember 0x00923960, iface: data, name, out*, is display object) resized
// (SetArraySize 0x00920450, iface: data, size) and filled with strings (SetElement 0x00920ea0, iface: data, index, value*;
// a GFxValue of type 4 holds a char*, copied into the movie's own string), then released
const char kOptions[] = "options";
void fill_options(FnvCpu& s, uint32_t elem, uint32_t isdo, uint32_t scratch, const char (*labels)[16], int n)
{
    const uint32_t arr = scratch, sv = scratch + 16;
    for (int i = 0; i < 4; ++i) M32(arr + 4 * i) = 0;
    s.ecx = M32(elem);
    uint32_t ga[4] = {M32(elem + 8), (uint32_t)(uintptr_t)kOptions, arr, isdo};
    if (!(fnv_guest_call(s, 0x00923960u, ga, 4) & 0xff) || (M32(arr + 4) & 0x8f) != 7) return;
    s.ecx = M32(arr);
    uint32_t sa[2] = {M32(arr + 8), (uint32_t)n};
    fnv_guest_call(s, 0x00920450u, sa, 2);
    for (int i = 0; i < n; ++i)
    {
        M32(sv) = 0; M32(sv + 4) = 4; M32(sv + 8) = (uint32_t)(uintptr_t)labels[i]; M32(sv + 12) = 0;
        s.ecx = M32(arr);
        uint32_t ea[3] = {M32(arr + 8), (uint32_t)i, sv};
        fnv_guest_call(s, 0x00920ea0u, ea, 3);
    }
    if (M32(arr + 4) & 0x40) { s.ecx = M32(arr); uint32_t ra[2] = {arr, M32(arr + 8)}; fnv_guest_call(s, 0x00922660u, ra, 2); }
}
}  // namespace dispopt

void f_008a9a00_orig(FnvCpu& s);
void f_008a9a00(FnvCpu& s)
{
    const uint32_t fa = M32(s.esp + 4);
    f_008a9a00_orig(s);
    const uint32_t arr = fa ? M32(fa + 0x18) : 0;
    if (!arr || (M32(arr + 4) & 0x8f) != 7) return;
    const uint32_t esp0 = s.esp, ecx0 = s.ecx, eax0 = s.eax;
    const uint32_t elem = (esp0 - 0x100) & ~15u, val = elem + 16;   // scratch GFxValues; calls run below them
    s.esp = elem - 0x100;
    int done = 0;
    for (int k = 0; k < dispopt::kCount; ++k)
    {
        M32(elem) = 0; M32(elem + 4) = 0; M32(elem + 8) = 0; M32(elem + 12) = 0;
        s.ecx = M32(arr);
        uint32_t ga[3] = {M32(arr + 8), (uint32_t)(dispopt::kGame + k), elem};
        fnv_guest_call(s, 0x00923ad0u, ga, 3);
        if ((M32(elem + 4) & 0x8f) != 6 || !M32(elem)) continue;   // no such entry: the movie is not patched
        const uint32_t isdo = (M32(elem + 4) & 0x8f) == 8;
        const struct { uint32_t name; double v; } mem[3] = {{0x010e9e34u, (double)(dispopt::kFirstId + k)},   // "ID"
                                                            {0x010e5e3cu, (double)dispopt::value(k)},        // "value"
                                                            {0x010e9e28u, (double)dispopt::default_value(k)}};   // "defaultVal"
        for (auto& m : mem)
        {
            dispopt::set_num(val, m.v);
            s.ecx = M32(elem);
            uint32_t sa[4] = {M32(elem + 8), m.name, val, isdo};
            fnv_guest_call(s, 0x00920d20u, sa, 4);
        }
        if (k == 0) dispopt::fill_options(s, elem, isdo, val + 16, dispopt::g_res.label, dispopt::g_res.n);
        if (k == 2) dispopt::fill_options(s, elem, isdo, val + 16, dispopt::g_fps.label, dispopt::g_fps.n);
        if (M32(elem + 4) & 0x40) { s.ecx = M32(elem); uint32_t ra[2] = {elem, M32(elem + 8)}; fnv_guest_call(s, 0x00922660u, ra, 2); }
        ++done;
    }
    s.esp = esp0; s.ecx = ecx0; s.eax = eax0;
    static bool said;
    if (!said) { said = true; char b[96]; snprintf(b, sizeof b, "[settings] display options: %d port entries filled\n", done); fnv_host_log(b); }
}

void f_008aa940_orig(FnvCpu& s);
void f_008aa940(FnvCpu& s)
{
    const uint32_t fa = M32(s.esp + 4);
    const uint32_t argv = fa ? M32(fa + 0x18) : 0;
    if (argv && (M32(argv + 4) & 0x8f) == 3 && (M32(argv + 20) & 0x8f) == 3)
    {
        const int id = (int)dispopt::gnum(argv), v = (int)(dispopt::gnum(argv + 16) + 0.5);
        if (id >= dispopt::kFirstId && id < dispopt::kFirstId + dispopt::kCount)
        {
            dispopt::apply(id - dispopt::kFirstId, v);
            s.esp += 4;                                   // cdecl: return to the caller
            return;
        }
    }
    f_008aa940_orig(s);
}

// ---- Navmesh closest-point search cap (repeat-only) --------------------------------------------------------------------
// An NPC stuck where its closest-point goal is unreachable (seen: a world-encounter Thief on a ledge outside Falkreath)
// re-issues a PathingRequestClosePoint ~10 times a second, and each search (NavMeshSearchClosePoint, run loop
// 0x0060f010) floods the whole connected navmesh (~15,000 open-list inserts, ~175 ms on an R36S clone): ~1.4 cores, a
// third of the frame rate there. Repeat-only cap: an actor's search runs in full unless the same actor's last full
// search flooded (>= the cap) less than FNV_PATH_REPEAT_S seconds ago; those repeats stop after FNV_PATH_CAP open-list
// inserts (0x0060d670) and end with the closest point found so far. A first, possibly long, search is never cut and a
// searcher that cannot be identified is never capped. Defaults 2048 inserts / 30 s; FNV_PATH_CAP=0: off.
// The actor: the request constructor 0x006134e0 (PathingRequestClosePoint) finds it on its caller's stack (first word
// whose vtable is Character 0x010d16d4 / Actor 0x010cfcbc / PlayerCharacter 0x010d201c); the background builder
// 0x00616fb0 passes the request to the search, the Actor method 0x006c5810 (ecx = actor) starts direct searches.
// A dropped insert leaves the node detached (+0x30/+0x34 zero), which the unlink at 0x0060dfbd treats as "in no list".
namespace pathcap
{
static const uint32_t cap = getenv("FNV_PATH_CAP") ? (uint32_t)atoi(getenv("FNV_PATH_CAP")) : 2048;
static const uint32_t repeat_s = getenv("FNV_PATH_REPEAT_S") ? (uint32_t)atoi(getenv("FNV_PATH_REPEAT_S")) : 30;
static inline bool active() { return cap && repeat_s; }
thread_local uint32_t in_search = 0, search_n = 0, search_cap = 0, ctx_fn = 0, ctx_arg = 0, ctx_obj = 0;
static bool rd(uint32_t a, void* out, size_t n)
{
    if (a < 0x10000u) return false;
    iovec l{out, n}, r{(void*)(uintptr_t)a, n};
    return process_vm_readv(getpid(), &l, 1, &r, 1, 0) == (ssize_t)n;
}
static uint64_t now_ns() { timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + t.tv_nsec; }
static std::mutex req_mu, fl_mu;
static std::map<uint32_t, uint32_t> req_actor;   // request -> actor
static std::map<uint32_t, uint64_t> flooded;     // actor -> time of its last full search that flooded
static uint32_t search_actor()
{
    uint32_t obj = ctx_obj;
    if (ctx_fn == 0x00616fb0u)
    {
        uint32_t req = 0;
        if (rd(ctx_arg, &req, 4))
        {
            std::lock_guard<std::mutex> lk(req_mu);
            auto it = req_actor.find(req);
            if (it != req_actor.end() && it->second) obj = it->second;
        }
    }
    return obj;
}
static uint32_t limit_for(uint32_t actor, uint64_t now)
{
    if (!actor) return 0;
    std::lock_guard<std::mutex> lk(fl_mu);
    auto it = flooded.find(actor);
    return (it != flooded.end() && now - it->second < (uint64_t)repeat_s * 1000000000ull) ? cap : 0;
}
static void after_full_search(uint32_t actor, uint32_t n, uint64_t now)
{
    if (!actor) return;
    std::lock_guard<std::mutex> lk(fl_mu);
    if (n >= cap)
    {
        const bool fresh = flooded.find(actor) == flooded.end();
        flooded[actor] = now;
        if (fresh)
        {
            char b[160];
            snprintf(b, sizeof b, "[path] cap: actor %08x flooded (%u inserts): its repeats within %u s capped at %u\n",
                     M32(actor + 0xc), n, repeat_s, cap);
            fnv_host_log(b);
        }
    }
    else flooded.erase(actor);
    if (flooded.size() > 4096) flooded.clear();
}
template <void (*ORIG)(FnvCpu&)>
static void ctx_call(FnvCpu& s, uint32_t fn, uint32_t obj)
{
    const uint32_t pf = ctx_fn, pa = ctx_arg, po = ctx_obj;
    ctx_fn = fn; ctx_arg = M32(s.esp + 4); if (obj) ctx_obj = obj;
    ORIG(s);
    ctx_fn = pf; ctx_arg = pa; ctx_obj = po;
}
}  // namespace pathcap

void f_006134e0_orig(FnvCpu& s);
void f_006134e0(FnvCpu& s)
{
    if (!pathcap::active()) { f_006134e0_orig(s); return; }
    const uint32_t esp0 = s.esp;
    f_006134e0_orig(s);
    const uint32_t req = s.eax;
    uint32_t w[384], actor = 0;
    if (pathcap::rd(esp0, w, sizeof w))
        for (int i = 1; i < 384 && !actor; ++i)
        {
            uint32_t vt;
            if (w[i] < 0x01000000u || (w[i] & 3) || !pathcap::rd(w[i], &vt, 4)) continue;
            if (vt == 0x010d16d4u || vt == 0x010cfcbcu || vt == 0x010d201cu) actor = w[i];
        }
    std::lock_guard<std::mutex> lk(pathcap::req_mu);
    if (pathcap::req_actor.size() > 8192) pathcap::req_actor.clear();
    pathcap::req_actor[req] = actor;
}
void f_006c5810_orig(FnvCpu& s);
void f_006c5810(FnvCpu& s) { if (!pathcap::active()) { f_006c5810_orig(s); return; } pathcap::ctx_call<f_006c5810_orig>(s, 0x006c5810u, s.ecx); }
void f_00616fb0_orig(FnvCpu& s);
void f_00616fb0(FnvCpu& s) { if (!pathcap::active()) { f_00616fb0_orig(s); return; } pathcap::ctx_call<f_00616fb0_orig>(s, 0x00616fb0u, 0); }
void f_0060f010_orig(FnvCpu& s);
void f_0060f010(FnvCpu& s)
{
    using namespace pathcap;
    if (!active()) { f_0060f010_orig(s); return; }
    const uint32_t actor = search_actor();
    const uint64_t t = now_ns();
    const uint32_t pi = in_search, pn = search_n, pc = search_cap, lim = limit_for(actor, t);
    in_search = lim ? 1 : 2;   // 1: capped search; 2: full search, inserts only counted
    search_n = 0; search_cap = lim;
    f_0060f010_orig(s);
    if (!lim) after_full_search(actor, search_n, t);
    in_search = pi; search_n = pn; search_cap = pc;
}
void f_0060d670_orig(FnvCpu& s);
void f_0060d670(FnvCpu& s)
{
    using namespace pathcap;
    if (in_search && ++search_n > search_cap && in_search == 1)
    {
        const uint32_t node = M32(s.esp + 4);   // thiscall(list, node), ret 4; callers ignore eax
        M32(node + 0x30) = 0; M32(node + 0x34) = 0;
        s.esp += 8;
        return;
    }
    f_0060d670_orig(s);
}

// ---- native bone basis combine 0x0064bbc0 (ecx=out, [esp+4]=P, [esp+8]=L; ret 8) -------------------------------
// Lifted SSE chain is a quaternion multiply: s=(t1+t0)+t2 with t_i=P_i*L_i;
// Z0 = P0*L3 + (L0*P3 + (P1*L2-P2*L1)); Z1 = P1*L3 + (L1*P3 + (P2*L0-P0*L2));
// Z2 = P2*L3 + L2*P3; out = (Z0, Z1, Z2, t3-s). Separate float ops only (-ffp-contract=off).
namespace fast64bbc0
{
const bool on = !(getenv("FNV_FAST_64BBC0") && !atoi(getenv("FNV_FAST_64BBC0")));
const bool check = getenv("FNV_FAST_64BBC0_CHECK") && atoi(getenv("FNV_FAST_64BBC0_CHECK"));
uint32_t n_checked = 0, n_bad = 0;
void combine(uint32_t out, uint32_t p, uint32_t l)
{
    const float p0 = MF(p), p1 = MF(p + 4), p2 = MF(p + 8), p3 = MF(p + 12);
    const float l0 = MF(l), l1 = MF(l + 4), l2 = MF(l + 8), l3 = MF(l + 12);
    const float t0 = p0 * l0, t1 = p1 * l1, t2 = p2 * l2, t3 = p3 * l3;
    const float s = t2 + (t1 + t0);
    const float z0 = p0 * l3 + (l0 * p3 + (p1 * l2 - p2 * l1));
    const float z1 = p1 * l3 + (l1 * p3 + (p2 * l0 - p0 * l2));
    const float z2 = p2 * l3 + (l2 * p3 + (p0 * l1 - p1 * l0));
    MF(out) = z0; MF(out + 4) = z1; MF(out + 8) = z2; MF(out + 12) = t3 - s;
}
}
void f_0064bbc0_orig(FnvCpu& s);
void f_0064bbc0(FnvCpu& s)
{
    const uint32_t out = s.ecx, p = M32(s.esp + 4), l = M32(s.esp + 8);
    if (!fast64bbc0::on) { f_0064bbc0_orig(s); return; }
    if (fast64bbc0::check)
    {
        const uint32_t esp0 = s.esp, ecx0 = s.ecx, eax0 = s.eax, ebx0 = s.ebx, esi0 = s.esi, edi0 = s.edi;
        uint32_t pw[4], lw[4], lifted[4];
        for (int i = 0; i < 4; ++i) { pw[i] = M32(p + 4 * i); lw[i] = M32(l + 4 * i); }
        f_0064bbc0_orig(s);                                          // lifted first: its result stands
        for (int i = 0; i < 4; ++i) lifted[i] = M32(out + 4 * i);
        for (int i = 0; i < 4; ++i) { M32(p + 4 * i) = pw[i]; M32(l + 4 * i) = lw[i]; }  // out may alias an input
        fast64bbc0::combine(out, p, l);
        ++fast64bbc0::n_checked;
        if (memcmp((void*)(uintptr_t)out, lifted, 16) && ++fast64bbc0::n_bad <= 20)
        {
            char b[320];
            snprintf(b, sizeof b, "[64bbc0] mismatch P=%08x %08x %08x %08x L=%08x %08x %08x %08x out=%08x: native %08x %08x %08x %08x vs lifted %08x %08x %08x %08x\n",
                     pw[0], pw[1], pw[2], pw[3], lw[0], lw[1], lw[2], lw[3], out,
                     M32(out), M32(out + 4), M32(out + 8), M32(out + 12),
                     lifted[0], lifted[1], lifted[2], lifted[3]);
            fnv_host_log(b);
        }
        for (int i = 0; i < 4; ++i) { M32(out + 4 * i) = lifted[i]; M32(p + 4 * i) = pw[i]; M32(l + 4 * i) = lw[i]; }
        s.esp = esp0; s.ecx = ecx0; s.eax = eax0; s.ebx = ebx0; s.esi = esi0; s.edi = edi0;
        if (fast64bbc0::n_checked % 200000 == 0)
        {
            char b[120];
            snprintf(b, sizeof b, "[64bbc0] %u calls checked, %u mismatches\n", fast64bbc0::n_checked, fast64bbc0::n_bad);
            fnv_host_log(b);
        }
    }
    else fast64bbc0::combine(out, p, l);
    s.esp += 12;   // ret 8
}

// ---- native spline helpers (FNV_SPLINE_NATIVE, default on; FNV_SPLINE_CHECK=1: dual-run compare) -----------------
// 0xe06850 FindKeyInterval(n, p, t, knots): binary search over knot bytes. 0xe069d0 readKnots: header + U fill.
// 0xe06af0 DecodeSplineFrames stays lifted (a native loop calling the unpackers through fnv_guest_call faulted on the
// H700); its tes5_hooks.txt entry is a plain forwarder so the lift does not change.
namespace splinenat
{
const bool on = !(getenv("FNV_SPLINE_NATIVE") && !atoi(getenv("FNV_SPLINE_NATIVE")));
const bool check = getenv("FNV_SPLINE_CHECK") && atoi(getenv("FNV_SPLINE_CHECK"));
uint32_t n_checked = 0, n_bad = 0;
void report_bad(const char* name)
{
    if (++n_bad <= 20) { char b[128]; snprintf(b, sizeof b, "[spline] %s mismatch (%u of %u checked)\n", name, n_bad, n_checked); fnv_host_log(b); }
}
uint32_t find_key_interval(uint32_t n, uint32_t p, uint8_t t, const uint8_t* k)
{
    if (t >= k[n + 1]) return n;
    if (t <= k[0]) return p;
    int32_t lo = (int32_t)n + 1, hi = (int32_t)p;
    for (;;)
    {
        const int32_t mid = (lo + hi) >> 1;
        if (t < k[mid]) lo = mid;
        else if (t < k[mid + 1]) return (uint32_t)mid;
        else hi = mid;
    }
}
// readKnots: returns span; writes *n_out, *p_out, U[2p] floats (byte * frameDuration in double)
uint32_t read_knots(uint32_t* cursor, uint32_t* n_out, uint32_t* p_out, uint32_t t, float fd, float* U)
{
    uint32_t addr = *cursor;
    const uint32_t n = M16(addr); addr += 2;
    const uint32_t p = M8(addr);
    const uint8_t* knots = (const uint8_t*)(uintptr_t)(addr + 1);
    const uint32_t span = find_key_interval(n, p, (uint8_t)t, knots);
    for (uint32_t i = 0; i < 2 * p; ++i)
        U[i] = (float)((double)knots[(int32_t)span - (int32_t)p + 1 + (int32_t)i] * (double)fd);
    *cursor = (uint32_t)(uintptr_t)knots + p + n + 2;
    *n_out = n; *p_out = p;
    return span;
}
}
void f_00e06850_orig(FnvCpu& s);
void f_00e06850(FnvCpu& s)
{
    const uint32_t n = M32(s.esp + 4), p = M32(s.esp + 8), t = M8(s.esp + 12), knots = M32(s.esp + 16);
    if (!splinenat::on) { f_00e06850_orig(s); return; }
    const uint32_t r = splinenat::find_key_interval(n, p, t, (const uint8_t*)(uintptr_t)knots);
    if (splinenat::check)
    {
        const uint32_t esp0 = s.esp, ecx0 = s.ecx, eax0 = s.eax, ebx0 = s.ebx, esi0 = s.esi, edi0 = s.edi;
        f_00e06850_orig(s);
        ++splinenat::n_checked;
        if (s.eax != r) splinenat::report_bad("FindKeyInterval");
        s.esp = esp0; s.ecx = ecx0; s.eax = r; s.ebx = ebx0; s.esi = esi0; s.edi = edi0;
    }
    else s.eax = r;
    s.esp += 4;   // ret
}
void f_00e069d0_orig(FnvCpu& s);
void f_00e069d0(FnvCpu& s)
{
    if (!splinenat::on) { f_00e069d0_orig(s); return; }
    uint32_t* cursor = (uint32_t*)(uintptr_t)M32(s.esp + 4);
    if (M8(*cursor + 2) > 4) { f_00e069d0_orig(s); return; }   // native U fill only for small degrees
    uint32_t* n_out = (uint32_t*)(uintptr_t)M32(s.esp + 8);
    uint32_t* p_out = (uint32_t*)(uintptr_t)M32(s.esp + 12);
    const uint32_t t = M32(s.esp + 16);
    const float fd = MF(s.esp + 20);
    float* U = (float*)(uintptr_t)M32(s.esp + 24);
    const uint32_t maxu = 2 * M8(*cursor + 2);   // p is the byte after the u16 header
    if (!splinenat::check || maxu > 16)
    {
        s.eax = splinenat::read_knots(cursor, n_out, p_out, t, fd, U);
        s.esp += 4;   // ret
        return;
    }
    uint32_t saved_cursor = *cursor, saved_n = *n_out, saved_p = *p_out;
    float native_U[16];
    const uint32_t r = splinenat::read_knots(cursor, n_out, p_out, t, fd, U);
    for (uint32_t i = 0; i < maxu; ++i) native_U[i] = U[i];
    const uint32_t nc = *cursor, nn = *n_out, np = *p_out;
    *cursor = saved_cursor; *n_out = saved_n; *p_out = saved_p;
    const uint32_t esp0 = s.esp, ecx0 = s.ecx, eax0 = s.eax, ebx0 = s.ebx, esi0 = s.esi, edi0 = s.edi;
    f_00e069d0_orig(s);
    ++splinenat::n_checked;
    bool bad = (s.eax != r) || (*cursor != nc) || (*n_out != nn) || (*p_out != np);
    for (uint32_t i = 0; i < maxu && !bad; ++i) bad = memcmp(&U[i], &native_U[i], 4) != 0;
    if (bad && splinenat::n_bad < 3)
    {
        char b[320];
        snprintf(b, sizeof b, "[spline] readKnots detail: in cursor=%08x t=%08x fd=%08x U=%08x | native span=%u cur=%08x n=%u p=%u U=%08x %08x %08x %08x %08x %08x | lifted span=%u cur=%08x n=%u p=%u U=%08x %08x %08x %08x %08x %08x\n",
                 saved_cursor, t, *(uint32_t*)&fd, (uint32_t)(uintptr_t)U, r, nc, nn, np,
                 *(uint32_t*)&native_U[0], maxu > 1 ? *(uint32_t*)&native_U[1] : 0u, maxu > 2 ? *(uint32_t*)&native_U[2] : 0u,
                 maxu > 3 ? *(uint32_t*)&native_U[3] : 0u, maxu > 4 ? *(uint32_t*)&native_U[4] : 0u, maxu > 5 ? *(uint32_t*)&native_U[5] : 0u,
                 s.eax, *cursor, *n_out, *p_out, *(uint32_t*)&U[0], maxu > 1 ? *(uint32_t*)&U[1] : 0u, maxu > 2 ? *(uint32_t*)&U[2] : 0u,
                 maxu > 3 ? *(uint32_t*)&U[3] : 0u, maxu > 4 ? *(uint32_t*)&U[4] : 0u, maxu > 5 ? *(uint32_t*)&U[5] : 0u);
        fnv_host_log(b);
    }
    if (bad) splinenat::report_bad("readKnots");
    s.esp = esp0; s.ecx = ecx0; s.eax = r; s.ebx = ebx0; s.esi = esi0; s.edi = edi0;
    s.esp += 4;   // ret
}
void f_00e06af0_orig(FnvCpu& s);
void f_00e06af0(FnvCpu& s) { f_00e06af0_orig(s); }


// ---- Havok frame time (issue #4, the intro cart) ----------------------------------------------------------------------
// 0x00d0db50(delta, complex, ..) sets this frame's physics time [0x012d18dc] and step [0x012d18e0]:
//   step = fMaxTime (1/60 s; complex, i.e. a dragon loaded: 1/30), time = min(debt + delta, maxSteps (3; complex 1) * step),
// the rest is kept as debt [0x01bb5e20]. So below 20 fps (30 with a dragon) physics ran in slow motion: 27 s of debt after
// 25 s of the intro ride at 9 fps, 107 s at the end at 12 fps, the carts behind the scene; and a debt left by a load made
// physics run fast afterwards. Bodies that follow animations get the velocity distance / time (0x00d36c2b).
// So: each frame is simulated whole, in n equal steps of about 1/60 s, at most FNV_HAVOK_STEPS (default 8; 0 = stock), then
// longer ones (the engine scales its solver iterations with the step, 0x00d0dc10). Above 60 fps: one step a frame.
// This is not what threw the carts over: that was the actor throttle (actthr above).
void f_00d0db50_orig(FnvCpu& s);
void f_00581690_orig(FnvCpu& s);
namespace cartlog
{
const bool on = getenv("FNV_CART_LOG") != nullptr;
struct Pair { uint32_t cart, horse; };
std::vector<Pair> v;
double game_t = 0, next = 0;
void tick(FnvCpu& s, float d)
{
    game_t += d;
    static const int jit = getenv("FNV_CART_JITTER") ? atoi(getenv("FNV_CART_JITTER")) : 0;   // tests: uneven frames, up to <ms> longer, 1 in 16 four times that
    if (jit > 0 && !v.empty())
    {
        static uint32_t r = 12345; r = r * 1664525u + 1013904223u;
        const int ms = (int)((r >> 8) % (uint32_t)jit) * ((r >> 27) < 2 ? 4 : 1);
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    }
    static double ref_next = 0;
    static std::vector<uint32_t> refs = [] { std::vector<uint32_t> r; if (const char* e = getenv("FNV_REF_LOG")) for (const char* q = e; *q;) { char* x; r.push_back((uint32_t)strtoul(q, &x, 16)); q = *x ? x + 1 : x; } return r; }();
    if (game_t >= ref_next) for (uint32_t fid : refs)   // FNV_REF_LOG=<hex form ids, comma-separated> (tests): positions via LookupFormByID 0x00451a30
    {
        const uint32_t f = fnv_guest_call(s, 0x00451a30u, &fid, 1);
        if (!f) continue;
        const uint32_t cell = M32(f + 0x40);
        char b[260]; snprintf(b, sizeof b, "[ref] t %.2f %08x form %08x pos %.1f %.1f %.1f rot %.4f %.4f %.4f flags %08x cell %08x (%08x)\n", game_t, fid, f,
                              LF32(f + 0x34), LF32(f + 0x38), LF32(f + 0x3c), LF32(f + 0x28), LF32(f + 0x2c), LF32(f + 0x30), M32(f + 8),
                              cell, cell ? M32(cell + 0xc) : 0);
        fnv_host_log(b);
    }
    if (game_t >= ref_next) ref_next = game_t + 0.5;
    if (v.empty() || game_t < next) return;
    next = game_t + 0.5;
    int i = 0;
    for (const Pair& p : v)
    {
        const uint32_t ecx0 = s.ecx;
        s.ecx = p.cart;
        const uint32_t n = fnv_guest_call(s, 0x004d52c0u, nullptr, 0);
        s.ecx = ecx0;
        const float up = n ? LF32(n + 0x54 + 32) : 9.f;
        const float x = n ? LF32(n + 0x78) : 0, y = n ? LF32(n + 0x7c) : 0, z = n ? LF32(n + 0x80) : 0;
        const float hx = LF32(p.horse + 0x34), hy = LF32(p.horse + 0x38), hz = LF32(p.horse + 0x3c);
        char b[260];
        snprintf(b, sizeof b, "[cart] t %.2f #%d dt %.1f sim %.1f step %.1f debt %.1f up %.3f cart %.0f %.0f %.0f horse %.0f %.0f %.0f dist %.0f\n",
                 game_t, i++, d * 1e3, LF32(0x012d18dcu) * 1e3, LF32(0x012d18e0u) * 1e3, LF32(0x01bb5e20u) * 1e3, up, x, y, z, hx, hy, hz,
                 sqrtf((x - hx) * (x - hx) + (y - hy) * (y - hy)));
        fnv_host_log(b);
    }
}
}
void f_00581690(FnvCpu& s)
{
    const uint32_t a = M32(s.esp + 4), b = M32(s.esp + 8);
    if (b) actthr::add_cart_horse(M32(b + 0xc));
    f_00581690_orig(s);
    if (!cartlog::on || !a || !b) return;
    for (auto& p : cartlog::v) if (p.cart == a) { p.horse = b; return; }
    cartlog::v.push_back({a, b});
    char m[120]; snprintf(m, sizeof m, "[cart] tether cart %08x horse %08x (forms %08x %08x)\n", M32(a + 0xc), M32(b + 0xc), a, b); fnv_host_log(m);
}
void f_00d0db50(FnvCpu& s)
{
    static const int maxn = getenv("FNV_HAVOK_STEPS") ? atoi(getenv("FNV_HAVOK_STEPS")) : 8;
    const float d = LF32(s.esp + 4);
    f_00d0db50_orig(s);
    const float step = LF32(0x012d18e0u);
    if (maxn > 0 && d > 0.f && step > 0.f)
    {
        const float t = fminf(d, 0.25f);   // a hitch longer than that is dropped, not owed
        int n = (int)ceilf(t / step - 0.25f);
        n = n < 1 ? 1 : n > maxn ? maxn : n;
        const float h = t / (float)n, zero = 0.f;
        memcpy(&M32(0x012d18dcu), &t, 4);
        memcpy(&M32(0x012d18e0u), &h, 4);
        memcpy(&M32(0x01bb5e20u), &zero, 4);
    }
    if (cartlog::on) cartlog::tick(s, d);
}

