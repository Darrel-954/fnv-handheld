// PAL Direct3D 9: the game's device as guest COM objects that keep D3D state and lockable CPU copies of resources,
// and send everything that changes the picture to a renderer through a command ring in shared memory
// (docs/RECOMP.md). The browser's renderer (web/recomp/renderer.js, WebGPU) consumes the ring on the page's main thread;
// in node no renderer is attached and packets are dropped.
#pragma once
#include <atomic>
#include "pal_com.h"

// command ring packets: [u32 op][u32 payload bytes][payload, padded to 4]
enum D3dOp : uint32_t
{
    OP_WRAP = 0xffff,           // continue at the start of the ring
    OP_CREATE_TEXTURE = 1,      // id, kind (0 2d, 1 cube, 2 volume, 3 render target, 4 depth surface), fmt, w, h, depth, levels, usage
    OP_DESTROY = 2,             // id
    OP_UPLOAD_TEXTURE = 3,      // id, face, level, x, y, w, h (pixels), bytes per row, row count, data
    OP_CREATE_BUFFER = 4,       // id, size, kind (0 vertex, 1 index16, 2 index32), usage (D3DUSAGE_*)
    OP_UPLOAD_BUFFER = 5,       // id (| kUpDiscard / kUpNoOverwrite: the D3D lock flags), offset, size, data
    OP_CREATE_SHADER = 6,       // id, stage (0 vs, 1 ps; | 0x100 water surface pixel shader), sha1[5], token bytes, tokens
    OP_CREATE_DECL = 7,         // id, count, D3DVERTEXELEMENT9[count]
    OP_RENDER_STATE = 8,        // state, value
    OP_SAMPLER_STATE = 9,       // sampler, type, value
    OP_SET_TEXTURE = 10,        // stage, id
    OP_SET_SHADER = 11,         // stage, id
    OP_SHADER_CONST = 12,       // stage, start register, count (vec4), floats
    OP_SET_STREAM = 13,         // stream, buffer id, offset, stride
    OP_SET_INDICES = 14,        // buffer id
    OP_SET_DECL = 15,           // decl id (0 = use FVF)
    OP_SET_FVF = 16,            // fvf
    OP_SET_TARGET = 17,         // index, texture id, face, level (id 0 = none; 1 = back buffer)
    OP_SET_DEPTH = 18,          // texture id (0 = none)
    OP_VIEWPORT = 19,           // x, y, w, h, minz, maxz (floats as bits)
    OP_SCISSOR = 20,            // left, top, right, bottom
    OP_CLEAR = 21,              // flags, color, z (float bits), stencil
    OP_DRAW = 22,               // primitive type, start vertex, primitive count
    OP_DRAW_INDEXED = 23,       // primitive type, base vertex, min index, vertex count, start index, primitive count
    OP_DRAW_UP = 24,            // primitive type, primitive count, stride, vertex bytes, data
    OP_DRAW_INDEXED_UP = 25,    // primitive type, min index, vertex count, primitive count, index32, stride, index bytes, vertex bytes, data
    OP_STRETCH = 26,            // src id, src face, src level, src rect[4], dst id, dst face, dst level, dst rect[4], filter
    OP_PRESENT = 27,            // frame number
    OP_STREAM_FREQ = 28,        // stream, setting
    OP_COLOR_FILL = 29,         // id, face, level, rect[4] (all -1 = whole), color
    OP_TEX_STAGE_STATE = 30,    // stage, type, value
    OP_RESIZE = 31,             // back buffer width, height
    OP_SET_TRANSFORM = 32,      // state, float[16]
    OP_SHADER_CONST_I = 33,     // stage, start register, count, int4[count]
    OP_SHADER_CONST_B = 34,     // stage, start register, count, u32 bool[count]
    OP_READ_BUFFER = 35,        // id, offset, size, destination (guest address), sequence number: copy back, then
                                // store the number in g_pal_readback_done
    OP_OCC_MARK = 36,           // (no words) the main view's opaque geometry is done: the next draws are its sorted
                                // transparent passes (fnv_hooks.cpp, BSShaderAccumulator::SortAlphaPasses)
    OP_UI_BEGIN = 37,           // (no words) the interface starts drawing (InterfaceManager::DrawInterface_Screen): a
                                // renderer with a lower world resolution upscales the world into the back buffer here
    OP_DBG_TINT = 38,           // rgba8 (alpha = strength, 0 = none): FNV_PC_VIS overlay colour for the next draws
    OP_TEX_NEED = 39,           // pixels: the largest texture side the next draws can show (their object's projected
                                // diameter, times FNV_TEX_NEED_BIAS); 0 = unknown (full size); sent when it changes
    OP_QUERY_BEGIN = 40,        // occlusion query id (D3DPQ_OCCLUSION Issue(1)): count samples passing depth from here
    OP_QUERY_END = 41,          // occlusion query id (Issue(2)): stop counting; the renderer publishes the result
    OP_DEPTH_COPY = 42,         // dst colour texture id, src depth texture id: dst.r = the depth (D3D z/w) at each pixel
                                // (Skyrim's R32F depth pass replaced by a copy of the main depth, pal_d3d9.cpp)
    OP_SHADER_SETTINGS = 43,    // (no words) a shader-related setting changed: the host compiles what the new settings
                                // draw after the next Present (the "Compiling shaders" screen), not passed to the renderer
    OP_WORLD = 44,              // (no words) this frame draws the world (Skyrim: the main camera's first cull test); with
                                // FNV_TEX_EVICT_ALL the renderers evict unused textures only after frames that drew it,
                                // so a menu hiding the world (pause, journal) does not drop every world texture
};
// OP_UPLOAD_BUFFER id word: the buffer's D3D lock flags in the top bits (ids are a counter far below them)
static const uint32_t kUpDiscard = 1u << 31, kUpNoOverwrite = 1u << 30, kUpIdMask = (1u << 30) - 1;
// Occlusion query results, written by renderers when a query completes (OP_QUERY_END): samples passed,
// and a sequence number incremented per completed query. Indexed by the PAL-assigned query id (< 64).
extern std::atomic<uint32_t> g_pal_query_result[64];
extern std::atomic<uint32_t> g_pal_query_seq[64];
// OP_RESIZE carries two more words when the world renders below the back buffer's size: world width, height
// (g_pal_world_w/h, set by the Resolution option in fnv_hooks.cpp; 0 = the back buffer's size)
extern uint32_t g_pal_world_w, g_pal_world_h;
// Skyrim's Interior Lighting Fast (tes5_hooks.cpp intlight, game thread): pixel shaders with more than 2 point lights
// are bound as their 2-light twin (pal_d3d9.cpp lightcap_map) while true
extern bool g_pal_lightcap_on;
// Skyrim's Specular Off (tes5_hooks.cpp specopt, port.ini specular=off): lighting pixel shaders with technique bit 0x400
// are bound as their variant without it (pal_d3d9.cpp ps_bind_id), from the next SetPixelShader
extern bool g_pal_spec_off;
// Buffer read-back (OP_READ_BUFFER): only a renderer that answers it sets g_pal_buf_readback (the Linux GLES one);
// without it every vertex/index buffer keeps its CPU copy.
extern std::atomic<bool> g_pal_buf_readback;
extern std::atomic<uint32_t> g_pal_readback_done;

