// GLES 3 backend for the PAL's Direct3D 9 command ring (gfx_gles.h). Mirrors web/recomp/renderer.js:
//   - textures: D3D formats map to GL formats; BGRA data is swapped on upload; DXT/ATI blocks are decoded on the CPU
//     (the Mali-G31 has no BC formats); FNV_TEX_SKIP (default 1) drops the top mip of big textures to save memory;
//   - shaders: translated at creation (gfx_d3dbc.cpp), programs linked per VS/PS pair on first use;
//   - Y flip: shaders negate gl_Position.y, so images are stored top row first as in D3D and viewports/scissors keep
//     D3D's top-left coordinates; the Present blit flips the back buffer onto the window;
//   - culling: with y negated, window coordinates equal D3D's top-left screen coordinates numerically, so a triangle
//     D3D calls clockwise (in its y-down frame) has positive area, which GL calls counter-clockwise: D3D's front face
//     is GL_CCW here (glFrontFace(GL_CCW) throughout; measured: GL_CW culled every draw).
#include "gfx_gles.h"

#include <GLES3/gl31.h>   // gl3.h plus the 3.1 constants (atomic counters); 3.1 calls go through eglGetProcAddress
#include <EGL/egl.h>
#ifndef GL_DEPTH_STENCIL_TEXTURE_MODE
#define GL_DEPTH_STENCIL_TEXTURE_MODE 0x90EA       // GLES 3.1: sample the depth of a depth-stencil texture
#endif

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <fcntl.h>
#include <set>

#include <sys/stat.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <unordered_set>
#include <mutex>
#include <thread>
#include <atomic>
#include <chrono>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "gfx_d3dbc.h"
#include "gfx_shsrc.h"
#include "gfx_texpack.h"
#include "gfx_stream.h"
#ifdef FNV_ETCPAK
#include "ProcessRGB.hpp"
#endif
#include "pal_d3d9.h"
bool fnv_fxaa();   // fnv_hooks.cpp: Settings > Display "Anti-aliasing"
#include "pal_occlusion.h"

const std::vector<uint32_t>* pal_lightcap_twin(const std::string& key);   // pal_d3d9.cpp: a pixel-shader variant's bytecode
std::vector<std::string> pal_ps_variants(const std::string& key);        // pal_d3d9.cpp: the shaders drawn in place of a lighting shader
bool pal_ps_variant_unused(const std::string& key);                      // pal_d3d9.cpp: a lighting shader these settings never draw
namespace {

void glog(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void glog(const char* fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    fnv_host_log(buf);
}
float fl(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
uint32_t fourcc(const char* c) { return (uint32_t)c[0] | ((uint32_t)c[1] << 8) | ((uint32_t)c[2] << 16) | ((uint32_t)c[3] << 24); }
const uint32_t F_DXT1 = fourcc("DXT1"), F_DXT2 = fourcc("DXT2"), F_DXT3 = fourcc("DXT3"), F_DXT4 = fourcc("DXT4"),
               F_DXT5 = fourcc("DXT5"), F_ATI1 = fourcc("ATI1"), F_ATI2 = fourcc("ATI2"), F_INTZ = fourcc("INTZ"),
               F_NULL = fourcc("NULL");

// ---- render states (D3DRENDERSTATETYPE) -----------------------------------------------------------------------------
enum
{
    RS_ZENABLE = 7, RS_ZWRITEENABLE = 14, RS_ALPHATESTENABLE = 15, RS_SRCBLEND = 19, RS_DESTBLEND = 20, RS_CULLMODE = 22,
    RS_ZFUNC = 23, RS_ALPHAREF = 24, RS_ALPHAFUNC = 25, RS_ALPHABLENDENABLE = 27, RS_STENCILENABLE = 52,
    RS_STENCILFAIL = 53, RS_STENCILZFAIL = 54, RS_STENCILPASS = 55, RS_STENCILFUNC = 56, RS_STENCILREF = 57,
    RS_STENCILMASK = 58, RS_STENCILWRITEMASK = 59, RS_COLORWRITEENABLE = 168, RS_BLENDOP = 171,
    RS_SCISSORTESTENABLE = 174, RS_SLOPESCALEDEPTHBIAS = 175, RS_TWOSIDEDSTENCILMODE = 185, RS_CCW_STENCILFAIL = 186,
    RS_CCW_STENCILZFAIL = 187, RS_CCW_STENCILPASS = 188, RS_CCW_STENCILFUNC = 189, RS_BLENDFACTOR = 193,
    RS_DEPTHBIAS = 195, RS_SEPARATEALPHABLENDENABLE = 206, RS_SRCBLENDALPHA = 207, RS_DESTBLENDALPHA = 208,
    RS_BLENDOPALPHA = 209,
};

GLenum blend_factor(uint32_t b)
{
    switch (b)
    {
    case 1: return GL_ZERO; case 2: return GL_ONE; case 3: return GL_SRC_COLOR; case 4: return GL_ONE_MINUS_SRC_COLOR;
    case 5: return GL_SRC_ALPHA; case 6: return GL_ONE_MINUS_SRC_ALPHA; case 7: return GL_DST_ALPHA;
    case 8: return GL_ONE_MINUS_DST_ALPHA; case 9: return GL_DST_COLOR; case 10: return GL_ONE_MINUS_DST_COLOR;
    case 11: return GL_SRC_ALPHA_SATURATE; case 12: return GL_SRC_ALPHA; case 13: return GL_ONE_MINUS_SRC_ALPHA;
    case 14: return GL_CONSTANT_COLOR; case 15: return GL_ONE_MINUS_CONSTANT_COLOR; default: return GL_ONE;
    }
}
GLenum blend_op(uint32_t o)
{
    switch (o) { case 2: return GL_FUNC_SUBTRACT; case 3: return GL_FUNC_REVERSE_SUBTRACT; case 4: return GL_MIN; case 5: return GL_MAX;
                 default: return GL_FUNC_ADD; }
}
GLenum cmp_func(uint32_t c)
{
    switch (c) { case 1: return GL_NEVER; case 2: return GL_LESS; case 3: return GL_EQUAL; case 4: return GL_LEQUAL;
                 case 5: return GL_GREATER; case 6: return GL_NOTEQUAL; case 7: return GL_GEQUAL; default: return GL_ALWAYS; }
}
GLenum stencil_op(uint32_t o)
{
    switch (o) { case 2: return GL_ZERO; case 3: return GL_REPLACE; case 4: return GL_INCR; case 5: return GL_DECR;
                 case 6: return GL_INVERT; case 7: return GL_INCR_WRAP; case 8: return GL_DECR_WRAP; default: return GL_KEEP; }
}
GLenum address(uint32_t a)
{
    switch (a) { case 2: return GL_MIRRORED_REPEAT; case 3: case 4: case 5: return GL_CLAMP_TO_EDGE; default: return GL_REPEAT; }
}

// ---- formats ------------------------------------------------------------------------------------------------------
enum Conv { C_NONE, C_BGRA, C_16TO8, C_BLOCK, C_DROP };
struct Fmt
{
    GLenum ifmt = GL_RGBA8, fmt = GL_RGBA, type = GL_UNSIGNED_BYTE;
    Conv conv = C_NONE;
    GLint swz[4] = {GL_RED, GL_GREEN, GL_BLUE, GL_ALPHA};
    bool depth = false, none = false, renderable = true;
    uint32_t bpp = 4;                   // bytes per pixel of the data the PAL sends (not blocks)
};
bool g_float_rt = false;
// 32-bit float textures (R32F, RG32F, RGBA32F) are not filterable in GLES 3.0 without GL_OES_texture_float_linear (the
// Mali-G31 blob lacks it): a linear sampler makes them incomplete and every fetch returns 0. Skyrim samples its R32F
// depth texture linearly for soft particles and fog clouds, which then drew as hard-edged opaque boxes (2026-12-23).
bool g_float_linear = false;
Fmt format_of(uint32_t f, bool target)
{
    Fmt m;
    auto sw = [&](GLint r, GLint g, GLint b, GLint a) { m.swz[0] = r; m.swz[1] = g; m.swz[2] = b; m.swz[3] = a; };
    switch (f)
    {
    case 21: m.conv = target ? C_NONE : C_BGRA; break;
    case 22: m.conv = target ? C_NONE : C_BGRA; sw(GL_RED, GL_GREEN, GL_BLUE, GL_ONE); break;
    case 32: break;
    case 33: sw(GL_RED, GL_GREEN, GL_BLUE, GL_ONE); break;
    case 23: m.ifmt = GL_RGB565; m.fmt = GL_RGB; m.type = GL_UNSIGNED_SHORT_5_6_5; m.bpp = 2; break;
    case 24: case 25: case 26: m.conv = target ? C_NONE : C_16TO8; m.bpp = 2; if (f == 24) sw(GL_RED, GL_GREEN, GL_BLUE, GL_ONE); break;
    case 28: m.ifmt = GL_R8; m.fmt = GL_RED; m.bpp = 1; sw(GL_ZERO, GL_ZERO, GL_ZERO, GL_RED); m.renderable = false; break;
    case 50: m.ifmt = GL_R8; m.fmt = GL_RED; m.bpp = 1; sw(GL_RED, GL_RED, GL_RED, GL_ONE); m.renderable = false; break;
    case 51: m.ifmt = GL_RG8; m.fmt = GL_RG; m.bpp = 2; sw(GL_RED, GL_RED, GL_RED, GL_GREEN); m.renderable = false; break;
    case 31: m.ifmt = GL_RGB10_A2; m.type = GL_UNSIGNED_INT_2_10_10_10_REV; break;
    case 35: m.ifmt = GL_RGB10_A2; m.type = GL_UNSIGNED_INT_2_10_10_10_REV; sw(GL_BLUE, GL_GREEN, GL_RED, GL_ALPHA); break;
    case 36: m.ifmt = GL_RGBA16F; m.type = GL_HALF_FLOAT; m.bpp = 8; m.conv = C_DROP; break;   // unorm16: no GLES format
    case 111: m.ifmt = GL_R16F; m.fmt = GL_RED; m.type = GL_HALF_FLOAT; m.bpp = 2; break;
    case 112: m.ifmt = GL_RG16F; m.fmt = GL_RG; m.type = GL_HALF_FLOAT; m.bpp = 4; break;
    case 113: m.ifmt = GL_RGBA16F; m.type = GL_HALF_FLOAT; m.bpp = 8; break;
    case 114: m.ifmt = GL_R32F; m.fmt = GL_RED; m.type = GL_FLOAT; m.bpp = 4; break;
    case 115: m.ifmt = GL_RG32F; m.fmt = GL_RG; m.type = GL_FLOAT; m.bpp = 8; break;
    case 116: m.ifmt = GL_RGBA32F; m.type = GL_FLOAT; m.bpp = 16; break;
    case 71: case 73: case 75: case 77: case 79: case 80: case 82: case 83:
        m.ifmt = GL_DEPTH24_STENCIL8; m.fmt = GL_DEPTH_STENCIL; m.type = GL_UNSIGNED_INT_24_8; m.depth = true; break;
    default:
        if (f == F_INTZ) { m.ifmt = GL_DEPTH24_STENCIL8; m.fmt = GL_DEPTH_STENCIL; m.type = GL_UNSIGNED_INT_24_8; m.depth = true; }
        else if (f == F_NULL) m.none = true;
        else if (f == F_DXT1 || f == F_DXT2 || f == F_DXT3 || f == F_DXT4 || f == F_DXT5 || f == F_ATI1 || f == F_ATI2) m.conv = C_BLOCK;
        break;
    }
    // FNV_GFX_HDR8: half-float render targets stored as RGBA8 (half the bandwidth; HDR above 1.0 clips)
    static bool hdr8 = getenv("FNV_GFX_HDR8") && atoi(getenv("FNV_GFX_HDR8"));
    if (target && hdr8 && m.type == GL_HALF_FLOAT) { m.ifmt = GL_RGBA8; m.fmt = GL_RGBA; m.type = GL_UNSIGNED_BYTE; m.bpp = 4; }
    if ((m.type == GL_HALF_FLOAT || m.type == GL_FLOAT) && !g_float_rt) m.renderable = false;
    return m;
}


// FNV_MALLOC_ATTR=1 (diagnosis): the glibc heap change (mallinfo2 in-use bytes, process-wide, so other threads add noise)
// across the renderer's GL calls by kind, logged with the memory line: what the GL driver keeps on the CPU per object.
#include <malloc.h>
namespace mattr
{
enum { PROG, BUF_NEW, BUF_UP, TEX_NEW, TEX_UP, DESTROY, DRAW, N };
static const char* const names[N] = {"programs", "buffer creates", "buffer uploads", "texture creates", "texture uploads", "destroys", "draws"};
static const bool on = [] { const char* e = getenv("FNV_MALLOC_ATTR"); return e && atoi(e); }();
static long long acc[N]; static unsigned long long cnt[N];
struct Scope
{
    int k; size_t u0 = 0;
    explicit Scope(int kind) : k(kind) { if (on) u0 = mallinfo2().uordblks; }
    ~Scope() { if (on) { acc[k] += (long long)mallinfo2().uordblks - (long long)u0; ++cnt[k]; } }
};
}
// ---- resources ------------------------------------------------------------------------------------------------------
struct Tex
{
    uint32_t id, kind, fmt, w, h, depth, levels, usage;
    Fmt f;
    GLuint gl = 0;
    GLenum target = GL_TEXTURE_2D;
    uint32_t skip = 0, gw = 1, gh = 1, glevels = 1;
    bool render = false;
    bool deferred = false;          // DXT: GL storage made on the first upload, once its format (ETC2 RGB/RGBA) is known
    uint32_t cfmt = 0;              // the compressed GL format of the storage (0: uncompressed)
    uint32_t uploaded_frame = 0, created_frame = 0;   // diagnosis (slow draws)
    bool chained = false;           // built from a pack's mip chain (gfx_texpack.h): the game's own levels ignored
    texstream::State st;            // streaming (gfx_stream.h): st.pk set when its top levels come and go
};

// texture packs (gfx_texpack.h): the index in memory, the data read on demand
using Pack = texpack::PackFile;
struct Buf
{
    uint32_t id, size, kind;
    GLuint gl = 0;                  // its own GL buffer, or the arena's (suballocated)
    int arena = -1;                 // suballocated: index into Gles::arenas, data at [base, base + size)
    uint32_t base = 0;
    uint32_t vlo = ~0u, vhi = 0;    // suballocated: bytes written so far (a rewrite moves it to its own buffer)
    uint32_t usage = 0;             // D3DUSAGE_* (FNV_BUF_LOG)
};
struct Elem { uint32_t stream, offset, type, usage, index; };
struct Shader { uint32_t id, stage; D3dShaderInfo info; bool ok = false; uint32_t highp_logged = 0; std::string sha; };
static double gfx_now_ms()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec * 1e-6;
}

struct Program
{
    GLuint prog = 0;
    bool ok = false;
    bool pending = false;           // FNV_SHADER_ASYNC: being compiled/loaded on the shader thread; its draws are skipped
    uint64_t serial = 0;
    uint32_t used_frame = 0;        // the last frame a draw asked for it (eviction, FNV_PROG_EVICT)
    std::shared_ptr<Shader> vs, ps;
    GLint vc = -1, pc = -1, vci = -1, pci = -1, vcb = -1, pcb = -1, bgra = -1, afunc = -1, aref = -1, fcs = -1, tint = -1, hpx = -1;
    uint32_t tint_val = ~0u;
    float fcs_val[2] = {0, 0}, hpx_val[2] = {0, 0};
    uint32_t vver = ~0u, pver = ~0u, viver = ~0u, piver = ~0u, vbver = ~0u, pbver = ~0u;
    int bgra_val = -1, afunc_val = -1;
    float aref_val = -1;
    // constant upload: what this program's vc/pc arrays hold (uniforms are per-program state), so a change re-sends
    // only the registers that differ; vc_seq/pc_seq: the array elements have consecutive locations (checked at link)
    std::vector<float> vshadow, pshadow;
    bool vc_seq = false, pc_seq = false;
};
struct Stream { uint32_t id = 0, offset = 0, stride = 0, freq = 1; };
struct Target { uint32_t id = 0, face = 0, level = 0; };

}  // namespace

struct Gles
{
    int win_w, win_h;
    std::unordered_map<uint32_t, std::unique_ptr<Tex>> tex;
    std::unordered_map<uint32_t, std::unique_ptr<Buf>> bufs;
    std::unordered_map<uint32_t, std::vector<Elem>> decls;
    std::unordered_map<uint32_t, std::vector<Elem>> fvf_decls;
    std::unordered_map<uint32_t, std::shared_ptr<Shader>> shaders;
    std::map<std::pair<uint32_t, uint64_t>, std::unique_ptr<Program>> programs;
    std::map<std::string, std::shared_ptr<Shader>> by_sha;

    uint32_t rs[256] = {};
    uint32_t ss[20][14] = {};
    uint32_t stage_tex[20] = {};
    uint32_t vs = 0, ps = 0, decl = 0, fvf = 0, indices = 0;
    Stream streams[16];
    Target rt[4];
    uint32_t ds = 0;
    int32_t viewport[4] = {0, 0, 1, 1};
    float zmin = 0, zmax = 1;
    int32_t scissor[4] = {0, 0, 0, 0};
    float vsc[256 * 4] = {}, psc[224 * 4] = {};
    int32_t vsi[16 * 4] = {}, psi[16 * 4] = {}, vsb[16] = {}, psb[16] = {};
    uint32_t vver = 1, pver = 1, viver = 1, piver = 1, vbver = 1, pbver = 1;

    GLuint vao = 0, up_vb = 0, up_ib = 0;
    uint32_t up_vb_off = 0, up_ib_off = 0;
    const uint32_t kUpSize = 4u << 20;
    std::map<std::vector<uint32_t>, GLuint> fbos;
    GLuint read_fbo = 0, draw_fbo = 0;
    GLuint dummy2d = 0, dummycube = 0, dummy3d = 0;
    std::map<std::vector<uint32_t>, GLuint> samplers;
    std::map<std::pair<uint32_t, uint32_t>, GLuint> sub_depth;     // size -> substitute depth renderbuffer
    uint32_t tex_skip = 1;
    int debug_mode = getenv("FNV_GFX_DEBUG") ? atoi(getenv("FNV_GFX_DEBUG")) : 0;
    bool pc_vis = getenv("FNV_PC_VIS") && atoi(getenv("FNV_PC_VIS"));   // precombine overlay (fnv_hooks.cpp)
    uint32_t dbg_tint = 0;
    bool mediump_ps = !getenv("FNV_GFX_MEDIUMP") || atoi(getenv("FNV_GFX_MEDIUMP"));   // default on: +15% at the porch
    bool blend_drop = getenv("FNV_BLEND_DROP") && atoi(getenv("FNV_BLEND_DROP"));    // blend_drop_mode (gfx_d3dbc.h)
    uint64_t drop_draws = 0;                             // draws given a drop rule (cumulative)
    bool no_textures = true;            // FNV_GFX_NOTEX: no texture storage, shaders sample white (default: on
                                        // unless a texture pack is loaded)
    std::vector<Pack> packs;            // FNV_TEXPACK="a;b" (default textures.etc2pack next to the binary)
    uint32_t pack_hits = 0, pack_misses = 0, chain_textures = 0;
    uint64_t chain_bytes = 0;
    uint32_t tex_max = 256;             // FNV_TEX_MAX: largest side of a texture built from a mip chain (0: no limit)
    uint32_t tex_max_low = 128;         // FNV_TEX_MAX_LOW: the same for normal maps / distant terrain (default FNV_TEX_MAX / 2)
    // texture streaming (gfx_stream.h)
    texstream::Budget bud;
    texstream::Loader loader;
    uint32_t tex_need = 0;                      // OP_TEX_NEED: the next draws' largest texture side (0 unknown)
    std::vector<uint32_t> stream_asks;          // textures drawn this frame that want larger levels
    std::deque<texstream::Done> stream_done;    // reads waiting for the per-frame upload cap
    std::unordered_set<uint32_t> stream_grown;  // streamed textures above their tail (eviction candidates)
    uint32_t evict_idle_until = 0;              // no eviction scans before this frame (nothing was old enough)
    bool world_seen = false, world_now = false, world_prev = true;   // OP_WORLD (as gfx_vk.cpp)
    double encode_ms = 0;
    int max_units = 16;

    // GL state cache
    GLuint cur_prog = 0, cur_fbo = ~0u;
    // World resolution below the UI's (OP_RESIZE words 2-3, from the Resolution option; FNV_WORLD_RES=WxH overrides,
    // 0 off): the game runs at the native size (iSize = window: menus, HUD and text native), and every render target
    // the size of the back buffer (colour and depth, image-space targets included) gets GL storage at the world size;
    // the back buffer itself has a world-size stand-in (kWorldBB) that takes its draws until the interface starts
    // (OP_UI_BEGIN, InterfaceManager::DrawInterface_Screen), when it is upscaled into the real back buffer once; later
    // back-buffer draws are native. Viewports, scissors, clear/fill/stretch rectangles and vPos are scaled by the
    // bound target's GL/D3D size ratio.
    static constexpr uint32_t kWorldBB = 0xfffffff0u;
    uint32_t world_w = 0, world_h = 0, bb_dw = 0, bb_dh = 0;
    bool ui_phase = false, ui_depth_clear = false;
    float cur_sx = 1.f, cur_sy = 1.f;      // GL/D3D size of the bound target
    std::set<GLuint> sub_depth_fbos;       // FBOs whose depth is a substitute renderbuffer (cleared at the UI start)
    uint32_t st_ui_begin = 0;
    uint32_t map_id(uint32_t id) const { return id == 1 && world_w && !ui_phase ? kWorldBB : id; }
    uint32_t bb_fbo = 0;   // the back-buffer FBO (color id 1), remembered so present can discard its depth/stencil
    bool gfx_inv = getenv("FNV_GFX_INV") && atoi(getenv("FNV_GFX_INV"));   // depth/stencil discard at frame end: measured no gain, opt-in
    GLuint unit_tex[32] = {}, unit_smp[32] = {};
    GLenum unit_target[32] = {};
    int enabled_attribs = 0;
    // vertex input cache (the one VAO's attribute pointers and element buffer): a draw that sets the same buffer,
    // format, stride, offset and divisor skips the GL calls. FNV_GFX_ATTR_CACHE=0 off. Invalidated when a buffer is
    // deleted (its name can come back for a new buffer).
    struct Attr { GLuint buf = 0; GLint size = 0; GLenum type = 0; GLboolean norm = 0; uint32_t stride = 0, offset = 0, div = 0; bool valid = false; };
    Attr attr[16];
    GLuint cur_ebo = ~0u;
    bool attr_cache = !getenv("FNV_GFX_ATTR_CACHE") || atoi(getenv("FNV_GFX_ATTR_CACHE")) != 0;
    bool const_diff = !getenv("FNV_GFX_CONST_DIFF") || atoi(getenv("FNV_GFX_CONST_DIFF")) != 0;
    // FNV_GFX_EXP (diagnosis only, renders wrong): 1 constants sent once per program, never updated; 2 texture units
    // keep their first binding
    int gfx_exp = getenv("FNV_GFX_EXP") ? atoi(getenv("FNV_GFX_EXP")) : 0;
    uint64_t st_attr_set = 0, st_attr_skip = 0, st_const_regs = 0, st_const_full = 0;
    void forget_buffer(GLuint g)
    {
        for (auto& a : attr) if (a.buf == g) a.valid = false;
        if (cur_ebo == g) cur_ebo = ~0u;
    }