// The renderer's view of the ring (exported to JavaScript): base address, size, write and read offsets, frames.
struct D3dRing
{
    uint32_t data, size;
    volatile uint32_t write, read;     // byte offsets; the renderer advances read
    volatile uint32_t frames_sent, frames_done;
    uint32_t enabled;                  // set by the host when a renderer consumes the ring
};
D3dRing* pal_d3d_ring();
void pal_d3d_enable_ring(uint32_t bytes);

const PalEntry* pal_d3d9_entries();    // Direct3DCreate9
const char* pal_d3d9_adapter_name();
const PalEntry* pal_d3dx_entries();    // pal_d3dx.cpp: the D3DX functions the game imports

// for D3DX (pal_d3dx.cpp): create a texture on a device object and fill a level
uint32_t pal_d3d_create_texture(uint32_t device, uint32_t kind, uint32_t w, uint32_t h, uint32_t depth,
                                uint32_t levels, uint32_t usage, uint32_t fmt, uint32_t pool);
void pal_d3d_fill_level(uint32_t texture, uint32_t face, uint32_t level, const uint8_t* data, uint32_t bytes);
uint32_t pal_d3d_format_bytes(uint32_t fmt, uint32_t w, uint32_t h, uint32_t* row_pitch, uint32_t* rows);

// The game opened a shader package: note its water surface pixel shaders (OP_CREATE_SHADER flag 0x100).
void pal_d3d9_shader_package(const char* path);
void pal_d3d9_world();                // emits OP_WORLD (tes5_hooks.cpp drawdist::begin)
void pal_d3d9_occ_mark();             // emits OP_OCC_MARK (fnv_hooks.cpp)
void pal_d3d9_shader_settings();      // emits OP_SHADER_SETTINGS (tes5_hooks.cpp Display menu)
void pal_d3d9_dbg_tint(uint32_t rgba);   // emits OP_DBG_TINT (fnv_hooks.cpp, FNV_PC_VIS)
void pal_d3d9_ui_begin();             // emits OP_UI_BEGIN (fnv_hooks.cpp)
// Texture streaming (gfx_stream.h): the projected radius, in normalised device units (x, y), of the object whose pass
// draws next (fnv_hooks.cpp, BSBatchRenderer::RenderPassImmediately); negative = unknown / reaches the camera (full
// size). Draws carry it to the renderer as OP_TEX_NEED.
void pal_d3d9_tex_need(float rx, float ry);
// The Texture Size option (0 Large, 1 Medium, 2 Small; fnv_hooks.cpp texpool): the renderers' streaming budget
// (gfx_stream.h, 96 / 64 / 32 MB unless FNV_TEX_BUDGET_MB is set)
extern std::atomic<uint32_t> g_pal_tex_pool;