    // ---- static buffer suballocation (FNV_GFX_SUBALLOC=0 off) ------------------------------------------------------
    // Mesa Panfrost gives every GL buffer its own kernel buffer object, and each job submission locks and fences every
    // object its batch uses: with the game's ~2400 small mesh buffers that was ~20% of the renderer thread (wall save).
    // Buffers made without D3DUSAGE_DYNAMIC, up to 256 KB, live in shared 2 MB GL buffers ("arenas", 16-byte aligned
    // ranges). Their writes are unsynchronized maps: a range is either new or was freed by a buffer destroyed in a
    // frame the GPU has finished (one fence per frame). A write over bytes already written (FaceGen rewrites a head's
    // positions in place) first moves the buffer to its own GL buffer (GPU copy).
    struct Arena { GLuint gl = 0; uint32_t top = 0, live = 0; std::map<uint32_t, std::pair<uint32_t, uint32_t>> holes; };
    std::vector<Arena> arenas;                          // holes: offset -> (size, frame it was freed in)
    const uint32_t kArena = 2u << 20, kSubMax = 256u << 10;
    // Default: on for Mesa (Panfrost), off on Arm's Mali blob (both devices). On the blob, writing a new buffer into an
    // arena the GPU is still reading makes the driver copy GPU memory (with or without GL_MAP_INVALIDATE_RANGE_BIT):
    // looting a robe off a corpse at REPCONN (~115 buffers rewritten at once) grew Mali memory 136 -> 334 MB in ~5 s,
    // swapped, and froze the game 6-13 s; with arenas off nothing moved. The arenas' gain on the blob was +3.5% (Saloon).
    // FNV_GFX_SUBALLOC=0/1 forces it.
    const bool suballoc = [] {
        if (const char* e = getenv("FNV_GFX_SUBALLOC")) return atoi(e) != 0;
        const char* v = (const char*)glGetString(GL_VENDOR);
        const char* r = (const char*)glGetString(GL_RENDERER);
        return (v && strstr(v, "Mesa")) || (r && strstr(r, "Panfrost"));
    }();
    std::deque<std::pair<uint32_t, GLsync>> frame_fences;
    uint32_t frames_done = 0;                           // the GPU has finished every frame before this one
    uint32_t st_sub_moved = 0;
    uint32_t st_occ_mark = 0;            // occlusion maps taken at OP_OCC_MARK (before the transparent passes)
    GLuint qobj[64] = {};                // occlusion queries (OP_QUERY_BEGIN/END, D3DPQ_OCCLUSION)
    int32_t qactive = -1;                // query currently open (GL allows one per target); others are suppressed
    // D3D9 occlusion queries return a sample count, and the game uses it as one: the sun-glare test
    // (SunQueryAccum::PollQuery 0x00b63540) reads occlusion = 1 - min(count, 1500) / 1500. GLES 3.2 has only boolean
    // queries (GL_ANY_SAMPLES_PASSED: 0/1, so a sun in plain view read 99.9% occluded and the glare never showed).
    // With fragment atomic counters (GLES 3.1+), draws inside a query use a program variant that runs the depth
    // test early (layout(early_fragment_tests)) and increments a counter per surviving fragment after the shader's
    // own discards: the exact D3D9 count. Counts are scaled from the GL target to the size the game asked for
    // (a world rendered below the interface's resolution). FNV_OCC_COUNT=0 keeps the boolean queries.
    static const uint32_t kOccSlots = 256;   // counter ring: one slot per query issued, read once the GPU is past it
    static const uint32_t kOccScratch = kOccSlots;   // where idle binding points count (never read)
    static const int kOccLanes = 4;      // queries open at once: the game nests them (query 1 spans the whole world
                                         // pass; the sun test begins inside it), and GL/Vulkan queries cannot nest
    bool occ_count = false;
    int occ_lanes = 0;                   // binding points in use (min of kOccLanes and the driver's limits)
    GLuint occ_buf = 0;
    // FNV_OCC_GPU=0 turns it off: zero and read the counters through GPU copies (occ_zero, occ_rb) instead of CPU
    // writes/maps of the busy counter buffer. On by default in every game since 2026-12-23 (see lock_flags)
    const bool occ_gpu = !(getenv("FNV_OCC_GPU") && !atoi(getenv("FNV_OCC_GPU")));
    GLuint occ_zero = 0, occ_rb[kOccSlots] = {};
    uint32_t occ_next = 0;
    struct Lane { int32_t id = -1; uint32_t slot = 0; float scale = 0; };
    Lane lanes[kOccLanes];
    int open_queries() const { int n = 0; for (int i = 0; i < occ_lanes; ++i) n += lanes[i].id >= 0; return n; }
    PFNGLMEMORYBARRIERPROC p_memory_barrier = nullptr;
    struct QPend { uint32_t id; GLuint q; int32_t slot; float scale; GLsync fence; };
    std::vector<QPend> qpending;         // ended queries awaiting a result
    void query_count_init()
    {
        GLint maj = 0, min = 0, n = 0, nbuf = 0, nbind = 0;
        glGetIntegerv(GL_MAJOR_VERSION, &maj);
        glGetIntegerv(GL_MINOR_VERSION, &min);
        if (maj * 10 + min >= 31)
        {
            glGetIntegerv(GL_MAX_FRAGMENT_ATOMIC_COUNTERS, &n);
            glGetIntegerv(GL_MAX_FRAGMENT_ATOMIC_COUNTER_BUFFERS, &nbuf);
            glGetIntegerv(GL_MAX_ATOMIC_COUNTER_BUFFER_BINDINGS, &nbind);
        }
        p_memory_barrier = (PFNGLMEMORYBARRIERPROC)eglGetProcAddress("glMemoryBarrier");
        const char* e = getenv("FNV_OCC_COUNT");
        const bool want = !(e && !atoi(e));
        occ_lanes = std::min<int>(kOccLanes, std::min<int>(n, std::min<int>(nbuf, nbind)));
        if (want && occ_lanes >= 1 && p_memory_barrier)
        {
            std::vector<uint32_t> z(kOccSlots + 1, 0);
            glGenBuffers(1, &occ_buf);
            glBindBuffer(GL_ATOMIC_COUNTER_BUFFER, occ_buf);
            glBufferData(GL_ATOMIC_COUNTER_BUFFER, (kOccSlots + 1) * 4, z.data(), GL_DYNAMIC_READ);
            for (int i = 0; i < occ_lanes; ++i) glBindBufferRange(GL_ATOMIC_COUNTER_BUFFER, i, occ_buf, kOccScratch * 4, 4);
            if (occ_gpu)
            {
                glGenBuffers(1, &occ_zero);
                glBindBuffer(GL_COPY_READ_BUFFER, occ_zero);
                glBufferData(GL_COPY_READ_BUFFER, 4, z.data(), GL_STATIC_DRAW);
                glGenBuffers(kOccSlots, occ_rb);
                for (uint32_t i = 0; i < kOccSlots; ++i)
                {
                    glBindBuffer(GL_COPY_WRITE_BUFFER, occ_rb[i]);
                    glBufferData(GL_COPY_WRITE_BUFFER, 4, z.data(), GL_DYNAMIC_READ);
                }
            }
            occ_count = glGetError() == GL_NO_ERROR;
        }
        glog("[gfx] occlusion queries: %s (GLES %d.%d, fragment atomic counters %d in %d buffers, %d bindings; %d nested)\n",
             occ_count ? "sample counts" : "boolean", maj, min, n, nbuf, nbind, occ_count ? occ_lanes : 1);
    }
    void query_begin(uint32_t id)
    {
        if (id >= 64) return;
        if (occ_count)
        {
            int k = -1;
            for (int i = 0; i < occ_lanes; ++i)
            {
                if (lanes[i].id == (int32_t)id) return;   // already open
                if (k < 0 && lanes[i].id < 0) k = i;
            }
            if (k < 0) { if (occ_log && occ_logged < 200) { ++occ_logged; glog("[gfx] occlusion query %u: begin dropped (%d open)\n", id, occ_lanes); } return; }
            Lane& l = lanes[k];
            l.id = (int32_t)id; l.slot = occ_next++ % kOccSlots; l.scale = 0;
            if (occ_gpu)
            {
                // the slot is zeroed by a GPU copy: glBufferSubData into the counter buffer, which earlier queries'
                // draws still use, made the Mali blob wait for the GPU (8-22 ms a frame in Skyrim, 2 queries)
                glBindBuffer(GL_COPY_READ_BUFFER, occ_zero);
                glBindBuffer(GL_COPY_WRITE_BUFFER, occ_buf);
                glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, l.slot * 4, 4);
            }
            else
            {
                const uint32_t zero = 0;
                glBindBuffer(GL_ATOMIC_COUNTER_BUFFER, occ_buf);
                glBufferSubData(GL_ATOMIC_COUNTER_BUFFER, l.slot * 4, 4, &zero);
            }
            glBindBufferRange(GL_ATOMIC_COUNTER_BUFFER, k, occ_buf, l.slot * 4, 4);
            if (occ_log && occ_begin_logged < 8) { ++occ_begin_logged; glog("[gfx] occlusion query %u: begin (lane %d, frame %u)\n", id, k, frames); }
            return;
        }
        if (qactive >= 0) return;   // boolean queries cannot nest: the outer query keeps counting
        if (!qobj[id]) glGenQueries(1, &qobj[id]);
        glBeginQuery(GL_ANY_SAMPLES_PASSED, qobj[id]);
        qactive = (int32_t)id;
    }
    void query_end(uint32_t id)
    {
        if (occ_count)
        {
            for (int k = 0; k < occ_lanes; ++k)
                if (lanes[k].id == (int32_t)id)
                {
                    Lane& l = lanes[k];
                    p_memory_barrier(GL_ATOMIC_COUNTER_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT);
                    if (occ_gpu)
                    {
                        // the count goes to the slot's own read-back buffer, so reading it (once its fence passed)
                        // does not map the counter buffer the GPU is still using
                        glBindBuffer(GL_COPY_READ_BUFFER, occ_buf);
                        glBindBuffer(GL_COPY_WRITE_BUFFER, occ_rb[l.slot]);
                        glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, l.slot * 4, 0, 4);
                    }
                    qpending.push_back({id, 0, (int32_t)l.slot, l.scale > 0 ? l.scale : 1.f, glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0)});
                    glBindBufferRange(GL_ATOMIC_COUNTER_BUFFER, k, occ_buf, kOccScratch * 4, 4);
                    l.id = -1;
                    return;
                }
            return;   // its begin was dropped
        }
        if ((int32_t)id != qactive) return;
        glEndQuery(GL_ANY_SAMPLES_PASSED);
        qpending.push_back({id, qobj[id], -1, 1.f, nullptr});
        qactive = -1;
    }
    void query_poll()   // publish finished results into the PAL slots (pal_d3d9.h)
    {
        for (size_t i = 0; i < qpending.size();)
        {
            QPend& p = qpending[i];
            uint32_t res = 0;
            if (p.slot >= 0)
            {
                GLint st = GL_UNSIGNALED;
                glGetSynciv(p.fence, GL_SYNC_STATUS, 1, nullptr, &st);
                if (st != GL_SIGNALED) { ++i; continue; }
                glDeleteSync(p.fence);
                uint32_t v = 0;
                if (occ_gpu)
                {
                    glBindBuffer(GL_COPY_READ_BUFFER, occ_rb[p.slot]);
                    if (const void* m = glMapBufferRange(GL_COPY_READ_BUFFER, 0, 4, GL_MAP_READ_BIT))
                    {
                        memcpy(&v, m, 4);
                        glUnmapBuffer(GL_COPY_READ_BUFFER);
                    }
                }
                else
                {
                    glBindBuffer(GL_ATOMIC_COUNTER_BUFFER, occ_buf);
                    if (const void* m = glMapBufferRange(GL_ATOMIC_COUNTER_BUFFER, p.slot * 4, 4, GL_MAP_READ_BIT))
                    {
                        memcpy(&v, m, 4);
                        glUnmapBuffer(GL_ATOMIC_COUNTER_BUFFER);
                    }
                }
                res = (uint32_t)((double)v * p.scale + 0.5);
                if (occ_log && occ_logged < 120) { ++occ_logged; glog("[gfx] occlusion query %u: %u samples x %.2f = %u\n", p.id, v, p.scale, res); }
            }
            else
            {
                GLuint avail = 0;
                glGetQueryObjectuiv(p.q, GL_QUERY_RESULT_AVAILABLE, &avail);
                if (!avail) { ++i; continue; }
                GLuint r = 0;
                glGetQueryObjectuiv(p.q, GL_QUERY_RESULT, &r);
                res = r ? 100000 : 0;   // boolean fallback: any sample passed = fully visible (1 would read 99.9% occluded)
            }
            g_pal_query_result[p.id].store(res, std::memory_order_release);
            g_pal_query_seq[p.id].fetch_add(1, std::memory_order_release);
            qpending.erase(qpending.begin() + i);
        }
    }
    const bool occ_log = getenv("FNV_OCC_LOG") && atoi(getenv("FNV_OCC_LOG"));
    int occ_logged = 0, occ_draw_logged = 0, occ_begin_logged = 0, occ_try_logged = 0;
    bool sub_alloc(uint32_t size, int& arena, uint32_t& base)
    {
        uint32_t sz = (size + 15) & ~15u;
        for (size_t i = 0; i < arenas.size(); ++i)
        {
            Arena& a = arenas[i];
            for (auto h = a.holes.begin(); h != a.holes.end(); ++h)
            {
                if (h->second.first < sz || h->second.second >= frames_done) continue;   // too small, or maybe in use
                uint32_t off = h->first, hs = h->second.first, hf = h->second.second;
                a.holes.erase(h);
                if (hs > sz) a.holes[off + sz] = {hs - sz, hf};
                a.live += sz; arena = (int)i; base = off;
                return true;
            }
        }
        for (size_t i = 0; i < arenas.size(); ++i)
            if (arenas[i].top + sz <= kArena) { Arena& a = arenas[i]; base = a.top; a.top += sz; a.live += sz; arena = (int)i; return true; }
        Arena a;
        glGenBuffers(1, &a.gl);
        glBindBuffer(GL_COPY_WRITE_BUFFER, a.gl);
        glBufferData(GL_COPY_WRITE_BUFFER, kArena, nullptr, GL_STATIC_DRAW);
        a.top = sz; a.live = sz;
        arenas.push_back(std::move(a));
        arena = (int)arenas.size() - 1; base = 0;
        return true;
    }
    void sub_free(Buf& b)
    {
        Arena& a = arenas[b.arena];
        uint32_t off = b.base, sz = (b.size + 15) & ~15u, fr = frames;
        a.live -= sz;
        auto next = a.holes.lower_bound(off);
        if (next != a.holes.end() && next->first == off + sz) { sz += next->second.first; fr = std::max(fr, next->second.second); a.holes.erase(next); }
        auto prev = a.holes.lower_bound(off);
        if (prev != a.holes.begin())
        {
            --prev;
            if (prev->first + prev->second.first == off) { off = prev->first; sz += prev->second.first; fr = std::max(fr, prev->second.second); a.holes.erase(prev); }
        }
        a.holes[off] = {sz, fr};
        b.arena = -1;
    }
    void sub_move_out(Buf& b)                           // to its own GL buffer, contents copied on the GPU
    {
        GLuint g;
        glGenBuffers(1, &g);
        glBindBuffer(GL_COPY_WRITE_BUFFER, g);
        glBufferData(GL_COPY_WRITE_BUFFER, b.size, nullptr, GL_DYNAMIC_DRAW);
        glBindBuffer(GL_COPY_READ_BUFFER, arenas[b.arena].gl);
        glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, b.base, 0, b.size);
        sub_free(b);
        b.gl = g; b.base = 0;
        ++st_sub_moved;
    }
    void frame_fence()                                  // after each frame's last command (present)
    {
        if (arenas.empty()) return;
        frame_fences.push_back({frames, glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0)});
        while (!frame_fences.empty())
        {
            GLenum r = glClientWaitSync(frame_fences.front().second, 0, 0);
            if (r != GL_ALREADY_SIGNALED && r != GL_CONDITION_SATISFIED) break;
            frames_done = frame_fences.front().first + 1;
            glDeleteSync(frame_fences.front().second);
            frame_fences.pop_front();
        }
    }

    // statistics
    uint32_t frames = 0, draws = 0, skipped_ff = 0, skipped_prog = 0, skipped_other = 0;
    std::map<std::string, int> warned;
    std::map<uint32_t, std::pair<int, uint32_t>> dbg_targets;
    std::map<uint32_t, uint64_t> dbg_prims;                          // vertices/indices submitted per target   // FNV_GFX_DEBUG: draws per colour target in one frame

    void warn(const std::string& w)
    {
        int& n = warned[w];
        if (n++ < 3) glog("[gfx] %s\n", w.c_str());
    }

    // ---- setup --------------------------------------------------------------------------------------------------
    void init()
    {
        const char* ext = (const char*)glGetString(GL_EXTENSIONS);
        g_float_rt = ext && (strstr(ext, "GL_EXT_color_buffer_float") || strstr(ext, "GL_EXT_color_buffer_half_float"));
        g_float_linear = ext && strstr(ext, "GL_OES_texture_float_linear");
        glog("[gfx] extensions: %s\n", ext ? ext : "(none)");
        glGetIntegerv(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, &max_units);
        query_count_init();
        if (max_units > 32) max_units = 32;
        if (const char* s = getenv("FNV_TEX_SKIP")) tex_skip = (uint32_t)atoi(s);
        bud.set.load();
        tex_max = bud.set.on ? 512 : 256;          // streaming: size from the screen and the budget, tops capped at 512
        if (const char* s = getenv("FNV_TEX_MAX")) tex_max = (uint32_t)atoi(s);
        tex_max_low = tex_max / 2;
        if (const char* s = getenv("FNV_TEX_MAX_LOW")) tex_max_low = (uint32_t)atoi(s);
        load_packs();
        no_textures = packs.empty();
        if (const char* s = getenv("FNV_GFX_NOTEX")) no_textures = atoi(s) != 0;
        glGenVertexArrays(1, &vao);
        glBindVertexArray(vao);
        g_pal_buf_readback = true;                      // this renderer answers OP_READ_BUFFER (pal_d3d9.h)
        glGenBuffers(1, &up_vb);
        glBindBuffer(GL_ARRAY_BUFFER, up_vb);
        glBufferData(GL_ARRAY_BUFFER, kUpSize, nullptr, GL_STREAM_DRAW);
        glGenBuffers(1, &up_ib);
        glBindBuffer(GL_COPY_WRITE_BUFFER, up_ib);
        glBufferData(GL_COPY_WRITE_BUFFER, kUpSize, nullptr, GL_STREAM_DRAW);
        glGenFramebuffers(1, &read_fbo);
        glGenFramebuffers(1, &draw_fbo);
        // unbound textures sample black as in D3D; without textures everything samples white instead
        uint8_t black[4] = {0, 0, 0, 255};
        if (no_textures) black[0] = black[1] = black[2] = 255;
        glGenTextures(1, &dummy2d);
        glBindTexture(GL_TEXTURE_2D, dummy2d);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, black);
        glGenTextures(1, &dummycube);
        glBindTexture(GL_TEXTURE_CUBE_MAP, dummycube);
        for (int i = 0; i < 6; ++i) glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + i, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, black);
        glGenTextures(1, &dummy3d);
        glBindTexture(GL_TEXTURE_3D, dummy3d);
        glTexImage3D(GL_TEXTURE_3D, 0, GL_RGBA8, 1, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, black);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glFrontFace(GL_CCW);                             // D3D's clockwise front face, after the y flip
        default_states();
        if (getenv("FNV_GLTEST") && atoi(getenv("FNV_GLTEST"))) gl_object_costs();
        glog("[gfx] backend up: %d texture units, float targets %s, top mips dropped: %u, textures %s\n", max_units,
             g_float_rt ? "yes" : "no", tex_skip, no_textures ? "off (FNV_GFX_NOTEX)" : "on");
    }

    // FNV_GLTEST=1 (diagnosis): what one GL object of each kind costs the driver, in glibc heap (mallinfo2) and in GPU
    // pages (Mali: debugfs gpu_memory, every context), 500 made, then deleted; logged at start-up
    static long mali_kb()
    {
        long kb = -1;
        if (FILE* f = fopen("/sys/kernel/debug/mali0/gpu_memory", "r"))
        {
            char name[64]; long pages;
            if (fscanf(f, "%63s %ld", name, &pages) == 2) kb = pages * 4;
            fclose(f);
        }
        return kb;
    }
    void gl_object_costs()
    {
        const int N = 400;
        struct K { const char* name; int tex, sz, lv, buf; GLenum fmt, usage; bool fbo; };   // buf < 0: no initial data
        static const K kinds[] = {
            {"1x1 RGBA8 texture", 1, 1, 1, 0, GL_RGBA8, 0, false},
            {"64x64 ETC2 RGBA, 1 level", 1, 64, 1, 0, texpack::GL_ETC2_RGBA8_EAC, 0, false},
            {"64x64 ETC2 RGBA, 7 levels", 1, 64, 7, 0, texpack::GL_ETC2_RGBA8_EAC, 0, false},
            {"16x16 ETC2 RGBA, 5 levels", 1, 16, 5, 0, texpack::GL_ETC2_RGBA8_EAC, 0, false},
            {"256x256 ETC2 RGBA, 9 levels", 1, 256, 9, 0, texpack::GL_ETC2_RGBA8_EAC, 0, false},
            {"512x512 ETC2 RGBA, 10 levels", 1, 512, 10, 0, texpack::GL_ETC2_RGBA8_EAC, 0, false},
            {"64x64 RGBA8 target + framebuffer, cleared", 1, 64, 1, 0, GL_RGBA8, 0, true},
            {"4 KB buffer, DYNAMIC_DRAW", 0, 0, 0, 4096, 0, GL_DYNAMIC_DRAW, false},
            {"4 KB buffer, STATIC_DRAW", 0, 0, 0, 4096, 0, GL_STATIC_DRAW, false},
            {"64 KB buffer, DYNAMIC_DRAW", 0, 0, 0, 65536, 0, GL_DYNAMIC_DRAW, false},
            {"64 KB buffer, STATIC_DRAW", 0, 0, 0, 65536, 0, GL_STATIC_DRAW, false},
            {"24 KB buffer, STATIC_DRAW", 0, 0, 0, 24576, 0, GL_STATIC_DRAW, false},
            {"16 KB buffer", 0, 0, 0, 16384, 0, GL_STATIC_DRAW, false},
            {"32 KB buffer", 0, 0, 0, 32768, 0, GL_STATIC_DRAW, false},
            {"48 KB buffer", 0, 0, 0, 49152, 0, GL_STATIC_DRAW, false},
            {"60 KB buffer", 0, 0, 0, 61440, 0, GL_STATIC_DRAW, false},
            {"68 KB buffer", 0, 0, 0, 69632, 0, GL_STATIC_DRAW, false},
            {"128 KB buffer", 0, 0, 0, 131072, 0, GL_STATIC_DRAW, false},
            {"256 KB buffer", 0, 0, 0, 262144, 0, GL_STATIC_DRAW, false},
            {"1 MB buffer", 0, 0, 0, 1048576, 0, GL_STATIC_DRAW, false},
            {"64 KB buffer, no data", 0, 0, 0, -65536, 0, GL_STATIC_DRAW, false},
        };
        static std::vector<uint8_t> data(1 << 20);
        auto settle = [] { glFinish(); usleep(300000); glFinish(); };
        const int only = atoi(getenv("FNV_GLTEST"));   // n > 0: only kind n (frees are deferred: one kind per run)
        for (const K& k : kinds)
        {
            if (only > 0 && &k - kinds != only - 1) continue;
            std::vector<GLuint> o(N), fb(N);
            settle();
            const long h0 = (long)mallinfo2().uordblks, g0 = mali_kb();
            for (int i = 0; i < N; ++i)
            {
                if (k.tex)
                {
                    glGenTextures(1, &o[i]);
                    glBindTexture(GL_TEXTURE_2D, o[i]);
                    glTexStorage2D(GL_TEXTURE_2D, k.lv, k.fmt, k.sz, k.sz);
                    for (int l = 0; l < k.lv; ++l)
                    {
                        const int w = std::max(k.sz >> l, 1), bw = (w + 3) / 4;
                        if (k.fmt == GL_RGBA8) glTexSubImage2D(GL_TEXTURE_2D, l, 0, 0, w, w, GL_RGBA, GL_UNSIGNED_BYTE, data.data());
                        else glCompressedTexSubImage2D(GL_TEXTURE_2D, l, 0, 0, w, w, k.fmt, bw * bw * 16, data.data());
                    }
                    if (k.fbo)
                    {
                        glGenFramebuffers(1, &fb[i]);
                        glBindFramebuffer(GL_FRAMEBUFFER, fb[i]);
                        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, o[i], 0);
                        glClear(GL_COLOR_BUFFER_BIT);
                    }
                }
                else
                {
                    glGenBuffers(1, &o[i]);
                    glBindBuffer(GL_COPY_WRITE_BUFFER, o[i]);
                    glBufferData(GL_COPY_WRITE_BUFFER, std::abs(k.buf), k.buf < 0 ? nullptr : data.data(), k.usage);
                }
            }
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            settle();
            const long h1 = (long)mallinfo2().uordblks, g1 = mali_kb();
            for (int i = 0; i < N; ++i)
            {
                if (fb[i]) glDeleteFramebuffers(1, &fb[i]);
                if (k.tex) glDeleteTextures(1, &o[i]); else glDeleteBuffers(1, &o[i]);
            }
            settle();
            const long h2 = (long)mallinfo2().uordblks, g2 = mali_kb();
            glog("[gfx] GL object cost, %s: heap %+.1f KB, GPU %+.1f KB each; left after deleting all %d: heap %+.0f KB, GPU %+ld KB\n",
                 k.name, (h1 - h0) / 1024.0 / N, (double)(g1 - g0) / N, N, (h2 - h0) / 1024.0, g2 - g0);
        }
        glBindTexture(GL_TEXTURE_2D, 0);
        glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
    }

    void default_states()
    {
        rs[RS_ZENABLE] = 1; rs[RS_ZWRITEENABLE] = 1; rs[RS_SRCBLEND] = 2; rs[RS_DESTBLEND] = 1; rs[RS_CULLMODE] = 3;
        rs[RS_ZFUNC] = 4; rs[RS_ALPHAFUNC] = 8; rs[RS_STENCILFAIL] = 1; rs[RS_STENCILZFAIL] = 1; rs[RS_STENCILPASS] = 1;
        rs[RS_STENCILFUNC] = 8; rs[RS_STENCILMASK] = 0xffffffff; rs[RS_STENCILWRITEMASK] = 0xffffffff;
        rs[RS_COLORWRITEENABLE] = 15; rs[RS_BLENDOP] = 1; rs[RS_CCW_STENCILFAIL] = 1; rs[RS_CCW_STENCILZFAIL] = 1;
        rs[RS_CCW_STENCILPASS] = 1; rs[RS_CCW_STENCILFUNC] = 8; rs[RS_BLENDFACTOR] = 0xffffffff; rs[RS_SRCBLENDALPHA] = 2;
        rs[RS_DESTBLENDALPHA] = 1; rs[RS_BLENDOPALPHA] = 1;
        for (auto& s : ss) { s[1] = s[2] = s[3] = 1; s[5] = s[6] = 1; s[7] = 0; s[10] = 1; }
    }

    // ---- textures -----------------------------------------------------------------------------------------------
    void create_texture(const uint32_t* w)
    {
        mattr::Scope mattr_scope(mattr::TEX_NEW);
        auto t = std::make_unique<Tex>();
        t->id = w[0]; t->kind = w[1]; t->fmt = w[2]; t->w = w[3] ? w[3] : 1; t->h = w[4] ? w[4] : 1;
        t->depth = w[5] ? w[5] : 1; t->levels = w[6]; t->usage = w[7];
        t->render = t->kind == 3 || t->kind == 4 || (t->usage & 3);
        t->f = format_of(t->fmt, t->render);
        if (t->kind == 4 || (t->usage & 2)) { t->f = format_of(75, true); }
        destroy(t->id);
        // FNV_GFX_NOTEX: only render targets and depth surfaces get storage (the passes need them)
        if (t->f.none || (no_textures && !t->render)) { tex[t->id] = std::move(t); return; }
        uint32_t maxdim = t->w > t->h ? t->w : t->h;
        if (t->kind == 2 && t->depth > maxdim) maxdim = t->depth;
        uint32_t full = 1;
        while ((maxdim >> full) > 0) ++full;
        uint32_t levels = t->levels && t->levels < full ? t->levels : full;
        if (t->render) levels = t->levels ? (t->levels < full ? t->levels : full) : 1;
        t->skip = (!t->render && t->kind != 2 && tex_skip && levels > tex_skip && maxdim >= 512) ? tex_skip : 0;
        t->gw = t->w >> t->skip ? t->w >> t->skip : 1;
        t->gh = t->h >> t->skip ? t->h >> t->skip : 1;
        if (world_w && t->render && t->id != 1 && (t->kind == 0 || t->kind == 3 || t->kind == 4) && t->w == bb_dw && t->h == bb_dh)
        {
            t->gw = world_w; t->gh = world_h;
            t->glevels = 1;
        }
        t->glevels = levels - t->skip;
        t->target = t->kind == 1 ? GL_TEXTURE_CUBE_MAP : t->kind == 2 ? GL_TEXTURE_3D : GL_TEXTURE_2D;
        if (t->f.conv == C_BLOCK && t->kind != 2) { t->deferred = true; tex[t->id] = std::move(t); return; }
        GLenum ifmt = t->f.conv == C_BLOCK || t->f.conv == C_16TO8 ? GL_RGBA8 : t->f.ifmt;
        alloc(t.get(), ifmt);
        // GL leaves new storage undefined (Mali: whatever was in that memory); D3D drivers hand out cleared render
        // targets in practice, and the game's menu backdrops and blurs read texels it never wrote (garbage at the edges
        // around the Pip-Boy, the smeared right quarter of the pause backdrop)
        if (t->render && t->f.renderable && !t->f.depth && t->target == GL_TEXTURE_2D)
        {
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw_fbo);
            glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t->gl, 0);
            set_enable(GL_SCISSOR_TEST, 0, gs.scissor);
            if (gs.cmask != 15) { glColorMask(1, 1, 1, 1); gs.cmask = 15; }
            if (glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE)
            {
                glClearColor(0, 0, 0, 0);
                glClear(GL_COLOR_BUFFER_BIT);
            }
            glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            cur_fbo = ~0u;
        }
        tex[t->id] = std::move(t);
    }

    // Arm's Mali blob gives every mip level its own page-aligned GPU allocation plus ~4 KB of driver heap (FNV_GLTEST):
    // a 16x16 ETC2 texture's 5 levels hold 0.4 KB of data and cost 22 KB of GPU memory and 23 KB of heap. Levels whose
    // larger side is under FNV_TEX_MIN_MIP (default 4: the 2x2 and 1x1 levels, one ETC2 block each) are left out; the
    // sampler stops at the last level kept (GL_TEXTURE_MAX_LEVEL). 0/1 keeps every level. Render targets keep theirs.
    const uint32_t min_mip = [] { const char* e = getenv("FNV_TEX_MIN_MIP"); return e ? (uint32_t)atoi(e) : 4u; }();
    uint32_t st_mips_dropped = 0;
    void alloc(Tex* t, GLenum ifmt)
    {
        if (!t->render && t->target != GL_TEXTURE_3D && min_mip > 1)
            while (t->glevels > 1 && std::max(t->gw >> (t->glevels - 1), t->gh >> (t->glevels - 1)) < min_mip
                   && std::max(t->gw, t->gh) >= min_mip)
                --t->glevels, ++st_mips_dropped;
        glGenTextures(1, &t->gl);
        active_unit(0);
        glBindTexture(t->target, t->gl);
        unit_tex[0] = 0;                                // the unit-0 binding changed behind the cache
        if (t->target == GL_TEXTURE_3D) glTexStorage3D(GL_TEXTURE_3D, t->glevels, ifmt, t->gw, t->gh, t->depth);
        else glTexStorage2D(t->target, t->glevels, ifmt, t->gw, t->gh);
        GLenum swz[4] = {GL_TEXTURE_SWIZZLE_R, GL_TEXTURE_SWIZZLE_G, GL_TEXTURE_SWIZZLE_B, GL_TEXTURE_SWIZZLE_A};
        for (int i = 0; i < 4; ++i) glTexParameteri(t->target, swz[i], t->f.swz[i]);
        glTexParameteri(t->target, GL_TEXTURE_MAX_LEVEL, (GLint)t->glevels - 1);
        if (t->f.depth) glTexParameteri(t->target, GL_DEPTH_STENCIL_TEXTURE_MODE, GL_DEPTH_COMPONENT);
    }

    // ---- texture packs ------------------------------------------------------------------------------------------
    void load_packs()
    {
        std::string list = getenv("FNV_TEXPACK") ? getenv("FNV_TEXPACK") : "textures.etc2pack";
        for (size_t a = 0; a < list.size();)
        {
            size_t b = list.find(';', a);
            if (b == std::string::npos) b = list.size();
            std::string path = list.substr(a, b - a);
            a = b + 1;
            if (path.empty()) continue;
            Pack pk;
            if (const char* why = pk.load(path))
            {
                if (getenv("FNV_TEXPACK") || pk.fd >= 0 || strcmp(why, "cannot open")) glog("[gfx] texture pack %s: %s\n", path.c_str(), why);
                continue;
            }
            glog("[gfx] texture pack %s: version %u, %zu levels (top mips skipped: %u%s), %zu mip chains (keys <= %u px, "
                 "top <= %u px)\n", path.c_str(), pk.version, pk.idx.size(), pk.skip,
                 pk.skip > tex_skip ? ", more than FNV_TEX_SKIP: the levels it lacks are encoded at run time" : "",
                 pk.chains.size(), pk.keymax, pk.max_size);
            packs.push_back(std::move(pk));
        }
    }

    // a pack entry for this level (glfmt 0: any format); `which` gets the pack
    const texpack::Entry* find(uint64_t hash, uint32_t w, uint32_t h, uint32_t glfmt, const Pack** which)
    {
        for (const Pack& pk : packs)
            if (const texpack::Entry* e = pk.find(hash, w, h, glfmt)) { *which = &pk; return e; }
        return nullptr;
    }

    // Mip chains (texture packs v2): the shrunk archives hold only the small levels of most textures; the first
    // upload of such a texture names its chain, and the GL texture is made from the chain's levels in the pack, up to
    // FNV_TEX_MAX pixels (default 256; 0: as large as the pack has) after the FNV_TEX_SKIP rule. The game's texture
    // object keeps its small size; its later uploads are ignored.
    bool build_from_chain(Tex* t, GLenum target, uint64_t h, uint32_t lw, uint32_t lh, const uint8_t* data, uint32_t dlen)
    {
        const Pack* pk = nullptr;
        const texpack::Chain* c = nullptr;
        for (const Pack& p : packs)
            if ((c = p.find_chain(h, lw, lh))) { pk = &p; break; }
        if (!c) return false;
        uint32_t s = texpack::chain_start(*c, bud.set.on ? 0 : tex_skip, tex_max, tex_max_low);   // (streaming: no FNV_TEX_SKIP)
        uint32_t gw = c->w >> s ? c->w >> s : 1, gh = c->h >> s ? c->h >> s : 1;
        if (gw <= lw && gh <= lh) return false;             // no larger than what the game has: its own levels
        // streamed: start with the tail (the level the game uploaded and below), the rest on demand
        uint32_t tail = texstream::chain_level_of(*pk, *c, lw, lh);
        bool stream = bud.set.on && tail != ~0u && tail > s;
        t->cfmt = c->glfmt;
        (void)target;
        if (stream)
        {
            // a one-texel stand-in now; the tail from the loader (first in its queue), swapped in at a frame's end
            uint8_t px[4];
            texstream::placeholder(t->fmt, data, dlen, lw, lh, px);
            t->gw = t->gh = 1; t->glevels = 1; t->skip = 0;
            alloc(t, GL_RGBA8);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
            t->chained = true;
            ++chain_textures;
            t->st = texstream::State{};
            t->st.pk = pk; t->st.c = c; t->st.uid = bud.next_uid++;
            t->st.res = c->levels; t->st.tail = tail; t->st.want = s;
            t->st.last_used = frames; t->st.bytes = 0;
            t->st.pending = texstream::chain_bytes(*pk, *c, tail);
            t->st.in_flight = true;
            bud.pending += t->st.pending;
            texstream::Request r{t->id, t->st.uid, pk, c, tail, t->st.pending};
            r.first = true;
            loader.push(r);
            ++bud.firsts;
            return true;
        }
        uint64_t bytes = fill_chain(t, *pk, *c, s, nullptr);
        if (!bytes) return false;
        t->chained = true;
        ++chain_textures;
        return true;
    }

    // (re)make t's GL texture from chain levels [top, levels): from `data` (levels packed, as texstream::read_levels
    // gives them) or read here; the old GL texture, if any, is deleted. The GPU bytes, or 0 on a failed read.
    uint64_t fill_chain(Tex* t, const Pack& pk, const texpack::Chain& c, uint32_t top, const uint8_t* data)
    {
        std::vector<uint8_t> own;
        if (!data)
        {
            double r0 = gfx_now_ms();
            if (!texstream::read_levels(pk, c, top, own)) return 0;
            fr_read_ms += gfx_now_ms() - r0; fr_read_bytes += own.size();
            data = own.data();
        }
        GLuint old = t->gl;
        t->gl = 0;
        t->gw = c.w >> top ? c.w >> top : 1; t->gh = c.h >> top ? c.h >> top : 1;
        t->glevels = c.levels - top;
        t->skip = 0;
        alloc(t, c.glfmt);
        t->f.swz[0] = GL_RED;                               // (ETC2 data is RGBA already)
        uint64_t at = 0;
        for (uint32_t i = top; i < c.levels; ++i)
        {
            const texpack::Entry& e = pk.level(c, i);
            if (i - top < t->glevels)                       // (alloc may leave out the smallest levels)
                glCompressedTexSubImage2D(GL_TEXTURE_2D, (GLint)(i - top), 0, 0, e.w, e.h, c.glfmt, e.size, data + at);
            at += e.size;
        }
        chain_bytes += at;
        if (old)
        {
            for (int u = 0; u < 32; ++u) if (unit_tex[u] == old) unit_tex[u] = 0;
            glDeleteTextures(1, &old);
        }
        return at;
    }

    // end of a frame: swap in finished reads (up to the upload cap), make room, turn this frame's asks into reads
    void stream_frame()
    {
        if (!bud.set.on) return;
        // the Texture Size option (Settings) sets the budget; over it (a smaller choice): trim, unused textures first,
        // then oversized ones, frame after frame until it fits
        bud.follow_option(g_pal_tex_pool.load(std::memory_order_relaxed));
        // FNV_TEX_EVICT_ALL: drop textures unused for min_age frames back to their tails every frame, not only
        // under budget pressure, so the resident set stays tight (re-reads are cheap: tails go first in the queue).
        static const bool evict_all = getenv("FNV_TEX_EVICT_ALL") && atoi(getenv("FNV_TEX_EVICT_ALL")) != 0;
        const bool idle_evict = evict_all && (!world_seen || world_prev);   // not after a frame without the world (menus)
        if (frames >= evict_idle_until && (idle_evict || bud.resident > bud.set.budget))
        {
            stream_evict(idle_evict ? bud.resident : bud.resident - bud.set.budget);
            if (bud.resident > bud.set.budget) stream_shrink(bud.resident - bud.set.budget);
        }
        loader.take(stream_done);
        const auto t_up0 = std::chrono::steady_clock::now();
        uint64_t up = 0;
        while (!stream_done.empty() && (up < bud.set.upload_cap || stream_done.front().r.first) &&
               (bud.set.upload_ms <= 0.0 || stream_done.front().r.first ||
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_up0).count() < bud.set.upload_ms))
        {
            texstream::Done d = std::move(stream_done.front());
            stream_done.pop_front();
            auto it = tex.find(d.r.id);
            Tex* t = it != tex.end() && it->second->st.uid == d.r.uid ? it->second.get() : nullptr;
            if (!t) { ++bud.dropped; continue; }            // destroyed meanwhile (its reservation went then)
            bud.pending -= t->st.pending;
            t->st.pending = 0;
            t->st.in_flight = false;
            if (!d.ok || d.r.top == t->st.res || d.r.top > t->st.tail) { ++bud.dropped; continue; }
            const bool shrink = d.r.top > t->st.res;
            const auto t_fill = std::chrono::steady_clock::now();
            uint64_t bytes = fill_chain(t, *t->st.pk, *t->st.c, d.r.top, d.data.data());
            bud.up_ms[d.r.kind < 3 ? d.r.kind : 0] += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_fill).count();
            bud.resident = bud.resident - t->st.bytes + bytes;
            t->st.bytes = bytes;
            t->st.res = d.r.top;
            texstream::Budget::landed(t->st);
            if (t->st.res < t->st.tail) stream_grown.insert(t->id); else stream_grown.erase(t->id);
            ++bud.swaps; bud.swap_bytes += bytes; up += bytes;
            bud.shrinks += shrink;
        }
        if (stream_asks.empty()) return;
        // what the asks need at full size; short of room: send the oldest unused textures back to their tails
        uint64_t need = 0;
        for (uint32_t id : stream_asks)
        {
            auto it = tex.find(id);
            if (it == tex.end() || !it->second->st.pk) continue;
            const texstream::State& st = it->second->st;
            if (!st.in_flight && st.res > st.target()) need += texstream::chain_bytes(*st.pk, *st.c, st.target()) - st.bytes;
        }
        if (need > bud.room() && frames >= evict_idle_until) stream_evict(need - bud.room());
        if (need > bud.room()) stream_shrink(need - bud.room());
        // FNV_TEX_PRIORITY=1: serve the asks largest-on-screen first (st.hold, ~0u = unknown/full sorts first) so a
        // short budget spends its bytes where they are visible instead of in draw order; default keeps draw order.
        static const bool priority = getenv("FNV_TEX_PRIORITY") && atoi(getenv("FNV_TEX_PRIORITY")) != 0;
        std::vector<uint32_t> order = stream_asks;
        if (priority)
        {
            std::stable_sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
                auto ia = tex.find(a), ib = tex.find(b);
                uint32_t ha = ia != tex.end() && ia->second->st.pk ? ia->second->st.hold : 0;
                uint32_t hb = ib != tex.end() && ib->second->st.pk ? ib->second->st.hold : 0;
                return ha > hb;
            });
        }
        for (uint32_t id : order)
        {
            auto it = tex.find(id);
            if (it == tex.end() || !it->second->st.pk) continue;
            texstream::State& st = it->second->st;
            st.asked = false;
            if (st.in_flight || st.res <= st.target()) continue;
            uint32_t top = bud.fit(st, bud.room());
            if (top >= st.res) continue;                    // no room now: asked again when drawn again
            uint64_t total = texstream::chain_bytes(*st.pk, *st.c, top);
            st.pending = total - st.bytes;
            bud.pending += st.pending;
            st.in_flight = true;
            texstream::Request rq{id, st.uid, st.pk, st.c, top, total};
            rq.kind = bud.grow_kind(st, (uint32_t)frames);
            loader.push(rq);
            ++bud.requests;
            bud.partial += top > st.target();
        }
        stream_asks.clear();
    }

    // free at least `need` bytes: textures not drawn for min_age frames back to their tails, least recently drawn first
    // still short after the evictions: textures resident above what they show shrink to it (read like a growth;
    // the memory comes back when the reads land), the largest savings first
    void stream_shrink(uint64_t need)
    {
        std::vector<std::pair<uint64_t, Tex*>> over;
        for (uint32_t id : stream_grown)
        {
            auto it = tex.find(id);
            if (it == tex.end()) continue;
            Tex* t = it->second.get();
            uint32_t to = t->st.target();
            if (t->st.in_flight || to <= t->st.res) continue;
            over.push_back({t->st.bytes - texstream::chain_bytes(*t->st.pk, *t->st.c, to), t});
        }
        std::sort(over.begin(), over.end(), [](const std::pair<uint64_t, Tex*>& a, const std::pair<uint64_t, Tex*>& b) { return a.first > b.first; });
        uint64_t freed = 0;
        int n = 0;
        for (auto& o : over)
        {
            if (freed >= need || n >= 32) break;
            texstream::State& st = o.second->st;
            uint32_t to = st.target();
            st.in_flight = true;
            texstream::Request rq{o.second->id, st.uid, st.pk, st.c, to, texstream::chain_bytes(*st.pk, *st.c, to)};
            rq.kind = bud.note_drop(st, (uint32_t)frames);
            loader.push(rq);
            freed += o.first; ++n;
        }
    }

    // what drops cost: drop reads (evictions/shrinks back to smaller levels) and the regrowth reads of dropped textures,
    // loader (SD card) and upload (this thread) time, cumulative
    void log_churn()
    {
        glog("[gfx] texture reloads: %llu drop reads (loader %.0f ms, %.1f MB; upload %.0f ms); %llu regrowth reads, %llu within %u frames "
             "of the drop (loader %.0f ms, %.1f MB; upload %.0f ms); other reads: loader %.0f ms, %.1f MB; upload %.0f ms\n",
             (unsigned long long)bud.drop_reads, loader.kind_ms(1), loader.kind_mb(1), bud.up_ms[1], (unsigned long long)bud.regrows,
             (unsigned long long)bud.regrow_fast, texstream::Budget::kFast, loader.kind_ms(2), loader.kind_mb(2), bud.up_ms[2],
             loader.kind_ms(0), loader.kind_mb(0), bud.up_ms[0]);
    }

    void stream_evict(uint64_t need)
    {
        std::vector<std::pair<uint32_t, Tex*>> old;
        for (uint32_t id : stream_grown)
        {
            auto it = tex.find(id);
            if (it == tex.end()) continue;
            Tex* t = it->second.get();
            if (!t->st.in_flight && t->st.last_used + bud.set.min_age <= frames) old.push_back({t->st.last_used, t});
        }
        if (old.empty()) { evict_idle_until = frames + 8; return; }
        std::sort(old.begin(), old.end(), [](const std::pair<uint32_t, Tex*>& a, const std::pair<uint32_t, Tex*>& b) { return a.first < b.first; });
        uint64_t freed = 0;
        int n = 0;
        for (auto& o : old)                                 // back to the tail: a read like any shrink (no waiting here)
        {
            if (freed >= need || n >= 64) break;
            texstream::State& st = o.second->st;
            uint64_t tb = texstream::chain_bytes(*st.pk, *st.c, st.tail);
            st.in_flight = true;
            texstream::Request rq{o.second->id, st.uid, st.pk, st.c, st.tail, tb};
            rq.kind = bud.note_drop(st, (uint32_t)frames);
            loader.push(rq);
            freed += st.bytes - tb;
            ++bud.evictions; ++n;
        }
        evict_idle_until = frames + 2;                      // the memory comes back when the reads land
    }

    // DXT/ATI level (or block-aligned part) -> the texture's ETC2 storage: from a pack when it has the level, else
    // decoded and encoded here (etcpak)
    void upload_block(Tex* t, GLenum target, uint32_t level, uint32_t gl_level, uint32_t x, uint32_t y, uint32_t ww,
                      uint32_t hh, uint32_t row, const uint8_t* data, uint32_t dlen)
    {
        uint32_t lw = t->w >> level ? t->w >> level : 1, lh = t->h >> level ? t->h >> level : 1;
        if (x >= lw || y >= lh) return;
        uint32_t cw = ww < lw - x ? ww : lw - x, ch = hh < lh - y ? hh : lh - y;
        bool whole = !x && !y && cw == lw && ch == lh;
        uint32_t need = texpack::level_bytes(t->fmt, cw, ch);
        if (need > dlen) return;
        const texpack::Entry* e = nullptr;
        const Pack* pk = nullptr;
        uint64_t h = whole ? texpack::hash(data, need) : 0;
        if (whole && !t->gl && level == 0 && t->kind == 0 && build_from_chain(t, target, h, lw, lh, data, need)) return;
        if (whole) e = find(h, lw, lh, t->cfmt, &pk);
        std::vector<uint8_t> rgba;
        auto decoded = [&]() -> std::vector<uint8_t>& {
            if (rgba.empty()) { rgba.resize((size_t)cw * ch * 4); texpack::decode(t->fmt, data, dlen, cw, ch, row, rgba.data()); }
            return rgba;
        };
        if (!t->gl)
        {
            uint32_t f = e ? e->glfmt : 0;
            if (!f)
            {
                f = texpack::GL_ETC2_RGBA8_EAC;
                if (t->fmt == F_DXT1)
                {
                    f = texpack::GL_ETC2_RGB8;
                    auto& px = decoded();
                    for (size_t i = 3; i < px.size(); i += 4) if (px[i] < 255) { f = texpack::GL_ETC2_RGBA8_EAC; break; }
                }
            }
            t->cfmt = f;
            alloc(t, f);
            t->f.swz[0] = GL_RED;                       // (ETC2 data is RGBA already)
        }
        if (gl_level >= t->glevels) return;             // a level alloc left out (FNV_TEX_MIN_MIP)
        active_unit(0);                                 // uploads go through unit 0
        bind_unit(0, t->target, t->gl);
        std::vector<uint8_t> enc;
        const void* src;
        uint32_t size;
        if (e && e->glfmt == t->cfmt)
        {
            enc.resize(e->size);
            double r0 = gfx_now_ms();
            if (pread(pk->fd, enc.data(), e->size, (off_t)e->offset) != (ssize_t)e->size) return;
            fr_read_ms += gfx_now_ms() - r0; fr_read_bytes += e->size;
            src = enc.data(); size = e->size;
            ++pack_hits;
        }
        else
        {
#ifdef FNV_ETCPAK
            auto t0 = std::chrono::steady_clock::now();
            auto& px = decoded();
            uint32_t pw = (cw + 3) & ~3u, ph = (ch + 3) & ~3u, blocks = (pw / 4) * (ph / 4);
            std::vector<uint8_t> bgra((size_t)pw * ph * 4);
            for (uint32_t yy = 0; yy < ph; ++yy)
                for (uint32_t xx = 0; xx < pw; ++xx)
                {
                    const uint8_t* sp = &px[((size_t)(yy < ch ? yy : ch - 1) * cw + (xx < cw ? xx : cw - 1)) * 4];
                    uint8_t* d = &bgra[((size_t)yy * pw + xx) * 4];
                    d[0] = sp[2]; d[1] = sp[1]; d[2] = sp[0]; d[3] = sp[3];
                }
            bool rgba8 = t->cfmt == texpack::GL_ETC2_RGBA8_EAC;
            enc.resize((size_t)blocks * (rgba8 ? 16 : 8));
            if (rgba8) CompressEtc2Rgba((const uint32_t*)bgra.data(), (uint64_t*)enc.data(), blocks, pw, true);
            else CompressEtc2Rgb((const uint32_t*)bgra.data(), (uint64_t*)enc.data(), blocks, pw, true);
            src = enc.data(); size = (uint32_t)enc.size();
            encode_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            ++pack_misses;
#else
            ++pack_misses;
            return;
#endif
        }
        glCompressedTexSubImage2D(target, gl_level, x, y, cw, ch, t->cfmt, size, src);
    }

    void upload_texture(const uint32_t* w, uint32_t bytes)
    {
        mattr::Scope mattr_scope(mattr::TEX_UP);
        { auto it0 = tex.find(w[0]); if (it0 != tex.end()) it0->second->uploaded_frame = frames; }
        auto it = tex.find(w[0]);
        if (it == tex.end() || (!it->second->gl && !it->second->deferred) || it->second->chained) return;
        Tex* t = it->second.get();
        uint32_t face = w[1], level = w[2], x = w[3], y = w[4], ww = w[5], hh = w[6], row = w[7], rows = w[8];
        const uint8_t* data = (const uint8_t*)(w + 9);
        uint32_t dlen = bytes > 36 ? bytes - 36 : 0;
        if (level < t->skip) return;
        uint32_t gl_level = level - t->skip;
        if (gl_level >= t->glevels) return;
        if (t->f.conv == C_DROP) { warn("upload of a format without a GLES equivalent dropped"); return; }
        GLenum target = t->kind == 1 ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + face : t->target;
        if (t->deferred) { upload_block(t, target, level, gl_level, x, y, ww, hh, row, data, dlen); return; }
        active_unit(0);                                 // uploads go through unit 0
        bind_unit(0, t->target, t->gl);
        uint32_t lw = t->w >> level ? t->w >> level : 1, lh = t->h >> level ? t->h >> level : 1;
        std::vector<uint8_t> conv;
        const void* src = data;
        GLenum fmt = t->f.fmt, type = t->f.type;
        uint32_t cw = ww, ch = hh;
        if (t->f.conv == C_BLOCK)
        {
            if (t->kind == 2) return;
            cw = ww < lw - x ? ww : lw - x;
            ch = hh < lh - y ? hh : lh - y;
            if (!cw || !ch || x >= lw || y >= lh) return;
            conv.resize((size_t)cw * ch * 4);
            texpack::decode(t->fmt, data, dlen, cw, ch, row, conv.data());
            src = conv.data(); fmt = GL_RGBA; type = GL_UNSIGNED_BYTE;
            glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        }
        else if (t->f.conv == C_BGRA)
        {
            size_t n = (size_t)ww * hh * (t->kind == 2 ? rows / (hh ? hh : 1) : 1);
            conv.resize(n * 4);
            for (size_t r = 0; r < (size_t)rows; ++r)
                for (uint32_t c = 0; c < ww; ++c)
                {
                    const uint8_t* s = data + r * row + c * 4;
                    uint8_t* d = &conv[(r * ww + c) * 4];
                    if ((size_t)(s - data) + 4 > dlen) break;
                    d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = s[3];
                }
            src = conv.data();
            glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        }
        else if (t->f.conv == C_16TO8)
        {
            conv.resize((size_t)ww * rows * 4);
            for (size_t r = 0; r < (size_t)rows; ++r)
                for (uint32_t c = 0; c < ww; ++c)
                {
                    if (r * row + c * 2 + 2 > dlen) break;
                    uint32_t v = data[r * row + c * 2] | (data[r * row + c * 2 + 1] << 8);
                    uint8_t* d = &conv[(r * ww + c) * 4];
                    if (t->fmt == 26) { d[3] = (uint8_t)(((v >> 12) & 15) * 17); d[0] = (uint8_t)(((v >> 8) & 15) * 17); d[1] = (uint8_t)(((v >> 4) & 15) * 17); d[2] = (uint8_t)((v & 15) * 17); }
                    else { d[0] = (uint8_t)(((v >> 10) & 31) * 255 / 31); d[1] = (uint8_t)(((v >> 5) & 31) * 255 / 31); d[2] = (uint8_t)((v & 31) * 255 / 31); d[3] = t->fmt == 25 ? ((v & 0x8000) ? 255 : 0) : 255; }
                }
            src = conv.data(); fmt = GL_RGBA; type = GL_UNSIGNED_BYTE;
            glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        }
        else
        {
            uint32_t bpp = t->f.bpp ? t->f.bpp : 4;
            glPixelStorei(GL_UNPACK_ROW_LENGTH, (GLint)(row / bpp));
            if ((size_t)row * rows > dlen) return;
        }
        if (t->target == GL_TEXTURE_3D)
        {
            uint32_t slices = hh ? rows / hh : 1;
            if (t->f.conv == C_NONE) rows = hh;
            glTexSubImage3D(GL_TEXTURE_3D, gl_level, x, y, 0, cw, ch, slices, fmt, type, src);
        }
        else glTexSubImage2D(target, gl_level, x, y, cw, ch, fmt, type, src);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    }

    void destroy(uint32_t id)
    {
        mattr::Scope mattr_scope(mattr::DESTROY);
        lum_targets.erase(id); lum_ps.erase(id);       // FNV_LUM_EVERY: an id may come back as something else
        auto t = tex.find(id);
        if (t != tex.end())
        {
            if (t->second->st.pk)
            {
                bud.resident -= t->second->st.bytes;
                bud.pending -= t->second->st.pending;
                stream_grown.erase(id);
            }
            if (t->second->gl)
            {
                for (int u = 0; u < 32; ++u) if (unit_tex[u] == t->second->gl) unit_tex[u] = 0;
                glDeleteTextures(1, &t->second->gl);
            }
            for (auto it = fbos.begin(); it != fbos.end();)
            {
                bool uses = false;
                for (size_t k = 0; k < it->first.size(); k += 3) uses |= it->first[k] == id;
                if (uses) { if (cur_fbo == it->second) cur_fbo = ~0u; glDeleteFramebuffers(1, &it->second); it = fbos.erase(it); }
                else ++it;
            }
            tex.erase(t);
        }
        auto b = bufs.find(id);
        if (b != bufs.end())
        {
            if (b->second->arena >= 0) sub_free(*b->second);
            else { forget_buffer(b->second->gl); glDeleteBuffers(1, &b->second->gl); }
            bufs.erase(b);
        }
        auto s = shaders.find(id);
        if (s != shaders.end())
        {
            for (auto it = programs.begin(); it != programs.end();)
                if (it->first.first == id || (it->first.second & 0x7fffffffu) == id)
                {
                    if (it->second->prog) { if (cur_prog == it->second->prog) cur_prog = 0; glDeleteProgram(it->second->prog); }
                    if (it->second->pending) pending_programs.erase(it->second->serial);
                    it = programs.erase(it);
                }
                else ++it;
            shaders.erase(s);
        }
        decls.erase(id);
    }

    // ---- buffers ------------------------------------------------------------------------------------------------
    // FNV_GLES_LOCKFLAGS=0 turns it off: uploads follow the D3D lock flags (see upload_buffer). On by default in every game
    // since 2026-12-23 (H700 GLES: Skyrim outdoors 20.6 vs 16.5 fps with the query fix, New Vegas porch +7.5%)
    const bool lock_flags = !(getenv("FNV_GLES_LOCKFLAGS") && !atoi(getenv("FNV_GLES_LOCKFLAGS")));
    uint64_t st_up_discard = 0, st_up_unsync = 0;
    void create_buffer(const uint32_t* w, uint32_t bytes)
    {
        mattr::Scope mattr_scope(mattr::BUF_NEW);
        destroy(w[0]);
        auto b = std::make_unique<Buf>();
        b->id = w[0]; b->size = w[1]; b->kind = w[2];
        uint32_t usage = bytes >= 16 ? w[3] : 0x200;   // 0x200 D3DUSAGE_DYNAMIC
        b->usage = usage;
        if (suballoc && b->size && b->size <= kSubMax && !(usage & 0x200) && sub_alloc(b->size, b->arena, b->base))
        {
            b->gl = arenas[b->arena].gl;
            bufs[b->id] = std::move(b);
            return;
        }
        glGenBuffers(1, &b->gl);
        glBindBuffer(GL_COPY_WRITE_BUFFER, b->gl);
        glBufferData(GL_COPY_WRITE_BUFFER, b->size ? b->size : 4, nullptr, GL_DYNAMIC_DRAW);
        bufs[b->id] = std::move(b);
    }
    void upload_buffer(const uint32_t* w, uint32_t bytes)
    {
        mattr::Scope mattr_scope(mattr::BUF_UP);
        auto it = bufs.find(w[0] & kUpIdMask);
        if (it == bufs.end()) return;
        uint32_t off = w[1], size = w[2];
        if (off >= it->second->size) return;
        if (size > it->second->size - off) size = it->second->size - off;
        if (size + 12 > bytes) size = bytes > 12 ? bytes - 12 : 0;
        Buf& b = *it->second;
        // FNV_BUF_LOG=<seconds>: every upload of the two frames after that much run time, with its path and time
        static const double buf_log_s = getenv("FNV_BUF_LOG") ? atof(getenv("FNV_BUF_LOG")) : -1.0;
        static const double buf_log_t0 = gfx_now_ms();
        static uint32_t buf_log = 0;
        if (buf_log_s >= 0 && !buf_log && gfx_now_ms() - buf_log_t0 >= buf_log_s * 1000.0) buf_log = frames + 1;
        struct LogOne
        {
            Buf& b; uint32_t off, size; const char* path = "subdata"; double t0;
            bool on;
            LogOne(Buf& b, uint32_t off, uint32_t size, bool on) : b(b), off(off), size(size), t0(on ? gfx_now_ms() : 0), on(on) {}
            ~LogOne() { if (on) glog("[buflog] buf %u size %u kind %u usage %x arena %d off %u len %u %s %.3f ms\n", b.id, b.size,
                                     b.kind, b.usage, b.arena, off, size, path, gfx_now_ms() - t0); }
        } lg(b, off, size, buf_log && frames >= buf_log && frames < buf_log + 2);
        if (b.arena >= 0 && size)
        {
            lg.path = "arena";
            if (off < b.vhi && off + size > b.vlo) { sub_move_out(b); lg.path = "moveout"; }  // rewrite: the GPU may still read the old bytes
            else
            {
                glBindBuffer(GL_COPY_WRITE_BUFFER, b.gl);
                if (void* p = glMapBufferRange(GL_COPY_WRITE_BUFFER, b.base + off, size,
                                               GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT | GL_MAP_INVALIDATE_RANGE_BIT))
                {
                    memcpy(p, w + 3, size);
                    glUnmapBuffer(GL_COPY_WRITE_BUFFER);
                }
                b.vlo = std::min(b.vlo, off); b.vhi = std::max(b.vhi, off + size);
                return;
            }
        }
        glBindBuffer(GL_COPY_WRITE_BUFFER, b.gl);
        if (lock_flags && size && b.arena < 0)
        {
            // the D3D lock flags (Skyrim: dynamic vertex/index rings appended with NOOVERWRITE, restarted with DISCARD):
            // glBufferSubData into a buffer the GPU still reads made the Mali blob wait for it (up to 1.5 ms an upload,
            // 18 ms a frame outdoors). DISCARD: a new store (orphan); NOOVERWRITE: the game vouches that the GPU does
            // not read these bytes, so they are written unsynchronized.
            if (w[0] & kUpDiscard)
            {
                glBufferData(GL_COPY_WRITE_BUFFER, b.size ? b.size : 4, nullptr, GL_DYNAMIC_DRAW);
                lg.path = "discard";
                ++st_up_discard;
            }
            else if (w[0] & kUpNoOverwrite)
            {
                if (void* p = glMapBufferRange(GL_COPY_WRITE_BUFFER, off, size,
                                               GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT | GL_MAP_INVALIDATE_RANGE_BIT))
                {
                    memcpy(p, w + 3, size);
                    glUnmapBuffer(GL_COPY_WRITE_BUFFER);
                    lg.path = "nooverwrite";
                    ++st_up_unsync;
                    return;
                }
            }
        }
        glBufferSubData(GL_COPY_WRITE_BUFFER, off, size, w + 3);
    }

    // ---- shaders ------------------------------------------------------------------------------------------------
    // A shader from the game's D3D bytecode: w1 = stage | flags (water 0x100, trivial 0x200, flat 0x400), sha = the
    // bytecode hash (with the "t"/"f" suffixes of those flags), code / nwords = the bytecode
    std::shared_ptr<Shader> make_shader(uint32_t id, uint32_t w1, const std::string& sha, const uint32_t* code, uint32_t nwords)
    {
        const uint32_t stage = w1 & 0xff;
        const bool water = (w1 & 0x100) != 0;          // a water surface pixel shader (pal_d3d9_shader_package)
        const bool trivial = (w1 & 0x200) != 0;        // FNV_PS_TRIV: draw this pixel shader's family trivially
        const bool flat = (w1 & 0x400) != 0;           // shader quality Low: the s1 normal map becomes the flat normal
        auto s = std::make_shared<Shader>();
        s->id = id; s->stage = stage; s->sha = sha;
        s->ok = d3dbc_translate(code, nwords, s->info);
        // FNV_WATER_OPAQUE (default on): the water surface hides what is under it (with refractions off, the low
        // preset's, the see-through water showed distant LOD and streaks beneath it). =0: the game's transparency.
        static const bool opaque = !getenv("FNV_WATER_OPAQUE") || atoi(getenv("FNV_WATER_OPAQUE"));
        if (s->ok && water && opaque) d3dbc_force_opaque(s->info);
        if (s->ok && water && opaque) d3dbc_water_look(s->info, false);   // Simple water / FNV_WATER_* (gfx_d3dbc.cpp)
        // water PS take the eye distance of interpolated positions; fp16 overflows past ~256 units and draws a hard
        // disc around the player (the wants_highp() pattern misses this shader's form). Keep them highp.

        if (s->ok && flat)
            for (size_t k; (k = s->info.glsl.find("texture(s1, (t0).xy)")) != std::string::npos;)
                s->info.glsl.replace(k, 20, "vec4(0.5, 0.5, 1.0, 1.0)");
        if (s->ok && trivial)
            s->info.glsl = "#version 300 es\nprecision mediump float;\nlayout(location = 0) out vec4 frag_0;\nvoid main() { frag_0 = vec4(0.5); }\n";
        if (!s->ok) glog("[gfx] shader %s (%s) not translated: %s\n", sha.c_str(), stage ? "ps" : "vs", s->info.error.c_str());
        return s;
    }
    static std::string shader_key(uint32_t w1, const uint32_t* h)
    {
        char sha[48];
        snprintf(sha, sizeof sha, "%08x%08x%08x%08x%08x", h[0], h[1], h[2], h[3], h[4]);
        std::string k = sha;
        if (w1 & 0x200) k += "t";
        if (w1 & 0x400) k += "f";
        return k;
    }
    void create_shader(const uint32_t* w, uint32_t bytes)
    {
        uint32_t id = w[0], n = w[7];
        const std::string sha = shader_key(w[1], w + 2);
        destroy(id);
        auto found = by_sha.find(sha);
        if (found != by_sha.end()) { shaders[id] = found->second; return; }
        if (n + 32 > bytes) n = bytes > 32 ? bytes - 32 : 0;
        auto s = make_shader(id, w[1], sha, w + 8, n / 4);
        shader_dump(w, n);
        by_sha[sha] = s;
        {   // FNV_SHADER_COUNT_LOG=1: how many distinct shaders the game has created, every 100 (warm-up coverage)
            static const bool cl = getenv("FNV_SHADER_COUNT_LOG") && atoi(getenv("FNV_SHADER_COUNT_LOG"));
            if (cl && by_sha.size() % 100 == 0) glog("[gfx] shaders created: %zu (frame %u)\n", by_sha.size(), frames);
        }
        shaders[id] = s;
    }

    // ---- shader pack (FNV_SHADER_DUMP / FNV_SHADER_PACK) -----------------------------------------------------------
    // Skyrim creates its shaders as areas first need them, so a program list alone cannot be warmed ahead: the
    // bytecode is not known yet. FNV_SHADER_DUMP=<file> appends every shader the game creates to a pack (a teleport
    // tour on the PC; records already in the file are skipped). The pack holds the game's own shader bytecode: it is
    // built from the user's game files for their device, like the texture pack, never shipped in the repository.
    // FNV_SHADER_PACK=<file> (default shaders.pack in the game folder, if there is one) lets the program warm-up build
    // listed programs from the pack's bytecode before the game creates those shaders.
    // File: "FNVSHPK1", then records {u32 w1, u32 sha[5], u32 nbytes, bytecode}.
    std::unordered_set<std::string> dump_seen;
    FILE* dump_f = nullptr;
    bool dump_init = false;
    void shader_dump(const uint32_t* w, uint32_t n)
    {
        static const char* path = getenv("FNV_SHADER_DUMP");
        if (!path || !*path) return;
        if (!dump_init)
        {
            dump_init = true;
            if (FILE* f = fopen(path, "rb"))
            {
                char magic[8];
                if (fread(magic, 1, 8, f) == 8 && !memcmp(magic, "FNVSHPK1", 8))
                {
                    uint32_t hdr[7];
                    while (fread(hdr, 4, 7, f) == 7)
                    {
                        dump_seen.insert(shader_key(hdr[0], hdr + 1));
                        if (fseek(f, (long)hdr[6], SEEK_CUR)) break;
                    }
                }
                fclose(f);
            }
            dump_f = fopen(path, "ab");
            if (dump_f && ftell(dump_f) == 0) fwrite("FNVSHPK1", 1, 8, dump_f);
            glog("[gfx] shader dump: %s, %zu already there\n", path, dump_seen.size());
        }
        if (!dump_f || !dump_seen.insert(shader_key(w[1], w + 2)).second) return;
        uint32_t hdr[7] = {w[1], w[2], w[3], w[4], w[5], w[6], n & ~3u};
        fwrite(hdr, 4, 7, dump_f);
        fwrite(w + 8, 1, n & ~3u, dump_f);
        fflush(dump_f);
    }
    struct PackRec { long off; uint32_t w1, nbytes; };
    std::unordered_map<std::string, PackRec> pack_index;
    std::string pack_path;
    std::unordered_map<std::string, std::shared_ptr<Shader>> pack_made;   // made from the pack for the warm-up only
    uint64_t pack_used = 0, src_used = 0;
    void load_pack()
    {
        const char* e = getenv("FNV_SHADER_PACK");
        if (e) pack_path = e;
        else { struct stat st; if (stat("shaders.pack", &st) == 0) pack_path = "shaders.pack"; }
        if (pack_path.empty()) return;
        FILE* f = fopen(pack_path.c_str(), "rb");
        if (!f) return;
        char magic[8];
        if (fread(magic, 1, 8, f) == 8 && !memcmp(magic, "FNVSHPK1", 8))
        {
            uint32_t hdr[7];
            while (fread(hdr, 4, 7, f) == 7)
            {
                pack_index[shader_key(hdr[0], hdr + 1)] = PackRec{ftell(f), hdr[0], hdr[6]};
                if (fseek(f, (long)hdr[6], SEEK_CUR)) break;
            }
        }
        fclose(f);
        glog("[gfx] shader pack %s: %zu shaders\n", pack_path.c_str(), pack_index.size());
    }
    // the game's shader, else one made from the pack (kept until the warm-up ends), else null
    Shader* warm_shader(const std::string& sha)
    {
        auto g = by_sha.find(sha);
        if (g != by_sha.end()) return g->second.get();
        auto m = pack_made.find(sha);
        if (m != pack_made.end()) return m->second.get();
        auto r = pack_index.find(sha);
        if (r == pack_index.end())
        {   // the game's shader files (gfx_shsrc.h: Skyrim's Shaders.bsa and executable), once their scan is done
            uint32_t stage = 0;
            const std::vector<uint32_t>* c = shsrc_find(sha, &stage);
            if (!c && (c = pal_lightcap_twin(sha))) stage = 1;   // a capped-light twin (Interior Lighting Fast)
            if (!c) return nullptr;
            ++src_used;
            auto s = make_shader(0, stage, sha, c->data(), (uint32_t)c->size());
            pack_made[sha] = s;
            return s.get();
        }
        std::vector<uint32_t> code(r->second.nbytes / 4);
        FILE* f = fopen(pack_path.c_str(), "rb");
        if (!f) return nullptr;
        const bool got = !fseek(f, r->second.off, SEEK_SET) && fread(code.data(), 4, code.size(), f) == code.size();
        fclose(f);
        if (!got) return nullptr;
        ++pack_used;
        auto s = make_shader(0, r->second.w1, sha, code.data(), (uint32_t)code.size());
        pack_made[sha] = s;
        return s.get();
    }

    // ---- occlusion culling depth map (pal_occlusion.h) -------------------------------------------------------------
    // The main view's depth, once complete, reduced on the GPU to the farthest depth of each 4x4 block (24 bits in
    // RGB8), read back through a PBO ring and handed to the game thread when the GPU is done (never waited for).
    std::unordered_map<uint32_t, uint32_t> ds_draws;   // draws into each depth surface since its last clear
    GLuint occ_prog = 0, occ_fbo = 0, occ_tex = 0, occ_vao = 0, occ_smp = 0, occ_pbo[3] = {};
    GLsync occ_fence[3] = {};
    uint32_t occ_pframe[3] = {}, occ_pw[3] = {}, occ_ph[3] = {}, occ_psize[3] = {};
    uint32_t occ_w = 0, occ_h = 0, occ_put = 0, occ_done = ~0u, occ_published = 0;
    std::vector<float> occ_tmp;
    std::vector<uint32_t> occ_raw;
    void occ_on_clear(const uint32_t* w)
    {
        if ((w[0] & 2) && !(w[0] & 1)) occ_capture();      // depth-only: the first-person pass starts over the scene
        if (w[0] & 2) ds_draws.erase(ds);
    }
    bool occ_init()
    {
        static const char* vsrc = "#version 300 es\nvoid main() { gl_Position = vec4(float(gl_VertexID == 1) * 4.0 - 1.0, "
                                  "float(gl_VertexID == 2) * 4.0 - 1.0, 0.0, 1.0); }\n";
        static const char* fsrc =
            "#version 300 es\nprecision highp float; precision highp int;\nuniform highp sampler2D d;\nout vec4 o;\n"
            "void main() {\n  ivec2 b = ivec2(gl_FragCoord.xy) * 4, e = textureSize(d, 0) - 1; float m = 0.0;\n"
            "  for (int y = 0; y < 4; ++y) for (int x = 0; x < 4; ++x) m = max(m, texelFetch(d, min(b + ivec2(x, y), e), 0).r);\n"
            "  uint v = uint(clamp(m, 0.0, 1.0) * 16777215.0 + 0.5);\n"
            "  o = vec4(float(v & 255u), float((v >> 8) & 255u), float(v >> 16), 255.0) / 255.0;\n}\n";
        GLuint vs = compile(GL_VERTEX_SHADER, vsrc), fs = compile(GL_FRAGMENT_SHADER, fsrc);
        if (!vs || !fs) return false;
        occ_prog = glCreateProgram();
        glAttachShader(occ_prog, vs); glAttachShader(occ_prog, fs);
        glLinkProgram(occ_prog);
        glDeleteShader(vs); glDeleteShader(fs);
        GLint ok = 0;
        glGetProgramiv(occ_prog, GL_LINK_STATUS, &ok);
        if (!ok) { glog("[gfx] occlusion: depth reduction program failed to link\n"); glDeleteProgram(occ_prog); occ_prog = 0; return false; }
        glUseProgram(occ_prog);
        glUniform1i(glGetUniformLocation(occ_prog, "d"), 0);
        cur_prog = occ_prog;
        glGenFramebuffers(1, &occ_fbo);
        glGenTextures(1, &occ_tex);
        glGenVertexArrays(1, &occ_vao);
        glGenBuffers(3, occ_pbo);
        // a depth texture sampled without comparison is incomplete (reads 0) unless both filters are NEAREST
        glGenSamplers(1, &occ_smp);
        glSamplerParameteri(occ_smp, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glSamplerParameteri(occ_smp, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glSamplerParameteri(occ_smp, GL_TEXTURE_COMPARE_MODE, GL_NONE);
        return true;
    }
    void occ_capture(bool main_known = false)
    {
        if (occ_done == frames || !ds) return;
        auto n = ds_draws.find(ds);
        if (n == ds_draws.end() || (!main_known && n->second < 100)) return;   // not the main view
        auto d = tex.find(ds);
        if (d == tex.end() || !d->second->gl || !d->second->f.depth) return;
        const Tex& dt = *d->second;
        uint32_t W = (dt.gw + 3) / 4, H = (dt.gh + 3) / 4;
        if (dt.gw < 160 || W > PalHiZ::kMaxW || H > PalHiZ::kMaxH) return;
        occ_done = frames;
        if (occ_log && frames % 300 == 0)
        {
            std::string o;
            for (auto& kv : ds_draws) o += " " + std::to_string(kv.first) + ":" + std::to_string(kv.second);
            glog("[gfx] occlusion map frame %u: depth %u (%ux%u, %u draws); depth surfaces (id:draws)%s\n", frames, ds, dt.gw, dt.gh, n->second, o.c_str());
        }
        if (!occ_prog && !occ_init()) { g_pal_occlusion = false; return; }
        occ_collect();
        if (occ_w != W || occ_h != H)
        {
            active_unit(0);
            glBindTexture(GL_TEXTURE_2D, occ_tex);
            unit_target[0] = GL_TEXTURE_2D; unit_tex[0] = occ_tex;
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glBindFramebuffer(GL_FRAMEBUFFER, occ_fbo);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, occ_tex, 0);
            occ_w = W; occ_h = H;
        }
        glBindFramebuffer(GL_FRAMEBUFFER, occ_fbo);
        cur_fbo = ~0u;
        glViewport(0, 0, W, H);
        gs.vp[0] = -1;
        set_enable(GL_DEPTH_TEST, 0, gs.depth_test);
        set_enable(GL_BLEND, 0, gs.blend);
        set_enable(GL_SCISSOR_TEST, 0, gs.scissor);
        set_enable(GL_CULL_FACE, 0, gs.cull);
        set_enable(GL_STENCIL_TEST, 0, gs.stencil);
        if (gs.cmask != 15) { glColorMask(1, 1, 1, 1); gs.cmask = 15; }
        glUseProgram(occ_prog);
        cur_prog = occ_prog;
        active_unit(0);
        glBindTexture(GL_TEXTURE_2D, dt.gl);
        glBindSampler(0, occ_smp);
        unit_target[0] = GL_TEXTURE_2D; unit_tex[0] = dt.gl; unit_smp[0] = occ_smp;   // the binding cache, kept exact
        glBindVertexArray(occ_vao);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glBindVertexArray(vao);
        uint32_t i = occ_put;
        occ_put = (occ_put + 1) % 3;
        if (occ_fence[i]) { glDeleteSync(occ_fence[i]); occ_fence[i] = 0; }   // never collected: dropped
        glBindBuffer(GL_PIXEL_PACK_BUFFER, occ_pbo[i]);
        if (occ_psize[i] != W * H * 4) { glBufferData(GL_PIXEL_PACK_BUFFER, W * H * 4, nullptr, GL_STREAM_READ); occ_psize[i] = W * H * 4; }
        glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        occ_fence[i] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        occ_pframe[i] = frames; occ_pw[i] = W; occ_ph[i] = H;
    }
    // OP_DEPTH_COPY (pal_d3d9.h): dst.r = src depth (Skyrim's R32F depth pass, replaced by this copy)
    GLuint dc_prog = 0, dc_fbo = 0, dc_smp = 0, dc_vao = 0;
    GLint dc_scale = -1;
    bool dc_failed = false;
    uint32_t dc_count = 0;
    void depth_copy(const uint32_t* w)
    {
        auto dt = tex.find(w[0]), st = tex.find(w[1]);
        if (dt == tex.end() || st == tex.end() || !dt->second->gl || !st->second->gl || !st->second->f.depth || dc_failed) return;
        // Skyrim: the copy's source is the main view's depth with every opaque draw in it and no effect yet (the
        // transparent effects, some of them depth-writing like a hearth's smoke and glow, follow): the occlusion map is
        // taken here, so those effects do not hide what is behind them (user, clone, 2026-12-24). FNV_OCC_MARK=0: at present.
        static const bool mark = !getenv("FNV_OCC_MARK") || atoi(getenv("FNV_OCC_MARK"));
        if (mark && g_pal_occlusion && occ_done != frames)
        {
            const uint32_t ds0 = ds, before = occ_done;
            ds = w[1];
            occ_capture(true);
            ds = ds0;
            if (occ_done != before) ++st_occ_mark;
        }
        if (!dc_prog)
        {
            static const char* vsrc = "#version 300 es\nvoid main() { gl_Position = vec4(float(gl_VertexID == 1) * 4.0 - 1.0, "
                                      "float(gl_VertexID == 2) * 4.0 - 1.0, 0.0, 1.0); }\n";
            static const char* fsrc =
                "#version 300 es\nprecision highp float; precision highp int;\nuniform highp sampler2D d;\nuniform highp vec2 sc;\nout vec4 o;\n"
                "void main() { o = vec4(texelFetch(d, ivec2(gl_FragCoord.xy * sc), 0).r, 0.0, 0.0, 1.0); }\n";
            GLuint vs = compile(GL_VERTEX_SHADER, vsrc), fs = compile(GL_FRAGMENT_SHADER, fsrc);
            if (!vs || !fs) { dc_failed = true; return; }
            dc_prog = glCreateProgram();
            glAttachShader(dc_prog, vs); glAttachShader(dc_prog, fs);
            glLinkProgram(dc_prog);
            glDeleteShader(vs); glDeleteShader(fs);
            GLint ok = 0;
            glGetProgramiv(dc_prog, GL_LINK_STATUS, &ok);
            if (!ok) { glog("[gfx] depth copy: program failed to link\n"); dc_failed = true; return; }
            glUseProgram(dc_prog);
            glUniform1i(glGetUniformLocation(dc_prog, "d"), 0);
            dc_scale = glGetUniformLocation(dc_prog, "sc");
            cur_prog = dc_prog;
            glGenFramebuffers(1, &dc_fbo);
            glGenVertexArrays(1, &dc_vao);
            glGenSamplers(1, &dc_smp);
            glSamplerParameteri(dc_smp, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glSamplerParameteri(dc_smp, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glSamplerParameteri(dc_smp, GL_TEXTURE_COMPARE_MODE, GL_NONE);
            glog("[gfx] depth copy: Skyrim's R32F depth pass replaced by a copy of the main depth\n");
        }
        const Tex& D = *dt->second;
        const Tex& S = *st->second;
        glBindFramebuffer(GL_FRAMEBUFFER, dc_fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, D.gl, 0);
        cur_fbo = ~0u;
        glViewport(0, 0, D.gw, D.gh);
        gs.vp[0] = -1;
        set_enable(GL_DEPTH_TEST, 0, gs.depth_test);
        set_enable(GL_BLEND, 0, gs.blend);
        set_enable(GL_SCISSOR_TEST, 0, gs.scissor);
        set_enable(GL_CULL_FACE, 0, gs.cull);
        set_enable(GL_STENCIL_TEST, 0, gs.stencil);
        if (gs.cmask != 15) { glColorMask(1, 1, 1, 1); gs.cmask = 15; }
        glUseProgram(dc_prog);
        cur_prog = dc_prog;
        glUniform2f(dc_scale, (float)S.gw / D.gw, (float)S.gh / D.gh);
        active_unit(0);
        glBindTexture(GL_TEXTURE_2D, S.gl);
        glBindSampler(0, dc_smp);
        unit_target[0] = GL_TEXTURE_2D; unit_tex[0] = S.gl; unit_smp[0] = dc_smp;
        glBindVertexArray(dc_vao);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glBindVertexArray(vao);
        static const bool dclog = getenv("FNV_DC_LOG") != nullptr;
        if (dclog && dc_count % 600 == 0)
        {
            float px[4 * 3] = {};
            glReadPixels(D.gw / 2, 1, 1, 1, GL_RGBA, GL_FLOAT, px);
            glReadPixels(D.gw / 2, D.gh / 2, 1, 1, GL_RGBA, GL_FLOAT, px + 4);
            glReadPixels(D.gw / 2, D.gh - 2, 1, 1, GL_RGBA, GL_FLOAT, px + 8);
            glog("[gfx] depth copy %u: %u -> %u (%ux%u <- %ux%u): rows 1 / mid / top %.5f %.5f %.5f, error %#x\n", dc_count, w[1], w[0], D.gw, D.gh, S.gw, S.gh,
                 px[0], px[4], px[8], glGetError());
        }
        ++dc_count;
    }
    void occ_collect()
    {
        int best = -1;
        for (int i = 0; i < 3; ++i)
        {
            if (!occ_fence[i]) continue;
            GLenum r = glClientWaitSync(occ_fence[i], 0, 0);
            if (r != GL_ALREADY_SIGNALED && r != GL_CONDITION_SATISFIED) continue;
            if (best < 0 || occ_pframe[i] > occ_pframe[best]) best = i;
        }
        if (best < 0) return;
        for (int i = 0; i < 3; ++i)                         // older ones are of no use now
            if (occ_fence[i] && occ_pframe[i] <= occ_pframe[best] && i != best) { glDeleteSync(occ_fence[i]); occ_fence[i] = 0; }
        uint32_t W = occ_pw[best], H = occ_ph[best];
        glBindBuffer(GL_PIXEL_PACK_BUFFER, occ_pbo[best]);
        const uint8_t* px = (const uint8_t*)glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, W * H * 4, GL_MAP_READ_BIT);
        if (px)
        {
            // the mapping is uncached on the Mali: one bulk copy out, then decode (byte loads straight from the
            // mapping were ~10% of the renderer thread in the saloon)
            occ_raw.resize(W * H);
            memcpy(occ_raw.data(), px, W * H * 4);
            glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
            occ_tmp.resize(W * H);
            for (uint32_t k = 0; k < W * H; ++k) occ_tmp[k] = (occ_raw[k] & 0xffffffu) * (1.0f / 16777215.0f);
            uint32_t q = g_pal_hiz.seq.load(std::memory_order_relaxed);
            g_pal_hiz.seq.store(q + 1, std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_release);
            g_pal_hiz.frame = occ_pframe[best]; g_pal_hiz.w = W; g_pal_hiz.h = H;
            memcpy(g_pal_hiz.z, occ_tmp.data(), W * H * sizeof(float));
            g_pal_hiz.seq.store(q + 2, std::memory_order_release);
            static const uint32_t dump_at = getenv("FNV_OCC_DUMP") ? (uint32_t)atoi(getenv("FNV_OCC_DUMP")) : 0;
            if (dump_at && occ_pframe[best] >= dump_at && occ_pframe[best] < dump_at + 4)
            {                                                   // FNV_OCC_DUMP=<frame>: the map as /tmp/occ_<frame>.pgm (near dark)
                char fn[64];
                snprintf(fn, sizeof fn, "/tmp/occ_%u.pgm", occ_pframe[best]);
                if (FILE* f = fopen(fn, "wb"))
                {
                    fprintf(f, "P5 %u %u 255\n", W, H);
                    for (uint32_t k = 0; k < W * H; ++k)
                    {
                        float d = 5.f / (1.f - occ_tmp[k] + 1e-7f);     // ~view depth for near 5
                        int v = (int)(log2f(d < 1 ? 1 : d) * 14.f);
                        fputc(occ_tmp[k] >= 0.99999f ? 255 : v > 254 ? 254 : v, f);
                    }
                    fclose(f);
                }
            }
            if (!occ_published++) glog("[gfx] occlusion: first depth map %ux%u (frame %u, published at %u)\n", W, H, occ_pframe[best], frames);
        }
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        glDeleteSync(occ_fence[best]); occ_fence[best] = 0;
    }

    GLuint compile(GLenum type, const std::string& src)
    {
        GLuint s = glCreateShader(type);
        const char* p = src.c_str();
        glShaderSource(s, 1, &p, nullptr);
        glCompileShader(s);
        GLint ok = 0;
        glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
        if (!ok)
        {
            char logb[2048] = {};
            glGetShaderInfoLog(s, sizeof logb, nullptr, logb);
            glog("[gfx] %s shader compile failed: %s\n", type == GL_VERTEX_SHADER ? "vertex" : "fragment", logb);
            glDeleteShader(s);
            return 0;
        }
        return s;
    }

    // ---- program binary cache (FNV_SHADER_CACHE, default ./shadercache; "none" off) ----------------------------------
    // The Mali compiler takes ~1 s per program on these cores, synchronously on the first draw that needs it: opening
    // the Pip-Boy (16 new programs) stalled 17 s, and new programs while walking are traversal stutter. Linked
    // programs are saved with glGetProgramBinary under a hash of both sources and the driver's version, and loaded
    // with glProgramBinary next time (milliseconds).
    std::string cache_dir;
    bool cache_init = false, cache_on = false;
    uint32_t cache_hits = 0, cache_misses = 0;
    double compile_ms = 0, load_ms = 0;
    static uint64_t fnv1a(const std::string& a, uint64_t h = 1469598103934665603ull)
    {
        for (unsigned char c : a) { h ^= c; h *= 1099511628211ull; }
        return h;
    }
    std::string gl_version;
    void cache_setup()                   // renderer thread (before the shader thread starts)
    {
        if (cache_init) return;
        cache_init = true;
        const char* d = getenv("FNV_SHADER_CACHE");
        cache_dir = d ? d : "shadercache";
        cache_on = cache_dir != "none";
        if (cache_on) mkdir(cache_dir.c_str(), 0755);
        gl_version = std::string((const char*)glGetString(GL_RENDERER)) + (const char*)glGetString(GL_VERSION);
    }
    struct Job { uint64_t serial; std::string vsrc, fsrc; GLuint prog; };   // async shader thread work (serial 0: warm-up)
    std::string cache_path(const std::string& vsrc, const std::string& fsrc)
    {
        cache_setup();
        uint64_t h = fnv1a(fsrc, fnv1a(vsrc + '\1', fnv1a(gl_version + '\1')));
        char name[64];
        snprintf(name, sizeof name, "/%016llx.bin", (unsigned long long)h);
        return cache_dir + name;
    }
    // ---- program list and warm-up (FNV_SHADER_PREWARM, default on; like the Vulkan pipeline list) ----------------------
    // Every program a session links is appended to <cache>/programs.txt as "G1 <vs sha> <ps sha> <flags>" (the game's
    // D3D bytecode hashes; flags: alpha test 1, occlusion count 2, blend drop << 2). At start-up the listed programs
    // whose binaries are not cached (a new install, a driver change, a change to the shader translation) are linked on
    // the async shader context, behind the draws' own programs, and deleted again: the binary cache keeps them, so a
    // first use loads in milliseconds instead of compiling while its draws are skipped.
    struct WarmRec { std::string vs, ps; uint32_t flags = 0; uint64_t retry = 0; };
    std::vector<WarmRec> gwarm;
    size_t gwarm_cur = 0;
    std::unordered_set<std::string> grec_seen;
    bool glist_loaded = false;
    std::deque<Job> warm_jobs;                 // under job_mx; taken only when `jobs` is empty
    int warm_active = 0;                       // under job_mx: queued or linking
    uint64_t gwarm_queued = 0, gwarm_cached = 0, gwarm_dropped = 0, gwarm_total = 0, gwarm_frames = 0;
    bool gwarm_logged = false;
    const bool gprewarm = !getenv("FNV_SHADER_PREWARM") || atoi(getenv("FNV_SHADER_PREWARM"));
    // FNV_GL_PROGLIST names more list files (comma-separated) to warm from; default: glprograms.txt in the game folder
    // if there is one (a list shipped with the install, e.g. from a teleport tour of every cell; the records are the
    // game's shader hashes, so one list serves every device and driver). Shipped records are not copied to the local list.
    void load_program_list()
    {
        glist_loaded = true;
        cache_setup();
        if (!cache_on) return;
        auto read = [this](const std::string& path) {
            FILE* f = fopen(path.c_str(), "r");
            if (!f) return -1;
            char buf[256]; int n = 0;
            while (fgets(buf, sizeof buf, f))
            {
                char v[64], p_[64];
                unsigned fl = 0;
                if (sscanf(buf, "G1 %63s %63s %u", v, p_, &fl) != 3) continue;
                std::string line(buf);
                while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
                if (!grec_seen.insert(line).second) continue;
                ++n;
                if (gprewarm) gwarm.push_back(WarmRec{v, p_, fl});
            }
            fclose(f);
            return n;
        };
        load_pack();
        int local = read(cache_dir + "/programs.txt"), extra = 0;
        const char* e = getenv("FNV_GL_PROGLIST");
        if (!e) { struct stat st; if (stat("glprograms.txt", &st) == 0) e = "glprograms.txt"; }
        if (e && *e)
        {
            std::string a = e; size_t i = 0;
            while (i < a.size())
            {
                size_t c = a.find(',', i);
                int n = read(a.substr(i, c == std::string::npos ? std::string::npos : c - i));
                if (n > 0) extra += n;
                i = c == std::string::npos ? a.size() : c + 1;
            }
        }
        // Skyrim's lighting shaders (pal_ps_variants): every record again with each shader the current settings draw in
        // place of its pixel shader (Interior Lighting Fast's twin, Specular Off's no-specular one, or the game's own for
        // a variant recorded under other settings), unless a list has it; then the records of shaders never drawn go
        size_t derived = 0, unused = 0;
        if (gprewarm)
        {
            for (size_t i = 0, n0 = gwarm.size(); i < n0; ++i)
                for (const std::string& v : pal_ps_variants(gwarm[i].ps))
                    {
                        char b[160];
                        snprintf(b, sizeof b, "G1 %s %s %u", gwarm[i].vs.c_str(), v.c_str(), gwarm[i].flags);
                        if (!grec_seen.insert(b).second) continue;
                        WarmRec w = gwarm[i];
                        w.ps = v;
                        gwarm.push_back(std::move(w));
                        ++derived;
                    }
            const size_t n1 = gwarm.size();
            gwarm.erase(std::remove_if(gwarm.begin(), gwarm.end(), [](const WarmRec& w) { return pal_ps_variant_unused(w.ps); }), gwarm.end());
            unused = n1 - gwarm.size();
        }
        gwarm_total = gwarm.size();
        {   // the listed shaders the pack does not hold: looked for in the game's shader files on a thread
            std::unordered_set<std::string> need;
            for (const WarmRec& w : gwarm)
                for (const std::string* k : {&w.vs, &w.ps})
                    if (!by_sha.count(*k) && !pack_index.count(*k)) need.insert(*k);
            shsrc_start(need);
        }
        glog("[gfx] program list: %zu records to check (%d local, %d shipped, %zu shader variants added, %zu never drawn left out)\n", gwarm.size(), local < 0 ? 0 : local, extra, derived, unused);
    }
    void record_program(const Shader* v, const Shader* p_, uint32_t flags)
    {
        if (!cache_on || v->sha.empty() || p_->sha.empty()) return;
        if (!glist_loaded) load_program_list();
        char b[160];
        snprintf(b, sizeof b, "G1 %s %s %u", v->sha.c_str(), p_->sha.c_str(), flags);
        if (!grec_seen.insert(b).second) return;
        if (FILE* f = fopen((cache_dir + "/programs.txt").c_str(), "a")) { fputs(b, f); fputc('\n', f); fclose(f); }
    }
    // renderer thread, once per frame
    void warm_programs()
    {
        if (!glist_loaded) { if (!by_sha.empty()) load_program_list(); return; }
        ++gwarm_frames;
        if (gwarm.empty())
        {
            if (gwarm_total && !gwarm_logged)
            {
                bool idle;
                { std::lock_guard<std::mutex> lk(job_mx); idle = warm_active == 0; }
                if (idle)
                {
                    gwarm_logged = true;
                    glog("[gfx] program warm-up done at frame %llu: %llu linked, %llu already cached, %llu dropped, %llu shaders from the pack, %llu from the game files\n",
                         (unsigned long long)gwarm_frames, (unsigned long long)gwarm_queued, (unsigned long long)gwarm_cached,
                         (unsigned long long)gwarm_dropped, (unsigned long long)pack_used, (unsigned long long)src_used);
                    pack_made.clear();
                    shsrc_release();
                }
            }
            return;
        }
        if (async_state <= 0) { if (!async_ready()) { gwarm.clear(); return; } }
        size_t inq;
        { std::lock_guard<std::mutex> lk(job_mx); inq = warm_jobs.size(); }
        int looked = 0, queued = 0;
        while (!gwarm.empty() && looked < 32 && queued < 4 && inq + queued < 8)
        {
            if (gwarm_cur >= gwarm.size()) gwarm_cur = 0;
            WarmRec& w = gwarm[gwarm_cur];
            ++looked;
            if (w.retry > gwarm_frames) { ++gwarm_cur; continue; }
            Shader* vsh = warm_shader(w.vs); Shader* psh = warm_shader(w.ps);
            if (!vsh || !psh || !vsh->ok || !psh->ok)
            {
                if (gwarm_frames > 36000) { ++gwarm_dropped; w = std::move(gwarm.back()); gwarm.pop_back(); continue; }
                w.retry = gwarm_frames + 60; ++gwarm_cur; continue;
            }
            std::string vsrc, fsrc;
            program_sources(vsh, psh, w.flags & 1, (w.flags >> 1) & 1, (int)(w.flags >> 2), vsrc, fsrc);
            struct stat st;
            if (stat(cache_path(vsrc, fsrc).c_str(), &st) == 0) ++gwarm_cached;
            else
            {
                std::lock_guard<std::mutex> lk(job_mx);
                warm_jobs.push_back({0, std::move(vsrc), std::move(fsrc), 0});
                ++warm_active;
                job_cv.notify_one();
                ++queued; ++gwarm_queued;
            }
            w = std::move(gwarm.back()); gwarm.pop_back();
        }
    }
    // ---- the "Compiling shaders" screen (FNV_PRECOMPILE, default 1; needs FNV_SHADER_PREWARM and the binary cache) -----
    // Before the game's first frame, the listed programs (glprograms.txt, the local programs.txt) whose binaries are
    // not cached are linked on every core but one (one shared EGL context each) with a progress screen, and deleted:
    // the binary cache keeps them (its file names hash the sources and the driver, so a driver update compiles again).
    // Records whose shaders the game files do not hold stay with the menu-time warm-up. B (or Escape) skips.
    void pc_screen(const char* title, uint64_t done, uint64_t total, double t0, void (*swap)())
    {
        double el = gfx_now_ms() / 1000.0 - t0;
        if (el < 0.5) return;   // a little work: no screen flash
        char eta[64] = "", txt[256];
        if (done >= 8 && done < total && el > 2)
        {
            double left = el / done * (total - done);
            if (left >= 90) snprintf(eta, sizeof eta, "\nABOUT %d MIN LEFT", (int)(left / 60 + 0.5));
            else snprintf(eta, sizeof eta, "\nABOUT %d SEC LEFT", (int)left + 1);
        }
        snprintf(txt, sizeof txt, "\x05%s\n\n%llu OF %llu  %d%%%s\n\nPRESS B TO SKIP", title, (unsigned long long)done,
                 (unsigned long long)total, total ? (int)(100 * done / total) : 0, eta);
        ov_text = txt;
        glBindFramebuffer(GL_READ_FRAMEBUFFER, read_fbo);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
        set_enable(GL_SCISSOR_TEST, 0, gs.scissor);
        if (gs.cmask != 15) { glColorMask(1, 1, 1, 1); gs.cmask = 15; }
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        draw_overlay();
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        cur_fbo = ~0u;
        static const char* shot = getenv("FNV_PRECOMPILE_SHOT");   // debugging: the screen at ~25% to a PPM file
        static bool shot_done = false;
        if (shot && !shot_done && total && done * 4 >= total)
        {
            shot_done = true;
            std::vector<uint8_t> px((size_t)win_w * win_h * 4);
            glReadPixels(0, 0, win_w, win_h, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
            if (FILE* f = fopen(shot, "wb"))
            {
                fprintf(f, "P6\n%d %d\n255\n", win_w, win_h);
                for (int y = win_h - 1; y >= 0; --y)
                    for (int x = 0; x < win_w; ++x) fwrite(&px[((size_t)y * win_w + x) * 4], 1, 3, f);
                fclose(f);
            }
        }
        swap();
    }
    // renderer thread, after a Present: a shader-related setting changed (OP_SHADER_SETTINGS). The lists are read
    // again (their variants follow the new settings), and what is not linked yet gets the screen as at start
    void settings_recompile(bool (*tick)(), void (*swap)())
    {
        if (!cache_on) return;
        gwarm.clear(); grec_seen.clear();
        gwarm_cur = 0; gwarm_logged = false;
        load_program_list();
        precompile(tick, swap);
    }
    void precompile(bool (*tick)(), void (*swap)())
    {
        if (!gprewarm || (getenv("FNV_PRECOMPILE") && !atoi(getenv("FNV_PRECOMPILE")))) return;
        if (!glist_loaded) load_program_list();
        if (gwarm.empty()) return;
        const double t0 = gfx_now_ms() / 1000.0;
        const std::string saved_ov = ov_text;
        bool skip = false;
        while (!shsrc_done() && !(skip = tick())) { pc_screen("READING SHADERS", 0, 1, t0, swap); usleep(20000); }
        // what is left: resolvable records without a cached binary
        std::vector<Job> todo;
        std::vector<WarmRec> todo_rec;   // the record of each job (a skip hands the unbuilt back to the warm-up)
        size_t cached = 0, unresolved = 0;
        std::vector<WarmRec> keep;
        for (WarmRec& w : gwarm)
        {
            Shader* vsh = warm_shader(w.vs); Shader* psh = warm_shader(w.ps);
            if (!vsh || !psh || !vsh->ok || !psh->ok) { ++unresolved; keep.push_back(std::move(w)); continue; }
            std::string vsrc, fsrc;
            program_sources(vsh, psh, w.flags & 1, (w.flags >> 1) & 1, (int)(w.flags >> 2), vsrc, fsrc);
            struct stat st;
            if (stat(cache_path(vsrc, fsrc).c_str(), &st) == 0) { ++cached; continue; }
            todo.push_back({0, std::move(vsrc), std::move(fsrc), 0});
            todo_rec.push_back(w);
        }
        gwarm.swap(keep);   // the unresolved stay for the menu-time warm-up (the game may create their shaders)
        glog("[gfx] precompile: %zu programs to link, %zu cached, %zu need shaders the game has not made yet\n", todo.size(), cached,
             unresolved);
        if (todo.empty() || skip) { ov_text = saved_ov; return; }
        EGLDisplay dpy = eglGetCurrentDisplay();
        EGLContext main_ctx = eglGetCurrentContext();
        EGLint cfg_id = 0, n = 0;
        eglQueryContext(dpy, main_ctx, EGL_CONFIG_ID, &cfg_id);
        EGLint want[] = {EGL_CONFIG_ID, cfg_id, EGL_NONE};
        EGLConfig cfg;
        const char* ext = eglQueryString(dpy, EGL_EXTENSIONS);
        const bool surfaceless = ext && strstr(ext, "EGL_KHR_surfaceless_context");
        unsigned nthreads = std::max(1u, std::min(8u, std::thread::hardware_concurrency()) - 1);
        std::atomic<size_t> next{0}, built{0};
        std::atomic<bool> stop{false};
        std::vector<std::thread> th;
        if (eglChooseConfig(dpy, want, &cfg, 1, &n) && n > 0)
            for (unsigned i = 0; i < nthreads; ++i)
            {
                EGLint attrs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
                EGLContext ctx = eglCreateContext(dpy, cfg, main_ctx, attrs);
                if (ctx == EGL_NO_CONTEXT) break;
                EGLSurface surf = EGL_NO_SURFACE;
                if (!surfaceless)
                {
                    EGLint pa[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, 0x40 /*EGL_OPENGL_ES3_BIT*/, EGL_NONE};
                    EGLConfig pc;
                    EGLint sa[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
                    if (eglChooseConfig(dpy, pa, &pc, 1, &n) && n > 0) surf = eglCreatePbufferSurface(dpy, pc, sa);
                    if (surf == EGL_NO_SURFACE) { eglDestroyContext(dpy, ctx); break; }
                }
                th.emplace_back([&, ctx, surf] {
                    if (eglMakeCurrent(dpy, surf, surf, ctx))
                        for (;;)
                        {
                            if (stop.load()) break;
                            size_t k = next++;
                            if (k >= todo.size()) break;
                            if (GLuint p = cached_program(todo[k].vsrc, todo[k].fsrc)) glDeleteProgram(p);
                            ++built;
                        }
                    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
                    eglDestroyContext(dpy, ctx);
                    if (surf != EGL_NO_SURFACE) eglDestroySurface(dpy, surf);
                });
            }
        if (th.empty())
        {   // no extra context: link here, a screen update between programs
            for (size_t k = 0; k < todo.size() && !skip; ++k)
            {
                if (GLuint p = cached_program(todo[k].vsrc, todo[k].fsrc)) glDeleteProgram(p);
                ++built;
                pc_screen("COMPILING SHADERS", built.load(), todo.size(), t0, swap);
                skip = tick();
            }
        }
        while (!th.empty() && !skip && built.load() < todo.size())
        {
            pc_screen("COMPILING SHADERS", built.load(), todo.size(), t0, swap);
            skip = tick();
            usleep(50000);
        }
        stop = true;
        for (auto& t : th) t.join();
        if (skip)   // the ones not started go back to the menu-time warm-up
            for (size_t k = std::min(next.load(), todo.size()); k < todo.size(); ++k) gwarm.push_back(todo_rec[k]);
        glog("[gfx] precompile %s after %.1f s: %zu of %zu programs linked on %zu threads\n", skip ? "skipped" : "finished",
             gfx_now_ms() / 1000.0 - t0, built.load(), todo.size(), th.size());
        ov_text = saved_ov;
    }
    GLuint cached_program(const std::string& vsrc, const std::string& fsrc)
    {
        mattr::Scope mattr_scope(mattr::PROG);
        cache_setup();
        const std::string& ver = gl_version;
        uint64_t h = fnv1a(fsrc, fnv1a(vsrc + '\1', fnv1a(ver + '\1')));
        char name[64];
        snprintf(name, sizeof name, "/%016llx.bin", (unsigned long long)h);
        std::string path = cache_dir + name;
        if (cache_on)
            if (FILE* f = fopen(path.c_str(), "rb"))
            {
                uint32_t fmt = 0;
                std::vector<uint8_t> bin;
                if (fread(&fmt, 4, 1, f) == 1)
                {
                    fseek(f, 0, SEEK_END);
                    long n = ftell(f) - 4;
                    fseek(f, 4, SEEK_SET);
                    if (n > 0) { bin.resize((size_t)n); if (fread(bin.data(), 1, bin.size(), f) != bin.size()) bin.clear(); }
                }
                fclose(f);
                if (!bin.empty())
                {
                    double l0 = gfx_now_ms();
                    GLuint prog = glCreateProgram();
                    glProgramBinary(prog, fmt, bin.data(), (GLsizei)bin.size());
                    GLint ok = 0;
                    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
                    double took = gfx_now_ms() - l0;
                    load_ms += took;
                    if (took > 100) glog("[gfx] program %016llx: loading the cached binary took %.0f ms\n", (unsigned long long)h, took);
                    if (ok) { ++cache_hits; return prog; }
                    glDeleteProgram(prog);                 // stale (driver changed): compile and overwrite
                }
            }
        double t0 = gfx_now_ms();
        GLuint vsh = compile(GL_VERTEX_SHADER, vsrc), fsh = compile(GL_FRAGMENT_SHADER, fsrc);
        if (!vsh || !fsh) { if (vsh) glDeleteShader(vsh); if (fsh) glDeleteShader(fsh); return 0; }
        GLuint prog = glCreateProgram();
        glAttachShader(prog, vsh);
        glAttachShader(prog, fsh);
        if (cache_on) glProgramParameteri(prog, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
        glLinkProgram(prog);
        glDeleteShader(vsh);
        glDeleteShader(fsh);
        GLint ok = 0;
        glGetProgramiv(prog, GL_LINK_STATUS, &ok);
        if (!ok)
        {
            char logb[2048] = {};
            glGetProgramInfoLog(prog, sizeof logb, nullptr, logb);
            glog("[gfx] link failed: %s\n", logb);
            glDeleteProgram(prog);
            return 0;
        }
        ++cache_misses;
        double took = gfx_now_ms() - t0;
        compile_ms += took;
        bool saved = false;
        if (cache_on)
        {
            GLint n = 0;
            glGetProgramiv(prog, GL_PROGRAM_BINARY_LENGTH, &n);
            if (n > 0)
            {
                std::vector<uint8_t> bin((size_t)n);
                GLenum fmt = 0;
                GLsizei got = 0;
                glGetProgramBinary(prog, n, &got, &fmt, bin.data());
                std::string tmp = path + ".tmp";
                if (got > 0)
                    if (FILE* f = fopen(tmp.c_str(), "wb"))
                    {
                        uint32_t f32 = fmt;
                        bool w = fwrite(&f32, 4, 1, f) == 1 && fwrite(bin.data(), 1, (size_t)got, f) == (size_t)got;
                        fclose(f);
                        if (w) saved = rename(tmp.c_str(), path.c_str()) == 0; else remove(tmp.c_str());
                    }
                if (!saved) glog("[gfx] program %016llx: no binary to cache (length %d, got %d, error %#x)\n",
                                 (unsigned long long)h, n, got, glGetError());
            }
            else glog("[gfx] program %016llx: binary length %d\n", (unsigned long long)h, n);
        }
        if (took > 300)
            glog("[gfx] program %016llx took %.0f ms to compile (vs %zu, ps %zu chars)%s\n", (unsigned long long)h, took,
                 vsrc.size(), fsrc.size(), saved ? "" : ", not cached");
        if (getenv("FNV_SHADER_DUMP") && took > 300)
            if (FILE* f = fopen((cache_dir + name + std::string(".glsl")).c_str(), "w"))
            { fprintf(f, "%s\n//----- fragment\n%s", vsrc.c_str(), fsrc.c_str()); fclose(f); }
        return prog;
    }

    // `alpha_test`: the variant with the alpha-test discard. Without it the pixel shader has no discard (unless the
    // game's own texkill), which keeps the Mali's early depth test and forward pixel kill working: measured, the
    // discard in every shader cost most of the frame.
    // `count`: the occlusion-counting variant (see query_count_init), used for draws inside an occlusion query.
    // `drop`: the blended-fragment drop rule (blend_drop_mode, FNV_BLEND_DROP), 0 for none.
    // the GLSL ES sources of a program (the draw path and the warm-up must produce the same text: the binary cache is
    // keyed by it)
    void program_sources(const Shader* vs_, const Shader* ps_, bool alpha_test, bool count, int drop, std::string& vsrc,
                         std::string& fsrc)
    {
        vsrc = d3dbc_link_vs(vs_->info, ps_->info);
        {   // FNV_SHADER_SRC=<id,id,...>: write the GLSL (/tmp/shader_vs<id>_ps<id>.glsl) of programs using these vertex / pixel shader ids (once each)
            static const std::string want = getenv("FNV_SHADER_SRC") ? std::string(",") + getenv("FNV_SHADER_SRC") + "," : std::string();
            static std::set<uint64_t> shown;
            auto sha_hit = [&](const std::string& sh) {   // entries may also be a shader hash prefix (8 hex digits, as in the trace)
                return sh.size() >= 8 && want.find("," + sh.substr(0, 8) + ",") != std::string::npos; };
            if (!want.empty() && (want.find("," + std::to_string(vs_->id) + ",") != std::string::npos || want.find("," + std::to_string(ps_->id) + ",") != std::string::npos ||
                                  sha_hit(vs_->sha) || sha_hit(ps_->sha))
                && shown.insert((uint64_t)vs_->id << 32 | ps_->id).second)
            {
                char fn[96];
                snprintf(fn, sizeof fn, "/tmp/shader_vs%u_ps%u.glsl", vs_->id, ps_->id);
                if (FILE* f = fopen(fn, "w")) { fprintf(f, "%s\n//----- fragment\n%s", vsrc.c_str(), ps_->info.glsl.c_str()); fclose(f); }
                glog("[gfx] program vs %u ps %u: GLSL in %s\n", vs_->id, ps_->id, fn);
            }
        }
        if (debug_mode & 8)                              // positions ignored: a full-screen triangle per draw
        {
            size_t a = vsrc.rfind("    gl_Position = ");
            if (a != std::string::npos)
            {
                size_t e = vsrc.find('\n', a);
                vsrc.replace(a, e - a, "    gl_Position = vec4(float(gl_VertexID % 3 == 1) * 4.0 - 1.0, float(gl_VertexID % 3 == 2) * 4.0 - 1.0, 0.0, 1.0);");
            }
        }
        fsrc = ps_->info.glsl;
        if (mediump_ps && !ps_->info.needs_highp)     // FNV_GFX_MEDIUMP: fp16 pixel arithmetic (Mali: twice the rate)
        {
            size_t a = fsrc.find("precision highp float;");
            if (a != std::string::npos) fsrc.replace(a, 22, "precision mediump float;");
#ifdef FNV_GAME_TES5
            // the constants stay highp, as the Vulkan renderer declares them (gfx_vk_glsl.cpp): Skyrim's soft particles
            // linearise depth with near*far terms (pc4.z ~353825, pc4.w ~884600) past fp16's 65504; mediump made them
            // inf, the fade 0 and the Flames spell, dragon fire breath and other effect particles invisible on GLES only
            // (2026-12-31). FNV_PC_HIGHP=0: mediump constants (the old text).
            static const bool pc_highp = !getenv("FNV_PC_HIGHP") || atoi(getenv("FNV_PC_HIGHP"));
            size_t c = pc_highp ? fsrc.find("uniform vec4 pc[") : std::string::npos;
            if (c != std::string::npos) fsrc.insert(c + 8, "highp ");
#endif
        }
        if (!alpha_test)
        {
            size_t d = fsrc.find("    if (!pass) discard;");
            if (d != std::string::npos) fsrc.replace(d, 23, "");
            size_t b = fsrc.find("    bool pass = ");
            if (b != std::string::npos) fsrc.erase(b, fsrc.find('\n', b) + 1 - b);
        }
        if (drop && fsrc.find("frag_1") == std::string::npos)   // one colour output: discard where the blend keeps the frame
        {
            size_t a = fsrc.find("    frag_0 = oC0;");
            if (a != std::string::npos) fsrc.insert(a, std::string("    if (") + blend_drop_cond(drop) + ") discard;\n");
        }
        if (count)                                       // early depth test, then one atomic increment per fragment
        {                                                // that survives the shader (alpha test, texkill)
            for (std::string* src : {&vsrc, &fsrc})
            {
                size_t a = src->find("#version 300 es");
                if (a != std::string::npos) src->replace(a, 15, "#version 310 es");
            }
            // early_fragment_tests is not allowed with gl_FragDepth. The sun test writes a constant depth (1.0: it
            // passes only where nothing was drawn); a constant moves to the vertex shader's z with the same result.
            bool early = true;
            const char kFD[] = "    gl_FragDepth = clamp(oDepth.x, 0.0, 1.0);\n";
            size_t fd = fsrc.find(kFD);
            if (fd != std::string::npos)
            {
                early = false;
                size_t od = fsrc.find("    oDepth.x = ");
                size_t ode = od == std::string::npos ? od : fsrc.find(";\n", od);
                if (ode != std::string::npos)
                {
                    std::string rhs = fsrc.substr(od + 15, ode - od - 15), probe = rhs;
                    for (const char* t : {"vec4", "vec3", "vec2", "float"})
                        for (size_t k; (k = probe.find(t)) != std::string::npos;) probe.erase(k, strlen(t));
                    for (size_t k = 0; (k = probe.find('.', k)) != std::string::npos;)   // swizzles
                    {
                        size_t e = k + 1;
                        while (e < probe.size() && strchr("xyzw", probe[e])) ++e;
                        if (e > k + 1 && (e >= probe.size() || !isalnum((unsigned char)probe[e]))) probe.erase(k + 1, e - k - 1);
                        ++k;
                    }
                    bool constant = true;
                    for (char c : probe) if (isalpha((unsigned char)c) || c == '_') constant = false;
                    size_t vend = vsrc.rfind('}');
                    if (constant && vend != std::string::npos)
                    {
                        vsrc.insert(vend, "    gl_Position.z = gl_Position.w * (2.0 * clamp(" + rhs + ", 0.0, 1.0) - 1.0);\n");
                        fsrc.erase(fd, sizeof kFD - 1);
                        early = true;
                    }
                }
                if (!early) warn("occlusion query draw with a computed depth: counted without the early depth test");
            }
            size_t eol = fsrc.find('\n');
            size_t end = fsrc.rfind('}');
            if (eol != std::string::npos && end != std::string::npos && end > eol)
            {
                std::string decl = early ? "layout(early_fragment_tests) in;\n" : "", inc;
                for (int i = 0; i < occ_lanes; ++i)   // idle lanes are bound to the scratch counter
                {
                    decl += "layout(binding = " + std::to_string(i) + ", offset = 0) uniform atomic_uint fnv_occ" + std::to_string(i) + ";\n";
                    inc += "    atomicCounterIncrement(fnv_occ" + std::to_string(i) + ");\n";
                }
                fsrc.insert(end, inc);
                fsrc.insert(eol + 1, decl);
            }
        }
        if (pc_vis)                                      // FNV_PC_VIS: blend the draw's debug tint (OP_DBG_TINT) in
        {
            size_t a = fsrc.find("    frag_0 = oC0;"), u = fsrc.find("layout(location = 0) out vec4 frag_0;");
            if (a != std::string::npos && u != std::string::npos)
            {
                fsrc.replace(a, 17, "    frag_0 = vec4(mix(oC0.rgb, u_dbg_tint.rgb, u_dbg_tint.a), oC0.a);");
                fsrc.insert(u, "uniform mediump vec4 u_dbg_tint;\n");
            }
        }
        {   // FNV_DBG_RED=<ps sha prefix>[,...] (debugging): those pixel shaders output opaque red
            static const char* dr = getenv("FNV_DBG_RED");
            if (dr && *dr)
                for (const char* q = dr; *q;)
                {
                    const char* e = strchr(q, ',');
                    size_t n = e ? (size_t)(e - q) : strlen(q);
                    if (n && ps_->sha.compare(0, n, q, n) == 0)
                    {
                        size_t a = fsrc.find("    shader_main();\n");   // (before the alpha test)
                        static const char* ex = getenv("FNV_DBG_EXPR");   // FNV_DBG_EXPR=<GLSL vec4>: that instead of red
                        if (a != std::string::npos) fsrc.insert(a + 19, std::string("    oC0 = ") + (ex && *ex ? ex : "vec4(1.0, 0.0, 0.0, 1.0)") + ";\n");
                        break;
                    }
                    q += n + (e ? 1 : 0);
                }
        }
        if (debug_mode & 128)                            // FNV_GFX_DEBUG 128: trivial pixel shader, all else kept
            fsrc = "#version 300 es\nprecision mediump float;\nlayout(location = 0) out vec4 frag_0;\nvoid main() { frag_0 = vec4(0.5); }\n";
        if (debug_mode & 16384)                          // 16384: overdraw count: every colour-writing draw adds 1/64 (blend forced
            fsrc = "#version 300 es\nprecision mediump float;\nlayout(location = 0) out vec4 frag_0;\nvoid main() { frag_0 = vec4(1.0 / 64.0); }\n";   // ONE, ONE below; depth as the game sets it)
        if (debug_mode & 4096)                           // 4096: a pixel shader that only reads the same varyings
        {
            std::string ins, sum = "vec4(0.0)";
            for (size_t k = 0; (k = fsrc.find("\nin vec4 ", k)) != std::string::npos; ++k)
            {
                size_t e = fsrc.find(';', k);
                std::string nm = fsrc.substr(k + 9, e - k - 9);
                ins += "in vec4 " + nm + ";\n";
                sum += " + " + nm;
            }
            fsrc = "#version 300 es\nprecision mediump float;\n" + ins + "layout(location = 0) out vec4 frag_0;\nvoid main() { frag_0 = " + sum +
                   " * 0.01; }\n";
        }
        if (debug_mode & 1)                              // FNV_GFX_DEBUG: every pixel magenta (geometry check)
        {
            size_t a = fsrc.find("    frag_0 = oC0;");
            if (a != std::string::npos) fsrc.replace(a, 17, "    frag_0 = vec4(1.0, 0.0, 1.0, 1.0);");
            size_t d = fsrc.find("    if (!pass) discard;");
            if (d != std::string::npos) fsrc.replace(d, 23, "");
        }
    }
    Program* program(uint32_t vsid, uint32_t psid, bool alpha_test, bool count = false, int drop = 0)
    {
        auto key = std::make_pair(vsid, (uint64_t)psid | (uint64_t)(alpha_test | count << 1 | drop << 2) << 32);
        auto it = programs.find(key);
        if (it != programs.end()) { it->second->used_frame = frames; return it->second.get(); }
        auto p = std::make_unique<Program>();
        Program* pr = p.get();
        pr->used_frame = frames;
        programs[key] = std::move(p);
        auto v = shaders.find(vsid), f = shaders.find(psid);
        if (v == shaders.end() || f == shaders.end() || !v->second->ok || !f->second->ok) return pr;
        pr->vs = v->second; pr->ps = f->second;
        if (mediump_ps && pr->ps->info.highp_rule && pr->ps->highp_logged++ == 0)
            glog("[gfx] pixel shader %u hash %08x: highp rule %d, %s\n", psid, pr->ps->info.hash, pr->ps->info.highp_rule,
                 pr->ps->info.needs_highp ? "highp" : "mediump");
        std::string vsrc, fsrc;
        program_sources(pr->vs.get(), pr->ps.get(), alpha_test, count, drop, vsrc, fsrc);
        record_program(pr->vs.get(), pr->ps.get(), alpha_test | count << 1 | drop << 2);
        if (async_ready())
        {
            pr->pending = true;
            pr->serial = ++program_serial;
            pending_programs[pr->serial] = pr;
            std::lock_guard<std::mutex> lk(job_mx);
            jobs.push_back({pr->serial, std::move(vsrc), std::move(fsrc), 0});
            job_cv.notify_one();
            return pr;
        }
        GLuint prog = cached_program(vsrc, fsrc);
        if (!prog) return pr;
        setup_program(pr, prog);
        return pr;
    }

    // ---- asynchronous programs (FNV_SHADER_ASYNC, default on): a second GL context sharing objects with this one,
    // current on a shader thread, compiles (or loads from the cache) and links; the draws that need a program not ready
    // yet are skipped (missing for a few frames the first time instead of a stall: the Mali compiler blocked the
    // renderer for seconds on new areas and menus). Results are matched by serial (a program can be destroyed first).
    std::mutex job_mx;
    std::condition_variable job_cv;
    std::deque<Job> jobs, done;
    std::unordered_map<uint64_t, Program*> pending_programs;
    uint64_t program_serial = 0;
    int async_state = 0;            // 0 untried, 1 running, -1 off
    uint32_t skipped_pending = 0, skipped_pending_total = 0;
    EGLDisplay egl_dpy = EGL_NO_DISPLAY;
    EGLContext egl_shared = EGL_NO_CONTEXT;
    EGLSurface egl_pbuf = EGL_NO_SURFACE;

    bool async_ready()
    {
        if (async_state) return async_state > 0;
        async_state = -1;
        if (getenv("FNV_SHADER_ASYNC") && !atoi(getenv("FNV_SHADER_ASYNC"))) return false;
        egl_dpy = eglGetCurrentDisplay();
        EGLContext main_ctx = eglGetCurrentContext();
        if (egl_dpy == EGL_NO_DISPLAY || main_ctx == EGL_NO_CONTEXT) { glog("[gfx] async shaders: no EGL context\n"); return false; }
        EGLint cfg_id = 0, n = 0;
        eglQueryContext(egl_dpy, main_ctx, EGL_CONFIG_ID, &cfg_id);
        EGLint want[] = {EGL_CONFIG_ID, cfg_id, EGL_NONE};
        EGLConfig cfg;
        if (!eglChooseConfig(egl_dpy, want, &cfg, 1, &n) || n < 1) { glog("[gfx] async shaders: no config\n"); return false; }
        EGLint attrs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
        egl_shared = eglCreateContext(egl_dpy, cfg, main_ctx, attrs);
        if (egl_shared == EGL_NO_CONTEXT) { glog("[gfx] async shaders: eglCreateContext failed %#x\n", eglGetError()); return false; }
        const char* ext = eglQueryString(egl_dpy, EGL_EXTENSIONS);
        bool surfaceless = ext && strstr(ext, "EGL_KHR_surfaceless_context");
        if (!surfaceless)
        {
            // a 1x1 pbuffer with a config of the same kind (the window's may lack the pbuffer bit)
            EGLint pa[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, 0x40 /*EGL_OPENGL_ES3_BIT*/, EGL_NONE};
            EGLConfig pc;
            if (eglChooseConfig(egl_dpy, pa, &pc, 1, &n) && n > 0)
            {
                EGLint sa[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
                egl_pbuf = eglCreatePbufferSurface(egl_dpy, pc, sa);
            }
            if (egl_pbuf == EGL_NO_SURFACE)
            {
                glog("[gfx] async shaders: no surfaceless context and no pbuffer\n");
                eglDestroyContext(egl_dpy, egl_shared);
                return false;
            }
        }
        cache_setup();
        std::thread([this] { shader_thread(); }).detach();
        async_state = 1;
        glog("[gfx] async shaders on (%s)\n", surfaceless ? "surfaceless" : "pbuffer");
        return true;
    }

    void shader_thread()
    {
        pthread_setname_np(pthread_self(), "gfx-shaders");
        if (!eglMakeCurrent(egl_dpy, egl_pbuf, egl_pbuf, egl_shared))
            glog("[gfx] async shaders: eglMakeCurrent failed %#x\n", eglGetError());
        for (;;)
        {
            Job j;
            {
                std::unique_lock<std::mutex> lk(job_mx);
                job_cv.wait(lk, [this] { return !jobs.empty() || !warm_jobs.empty(); });
                std::deque<Job>& q = !jobs.empty() ? jobs : warm_jobs;   // the draws' own programs first
                j = std::move(q.front());
                q.pop_front();
            }
            j.prog = cached_program(j.vsrc, j.fsrc);
            if (!j.serial)                       // warm-up: only the binary cache was wanted
            {
                if (j.prog) glDeleteProgram(j.prog);
                std::lock_guard<std::mutex> lk(job_mx);
                --warm_active;
                continue;
            }
            glFinish();                          // complete before the renderer's context uses it
            j.vsrc.clear(); j.fsrc.clear();
            std::lock_guard<std::mutex> lk(job_mx);
            done.push_back(std::move(j));
        }
    }

    // renderer thread, once per frame: install the programs the shader thread finished
    void collect_programs()
    {
        if (async_state <= 0) return;
        std::deque<Job> got;
        { std::lock_guard<std::mutex> lk(job_mx); got.swap(done); }
        for (Job& j : got)
        {
            auto it = pending_programs.find(j.serial);
            if (it == pending_programs.end()) { if (j.prog) glDeleteProgram(j.prog); continue; }   // destroyed meanwhile
            Program* pr = it->second;
            pending_programs.erase(it);
            pr->pending = false;
            if (j.prog) setup_program(pr, j.prog);
        }
    }

    // Arm's Mali blob keeps ~60 KB of CPU heap per linked program (heap profile, Skyrim route: ~20 MB for 380 programs).
    // Programs no draw asked for in FNV_PROG_EVICT frames (default 0 = never; Skyrim route with 3600: 96 deleted, heap
    // -2 MB, Mali unchanged: not worth the pop-in risk) are deleted; the next
    // draw that wants one again makes it anew (the binary cache: milliseconds, on the shader thread; its draws are
    // skipped meanwhile, as for a new program).
    const uint32_t prog_evict = [] { const char* e = getenv("FNV_PROG_EVICT"); return e ? (uint32_t)atoi(e) : 0u; }();
    uint32_t st_prog_evicted = 0;
    void evict_programs()
    {
        if (!prog_evict || frames < prog_evict) return;
        uint32_t n = 0;
        for (auto it = programs.begin(); it != programs.end();)
        {
            Program* pr = it->second.get();
            if (!pr->pending && pr->prog && frames - pr->used_frame > prog_evict)
            {
                if (cur_prog == pr->prog) { glUseProgram(0); cur_prog = 0; }
                glDeleteProgram(pr->prog);
                it = programs.erase(it);
                ++n;
            }
            else ++it;
        }
        st_prog_evicted += n;
        static int nlog;
        if (n && nlog++ < 20) glog("[gfx] programs: %u unused for %u frames deleted (%u so far), %zu left\n", n, prog_evict, st_prog_evicted, programs.size());
    }

    void setup_program(Program* pr, GLuint prog)
    {
        pr->prog = prog;
        pr->ok = true;
        glUseProgram(prog);
        cur_prog = prog;
        pr->vc = glGetUniformLocation(prog, "vc");
        pr->pc = glGetUniformLocation(prog, "pc");
        auto seq = [&](const char* name, GLint base, int n) {
            if (base < 0 || n < 1) return false;
            if (n == 1) return true;
            return glGetUniformLocation(prog, (std::string(name) + "[1]").c_str()) == base + 1 &&
                   glGetUniformLocation(prog, (std::string(name) + "[" + std::to_string(n - 1) + "]").c_str()) == base + n - 1;
        };
        pr->vc_seq = seq("vc", pr->vc, pr->vs->info.const_count);
        pr->pc_seq = seq("pc", pr->pc, pr->ps->info.const_count);
        pr->vci = glGetUniformLocation(prog, "vci");
        pr->pci = glGetUniformLocation(prog, "pci");
        pr->vcb = glGetUniformLocation(prog, "vcb");
        pr->pcb = glGetUniformLocation(prog, "pcb");
        pr->bgra = glGetUniformLocation(prog, "u_bgra");
        pr->afunc = glGetUniformLocation(prog, "u_alpha_func");
        pr->aref = glGetUniformLocation(prog, "u_alpha_ref");
        pr->fcs = glGetUniformLocation(prog, "u_fcs");
        pr->hpx = glGetUniformLocation(prog, "u_hpx");
        pr->tint = glGetUniformLocation(prog, "u_dbg_tint");
        for (auto& s : pr->ps->info.samplers)
        {
            GLint loc = glGetUniformLocation(prog, ("s" + std::to_string(s.reg)).c_str());
            if (loc >= 0) glUniform1i(loc, s.reg);
        }
        for (auto& s : pr->vs->info.samplers)
        {
            GLint loc = glGetUniformLocation(prog, ("vs_s" + std::to_string(s.reg)).c_str());
            if (loc >= 0 && 16 + s.reg < max_units) glUniform1i(loc, 16 + s.reg);
        }
    }

    // ---- render targets -----------------------------------------------------------------------------------------
    // binds the framebuffer for the current targets; false if nothing can be drawn into
    bool bind_targets(uint32_t* out_w, uint32_t* out_h)
    {
        std::vector<uint32_t> key;
        uint32_t w = 0, h = 0;
        int ncolor = 0;
        cur_sx = cur_sy = 1.f;
        for (int i = 0; i < 4; ++i)
        {
            const uint32_t id = map_id(rt[i].id);
            auto it = tex.find(id);
            if (!rt[i].id || it == tex.end() || !it->second->gl || it->second->f.depth || !it->second->f.renderable)
            {
                key.push_back(0); key.push_back(0); key.push_back(0);
                continue;
            }
            Tex* t = it->second.get();
            key.push_back(id); key.push_back(rt[i].face); key.push_back(rt[i].level);
            if (!w)
            {
                w = t->gw >> rt[i].level; h = t->gh >> rt[i].level; if (!w) w = 1; if (!h) h = 1;
                if (t->gw != t->w >> t->skip) { cur_sx = (float)t->gw / t->w; cur_sy = (float)t->gh / t->h; }
            }
            ncolor = i + 1;
        }
        auto dt = tex.find(ds);
        bool depth = ds && dt != tex.end() && dt->second->gl && dt->second->f.depth;
        key.push_back(depth ? ds : 0); key.push_back(0); key.push_back(0);
        if (!ncolor && !depth) return false;
        if (!w && depth)
        {
            w = dt->second->gw; h = dt->second->gh;
            if (dt->second->gw != dt->second->w) { cur_sx = (float)dt->second->gw / dt->second->w; cur_sy = (float)dt->second->gh / dt->second->h; }
        }
        *out_w = w; *out_h = h;
        GLuint fbo;
        auto f = fbos.find(key);
        if (f != fbos.end()) fbo = f->second;
        else
        {
            glGenFramebuffers(1, &fbo);
            glBindFramebuffer(GL_FRAMEBUFFER, fbo);
            GLenum bufs_[4] = {GL_NONE, GL_NONE, GL_NONE, GL_NONE};
            for (int i = 0; i < 4; ++i)
            {
                if (!key[i * 3]) continue;
                Tex* t = tex[key[i * 3]].get();
                GLenum tgt = t->kind == 1 ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + key[i * 3 + 1] : GL_TEXTURE_2D;
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + i, tgt, t->gl, key[i * 3 + 2]);
                bufs_[i] = GL_COLOR_ATTACHMENT0 + i;
            }
            glDrawBuffers(ncolor ? ncolor : 1, bufs_);
            if (depth)
            {
                Tex* d = dt->second.get();
                if (ncolor && (d->gw < w || d->gh < h))
                {
                    // a depth surface smaller than the colour target: GLES renders the intersection only, so use
                    // a matching substitute (renderer.js substituteDepth)
                    GLuint& rb = sub_depth[{w, h}];
                    if (!rb)
                    {
                        glGenRenderbuffers(1, &rb);
                        glBindRenderbuffer(GL_RENDERBUFFER, rb);
                        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h);
                    }
                    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, rb);
                    sub_depth_fbos.insert(fbo);
                }
                else glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, d->gl, 0);
            }
            GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
            if (st != GL_FRAMEBUFFER_COMPLETE)
            {
                char b[160];
                snprintf(b, sizeof b, "framebuffer incomplete (%04x): colour fmt %u, depth %s", st,
                         ncolor ? tex[key[0] ? key[0] : key[3]]->fmt : 0, depth ? "yes" : "no");
                warn(b);
            }
            fbos[key] = fbo;
            cur_fbo = fbo;
        }
        if (cur_fbo != fbo) { glBindFramebuffer(GL_FRAMEBUFFER, fbo); cur_fbo = fbo; }
        if (ui_depth_clear && ui_phase && sub_depth_fbos.count(fbo))
        {                                   // the interface over a scaled depth surface: a native one, cleared once
            ui_depth_clear = false;
            set_enable(GL_SCISSOR_TEST, 0, gs.scissor);
            if (gs.depth_write != 1) { glDepthMask(GL_TRUE); gs.depth_write = 1; }
            glStencilMask(0xff); gs.st_valid = false;
            glClearDepthf(1.f); glClearStencil(0);
            glClear(GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        }
        if (key.size() >= 3 && key[0] == 1) bb_fbo = fbo;   // back-buffer FBO: present discards its depth/stencil at frame end
        return true;
    }

    // ---- state ----------------------------------------------------------------------------------------------------
    int cur_unit = -1;
    void active_unit(int u) { if (cur_unit != u) { glActiveTexture(GL_TEXTURE0 + u); cur_unit = u; } }
    void bind_unit(int u, GLenum target, GLuint t)
    {
        if (unit_target[u] != target || unit_tex[u] != t)
        {
            active_unit(u);
            if (unit_target[u] && unit_target[u] != target) glBindTexture(unit_target[u], 0);
            glBindTexture(target, t);
            unit_target[u] = target; unit_tex[u] = t;
        }
    }

    GLuint sampler_for(int stage, bool depth)
    {
        const uint32_t* s = ss[stage];
        std::vector<uint32_t> key = {s[1], s[2], s[3], s[5], s[6], s[7], s[9], depth};
        auto it = samplers.find(key);
        if (it != samplers.end()) return it->second;
        GLuint smp;
        glGenSamplers(1, &smp);
        glSamplerParameteri(smp, GL_TEXTURE_WRAP_S, address(s[1]));
        glSamplerParameteri(smp, GL_TEXTURE_WRAP_T, address(s[2]));
        glSamplerParameteri(smp, GL_TEXTURE_WRAP_R, address(s[3]));
        bool lin_mag = s[5] >= 2 && !depth, lin_min = s[6] >= 2 && !depth;
        glSamplerParameteri(smp, GL_TEXTURE_MAG_FILTER, lin_mag ? GL_LINEAR : GL_NEAREST);
        GLenum minf;
        if (s[7] == 0 || depth) minf = lin_min ? GL_LINEAR : GL_NEAREST;
        else if (s[7] == 1) minf = lin_min ? GL_LINEAR_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_NEAREST;
        else minf = lin_min ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_LINEAR;
        glSamplerParameteri(smp, GL_TEXTURE_MIN_FILTER, minf);
        if (s[9]) glSamplerParameterf(smp, GL_TEXTURE_MIN_LOD, (float)s[9]);
        samplers[key] = smp;
        return smp;
    }

    struct GlState
    {
        int depth_test = -1, depth_write = -1, blend = -1, cull = -1, scissor = -1, stencil = -1, poly = -1;
        GLenum depth_func = 0, cull_face = 0;
        GLenum bsrc = 0, bdst = 0, bsrca = 0, bdsta = 0, bop = 0, bopa = 0;
        uint32_t cmask = 99, bfactor = 1;
        int32_t vp[4] = {-1, -1, -1, -1}, sc[4] = {-1, -1, -1, -1};
        float zr[2] = {-1, -1};
        uint32_t st[16] = {};
        bool st_valid = false;
        float pofs[2] = {0, 0};
    } gs;

    void set_enable(GLenum cap, int on, int& cache)
    {
        if (cache == on) return;
        if (on) glEnable(cap); else glDisable(cap);
        cache = on;
    }

    void apply_states(uint32_t tw, uint32_t th)
    {
        bool has_depth = ds != 0;
        set_enable(GL_DEPTH_TEST, has_depth && rs[RS_ZENABLE] && !(debug_mode & 1) ? 1 : 0, gs.depth_test);
        int dw = has_depth && rs[RS_ZWRITEENABLE] ? 1 : 0;
        if (gs.depth_write != dw) { glDepthMask(dw ? GL_TRUE : GL_FALSE); gs.depth_write = dw; }
        GLenum df = cmp_func(rs[RS_ZFUNC]);
        if (gs.depth_func != df) { glDepthFunc(df); gs.depth_func = df; }
        uint32_t cm = rs[RS_COLORWRITEENABLE] & 15;
        if (gs.cmask != cm) { glColorMask(cm & 1, (cm >> 1) & 1, (cm >> 2) & 1, (cm >> 3) & 1); gs.cmask = cm; }
        int blend = rs[RS_ALPHABLENDENABLE] ? 1 : 0;
        if (debug_mode & 16384)                          // overdraw count: additive whatever the game asked
        {
            set_enable(GL_BLEND, 1, gs.blend);
            if (gs.bsrc != GL_ONE || gs.bdst != GL_ONE || gs.bsrca != GL_ONE || gs.bdsta != GL_ONE)
            { glBlendFuncSeparate(GL_ONE, GL_ONE, GL_ONE, GL_ONE); gs.bsrc = gs.bdst = gs.bsrca = gs.bdsta = GL_ONE; }
            if (gs.bop != GL_FUNC_ADD || gs.bopa != GL_FUNC_ADD) { glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD); gs.bop = gs.bopa = GL_FUNC_ADD; }
            blend = 0;
        }
        else set_enable(GL_BLEND, blend, gs.blend);
        if (blend)
        {
            GLenum s = blend_factor(rs[RS_SRCBLEND]), d = blend_factor(rs[RS_DESTBLEND]);
            if (rs[RS_SRCBLEND] == 12) d = GL_ONE_MINUS_SRC_ALPHA;
            if (rs[RS_SRCBLEND] == 13) d = GL_SRC_ALPHA;
            GLenum sa = s, da = d, op = blend_op(rs[RS_BLENDOP]), opa = op;
            if (rs[RS_SEPARATEALPHABLENDENABLE])
            {
                sa = blend_factor(rs[RS_SRCBLENDALPHA]); da = blend_factor(rs[RS_DESTBLENDALPHA]); opa = blend_op(rs[RS_BLENDOPALPHA]);
            }
            if (s != gs.bsrc || d != gs.bdst || sa != gs.bsrca || da != gs.bdsta)
            {
                glBlendFuncSeparate(s, d, sa, da);
                gs.bsrc = s; gs.bdst = d; gs.bsrca = sa; gs.bdsta = da;
            }
            if (op != gs.bop || opa != gs.bopa) { glBlendEquationSeparate(op, opa); gs.bop = op; gs.bopa = opa; }
            uint32_t bf = rs[RS_BLENDFACTOR];
            if (bf != gs.bfactor)
            {
                glBlendColor(((bf >> 16) & 255) / 255.f, ((bf >> 8) & 255) / 255.f, (bf & 255) / 255.f, (bf >> 24) / 255.f);
                gs.bfactor = bf;
            }
        }
        // cull: D3D CULL_CCW (3) culls D3D's counter-clockwise faces = GL back faces (D3D front = GL front, see top)
        uint32_t cull = rs[RS_CULLMODE];
        if (debug_mode & 2) cull = 1;
        set_enable(GL_CULL_FACE, cull == 2 || cull == 3 ? 1 : 0, gs.cull);
        if (cull == 2 || cull == 3)
        {
            GLenum cf = cull == 3 ? GL_BACK : GL_FRONT;
            if (gs.cull_face != cf) { glCullFace(cf); gs.cull_face = cf; }
        }
        // stencil
        int st = has_depth && rs[RS_STENCILENABLE] ? 1 : 0;
        set_enable(GL_STENCIL_TEST, st, gs.stencil);
        if (st)
        {
            uint32_t v[16] = {rs[RS_STENCILFUNC], rs[RS_STENCILREF], rs[RS_STENCILMASK], rs[RS_STENCILWRITEMASK],
                              rs[RS_STENCILFAIL], rs[RS_STENCILZFAIL], rs[RS_STENCILPASS], rs[RS_TWOSIDEDSTENCILMODE],
                              rs[RS_CCW_STENCILFUNC], rs[RS_CCW_STENCILFAIL], rs[RS_CCW_STENCILZFAIL], rs[RS_CCW_STENCILPASS]};
            if (!gs.st_valid || memcmp(v, gs.st, sizeof v))
            {
                memcpy(gs.st, v, sizeof v);
                gs.st_valid = true;
                bool two = rs[RS_TWOSIDEDSTENCILMODE] != 0;
                glStencilFuncSeparate(GL_FRONT, cmp_func(v[0]), (GLint)(v[1] & 255), v[2]);
                glStencilOpSeparate(GL_FRONT, stencil_op(v[4]), stencil_op(v[5]), stencil_op(v[6]));
                glStencilFuncSeparate(GL_BACK, cmp_func(two ? v[8] : v[0]), (GLint)(v[1] & 255), v[2]);
                glStencilOpSeparate(GL_BACK, stencil_op(two ? v[9] : v[4]), stencil_op(two ? v[10] : v[5]), stencil_op(two ? v[11] : v[6]));
                glStencilMask(v[3]);
            }
        }
        // depth bias
        float bias = fl(rs[RS_DEPTHBIAS]), slope = fl(rs[RS_SLOPESCALEDEPTHBIAS]);
        int poly = bias != 0 || slope != 0;
        set_enable(GL_POLYGON_OFFSET_FILL, poly, gs.poly);
        if (poly && (gs.pofs[0] != slope || gs.pofs[1] != bias))
        {
            glPolygonOffset(slope, bias * 16777216.f);
            gs.pofs[0] = slope; gs.pofs[1] = bias;
        }
        // viewport (D3D top-left coordinates work directly: see the file comment) and scissor
        int32_t vp[4] = {viewport[0], viewport[1], viewport[2], viewport[3]};
        if (cur_sx != 1.f || cur_sy != 1.f) scale_rect(vp, true);
        if (memcmp(vp, gs.vp, sizeof vp)) { glViewport(vp[0], vp[1], vp[2], vp[3]); memcpy(gs.vp, vp, sizeof vp); }
        if (gs.zr[0] != zmin || gs.zr[1] != zmax) { glDepthRangef(zmin, zmax); gs.zr[0] = zmin; gs.zr[1] = zmax; }
        int sc = rs[RS_SCISSORTESTENABLE] && !(debug_mode & 4) ? 1 : 0;
        if (debug_mode & 256) { set_enable(GL_SCISSOR_TEST, 1, gs.scissor); glScissor(0, 0, 1, 1); gs.sc[0] = -1; return; }
        set_enable(GL_SCISSOR_TEST, sc, gs.scissor);
        if (sc)
        {
            int32_t r[4] = {scissor[0], scissor[1], scissor[2] - scissor[0], scissor[3] - scissor[1]};
            if (r[2] < 0) r[2] = 0;
            if (r[3] < 0) r[3] = 0;
            if (cur_sx != 1.f || cur_sy != 1.f) scale_rect(r, true);
            if (memcmp(r, gs.sc, sizeof r)) { glScissor(r[0], r[1], r[2], r[3]); memcpy(gs.sc, r, sizeof r); }
        }
        (void)tw; (void)th;
    }

    // ---- vertex input ---------------------------------------------------------------------------------------------
    static void decl_type(uint32_t t, GLint* size, GLenum* type, GLboolean* norm, uint32_t* bytes, bool* bgra)
    {
        *bgra = false; *norm = GL_FALSE;
        switch (t)
        {
        case 0: *size = 1; *type = GL_FLOAT; *bytes = 4; break;
        case 1: *size = 2; *type = GL_FLOAT; *bytes = 8; break;
        case 2: *size = 3; *type = GL_FLOAT; *bytes = 12; break;
        case 3: *size = 4; *type = GL_FLOAT; *bytes = 16; break;
        case 4: *size = 4; *type = GL_UNSIGNED_BYTE; *norm = GL_TRUE; *bytes = 4; *bgra = true; break;   // D3DCOLOR
        case 5: *size = 4; *type = GL_UNSIGNED_BYTE; *bytes = 4; break;
        case 6: *size = 2; *type = GL_SHORT; *bytes = 4; break;
        case 7: *size = 4; *type = GL_SHORT; *bytes = 8; break;
        case 8: *size = 4; *type = GL_UNSIGNED_BYTE; *norm = GL_TRUE; *bytes = 4; break;
        case 9: *size = 2; *type = GL_SHORT; *norm = GL_TRUE; *bytes = 4; break;
        case 10: *size = 4; *type = GL_SHORT; *norm = GL_TRUE; *bytes = 8; break;
        case 11: *size = 2; *type = GL_UNSIGNED_SHORT; *norm = GL_TRUE; *bytes = 4; break;
        case 12: *size = 4; *type = GL_UNSIGNED_SHORT; *norm = GL_TRUE; *bytes = 8; break;
        case 13: *size = 4; *type = GL_UNSIGNED_INT_2_10_10_10_REV; *bytes = 4; break;
        case 14: *size = 4; *type = GL_INT_2_10_10_10_REV; *norm = GL_TRUE; *bytes = 4; break;
        case 15: *size = 2; *type = GL_HALF_FLOAT; *bytes = 4; break;
        case 16: *size = 4; *type = GL_HALF_FLOAT; *bytes = 8; break;
        default: *size = 4; *type = GL_FLOAT; *bytes = 16; break;
        }
    }

    const std::vector<Elem>* elements()
    {
        if (decl)
        {
            auto it = decls.find(decl);
            return it == decls.end() ? nullptr : &it->second;
        }
        auto it = fvf_decls.find(fvf);
        if (it != fvf_decls.end()) return &it->second;
        std::vector<Elem> el;
        uint32_t off = 0, pos = fvf & 0x400e;
        if (pos == 0x004) { el.push_back({0, off, 3, 9, 0}); off += 16; }
        else if (pos)
        {
            el.push_back({0, off, pos == 0x4002 ? 3u : 2u, 0, 0});
            off += pos == 0x4002 ? 16 : 12;
            uint32_t betas = pos >= 0x006 && pos <= 0x00e ? (pos - 0x004) / 2 : 0;
            if (betas) { el.push_back({0, off, (betas < 4 ? betas : 4) - 1, 1, 0}); off += 4 * betas; }
        }
        if (fvf & 0x010) { el.push_back({0, off, 2, 3, 0}); off += 12; }
        if (fvf & 0x020) { el.push_back({0, off, 0, 4, 0}); off += 4; }
        if (fvf & 0x040) { el.push_back({0, off, 4, 10, 0}); off += 4; }
        if (fvf & 0x080) { el.push_back({0, off, 4, 10, 1}); off += 4; }
        uint32_t ntex = (fvf >> 8) & 15;
        for (uint32_t i = 0; i < ntex; ++i)
        {
            uint32_t f = (fvf >> (16 + 2 * i)) & 3, comps = f == 0 ? 2 : f == 1 ? 3 : f == 2 ? 4 : 1;
            el.push_back({0, off, comps - 1, 5, i});
            off += 4 * comps;
        }
        return &(fvf_decls[fvf] = el);
    }

    // ---- draws ----------------------------------------------------------------------------------------------------
    static uint32_t prim_count_to_vertices(uint32_t prim, uint32_t pc)
    {
        switch (prim) { case 1: return pc; case 2: return pc * 2; case 3: return pc + 1; case 4: return pc * 3;
                        case 5: case 6: return pc + 2; default: return 0; }
    }
    static GLenum prim_mode(uint32_t p)
    {
        switch (p) { case 1: return GL_POINTS; case 2: return GL_LINES; case 3: return GL_LINE_STRIP; case 5: return GL_TRIANGLE_STRIP;
                     case 6: return GL_TRIANGLE_FAN; default: return GL_TRIANGLES; }
    }

    uint32_t up_put(GLuint buf, uint32_t& off, const void* data, uint32_t n)
    {
        uint32_t a = (off + 15) & ~15u;
        glBindBuffer(GL_COPY_WRITE_BUFFER, buf);
        if (a + n > kUpSize)
        {
            glBufferData(GL_COPY_WRITE_BUFFER, kUpSize, nullptr, GL_STREAM_DRAW);     // orphan
            a = 0;
        }
        if (n > kUpSize) return ~0u;
        glBufferSubData(GL_COPY_WRITE_BUFFER, a, n, data);
        off = a + n;
        return a;
    }

    // ---- eye-adaptation chain throttle (FNV_LUM_EVERY=<n>, Skyrim) -------------------------------------------------
    // Skyrim averages the scene's brightness with a chain of tiny passes after the bloom downsample (at 320x240:
    // 80x60 -> 20x15 -> 5x4 -> 2x1 -> 1x1; pixel shaders 88a75404 then eab1cb0f x3 by the game's bytecode hashes). The
    // 1x1 result is read by the bright pass and the composite and never blended with an older value, so between
    // updates the last one stands. Each target switch submits a render pass on Mali (~0.12-0.2 ms of the H700's
    // renderer thread per switch, FNV_CLEAR_LOG). With n > 1 the chain's draws and its targets' clears run on every
    // nth frame only (brightness adapts up to n-1 frames later); the targets are learned from the draws that use those
    // shaders. Other games' shaders do not match: no effect there.
    const uint32_t lum_every = getenv("FNV_LUM_EVERY") ? (uint32_t)atoi(getenv("FNV_LUM_EVERY")) : 1;
    std::unordered_map<uint32_t, bool> lum_ps;        // pixel shader id -> one of the chain's shaders
    std::unordered_set<uint32_t> lum_targets;         // render targets those shaders draw into
    uint64_t lum_skipped = 0;
    bool lum_shader(uint32_t id)
    {
        auto f = lum_ps.find(id);
        if (f != lum_ps.end()) return f->second;
        auto sh = shaders.find(id);
        const bool m = sh != shaders.end() && (sh->second->sha.compare(0, 8, "88a75404") == 0 || sh->second->sha.compare(0, 8, "eab1cb0f") == 0);
        lum_ps[id] = m;
        return m;
    }
    bool lum_off_frame() const { return lum_every > 1 && frames % lum_every != 0; }

    std::map<uint32_t, uint32_t> od_draws;           // FNV_GFX_DEBUG 16384: draws per target this frame
    uint32_t od_frame = ~0u;
    void draw(uint32_t op, const uint32_t* w, uint32_t bytes)
    {
        if ((debug_mode & 16384) && map_id(rt[0].id) == kWorldBB && od_frame != frames && od_draws.size() > 1)
        {   // the first draw into the back buffer's stand-in (the tone-map pass): the HDR world target is complete now
            od_frame = frames;
            od_report();
        }
        if (debug_mode & 16384) { ++od_draws[rt[0].id]; if (!(rs[RS_COLORWRITEENABLE] & 15)) ++od_draws[0x80000000u | rt[0].id]; if (rt[1].id) ++od_draws[0x40000000u | rt[0].id]; }
        mattr::Scope mattr_scope(mattr::DRAW);
        if (occ_log && occ_try_logged < 40 && open_queries() > 0)
        {
            ++occ_try_logged;
            glog("[gfx] occlusion draw attempt: frame %u vs %u ps %u fvf %x decl %u op %u target %u\n", frames, vs, ps, fvf, decl, op, rt[0].id);
        }
        if (!vs || !ps) { ++skipped_ff; return; }
        if (lum_every > 1 && lum_shader(ps))
        {
            if (lum_off_frame()) { ++lum_skipped; return; }
            lum_targets.insert(rt[0].id);
        }
        {   // FNV_SKIP_PS=<sha prefix>,... (diagnostics): draws whose pixel shader's hash starts so (the trace's "ps N/<sha>") skipped
            static const std::vector<std::string> skip_ps = [] { std::vector<std::string> v; const char* e = getenv("FNV_SKIP_PS");
                std::string a = e ? e : ""; size_t i = 0;
                while (i < a.size()) { size_t c = a.find(',', i); v.push_back(a.substr(i, c == std::string::npos ? std::string::npos : c - i)); i = c == std::string::npos ? a.size() : c + 1; }
                return v; }();
            if (!skip_ps.empty())
            {
                auto sh = shaders.find(ps);
                if (sh != shaders.end()) for (const auto& pre : skip_ps) if (!pre.empty() && sh->second->sha.compare(0, pre.size(), pre) == 0) return;
            }
        }
        bool alpha_test = rs[RS_ALPHATESTENABLE] && rs[RS_ALPHAFUNC] != 8;
        const bool counting = occ_count && open_queries() > 0;
        int drop = 0;
        if (blend_drop && !counting)
        {
            const bool has_depth = ds != 0;
            drop = blend_drop_mode(rs[RS_ALPHABLENDENABLE], has_depth && rs[RS_ZWRITEENABLE], has_depth && rs[RS_STENCILENABLE],
                                   rs[RS_SEPARATEALPHABLENDENABLE], rs[RS_SRCBLEND], rs[RS_DESTBLEND], rs[RS_BLENDOP],
                                   rs[RS_COLORWRITEENABLE]);
            if (drop) ++drop_draws;
        }
        Program* pr = program(vs, ps, alpha_test, counting, drop);
        if (!pr->ok) { if (pr->pending) ++skipped_pending; else ++skipped_prog; return; }
        uint32_t tw, th;
        if (!bind_targets(&tw, &th)) { ++skipped_other; return; }
        if (counting && cur_sx > 0 && cur_sy > 0)       // the first draw of each open query fixes its scale
            for (int i = 0; i < occ_lanes; ++i)
                if (lanes[i].id >= 0 && lanes[i].scale == 0) lanes[i].scale = 1.f / (cur_sx * cur_sy);
        if (counting && occ_log && occ_draw_logged < 40)
        {
            ++occ_draw_logged;
            glog("[gfx] occlusion draw (%d open): frame %u target %u %ux%u z %u func %u write %u colormask %x vs %u ps %u op %u prims %u\n",
                 open_queries(), frames, rt[0].id, tw, th, rs[RS_ZENABLE], rs[RS_ZFUNC], rs[RS_ZWRITEENABLE], rs[RS_COLORWRITEENABLE], vs, ps,
                 op, w[op == OP_DRAW ? 2 : 5]);
        }
        const std::vector<Elem>* el = elements();
        if (!el) { ++skipped_other; return; }

        uint32_t prim = w[0], count = 0, start = 0, base = 0, rmin = 0, rmax = 0;   // rmin/rmax: index range (D3D MinIndex/NumVertices)
        bool indexed = false, up = false, up_idx32 = false;
        uint32_t up_vofs = 0, up_iofs = 0, up_stride = 0;
        const uint8_t* data = (const uint8_t*)w;
        if (op == OP_DRAW) { start = w[1]; count = prim_count_to_vertices(prim, w[2]); }
        else if (op == OP_DRAW_INDEXED)
        {
            base = w[1]; start = w[4]; count = prim_count_to_vertices(prim, w[5]); indexed = true;
            rmin = w[2]; rmax = w[3] ? w[2] + w[3] - 1 : 0;
        }
        else if (op == OP_DRAW_UP)
        {
            count = prim_count_to_vertices(prim, w[1]); up_stride = w[2];
            uint32_t vb = w[3];
            if (16 + vb > bytes) return;
            up_vofs = up_put(up_vb, up_vb_off, data + 16, vb);
            up = true;
        }
        else
        {
            count = prim_count_to_vertices(prim, w[3]); up_idx32 = w[4] != 0; up_stride = w[5];
            rmin = w[1]; rmax = w[2] ? w[1] + w[2] - 1 : 0;
            uint32_t ib = w[6], vb = w[7], vstart = 32 + ((ib + 3) & ~3u);
            if (vstart + vb > bytes) return;
            up_iofs = up_put(up_ib, up_ib_off, data + 32, ib);
            up_vofs = up_put(up_vb, up_vb_off, data + vstart, vb);
            up = indexed = true;
        }
        if (!count || up_vofs == ~0u || up_iofs == ~0u) return;

        if (cur_prog != pr->prog) { glUseProgram(pr->prog); cur_prog = pr->prog; }
        upload_constants(pr);
        float aref = (rs[RS_ALPHAREF] & 255) / 255.f;
        int afunc = rs[RS_ALPHATESTENABLE] ? (int)rs[RS_ALPHAFUNC] : 8;
        if (pr->afunc >= 0 && pr->afunc_val != afunc) { glUniform1i(pr->afunc, afunc); pr->afunc_val = afunc; }
        if (pr->aref >= 0 && pr->aref_val != aref) { glUniform1f(pr->aref, aref); pr->aref_val = aref; }
        if (pr->tint >= 0 && pr->tint_val != dbg_tint)
        {
            glUniform4f(pr->tint, (dbg_tint & 0xff) / 255.f, ((dbg_tint >> 8) & 0xff) / 255.f, ((dbg_tint >> 16) & 0xff) / 255.f,
                        (dbg_tint >> 24) / 255.f);
            pr->tint_val = dbg_tint;
        }
        if (pr->hpx >= 0)   // Skyrim: half a pixel (gfx_d3dbc.cpp) of the viewport this draw will use: apply_states sets it
        {                   // only below, and gs.vp still held the previous draw's (2026-12-23: after the 1x1 luminance step
                            // the bloom bright pass was shifted by half its target -- the sky drawn as a box at the bottom right)
            int32_t vp[4] = {viewport[0], viewport[1], viewport[2], viewport[3]};
            if (cur_sx != 1.f || cur_sy != 1.f) scale_rect(vp, true);
            if (vp[2] > 0 && vp[3] > 0 && (pr->hpx_val[0] != 1.f / vp[2] || pr->hpx_val[1] != 1.f / vp[3]))
            {
                pr->hpx_val[0] = 1.f / vp[2]; pr->hpx_val[1] = 1.f / vp[3];
                glUniform2f(pr->hpx, pr->hpx_val[0], pr->hpx_val[1]);
            }
        }
        if (pr->fcs >= 0 && (pr->fcs_val[0] != 1.f / cur_sx || pr->fcs_val[1] != 1.f / cur_sy))
        {                                   // vPos in the target's D3D pixels (scaled world targets)
            pr->fcs_val[0] = 1.f / cur_sx; pr->fcs_val[1] = 1.f / cur_sy;
            glUniform2f(pr->fcs, pr->fcs_val[0], pr->fcs_val[1]);
        }

        // textures
        for (int pass = 0; pass < 2; ++pass)
        {
            const D3dShaderInfo& info = pass ? pr->ps->info : pr->vs->info;
            for (auto& s : info.samplers)
            {
                int stage = pass ? s.reg : 16 + s.reg, unit = pass ? s.reg : 16 + s.reg;
                if (unit >= max_units || stage >= 20) continue;
                GLenum want = s.type == 3 ? GL_TEXTURE_CUBE_MAP : s.type == 4 ? GL_TEXTURE_3D : GL_TEXTURE_2D;
                GLuint g = want == GL_TEXTURE_CUBE_MAP ? dummycube : want == GL_TEXTURE_3D ? dummy3d : dummy2d;
                bool depth = false;
                auto it = tex.find(stage_tex[stage]);
                if (it != tex.end() && it->second->gl && it->second->target == want)
                {
                    bool bound = false;
                    for (auto& r : rt) bound |= r.id == it->first;
                    bound |= ds == it->first;
                    if (!bound) { g = it->second->gl; depth = it->second->f.depth || (it->second->f.type == GL_FLOAT && !g_float_linear); }   // nearest only
                    texstream::State& st = it->second->st;
                    if (st.pk)
                    {
                        st.last_used = frames;
                        st.note(tex_need, frames, bud.set.min_age);
                        if (!st.asked && !st.in_flight && st.res > st.target()) { st.asked = true; stream_asks.push_back(it->first); }
                    }
                }
                if (!(gfx_exp & 2) || !unit_tex[unit]) bind_unit(unit, want, g);
                GLuint smp = sampler_for(stage, depth);
                if (unit_smp[unit] != smp) { glBindSampler(unit, smp); unit_smp[unit] = smp; }
            }
        }

        apply_states(tw, th);

        // vertex attributes
        int used = 0, bgra = 0;
        bool instanced = (streams[0].freq & 0x40000000u) != 0;
        uint32_t instances = instanced ? (streams[0].freq & 0xffff ? streams[0].freq & 0xffff : 1) : 1;
        for (auto& in : pr->vs->info.inputs)
        {
            const Elem* e = nullptr;
            for (auto& x : *el) if (x.usage == (uint32_t)in.usage && x.index == (uint32_t)in.index) { e = &x; break; }
            if (!e || in.reg >= 16)
            {
                if (in.reg < 16) glVertexAttrib4f(in.reg, 0, 0, 0, 1);
                continue;
            }
            GLint size; GLenum type; GLboolean norm; uint32_t eb; bool isbgra;
            decl_type(e->type, &size, &type, &norm, &eb, &isbgra);
            GLuint buf;
            uint32_t offset, stride;
            if (up && e->stream == 0) { buf = up_vb; offset = up_vofs + e->offset; stride = up_stride; }
            else
            {
                const Stream& st = streams[e->stream & 15];
                auto b = bufs.find(st.id);
                if (b == bufs.end()) { ++skipped_other; return; }
                buf = b->second->gl;
                stride = st.stride;
                offset = b->second->base + st.offset + e->offset + (indexed && !up ? base * stride : 0);
            }
            uint32_t div = instanced && (streams[e->stream & 15].freq & 0x80000000u) ? 1 : 0;
            Attr& ac = attr[in.reg];
            if (attr_cache && ac.valid && ac.buf == buf && ac.size == size && ac.type == type && ac.norm == norm &&
                ac.stride == stride && ac.offset == offset && ac.div == div)
                ++st_attr_skip;
            else
            {
                glBindBuffer(GL_ARRAY_BUFFER, buf);
                glVertexAttribPointer(in.reg, size, type, norm, stride, (const void*)(uintptr_t)offset);
                if (!ac.valid || ac.div != div) glVertexAttribDivisor(in.reg, div);
                ac = Attr{buf, size, type, norm, stride, offset, div, true};
                ++st_attr_set;
            }
            used |= 1 << in.reg;
            if (isbgra) bgra |= 1 << in.reg;
            if (vs >= 960 && getenv("FNV_IS_VERT") && type == GL_FLOAT)
            {
                static int isv_seen = 0;
                if (isv_seen++ < 8)
                {
                    float vals[16] = {};
                    glBindBuffer(GL_ARRAY_BUFFER, buf);
                    if (float* mp = (float*)glMapBufferRange(GL_ARRAY_BUFFER, offset, sizeof vals, GL_MAP_READ_BIT))
                    {
                        memcpy(vals, mp, sizeof vals);
                        glUnmapBuffer(GL_ARRAY_BUFFER);
                    }
                    glog("[isv] rt %u vs %u reg %u size %d stride %u off %u v0 %.5f %.5f %.5f %.5f v1 %.5f %.5f %.5f %.5f\n",
                         rt[0].id, vs, in.reg, size, stride, offset, vals[0], vals[1], vals[2], vals[3], vals[4], vals[5], vals[6], vals[7]);
                }
            }
        }
        for (int a = 0; a < 16; ++a)
        {
            bool want = (used >> a) & 1, have = (enabled_attribs >> a) & 1;
            if (want && !have) glEnableVertexAttribArray(a);
            if (!want && have) glDisableVertexAttribArray(a);
        }
        enabled_attribs = used;
        if (pr->bgra >= 0 && pr->bgra_val != bgra) { glUniform1i(pr->bgra, bgra); pr->bgra_val = bgra; }

        GLenum mode = prim_mode(prim);
        if (debug_mode & 64) { ++draws; return; }       // FNV_GFX_DEBUG 64: everything but the draw call itself
        // 8192: the first half of every triangle list / strip only (same draws and state): what triangle count costs,
        // the most mesh decimation could save
        if (debug_mode & 8192)
        {
            if (mode == GL_TRIANGLES && count >= 6) count = count / 6 * 3;
            else if (mode == GL_TRIANGLE_STRIP && count >= 6) count /= 2;
        }
        if (debug_mode & 32) glEnable(GL_RASTERIZER_DISCARD);   // 32: vertex work only
        // 2048: every draw of frame FNV_GFX_DEBUG_FRAME in an occlusion query; present() reports the draws (and their
        // indices) that produced no visible sample: what occlusion culling could save, at least (draw order, not the
        // final depth)
        GLuint oq = 0;
        if ((debug_mode & 2048) && frames == dbg_frame) { glGenQueries(1, &oq); glBeginQuery(GL_ANY_SAMPLES_PASSED, oq); }
        if (op == OP_DRAW_INDEXED_UP)
        {
            if (cur_ebo != up_ib || !attr_cache) { glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, up_ib); cur_ebo = up_ib; }
            if (rmax >= rmin && rmax && use_range)
                glDrawRangeElements(mode, rmin, rmax, count, up_idx32 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT, (const void*)(uintptr_t)up_iofs);
            else glDrawElements(mode, count, up_idx32 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT, (const void*)(uintptr_t)up_iofs);
        }
        else if (indexed)
        {
            auto ib = bufs.find(indices);
            if (ib == bufs.end()) { if (oq) { glEndQuery(GL_ANY_SAMPLES_PASSED); glDeleteQueries(1, &oq); } ++skipped_other; return; }
            if (cur_ebo != ib->second->gl || !attr_cache) { glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ib->second->gl); cur_ebo = ib->second->gl; }
            uint32_t isz = ib->second->kind == 2 ? 4 : 2;
            GLenum it = isz == 4 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT;
            const uintptr_t io = ib->second->base + start * isz;
            if (instances > 1) glDrawElementsInstanced(mode, count, it, (const void*)io, instances);
            else if (rmax >= rmin && rmax && use_range) glDrawRangeElements(mode, rmin, rmax, count, it, (const void*)io);
            else glDrawElements(mode, count, it, (const void*)io);
        }
        else if (instances > 1) glDrawArraysInstanced(mode, start, count, instances);
        else glDrawArrays(mode, start, count);
        if (oq) { glEndQuery(GL_ANY_SAMPLES_PASSED); occ_q.push_back({oq, count * (instances ? instances : 1), rt[0].id, rs[RS_ALPHABLENDENABLE] != 0}); }
        ++draws;
        if (g_pal_occlusion && ds) ++ds_draws[ds];
        dbg_last_count = count; dbg_last_instances = instances;
        static const bool finish = getenv("FNV_GFX_FINISH") != nullptr;   // diagnosis: each draw's own GPU time
        if (finish) glFinish();
        if (debug_mode && frames == dbg_frame) { auto& c = dbg_targets[rt[0].id]; c.first++; c.second = tw * 10000 + th; dbg_prims[rt[0].id] += count; }
        static const int is_lo = getenv("FNV_IS_LOG") ? atoi(getenv("FNV_IS_LOG")) : -1;
        bool bloom_tx = false;
        for (int u = 0; u < 4 && !bloom_tx; ++u) if (stage_tex[u] >= 1125 && stage_tex[u] <= 1130) bloom_tx = true;
        if (is_lo >= 0 && (bloom_tx || (rt[0].id != 1 && vs >= 960)))
        {
            auto islt = tex.find(map_id(rt[0].id));
            glog("[isl] draw %u: rt %u d3d %ux%u gl %ux%u vp %d,%d %dx%d vs %u ps %u tx %u %u %u %u "
                 "vc0 %.5f %.5f %.5f %.5f vc1 %.5f %.5f %.5f %.5f vc2 %.5f %.5f %.5f %.5f vc3 %.5f %.5f %.5f %.5f | "
                 "pc0 %.5f %.5f %.5f %.5f pc1 %.5f %.5f %.5f %.5f pc2 %.5f %.5f %.5f %.5f pc3 %.5f %.5f %.5f %.5f "
                 "pc4 %.5f %.5f %.5f %.5f pc5 %.5f %.5f %.5f %.5f pc6 %.5f %.5f %.5f %.5f pc7 %.5f %.5f %.5f %.5f "
                 "pc8 %.5f %.5f %.5f %.5f pc9 %.5f %.5f %.5f %.5f pc10 %.5f %.5f %.5f %.5f pc11 %.5f %.5f %.5f %.5f "
                 "pc12 %.5f %.5f %.5f %.5f pc13 %.5f %.5f %.5f %.5f pc14 %.5f %.5f %.5f %.5f pc15 %.5f %.5f %.5f %.5f "
                 "pc16 %.5f %.5f %.5f %.5f pc17 %.5f %.5f %.5f %.5f\n",
                 draws, rt[0].id, islt != tex.end() ? islt->second->w : 0, islt != tex.end() ? islt->second->h : 0,
                 tw, th, viewport[0], viewport[1], viewport[2], viewport[3], vs, ps,
                 stage_tex[0], stage_tex[1], stage_tex[2], stage_tex[3],
                 vsc[0], vsc[1], vsc[2], vsc[3], vsc[4], vsc[5], vsc[6], vsc[7], vsc[8], vsc[9], vsc[10], vsc[11],
                 vsc[12], vsc[13], vsc[14], vsc[15],
                 psc[0], psc[1], psc[2], psc[3], psc[4], psc[5], psc[6], psc[7], psc[8], psc[9], psc[10], psc[11],
                 psc[12], psc[13], psc[14], psc[15], psc[16], psc[17], psc[18], psc[19], psc[20], psc[21], psc[22], psc[23],
                 psc[24], psc[25], psc[26], psc[27], psc[28], psc[29], psc[30], psc[31], psc[32], psc[33], psc[34], psc[35],
                 psc[36], psc[37], psc[38], psc[39], psc[40], psc[41], psc[42], psc[43], psc[44], psc[45], psc[46], psc[47],
                 psc[48], psc[49], psc[50], psc[51], psc[52], psc[53], psc[54], psc[55], psc[56], psc[57], psc[58], psc[59],
                 psc[60], psc[61], psc[62], psc[63], psc[64], psc[65], psc[66], psc[67], psc[68], psc[69], psc[70], psc[71]);
        }
        if ((debug_mode & 1) && frames == dbg_frame && (rt[0].id == 1 || draws <= 3))
            glog("[gfx] draw %u: op %u prim %u count %u rt %u/%u ds %u target %ux%u vp %d,%d %dx%d z %.2f-%.2f cmask %u blend %u vs %u ps %u\n",
                 draws, op, prim, count, rt[0].id, rt[1].id, ds, tw, th, viewport[0], viewport[1], viewport[2], viewport[3],
                 zmin, zmax, rs[RS_COLORWRITEENABLE], rs[RS_ALPHABLENDENABLE], vs, ps);
    }

    // re-send the registers [first, last] that differ from what the program holds (all of them the first time)
    void send_consts(GLint loc, int n, const float* src, std::vector<float>& shadow, bool seq)
    {
        if (!const_diff || !seq || shadow.size() != (size_t)n * 4)
        {
            glUniform4fv(loc, n, src);
            shadow.assign(src, src + n * 4);
            st_const_regs += n; ++st_const_full;
            return;
        }
        const uint32_t* a = (const uint32_t*)src; const uint32_t* b = (const uint32_t*)shadow.data();
        int first = -1, last = -1;
        for (int r = 0; r < n; ++r)
        {
            const uint32_t* x = a + r * 4; const uint32_t* y = b + r * 4;
            if (x[0] != y[0] || x[1] != y[1] || x[2] != y[2] || x[3] != y[3]) { if (first < 0) first = r; last = r; }
        }
        if (first < 0 || (gfx_exp & 1)) return;
        glUniform4fv(loc + first, last - first + 1, src + first * 4);
        memcpy(shadow.data() + first * 4, src + first * 4, (last - first + 1) * 16);
        st_const_regs += last - first + 1;
    }

    void upload_constants(Program* pr)
    {
        // only the registers each stage declares (highest used + 1); re-sent when the game changed any since
        int vn = pr->vs->info.const_count, pn = pr->ps->info.const_count;
        if (pr->vc >= 0 && vn && pr->vver != vver) { send_consts(pr->vc, vn, vsc, pr->vshadow, pr->vc_seq); pr->vver = vver; }
        if (pr->pc >= 0 && pn && pr->pver != pver) { send_consts(pr->pc, pn, psc, pr->pshadow, pr->pc_seq); pr->pver = pver; }
        if (pr->vci >= 0 && pr->viver != viver) { glUniform4iv(pr->vci, 16, vsi); pr->viver = viver; }
        if (pr->pci >= 0 && pr->piver != piver) { glUniform4iv(pr->pci, 16, psi); pr->piver = piver; }
        if (pr->vcb >= 0 && pr->vbver != vbver) { glUniform1iv(pr->vcb, 16, vsb); pr->vbver = vbver; }
        if (pr->pcb >= 0 && pr->pbver != pbver) { glUniform1iv(pr->pcb, 16, psb); pr->pbver = pbver; }
    }

    // ---- clears, copies -------------------------------------------------------------------------------------------
    // FNV_CLEAR_LOG=1: CPU time of each clear, split into binding its target (a render-pass switch: the driver may flush
    // the previous pass or wait for the GPU to finish with this one) and glClear itself, per target size and flags, every
    // 300 frames (the inn's opstat put "clear" at 17 ms a frame on the H700 for ~15 whole-target clears)
    struct ClearStat { double bind = 0, clr = 0; uint32_t n = 0; };
    std::map<uint64_t, ClearStat> clear_stats;
    uint32_t clear_last = 0;
    void clear_report()
    {
        static const bool on = getenv("FNV_CLEAR_LOG") && atoi(getenv("FNV_CLEAR_LOG"));
        if (!on || frames - clear_last < 300) return;
        const uint32_t nf = frames - clear_last; clear_last = frames;
        std::vector<std::pair<uint64_t, ClearStat>> v(clear_stats.begin(), clear_stats.end());
        std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second.bind + a.second.clr > b.second.bind + b.second.clr; });
        std::string m = "[gfx] clears per frame (target WxH flags: count, bind ms + clear ms):";
        for (size_t i = 0; i < v.size() && i < 12; ++i)
        {
            char b[96];
            snprintf(b, sizeof b, " %ux%u f%x: %.1f, %.2f + %.2f;", (uint32_t)(v[i].first >> 40), (uint32_t)(v[i].first >> 16) & 0xffffff,
                     (uint32_t)v[i].first & 0xffff, (double)v[i].second.n / nf, v[i].second.bind / nf, v[i].second.clr / nf);
            m += b;
        }
        m += "\n"; glog("%s", m.c_str());
        clear_stats.clear();
    }
    void clear(const uint32_t* w)
    {
        static const bool clog = getenv("FNV_CLEAR_LOG") && atoi(getenv("FNV_CLEAR_LOG"));
        if (lum_off_frame() && lum_targets.count(rt[0].id)) return;   // FNV_LUM_EVERY: the chain's targets between updates
        const double c0 = clog ? gfx_now_ms() : 0.0;
        uint32_t tw, th;
        if (!bind_targets(&tw, &th)) return;
        const double c1 = clog ? gfx_now_ms() : 0.0;
        uint32_t flags = w[0], color = w[1];
        GLbitfield mask = 0;
        if (flags & 1)
        {
            mask |= GL_COLOR_BUFFER_BIT;
            if (debug_mode & 16384) color = 0;            // overdraw count: counts start from 0
            glClearColor(((color >> 16) & 255) / 255.f, ((color >> 8) & 255) / 255.f, (color & 255) / 255.f, (color >> 24) / 255.f);
            if (gs.cmask != 15) { glColorMask(1, 1, 1, 1); gs.cmask = 15; }
        }
        if ((flags & 2) && ds)
        {
            mask |= GL_DEPTH_BUFFER_BIT;
            glClearDepthf(fl(w[2]));
            if (gs.depth_write != 1) { glDepthMask(GL_TRUE); gs.depth_write = 1; }
        }
        if ((flags & 4) && ds)
        {
            mask |= GL_STENCIL_BUFFER_BIT;
            glClearStencil((GLint)(w[3] & 255));
            glStencilMask(0xff);
            gs.st_valid = false;
        }
        if (!mask) return;
        // D3D clears the viewport rectangle (and the scissor rectangle when scissoring is on)
        int32_t x = viewport[0], y = viewport[1], cw = viewport[2], ch = viewport[3];
        if (rs[RS_SCISSORTESTENABLE])
        {
            int32_t x1 = x + cw, y1 = y + ch;
            if (scissor[0] > x) x = scissor[0];
            if (scissor[1] > y) y = scissor[1];
            if (scissor[2] < x1) x1 = scissor[2];
            if (scissor[3] < y1) y1 = scissor[3];
            cw = x1 > x ? x1 - x : 0; ch = y1 > y ? y1 - y : 0;
        }
        int32_t r[4] = {x, y, cw, ch};
        if (cur_sx != 1.f || cur_sy != 1.f) scale_rect(r, true);
        // a clear of the whole target with the scissor test off: a tiler's fast clear at the start of a pass (its tiles
        // start from the clear value), where a scissored one may be taken as partial (the old contents loaded first).
        // FNV_CLEAR_FULL=0: always scissored, as before.
        static const bool full_ok = !(getenv("FNV_CLEAR_FULL") && !atoi(getenv("FNV_CLEAR_FULL")));
        const bool full = full_ok && r[0] <= 0 && r[1] <= 0 && r[0] + r[2] >= (int32_t)tw && r[1] + r[3] >= (int32_t)th;
        if (full) set_enable(GL_SCISSOR_TEST, 0, gs.scissor);
        else
        {
            set_enable(GL_SCISSOR_TEST, 1, gs.scissor);
            if (memcmp(r, gs.sc, sizeof r)) { glScissor(r[0], r[1], r[2], r[3]); memcpy(gs.sc, r, sizeof r); }   // the scaled rectangle
        }
        glClear(mask);
        if (clog)
        {
            ClearStat& st = clear_stats[((uint64_t)tw << 40) | ((uint64_t)th << 16) | (flags & 0xffff)];
            const double c2 = gfx_now_ms();
            st.bind += c1 - c0; st.clr += c2 - c1; ++st.n;
        }
    }

    void attach(GLenum fb_target, Tex* t, uint32_t face, uint32_t level)
    {
        GLenum tgt = t->kind == 1 ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + face : GL_TEXTURE_2D;
        GLenum att = t->f.depth ? GL_DEPTH_STENCIL_ATTACHMENT : GL_COLOR_ATTACHMENT0;
        glFramebufferTexture2D(fb_target, att, tgt, t->gl, level);
    }

    void stretch(const uint32_t* w)
    {
        if (debug_mode && frames == dbg_frame) glog("[gfx] stretch %u -> %u (filter %u)\n", w[0], w[7], w[14]);
        auto s = tex.find(map_id(w[0])), d = tex.find(map_id(w[7]));
        if (s == tex.end() || d == tex.end() || !s->second->gl || !d->second->gl) return;
        Tex* st = s->second.get(); Tex* dt = d->second.get();
        if (st->f.depth != dt->f.depth) return;
        uint32_t sl = w[2], dl = w[9];
        int32_t sw = (int32_t)(st->gw >> sl ? st->gw >> sl : 1), sh = (int32_t)(st->gh >> sl ? st->gh >> sl : 1);
        int32_t dw = (int32_t)(dt->gw >> dl ? dt->gw >> dl : 1), dh = (int32_t)(dt->gh >> dl ? dt->gh >> dl : 1);
        int32_t sr[4] = {0, 0, sw, sh}, dr[4] = {0, 0, dw, dh};
        if ((int32_t)w[5] != -1 && w[5]) { sr[0] = w[3]; sr[1] = w[4]; sr[2] = w[5]; sr[3] = w[6]; scale_tex_rect(st, sr); }
        if ((int32_t)w[12] != -1 && w[12]) { dr[0] = w[10]; dr[1] = w[11]; dr[2] = w[12]; dr[3] = w[13]; scale_tex_rect(dt, dr); }
        glBindFramebuffer(GL_READ_FRAMEBUFFER, read_fbo);
        attach(GL_READ_FRAMEBUFFER, st, w[1], sl);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw_fbo);
        attach(GL_DRAW_FRAMEBUFFER, dt, w[8], dl);
        set_enable(GL_SCISSOR_TEST, 0, gs.scissor);
        bool depth = st->f.depth;
        glBlitFramebuffer(sr[0], sr[1], sr[2], sr[3], dr[0], dr[1], dr[2], dr[3], depth ? GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT : GL_COLOR_BUFFER_BIT,
                          depth || w[14] == 1 ? GL_NEAREST : GL_LINEAR);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        cur_fbo = ~0u;
    }

    void color_fill(const uint32_t* w)
    {
        auto it = tex.find(map_id(w[0]));
        if (it == tex.end() || !it->second->gl || it->second->f.depth) return;
        Tex* t = it->second.get();
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw_fbo);
        attach(GL_DRAW_FRAMEBUFFER, t, w[1], w[2]);
        int32_t l = (int32_t)w[3], tp = (int32_t)w[4], r = (int32_t)w[5], b = (int32_t)w[6];
        if (l == -1 && r == -1) { l = 0; tp = 0; r = (int32_t)t->gw; b = (int32_t)t->gh; }
        else { int32_t q[4] = {l, tp, r, b}; scale_tex_rect(t, q); l = q[0]; tp = q[1]; r = q[2]; b = q[3]; }
        set_enable(GL_SCISSOR_TEST, 1, gs.scissor);
        glScissor(l, tp, r - l, b - tp);
        gs.sc[0] = -1;
        if (gs.cmask != 15) { glColorMask(1, 1, 1, 1); gs.cmask = 15; }
        uint32_t c = w[7];
        glClearColor(((c >> 16) & 255) / 255.f, ((c >> 8) & 255) / 255.f, (c & 255) / 255.f, (c >> 24) / 255.f);
        glClear(GL_COLOR_BUFFER_BIT);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        cur_fbo = ~0u;
    }

    // rect: x, y, w, h (or l, t, r, b: the same scaling) in the bound target's D3D pixels -> GL pixels
    void scale_rect(int32_t* r, bool) const
    {
        for (int i = 0; i < 4; ++i) r[i] = (int32_t)((float)r[i] * (i & 1 ? cur_sy : cur_sx) + 0.5f);
    }
    void scale_tex_rect(const Tex* t, int32_t* r) const
    {
        if (!t->w || !t->h || t->chained || (t->gw == t->w >> t->skip && t->gh == t->h >> t->skip)) return;
        const float sx = (float)t->gw / t->w, sy = (float)t->gh / t->h;
        for (int i = 0; i < 4; ++i) r[i] = (int32_t)((float)r[i] * (i & 1 ? sy : sx) + 0.5f);
    }
    // OP_UI_BEGIN: the world is done; upscale it into the native back buffer, the interface draws there
    void ui_begin()
    {
        if (!world_w || ui_phase) return;
        upscale_world();
        ui_phase = true;
        ui_depth_clear = true;
        ++st_ui_begin;
    }
    // Settings > Display "Anti-aliasing" (fnv_fxaa(), default FXAA): the world -> native upscale as one full-screen pass with FXAA (the compact 9-tap variant with
    // an edge-contrast early-out, so flat texture detail is left alone); the interface drawn after it stays sharp.
    GLuint fx_prog = 0, fx_vao = 0, fx_smp = 0;
    GLint fx_rcp = -1;
    bool fx_failed = false;
    bool fx_init()
    {
        static const char* vsrc = "#version 300 es\nvoid main() { gl_Position = vec4(float(gl_VertexID == 1) * 4.0 - 1.0, "
                                  "float(gl_VertexID == 2) * 4.0 - 1.0, 0.0, 1.0); }\n";
        static const char* fsrc =
            "#version 300 es\nprecision mediump float;\nuniform mediump sampler2D t;\nuniform highp vec4 r; // xy 1/src size, zw 1/dst size\n"
            "out vec4 o;\n"
            "void main() {\n"
            "  highp vec2 uv = gl_FragCoord.xy * r.zw; highp vec2 p = r.xy;\n"
            "  vec3 M = texture(t, uv).rgb;\n"
            "  vec3 L = vec3(0.299, 0.587, 0.114);\n"
            "  float nw = dot(texture(t, uv + vec2(-p.x, -p.y)).rgb, L), ne = dot(texture(t, uv + vec2(p.x, -p.y)).rgb, L);\n"
            "  float sw = dot(texture(t, uv + vec2(-p.x, p.y)).rgb, L), se = dot(texture(t, uv + vec2(p.x, p.y)).rgb, L);\n"
            "  float m = dot(M, L);\n"
            "  float lo = min(m, min(min(nw, ne), min(sw, se))), hi = max(m, max(max(nw, ne), max(sw, se)));\n"
            "  if (hi - lo < max(0.0312, hi * 0.125)) { o = vec4(M, 1.0); return; }\n"
            "  vec2 dir = vec2(-((nw + ne) - (sw + se)), (nw + sw) - (ne + se));\n"
            "  float red = max((nw + ne + sw + se) * 0.03125, 0.0078125);\n"
            "  float rcpmin = 1.0 / (min(abs(dir.x), abs(dir.y)) + red);\n"
            "  highp vec2 d = clamp(dir * rcpmin, vec2(-8.0), vec2(8.0)) * p;\n"
            "  vec3 a = 0.5 * (texture(t, uv + d * (1.0 / 3.0 - 0.5)).rgb + texture(t, uv + d * (2.0 / 3.0 - 0.5)).rgb);\n"
            "  vec3 b = a * 0.5 + 0.25 * (texture(t, uv - d * 0.5).rgb + texture(t, uv + d * 0.5).rgb);\n"
            "  float lb = dot(b, L);\n"
            "  o = vec4((lb < lo || lb > hi) ? a : b, 1.0);\n}\n";
        GLuint vs = compile(GL_VERTEX_SHADER, vsrc), fs = compile(GL_FRAGMENT_SHADER, fsrc);
        if (!vs || !fs) return false;
        fx_prog = glCreateProgram();
        glAttachShader(fx_prog, vs); glAttachShader(fx_prog, fs);
        glLinkProgram(fx_prog);
        glDeleteShader(vs); glDeleteShader(fs);
        GLint ok = 0;
        glGetProgramiv(fx_prog, GL_LINK_STATUS, &ok);
        if (!ok) { glog("[gfx] FXAA: program failed to link\n"); glDeleteProgram(fx_prog); fx_prog = 0; return false; }
        glUseProgram(fx_prog);
        glUniform1i(glGetUniformLocation(fx_prog, "t"), 0);
        fx_rcp = glGetUniformLocation(fx_prog, "r");
        cur_prog = fx_prog;
        glGenVertexArrays(1, &fx_vao);
        glGenSamplers(1, &fx_smp);
        glSamplerParameteri(fx_smp, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glSamplerParameteri(fx_smp, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glSamplerParameteri(fx_smp, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glSamplerParameteri(fx_smp, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glog("[gfx] FXAA on the world upscale\n");
        return true;
    }
    bool fx_upscale(const Tex& st, const Tex& dt)
    {
        if (fx_failed) return false;
        if (!fx_prog && !fx_init()) { fx_failed = true; return false; }
        glBindFramebuffer(GL_FRAMEBUFFER, draw_fbo);
        attach(GL_FRAMEBUFFER, const_cast<Tex*>(&dt), 0, 0);
        cur_fbo = ~0u;
        glViewport(0, 0, (GLint)dt.gw, (GLint)dt.gh);
        gs.vp[0] = -1;
        set_enable(GL_DEPTH_TEST, 0, gs.depth_test);
        set_enable(GL_BLEND, 0, gs.blend);
        set_enable(GL_SCISSOR_TEST, 0, gs.scissor);
        set_enable(GL_CULL_FACE, 0, gs.cull);
        set_enable(GL_STENCIL_TEST, 0, gs.stencil);
        if (gs.cmask != 15) { glColorMask(1, 1, 1, 1); gs.cmask = 15; }
        glUseProgram(fx_prog);
        cur_prog = fx_prog;
        glUniform4f(fx_rcp, 1.0f / st.gw, 1.0f / st.gh, 1.0f / dt.gw, 1.0f / dt.gh);
        active_unit(0);
        glBindTexture(GL_TEXTURE_2D, st.gl);
        glBindSampler(0, fx_smp);
        unit_target[0] = GL_TEXTURE_2D; unit_tex[0] = st.gl; unit_smp[0] = fx_smp;   // the binding cache, kept exact
        glBindVertexArray(fx_vao);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glBindVertexArray(vao);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        cur_fbo = ~0u;
        return true;
    }
    void upscale_world()
    {
        auto s = tex.find(kWorldBB), d = tex.find(1);
        if (s == tex.end() || d == tex.end() || !s->second->gl || !d->second->gl) return;
        if (fnv_fxaa() && fx_upscale(*s->second, *d->second)) return;
        glBindFramebuffer(GL_READ_FRAMEBUFFER, read_fbo);
        attach(GL_READ_FRAMEBUFFER, s->second.get(), 0, 0);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw_fbo);
        attach(GL_DRAW_FRAMEBUFFER, d->second.get(), 0, 0);
        set_enable(GL_SCISSOR_TEST, 0, gs.scissor);
        if (gs.cmask != 15) { glColorMask(1, 1, 1, 1); gs.cmask = 15; }
        glBlitFramebuffer(0, 0, (GLint)s->second->gw, (GLint)s->second->gh, 0, 0, (GLint)d->second->gw, (GLint)d->second->gh,
                          GL_COLOR_BUFFER_BIT, GL_LINEAR);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        cur_fbo = ~0u;
    }
    void resize(uint32_t w, uint32_t h, uint32_t ww = 0, uint32_t wh = 0)
    {
        if (const char* e = getenv("FNV_WORLD_RES")) { ww = (uint32_t)atoi(e); const char* x = strchr(e, 'x'); wh = x ? (uint32_t)atoi(x + 1) : 0; }
        if (!ww || !wh || ww >= w || wh >= h) ww = wh = 0;
        // native-resolution AA: with no world downscale the FXAA pass would have nowhere to run, so route the world draws
        // through the stand-in at back-buffer size and let upscale_world's FXAA copy do the smoothing (applies at start-up)
        if (!ww && fnv_fxaa()) { ww = w; wh = h; }
        auto it = tex.find(1);
        if (it != tex.end() && it->second->w == w && it->second->h == h && ww == world_w && wh == world_h) return;
        world_w = 0; world_h = 0;               // the back buffer and its stand-in are made unscaled / at the world size
        bb_dw = w; bb_dh = h;
        uint32_t c[8] = {1, 3, 22, w, h, 1, 1, 1};
        create_texture(c);
        world_w = ww; world_h = wh;
        if (world_w)
        {
            uint32_t cw[8] = {kWorldBB, 3, 22, w, h, 1, 1, 1};
            create_texture(cw);
            glog("[gfx] world %ux%u under a native %ux%u interface\n", world_w, world_h, w, h);
        }
        ui_phase = false;
        viewport[0] = 0; viewport[1] = 0; viewport[2] = (int32_t)w; viewport[3] = (int32_t)h;
        glog("[gfx] back buffer %ux%u\n", w, h);
    }

    struct OccQ { GLuint q; uint32_t count, target; bool blend; };
    std::vector<OccQ> occ_q;
    void report_occlusion()
    {
        struct T { uint32_t draws = 0, hidden = 0, hidden_blend = 0; uint64_t idx = 0, hidden_idx = 0; };
        std::map<uint32_t, T> per;
        for (auto& o : occ_q)
        {
            GLuint any = 1;
            glGetQueryObjectuiv(o.q, GL_QUERY_RESULT, &any);
            glDeleteQueries(1, &o.q);
            T& t = per[o.target];
            ++t.draws; t.idx += o.count;
            if (!any) { ++t.hidden; t.hidden_idx += o.count; t.hidden_blend += o.blend; }
        }
        for (auto& kv : per)
            glog("[gfx] occlusion frame %u target %u: %u draws, %u produced no visible sample (%u blended); indices %llu, hidden %llu (%.0f%%)\n",
                 frames, kv.first, kv.second.draws, kv.second.hidden, kv.second.hidden_blend, (unsigned long long)kv.second.idx,
                 (unsigned long long)kv.second.hidden_idx, kv.second.idx ? 100.0 * kv.second.hidden_idx / kv.second.idx : 0.0);
        occ_q.clear();
    }

    // FNV_IS_DUMP=<frame>: write every 2D colour render target's contents at that frame to /tmp/isdump_<id>_<w>x<h>.bin
    // (4 x u32 header: id, w, h, half-float flag; then the pixels) -- for finding which image-space stage displaces content
    void dump_is_targets()
    {
        for (auto& kv : tex)
        {
            Tex* t = kv.second.get();
            if (!t || !t->gl || t->f.depth || !t->render || t->kind == 1) continue;
            if (t->gw > 640 || t->gh > 480) continue;
            GLuint fbo;
            glGenFramebuffers(1, &fbo);
            glBindFramebuffer(GL_FRAMEBUFFER, fbo);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t->gl, 0);
            if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
            {
                glDeleteFramebuffers(1, &fbo);
                continue;
            }
            bool half = t->f.type == GL_HALF_FLOAT;
            std::vector<uint16_t> hx;
            std::vector<uint8_t> bx;
            if (t->f.type == GL_FLOAT)   // R32F etc.: RGBA floats
            {
                std::vector<float> fx((size_t)t->gw * t->gh * 4);
                glReadPixels(0, 0, t->gw, t->gh, GL_RGBA, GL_FLOAT, fx.data());
                char path[128];
                snprintf(path, sizeof path, "/tmp/isdump_%u_%dx%d.bin", kv.first, t->gw, t->gh);
                if (FILE* f = fopen(path, "wb"))
                {
                    uint32_t hdr[4] = {kv.first, t->gw, t->gh, 2u};
                    fwrite(hdr, 4, 4, f);
                    fwrite(fx.data(), 4, fx.size(), f);
                    fclose(f);
                }
                glog("[isd] dumped %u: %dx%d float\n", kv.first, t->gw, t->gh);
                cur_fbo = ~0u;
                glDeleteFramebuffers(1, &fbo);
                continue;
            }
            if (half)
            {
                hx.resize((size_t)t->gw * t->gh * 4);
                glReadPixels(0, 0, t->gw, t->gh, GL_RGBA, GL_HALF_FLOAT, hx.data());
            }
            else
            {
                bx.resize((size_t)t->gw * t->gh * 4);
                glReadPixels(0, 0, t->gw, t->gh, GL_RGBA, GL_UNSIGNED_BYTE, bx.data());
            }
            char path[128];
            snprintf(path, sizeof path, "/tmp/isdump_%u_%dx%d.bin", kv.first, t->gw, t->gh);
            if (FILE* f = fopen(path, "wb"))
            {
                uint32_t hdr[4] = {kv.first, t->gw, t->gh, (uint32_t)(half ? 1 : 0)};
                fwrite(hdr, 4, 4, f);
                if (half) fwrite(hx.data(), 2, hx.size(), f); else fwrite(bx.data(), 1, bx.size(), f);
                fclose(f);
            }
            glog("[isd] dumped %u: %dx%d %s\n", kv.first, t->gw, t->gh, half ? "half" : "byte");
            cur_fbo = ~0u;
            glDeleteFramebuffers(1, &fbo);
        }
    }

    // FNV_GFX_DEBUG 16384 report: every FNV_GFX_SNAP frames, the target with the most draws (the world view) read back
    // as floats: fragments per pixel = value * 64; a histogram to the log and a false-colour map <snap dir>/fnv_od_<frame>.ppm
    void od_report()
    {
        static const int every = getenv("FNV_GFX_SNAP") ? atoi(getenv("FNV_GFX_SNAP")) : 600;
        uint32_t best = 0, n = 0;
        for (auto& [id, c] : od_draws) if (c > n && id != 1 && id < 0x40000000u) { n = c; best = id; }
        if (best && frames % 600 == 0) glog("[overdraw] target %u: %u draws, %u with colour writes off, %u with a second target\n", best, n, od_draws[0x80000000u | best], od_draws[0x40000000u | best]);
        od_draws.clear();
        if (!best) return;
        auto it = tex.find(best);
        if (it == tex.end() || !it->second->gl) return;
        Tex* t = it->second.get();
        auto reset = [&] {   // counts start from 0 for the next frame: clear the target's colour after the read
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw_fbo);
            attach(GL_DRAW_FRAMEBUFFER, t, 0, 0);
            set_enable(GL_SCISSOR_TEST, 0, gs.scissor);
            if (gs.cmask != 15) { glColorMask(1, 1, 1, 1); gs.cmask = 15; }
            glClearColor(0, 0, 0, 0); glClear(GL_COLOR_BUFFER_BIT);
            glBindFramebuffer(GL_FRAMEBUFFER, 0); cur_fbo = ~0u; };
        if (every <= 0 || frames % every) { reset(); return; }
        const uint32_t W = t->gw > 1 ? t->gw : t->w, H = t->gh > 1 ? t->gh : t->h;   // the GL size (scaled world)
        std::vector<float> px((size_t)W * H * 4);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, read_fbo);
        glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t->gl, 0);
        while (glGetError()) {}
        GLint rf = 0, rt_ = 0;
        glGetIntegerv(GL_IMPLEMENTATION_COLOR_READ_FORMAT, &rf); glGetIntegerv(GL_IMPLEMENTATION_COLOR_READ_TYPE, &rt_);
        if (rt_ == GL_HALF_FLOAT)
        {
            std::vector<uint16_t> hp((size_t)W * H * 4);
            glReadPixels(0, 0, W, H, GL_RGBA, GL_HALF_FLOAT, hp.data());
            for (size_t i = 0; i < hp.size(); ++i)
            {
                const uint16_t h = hp[i]; const uint32_t e = (h >> 10) & 31, m = h & 1023;
                px[i] = e == 0 ? std::ldexp((float)m, -24) : e == 31 ? 1e9f : std::ldexp((float)(m | 1024), (int)e - 25);
            }
        }
        else glReadPixels(0, 0, W, H, GL_RGBA, GL_FLOAT, px.data());
        if (const GLenum err = glGetError()) glog("[overdraw] read-back: GL error %x (read format %x type %x)\n", err, rf, rt_);
        uint64_t hist[17] = {}, sum = 0;
        const size_t np = (size_t)W * H;
        std::vector<uint8_t> img(np * 3);
        static const uint8_t lut[9][3] = {{0,0,0},{0,0,160},{0,140,255},{0,200,0},{200,200,0},{255,140,0},{255,0,0},{255,0,255},{255,255,255}};
        for (size_t i = 0; i < np; ++i)
        {
            int k = (int)lrintf(px[i * 4] * 64.f); if (k < 0) k = 0;
            sum += k; ++hist[k > 16 ? 16 : k];
            const size_t row = H - 1 - i / W, o = (row * W + i % W) * 3;   // top row first
            memcpy(&img[o], lut[k > 8 ? 8 : k], 3);
        }
        char b[400]; int o = snprintf(b, sizeof b, "[overdraw] frame %u target %u %ux%u (%u draws): %.2f shaded fragments per pixel;", frames, best, W, H, n, (double)sum / np);
        for (int k = 0; k <= 16 && o < 380; ++k) o += snprintf(b + o, sizeof b - o, " %d%s:%.1f%%", k, k == 16 ? "+" : "", 100.0 * hist[k] / np);
        snprintf(b + o, sizeof b - o, "\n"); glog("%s", b);
        static const char* dir = getenv("FNV_GFX_SNAP_DIR") ? getenv("FNV_GFX_SNAP_DIR") : "/tmp";
        char name[300]; snprintf(name, sizeof name, "%s/fnv_od_%05u.ppm", dir, frames);
        if (FILE* f = fopen(name, "wb")) { fprintf(f, "P6\n%u %u\n255\n", W, H); fwrite(img.data(), 1, img.size(), f); fclose(f); }
        reset();
    }
    void present()
    {
        static const int is_dump = getenv("FNV_IS_DUMP") ? atoi(getenv("FNV_IS_DUMP")) : -1;
        if (is_dump >= 0 && frames == is_dump) dump_is_targets();
        // FNV_IS_DUMP_S=<seconds>: the same, once, at the first frame after that many seconds of run time (menus run at
        // thousands of fps, so frame numbers do not say when a save has loaded)
        static const double is_dump_s = getenv("FNV_IS_DUMP_S") ? atof(getenv("FNV_IS_DUMP_S")) : -1.0;
        static double is_t0 = gfx_now_ms();
        static bool is_done = false;
        if (is_dump_s >= 0 && !is_done && gfx_now_ms() - is_t0 >= is_dump_s * 1000.0) { is_done = true; dump_is_targets(); }
        if (!occ_q.empty()) report_occlusion();
        query_poll();
        if (g_pal_occlusion) { occ_capture(); occ_collect(); ds_draws.clear(); }
        collect_programs();
        warm_programs();
        if (world_w && !ui_phase) upscale_world();   // no interface this frame (loading screens): the world alone
        ui_phase = false;
        auto it = tex.find(1);
        if (it != tex.end() && it->second->gl)
        {
            Tex* bb = it->second.get();
            glBindFramebuffer(GL_READ_FRAMEBUFFER, read_fbo);
            glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, bb->gl, 0);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
            set_enable(GL_SCISSOR_TEST, 0, gs.scissor);
            if (gs.cmask != 15) { glColorMask(1, 1, 1, 1); gs.cmask = 15; }
            // keep the aspect ratio: letterbox into the window
            int32_t ww = win_w, wh = win_h, dw = ww, dh = (int32_t)((int64_t)ww * bb->gh / bb->gw);
            if (dh > wh) { dh = wh; dw = (int32_t)((int64_t)wh * bb->gw / bb->gh); }
            int32_t x0 = (ww - dw) / 2, y0 = (wh - dh) / 2;
            glClearColor(0, 0, 0, 1);
            glClear(GL_COLOR_BUFFER_BIT);
            glBlitFramebuffer(0, 0, bb->gw, bb->gh, x0, y0 + dh, x0 + dw, y0, GL_COLOR_BUFFER_BIT, GL_LINEAR);
            if (g_kb_active) draw_keyboard(); else draw_overlay();
            if (gfx_inv && bb_fbo)   // depth/stencil is cleared next frame; discard it now so the tiled GPU skips the store
            {
                glBindFramebuffer(GL_FRAMEBUFFER, bb_fbo);
                GLenum atts[1] = {GL_DEPTH_STENCIL_ATTACHMENT};
                glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, atts);
            }
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            cur_fbo = ~0u;
        }
        if (debug_mode && frames == dbg_frame)
            for (auto& kv : dbg_targets) glog("[gfx] frame 1000 target %u (%ux%u, fmt %u): %d draws\n", kv.first, kv.second.second / 10000,
                                              kv.second.second % 10000, tex.count(kv.first) ? tex[kv.first]->fmt : 0, kv.second.first),
                glog("[gfx]   ... %llu vertices/indices\n", (unsigned long long)dbg_prims[kv.first]);
        frame_fence();
        extern volatile uint32_t g_frame_draws;           // pal_d3d9.cpp: last frame's submitted draws (load detection)
        g_frame_draws = draws;
        ++frames;
        world_prev = world_now; world_now = false;
        clear_report();                                  // FNV_CLEAR_LOG
        if (lum_every > 1 && frames % 1800 == 0)
        {
            std::string ts;
            for (uint32_t id : lum_targets)
            {
                auto t = tex.find(id);
                char b[40]; snprintf(b, sizeof b, " %u(%ux%u)", id, t != tex.end() ? t->second->w : 0, t != tex.end() ? t->second->h : 0);
                ts += b;
            }
            glog("[gfx] eye-adaptation chain: every %u frames, %.1f draws skipped per frame, targets%s\n", lum_every,
                 (double)lum_skipped / 1800.0, ts.c_str());
            lum_skipped = 0;
        }
        stream_frame();
        snap();
        if (frames % 300 == 1)
        {
            size_t sh_glsl = 0;
            for (auto& kv : by_sha) sh_glsl += kv.second->info.glsl.size();
            // unchained textures (not in a pack): outside the streaming budget, never evicted. GPU bytes by level.
            uint64_t unchained_bytes = 0; size_t unchained_n = 0;
            for (auto& kv : tex)
            {
                Tex* t = kv.second.get();
                if (t->chained || !t->gl) continue;
                ++unchained_n;
                for (uint32_t l = 0; l < t->glevels; ++l)
                {
                    uint32_t w = t->gw >> l ? t->gw >> l : 1, h = t->gh >> l ? t->gh >> l : 1;
                    if (t->cfmt) unchained_bytes += ((w + 3) / 4) * ((h + 3) / 4) * (t->cfmt == GL_COMPRESSED_RGB8_ETC2 || t->cfmt == GL_COMPRESSED_SRGB8_ETC2 ? 8 : 16);
                    else unchained_bytes += (uint64_t)w * h * t->f.bpp;
                }
            }
            glog("[gfx] frame %u: %u draws, skipped %u fixed-function, %u no program, %u other; %zu textures (%zu unchained %.1f MB), %zu programs; "
                 "texture levels from packs %u, encoded here %u (%.0f ms), textures from mip chains %u (%.1f MB), tiny levels left out %u; programs from "
                 "cache %u, compiled %u (%.0f ms); shader cache %zu entries (%.2f MB GLSL)\n",
                 frames, draws, skipped_ff, skipped_prog, skipped_other, tex.size(), unchained_n, unchained_bytes / 1e6, programs.size(), pack_hits, pack_misses, encode_ms,
                 chain_textures, chain_bytes / 1e6, st_mips_dropped,
                 cache_hits, cache_misses, compile_ms, by_sha.size(), sh_glsl / 1048576.0);
        }
        if (frames % 300 == 1 && (st_up_discard || st_up_unsync))
            glog("[gfx] buffer uploads by lock flag: %llu discards (new store), %llu no-overwrite (unsynchronized)\n",
                 (unsigned long long)st_up_discard, (unsigned long long)st_up_unsync);
        if (frames % 300 == 1 && blend_drop) glog("[gfx] blend drop: %llu draws with a drop rule\n", (unsigned long long)drop_draws);
        if (frames % 300 == 1) log_gpu_memory();
        if (frames % 300 == 150) evict_programs();
        if (frames % 300 == 1 && bud.set.on && bud.next_uid > 1)
            glog("[gfx] texture streaming: %.1f of %.0f MB resident, %.1f MB in flight; %llu reads (%llu short of the wanted size), "
                 "%llu swaps (%.1f MB), %llu evictions, %llu shrinks, %llu dropped, %llu new; loader %.0f ms for %.1f MB\n",
                 bud.resident / 1048576.0, bud.set.budget / 1048576.0, bud.pending / 1048576.0, (unsigned long long)bud.requests,
                 (unsigned long long)bud.partial, (unsigned long long)bud.swaps, bud.swap_bytes / 1048576.0,
                 (unsigned long long)bud.evictions, (unsigned long long)bud.shrinks, (unsigned long long)bud.dropped, (unsigned long long)bud.firsts, loader.read_ms(), loader.read_bytes() / 1048576.0);
        if (frames % 300 == 1 && bud.set.on && bud.next_uid > 1) log_churn();
        if (frames % 300 == 1 && frames > 1)
        {
            glog("[gfx] per frame: attributes set %.0f, reused %.0f; constant registers sent %.0f (%.0f full uploads)\n",
                 st_attr_set / 300.0, st_attr_skip / 300.0, st_const_regs / 300.0, st_const_full / 300.0);
            st_attr_set = st_attr_skip = st_const_regs = st_const_full = 0;
        }
        if (frames % 300 == 1 && skipped_pending_total) glog("[gfx] draws skipped waiting for programs so far: %u\n", skipped_pending_total);
        if (frames % 300 == 1 && g_pal_occlusion) glog("[gfx] occlusion maps taken before the transparent passes: %u of %u frames\n", st_occ_mark, frames);
        skipped_pending_total += skipped_pending; skipped_pending = 0;
        draws = skipped_ff = skipped_prog = skipped_other = 0;
    }

    // ---- GPU memory estimate (every 300 frames): GL storage of textures (compressed ETC2 RGB 0.5, RGBA 1 byte a pixel),
    // render targets and buffers; the driver's own total is /sys/kernel/debug/mali0/gpu_memory (pages)
    void log_gpu_memory()
    {
        double texb = 0, rtb = 0, bufb = 0, texc = 0;
        uint32_t ntex = 0, nrt = 0, nbuf = 0, nbig = 0;
        for (auto& kv : tex)
        {
            const Tex& t = *kv.second;
            if (!t.gl) continue;
            double bpp = t.cfmt == 0x9274 ? 0.5 : t.cfmt ? 1.0 : 4.0;
            if (!t.cfmt)
                switch (t.f.ifmt)
                {
                case GL_RGBA16F: bpp = 8; break;
                case GL_R8: bpp = 1; break;
                case GL_RG8: case GL_RGB565: bpp = 2; break;
                default: break;
                }
            double px = 0;
            uint32_t w = t.gw, h = t.gh;
            for (uint32_t l = 0; l < t.glevels; ++l, w = w > 1 ? w / 2 : 1, h = h > 1 ? h / 2 : 1)
                px += t.cfmt ? (double)((w + 3) & ~3u) * ((h + 3) & ~3u) : (double)w * h;
            double b = px * bpp * (t.target == GL_TEXTURE_CUBE_MAP ? 6 : t.target == GL_TEXTURE_3D ? t.depth : 1);
            if (t.render) { rtb += b; ++nrt; } else { texb += b; ++ntex; if (t.cfmt) texc += b; }
        }
        uint32_t nsub = 0, nown = 0;
        double drv_est = 0, mid_b = 0, mid_est = 0;     // Arm's Mali blob (measured with FNV_GLTEST): < 32 KB page-rounded + ~1 KB,
        auto drv_cost = [](double n) {                    // 32-256 KB the next power of two above, larger about exact
            if (n < 32768) return std::ceil(n / 4096) * 4096 + 1024;
            if (n < 262144) { double b = 65536; while (b <= n) b *= 2; return n < 49152 ? 49152.0 : b; }
            return std::ceil(n / 4096) * 4096 + 4096; };
        for (auto& kv : bufs)
        {
            bufb += kv.second->size; ++nbuf; nbig += kv.second->size >= 65536; (kv.second->arena >= 0 ? nsub : nown)++;
            if (kv.second->arena < 0)
            {
                const double c = drv_cost(kv.second->size);
                drv_est += c;
                if (kv.second->size >= 32768 && kv.second->size < 262144) { mid_b += kv.second->size; mid_est += c; }
            }
        }
        static const bool blob_est = getenv("FNV_BUF_EST") && atoi(getenv("FNV_BUF_EST"));
        if (blob_est)
            glog("[gfx] buffer driver cost estimate (Mali blob rules): %.0f MB for %.0f MB of data; 32-256 KB: %.0f MB for %.0f MB\n",
                 drv_est / 1048576, bufb / 1048576, mid_est / 1048576, mid_b / 1048576);
        glog("[gfx] memory: textures %.0f MB (%.0f compressed, %u), render targets %.0f MB (%u), buffers %.0f MB (%u, %u >= 64 KB)\n",
             texb / 1048576, texc / 1048576, ntex, rtb / 1048576, nrt, bufb / 1048576, nbuf, nbig);
        if (mattr::on)
        {
            std::string m = "[gfx] glibc heap change by GL call kind:";
            for (int k = 0; k < mattr::N; ++k)
            {
                char b[96]; snprintf(b, sizeof b, " %s %+.1f MB (%llu)", mattr::names[k], mattr::acc[k] / 1048576.0, mattr::cnt[k]);
                m += b;
            }
            glog("%s\n", m.c_str());
        }
        if (!arenas.empty())
        {
            double live = 0, holes = 0;
            for (auto& a : arenas) { live += a.live; for (auto& h : a.holes) holes += h.second.first; }
            glog("[gfx] buffers: %u in %zu arenas (%.0f MB used, %.0f MB free in holes), %u own GL buffers, %u moved out\n",
                 nsub, arenas.size(), live / 1048576, holes / 1048576, nown, st_sub_moved);
        }
    }

    // ---- text overlay (the fps counter): a 5x7 font rasterised into a small texture when the text changes, blitted
    // to the top centre of the window after the back buffer (read FBO bound by present)
    std::string ov_text, ov_drawn;
    GLuint ov_tex = 0;
    int ov_w = 0, ov_h = 0;
    bool ov_left = false, ov_bottom = false, ov_mid = false;   // overlay in the bottom centre (text flag \x04)
    static const uint8_t* glyph(char c)
    {
        static const uint8_t digits[10][7] = {
            {14, 17, 19, 21, 25, 17, 14}, {4, 12, 4, 4, 4, 4, 14}, {14, 17, 1, 2, 4, 8, 31}, {31, 2, 4, 2, 1, 17, 14},
            {2, 6, 10, 18, 31, 2, 2}, {31, 16, 30, 1, 1, 17, 14}, {6, 8, 16, 30, 17, 17, 14}, {31, 1, 2, 4, 8, 8, 8},
            {14, 17, 17, 14, 17, 17, 14}, {14, 17, 17, 15, 1, 2, 12}};
        static const uint8_t dot[7] = {0, 0, 0, 0, 0, 12, 12}, F[7] = {31, 16, 16, 30, 16, 16, 16},
                             P[7] = {30, 17, 17, 30, 16, 16, 16}, S[7] = {15, 16, 16, 14, 1, 1, 30},
                             C[7] = {14, 17, 16, 16, 16, 17, 14}, U[7] = {17, 17, 17, 17, 17, 17, 14},
                             G[7] = {14, 17, 16, 23, 17, 17, 15}, pct[7] = {24, 25, 2, 4, 8, 19, 3}, space[7] = {};
        if (c >= '0' && c <= '9') return digits[c - '0'];
        static const struct { char c; uint8_t g[7]; } letters[] = {{ 'A', {14,17,17,31,17,17,17} },
                             { 'B', {30,17,17,30,17,17,30} },
                             { 'C', {14,17,16,16,16,17,14} },
                             { 'D', {28,18,17,17,17,18,28} },
                             { 'E', {31,16,16,30,16,16,31} },
                             { 'F', {31,16,16,30,16,16,16} },
                             { 'G', {14,17,16,23,17,17,15} },
                             { 'H', {17,17,17,31,17,17,17} },
                             { 'I', {14,4,4,4,4,4,14} },
                             { 'J', {7,2,2,2,2,18,12} },
                             { 'K', {17,18,20,24,20,18,17} },
                             { 'L', {16,16,16,16,16,16,31} },
                             { 'M', {17,27,21,21,17,17,17} },
                             { 'N', {17,25,21,19,17,17,17} },
                             { 'O', {14,17,17,17,17,17,14} },
                             { 'P', {30,17,17,30,16,16,16} },
                             { 'Q', {14,17,17,17,21,18,13} },
                             { 'R', {30,17,17,30,20,18,17} },
                             { 'S', {15,16,16,14,1,1,30} },
                             { 'T', {31,4,4,4,4,4,4} },
                             { 'U', {17,17,17,17,17,17,14} },
                             { 'V', {17,17,17,17,17,10,4} },
                             { 'W', {17,17,17,21,21,27,17} },
                             { 'X', {17,10,4,4,4,10,17} },
                             { 'Y', {17,17,10,4,4,4,4} },
                             { 'Z', {31,1,2,4,8,16,31} }};
        for (const auto& L : letters) if (L.c == c) return L.g;
        static const uint8_t comma[7] = {0, 0, 0, 0, 12, 4, 2}, quest[7] = {14, 17, 23, 1, 2, 0, 4};
        switch (c) { case '.': return dot; case ',': return comma; case '?': return quest; case '%': return pct; default: return space; }
    }
    void draw_overlay()
    {
        if (ov_text.empty()) return;
        int scale = win_h >= 400 ? 2 : 1;
        if (ov_text != ov_drawn)
        {
            ov_drawn = ov_text;
            // leading flags: \x01 thermal throttling (red text), \x03 a lowered clock ceiling (amber), \x02 top-left corner (else top centre); '\n' lines
            size_t k = 0;
            bool hot = false, capped = false;
            ov_left = false; ov_bottom = false; ov_mid = false;   // \x05: the middle, larger (the precompile screen)
            for (; k < ov_text.size() && ov_text[k] >= '\x01' && ov_text[k] <= '\x05'; ++k)
                (ov_text[k] == '\x01' ? hot : ov_text[k] == '\x03' ? capped : ov_text[k] == '\x04' ? ov_bottom : ov_text[k] == '\x05' ? ov_mid : ov_left) = true;
            if (ov_mid) scale += 1;
            std::vector<std::string> lines(1);
            for (; k < ov_text.size(); ++k) if (ov_text[k] == '\n') lines.emplace_back(); else lines.back() += ov_text[k];
            size_t n = 0;
            for (auto& l : lines) n = std::max(n, l.size());
            uint32_t ink = hot ? 0xff3030ffu : capped ? 0xff00b0ffu : 0xffffffffu;                       // RGBA bytes
            ov_w = ((int)n * 6 + 3) * scale; ov_h = ((int)lines.size() * 9 + 2) * scale;
            std::vector<uint32_t> px((size_t)ov_w * ov_h, 0xff000000u);      // opaque black box, white (or red) text
            for (size_t ln = 0; ln < lines.size(); ++ln)
                for (size_t i = 0; i < lines[ln].size(); ++i)
                {
                    const uint8_t* g = glyph(lines[ln][i]);
                    for (int y = 0; y < 7; ++y)
                        for (int x = 0; x < 5; ++x)
                            if (g[y] >> (4 - x) & 1)
                                for (int sy = 0; sy < scale; ++sy)
                                    for (int sx = 0; sx < scale; ++sx)
                                        px[(size_t)((2 + (int)ln * 9 + y) * scale + sy) * ov_w + (2 + (int)i * 6 + x) * scale + sx] = ink;
                }
            if (!ov_tex) glGenTextures(1, &ov_tex);
            active_unit(0);
            glBindTexture(GL_TEXTURE_2D, ov_tex);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, ov_w, ov_h, 0, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glBindTexture(GL_TEXTURE_2D, 0);
            unit_tex[0] = 0;                                               // unit 0's binding changed behind the cache
        }
        glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, ov_tex, 0);
        int x0 = ov_left ? 0 : (win_w - ov_w) / 2, top = ov_bottom ? ov_h : ov_mid ? (win_h + ov_h) / 2 : win_h;   // GL origin: bottom left
        glBlitFramebuffer(0, 0, ov_w, ov_h, x0, top, x0 + ov_w, top - ov_h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    }

    // on-screen keyboard panel (Select + Right Stick Click): bottom 30% of the window, key cells with glyphs
    void draw_keyboard()
    {
        if (!g_kb_active) return;
        int ph = win_h * 3 / 10, pw = win_w;
        std::vector<uint32_t> px((size_t)pw * ph);
        pal_kb_render(px.data(), pw, ph, glyph);
        if (!ov_tex) glGenTextures(1, &ov_tex);
        active_unit(0);
        glBindTexture(GL_TEXTURE_2D, ov_tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, pw, ph, 0, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glBindTexture(GL_TEXTURE_2D, 0);
        unit_tex[0] = 0;
        glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, ov_tex, 0);
        glBlitFramebuffer(0, 0, pw, ph, 0, ph, pw, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);   // bottom 30%: src top -> dst top
    }

    // FNV_GFX_SNAP=N: every N frames write the back buffer to /tmp/fnv_bb_<frame>.ppm (debugging, independent of
    // the compositor)
    // FNV_RT_DUMP=<frame>:<id>[,<id>...] (debugging): at the end of that frame, write those render targets (the trace's
    // texture ids) to <snap dir>/rt<id>_<frame>.ppm; float targets are scaled by their maximum (logged with the minimum)
    void rt_dump()
    {
        static const char* e = getenv("FNV_RT_DUMP");
        if (!e) return;
        static const uint32_t at = (uint32_t)atoi(e);
        if (frames != at) return;
        static const char* dir = getenv("FNV_GFX_SNAP_DIR") ? getenv("FNV_GFX_SNAP_DIR") : "/tmp";
        GLuint fbo = 0;
        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
        for (const char* p = strchr(e, ':'); p && *p; p = strchr(p, ','))
        {
            uint32_t id = (uint32_t)atoi(++p);
            auto it = tex.find(id);
            if (it == tex.end() || !it->second->gl || it->second->target != GL_TEXTURE_2D) { glog("[gfx] rt dump: %u not a 2D texture\n", id); continue; }
            Tex& t = *it->second;
            glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t.gl, 0);
            if (glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) { glog("[gfx] rt dump: %u not readable\n", id); continue; }
            const int w = (int)t.gw, h = (int)t.gh;
            std::vector<float> px((size_t)w * h * 4);
            const bool fl = t.f.type == GL_FLOAT || t.f.type == GL_HALF_FLOAT;
            if (fl) glReadPixels(0, 0, w, h, GL_RGBA, GL_FLOAT, px.data());
            else
            {
                std::vector<uint8_t> b((size_t)w * h * 4);
                glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, b.data());
                for (size_t i = 0; i < b.size(); ++i) px[i] = b[i] / 255.f;
            }
            float lo = 1e30f, hi = -1e30f;
            for (size_t i = 0; i < px.size(); ++i) if ((i & 3) < 3) { lo = std::min(lo, px[i]); hi = std::max(hi, px[i]); }
            const float sc = fl && hi > 1.f ? 1.f / hi : 1.f;
            char name[512];
            snprintf(name, sizeof name, "%s/rt%u_%05u.ppm", dir, id, frames);
            if (FILE* f = fopen(name, "wb"))
            {
                fprintf(f, "P6\n%d %d\n255\n", w, h);
                for (int y = h - 1; y >= 0; --y)
                    for (int x = 0; x < w; ++x)
                        for (int c = 0; c < 3; ++c)
                        {
                            float v = px[((size_t)y * w + x) * 4 + (t.f.fmt == GL_RED ? 0 : c)] * sc;
                            fputc((int)(std::min(1.f, std::max(0.f, v)) * 255.f + .5f), f);
                        }
                fclose(f);
            }
            glog("[gfx] rt dump: %u (%ux%u fmt %u) -> %s, values %g..%g\n", id, w, h, t.fmt, name, lo, hi);
        }
        glDeleteFramebuffers(1, &fbo);
        cur_fbo = ~0u;
    }
    void snap()
    {
        rt_dump();
        // the window as presented (world, interface and the fps overlay), read before the swap
        static int every = getenv("FNV_GFX_SNAP") ? atoi(getenv("FNV_GFX_SNAP")) : 0;
        if (every <= 0 || frames % (uint32_t)every) return;
        if (win_w <= 0 || win_h <= 0) { static bool said; if (!said) { said = true; glog("[gfx] snap: no window size\n"); } return; }
        std::vector<uint8_t> px((size_t)win_w * win_h * 4);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
        glReadPixels(0, 0, win_w, win_h, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
        cur_fbo = ~0u;
        static const char* dir = getenv("FNV_GFX_SNAP_DIR") ? getenv("FNV_GFX_SNAP_DIR") : "/tmp";
        char name[512];
        snprintf(name, sizeof name, "%s/fnv_bb_%05u.ppm", dir, frames);
        if (FILE* f = fopen(name, "wb"))
        {
            fprintf(f, "P6\n%d %d\n255\n", win_w, win_h);
            for (int y = win_h - 1; y >= 0; --y)                            // GL rows are bottom-up
                for (int x = 0; x < win_w; ++x) fwrite(&px[((size_t)y * win_w + x) * 4], 1, 3, f);
            fclose(f);
        }
    }

    // ---- dispatch -------------------------------------------------------------------------------------------------
    // FNV_GFX_DEBUG 512: every operation of frame FNV_GFX_DEBUG_FRAME (target switches, clears, copies, draws with
    // their target and textures), rendering unchanged
    void trace_op(uint32_t op, const uint32_t* w, uint32_t bytes)
    {
        auto desc = [this](uint32_t id) {
            auto t = tex.find(id);
            char b[64];
            if (t == tex.end()) snprintf(b, sizeof b, "%u(?)", id);
            else snprintf(b, sizeof b, "%u(%ux%u f%u%s)", id, t->second->w, t->second->h, t->second->fmt, t->second->render ? " rt" : "");
            return std::string(b);
        };
        switch (op)
        {
        case OP_SET_TARGET: glog("[trace] target %u = %s face %u level %u\n", w[0], desc(w[1]).c_str(), w[2], w[3]); break;
        case OP_SET_DEPTH: glog("[trace] depth = %s\n", desc(w[0]).c_str()); break;
        case OP_CLEAR: glog("[trace] clear flags %#x color %08x (target %s) viewport %d,%d %dx%d scissor %s %d,%d-%d,%d\n", w[0], w[1],
                            desc(rt[0].id).c_str(), viewport[0], viewport[1], viewport[2], viewport[3], rs[RS_SCISSORTESTENABLE] ? "on" : "off",
                            scissor[0], scissor[1], scissor[2], scissor[3]); break;
        case OP_DEPTH_COPY: glog("[trace] depth copy %s -> %s\n", desc(w[1]).c_str(), desc(w[0]).c_str()); break;
        case OP_STRETCH: glog("[trace] stretch %s [%d,%d,%d,%d] -> %s [%d,%d,%d,%d] filter %u\n", desc(w[0]).c_str(), (int)w[3], (int)w[4], (int)w[5], (int)w[6],
                              desc(w[7]).c_str(), (int)w[10], (int)w[11], (int)w[12], (int)w[13], w[14]); break;
        case OP_COLOR_FILL: glog("[trace] colorfill %s\n", desc(w[0]).c_str()); break;
        case OP_VIEWPORT: glog("[trace] viewport %d %d %d %d\n", (int)w[0], (int)w[1], (int)w[2], (int)w[3]); break;
        case OP_CREATE_TEXTURE: glog("[trace] create texture %u kind %u fmt %u %ux%u levels %u usage %#x\n", w[0], w[1], w[2], w[3], w[4], w[6], w[7]); break;
        case OP_DRAW: case OP_DRAW_INDEXED: case OP_DRAW_UP: case OP_DRAW_INDEXED_UP:
        {
            std::string t;
            for (int st = 0; st < 20; ++st) if (stage_tex[st]) t += " s" + std::to_string(st) + "=" + desc(stage_tex[st]);
            auto psh = shaders.find(ps);
            if (psh != shaders.end()) { t += " | ps samples"; for (auto& sm : psh->second->info.samplers) t += " s" + std::to_string(sm.reg); }
            // primitive count (and vertex count where the packet has one): DrawIndexedPrimitive {type, base, min, verts,
            // start, count}, DrawPrimitive {type, start, count}, the UP forms {type, ..., count} at word 3 / 1
            const uint32_t prims = op == OP_DRAW_INDEXED ? w[5] : op == OP_DRAW ? w[2] : op == OP_DRAW_INDEXED_UP ? w[3] : w[1];
            const uint32_t nv = op == OP_DRAW_INDEXED ? w[3] : 0;
            const std::string psha = psh != shaders.end() ? psh->second->sha.substr(0, 8) : std::string("?");
            // render states (D3DRS numbers): blend src/dst (19/20), colour write mask (168), alpha test (15, ref 24, func 25),
            // stencil (52 enable, 56 func, 57 ref, 55 pass, 59 write mask), z (7 enable, 14 write)
            char st[160];
            snprintf(st, sizeof st, " [sb %u db %u cw %x at %u/%u/%u st %u f%u r%u p%u wm%x z %u/%u]", rs[19], rs[20], rs[168], rs[15], rs[24],
                     rs[25], rs[52], rs[56], rs[57], rs[55], rs[59], rs[7], rs[14]);
            glog("[trace] draw op %u vs %u ps %u/%s -> %s blend %u%s prims %u verts %u%s\n", op, vs, ps, psha.c_str(), desc(rt[0].id).c_str(),
                 rs[RS_ALPHABLENDENABLE], st, prims, nv, t.c_str());
            // FNV_TRACE_PS=<sha prefix>: also the first 8 pixel and vertex shader constants of matching draws
            static const char* tps = getenv("FNV_TRACE_PS");
            if (tps && psha.compare(0, strlen(tps), tps) == 0)
            {
                auto vsh = shaders.find(vs);
                std::string d = "[trace]   vs " + (vsh != shaders.end() ? vsh->second->sha.substr(0, 8) : std::string("?")) + " decl";
                if (const std::vector<Elem>* el = elements())
                    for (auto& x : *el) d += " {s" + std::to_string(x.stream) + " +" + std::to_string(x.offset) + " t" + std::to_string(x.type) +
                                             " u" + std::to_string(x.usage) + "." + std::to_string(x.index) + "}";
                for (int k = 0; k < 4; ++k)
                    if (streams[k].id) { char b[80]; snprintf(b, sizeof b, " stream%d id %u off %u stride %u freq %#x", k, streams[k].id, streams[k].offset, streams[k].stride, streams[k].freq); d += b; }
                glog("%s\n", d.c_str());
                // the GPU's copy of the first vertices this draw reads (indexed: from base + min index), float3 at +0
                auto bb = bufs.find(streams[0].id);
                if (op == OP_DRAW_INDEXED && bb != bufs.end() && streams[0].stride >= 12)
                {
                    const uint32_t stride = streams[0].stride, first = (uint32_t)((int32_t)w[1] + (int32_t)w[2]), n = std::min<uint32_t>(w[3], 8);
                    const uint32_t at = bb->second->base + streams[0].offset + first * stride;
                    glBindBuffer(GL_COPY_READ_BUFFER, bb->second->gl);
                    if (const uint8_t* p = (const uint8_t*)glMapBufferRange(GL_COPY_READ_BUFFER, at, n * stride, GL_MAP_READ_BIT))
                    {
                        std::string v = "[trace]   gpu verts (buf " + std::to_string(streams[0].id) + " arena " + std::to_string(bb->second->arena) +
                                        " base " + std::to_string(bb->second->base) + " at " + std::to_string(at) + "):";
                        for (uint32_t k = 0; k < n; ++k) { float f[3]; memcpy(f, p + k * stride, 12); char b[64]; snprintf(b, sizeof b, " (%.1f %.1f %.1f)", f[0], f[1], f[2]); v += b; }
                        std::string hx = "[trace]   gpu bytes:";
                        for (uint32_t k = 0; k < std::min<uint32_t>(n, 2); ++k)
                        {
                            hx += " |";
                            for (uint32_t b = 0; b + 4 <= stride; b += 4) { uint32_t x; memcpy(&x, p + k * stride + b, 4); char q[16]; snprintf(q, sizeof q, " %08x", x); hx += q; }
                        }
                        glUnmapBuffer(GL_COPY_READ_BUFFER);
                        glog("%s\n%s\n", v.c_str(), hx.c_str());
                    }
                }
            }
            if (tps && psha.compare(0, strlen(tps), tps) == 0)
                for (int k = 0; k < 8; ++k)
                    glog("[trace]   pc%d %g %g %g %g   vc%d %g %g %g %g\n", k, psc[k * 4], psc[k * 4 + 1], psc[k * 4 + 2], psc[k * 4 + 3],
                         k, vsc[k * 4], vsc[k * 4 + 1], vsc[k * 4 + 2], vsc[k * 4 + 3]);
            if (tps && psha.compare(0, strlen(tps), tps) == 0)
                for (int k = 128; k < 136; ++k)
                    glog("[trace]   vc%d %g %g %g %g\n", k, vsc[k * 4], vsc[k * 4 + 1], vsc[k * 4 + 2], vsc[k * 4 + 3]);
            break;
        }
        default: break;
        }
    }

    // per-frame timing of the renderer's work (FNV_GFX_SLOW=<ms>, default 50: frames whose packets took longer are
    // logged with the split): texture uploads (of which pack reads), draws, the rest
    uint32_t dbg_last_count = 0, dbg_last_instances = 0;
    // glDrawRangeElements with D3D's MinIndex/NumVertices (FNV_GFX_RANGE=0: plain glDrawElements). Indices are relative
    // to the base vertex here (applied through the attribute offsets), as D3D's MinIndex is.
    const bool use_range = !(getenv("FNV_GFX_RANGE") && !atoi(getenv("FNV_GFX_RANGE")));
    // FNV_GFX_DEBUG reports: frame N (default 1000); the 512 trace also takes a range "a-b"
    const uint32_t dbg_frame = getenv("FNV_GFX_DEBUG_FRAME") ? (uint32_t)atoi(getenv("FNV_GFX_DEBUG_FRAME")) : 1000;
    const uint32_t dbg_last = [] { const char* e = getenv("FNV_GFX_DEBUG_FRAME"); const char* d = e ? strchr(e, '-') : nullptr;
                                   return d ? (uint32_t)atoi(d + 1) : 0u; }();
    double fr_upload_ms = 0, fr_read_ms = 0, fr_draw_ms = 0, fr_other_ms = 0, fr_start = 0;
    uint64_t fr_read_bytes = 0;
    uint32_t fr_uploads = 0;
    // FNV_GFX_OPSTAT=1: renderer time per command type (packet_ incl. the driver calls it makes), logged every 300
    // frames: which D3D9 commands cost the renderer thread (the driver keeps no frame pointers, so perf cannot say)
    const bool opstat = getenv("FNV_GFX_OPSTAT") && atoi(getenv("FNV_GFX_OPSTAT"));
    double op_ms[48] = {};
    uint64_t op_n[48] = {};
    uint32_t op_frames = 0;
    void opstat_add(uint32_t op, double dt)
    {
        uint32_t i = op < 47 ? op : 47;
        op_ms[i] += dt; ++op_n[i];
        if (op != OP_PRESENT || ++op_frames < 300) return;
        static const char* const names[48] = {"wrap", "create_texture", "destroy", "upload_texture", "create_buffer", "upload_buffer",
            "create_shader", "create_decl", "render_state", "sampler_state", "set_texture", "set_shader", "shader_const", "set_stream",
            "set_indices", "set_decl", "set_fvf", "set_target", "set_depth", "viewport", "scissor", "clear", "draw", "draw_indexed",
            "draw_up", "draw_indexed_up", "stretch", "present", "stream_freq", "color_fill", "tex_stage_state", "resize",
            "set_transform", "shader_const_i", "shader_const_b", "read_buffer", "occ_mark", "ui_begin", "dbg_tint", "tex_need",
            "query_begin", "query_end", "depth_copy", "?", "?", "?", "?", "other"};
        int idx[48];
        for (int k = 0; k < 48; ++k) idx[k] = k;
        std::sort(idx, idx + 48, [&](int a, int b) { return op_ms[a] > op_ms[b]; });
        double tot = 0;
        for (int k = 0; k < 48; ++k) tot += op_ms[k];
        char b[600];
        int len = snprintf(b, sizeof b, "[gfx] per frame by command (%.1f ms total):", tot / op_frames);
        for (int k = 0; k < 12 && op_ms[idx[k]] > 0 && len < (int)sizeof b - 60; ++k)
            len += snprintf(b + len, sizeof b - len, " %s %.2f ms/%.0f", names[idx[k]], op_ms[idx[k]] / op_frames, (double)op_n[idx[k]] / op_frames);
        snprintf(b + len, sizeof b - len, "\n");
        glog("%s", b);
        memset(op_ms, 0, sizeof op_ms); memset(op_n, 0, sizeof op_n); op_frames = 0;
    }
    void packet(uint32_t op, const uint32_t* w, uint32_t bytes)
    {
        // FNV_TRACE_S=<seconds>: trace the first whole frame after that much run time (menus run at thousands of fps)
        static const double trace_s = getenv("FNV_TRACE_S") ? atof(getenv("FNV_TRACE_S")) : -1.0;
        static double trace_t0 = gfx_now_ms();
        static uint32_t trace_frame = ~0u;
        if (trace_s >= 0 && trace_frame == ~0u && gfx_now_ms() - trace_t0 >= trace_s * 1000.0) trace_frame = frames + 1;
        bool tracing = ((debug_mode & 512) && (frames == dbg_frame || (dbg_last && frames >= dbg_frame && frames <= dbg_last))) ||
                       frames == trace_frame;
        if (tracing && op == OP_PRESENT) glog("[trace] ---- present (frame %u)\n", frames);
        if (tracing) trace_op(op, w, bytes);
        if (tracing && (debug_mode & 1024)) glFinish();          // 1024: each operation's own GPU time in the trace
        double t0 = gfx_now_ms();
        packet_(op, w, bytes);
        if (tracing && (debug_mode & 1024))
        {
            glFinish();
            double g = gfx_now_ms() - t0;
            if (g >= 0.3) glog("[trace]   ^ %.2f ms\n", g);
        }
        double dt = gfx_now_ms() - t0;
        if (opstat) opstat_add(op, dt);
        if (op == OP_UPLOAD_TEXTURE) { fr_upload_ms += dt; ++fr_uploads; }
        else if (op == OP_DRAW || op == OP_DRAW_INDEXED || op == OP_DRAW_UP || op == OP_DRAW_INDEXED_UP)
        {
            fr_draw_ms += dt;
            if (dt > 100)
            {
                auto t = tex.find(rt[0].id);
                glog("[gfx] slow draw %.0f ms: op %u, vs %u ps %u (%zu programs), prim %u, %u vertices x %u instances, target %u (%ux%u fmt %u)\n", dt, op,
                     vs, ps, programs.size(), w[0], dbg_last_count, dbg_last_instances, rt[0].id, t != tex.end() ? t->second->gw : 0,
                     t != tex.end() ? t->second->gh : 0, t != tex.end() ? t->second->fmt : 0);
                if (const std::vector<Elem>* els = elements())
                    for (const Elem& e : *els)
                    {
                        const Stream& sm = streams[e.stream & 15];
                        std::string bytes_s;
                        auto bi = bufs.find(sm.id);
                        if (bi != bufs.end() && sm.offset + e.offset + 16 <= bi->second->size)
                        {
                            glBindBuffer(GL_ARRAY_BUFFER, bi->second->gl);
                            if (const uint8_t* m = (const uint8_t*)glMapBufferRange(GL_ARRAY_BUFFER, bi->second->base + sm.offset + e.offset, 16, GL_MAP_READ_BIT))
                            {
                                char hb[4];
                                for (int k = 0; k < 16; ++k) { snprintf(hb, sizeof hb, "%02x", m[k]); bytes_s += hb; }
                                float f[4]; memcpy(f, m, 16);
                                char fb[96]; snprintf(fb, sizeof fb, " (as floats %g %g %g %g)", f[0], f[1], f[2], f[3]); bytes_s += fb;
                                glUnmapBuffer(GL_ARRAY_BUFFER);
                            }
                        }
                        glog("[gfx]   element usage %u index %u type %u stream %u offset %u (stride %u, stream offset %u, freq %#x): %s\n",
                             e.usage, e.index, e.type, e.stream, e.offset, sm.stride, sm.offset, sm.freq, bytes_s.c_str());
                    }
                for (int st = 0; st < 20; ++st)
                {
                    auto ti = tex.find(stage_tex[st]);
                    if (!stage_tex[st] || ti == tex.end()) continue;
                    Tex* x = ti->second.get();
                    glog("[gfx]   stage %d: texture %u %ux%u (GL %ux%u, %u levels) fmt %u cfmt %#x%s%s, uploaded %d frames ago\n", st,
                         x->id, x->w, x->h, x->gw, x->gh, x->glevels, x->fmt, x->cfmt, x->render ? " render target" : "",
                         x->deferred ? " deferred" : "", x->uploaded_frame ? (int)(frames - x->uploaded_frame) : -1);
                }
                auto a = shaders.find(vs), b = shaders.find(ps);
                char name[64];
                snprintf(name, sizeof name, "/tmp/slow_%u_%u.glsl", vs, ps);
                if (a != shaders.end() && b != shaders.end())
                    if (FILE* f = fopen(name, "w"))
                    {
                        fprintf(f, "%s\n//----- fragment\n%s\n//----- vci/pci/pcb\n", a->second->info.glsl.c_str(), b->second->info.glsl.c_str());
                        for (int i = 0; i < 16; ++i) fprintf(f, "// pci[%d] = %d %d %d %d\n", i, (int)psi[i * 4], (int)psi[i * 4 + 1], (int)psi[i * 4 + 2], (int)psi[i * 4 + 3]);
                        fclose(f);
                    }
            }
        }
        else fr_other_ms += dt;
        if (op == OP_PRESENT)
        {
            static const double slow = getenv("FNV_GFX_SLOW") ? atof(getenv("FNV_GFX_SLOW")) : 50;
            double total = fr_upload_ms + fr_draw_ms + fr_other_ms;
            if (total > slow)
                glog("[gfx] slow frame %u: %.0f ms in packets = uploads %.0f (%u levels; pack reads %.0f ms, %.1f MB) + draws %.0f + other %.0f\n",
                     frames, total, fr_upload_ms, fr_uploads, fr_read_ms, fr_read_bytes / 1048576.0, fr_draw_ms, fr_other_ms);
            fr_upload_ms = fr_read_ms = fr_draw_ms = fr_other_ms = 0; fr_read_bytes = 0; fr_uploads = 0;
        }
        if (debug_mode & 1)
        {
            static int logged;
            GLenum e = glGetError();
            if (e && logged < 40) { ++logged; glog("[gfx] GL error %04x after packet %u (frame %u)\n", e, op, frames); }
        }
    }
    void packet_(uint32_t op, const uint32_t* w, uint32_t bytes)
    {
        switch (op)
        {
        case OP_CREATE_TEXTURE: create_texture(w); break;
        case OP_DESTROY: destroy(w[0]); break;
        case OP_UPLOAD_TEXTURE: upload_texture(w, bytes); break;
        case OP_CREATE_BUFFER: create_buffer(w, bytes); break;
        case OP_UPLOAD_BUFFER: upload_buffer(w, bytes); break;
        case OP_CREATE_SHADER: create_shader(w, bytes); break;
        case OP_CREATE_DECL:
        {
            std::vector<Elem> el;
            const uint8_t* e = (const uint8_t*)(w + 2);
            for (uint32_t i = 0; i < w[1] && 8 + (i + 1) * 8 <= bytes; ++i, e += 8)
            {
                uint32_t stream = e[0] | (e[1] << 8);
                if (stream == 0xff || e[4] == 17) { if (stream == 0xff) break; continue; }
                el.push_back({stream, (uint32_t)(e[2] | (e[3] << 8)), e[4], e[6], e[7]});
            }
            decls[w[0]] = el;
            break;
        }
        case OP_RENDER_STATE: if (w[0] < 256) rs[w[0]] = w[1]; break;
        case OP_SAMPLER_STATE: if (w[0] < 20 && w[1] < 14) ss[w[0]][w[1]] = w[2]; break;
        case OP_SET_TEXTURE: if (w[0] < 20) stage_tex[w[0]] = w[1]; break;
        case OP_SET_SHADER: if (w[0]) ps = w[1]; else vs = w[1]; break;
        case OP_SHADER_CONST:
        {
            uint32_t stage = w[0], start = w[1], n = w[2], max = stage ? 224 : 256;
            if (start >= max) break;
            if (start + n > max) n = max - start;
            if (12 + n * 16 > bytes) break;
            memcpy((stage ? psc : vsc) + start * 4, w + 3, n * 16);
            if (stage) ++pver; else ++vver;
            break;
        }
        case OP_SHADER_CONST_I:
        {
            uint32_t stage = w[0], start = w[1], n = w[2];
            if (start + n > 16 || 12 + n * 16 > bytes) break;
            memcpy((stage ? psi : vsi) + start * 4, w + 3, n * 16);
            if (stage) ++piver; else ++viver;
            break;
        }
        case OP_READ_BUFFER:
        {
            auto it = bufs.find(w[0]);
            if (it != bufs.end() && w[1] < it->second->size)
            {
                uint32_t n = std::min(w[2], it->second->size - w[1]);
                glBindBuffer(GL_COPY_READ_BUFFER, it->second->gl);
                if (const void* src = glMapBufferRange(GL_COPY_READ_BUFFER, it->second->base + w[1], n, GL_MAP_READ_BIT))
                {
                    memcpy((void*)(uintptr_t)w[3], src, n);
                    glUnmapBuffer(GL_COPY_READ_BUFFER);
                }
            }
            g_pal_readback_done.store(w[4], std::memory_order_release);
            break;
        }
        case OP_SHADER_CONST_B:
        {
            uint32_t stage = w[0], start = w[1], n = w[2];
            if (start + n > 16 || 12 + n * 4 > bytes) break;
            memcpy((stage ? psb : vsb) + start, w + 3, n * 4);
            if (stage) ++pbver; else ++vbver;
            break;
        }
        case OP_SET_STREAM: if (w[0] < 16) { streams[w[0]].id = w[1]; streams[w[0]].offset = w[2]; streams[w[0]].stride = w[3]; } break;
        case OP_STREAM_FREQ: if (w[0] < 16) streams[w[0]].freq = w[1]; break;
        case OP_SET_INDICES: indices = w[0]; break;
        case OP_SET_DECL: decl = w[0]; break;
        case OP_SET_FVF: fvf = w[0]; decl = 0; break;
        case OP_SET_TARGET:
            if (w[0] < 4) { rt[w[0]].id = w[1]; rt[w[0]].face = w[2]; rt[w[0]].level = w[3]; }
            break;
        case OP_SET_DEPTH: ds = w[0]; break;
        case OP_VIEWPORT:
            viewport[0] = (int32_t)w[0]; viewport[1] = (int32_t)w[1]; viewport[2] = (int32_t)w[2]; viewport[3] = (int32_t)w[3];
            zmin = fl(w[4]); zmax = fl(w[5]);
            break;
        case OP_SCISSOR: for (int i = 0; i < 4; ++i) scissor[i] = (int32_t)w[i]; break;
        case OP_CLEAR: if (g_pal_occlusion) occ_on_clear(w); clear(w); break;
        case OP_DRAW: case OP_DRAW_INDEXED: case OP_DRAW_UP: case OP_DRAW_INDEXED_UP: draw(op, w, bytes); break;
        case OP_STRETCH: stretch(w); break;
        case OP_DEPTH_COPY: depth_copy(w); break;
        case OP_COLOR_FILL: color_fill(w); break;
        case OP_OCC_MARK:   // the main view's opaque geometry is done: take the occlusion map before the transparent
            {               // passes, so depth-writing glass does not occlude what is behind it (FNV_OCC_MARK=0: off)
                static const bool on = !getenv("FNV_OCC_MARK") || atoi(getenv("FNV_OCC_MARK"));
                if (on && g_pal_occlusion && occ_done != frames)
                {
                    uint32_t before = occ_done;
                    occ_capture();
                    if (occ_done != before) ++st_occ_mark;
                    else if (occ_log && frames % 300 == 0)
                    {
                        std::string o;
                        for (auto& kv : ds_draws) o += " " + std::to_string(kv.first) + ":" + std::to_string(kv.second);
                        glog("[gfx] occlusion mark frame %u not taken: depth %u; depth surfaces (id:draws)%s\n", frames, ds, o.c_str());
                    }
                }
            }
            break;
        case OP_RESIZE: resize(w[0], w[1], bytes >= 16 ? w[2] : 0, bytes >= 16 ? w[3] : 0); break;
        case OP_UI_BEGIN: ui_begin(); break;
        case OP_QUERY_BEGIN: query_begin(w[0]); break;
        case OP_QUERY_END: query_end(w[0]); break;
        case OP_TEX_NEED: tex_need = w[0]; break;
        case OP_WORLD: world_seen = world_now = true; break;
        case OP_DBG_TINT: dbg_tint = w[0]; break;
        case OP_PRESENT: case OP_TEX_STAGE_STATE: case OP_SET_TRANSFORM: case OP_SHADER_SETTINGS: break;
        default: warn("unknown packet " + std::to_string(op)); break;
        }
    }
};

Gles* gles_create(int w, int h)
{
    Gles* g = new Gles();
    g->win_w = w;
    g->win_h = h;
    g->init();
    glog("[gfx] static buffer arenas %s\n", g->suballoc ? "on" : "off (Mali blob default; FNV_GFX_SUBALLOC=1 forces them)");
    return g;
}
void gles_packet(Gles* g, uint32_t op, const uint32_t* p, uint32_t bytes) { g->packet(op, p, bytes); }
void gles_present(Gles* g) { g->present(); }
void gles_overlay(Gles* g, const char* text) { g->ov_text = text; }
void gles_precompile(Gles* g, bool (*tick)(), void (*swap)()) { g->precompile(tick, swap); }
void gles_settings_recompile(Gles* g, bool (*tick)(), void (*swap)()) { g->settings_recompile(tick, swap); }
