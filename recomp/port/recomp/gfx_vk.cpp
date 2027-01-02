// Vulkan renderer (see gfx_vk.h), FNV_GFX_API=vulkan. Stages so far:
//   1  instance and device through SDL (SDL loads libvulkan.so.1), swapchain (mailbox/immediate unless FNV_VSYNC),
//      Present blits the back buffer, scaled, to the swapchain image;
//   2  resources: memory in large blocks with a range allocator (images: device-local blocks; buffers: host-visible
//      coherent blocks, one VkBuffer per block), D3D buffers written straight into mapped memory (the H700 has one
//      memory), textures in their D3D format where Vulkan has it (BGRA needs no swap), DXT as ETC2 (texture pack, or
//      etcpak at run time), render targets and depth surfaces, samplers; two frames in flight;
//   3  shaders: the D3D translator's GLSL rewritten for Vulkan (gfx_vk_glsl.h), SPIR-V from glslang, disk cache;
//   4  draws: render passes begun at the first draw (a full clear before it becomes the pass's load-op clear, which
//      a tiler does for free), pipelines per program + attachment formats + vertex layout + fixed-function state
//      (alpha test and D3DCOLOR swizzle as specialization constants; viewport, scissor, depth bias, blend constant and
//      stencil values dynamic), constants in dynamic uniform buffers from a per-frame ring, texture descriptor sets
//      cached per frame. D3D's clockwise front face is Vulkan's VK_FRONT_FACE_CLOCKWISE (y negated in the shader,
//      Vulkan's framebuffer y-down: screen positions equal D3D's).
//   5  occlusion map (pal_occlusion.h): the main view's depth reduced by a compute shader to the farthest depth of each
//      4x4 block, written as floats into host-visible memory and published once that frame's fence passed.
//      Overlay text (the fps counter): a 5x7 font rasterised into a small image when the text changes, blitted onto
//      the swapchain image. Partial colour fills: a one-off render pass with vkCmdClearAttachments.
//
// Frames: `serial` is the frame being recorded; `frames_done` says every frame before it has finished on the GPU.
// Anything the GPU may read (memory ranges, images, views) is released tagged with the serial it was freed in and
// reused or destroyed once frames_done passes it.
// Command buffers per frame: `upload` (texture copies for textures not yet used this frame) runs before `main`; an
// upload to a texture the frame already used, or to a render target, is recorded in `main` in order.
#define VK_NO_PROTOTYPES
#include "gfx_vk.h"
#include "gfx_d3dbc.h"
#include "gfx_shsrc.h"
#include "gfx_texpack.h"
#include "gfx_stream.h"
#include "gfx_vk_glsl.h"
#include "pal_d3d9.h"
bool fnv_fxaa();   // fnv_hooks.cpp: Settings > Display "Anti-aliasing"
#include "pal_occlusion.h"
bool pal_simple_water();   // pal_d3d9.cpp
bool pal_water_ssr();      // pal_d3d9.cpp
#ifdef FNV_ETCPAK
#include "ProcessRGB.hpp"
#endif
#ifdef FNV_VK_GLSLANG
#include <glslang/Public/ShaderLang.h>
#include <glslang/Public/ResourceLimits.h>
#include <glslang/SPIRV/GlslangToSpv.h>
#endif
#include <SDL.h>
#include <SDL_vulkan.h>
#ifdef FNV_ANDROID
#include <poll.h>
#endif
#include <sys/stat.h>
#ifdef __linux__
#include <sys/resource.h>
#include <sys/syscall.h>
#endif
#include <vulkan/vulkan.h>
#include <fcntl.h>
#include <dlfcn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <algorithm>
#include <deque>
#include <unordered_set>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "fnv_recomp_host.h"   // fnv_host_log

bool g_vk_headless = false;   // set by host_linux_gfx.cpp (SDL offscreen driver): see drawable_size()
const std::vector<uint32_t>* pal_lightcap_twin(const std::string& key);   // pal_d3d9.cpp: a pixel-shader variant's bytecode
std::vector<std::string> pal_ps_variants(const std::string& key);        // pal_d3d9.cpp: the shaders drawn in place of a lighting shader
bool pal_ps_variant_unused(const std::string& key);                      // pal_d3d9.cpp: a lighting shader these settings never draw
namespace {
void vlog(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void vlog(const char* fmt, ...)
{
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    fnv_host_log(b);
}

#define VK_FUNCS(X)                                                                                                  \
    X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceQueueFamilyProperties)       \
    X(vkGetPhysicalDeviceMemoryProperties) X(vkGetPhysicalDeviceSurfaceSupportKHR)                                   \
    X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) X(vkGetPhysicalDeviceSurfaceFormatsKHR)                             \
    X(vkGetPhysicalDeviceSurfacePresentModesKHR) X(vkGetPhysicalDeviceFormatProperties)                              \
    X(vkGetPhysicalDeviceFeatures) X(vkCreateDevice)                                                                 \
    X(vkGetDeviceQueue) X(vkCreateSwapchainKHR) X(vkGetSwapchainImagesKHR) X(vkAcquireNextImageKHR)                  \
    X(vkQueuePresentKHR) X(vkCreateImage) X(vkGetImageMemoryRequirements) X(vkAllocateMemory) X(vkBindImageMemory)   \
    X(vkCreateCommandPool) X(vkAllocateCommandBuffers) X(vkBeginCommandBuffer) X(vkEndCommandBuffer)                 \
    X(vkResetCommandBuffer) X(vkCreateFence) X(vkWaitForFences) X(vkResetFences) X(vkGetFenceStatus)                 \
    X(vkCreateSemaphore) X(vkQueueSubmit) X(vkCmdPipelineBarrier) X(vkCmdClearColorImage)                           \
    X(vkCmdClearDepthStencilImage) X(vkCmdBlitImage) X(vkCmdFillBuffer) X(vkCmdCopyBufferToImage) X(vkCmdCopyImageToBuffer) X(vkDestroyImage) X(vkFreeMemory)    \
    X(vkMapMemory) X(vkDeviceWaitIdle) X(vkDestroySwapchainKHR) X(vkCreateBuffer) X(vkDestroyBuffer)                \
    X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) X(vkCreateImageView) X(vkDestroyImageView)                \
    X(vkCreateSampler) X(vkCreateShaderModule) X(vkDestroyShaderModule) X(vkCreateRenderPass) X(vkCreateFramebuffer) X(vkDestroyFramebuffer)    \
    X(vkCmdBeginRenderPass) X(vkCmdEndRenderPass) X(vkCreateDescriptorSetLayout) X(vkCreatePipelineLayout)            \
    X(vkCreateDescriptorPool) X(vkResetDescriptorPool) X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets)          \
    X(vkCreateGraphicsPipelines) X(vkDestroyPipeline) X(vkCreatePipelineCache) X(vkDestroyPipelineCache) X(vkGetPipelineCacheData) X(vkCmdBindPipeline)              \
    X(vkCmdBindDescriptorSets) X(vkCmdBindVertexBuffers) X(vkCmdBindIndexBuffer) X(vkCmdDraw) X(vkCmdDrawIndexed)     \
    X(vkCmdSetViewport) X(vkCmdSetScissor) X(vkCmdSetDepthBias) X(vkCmdSetBlendConstants)                            \
    X(vkCmdSetStencilCompareMask) X(vkCmdSetStencilWriteMask) X(vkCmdSetStencilReference) X(vkCmdPushConstants)       \
    X(vkCmdClearAttachments) X(vkCreateComputePipelines) X(vkCmdDispatch)                                            \
    X(vkCreateQueryPool) X(vkCmdResetQueryPool) X(vkCmdBeginQuery) X(vkCmdEndQuery) X(vkCmdWriteTimestamp) X(vkGetQueryPoolResults)
#define VK_DECL(f) PFN_##f f;
VK_FUNCS(VK_DECL)
PFN_vkGetInstanceProcAddr gipa;
// SDL's offscreen video driver has no Vulkan: with it the window is a plain one and the surface a headless one
// (VK_EXT_headless_surface: NVIDIA, Mesa), sized by the window; tests and the pipeline tour run without a display
static int headless_w = 640, headless_h = 480;
static void drawable_size(SDL_Window* win, int* w, int* h)
{
    if (g_vk_headless) { *w = headless_w; *h = headless_h; return; }
    SDL_Vulkan_GetDrawableSize(win, w, h);
}

PFN_vkCreateInstance pvkCreateInstance;

bool ok(VkResult r, const char* what)
{
    if (r == VK_SUCCESS) return true;
    vlog("[vk] %s failed: %d\n", what, (int)r);
    return false;
}

uint32_t fourcc(const char* c) { return (uint32_t)c[0] | ((uint32_t)c[1] << 8) | ((uint32_t)c[2] << 16) | ((uint32_t)c[3] << 24); }
const uint32_t F_DXT1 = fourcc("DXT1"), F_DXT2 = fourcc("DXT2"), F_DXT3 = fourcc("DXT3"), F_DXT4 = fourcc("DXT4"),
               F_DXT5 = fourcc("DXT5"), F_ATI1 = fourcc("ATI1"), F_ATI2 = fourcc("ATI2"), F_INTZ = fourcc("INTZ"),
               F_NULL = fourcc("NULL");
float fl(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }

// ---- formats ------------------------------------------------------------------------------------------------------
enum Conv { C_NONE, C_16TO8, C_BLOCK, C_DROP };
const VkComponentSwizzle R = VK_COMPONENT_SWIZZLE_R, G = VK_COMPONENT_SWIZZLE_G, B = VK_COMPONENT_SWIZZLE_B,
                         A = VK_COMPONENT_SWIZZLE_A, ONE = VK_COMPONENT_SWIZZLE_ONE, ZERO = VK_COMPONENT_SWIZZLE_ZERO;
struct Fmt
{
    VkFormat vk = VK_FORMAT_B8G8R8A8_UNORM;
    VkComponentMapping swz = {R, G, B, A};
    Conv conv = C_NONE;
    bool depth = false, none = false;
    uint32_t bpp = 4;               // bytes per pixel of the data the PAL sends (not blocks)
};

// ETC2/EAC formats of texture pack entries (GL enums) -> Vulkan
VkFormat vk_of_gl(uint32_t gl)
{
    switch (gl)
    {
    case texpack::GL_ETC2_RGB8: return VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK;
    case texpack::GL_ETC2_RGBA8_EAC: return VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK;
    case texpack::GL_EAC_R11: return VK_FORMAT_EAC_R11_UNORM_BLOCK;
    case texpack::GL_EAC_RG11: return VK_FORMAT_EAC_R11G11_UNORM_BLOCK;
    default: return VK_FORMAT_UNDEFINED;
    }
}

using Pack = texpack::PackFile;

// ---- render states (D3DRENDERSTATETYPE) and their Vulkan equivalents ----------------------------------------------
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
VkBlendFactor blend_factor(uint32_t b)
{
    switch (b)
    {
    case 1: return VK_BLEND_FACTOR_ZERO; case 2: return VK_BLEND_FACTOR_ONE; case 3: return VK_BLEND_FACTOR_SRC_COLOR;
    case 4: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR; case 5: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 6: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA; case 7: return VK_BLEND_FACTOR_DST_ALPHA;
    case 8: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA; case 9: return VK_BLEND_FACTOR_DST_COLOR;
    case 10: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR; case 11: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case 12: return VK_BLEND_FACTOR_SRC_ALPHA; case 13: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 14: return VK_BLEND_FACTOR_CONSTANT_COLOR; case 15: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    default: return VK_BLEND_FACTOR_ONE;
    }
}
VkBlendOp blend_op(uint32_t o)
{
    switch (o) { case 2: return VK_BLEND_OP_SUBTRACT; case 3: return VK_BLEND_OP_REVERSE_SUBTRACT; case 4: return VK_BLEND_OP_MIN;
                 case 5: return VK_BLEND_OP_MAX; default: return VK_BLEND_OP_ADD; }
}
VkCompareOp cmp_op(uint32_t c)
{
    switch (c) { case 1: return VK_COMPARE_OP_NEVER; case 2: return VK_COMPARE_OP_LESS; case 3: return VK_COMPARE_OP_EQUAL;
                 case 4: return VK_COMPARE_OP_LESS_OR_EQUAL; case 5: return VK_COMPARE_OP_GREATER; case 6: return VK_COMPARE_OP_NOT_EQUAL;
                 case 7: return VK_COMPARE_OP_GREATER_OR_EQUAL; default: return VK_COMPARE_OP_ALWAYS; }
}
VkStencilOp stencil_op(uint32_t o)
{
    switch (o) { case 2: return VK_STENCIL_OP_ZERO; case 3: return VK_STENCIL_OP_REPLACE; case 4: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
                 case 5: return VK_STENCIL_OP_DECREMENT_AND_CLAMP; case 6: return VK_STENCIL_OP_INVERT;
                 case 7: return VK_STENCIL_OP_INCREMENT_AND_WRAP; case 8: return VK_STENCIL_OP_DECREMENT_AND_WRAP; default: return VK_STENCIL_OP_KEEP; }
}
// D3DDECLTYPE -> vertex format (`rgba_color`: D3DCOLOR fetched as RGBA and swizzled in the shader)
VkFormat decl_format(uint32_t t, bool bgra_ok, bool* rgba_color)
{
    *rgba_color = false;
    switch (t)
    {
    case 0: return VK_FORMAT_R32_SFLOAT; case 1: return VK_FORMAT_R32G32_SFLOAT; case 2: return VK_FORMAT_R32G32B32_SFLOAT;
    case 3: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case 4: if (bgra_ok) return VK_FORMAT_B8G8R8A8_UNORM; *rgba_color = true; return VK_FORMAT_R8G8B8A8_UNORM;
    case 5: return VK_FORMAT_R8G8B8A8_USCALED; case 6: return VK_FORMAT_R16G16_SSCALED; case 7: return VK_FORMAT_R16G16B16A16_SSCALED;
    case 8: return VK_FORMAT_R8G8B8A8_UNORM; case 9: return VK_FORMAT_R16G16_SNORM; case 10: return VK_FORMAT_R16G16B16A16_SNORM;
    case 11: return VK_FORMAT_R16G16_UNORM; case 12: return VK_FORMAT_R16G16B16A16_UNORM;
    case 13: return VK_FORMAT_A2B10G10R10_USCALED_PACK32; case 14: return VK_FORMAT_A2B10G10R10_SNORM_PACK32;
    case 15: return VK_FORMAT_R16G16_SFLOAT; case 16: return VK_FORMAT_R16G16B16A16_SFLOAT;
    default: return VK_FORMAT_R32G32B32A32_SFLOAT;
    }
}
struct Elem { uint32_t stream, offset, type, usage, index; };
struct Stream { uint32_t id = 0, offset = 0, stride = 0, freq = 1; };
struct Target { uint32_t id = 0, face = 0, level = 0; };
uint32_t prim_vertices(uint32_t prim, uint32_t pc)
{
    switch (prim) { case 1: return pc; case 2: return pc * 2; case 3: return pc + 1; case 4: return pc * 3; case 5: case 6: return pc + 2;
                    default: return 0; }
}
VkPrimitiveTopology topology(uint32_t p)
{
    switch (p) { case 1: return VK_PRIMITIVE_TOPOLOGY_POINT_LIST; case 2: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
                 case 3: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; case 5: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
                 case 6: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN; default: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; }
}
struct WordHash
{
    size_t operator()(const std::vector<uint64_t>& v) const
    {
        uint64_t h = 1469598103934665603ull;
        for (uint64_t x : v) { h ^= x; h *= 1099511628211ull; h ^= h >> 29; }
        return (size_t)h;
    }
};

// ---- memory -------------------------------------------------------------------------------------------------------
struct Block
{
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkBuffer buf = VK_NULL_HANDLE;          // buffer pools: the VkBuffer over the whole block
    uint8_t* map = nullptr;                 // buffer pools: mapped (coherent)
    VkDeviceSize size = 0, top = 0, live = 0;
    uint32_t type = 0;
    bool dedicated = false;
    bool dying = false;                   // empty and queued for reap(): alloc skips it, reap frees it
    uint32_t gen = 0;                     // bumped whenever the slot is reused: stale Range indices detect it
    std::map<VkDeviceSize, std::pair<VkDeviceSize, uint64_t>> holes;   // offset -> (size, serial it was freed in)
};
// allocator experiment gates (all off by default now: none survived validation, see AGENTS.md 2026-12-18;
// set FNV_VK_ALLOC to replay them): bit0 best-fit holes, bit1 reclaim empty shared blocks, bit2 per-buffer
// recycle, bit3 hole serial = last draw frame, bit4 dedicated exact-size blocks for pool 1,
// bit5 rename rotation ring (reuse the buffer's own matured released ranges -- measured inert 2026-12-18:
// released holes are coalesced or stolen before the owner returns), bit6 menu-open buffer pooling,
// bit7 private reservation ring: renames cycle per-buffer standby slots detached from the hole map, so
// nothing coalesces or steals them (takes precedence over bit5 when on),
// bit8 create-side reservation: dead buffer ranges are held per size (detached from the hole map) and handed
// back to same-size creates once their last draw finished -- menu open/close cycles stop consuming the hole field,
// bit9 size-class rounding: buffer allocations round up to power-of-2 classes and the reserve/hole keys follow.
// Tested 2026-12-18 (r9ab.sh, H700 route teleport A/B): the keying works (3226 distinct sizes -> 91 classes,
// noent misses -70%) but total misses barely move -- they shift to "young" (the maturity gate: the GPU must
// finish drawing from a range before it can be reused is the binding constraint, not size diversity), hits are
// +103/20000, and the ~25% internal waste (+21.5 MB live) makes blocks open sooner (+8 MB committed). Net
// negative; kept gated off.
// bit10 matured holes keep their age: release() merges a freed range only with neighbouring holes that are still young,
// so a long-free hole is not re-stamped young by a small free next to it (per-frame 256 KB transients freed every
// frame kept every block's big hole permanently young: H700 Save 47, 2027-01-01, 96 bytes matured vs 40 MB young
// with the GPU one frame behind, so each burst opened fresh 4 MB blocks: 35 MB live in 51 blocks). Adjacent matured
// holes are merged just before a block would open, and the hole scan retried.
// bit7|bit8: validated 2026-12-18, eliminates the menu-churn ratchet. bit10 (2027-01-01, H700 route A/Bs, same binary,
// fps unchanged): Skyrim Save 47 41 -> 10 blocks (164 -> 40 MB committed, swap 251 -> 75 MB); NV Strip 59/64 -> 25/25
// blocks (216/236 -> 80 MB, swap 179/152 -> 0 MB); FO3 Capital Wasteland 27/27 -> 18/18 (102 -> 66 MB).
static int g_vk_alloc = getenv("FNV_VK_ALLOC") ? atoi(getenv("FNV_VK_ALLOC")) : 384 | 1024;
static const bool g_vk_attr = getenv("FNV_VK_ATTR") != nullptr;
static const int kPrivSlots = 3;   // bit7: slots per renaming buffer: the active one + up to kPrivSlots-1 private standbys
static const int kReservePerSize = 256;                 // bit8: dead ranges kept per buffer size, oldest evicted first (was 64; clone has 46 distinct sizes)
static const VkDeviceSize kReserveMaxBytes = 32 << 20;  // bit8: global soft cap; past it the largest list drains to the holes
static uint32_t g_block_gen = 0;
struct Range { int pool = -1, block = -1; VkDeviceSize off = 0, size = 0; };
// Size-class rounding: round buffer allocations up to power-of-2 classes so the reserve and shared holes
// match across cell boundaries. World exploration creates diverse one-off sizes that never repeat exactly;
// rounding to classes makes them repeat (28000 and 30000 both become 32768), dramatically improving reserve
// hit rates and reducing block opens. Trade-off: ~25% internal waste per allocation, but saves far more in
// committed driver memory (unswappable) from fewer blocks. Only applies to the shared path (< 1 MB);
// larger allocations get dedicated blocks where rounding is irrelevant.
static uint32_t round_size(uint32_t s)
{
    if (!s || !(g_vk_alloc & 512)) return s;   // bit9 off: exact sizes (pre-rounding behaviour); 0 stays 0
    if (s <= 256) return 256;
    if (s <= 512) return 512;
    if (s <= 1024) return 1024;
    if (s <= 2048) return 2048;
    if (s <= 4096) return 4096;
    if (s <= 8192) return 8192;
    if (s <= 16384) return 16384;
    if (s <= 32768) return 32768;
    if (s <= 65536) return 65536;
    if (s <= 131072) return 131072;
    if (s <= 262144) return 262144;
    if (s <= 524288) return 524288;
    return s;   // > 512 KB: dedicated-block territory, no rounding needed
}

struct Tex
{
    uint32_t id = 0, kind = 0, fmt = 0, w = 1, h = 1, depth = 1, levels = 0, usage = 0;
    Fmt f;
    bool render = false;
    bool deferred = false;          // DXT: storage made on the first upload, once its format (ETC2 RGB/RGBA) is known
    bool chained = false;           // built from a pack's mip chain (gfx_texpack.h): the game's own levels ignored
    texstream::State st;            // streaming (gfx_stream.h): st.pk set when its top levels come and go
    uint32_t skip = 0, gw = 1, gh = 1, glevels = 1, layers = 1;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkImage img = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;  // sampled view (with the format's swizzle; depth aspect for depth surfaces)
    Range mem;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    uint64_t used = ~0ull;          // serial of the last frame whose main command buffer touched it
    std::map<uint32_t, VkImageView> att_views;     // render target views: (face << 8 | level) -> view
    VkImageAspectFlags aspect() const
    {
        return f.depth ? VK_IMAGE_ASPECT_DEPTH_BIT | (format == VK_FORMAT_D32_SFLOAT ? 0 : VK_IMAGE_ASPECT_STENCIL_BIT)
                       : VK_IMAGE_ASPECT_COLOR_BIT;
    }
};
struct Buf
{
    uint32_t id = 0, size = 0, kind = 0, usage = 0;
    Range r;
    Range prev;                       // range the last rename released: recycle candidate for the next one
    uint32_t prev_gen = 0;            // gen of prev's block slot when it was released
    std::vector<std::pair<Range, uint32_t>> ring;   // bit5: released ranges kept for rename reuse, oldest first
    std::vector<std::pair<Range, uint64_t>> priv;   // bit7: privately reserved standby slots (never in the hole map), oldest first; second = last-draw serial snapshot
    uint32_t vlo = ~0u, vhi = 0;    // bytes written since the range was allocated
    uint64_t used = ~0ull;          // serial of the last frame that drew from it (stage 4)
};
struct Shader
{
    uint32_t id = 0, stage = 0;
    std::string sha;                        // of the D3D bytecode (pipeline list records name shaders by it)
    D3dShaderInfo info;
    bool ok = false;
    VkShaderModule fs = VK_NULL_HANDLE;     // pixel shaders: the module (one per shader; vertex modules are per pair)
    bool fs_tried = false;
    bool water = false;                     // a water surface pixel shader (OP_CREATE_SHADER flag 0x100)
};
struct Program { VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE; bool ok = false; };

uint64_t hash64(const std::string& s, uint64_t h = 1469598103934665603ull)
{
    for (unsigned char c : s) { h ^= c; h *= 1099511628211ull; }
    return h;
}

#ifdef FNV_VK_GLSLANG
bool glsl_to_spirv(int stage, const std::string& src, std::vector<uint32_t>& spv, std::string& log)
{
    static bool init = (glslang::InitializeProcess(), true);
    (void)init;
    EShLanguage lang = stage == 2 ? EShLangCompute : stage ? EShLangFragment : EShLangVertex;
    glslang::TShader sh(lang);
    const char* s = src.c_str();
    sh.setStrings(&s, 1);
    sh.setEnvInput(glslang::EShSourceGlsl, lang, glslang::EShClientVulkan, 100);
    sh.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_1);
    sh.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_3);
    if (!sh.parse(GetDefaultResources(), 100, false, EShMsgDefault)) { log = sh.getInfoLog(); return false; }
    glslang::TProgram p;
    p.addShader(&sh);
    if (!p.link(EShMsgDefault)) { log = p.getInfoLog(); return false; }
    spv.clear();
    glslang::SpvOptions o;
    o.disableOptimizer = true;
    glslang::GlslangToSpv(*p.getIntermediate(lang), spv, &o);
    return true;
}
#endif

struct Doomed
{
    uint64_t serial;
    VkImage img;
    VkImageView view;
    int pool, block;
    VkFramebuffer fb = VK_NULL_HANDLE;
    std::vector<VkImageView> views;
};

const int kFrames = 2;
struct Frame
{
    VkCommandBuffer main = VK_NULL_HANDLE, upload = VK_NULL_HANDLE;
    bool upload_open = false, submitted = false;
    VkFence fence = VK_NULL_HANDLE;
    VkSemaphore acquired = VK_NULL_HANDLE, rendered = VK_NULL_HANDLE;
    std::vector<VkDescriptorPool> dpools;   // texture descriptor sets of this frame (reset when it is reused)
    size_t dpool = 0;
};
}  // namespace

struct Vk
{
    SDL_Window* win = nullptr;
    VkInstance inst = VK_NULL_HANDLE;
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t family = 0;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties memprops{};
    VkPhysicalDeviceProperties props{};
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    // headless (SDL offscreen) on a device that cannot present to VK_EXT_headless_surface (NVIDIA): frames go to own
    // B8G8R8A8 images (the handhelds' swapchain format, so pipeline records match) and are never shown
    bool nopresent = false;
    uint32_t np_next = 0;
    VkFormat swap_fmt = VK_FORMAT_UNDEFINED;
    VkExtent2D swap_ext{};
    std::vector<VkImage> swap_images;
#ifdef FNV_ANDROID
    // the frame link's AHardwareBuffers as images (android_sdl::link_connect); without a link (adb test runs) plain
    // images nobody shows
    bool an_link = false, an_foreign = false;
    uint32_t an_next = 0;
    std::vector<VkDeviceMemory> an_mem;
    PFN_vkGetSemaphoreFdKHR an_sem_fd = nullptr;
    PFN_vkGetAndroidHardwareBufferPropertiesANDROID an_ahb_props = nullptr;
#endif
    VkCommandPool pool = VK_NULL_HANDLE;
    Frame fr[kFrames];
    uint64_t serial = 0, frames_done = 0;
    bool etc2 = false;
    VkFormat depth_fmt = VK_FORMAT_D24_UNORM_S8_UINT;

    // memory pools: 0 images (device-local), 1 buffers (host-visible, coherent)
    struct Pool { std::vector<Block> blocks; VkDeviceSize block_size; bool buffers; uint32_t buf_type; VkDeviceSize live = 0, committed = 0; };
    Pool pools[2];
    uint64_t pa_create = 0, pa_rename = 0, pf_reap_buf = 0;   // FNV_VK_ATTR=1: per-site pool-1 counters
    uint64_t pa_ring_hit = 0, pa_ring_miss = 0, pa_pool_hit = 0, pa_pool_miss = 0;
    uint64_t pa_priv_hit = 0, pa_priv_miss = 0, pa_priv_over = 0, pa_priv_flush = 0;   // bit7: claim hit/miss, list-full overflow, destroy flush
    uint64_t pa_res_hit = 0, pa_res_miss = 0, pa_res_evict = 0;   // bit8: create claim hit/miss, cap eviction back to the holes
    uint64_t pa_res_push = 0, pa_res_noent = 0, pa_res_young = 0; // bit8 diagnostics: pushes; misses with no entry for the size vs entries too young
    struct ResSizeStat { uint64_t push = 0, hit = 0, evict = 0; VkDeviceSize bytes_push = 0, bytes_hit = 0; };
    std::map<uint32_t, ResSizeStat> res_stats;   // bit8: per-size churn, for the attr histogram
    std::map<uint32_t, std::pair<uint64_t, VkDeviceSize>> alloc_hist;   // diagnostics: shared buffer alloc size -> (count, bytes)
    uint64_t nb_ded = 0, nb_bump = 0; VkDeviceSize ded_bytes = 0;
    uint64_t nb_merge = 0, nb_merge_hit = 0;                            // bit10: matured holes merged; allocations served after a merge       // pool-1 block opens: dedicated (>1MB) vs bump exhaustion
    uint64_t ca_create = 0, ca_rename = 0; VkDeviceSize ca_create_b = 0, ca_rename_b = 0;   // shared allocs by caller
    // block-state diagnostics: at the moment a pool-1 block opens, what did the existing blocks look like?
    uint64_t bs_room = 0, bs_matured = 0, bs_young = 0, bs_holes = 0;   // sums across shared blocks at each open
    uint64_t bs_open_n = 0;                                             // how many opens we logged (FNV_VK_ATTR: first 400)
    const char* alloc_site = "other";                                   // FNV_VK_ATTR: which path is asking (create / rename)
    std::map<uint32_t, std::vector<std::pair<Range, uint64_t>>> buf_reserve;   // bit8: dead buffer ranges by size, oldest first; second = last-draw serial snapshot
    VkDeviceSize reserve_bytes = 0;
    std::map<uint32_t, std::vector<std::pair<Range, uint32_t>>> buf_pool;   // bit6: dead buffer ranges by size
    std::vector<Doomed> doomed;

    std::unordered_map<uint32_t, std::unique_ptr<Tex>> tex;     // id 1: the back buffer
    std::unordered_map<uint32_t, std::unique_ptr<Buf>> bufs;
    std::map<std::vector<uint32_t>, VkSampler> samplers;
    std::map<VkFormat, VkFormatProperties> fmt_props;
    std::vector<Pack> packs;
    uint32_t tex_skip = 1;
    uint32_t tex_max = 256;             // FNV_TEX_MAX: largest side of a texture built from a mip chain (0: no limit)
    uint32_t tex_max_low = 128;         // FNV_TEX_MAX_LOW: the same for normal maps / distant terrain (default FNV_TEX_MAX / 2)
    uint64_t chain_textures = 0, chain_bytes = 0;
    // texture streaming (gfx_stream.h; the logic as in gfx_gles.cpp)
    texstream::Budget bud;
    texstream::Loader loader;
    uint32_t tex_need = 0;                      // OP_TEX_NEED: the next draws' largest texture side (0 unknown)
    std::vector<uint32_t> stream_asks;
    std::deque<texstream::Done> stream_done;
    std::unordered_set<uint32_t> stream_grown;
    uint64_t evict_idle_until = 0;
    // OP_WORLD (Skyrim): the world drawn this frame / the last one; once seen, FNV_TEX_EVICT_ALL's unused-texture
    // eviction waits for a frame after a world frame (a menu hiding the world dropped every world texture, which all
    // streamed back in after the pause menu)
    bool world_seen = false, world_now = false, world_prev = true;
    // FNV_VK_RT_LINEAR=1: 2D colour render targets (one level) with linear tiling where the format allows drawing,
    // sampling and copies that way. On the H700 (no AFBC hardware, blob patched to never use it) optimal-tiled RGBA8
    // sampled 2.2x slower than GLES and linear 1.7x (vkbench): the sampled world targets, reflections, image space.
    bool rt_linear = false;
    uint32_t rt_linear_n = 0, rt_optimal_n = 0;
    bool no_textures = true;

    // D3D state
    uint32_t rs[256] = {};
    uint32_t ss[20][14] = {};
    uint32_t stage_tex[20] = {};
    uint32_t decl = 0, fvf = 0, indices = 0;
    Stream streams[16];
    Target rt[4];
    uint32_t ds = 0;
    int32_t viewport[4] = {0, 0, 1, 1};
    float zmin = 0, zmax = 1;
    int32_t scissor[4] = {0, 0, 0, 0};
    float vsc[256 * 4] = {}, psc[224 * 4] = {};
    int32_t vsi[16 * 4] = {}, psi[16 * 4] = {}, vsb[16] = {}, psb[16] = {};
    uint64_t vver = 1, pver = 1, viver = 1, piver = 1;
    std::unordered_map<uint32_t, std::vector<Elem>> decls, fvf_decls;

    // render pass state: NONE, PENDING (targets chosen, maybe clears to do, not begun), OPEN
    enum { P_NONE, P_PENDING, P_OPEN } pstate = P_NONE;
    struct PassKey
    {
        uint32_t id[5] = {}, face[5] = {}, level[5] = {};
        bool operator==(const PassKey& o) const { return !memcmp(this, &o, sizeof *this); }
    } pkey;
    Tex* patt[5] = {};
    uint32_t pw = 0, ph = 0;
    // World resolution below the interface's (OP_RESIZE words 2-3; FNV_WORLD_RES=WxH overrides), as in the GLES renderer:
    // every render target the size of the back buffer gets a world-size image, the back buffer a world-size stand-in
    // (kWorldBB) that takes its draws until OP_UI_BEGIN, when it is blitted (linear) into the native back buffer once
    // (at present when a frame has no interface); viewports, scissors, clear/fill/stretch rectangles and vPos (u_fcs)
    // are scaled by the bound target's image/D3D size ratio; the substitute depth of the native pass is cleared once.
    static constexpr uint32_t kWorldBB = 0xfffffff0u;
    uint32_t world_w = 0, world_h = 0, bb_dw = 0, bb_dh = 0;
    bool ui_phase = false, ui_depth_clear = false;
    float cur_sx = 1.f, cur_sy = 1.f, cur_fcs[2] = {0, 0};
    uint32_t map_id(uint32_t id) const { return id == 1 && world_w && !ui_phase ? kWorldBB : id; }
    void scale_rect(int32_t* r) const { for (int i = 0; i < 4; ++i) r[i] = (int32_t)((float)r[i] * (i & 1 ? cur_sy : cur_sx) + 0.5f); }
    static void scale_tex_rect(const Tex* t, int32_t* r)
    {
        if (!t->w || !t->h || t->chained || (t->gw == t->w >> t->skip && t->gh == t->h >> t->skip)) return;
        const float sx = (float)t->gw / t->w, sy = (float)t->gh / t->h;
        for (int i = 0; i < 4; ++i) r[i] = (int32_t)((float)r[i] * (i & 1 ? sy : sx) + 0.5f);
    }
    int pncolor = 0;
    uint32_t pclear = 0;                    // bit i: colour i load-op clear; 16 depth, 32 stencil
    // Depth/stencil load/store elision (2026-12-25; FNV_VK_DEPTH_NONE=0 off; needs VK_KHR/EXT_load_store_op_none):
    // Skyrim keeps its depth surface bound through image-space passes that never test or write it, and every pass
    // loaded and stored it (an upper-bound test, FNV_VK_DEPTH_DISCARD, was +5-8% on the H700). A pass's depth mode
    // comes from its first draw: 0 load + store (a draw writes depth or stencil, or depth is cleared), 1 load +
    // STORE_OP_NONE (draws only test), 2 LOAD_OP_NONE + STORE_OP_NONE (no draw touches it). A later draw that needs
    // more ends the pass and continues in a stronger mode (the depth contents are intact in memory: nothing was written).
    bool ds_none = false;                   // the extension is enabled
    int pdmode = 0;                         // the open pass's depth mode
    uint64_t dpass[3] = {}, dsplits = 0;    // passes per mode, mode upgrades
    // what each pass needed last frame (key: its order in the frame + its attachments; the frames repeat): a pass
    // starts in that mode, so the first draw alone (a sky or a full-screen quad before depth-tested geometry) does not
    // make it split; a wrong guess still splits (correct either way)
    std::unordered_map<uint64_t, uint8_t> dhist;
    uint64_t pdkey = 0;                     // the open pass's history key
    uint32_t pdidx = 0;                     // passes begun this frame (continuations after an upgrade excluded)
    uint8_t pdseen = 0;                     // what the open pass's operations needed so far
    bool pdcont = false;                    // the next begin_pass continues an upgraded pass
    VkClearValue pclear_val[5] = {};
    VkRenderPass prp_compat = VK_NULL_HANDLE;
    std::map<std::vector<uint32_t>, VkRenderPass> render_passes;
    std::unordered_map<std::vector<uint64_t>, VkFramebuffer, WordHash> framebuffers;
    std::map<std::pair<uint32_t, uint32_t>, std::unique_ptr<Tex>> sub_depth;   // depth for colour targets larger than theirs

    // pipelines and descriptors
    VkDescriptorSetLayout ubo_layout = VK_NULL_HANDLE, tex_layout = VK_NULL_HANDLE;
    VkPipelineLayout playout = VK_NULL_HANDLE;
    VkPipelineCache pcache = VK_NULL_HANDLE;
    VkDescriptorPool ubo_pool = VK_NULL_HANDLE;
    std::unordered_map<VkBuffer, VkDescriptorSet> ubo_sets;                     // per buffer block
    std::unordered_map<std::vector<uint64_t>, VkPipeline, WordHash> pipelines;
    std::unordered_map<std::vector<uint64_t>, VkDescriptorSet, WordHash> tex_sets;   // this frame's
    std::vector<uint64_t> kbuf, last_key;                                       // key scratch, the last draw's key
    VkPipeline last_pipe = VK_NULL_HANDLE;
    std::unique_ptr<Tex> dummy[3];                                              // 2D, cube, volume
    Range dummy_vb;                                                             // (0, 0, 0, 1) for missing attributes
    bool bgra_vertex = false;
    VkDeviceSize ubo_align = 256;
    uint64_t new_pipelines = 0, saved_pipelines = 0;
    // per-frame transient ring (constants, draw-UP data): a chunk of a buffer block, bump-allocated
    Range tchunk;
    VkDeviceSize tused = 0;
    const VkDeviceSize kChunk = 512u << 10, kSlack = 8192;
    // constants as last written into the ring (re-written when the game changed them or the chunk changed)
    uint32_t ubo_off[4] = {};
    uint64_t ubo_ver[4] = {~0ull, ~0ull, ~0ull, ~0ull};
    uint32_t ubo_cnt[2] = {};
    // command buffer state of this frame
    VkPipeline cur_pipe = VK_NULL_HANDLE;
    VkDescriptorSet cur_set0 = VK_NULL_HANDLE, cur_set1 = VK_NULL_HANDLE;
    uint32_t cur_offs[4] = {~0u, ~0u, ~0u, ~0u};
    float cur_vp[6] = {-1}, cur_aref = -1;
    int32_t cur_sc[4] = {-1};
    uint32_t cur_bias[2] = {~0u, ~0u}, cur_bf = ~0u, cur_st[3] = {~0u, ~0u, ~0u};
    // text overlay
    std::string ov_text, ov_drawn;
    bool ov_left = false, ov_bottom = false, ov_mid = false;   // overlay in the bottom centre (text flag \x04)
    std::unique_ptr<Tex> ov;
    // occlusion depth map (stage 5)
    std::unordered_map<uint32_t, uint32_t> ds_draws;      // draws into each depth surface since its last clear
    struct OccSlot { Range out; VkDescriptorSet set = VK_NULL_HANDLE; uint64_t serial = 0; uint32_t w = 0, h = 0; bool pending = false; };
    OccSlot occ[4];
    VkDescriptorSetLayout occ_layout = VK_NULL_HANDLE;
    VkPipelineLayout occ_playout = VK_NULL_HANDLE;
    VkPipeline occ_pipe = VK_NULL_HANDLE;
    VkSampler occ_smp = VK_NULL_HANDLE;
    int occ_state = 0;                                    // 0 untried, 1 ready, -1 off
    uint64_t occ_done = ~0ull, occ_published = 0;
    uint64_t skip_ff = 0, skip_prog = 0, skip_other = 0, pass_begins = 0, pass_breaks = 0, drawn = 0;
    double pipe_ms = 0;

    // shaders (stage 3)
    std::unordered_map<uint32_t, std::shared_ptr<Shader>> shaders;
    std::map<std::string, std::shared_ptr<Shader>> by_sha;     // never shrinks: Program keys point into it
    std::map<std::pair<const Shader*, const Shader*>, Program> programs;
    std::unordered_map<uint64_t, VkShaderModule> modules;
    // Async SPIR-V compilation (FNV_VK_SHADER_ASYNC, default on): glslang runs on a worker thread; the
    // renderer thread only reads the disk cache and creates VkShaderModules from finished results.
    bool sh_async = !getenv("FNV_VK_SHADER_ASYNC") || atoi(getenv("FNV_VK_SHADER_ASYNC"));
    struct ShJob { uint64_t h = 0; int stage = 0; std::string src; };
    struct ShRes { uint64_t h = 0; int stage = 0; bool good = false; double ms = 0; std::vector<uint32_t> spv; std::string log; std::string src; };
    std::mutex sh_mx; std::condition_variable sh_cv;
    std::deque<ShJob> sh_jobs; std::deque<ShRes> sh_results;
    std::unordered_set<uint64_t> sh_pending;
    bool sh_quit = false; std::thread sh_thread;

    void sh_start()
    {
#ifdef FNV_VK_GLSLANG
        if (sh_async && !sh_thread.joinable()) sh_thread = std::thread([this] { sh_worker_run(); });
#endif
    }
    void sh_worker_run()
    {
#ifndef FNV_VK_GLSLANG
        return;   // no SPIR-V compiler in this build; sh_start() never launches this thread
#else
        for (;;)
        {
            ShJob j;
            {
                std::unique_lock<std::mutex> lk(sh_mx);
                sh_cv.wait(lk, [&] { return sh_quit || !sh_jobs.empty(); });
                if (sh_quit && sh_jobs.empty()) return;
                j = std::move(sh_jobs.front()); sh_jobs.pop_front();
            }
            sh_do(j);
        }
#endif
    }
    // one compile (any thread): glslang, the .spv file, the result for collect_shaders()
    void sh_do(const ShJob& j)
    {
#ifdef FNV_VK_GLSLANG
        {
            ShRes r; r.h = j.h; r.stage = j.stage; r.src = j.src;
            uint64_t t0 = SDL_GetPerformanceCounter();
            r.good = glsl_to_spirv(j.stage, j.src, r.spv, r.log);
            r.ms = (SDL_GetPerformanceCounter() - t0) * 1000.0 / SDL_GetPerformanceFrequency();
            if (r.good)
            {
                char path[600];
                snprintf(path, sizeof path, "%s/%016llx.spv", cache_dir.c_str(), (unsigned long long)j.h);
                std::string tmp = std::string(path) + ".tmp";
                if (FILE* f = fopen(tmp.c_str(), "wb"))
                {
                    bool w = fwrite(r.spv.data(), 4, r.spv.size(), f) == r.spv.size();
                    if (fclose(f) == 0 && w) rename(tmp.c_str(), path); else unlink(tmp.c_str());
                }
            }
            {
                std::lock_guard<std::mutex> lk(sh_mx);
                sh_results.push_back(std::move(r));
            }
        }
#else
        (void)j;
#endif
    }
    // Renderer thread: turn finished compiles into VkShaderModules (draws needing a pending module are skipped).
    void collect_shaders()
    {
        std::deque<ShRes> done;
        {
            std::lock_guard<std::mutex> lk(sh_mx);
            done.swap(sh_results);
        }
        for (auto& r : done)
        {
            sh_pending.erase(r.h);
            if (!r.good)
            {
                ++sh_failed;
                vlog("[vk] %s shader %016llx failed to compile: %.400s\n", r.stage == 2 ? "compute" : r.stage ? "pixel" : "vertex",
                     (unsigned long long)r.h, r.log.c_str());
                char path[600];
                snprintf(path, sizeof path, "%s/%016llx.fail.glsl", cache_dir.c_str(), (unsigned long long)r.h);
                if (FILE* f = fopen(path, "w")) { fputs(r.src.c_str(), f); fputs("\n/* ", f); fputs(r.log.c_str(), f); fputs(" */\n", f); fclose(f); }
                modules[r.h] = VK_NULL_HANDLE;
                continue;
            }
            ++sh_compiled; sh_ms += r.ms;
            VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, r.spv.size() * 4, r.spv.data()};
            VkShaderModule m = VK_NULL_HANDLE;
            ok(vkCreateShaderModule(dev, &ci, nullptr, &m), "vkCreateShaderModule");
            modules[r.h] = m;
        }
    }
    std::string cache_dir;
    bool mediump_ps = !getenv("FNV_GFX_MEDIUMP") || atoi(getenv("FNV_GFX_MEDIUMP"));
    bool blend_drop = getenv("FNV_BLEND_DROP") && atoi(getenv("FNV_BLEND_DROP"));   // blend_drop_mode (gfx_d3dbc.h)
    uint64_t drop_draws = 0;
    uint32_t highp_ps = 0;                                       // pixel shaders kept highp (D3dShaderInfo::needs_highp)
    uint32_t vs = 0, ps = 0;
    uint64_t sh_compiled = 0, sh_cached = 0, sh_failed = 0, prog_ok = 0, prog_bad = 0;
    double sh_ms = 0;

    std::map<std::string, int> warned;
    uint64_t renames_nocopy = 0, nocopy_bytes = 0, copy_bytes = 0;   // renames: DISCARD ones without the old-contents copy; bytes
    uint64_t draws = 0, clears = 0, clears_partial = 0, uploads = 0, upload_bytes = 0, renames = 0, pack_hits = 0,
             pack_misses = 0, inline_uploads = 0;
    double encode_ms = 0;

    void warn(const std::string& w)
    {
        int& n = warned[w];
        if (n++ < 3) vlog("[vk] %s\n", w.c_str());
    }
    Frame& cur() { return fr[serial % kFrames]; }
    VkCommandBuffer main_cb() { return cur().main; }

    // FNV_VK_TIMING=1: GPU time per render pass (and occlusion compute, blits, the final present blit). A bottom-of-pipe
    // timestamp after each item; item time = its stamp minus the previous one (stamp 0 at the frame's start). Read when
    // the frame's fence is waited on, so nothing stalls; every 300 frames "[vkt]" logs ms/frame per item, largest first.
    // Items are keyed by their order in the frame and their attachments (size, colour count, depth, clears).
    static const uint32_t kTimeQueries = 256;
    bool vkt = getenv("FNV_VK_TIMING") && atoi(getenv("FNV_VK_TIMING"));
    // FNV_GFX_DEBUG 64 (as in GLES): every state, descriptor and buffer bind but not the draw itself (GPU idle; CPU-only tests)
    bool nodraw = getenv("FNV_GFX_DEBUG") && (atoi(getenv("FNV_GFX_DEBUG")) & 64);
    VkQueryPool tq[kFrames] = {};
    uint32_t tqn[kFrames] = {};
    VkQueryPool qpool = VK_NULL_HANDLE;   // occlusion queries (OP_QUERY_BEGIN/END, D3DPQ_OCCLUSION)
    std::vector<uint32_t> qpending;       // query ids awaiting a result
    bool qopen[64] = {};                  // BeginQuery issued in the current command buffer
    bool qdefer[64] = {};                 // BEGIN seen, not yet issued (waiting for the first draw)
    bool qsuppressed[64] = {};            // BEGIN skipped; its END is ignored too
    bool qprecise = false;                // occlusionQueryPrecise: exact sample counts (the game reads the count, see
                                          // gfx_gles.cpp query_count_init), else any non-zero value may mean "passed"
    float qscale[64] = {};                // game-size / GL-size area of the target the query ended on
    // water pixels in the main view (pal_occlusion.h g_pal_water_*): a query per water surface draw into the colour
    // target the occlusion map was last taken with (occ_main_rt), per frame slot; reset at the frame's start
    static const uint32_t kWaterQueries = 32;
    VkQueryPool wq[kFrames] = {};
    uint32_t wqn[kFrames] = {};
    uint64_t wq_serial[kFrames] = {};
    uint32_t occ_main_rt = 0;
    void wcollect(uint32_t i)                                  // frame slot i finished on the GPU
    {
        if (!wq[i] || !wq_serial[i] || !occ_main_rt || !qprecise) return;   // imprecise counts (1 per passing draw): unpublished
        uint64_t sum = 0;
        if (wqn[i])
        {
            uint64_t res[kWaterQueries];
            if (vkGetQueryPoolResults(dev, wq[i], 0, wqn[i], sizeof res, res, 8, VK_QUERY_RESULT_64_BIT) != VK_SUCCESS) return;
            for (uint32_t k = 0; k < wqn[i]; ++k) sum += res[k];
        }
        g_pal_water_samples.store((uint32_t)std::min<uint64_t>(sum, 0xffffffffu), std::memory_order_relaxed);
        g_pal_water_draws.store(wqn[i], std::memory_order_relaxed);
        g_pal_water_frame.store((uint32_t)wq_serial[i], std::memory_order_release);
        wq_serial[i] = 0;
    }
    void query_begin(uint32_t id)
    {
        if (!qpool || id >= 64 || qopen[id] || qdefer[id]) return;
        static const bool qlog = getenv("FNV_OCC_LOG") && atoi(getenv("FNV_OCC_LOG"));
        static int qlogged = 0;
        for (int i = 0; i < 64; ++i)   // one open query at a time: the blob faults on overlapping queries
            if (qopen[i] || qdefer[i])
            {
                if (qlog && qlogged < 100) { ++qlogged; vlog("[vk] occlusion query %u: begin dropped (query %d open)\n", id, i); }
                qsuppressed[id] = true;
                return;
            }
        for (uint32_t p : qpending)   // previous result not collected yet: resetting would fault the driver
            if (p == id) { qsuppressed[id] = true; return; }
        qdefer[id] = true;   // issued at the first draw, so Begin/End always share a command buffer
    }
    void query_flush()   // first draw of the frame: issue deferred begins before the pass opens
    {
        for (int id = 0; id < 64; ++id)
            if (qdefer[id])
            {
                close_pass();   // vkCmdResetQueryPool must be outside a render pass
                vkCmdResetQueryPool(main_cb(), qpool, id, 1);
                vkCmdBeginQuery(main_cb(), qpool, id, qprecise ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
                qdefer[id] = false;
                qopen[id] = true;
            }
    }
    void query_end(uint32_t id)
    {
        if (!qpool || id >= 64) return;
        if (qsuppressed[id]) { qsuppressed[id] = false; return; }
        if (qdefer[id]) { qdefer[id] = false; return; }   // no draws counted
        if (!qopen[id]) return;   // END without a seen BEGIN: ignore (driver faults on it)
        vkCmdEndQuery(main_cb(), qpool, id);
        qopen[id] = false;
        qscale[id] = cur_sx > 0 && cur_sy > 0 ? 1.f / (cur_sx * cur_sy) : 1.f;
        qpending.push_back(id);
    }
    void query_close_all()   // before vkEndCommandBuffer: a query must not straddle Present
    {
        for (int id = 0; id < 64; ++id)
        {
            qdefer[id] = false;
            if (qopen[id])
            {
                vkCmdEndQuery(main_cb(), qpool, id);
                qopen[id] = false;
                qscale[id] = cur_sx > 0 && cur_sy > 0 ? 1.f / (cur_sx * cur_sy) : 1.f;
                qpending.push_back(id);
            }
        }
    }
    void query_poll()   // publish finished results into the PAL slots (pal_d3d9.h); called after submit
    {
        for (size_t i = 0; i < qpending.size();)
        {
            uint64_t res = 0;
            VkResult r = vkGetQueryPoolResults(dev, qpool, qpending[i], 1, sizeof(uint64_t), &res, sizeof(uint64_t),
                                               VK_QUERY_RESULT_64_BIT);
            if (r != VK_SUCCESS) { ++i; continue; }
            const float sc = qscale[qpending[i]] > 0 ? qscale[qpending[i]] : 1.f;
            g_pal_query_result[qpending[i]].store((uint32_t)((double)res * sc + 0.5), std::memory_order_release);
            g_pal_query_seq[qpending[i]].fetch_add(1, std::memory_order_release);
            qpending.erase(qpending.begin() + i);
        }
    }
    std::vector<std::string> tlab[kFrames];
    std::map<std::string, std::pair<double, uint64_t>> tagg;   // label -> GPU ms total, occurrences
    double tframe_ms = 0;
    uint64_t tframes = 0;
    uint32_t tpass_in_frame = 0;
    uint64_t tdraws_pass = 0;
    std::string tcur;                                          // label of the open pass
    uint64_t tverts_pass = 0, tbig = 0;
    uint32_t tbig_vs = 0, tbig_ps = 0;
    std::map<std::string, uint64_t> tverts;                    // label -> vertices (index count x instances)
    std::map<std::string, std::string> tbigs;                  // label -> its largest draw's shaders
    std::map<std::string, std::pair<uint32_t, uint32_t>> tbig_ids;   // label -> (vs, ps) of its largest draw
    void tdump(uint32_t id, const char* kind)                  // the translated GLSL, for reading what a pass does
    {
        auto it = shaders.find(id);
        if (it == shaders.end() || !it->second) return;
        std::string path = cache_dir + "/vkt_" + kind + "_" + std::to_string(id) + ".glsl";
        if (FILE* f = fopen(path.c_str(), "wb")) { fputs(it->second->info.glsl.c_str(), f); fclose(f); }
    }
    std::map<std::string, uint64_t> tdraws;                    // label -> draws in it (total)
    void tstamp(VkCommandBuffer cb, const std::string& label)
    {
        uint32_t i = serial % kFrames;
        if (!vkt || !tq[i] || tqn[i] >= kTimeQueries) return;
        vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, tq[i], tqn[i]++);
        tlab[i].push_back(label);
    }
    void tcollect(uint32_t i)                                  // frame slot i finished on the GPU
    {
        if (!vkt || !tq[i] || tqn[i] < 2) { tqn[i] = 0; tlab[i].clear(); return; }
        std::vector<uint64_t> ts(tqn[i]);
        if (vkGetQueryPoolResults(dev, tq[i], 0, tqn[i], ts.size() * 8, ts.data(), 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
        {
            double ns = props.limits.timestampPeriod;
            for (uint32_t k = 1; k < tqn[i]; ++k)
            {
                auto& a = tagg[tlab[i][k]];
                a.first += (double)(ts[k] - ts[k - 1]) * ns / 1e6;
                ++a.second;
            }
            tframe_ms += (double)(ts[tqn[i] - 1] - ts[0]) * ns / 1e6;
            if (++tframes % 300 == 0)
            {
                std::vector<std::pair<std::string, std::pair<double, uint64_t>>> v(tagg.begin(), tagg.end());
                std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second.first > b.second.first; });
                vlog("[vkt] GPU %.2f ms/frame over %llu frames (main command buffer, start to present blit)\n",
                     tframe_ms / 300, (unsigned long long)tframes);
                for (size_t k = 0; k < v.size() && k < 4; ++k)
                    if (tbig_ids.count(v[k].first)) { tdump(tbig_ids[v[k].first].first, "vs"); tdump(tbig_ids[v[k].first].second, "ps"); }
                for (size_t k = 0; k < v.size() && k < 14; ++k)
                    vlog("[vkt]   %6.2f ms/frame  %5.2f x/frame  %6.0f draws %8.0f verts/frame  %s  (%s)\n", v[k].second.first / 300,
                         v[k].second.second / 300.0, tdraws[v[k].first] / 300.0, tverts[v[k].first] / 300.0, v[k].first.c_str(),
                         tbigs[v[k].first].c_str());
                tagg.clear();
                tdraws.clear();
                tverts.clear();
                tframe_ms = 0;
            }
        }
        tqn[i] = 0;
        tlab[i].clear();
    }
    VkCommandBuffer upload_cb()
    {
        Frame& f = cur();
        if (!f.upload_open)
        {
            vkResetCommandBuffer(f.upload, 0);
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
            vkBeginCommandBuffer(f.upload, &bi);
            f.upload_open = true;
        }
        return f.upload;
    }

    // ---- formats ----------------------------------------------------------------------------------------------------
    const VkFormatProperties& fprops(VkFormat f)
    {
        auto it = fmt_props.find(f);
        if (it != fmt_props.end()) return it->second;
        VkFormatProperties p{};
        vkGetPhysicalDeviceFormatProperties(pd, f, &p);
        return fmt_props[f] = p;
    }
    bool supports(VkFormat f, VkFormatFeatureFlags want) { return (fprops(f).optimalTilingFeatures & want) == want; }

    Fmt format_of(uint32_t f, bool target)
    {
        Fmt m;
        auto sw = [&](VkComponentSwizzle r, VkComponentSwizzle g, VkComponentSwizzle b, VkComponentSwizzle a) { m.swz = {r, g, b, a}; };
        switch (f)
        {
        case 21: break;                                                         // A8R8G8B8: BGRA bytes
        case 22: sw(R, G, B, ONE); break;                                       // X8R8G8B8
        case 32: m.vk = VK_FORMAT_R8G8B8A8_UNORM; break;                        // A8B8G8R8
        case 33: m.vk = VK_FORMAT_R8G8B8A8_UNORM; sw(R, G, B, ONE); break;
        case 23: m.vk = VK_FORMAT_R5G6B5_UNORM_PACK16; m.bpp = 2; break;        // same bit layout as D3D
        case 24: m.vk = VK_FORMAT_A1R5G5B5_UNORM_PACK16; m.bpp = 2; sw(R, G, B, ONE); break;
        case 25: m.vk = VK_FORMAT_A1R5G5B5_UNORM_PACK16; m.bpp = 2; break;
        case 26: m.vk = VK_FORMAT_B4G4R4A4_UNORM_PACK16; m.bpp = 2; sw(G, R, A, B); break;   // A4R4G4B4: B4G4R4A4 bits, swizzled
        case 28: m.vk = VK_FORMAT_R8_UNORM; m.bpp = 1; sw(ZERO, ZERO, ZERO, R); break;      // A8
        case 50: m.vk = VK_FORMAT_R8_UNORM; m.bpp = 1; sw(R, R, R, ONE); break;             // L8
        case 51: m.vk = VK_FORMAT_R8G8_UNORM; m.bpp = 2; sw(R, R, R, G); break;             // A8L8
        case 31: m.vk = VK_FORMAT_A2B10G10R10_UNORM_PACK32; break;
        case 35: m.vk = VK_FORMAT_A2B10G10R10_UNORM_PACK32; sw(B, G, R, A); break;          // A2R10G10B10
        case 36: m.vk = VK_FORMAT_R16G16B16A16_UNORM; m.bpp = 8; break;
        case 111: m.vk = VK_FORMAT_R16_SFLOAT; m.bpp = 2; break;
        case 112: m.vk = VK_FORMAT_R16G16_SFLOAT; m.bpp = 4; break;
        case 113: m.vk = VK_FORMAT_R16G16B16A16_SFLOAT; m.bpp = 8; break;
        case 114: m.vk = VK_FORMAT_R32_SFLOAT; m.bpp = 4; break;
        case 115: m.vk = VK_FORMAT_R32G32_SFLOAT; m.bpp = 8; break;
        case 116: m.vk = VK_FORMAT_R32G32B32A32_SFLOAT; m.bpp = 16; break;
        case 71: case 73: case 75: case 77: case 79: case 80: case 82: case 83: m.vk = depth_fmt; m.depth = true; break;
        default:
            if (f == F_INTZ) { m.vk = depth_fmt; m.depth = true; }
            else if (f == F_NULL) m.none = true;
            else if (f == F_DXT1 || f == F_DXT2 || f == F_DXT3 || f == F_DXT4 || f == F_DXT5 || f == F_ATI1 || f == F_ATI2)
                { m.conv = C_BLOCK; m.vk = VK_FORMAT_R8G8B8A8_UNORM; }
            else warn("texture format " + std::to_string(f) + " unknown: treated as A8R8G8B8");
            break;
        }
        if (m.depth) return m;
        // FNV_GFX_HDR8: half-float render targets stored as 8-bit (half the bandwidth; HDR above 1.0 clips)
        static bool hdr8 = getenv("FNV_GFX_HDR8") && atoi(getenv("FNV_GFX_HDR8"));
        if (target && hdr8 && m.vk == VK_FORMAT_R16G16B16A16_SFLOAT) { m.vk = VK_FORMAT_B8G8R8A8_UNORM; m.bpp = 4; }
        // render targets: attachments need an identity swizzle-compatible colour format; 16-bit D3D formats become
        // BGRA8 (data converted on upload)
        VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | (target ? VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT : 0);
        if (target && m.bpp == 2 && m.vk != VK_FORMAT_R16_SFLOAT && m.vk != VK_FORMAT_R8G8_UNORM)
        {
            m.vk = VK_FORMAT_B8G8R8A8_UNORM; m.conv = C_16TO8;
            m.swz = f == 24 ? VkComponentMapping{R, G, B, ONE} : VkComponentMapping{R, G, B, A};
        }
        if (!supports(m.vk, need))
        {
            warn("format " + std::to_string(m.vk) + " (D3D " + std::to_string(f) + (target ? ", target" : "") +
                 ") unsupported: BGRA8, uploads dropped");
            m.vk = VK_FORMAT_B8G8R8A8_UNORM;
            m.conv = C_DROP;
        }
        return m;
    }

    // ---- memory -----------------------------------------------------------------------------------------------------
    uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want, VkMemoryPropertyFlags prefer = 0)
    {
        for (int pass = 0; pass < 2; ++pass)
            for (uint32_t i = 0; i < memprops.memoryTypeCount; ++i)
            {
                VkMemoryPropertyFlags need = pass == 0 ? want | prefer : want;
                if ((bits & (1u << i)) && (memprops.memoryTypes[i].propertyFlags & need) == need) return i;
            }
        return ~0u;
    }
    int new_block(int p, VkDeviceSize size, uint32_t type, bool dedicated)   // the block's index, -1 on failure
    {
        Pool& pl = pools[p];
        Block b;
        b.size = size; b.type = type; b.dedicated = dedicated;
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, size, type};
        if (pl.buffers)
        {
            VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            bi.size = size;
            bi.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                       VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            if (!ok(vkCreateBuffer(dev, &bi, nullptr, &b.buf), "vkCreateBuffer")) return -1;
            VkMemoryRequirements rq;
            vkGetBufferMemoryRequirements(dev, b.buf, &rq);
            ai.allocationSize = rq.size;
        }
        if (!ok(vkAllocateMemory(dev, &ai, nullptr, &b.mem), "vkAllocateMemory"))
        {
            if (b.buf) vkDestroyBuffer(dev, b.buf, nullptr);
            return -1;
        }
        if (pl.buffers)
        {
            vkBindBufferMemory(dev, b.buf, b.mem, 0);
            void* p = nullptr;
            if (!ok(vkMapMemory(dev, b.mem, 0, VK_WHOLE_SIZE, 0, &p), "vkMapMemory")) return -1;
            b.map = (uint8_t*)p;
        }
        pl.committed += ai.allocationSize;
        // reuse a dead slot (a freed dedicated block) so Range::block indices stay small
        for (size_t i = 0; i < pl.blocks.size(); ++i)
            if (!pl.blocks[i].mem && !pl.blocks[i].size) { pl.blocks[i] = std::move(b); pl.blocks[i].gen = ++g_block_gen; return (int)i; }
        pl.blocks.push_back(std::move(b));
        pl.blocks.back().gen = ++g_block_gen;
        return (int)pl.blocks.size() - 1;
    }
    // bit10: merge runs of adjacent matured holes in the shared blocks (their age stays matured); true if any merged
    bool merge_matured(Pool& pl, uint32_t type)
    {
        bool any = false;
        for (auto& b : pl.blocks)
        {
            if (!b.mem || b.dedicated || b.dying || b.type != type || b.holes.size() < 2) continue;
            for (auto h = b.holes.begin(); h != b.holes.end();)
            {
                auto n = std::next(h);
                if (n == b.holes.end()) break;
                if (h->first + h->second.first == n->first && h->second.second < frames_done && n->second.second < frames_done)
                {
                    h->second.first += n->second.first;
                    h->second.second = std::max(h->second.second, n->second.second);
                    b.holes.erase(n);
                    any = true;
                    ++nb_merge;
                    continue;          // the grown hole may touch the next one too
                }
                h = n;
            }
            // a hole that reaches the bump top gives the space back to the bump pointer
            if (!b.holes.empty())
            {
                auto last = std::prev(b.holes.end());
                if (last->first + last->second.first == b.top && last->second.second < frames_done) { b.top = last->first; b.holes.erase(last); any = true; }
            }
        }
        return any;
    }
    bool alloc_fit(int p, VkDeviceSize size, VkDeviceSize align, uint32_t type, Range& r)
    {
        // the second pass of alloc() after merge_matured: holes and bump space only (the caller opens a block on false)
        Pool& pl = pools[p];
        for (size_t i = 0; i < pl.blocks.size(); ++i)
        {
            Block& b = pl.blocks[i];
            if (!b.mem || b.dedicated || b.dying || b.type != type) continue;
            for (auto h = b.holes.begin(); h != b.holes.end(); ++h)
            {
                VkDeviceSize ho = h->first, hs = h->second.first;
                uint64_t hf = h->second.second;
                VkDeviceSize o = (ho + align - 1) & ~(align - 1);
                if (hf >= frames_done || o + size > ho + hs) continue;
                b.holes.erase(h);
                if (o > ho) b.holes[ho] = {o - ho, hf};
                if (o + size < ho + hs) b.holes[o + size] = {ho + hs - (o + size), hf};
                b.live += size; pl.live += size;
                r.block = (int)i; r.off = o; r.size = size;
                ++nb_merge_hit;
                return true;
            }
            VkDeviceSize o = (b.top + align - 1) & ~(align - 1);
            if (o + size <= b.size)
            {
                if (o > b.top) b.holes[b.top] = {o - b.top, 0};
                b.top = o + size; b.live += size; pl.live += size;
                r.block = (int)i; r.off = o; r.size = size;
                ++nb_merge_hit;
                return true;
            }
        }
        return false;
    }
    Range alloc(int p, VkDeviceSize size, VkDeviceSize align, uint32_t type_bits)
    {
        Pool& pl = pools[p];
        Range r;
        r.pool = p;
        if (!size) size = 4;
        if (align < 16) align = 16;
        uint32_t type = pl.buffers ? pl.buf_type : mem_type(type_bits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (type == ~0u) type = mem_type(type_bits, 0);
        if (size > pl.block_size / 4)                               // big: a block of its own
        {
            if (p == 1) { ++nb_ded; ded_bytes += size;
                if (g_vk_attr && bs_open_n < 400) { ++bs_open_n; vlog("[vk] block-open #%llu: dedicated %llu bytes (%s), serial %llu, done %llu\n",
                    (unsigned long long)bs_open_n, (unsigned long long)size, alloc_site, (unsigned long long)serial, (unsigned long long)frames_done); } }
            r.block = new_block(p, size, type, true);
            if (r.block < 0) return r;
            pl.blocks[r.block].top = size; pl.blocks[r.block].live = size;
            r.off = 0; r.size = size;
            pl.live += size;
            return r;
        }
        size = (size + 15) & ~(VkDeviceSize)15;
        if (g_vk_alloc & 1)
        {
            // best fit among matured holes first: first-fit-in-creation-order fragments badly under churn
            // (menu render targets interleaved with variable-size mip images shred the bump space)
            int bb = -1; VkDeviceSize bho = 0, bhsz = 0;
            for (size_t i = 0; i < pl.blocks.size(); ++i)
            {
                Block& b = pl.blocks[i];
                if (!b.mem || b.dedicated || b.dying || b.type != type) continue;
                for (auto h = b.holes.begin(); h != b.holes.end(); ++h)
                {
                    VkDeviceSize ho = h->first, hs = h->second.first;
                    uint64_t hf = h->second.second;
                    VkDeviceSize o = (ho + align - 1) & ~(align - 1);
                    if (hf >= frames_done || o + size > ho + hs) continue;
                    if (bb < 0 || hs < bhsz) { bb = (int)i; bho = ho; bhsz = hs; }
                }
            }
            if (bb >= 0)
            {
                Block& b = pl.blocks[bb];
                auto h = b.holes.find(bho);
                VkDeviceSize ho = bho, hs = bhsz;
                uint64_t hf = h->second.second;
                VkDeviceSize o = (ho + align - 1) & ~(align - 1);
                b.holes.erase(h);
                if (o > ho) b.holes[ho] = {o - ho, hf};
                if (o + size < ho + hs) b.holes[o + size] = {ho + hs - (o + size), hf};
                b.live += size; pl.live += size;
                r.block = bb; r.off = o; r.size = size;
                return r;
            }
        }
        for (size_t i = 0; i < pl.blocks.size(); ++i)
        {
            Block& b = pl.blocks[i];
            if (!b.mem || b.dedicated || b.dying || b.type != type) continue;
            for (auto h = b.holes.begin(); h != b.holes.end(); ++h)
            {
                VkDeviceSize ho = h->first, hs = h->second.first;
                uint64_t hf = h->second.second;
                VkDeviceSize o = (ho + align - 1) & ~(align - 1);
                if (hf >= frames_done || o + size > ho + hs) continue;     // maybe still in use, or too small
                b.holes.erase(h);
                if (o > ho) b.holes[ho] = {o - ho, hf};
                if (o + size < ho + hs) b.holes[o + size] = {ho + hs - (o + size), hf};
                b.live += size; pl.live += size;
                r.block = (int)i; r.off = o; r.size = size;
                return r;
            }
            VkDeviceSize o = (b.top + align - 1) & ~(align - 1);
            if (o + size <= b.size)
            {
                if (o > b.top) b.holes[b.top] = {o - b.top, 0};
                b.top = o + size; b.live += size; pl.live += size;
                r.block = (int)i; r.off = o; r.size = size;
                return r;
            }
        }
        if ((g_vk_alloc & 1024) && merge_matured(pl, type) && alloc_fit(p, size, align, type, r))   // bit10: retry once merged
            return r;
        if (p == 1)
        {
            ++nb_bump;
            if (g_vk_attr && bs_open_n < 400)   // log the opens: what did the existing blocks look like?
            {
                ++bs_open_n;
                VkDeviceSize room = 0, mat = 0, yng = 0, big = 0; uint64_t hn = 0;
                for (auto& b : pl.blocks)
                {
                    if (!b.mem || b.dedicated || b.dying || b.type != type) continue;
                    VkDeviceSize r = (b.top + 15) & ~(VkDeviceSize)15;
                    if (r < b.size) room += b.size - r;
                    for (auto& h : b.holes) { ++hn; if (h.second.second < frames_done) { mat += h.second.first; big = std::max(big, h.second.first); } else yng += h.second.first; }
                }
                bs_room += room; bs_matured += mat; bs_young += yng; bs_holes += hn;
                vlog("[vk] block-open #%llu: size %llu (%s), room %llu, matured %llu bytes (largest %llu), young %llu bytes, %llu holes in %zu blocks; "
                     "live %.1f MB, reserve %.1f MB; serial %llu, done %llu\n",
                     (unsigned long long)bs_open_n, (unsigned long long)size, alloc_site, (unsigned long long)room,
                     (unsigned long long)mat, (unsigned long long)big, (unsigned long long)yng, (unsigned long long)hn, pl.blocks.size(),
                     pl.live / 1048576.0, reserve_bytes / 1048576.0, (unsigned long long)serial, (unsigned long long)frames_done);
            }
        }
        int bi = new_block(p, pl.block_size, type, false);
        if (bi < 0) return r;
        Block& b = pl.blocks[bi];
        b.top = size; b.live = size; pl.live += size;
        r.block = bi; r.off = 0; r.size = size;
        return r;
    }
    void release(Range& r, uint64_t last_draw = ~0ull)      // the GPU may still use it in frames up to `serial`
    {
        if (r.block < 0) return;
        Pool& pl = pools[r.pool];
        Block& b = pl.blocks[r.block];
        pl.live -= r.size;
        if (b.dedicated) { doomed.push_back({serial, VK_NULL_HANDLE, VK_NULL_HANDLE, r.pool, r.block}); r.block = -1; return; }
        VkDeviceSize off = r.off, sz = r.size;
        // the gate only has to outlive the frames that drew from the range, not the release frame: a range whose
        // last draw already completed is reusable at once (alloc-before-free churn otherwise taxes every rename/swap)
        uint64_t f = serial;
        if ((g_vk_alloc & 8) && last_draw != ~0ull) f = std::min(serial, last_draw);
        b.live -= sz;
        const bool keep_age = (g_vk_alloc & 1024) != 0;   // bit10: never merge into (and re-stamp) a matured hole
        auto next = b.holes.lower_bound(off);
        if (next != b.holes.end() && next->first == off + sz && !(keep_age && next->second.second < frames_done))
        { sz += next->second.first; f = std::max(f, next->second.second); b.holes.erase(next); }
        auto prev = b.holes.lower_bound(off);
        if (prev != b.holes.begin())
        {
            --prev;
            if (prev->first + prev->second.first == off && !(keep_age && prev->second.second < frames_done))
            { off = prev->first; sz += prev->second.first; f = std::max(f, prev->second.second); b.holes.erase(prev); }
        }
        b.holes[off] = {sz, f};
        // an empty shared block is never needed again: queue it for reap so committed memory comes back
        if ((g_vk_alloc & 2) && b.live == 0 && !b.dying) { b.dying = true; doomed.push_back({serial, VK_NULL_HANDLE, VK_NULL_HANDLE, r.pool, r.block}); }
        r.block = -1;
    }
    // a rename releases the old range and allocates the new one in the same instant: the freed hole matures ~2
    // frames later, too late for this buffer's next write, so every rename in a churn burst burns fresh space.
    // Keep the just-released range per buffer and claim it directly once matured (same block generation, exact size).
    Range recycle(Buf& b)
    {
        Range r;
        if (!(g_vk_alloc & 4) || b.prev.block < 0 || !b.prev_gen) return r;
        Pool& pl = pools[1];
        if ((size_t)b.prev.block >= pl.blocks.size()) return r;
        Block& bl = pl.blocks[b.prev.block];
        if (bl.gen != b.prev_gen || !bl.mem || bl.dying) return r;
        auto h = bl.holes.find(b.prev.off);
        if (h == bl.holes.end() || h->second.first != b.prev.size || h->second.second >= frames_done) return r;
        bl.holes.erase(h);
        bl.live += b.prev.size; pl.live += b.prev.size;
        r = b.prev;
        b.prev = Range(); b.prev_gen = 0;
        return r;
    }
    // claim a released range's hole when it is still intact (same block generation, exact size) and matured
    bool claim_hole(Range& r, uint32_t gen)
    {
        Pool& pl = pools[r.pool];
        if (r.block < 0 || (size_t)r.block >= pl.blocks.size()) return false;
        Block& b = pl.blocks[r.block];
        if (b.gen != gen || !b.mem || b.dying) return false;
        auto h = b.holes.find(r.off);
        if (h == b.holes.end() || h->second.first != r.size || h->second.second >= frames_done) return false;
        b.holes.erase(h);
        b.live += r.size; pl.live += r.size;
        return true;
    }
    // GLES handed every D3D buffer to the driver individually and never fragmented under rename churn; mirror that
    // for pool 1 when gated: exact-size dedicated blocks, freed wholesale by reap (suballocation stays images-only)
    Range alloc_buf(uint32_t size)
    {
        auto& ah = alloc_hist[size]; ah.first++; ah.second += size;   // diagnostics: what the shared path is asked for
        if (g_vk_alloc & 16)
        {
            Range r; r.pool = 1;
            r.block = new_block(1, size, pools[1].buf_type, true);
            if (r.block >= 0)
            {
                Block& b = pools[1].blocks[r.block];
                b.top = b.live = size; pools[1].live += size;
                r.off = 0; r.size = size;
                return r;
            }
        }
        return alloc(1, round_size(size), 16, 0);   // bit9: class-rounded, so holes and reserve entries are shared across the whole class
    }
    // bit8: a dead range leaves the buffer and waits in the reserve; it goes back to the shared holes only on
    // cap pressure (oldest first) -- while it waits nothing can coalesce or steal it
    void reserve_drop(uint32_t size, std::vector<std::pair<Range, uint64_t>>& lst, size_t i)
    {
        reserve_bytes -= lst[i].first.size;
        release(lst[i].first, lst[i].second);
        lst.erase(lst.begin() + i);
        ++pa_res_evict;
        res_stats[size].evict++;
    }
    void reserve_push(uint32_t size, Range r, uint64_t used)
    {
        if (r.block < 0) return;
        auto& lst = buf_reserve[size];
        lst.push_back({r, used});
        reserve_bytes += r.size;
        ++pa_res_push;
        res_stats[size].push++;
        res_stats[size].bytes_push += r.size;
        while (lst.size() > (size_t)kReservePerSize) reserve_drop(size, lst, 0);
        if (reserve_bytes > kReserveMaxBytes)   // global cap: drain the largest list oldest-first until under it
            for (;;)
            {
                uint32_t big_key = 0; std::vector<std::pair<Range, uint64_t>>* big = nullptr; size_t big_n = 0;
                for (auto& kv : buf_reserve) if (kv.second.size() > big_n) { big_n = kv.second.size(); big = &kv.second; big_key = kv.first; }
                if (!big || big->empty() || reserve_bytes <= kReserveMaxBytes) break;
                reserve_drop(big_key, *big, 0);
            }
    }
    uint8_t* ptr(const Range& r) { return pools[r.pool].blocks[r.block].map + r.off; }
    VkBuffer vkbuf(const Range& r) { return pools[r.pool].blocks[r.block].buf; }
    void reap()                                             // destroy what the GPU has finished with
    {
        size_t k = 0;
        for (size_t i = 0; i < doomed.size(); ++i)
        {
            Doomed& d = doomed[i];
            if (d.serial >= frames_done) { if (k != i) doomed[k] = std::move(d); ++k; continue; }
            if (d.fb) vkDestroyFramebuffer(dev, d.fb, nullptr);
            for (VkImageView v : d.views) vkDestroyImageView(dev, v, nullptr);
            if (d.view) vkDestroyImageView(dev, d.view, nullptr);
            if (d.img) vkDestroyImage(dev, d.img, nullptr);
            if (d.block >= 0)
            {
                Block& b = pools[d.pool].blocks[d.block];
                if (d.pool == 1) ++pf_reap_buf;
                pools[d.pool].committed -= b.size;
                if (b.buf) vkDestroyBuffer(dev, b.buf, nullptr);
                vkFreeMemory(dev, b.mem, nullptr);
                b = Block();                                // dead slot
            }
        }
        doomed.resize(k);
    }

    // ---- frames -------------------------------------------------------------------------------------------------------
    void begin_frame()
    {
        pdidx = 0;   // depth-mode history keys count passes from the frame's start
        collect_shaders();
        pj_collect();
        warm_step();
        Frame& f = cur();
        if (f.submitted)
        {
            vkWaitForFences(dev, 1, &f.fence, VK_TRUE, UINT64_MAX);   // frame serial - kFrames
            f.submitted = false;
            tcollect(serial % kFrames);
            wcollect(serial % kFrames);
            frames_done = std::max(frames_done, serial - kFrames + 1);
        }
        for (int i = 1; i < kFrames; ++i)                   // a later frame may be done too
        {
            Frame& o = fr[(serial + kFrames - i) % kFrames];
            if (o.submitted && vkGetFenceStatus(dev, o.fence) == VK_SUCCESS) frames_done = std::max(frames_done, serial - i + 1);
        }
        reap();
        for (VkDescriptorPool p : f.dpools) vkResetDescriptorPool(dev, p, 0);
        f.dpool = 0;
        tex_sets.clear();
        cur_pipe = VK_NULL_HANDLE; cur_set0 = cur_set1 = VK_NULL_HANDLE; dyn_reset();
        for (auto& o : cur_offs) o = ~0u;
        cur_vp[0] = -1; cur_sc[0] = -1; cur_aref = -1; cur_bias[0] = ~0u; cur_bf = ~0u; cur_fcs[0] = -1;
        for (auto& x : cur_st) x = ~0u;
        vkResetCommandBuffer(f.main, 0);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        vkBeginCommandBuffer(f.main, &bi);
        f.upload_open = false;
        if (wq[serial % kFrames])
        {
            vkCmdResetQueryPool(f.main, wq[serial % kFrames], 0, kWaterQueries);
            wqn[serial % kFrames] = 0;
            wq_serial[serial % kFrames] = serial;
        }
        if (vkt && tq[serial % kFrames])
        {
            vkCmdResetQueryPool(f.main, tq[serial % kFrames], 0, kTimeQueries);
            tqn[serial % kFrames] = 0;
            tlab[serial % kFrames].clear();
            tstamp(f.main, "start");
            tpass_in_frame = 0;
        }
        stream_frame();
    }

    void barrier(VkCommandBuffer cb, Tex* t, VkImageLayout to, VkAccessFlags dst_access, VkPipelineStageFlags dst_stage)
    {
        if (t->layout == to) return;
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcAccessMask = t->layout == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : VK_ACCESS_MEMORY_WRITE_BIT;
        b.dstAccessMask = dst_access;
        b.oldLayout = t->layout;
        b.newLayout = to;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = t->img;
        b.subresourceRange = {t->aspect(), 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, dst_stage, 0, 0, nullptr, 0, nullptr, 1, &b);
        t->layout = to;
    }
    // a transfer command on `t` in the main command buffer (outside any render pass)
    VkCommandBuffer touch(Tex* t) { close_pass(); t->used = serial; return main_cb(); }

    // ---- textures -----------------------------------------------------------------------------------------------------
    bool make_image(Tex* t, VkFormat format)
    {
        t->format = format;
        VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ii.flags = t->kind == 1 ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
        ii.imageType = t->kind == 2 ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
        ii.format = format;
        ii.extent = {t->gw, t->gh, t->kind == 2 ? t->depth : 1};
        ii.mipLevels = t->glevels;
        ii.arrayLayers = t->layers;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        if (t->render) ii.usage |= t->f.depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        bool linear = false;
        if (rt_linear && t->render && !t->f.depth && ii.imageType == VK_IMAGE_TYPE_2D && !ii.flags && ii.mipLevels == 1 && ii.arrayLayers == 1)
        {
            const VkFormatFeatureFlags want = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                                              VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT |
                                              VK_FORMAT_FEATURE_BLIT_SRC_BIT;
            linear = (fprops(format).linearTilingFeatures & want) == want;
        }
        if (linear)
        {
            ii.tiling = VK_IMAGE_TILING_LINEAR;
            if (vkCreateImage(dev, &ii, nullptr, &t->img) != VK_SUCCESS) { linear = false; ii.tiling = VK_IMAGE_TILING_OPTIMAL; }
        }
        if (!linear && !ok(vkCreateImage(dev, &ii, nullptr, &t->img), "vkCreateImage")) { t->img = VK_NULL_HANDLE; return false; }
        if (rt_linear && t->render && !t->f.depth) ++(linear ? rt_linear_n : rt_optimal_n);
        VkMemoryRequirements rq;
        vkGetImageMemoryRequirements(dev, t->img, &rq);
        if (linear)                                 // a linear resource beside optimal images: own granularity pages
        {
            VkDeviceSize gran = props.limits.bufferImageGranularity, g = gran > rq.alignment ? gran : rq.alignment;
            rq.alignment = g; rq.size = (rq.size + g - 1) / g * g;
        }
        t->mem = alloc(0, rq.size, rq.alignment, rq.memoryTypeBits);
        if (t->mem.block < 0) { vkDestroyImage(dev, t->img, nullptr); t->img = VK_NULL_HANDLE; return false; }
        vkBindImageMemory(dev, t->img, pools[0].blocks[t->mem.block].mem, t->mem.off);
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = t->img;
        vi.viewType = t->kind == 1 ? VK_IMAGE_VIEW_TYPE_CUBE : t->kind == 2 ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
        vi.format = format;
        vi.components = t->f.swz;
        vi.subresourceRange = {t->f.depth ? (VkImageAspectFlags)VK_IMAGE_ASPECT_DEPTH_BIT : (VkImageAspectFlags)VK_IMAGE_ASPECT_COLOR_BIT,
                               0, t->glevels, 0, t->layers};
        ok(vkCreateImageView(dev, &vi, nullptr, &t->view), "vkCreateImageView");
        t->layout = VK_IMAGE_LAYOUT_UNDEFINED;
        return true;
    }

    void create_texture(const uint32_t* w)
    {
        auto t = std::make_unique<Tex>();
        t->id = w[0]; t->kind = w[1]; t->fmt = w[2]; t->w = w[3] ? w[3] : 1; t->h = w[4] ? w[4] : 1;
        t->depth = w[5] ? w[5] : 1; t->levels = w[6]; t->usage = w[7];
        t->render = t->kind == 3 || t->kind == 4 || (t->usage & 3);
        t->f = format_of(t->fmt, t->render);
        if (t->kind == 4 || (t->usage & 2)) t->f = format_of(75, true);
        if (t->f.depth) t->f.swz = {R, G, B, A};
        destroy(t->id);
        if (t->f.none || (no_textures && !t->render)) { tex[t->id] = std::move(t); return; }
        uint32_t maxdim = std::max(t->w, t->h);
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
            t->gw = world_w; t->gh = world_h;              // a back-buffer-size target: world size (native interface)
        }
        t->glevels = levels - t->skip;
        t->layers = t->kind == 1 ? 6 : 1;
        if (t->f.conv == C_BLOCK && t->kind != 2 && etc2) { t->deferred = true; tex[t->id] = std::move(t); return; }
        if (!make_image(t.get(), t->f.vk)) { tex[t->id] = std::move(t); return; }
        // D3D drivers hand out cleared render targets in practice, and the game reads texels it never wrote (see the
        // GLES renderer)
        if (t->render && !t->f.depth)
        {
            VkCommandBuffer cb = touch(t.get());
            barrier(cb, t.get(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            VkClearColorValue c{};
            VkImageSubresourceRange r{VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
            vkCmdClearColorImage(cb, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &c, 1, &r);
        }
        tex[t->id] = std::move(t);
    }

    // copy `size` bytes (laid out as rowlen x imgh texels per slice) into a level/layer of `t`
    void copy_to_image(Tex* t, uint32_t layer, uint32_t level, int32_t x, int32_t y, uint32_t cw, uint32_t ch, uint32_t cd,
                       uint32_t rowlen, uint32_t imgh, const void* data, uint32_t size)
    {
        Range st = alloc(1, size, 16, 0);
        if (st.block < 0) return;
        memcpy(ptr(st), data, size);
        bool in_main = t->render || t->used == serial;
        VkCommandBuffer cb = in_main ? touch(t) : upload_cb();
        inline_uploads += in_main;
        barrier(cb, t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkBufferImageCopy c{};
        c.bufferOffset = st.off;
        c.bufferRowLength = rowlen;
        c.bufferImageHeight = imgh;
        c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, layer, 1};
        c.imageOffset = {x, y, 0};
        c.imageExtent = {cw, ch, cd};
        vkCmdCopyBufferToImage(cb, vkbuf(st), t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
        // ready to sample (in the upload command buffer that is the state the main one starts from)
        if (!t->render)
            barrier(cb, t, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_READ_BIT,
                    VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
        release(st);                                        // reused once this frame is done
        ++uploads; upload_bytes += size;
    }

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
                if (getenv("FNV_TEXPACK") || strcmp(why, "cannot open")) vlog("[vk] texture pack %s: %s\n", path.c_str(), why);
                continue;
            }
            vlog("[vk] texture pack %s: version %u, %zu levels (top mips skipped: %u), %zu mip chains (keys <= %u px, top <= %u px)\n",
                 path.c_str(), pk.version, pk.idx.size(), pk.skip, pk.chains.size(), pk.keymax, pk.max_size);
            packs.push_back(std::move(pk));
        }
    }
    const texpack::Entry* find(uint64_t hash, uint32_t w, uint32_t h, uint32_t glfmt, const Pack** which)
    {
        for (const Pack& pk : packs)
            if (const texpack::Entry* e = pk.find(hash, w, h, glfmt)) { *which = &pk; return e; }
        return nullptr;
    }

    // Mip chains (texture packs v2; see gfx_gles.cpp build_from_chain): the image is made from the chain's levels in
    // the pack, up to FNV_TEX_MAX pixels after the FNV_TEX_SKIP rule; the game's later uploads are ignored.
    bool build_from_chain(Tex* t, uint64_t h, uint32_t lw, uint32_t lh, const uint8_t* data, uint32_t dlen)
    {
        const Pack* pk = nullptr;
        const texpack::Chain* c = nullptr;
        for (const Pack& p : packs)
            if ((c = p.find_chain(h, lw, lh))) { pk = &p; break; }
        if (!c) return false;
        uint32_t s = texpack::chain_start(*c, bud.set.on ? 0 : tex_skip, tex_max, tex_max_low);   // (streaming: no FNV_TEX_SKIP)
        uint32_t gw = c->w >> s ? c->w >> s : 1, gh = c->h >> s ? c->h >> s : 1;
        if (gw <= lw && gh <= lh) return false;
        uint32_t tail = texstream::chain_level_of(*pk, *c, lw, lh);
        bool stream = bud.set.on && tail != ~0u && tail > s;
        t->f.swz = {R, G, B, A};
        if (stream)
        {
            // a one-texel stand-in now; the tail from the loader (first in its queue), swapped in at a frame's start
            uint8_t px[4];
            texstream::placeholder(t->fmt, data, dlen, lw, lh, px);
            t->gw = t->gh = 1; t->glevels = 1; t->layers = 1; t->skip = 0;
            if (!make_image(t, VK_FORMAT_R8G8B8A8_UNORM)) return false;
            copy_to_image(t, 0, 0, 0, 0, 1, 1, 1, 0, 0, px, 4);
            t->chained = true;
            ++chain_textures;
            t->st = texstream::State{};
            t->st.pk = pk; t->st.c = c; t->st.uid = bud.next_uid++;
            t->st.res = c->levels; t->st.tail = tail; t->st.want = s;
            t->st.last_used = (uint32_t)serial; t->st.bytes = 0;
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

    // (re)make t's image from chain levels [top, levels): from `data` (packed levels) or read here; the old image is
    // retired (freed once the frames using it are done). The GPU bytes, or 0 on failure.
    uint64_t fill_chain(Tex* t, const Pack& pk, const texpack::Chain& c, uint32_t top, const uint8_t* data)
    {
        std::vector<uint8_t> own;
        if (!data)
        {
            if (!texstream::read_levels(pk, c, top, own)) return 0;
            data = own.data();
        }
        Tex n;
        n.id = t->id; n.kind = 0; n.fmt = t->fmt; n.f = t->f; n.render = false;
        n.gw = c.w >> top ? c.w >> top : 1; n.gh = c.h >> top ? c.h >> top : 1;
        n.glevels = c.levels - top; n.layers = 1;
        if (!make_image(&n, vk_of_gl(c.glfmt))) return 0;
        uint64_t at = 0;
        for (uint32_t i = top; i < c.levels; ++i)
        {
            const texpack::Entry& e = pk.level(c, i);
            copy_to_image(&n, 0, i - top, 0, 0, e.w, e.h, 1, 0, 0, data + at, e.size);
            at += e.size;
        }
        chain_bytes += at;
        if (t->img) retire(t);
        t->img = n.img; t->view = n.view; t->mem = n.mem; t->layout = n.layout; t->format = n.format;
        t->gw = n.gw; t->gh = n.gh; t->glevels = n.glevels; t->skip = 0;
        return at;
    }

    // start of a frame (no draws yet): swap in finished reads (up to the upload cap), make room, request this frame's
    // asks (as gfx_gles.cpp stream_frame)
    void stream_frame()
    {
        if (!bud.set.on) return;
        // the Texture Size option (Settings) sets the budget; over it (a smaller choice): trim, unused textures first,
        // then oversized ones, frame after frame until it fits
        bud.follow_option(g_pal_tex_pool.load(std::memory_order_relaxed));
        // FNV_TEX_EVICT_ALL: drop textures unused for min_age frames back to their tails every frame, not only under budget
        // pressure (as gfx_gles.cpp)
        static const bool evict_all = getenv("FNV_TEX_EVICT_ALL") && atoi(getenv("FNV_TEX_EVICT_ALL")) != 0;
        const bool idle_evict = evict_all && (!world_seen || world_prev);
        if (serial >= evict_idle_until && (idle_evict || bud.resident > bud.set.budget))
        {
            stream_evict(idle_evict ? bud.resident : bud.resident - bud.set.budget);
            if (bud.resident > bud.set.budget) stream_shrink(bud.resident - bud.set.budget);
        }
        loader.take(stream_done);
        const uint64_t t_up0 = SDL_GetPerformanceCounter();
        uint64_t up = 0;
        while (!stream_done.empty() && (up < bud.set.upload_cap || stream_done.front().r.first) &&
               (bud.set.upload_ms <= 0.0 || stream_done.front().r.first ||
                (SDL_GetPerformanceCounter() - t_up0) * 1000.0 / SDL_GetPerformanceFrequency() < bud.set.upload_ms))
        {
            texstream::Done d = std::move(stream_done.front());
            stream_done.pop_front();
            auto it = tex.find(d.r.id);
            Tex* t = it != tex.end() && it->second->st.uid == d.r.uid ? it->second.get() : nullptr;
            if (!t) { ++bud.dropped; continue; }
            bud.pending -= t->st.pending;
            t->st.pending = 0;
            t->st.in_flight = false;
            if (!d.ok || d.r.top == t->st.res || d.r.top > t->st.tail) { ++bud.dropped; continue; }
            const bool shrink = d.r.top > t->st.res;
            const auto t_fill = std::chrono::steady_clock::now();
            uint64_t bytes = fill_chain(t, *t->st.pk, *t->st.c, d.r.top, d.data.data());
            bud.up_ms[d.r.kind < 3 ? d.r.kind : 0] += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_fill).count();
            if (!bytes) { ++bud.dropped; continue; }
            bud.resident = bud.resident - t->st.bytes + bytes;
            t->st.bytes = bytes;
            t->st.res = d.r.top;
            texstream::Budget::landed(t->st);
            if (t->st.res < t->st.tail) stream_grown.insert(t->id); else stream_grown.erase(t->id);
            ++bud.swaps; bud.swap_bytes += bytes; up += bytes;
            bud.shrinks += shrink;
        }
        if (stream_asks.empty()) return;
        uint64_t need = 0;
        for (uint32_t id : stream_asks)
        {
            auto it = tex.find(id);
            if (it == tex.end() || !it->second->st.pk) continue;
            const texstream::State& st = it->second->st;
            if (!st.in_flight && st.res > st.target()) need += texstream::chain_bytes(*st.pk, *st.c, st.target()) - st.bytes;
        }
        if (need > bud.room() && serial >= evict_idle_until) stream_evict(need - bud.room());
        if (need > bud.room()) stream_shrink(need - bud.room());
        // FNV_TEX_PRIORITY=1: the asks largest-on-screen first (as gfx_gles.cpp)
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
            if (top >= st.res) continue;
            uint64_t total = texstream::chain_bytes(*st.pk, *st.c, top);
            st.pending = total - st.bytes;
            bud.pending += st.pending;
            st.in_flight = true;
            texstream::Request rq{id, st.uid, st.pk, st.c, top, total};
            rq.kind = bud.grow_kind(st, (uint32_t)serial);
            loader.push(rq);
            ++bud.requests;
            bud.partial += top > st.target();
        }
        stream_asks.clear();
    }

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
            rq.kind = bud.note_drop(st, (uint32_t)serial);
            loader.push(rq);
            freed += o.first; ++n;
        }
    }

    // what drops cost: drop reads (evictions/shrinks back to smaller levels) and the regrowth reads of dropped textures,
    // loader (SD card) and upload (this thread) time, cumulative
    void log_churn()
    {
        vlog("[gfx] texture reloads: %llu drop reads (loader %.0f ms, %.1f MB; upload %.0f ms); %llu regrowth reads, %llu within %u frames "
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
            if (!t->st.in_flight && (uint64_t)t->st.last_used + bud.set.min_age <= serial) old.push_back({t->st.last_used, t});
        }
        if (old.empty()) { evict_idle_until = serial + 8; return; }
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
            rq.kind = bud.note_drop(st, (uint32_t)serial);
            loader.push(rq);
            freed += st.bytes - tb;
            ++bud.evictions; ++n;
        }
        evict_idle_until = serial + 2;                      // the memory comes back when the reads land
    }

    // DXT/ATI level (or block-aligned part) -> the texture's ETC2 storage: from a pack when it has the level, else
    // decoded and encoded here (etcpak). The storage's format is picked by the first upload.
    void upload_block(Tex* t, uint32_t layer, uint32_t level, uint32_t vk_level, uint32_t x, uint32_t y, uint32_t ww,
                      uint32_t hh, uint32_t row, const uint8_t* data, uint32_t dlen)
    {
        uint32_t lw = t->w >> level ? t->w >> level : 1, lh = t->h >> level ? t->h >> level : 1;
        if (x >= lw || y >= lh) return;
        uint32_t cw = std::min(ww, lw - x), ch = std::min(hh, lh - y);
        bool whole = !x && !y && cw == lw && ch == lh;
        uint32_t need = texpack::level_bytes(t->fmt, cw, ch);
        if (need > dlen) return;
        const texpack::Entry* e = nullptr;
        const Pack* pk = nullptr;
        uint32_t cur_gl = t->img ? (t->format == VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK ? texpack::GL_ETC2_RGB8
                                    : t->format == VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK ? texpack::GL_ETC2_RGBA8_EAC
                                    : t->format == VK_FORMAT_EAC_R11_UNORM_BLOCK ? texpack::GL_EAC_R11 : texpack::GL_EAC_RG11) : 0;
        uint64_t hv = whole ? texpack::hash(data, need) : 0;
        if (whole && !t->img && level == 0 && t->kind == 0 && build_from_chain(t, hv, lw, lh, data, need)) return;
        if (whole) e = find(hv, lw, lh, cur_gl, &pk);
        std::vector<uint8_t> rgba;
        auto decoded = [&]() -> std::vector<uint8_t>& {
            if (rgba.empty()) { rgba.resize((size_t)cw * ch * 4); texpack::decode(t->fmt, data, dlen, cw, ch, row, rgba.data()); }
            return rgba;
        };
        if (!t->img)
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
            t->f.swz = {R, G, B, A};
            if (!make_image(t, vk_of_gl(f))) return;
            cur_gl = f;
        }
        std::vector<uint8_t> enc;
        if (e && e->glfmt == cur_gl)
        {
            enc.resize(e->size);
            if (pread(pk->fd, enc.data(), e->size, (off_t)e->offset) != (ssize_t)e->size) return;
            ++pack_hits;
        }
        else
        {
#ifdef FNV_ETCPAK
            if (cur_gl != texpack::GL_ETC2_RGB8 && cur_gl != texpack::GL_ETC2_RGBA8_EAC) { ++pack_misses; return; }
            uint64_t t0 = SDL_GetPerformanceCounter();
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
            bool rgba8 = cur_gl == texpack::GL_ETC2_RGBA8_EAC;
            enc.resize((size_t)blocks * (rgba8 ? 16 : 8));
            if (rgba8) CompressEtc2Rgba((const uint32_t*)bgra.data(), (uint64_t*)enc.data(), blocks, pw, true);
            else CompressEtc2Rgb((const uint32_t*)bgra.data(), (uint64_t*)enc.data(), blocks, pw, true);
            encode_ms += (SDL_GetPerformanceCounter() - t0) * 1000.0 / SDL_GetPerformanceFrequency();
            ++pack_misses;
#else
            ++pack_misses;
            return;
#endif
        }
        copy_to_image(t, layer, vk_level, (int32_t)x, (int32_t)y, cw, ch, 1, 0, 0, enc.data(), (uint32_t)enc.size());
    }

    void upload_texture(const uint32_t* w, uint32_t bytes)
    {
        auto it = tex.find(w[0]);
        if (it == tex.end() || (!it->second->img && !it->second->deferred) || it->second->chained) return;
        Tex* t = it->second.get();
        uint32_t face = w[1], level = w[2], x = w[3], y = w[4], ww = w[5], hh = w[6], row = w[7], rows = w[8];
        const uint8_t* data = (const uint8_t*)(w + 9);
        uint32_t dlen = bytes > 36 ? bytes - 36 : 0;
        if (level < t->skip) return;
        uint32_t vl = level - t->skip;
        if (vl >= t->glevels) return;
        uint32_t layer = t->kind == 1 ? face : 0;
        if (t->f.conv == C_DROP) { warn("upload of a format without a Vulkan equivalent dropped"); return; }
        if (t->deferred) { upload_block(t, layer, level, vl, x, y, ww, hh, row, data, dlen); return; }
        if (t->f.conv == C_BLOCK)
        {
            // DXT without ETC2 storage (volume textures, or no ETC2 support): decoded to RGBA8
            if (t->kind == 2) { warn("compressed volume texture upload dropped"); return; }
            uint32_t lw = t->w >> level ? t->w >> level : 1, lh = t->h >> level ? t->h >> level : 1;
            if (x >= lw || y >= lh) return;
            uint32_t cw = std::min(ww, lw - x), ch = std::min(hh, lh - y);
            std::vector<uint8_t> px((size_t)cw * ch * 4);
            texpack::decode(t->fmt, data, dlen, cw, ch, row, px.data());
            copy_to_image(t, layer, vl, (int32_t)x, (int32_t)y, cw, ch, 1, 0, 0, px.data(), (uint32_t)px.size());
            return;
        }
        if ((size_t)row * rows > dlen || !ww || !hh) return;
        uint32_t slices = t->kind == 2 ? rows / hh : 1;
        if (t->f.conv == C_16TO8)
        {
            std::vector<uint8_t> conv((size_t)ww * rows * 4);
            for (size_t r = 0; r < rows; ++r)
                for (uint32_t c = 0; c < ww; ++c)
                {
                    uint32_t v = data[r * row + c * 2] | (data[r * row + c * 2 + 1] << 8);
                    uint8_t* d = &conv[(r * ww + c) * 4];      // BGRA
                    if (t->fmt == 26) { d[3] = ((v >> 12) & 15) * 17; d[2] = ((v >> 8) & 15) * 17; d[1] = ((v >> 4) & 15) * 17; d[0] = (v & 15) * 17; }
                    else if (t->fmt == 23) { d[2] = ((v >> 11) & 31) * 255 / 31; d[1] = ((v >> 5) & 63) * 255 / 63; d[0] = (v & 31) * 255 / 31; d[3] = 255; }
                    else { d[2] = ((v >> 10) & 31) * 255 / 31; d[1] = ((v >> 5) & 31) * 255 / 31; d[0] = (v & 31) * 255 / 31; d[3] = t->fmt == 25 ? ((v & 0x8000) ? 255 : 0) : 255; }
                }
            copy_to_image(t, layer, vl, (int32_t)x, (int32_t)y, ww, hh, slices, ww, hh, conv.data(), (uint32_t)conv.size());
            return;
        }
        uint32_t bpp = t->f.bpp ? t->f.bpp : 4;
        copy_to_image(t, layer, vl, (int32_t)x, (int32_t)y, ww, hh, slices, row / bpp, hh, data, row * rows);
    }

    // ---- buffers ------------------------------------------------------------------------------------------------------
    void create_buffer(const uint32_t* w, uint32_t bytes)
    {
        destroy(w[0]);
        auto b = std::make_unique<Buf>();
        b->id = w[0]; b->size = w[1]; b->kind = w[2];
        b->usage = bytes >= 16 ? w[3] : 0x200;
        if (g_vk_alloc & 256)
        {
            // bit8: a same-size dead range whose last draw finished is handed straight back -- menu re-opens
            // re-consume their own ranges instead of competing for young holes in the shared field;
            // bit9: the list is class-keyed, so any logical size in the class can claim it (must cover this buffer)
            const uint32_t cls = round_size(b->size);
            auto rf = buf_reserve.find(cls);
            if (rf != buf_reserve.end())
                for (size_t i = 0; i < rf->second.size(); ++i)
                    if (rf->second[i].second == ~0ull || rf->second[i].second < frames_done)
                    {
                        Range& r = rf->second[i].first;
                        if (r.block >= 0 && r.size >= b->size && (size_t)r.block < pools[1].blocks.size() && pools[1].blocks[r.block].mem)
                        { b->r = r; reserve_bytes -= r.size; rf->second.erase(rf->second.begin() + i); ++pa_res_hit; res_stats[cls].hit++; res_stats[cls].bytes_hit += r.size; break; }
                    }
            if (b->r.block < 0) { ++pa_res_miss; if (rf == buf_reserve.end()) ++pa_res_noent; else ++pa_res_young; }
        }
        else if (g_vk_alloc & 64)
        {
            auto pf = buf_pool.find(round_size(b->size));
            if (pf != buf_pool.end())
                for (size_t i = 0; i < pf->second.size(); ++i)
                    if (claim_hole(pf->second[i].first, pf->second[i].second)) { b->r = pf->second[i].first; pf->second.erase(pf->second.begin() + i); ++pa_pool_hit; break; }
            if (b->r.block < 0) ++pa_pool_miss;
        }
        if (b->r.block < 0) { ++ca_create; ca_create_b += b->size; alloc_site = "create"; b->r = alloc_buf(b->size); alloc_site = "other"; }
        if (b->r.block >= 0) ++pa_create;
        bufs[b->id] = std::move(b);
    }
    void upload_buffer(const uint32_t* w, uint32_t bytes)
    {
        auto it = bufs.find(w[0] & kUpIdMask);
        if (it == bufs.end() || it->second->r.block < 0) return;
        Buf& b = *it->second;
        uint32_t off = w[1], size = w[2];
        if (off >= b.size) return;
        if (size > b.size - off) size = b.size - off;
        if (size + 12 > bytes) size = bytes > 12 ? bytes - 12 : 0;
        if (!size) return;
        // a write over bytes written before, while a frame the GPU has not finished drew from the buffer: a new range
        // (D3D's DISCARD/wrap-around of a ring), the old contents copied so partial updates keep the rest
        if (off < b.vhi && off + size > b.vlo && b.used != ~0ull && b.used >= frames_done)
        {
            Range nr;
            const bool priv_on = (g_vk_alloc & 128) != 0;
            if (priv_on)
                for (size_t i = 0; i < b.priv.size() && nr.block < 0; ++i)
                    if (b.priv[i].second < frames_done) { nr = b.priv[i].first; b.priv.erase(b.priv.begin() + i); ++pa_priv_hit; }
            if (priv_on && nr.block < 0) ++pa_priv_miss;
            const bool ring_on = !priv_on && (g_vk_alloc & 32) != 0;
            if (ring_on)
                for (size_t i = 0; i < b.ring.size() && nr.block < 0; ++i)
                    if (claim_hole(b.ring[i].first, b.ring[i].second)) { nr = b.ring[i].first; b.ring.erase(b.ring.begin() + i); ++pa_ring_hit; }
            if (ring_on && nr.block < 0) ++pa_ring_miss;
            if (nr.block < 0) nr = recycle(b);
            if (nr.block < 0) { ++ca_rename; ca_rename_b += b.size; alloc_site = "rename"; nr = alloc_buf(b.size); alloc_site = "other"; }
            if (nr.block >= 0)
            {
                Range old = b.r;
                uint64_t old_used = b.used;
                // D3DLOCK_DISCARD: the old contents are undefined, so nothing is copied (as GLES orphans). The copy
                // reads uncached (write-combined) memory: a 4 MB dynamic buffer Skyrim discards twice a frame while a
                // dart trap's effect runs cost 37-48 ms a copy on the H700 (26 -> 10 fps). FNV_VK_DISCARD=0: copy anyway.
                static const bool discard_skip = !getenv("FNV_VK_DISCARD") || atoi(getenv("FNV_VK_DISCARD"));
                if (!(discard_skip && (w[0] & kUpDiscard))) { memcpy(ptr(nr), ptr(old), b.size); copy_bytes += b.size; }
                else { ++renames_nocopy; nocopy_bytes += b.size; }
                if (priv_on)
                {
                    // the retired slot stays privately owned: never in the hole map, so nothing coalesces or steals
                    // it; it becomes claimable once the frame that drew from it has finished. A full list overflows
                    // to the shared holes as before.
                    if ((int)b.priv.size() < kPrivSlots - 1) b.priv.push_back({old, old_used});
                    else { release(old, old_used); ++pa_priv_over; }
                }
                else
                {
                    uint32_t og = old.block >= 0 && (size_t)old.block < pools[1].blocks.size() ? pools[1].blocks[old.block].gen : 0;
                    release(old, b.used);
                    if (g_vk_alloc & 4) { b.prev = old; b.prev_gen = og; }
                    if (ring_on) { b.ring.push_back({old, og}); if (b.ring.size() > 4) b.ring.erase(b.ring.begin()); }
                }
                b.r = nr;
                b.vlo = ~0u; b.vhi = 0;
                b.used = ~0ull;
                ++renames;
                ++pa_rename;
            }
        }
        memcpy(ptr(b.r) + off, w + 3, size);
        b.vlo = std::min(b.vlo, off); b.vhi = std::max(b.vhi, off + size);
    }
    void read_buffer(const uint32_t* w)
    {
        auto it = bufs.find(w[0]);
        if (it != bufs.end() && it->second->r.block >= 0 && w[1] < it->second->size)
        {
            uint32_t n = std::min(w[2], it->second->size - w[1]);
            memcpy((void*)(uintptr_t)w[3], ptr(it->second->r) + w[1], n);
        }
        g_pal_readback_done.store(w[4], std::memory_order_release);
    }

    void destroy(uint32_t id)
    {
        auto t = tex.find(id);
        if (t != tex.end())
        {
            if (pstate != P_NONE) for (uint32_t a : pkey.id) if (a == id) { close_pass(); break; }
            if (t->second->st.pk)
            {
                bud.resident -= t->second->st.bytes;
                bud.pending -= t->second->st.pending;
                stream_grown.erase(id);
            }
            retire(t->second.get());
            tex.erase(t);
        }
        auto b = bufs.find(id);
        if (b != bufs.end())
        {
            const bool res_on = (g_vk_alloc & 256) != 0;
            for (size_t i = 0; i < b->second->priv.size(); ++i)
            {
                if (res_on) reserve_push(round_size(b->second->size), b->second->priv[i].first, b->second->priv[i].second);
                else release(b->second->priv[i].first, b->second->priv[i].second);
                ++pa_priv_flush;
            }
            b->second->priv.clear();
            if (res_on) reserve_push(round_size(b->second->size), b->second->r, b->second->used);
            else if (g_vk_alloc & 64 && b->second->r.block >= 0)
            {
                uint32_t g = pools[1].blocks[b->second->r.block].gen;
                auto& lst = buf_pool[round_size(b->second->size)];
                lst.push_back({b->second->r, g});
                if (lst.size() > 32) lst.erase(lst.begin());
            }
            else release(b->second->r, b->second->used);
            bufs.erase(b);
        }
        shaders.erase(id);          // (the Shader itself stays in by_sha with its programs)
    }

    // ---- shaders ------------------------------------------------------------------------------------------------------
    void create_shader(const uint32_t* w, uint32_t bytes)
    {
        uint32_t id = w[0], stage = w[1] & 0xff, n = w[7];
        const bool water = (w[1] & 0x100) != 0;          // a water surface pixel shader (pal_d3d9_shader_package)
        const bool flat = (w[1] & 0x400) != 0;           // shader quality Low: the s1 normal map becomes the flat normal
        const bool triv = (w[1] & 0x200) != 0;           // FNV_PS_TRIV (diagnosis): a constant-colour pixel shader
        char sha[48];
        snprintf(sha, sizeof sha, "%08x%08x%08x%08x%08x", w[2], w[3], w[4], w[5], w[6]);
        if (triv) strcat(sha, "t");
        if (flat) strcat(sha, "f");
        shaders.erase(id);
        auto found = by_sha.find(sha);
        // (one the warm-up made from the game files, id 0, lacks the water rewrite: a water shader is made again)
        if (found != by_sha.end() && !(water && found->second->id == 0)) { shaders[id] = found->second; return; }
        if (n + 32 > bytes) n = bytes > 32 ? bytes - 32 : 0;
        shaders[id] = make_shader(id, stage, water, flat, sha, w + 8, n / 4, triv);
    }
    // a shader of the warm-up list the game has not created yet, from its shader files (gfx_shsrc.h); kept in by_sha
    // like the game's, which then finds it there
    uint64_t src_used = 0;
    Shader* src_shader(const std::string& sha)
    {
        uint32_t stage = 0;
        const std::vector<uint32_t>* c = shsrc_find(sha, &stage);
        if (!c && (c = pal_lightcap_twin(sha))) stage = 1;   // a capped-light twin (Interior Lighting Fast)
        if (!c) return nullptr;
        ++src_used;
        return make_shader(0, stage, false, false, sha.c_str(), c->data(), (uint32_t)c->size()).get();
    }
    std::shared_ptr<Shader> make_shader(uint32_t id, uint32_t stage, bool water, bool flat, const char* sha, const uint32_t* code, uint32_t nwords, bool triv = false)
    {
        auto s = std::make_shared<Shader>();
        s->id = id; s->stage = stage; s->sha = sha; s->water = water;
        s->ok = d3dbc_translate(code, nwords, s->info);
        // FNV_WATER_OPAQUE (default on): the water surface hides what is under it (with refractions off, the low
        // preset's, the see-through water showed distant LOD and streaks beneath it). =0: the game's transparency.
        static const bool opaque = !getenv("FNV_WATER_OPAQUE") || atoi(getenv("FNV_WATER_OPAQUE"));
        if (s->ok && water && opaque) d3dbc_force_opaque(s->info);
        // Simple water / FNV_WATER_* (gfx_d3dbc.cpp d3dbc_water_look)
        if (s->ok && water && opaque) d3dbc_water_look(s->info, ssr_enabled());
        // FNV_WATER_DUMP_GLSL=1: each water surface pixel shader's GLSL (after the rewrites) to cache_dir/water_<id>.glsl
        static const bool wdump = getenv("FNV_WATER_DUMP_GLSL") != nullptr;
        if (s->ok && water && wdump)
            if (FILE* f = fopen((cache_dir + "/water_" + std::to_string(id) + ".glsl").c_str(), "wb")) { fputs(s->info.glsl.c_str(), f); fclose(f); }
        // water PS take the eye distance of interpolated positions; fp16 overflows past ~256 units and draws a hard
        // disc around the player (the wants_highp() pattern misses this shader's form). Keep them highp.
        if (s->ok && flat)                               // as gfx_gles.cpp: one fetch and a normalize less per pixel
            for (size_t k; (k = s->info.glsl.find("texture(s1, (t0).xy)")) != std::string::npos;)
                s->info.glsl.replace(k, 20, "vec4(0.5, 0.5, 1.0, 1.0)");
        // FNV_PS_TRIV (as gfx_gles.cpp): the declarations stay (vk_glsl and the bindings see the same shader), the last
        // main() becomes a constant colour, so the pixel work is gone: what this shader family costs the GPU
        if (s->ok && triv && stage == 1 && s->info.glsl.find("out vec4 frag_0;") != std::string::npos)
        {
            const size_t k = s->info.glsl.rfind("void main() {");
            if (k != std::string::npos) s->info.glsl = s->info.glsl.substr(0, k) + "void main() {\n    frag_0 = vec4(0.5);\n}\n";
        }
        if (!s->ok) vlog("[vk] shader %s (%s) not translated: %s\n", sha, stage ? "ps" : "vs", s->info.error.c_str());
        by_sha[sha] = s;
        return s;
    }
    // SPIR-V for a Vulkan GLSL source: the disk cache (cache_dir/<hash>.spv), else glslang (and stored)
    VkShaderModule module(int stage, const std::string& src)
    {
        uint64_t h = hash64(src, stage == 2 ? 0x51afd7ed558ccd4full : stage ? 0x9e3779b97f4a7c15ull : 1469598103934665603ull);
        auto it = modules.find(h);
        if (it != modules.end()) return it->second;
        char path[600];
        snprintf(path, sizeof path, "%s/%016llx.spv", cache_dir.c_str(), (unsigned long long)h);
        std::vector<uint32_t> spv;
        if (FILE* f = fopen(path, "rb"))
        {
            fseek(f, 0, SEEK_END);
            long n = ftell(f);
            fseek(f, 0, SEEK_SET);
            if (n > 20 && n % 4 == 0)
            {
                spv.resize(n / 4);
                if (fread(spv.data(), 1, n, f) != (size_t)n || spv[0] != 0x07230203u) spv.clear();
            }
            fclose(f);
        }
        if (!spv.empty()) ++sh_cached;
#ifdef FNV_VK_GLSLANG
        else if (sh_async)
        {
            if (!sh_pending.count(h))
            {
                std::lock_guard<std::mutex> lk(sh_mx);
                sh_jobs.push_back(ShJob{h, stage, src});
                sh_pending.insert(h);
                sh_cv.notify_one();
            }
            return VK_NULL_HANDLE;   // pending: program() skips the draw until collect_shaders() installs it
        }
#endif
        else
        {
#ifdef FNV_VK_GLSLANG
            uint64_t t0 = SDL_GetPerformanceCounter();
            std::string log;
            bool good = glsl_to_spirv(stage, src, spv, log);
            sh_ms += (SDL_GetPerformanceCounter() - t0) * 1000.0 / SDL_GetPerformanceFrequency();
            if (!good)
            {
                ++sh_failed;
                vlog("[vk] %s shader %016llx failed to compile: %.400s\n", stage == 2 ? "compute" : stage ? "pixel" : "vertex",
                     (unsigned long long)h, log.c_str());
                snprintf(path, sizeof path, "%s/%016llx.fail.glsl", cache_dir.c_str(), (unsigned long long)h);
                if (FILE* f = fopen(path, "w")) { fputs(src.c_str(), f); fputs("\n/* ", f); fputs(log.c_str(), f); fputs(" */\n", f); fclose(f); }
                return modules[h] = VK_NULL_HANDLE;
            }
            ++sh_compiled;
            std::string tmp = std::string(path) + ".tmp";
            if (FILE* f = fopen(tmp.c_str(), "wb"))
            {
                bool w = fwrite(spv.data(), 4, spv.size(), f) == spv.size();
                if (fclose(f) == 0 && w) rename(tmp.c_str(), path);
                else unlink(tmp.c_str());
            }
#else
            warn("no SPIR-V compiler in this build (FNV_VK_GLSLANG) and the shader is not in the cache");
            return modules[h] = VK_NULL_HANDLE;
#endif
        }
        VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, spv.size() * 4, spv.data()};
        VkShaderModule m = VK_NULL_HANDLE;
        ok(vkCreateShaderModule(dev, &ci, nullptr, &m), "vkCreateShaderModule");
        return modules[h] = m;
    }
    // the VS/PS pair's modules (null when either shader is missing or failed)
    Program* program(uint32_t vs_id, uint32_t ps_id)
    {
        auto v = shaders.find(vs_id), p = shaders.find(ps_id);
        if (v == shaders.end() || p == shaders.end()) return nullptr;
        return program_sh(v->second.get(), p->second.get());
    }
    Program* program_sh(Shader* vsh, Shader* psh)
    {
        if (!vsh->ok || !psh->ok || vsh->stage || !psh->stage) return nullptr;
        auto key = std::make_pair((const Shader*)vsh, (const Shader*)psh);
        auto it = programs.find(key);
        if (it != programs.end() && it->second.ok) return &it->second;
        Program& pr = programs[key];   // retry when !ok: modules may have been pending (async compile)
        if (!psh->fs_tried || !psh->fs)
        {
            if (!psh->fs_tried)
            {
                psh->fs_tried = true;
                if (mediump_ps && psh->info.highp_rule && ++highp_ps <= 256)
                {
                    char b[128];
                    snprintf(b, sizeof b, "[vk] pixel shader %u hash %08x: highp rule %d, %s; %u flagged so far\n", psh->id,
                             psh->info.hash, psh->info.highp_rule, psh->info.needs_highp ? "highp" : "mediump", highp_ps);
                    fnv_host_log(b);
                }
            }
            psh->fs = module(1, vk_glsl(psh->info, psh->info.glsl, psh->info.ins, mediump_ps && !psh->info.needs_highp, blend_drop));
        }
        pr.fs = psh->fs;
        // FNV_VK_VARY_MEDIUMP=1: a mediump pixel shader's inputs are stored at 16 bits (half the per-vertex memory and
        // bandwidth between the stages; the pixel shader reads them at that precision anyway)
        static const bool vary_mp = getenv("FNV_VK_VARY_MEDIUMP") && atoi(getenv("FNV_VK_VARY_MEDIUMP"));
        pr.vs = module(0, vk_glsl(vsh->info, d3dbc_link_vs(vsh->info, psh->info), psh->info.ins,
                                  vary_mp && mediump_ps && !psh->info.needs_highp));
        pr.ok = pr.vs && pr.fs;
        if (pr.ok) ++prog_ok; else ++prog_bad;
        return pr.ok ? &pr : nullptr;
    }

    // destroy a texture's Vulkan objects once the GPU is done (and the framebuffers made with its views)
    void retire(Tex* x)
    {
        Doomed d{serial, x->img, x->view, -1, -1};
        for (auto& kv : x->att_views)
        {
            d.views.push_back(kv.second);
            for (auto it = framebuffers.begin(); it != framebuffers.end();)
            {
                bool uses = false;
                for (size_t i = 1; i + 2 < it->first.size(); ++i) uses |= it->first[i] == (uint64_t)kv.second;
                if (uses) { doomed.push_back({serial, VK_NULL_HANDLE, VK_NULL_HANDLE, -1, -1, it->second}); it = framebuffers.erase(it); }
                else ++it;
            }
        }
        if (x->img) doomed.push_back(std::move(d));
        release(x->mem, x->used);
        x->img = VK_NULL_HANDLE;
    }

    // ---- occlusion culling depth map (pal_occlusion.h) ----------------------------------------------------------------
    bool occ_init()
    {
        static const char* src =
            "#version 310 es\n"
            "layout(local_size_x = 8, local_size_y = 8) in;\n"
            "layout(set = 0, binding = 0) uniform highp sampler2D d;\n"
            "layout(std430, set = 0, binding = 1) writeonly buffer Out { highp float z[]; };\n"
            "layout(push_constant) uniform P { highp ivec2 size; };\n"
            "void main() {\n"
            "  ivec2 c = ivec2(gl_GlobalInvocationID.xy);\n"
            "  if (c.x >= size.x || c.y >= size.y) return;\n"
            "  ivec2 b = c * 4, e = textureSize(d, 0) - 1; highp float m = 0.0;\n"
            "  for (int y = 0; y < 4; ++y) for (int x = 0; x < 4; ++x) m = max(m, texelFetch(d, min(b + ivec2(x, y), e), 0).r);\n"
            "  z[c.y * size.x + c.x] = m;\n"
            "}\n";
        VkShaderModule m = module(2, src);
        if (!m) return false;
        VkDescriptorSetLayoutBinding b[2] = {{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                                             {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
        VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 2, b};
        if (!ok(vkCreateDescriptorSetLayout(dev, &li, nullptr, &occ_layout), "occlusion set layout")) return false;
        VkPushConstantRange pc{VK_SHADER_STAGE_COMPUTE_BIT, 0, 8};
        VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &occ_layout, 1, &pc};
        if (!ok(vkCreatePipelineLayout(dev, &pl, nullptr, &occ_playout), "occlusion pipeline layout")) return false;
        VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, m, "main", nullptr};
        ci.layout = occ_playout;
        if (!ok(vkCreateComputePipelines(dev, pcache, 1, &ci, nullptr, &occ_pipe), "occlusion pipeline")) return false;
        VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4}};
        VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 4, 2, ps};
        VkDescriptorPool pool;
        if (!ok(vkCreateDescriptorPool(dev, &pci, nullptr, &pool), "occlusion pool")) return false;
        VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        si.magFilter = si.minFilter = VK_FILTER_NEAREST;
        si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        vkCreateSampler(dev, &si, nullptr, &occ_smp);
        VkDeviceSize align = std::max<VkDeviceSize>(256, props.limits.minStorageBufferOffsetAlignment);
        for (OccSlot& o : occ)
        {
            o.out = alloc(1, PalHiZ::kMaxW * PalHiZ::kMaxH * 4, align, 0);
            VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, pool, 1, &occ_layout};
            if (o.out.block < 0 || vkAllocateDescriptorSets(dev, &ai, &o.set) != VK_SUCCESS) return false;
        }
        return true;
    }
    // FNV_SSR_PROBE=<div> (2027-01-01, user: "how expensive a quarter res / half res screen space reflection would be"):
    // the cost of SSR without the effect. At the first water surface draw into the main view each frame: the render pass
    // ends (colour + depth stored and made readable, as SSR needs), a compute pass over the whole screen at 1/div
    // resolution marches 24 depth reads and one colour read per pixel into a buffer nothing reads, then the pass
    // resumes for the water. Whole screen, every step: an upper bound (real SSR only on water pixels, early exit on hits).
    int ssr_div = getenv("FNV_SSR_PROBE") ? atoi(getenv("FNV_SSR_PROBE")) : 0;
    int ssr_state = 0;
    uint64_t ssr_done = ~0ull;
    VkDescriptorSetLayout ssr_layout = VK_NULL_HANDLE;
    VkPipelineLayout ssr_playout = VK_NULL_HANDLE;
    VkPipeline ssr_pipe = VK_NULL_HANDLE;
    VkDescriptorPool ssr_pool = VK_NULL_HANDLE;
    VkSampler ssr_smp = VK_NULL_HANDLE;
    Range ssr_out;
    VkDescriptorSet ssr_sets[kFrames] = {};
    bool ssr_init()
    {
        static const char* src =
            "#version 310 es\n"
            "layout(local_size_x = 8, local_size_y = 8) in;\n"
            "layout(set = 0, binding = 0) uniform highp sampler2D d;\n"
            "layout(set = 0, binding = 1) uniform highp sampler2D c;\n"
            "layout(std430, set = 0, binding = 2) writeonly buffer Out { highp vec4 o[]; };\n"
            "layout(push_constant) uniform P { highp ivec2 size; };\n"
            "void main() {\n"
            "  ivec2 p = ivec2(gl_GlobalInvocationID.xy);\n"
            "  if (p.x >= size.x || p.y >= size.y) return;\n"
            "  highp vec2 uv = (vec2(p) + 0.5) / vec2(size);\n"
            "  highp float z0 = textureLod(d, uv, 0.0).r;\n"
            "  highp vec2 q = uv, dir = vec2(0.002, -2.0 / float(size.y));\n"
            "  highp float hit = 0.0;\n"
            "  for (int i = 0; i < 24; ++i) {\n"
            "    q += dir * (1.0 + float(i) * 0.15);\n"
            "    highp float z = textureLod(d, q, 0.0).r;\n"
            "    hit = max(hit, step(z, z0 - 0.0005) * float(i + 1));\n"
            "  }\n"
            "  o[p.y * size.x + p.x] = textureLod(c, q, 0.0) * hit;\n"
            "}\n";
        VkShaderModule m = module(2, src);
        if (!m) return false;
        VkDescriptorSetLayoutBinding b[3] = {{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                                             {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                                             {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
        VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 3, b};
        if (!ok(vkCreateDescriptorSetLayout(dev, &li, nullptr, &ssr_layout), "ssr set layout")) return false;
        VkPushConstantRange pc{VK_SHADER_STAGE_COMPUTE_BIT, 0, 8};
        VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &ssr_layout, 1, &pc};
        if (!ok(vkCreatePipelineLayout(dev, &pl, nullptr, &ssr_playout), "ssr pipeline layout")) return false;
        VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, m, "main", nullptr};
        ci.layout = ssr_playout;
        if (!ok(vkCreateComputePipelines(dev, pcache, 1, &ci, nullptr, &ssr_pipe), "ssr pipeline")) return false;
        VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2 * 4 * kFrames}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4 * kFrames}};
        VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 4 * kFrames, 2, ps};
        if (!ok(vkCreateDescriptorPool(dev, &pci, nullptr, &ssr_pool), "ssr pool")) return false;
        VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        si.magFilter = si.minFilter = VK_FILTER_NEAREST;
        si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        vkCreateSampler(dev, &si, nullptr, &ssr_smp);
        VkDeviceSize align = std::max<VkDeviceSize>(256, props.limits.minStorageBufferOffsetAlignment);
        ssr_out = alloc(1, 480 * 360 * 16, align, 0);
        for (int i = 0; i < kFrames; ++i)
        {
            VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, ssr_pool, 1, &ssr_layout};
            if (vkAllocateDescriptorSets(dev, &ai, &ssr_sets[i]) != VK_SUCCESS) return false;
        }
        return ssr_out.block >= 0;
    }
    void ssr_probe()
    {
        if (ssr_done == serial || ssr_div < 1 || ssr_state < 0) return;
        ssr_done = serial;
        Tex* dt = find_tex(ds);
        Tex* ct = find_tex(rt[0].id);
        if (!dt || !ct || !dt->f.depth || ct->f.depth) return;
        if (!ssr_state) { ssr_state = ssr_init() ? 1 : -1; vlog("[vk] ssr probe: 1/%d resolution, %s\n", ssr_div, ssr_state > 0 ? "on" : "unavailable"); }
        if (ssr_state < 0) return;
        const uint32_t W = std::min<uint32_t>((ct->gw + ssr_div - 1) / ssr_div, 480), H = std::min<uint32_t>((ct->gh + ssr_div - 1) / ssr_div, 360);
        VkCommandBuffer cb = touch(dt);                    // ends the render pass
        touch(ct);
        barrier(cb, dt, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        barrier(cb, ct, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        VkDescriptorSet set = ssr_sets[serial % kFrames];   // this slot's previous frame is done (its fence was waited on)
        VkDescriptorImageInfo di{ssr_smp, dt->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, cii{ssr_smp, ct->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkDescriptorBufferInfo bi{vkbuf(ssr_out), ssr_out.off, (VkDeviceSize)480 * 360 * 16};
        VkWriteDescriptorSet wr[3] = {
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &di, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 1, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &cii, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &bi, nullptr}};
        vkUpdateDescriptorSets(dev, 3, wr, 0, nullptr);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, ssr_pipe);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, ssr_playout, 0, 1, &set, 0, nullptr);
        int32_t size[2] = {(int32_t)W, (int32_t)H};
        vkCmdPushConstants(cb, ssr_playout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 8, size);
        vkCmdDispatch(cb, (W + 7) / 8, (H + 7) / 8, 1);
        tstamp(cb, "ssr probe (compute)");
        static int logged = 0;
        if (logged++ < 3) vlog("[vk] ssr probe frame %llu: %ux%u from %ux%u colour %u depth %u\n", (unsigned long long)serial, W, H, ct->gw, ct->gh, rt[0].id, ds);
    }
    // Water = Simple (Fallout 3 default; FNV_WATER_SSR=0/1 overrides; 2027-01-01, user: "build the quarter-res SSR"): screen-space planar reflection
    // for Fallout 3's flat water at 1/4 resolution. At the first water surface draw into the main view each frame the
    // render pass ends (colour + depth readable) and two compute passes run over a W/4 x H/4 grid: scatter (every scene
    // point above the water height, rebuilt from depth with the frame's camera (pal_occlusion.h g_pal_cam), is mirrored
    // about the water plane and projected; the nearest reflected point wins each cell: atomicMin of depth16 | source cell)
    // and resolve (each cell takes its winner's colour, a small hole fill, alpha 0 where nothing reflects). The result is
    // copied into a texture (id kSsrTex) bound in place of the reflection map (s0) for the water draws; the water shader
    // reads it at the pixel's screen position and falls back to the Simple water sky colour where alpha is 0
    // (gfx_d3dbc.cpp d3dbc_water_look).
    static const uint32_t kSsrTex = 0x7ffffff1u;
    int ssr_cached = -1;
    bool ssr_enabled()                                 // the game's choice (Fallout 3: Water = Simple), asked once the game runs
    {
        if (ssr_cached < 0) ssr_cached = pal_water_ssr() && pal_simple_water() ? 1 : 0;
        return ssr_cached != 0;
    }
    int ssr2_state = 0;
    bool ssr2_retry = false;
    uint64_t ssr2_done = ~0ull;
    uint32_t ssr2_w = 0, ssr2_h = 0;
    VkDescriptorSetLayout ssr2_layout = VK_NULL_HANDLE;
    VkPipelineLayout ssr2_playout = VK_NULL_HANDLE;
    VkPipeline ssr2_scatter = VK_NULL_HANDLE, ssr2_resolve = VK_NULL_HANDLE;
    VkDescriptorPool ssr2_pool = VK_NULL_HANDLE;
    VkSampler ssr2_smp = VK_NULL_HANDLE;
    Range ssr2_hash, ssr2_out;
    VkDescriptorSet ssr2_sets[kFrames] = {};
    struct SsrPush { float t[16]; float a[4]; float b[4]; float h; int32_t w, hh, pad; };   // 112 bytes
    bool ssr2_init(uint32_t W, uint32_t H)
    {
        static const char* common =
            "#version 310 es\n"
            "layout(local_size_x = 8, local_size_y = 8) in;\n"
            "layout(set = 0, binding = 0) uniform highp sampler2D d;\n"
            "layout(set = 0, binding = 1) uniform highp sampler2D c;\n"
            "layout(std430, set = 0, binding = 2) buffer Hash { highp uint hs[]; };\n"
            "layout(std430, set = 0, binding = 3) buffer Out { highp uint o[]; };\n"
            "layout(push_constant) uniform P { highp mat4 t; highp vec4 a; highp vec4 b; highp float h; highp int w; highp int hh; highp int pad; };\n";
        std::string sc = std::string(common) +
            "void main() {\n"
            "  ivec2 p = ivec2(gl_GlobalInvocationID.xy);\n"
            "  if (p.x >= 2 * w || p.y >= 2 * hh) return;\n"               // sources: a half-resolution grid (4 per cell)
            "  highp vec2 uv = (vec2(p) + 0.5) / vec2(2 * w, 2 * hh);\n"
            "  highp float z = textureLod(d, uv, 0.0).r;\n"
            "  if (z >= 0.99999) return;\n"                                   // sky: the fallback colour covers it
            "  highp vec4 n = vec4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, z, 1.0);\n"
            "  highp float wz = dot(a, n), ww = dot(b, n);\n"
            "  if (ww == 0.0 || wz / ww <= h + 2.0) return;\n"                // at or under the water: nothing to mirror
            "  highp vec4 r = n * t;\n"                                      // row-major t: clip = t * n
            "  if (r.w <= 0.0) return;\n"
            "  highp vec3 q = r.xyz / r.w;\n"
            "  ivec2 o2 = ivec2(floor(vec2(q.x * 0.5 + 0.5, 0.5 - q.y * 0.5) * vec2(w, hh)));\n"
            "  if (o2.x < 0 || o2.y < 0 || o2.x >= w || o2.y >= hh || q.z < 0.0 || q.z > 1.0) return;\n"
            "  uint key = (uint(q.z * 65535.0) << 16) | (uint(p.y) << 8) | uint(p.x);\n"
            "  atomicMin(hs[o2.y * w + o2.x], key);\n"
            "}\n";
        std::string rs = std::string(common) +
            "void main() {\n"
            "  ivec2 p = ivec2(gl_GlobalInvocationID.xy);\n"
            "  if (p.x >= w || p.y >= hh) return;\n"
            "  uint k = hs[p.y * w + p.x];\n"
            "  for (int dy = 1; dy <= 2 && k == 0xffffffffu; ++dy) {\n"       // holes: up to 2 cells above, then below
            "    if (p.y - dy >= 0) k = hs[(p.y - dy) * w + p.x];\n"
            "    if (k == 0xffffffffu && p.y + dy < hh) k = hs[(p.y + dy) * w + p.x];\n"
            "  }\n"
            "  if (k == 0xffffffffu) { o[p.y * w + p.x] = 0u; return; }\n"
            "  highp vec2 s = (vec2(float(k & 255u), float((k >> 8) & 255u)) + 0.5) / vec2(2 * w, 2 * hh);\n"
            "  highp vec3 col = textureLod(c, s, 0.0).rgb;\n"
            "  highp float edge = clamp(min(min(s.x, 1.0 - s.x), min(s.y, 1.0 - s.y)) * 40.0, 0.0, 1.0);\n"   // fade at the screen border (last 2.5%; 8% was "too much", user)
            "  o[p.y * w + p.x] = packUnorm4x8(vec4(col, edge));\n"
            "}\n";
        VkShaderModule m1 = module(2, sc), m2 = module(2, rs);
        if (!m1 || !m2) { ssr2_retry = true; return false; }   // compiling in the background: try again next frame
        VkDescriptorSetLayoutBinding b[4] = {{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                                             {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                                             {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                                             {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
        VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 4, b};
        if (!ok(vkCreateDescriptorSetLayout(dev, &li, nullptr, &ssr2_layout), "ssr set layout")) return false;
        VkPushConstantRange pc{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(SsrPush)};
        VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &ssr2_layout, 1, &pc};
        if (!ok(vkCreatePipelineLayout(dev, &pl, nullptr, &ssr2_playout), "ssr pipeline layout")) return false;
        for (int k = 0; k < 2; ++k)
        {
            VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
            ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, k ? m2 : m1, "main", nullptr};
            ci.layout = ssr2_playout;
            if (!ok(vkCreateComputePipelines(dev, pcache, 1, &ci, nullptr, k ? &ssr2_resolve : &ssr2_scatter), "ssr pipeline")) return false;
        }
        VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2 * kFrames}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 * kFrames}};
        VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, kFrames, 2, ps};
        if (!ok(vkCreateDescriptorPool(dev, &pci, nullptr, &ssr2_pool), "ssr pool")) return false;
        VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        si.magFilter = si.minFilter = VK_FILTER_LINEAR;
        si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        vkCreateSampler(dev, &si, nullptr, &ssr2_smp);
        VkDeviceSize align = std::max<VkDeviceSize>(256, props.limits.minStorageBufferOffsetAlignment);
        ssr2_hash = alloc(1, (VkDeviceSize)W * H * 4, align, 0);
        ssr2_out = alloc(1, (VkDeviceSize)W * H * 4, align, 0);
        if (ssr2_hash.block < 0 || ssr2_out.block < 0) return false;
        for (int i = 0; i < kFrames; ++i)
        {
            VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, ssr2_pool, 1, &ssr2_layout};
            if (vkAllocateDescriptorSets(dev, &ai, &ssr2_sets[i]) != VK_SUCCESS) return false;
        }
        ssr2_w = W; ssr2_h = H;
        return ssr2_tex(W, H);
    }
    // the texture the water samples: A8B8G8R8 (R8G8B8A8 bytes), W x H, one level, made at the first water frame and
    // cleared to 0 (alpha 0 = the sky colour), so the water never reads the unrendered reflection map while the compute
    // shaders are still compiling (the flicker in the first seconds)
    bool ssr2_tex(uint32_t W, uint32_t H)
    {
        if (Tex* t = find_tex(kSsrTex)) if (t->gw == W && t->gh == H) return true;
        const uint32_t cw[8] = {kSsrTex, 0, 32, W, H, 1, 1, 0};
        create_texture(cw);
        Tex* t = find_tex(kSsrTex);
        if (!t) return false;
        VkCommandBuffer cb = touch(t);
        barrier(cb, t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkClearColorValue c{};
        VkImageSubresourceRange r{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(cb, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &c, 1, &r);
        barrier(cb, t, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
        return true;
    }
    static bool inv4(const float* m, float* o)        // general 4x4 inverse (row-major)
    {
        float inv[16];
        inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
        inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
        inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
        inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
        inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
        inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
        inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
        inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
        inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
        inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
        inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
        inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
        inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
        inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
        inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
        inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
        float det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
        if (!(fabsf(det) > 1e-30f)) return false;
        for (int i = 0; i < 16; ++i) o[i] = inv[i] / det;
        return true;
    }
    void ssr2_run()
    {
        if (ssr2_done == serial || ssr2_state < 0) return;
        ssr2_done = serial;
        Tex* dt = find_tex(ds);
        Tex* ct = find_tex(rt[0].id);
        if (!dt || !ct || !dt->f.depth || ct->f.depth) return;
        const uint32_t W = std::min<uint32_t>((ct->gw + 3) / 4, 127), H = std::min<uint32_t>((ct->gh + 3) / 4, 127);   // sources 2W x 2H: 8 bits each in the key
        if (!ssr2_state)
        {
            ssr2_retry = false;
            const bool okk = ssr2_init(W, H);
            if (!okk && ssr2_retry) { ssr2_tex(W, H); return; }   // shaders not ready yet: the cleared texture (sky)
            ssr2_state = okk ? 1 : -1;
            vlog("[vk] water ssr: %ux%u, %s\n", W, H, okk ? "on" : "unavailable");
        }
        if (ssr2_state < 0 || W != ssr2_w || H != ssr2_h) { ssr2_tex(W, H); return; }
        // the frame's camera and the water height
        SsrPush pcv{};
        const PalCamRec* cam = nullptr;
        for (int i = 0; i < 16; ++i)
        {
            const uint32_t f = g_pal_cam[i].frame.load(std::memory_order_acquire);
            if (f && f <= (uint32_t)serial && (uint32_t)serial - f <= 3 && (!cam || f > cam->frame.load(std::memory_order_relaxed))) cam = &g_pal_cam[i];
        }
        const float h = g_pal_water_h.load(std::memory_order_relaxed);
        float M[16], I[16];
        bool have = false;
        if (cam && h != 0.f)
        {
            memcpy(M, cam->m, sizeof M);
            if (inv4(M, I))
            {
                // T = M * R * I, R = mirror about z = h (z' = -z + 2h w)
                float RI[16];
                for (int c = 0; c < 4; ++c)
                {
                    RI[0 * 4 + c] = I[0 * 4 + c];
                    RI[1 * 4 + c] = I[1 * 4 + c];
                    RI[2 * 4 + c] = -I[2 * 4 + c] + 2.f * h * I[3 * 4 + c];
                    RI[3 * 4 + c] = I[3 * 4 + c];
                }
                for (int r = 0; r < 4; ++r)
                    for (int c = 0; c < 4; ++c)
                    {
                        float v = 0;
                        for (int k = 0; k < 4; ++k) v += M[r * 4 + k] * RI[k * 4 + c];
                        pcv.t[r * 4 + c] = v;
                    }
                for (int k = 0; k < 4; ++k) { pcv.a[k] = I[2 * 4 + k]; pcv.b[k] = I[3 * 4 + k]; }
                have = true;
            }
        }
        pcv.h = h; pcv.w = (int32_t)W; pcv.hh = have ? (int32_t)H : 0;   // no camera: scatter writes nothing (all sky)
        VkCommandBuffer cb = touch(dt);                    // ends the render pass
        touch(ct);
        barrier(cb, dt, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        barrier(cb, ct, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        VkDescriptorSet set = ssr2_sets[serial % kFrames];
        VkDescriptorImageInfo di{ssr2_smp, dt->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, cii{ssr2_smp, ct->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkDescriptorBufferInfo hb{vkbuf(ssr2_hash), ssr2_hash.off, (VkDeviceSize)W * H * 4}, ob{vkbuf(ssr2_out), ssr2_out.off, (VkDeviceSize)W * H * 4};
        VkWriteDescriptorSet wr[4] = {
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &di, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 1, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &cii, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &hb, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &ob, nullptr}};
        vkUpdateDescriptorSets(dev, 4, wr, 0, nullptr);
        // clear the hash (the previous frame's copy out of ssr2_out is ordered before by the transfer barrier below)
        VkBufferMemoryBarrier b0{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, nullptr, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                                 VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, vkbuf(ssr2_hash), ssr2_hash.off, (VkDeviceSize)W * H * 4};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 1, &b0, 0, nullptr);
        vkCmdFillBuffer(cb, vkbuf(ssr2_hash), ssr2_hash.off, (VkDeviceSize)W * H * 4, 0xffffffffu);
        VkBufferMemoryBarrier b1{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                                 VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, vkbuf(ssr2_hash), ssr2_hash.off, (VkDeviceSize)W * H * 4};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 1, &b1, 0, nullptr);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, ssr2_playout, 0, 1, &set, 0, nullptr);
        vkCmdPushConstants(cb, ssr2_playout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pcv, &pcv);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, ssr2_scatter);
        vkCmdDispatch(cb, (2 * W + 7) / 8, (2 * H + 7) / 8, 1);
        VkBufferMemoryBarrier b2 = b1;
        b2.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT; b2.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 1, &b2, 0, nullptr);
        pcv.hh = (int32_t)H;
        vkCmdPushConstants(cb, ssr2_playout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pcv, &pcv);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, ssr2_resolve);
        vkCmdDispatch(cb, (W + 7) / 8, (H + 7) / 8, 1);
        VkBufferMemoryBarrier b3{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, nullptr, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                                 VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, vkbuf(ssr2_out), ssr2_out.off, (VkDeviceSize)W * H * 4};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 1, &b3, 0, nullptr);
        Tex* st = find_tex(kSsrTex);
        touch(st);
        barrier(cb, st, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkBufferImageCopy bc{};
        bc.bufferOffset = ssr2_out.off;
        bc.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        bc.imageExtent = {W, H, 1};
        vkCmdCopyBufferToImage(cb, vkbuf(ssr2_out), st->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bc);
        barrier(cb, st, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
        tstamp(cb, "water ssr (compute)");
        static int logged = 0;
        if (logged++ < 3)
            vlog("[vk] water ssr frame %llu: %ux%u, camera frame %u, water height %.0f%s\n", (unsigned long long)serial, W, H,
                 cam ? cam->frame.load() : 0u, h, have ? "" : " (no camera/height: sky only)");
    }
    // FNV_OCC_TRACE=<n> (2027-01-01, FO3 water: is the distant LOD terrain in the occlusion map?): every n-th frame, each
    // draw (depth target, depth test/write, viewport depth range, shaders, vertices), clear and the map capture to the log
    bool occ_tracing()
    {
        static const int n = getenv("FNV_OCC_TRACE") ? atoi(getenv("FNV_OCC_TRACE")) : 0;
        return n > 0 && serial > 300 && serial % (uint64_t)n == 0;
    }
    void occ_on_clear(const uint32_t* w)
    {
        if (occ_tracing()) vlog("[occtrace] %llu clear flags %x z %.3f ds %u rt %u vp %d,%d %dx%d (ds draws %u)\n", (unsigned long long)serial, w[0], fl(w[2]), ds,
                                rt[0].id, viewport[0], viewport[1], viewport[2], viewport[3], ds_draws.count(ds) ? ds_draws[ds] : 0u);
        if ((w[0] & 2) && !(w[0] & 1)) occ_capture();      // depth-only: the first-person pass starts over the scene
        if (w[0] & 2) ds_draws.erase(ds);
    }
    void occ_capture(bool main_known = false)
    {
        if (occ_done == serial || !ds || occ_state < 0) return;
        auto n = ds_draws.find(ds);
        if (n == ds_draws.end() || (!main_known && n->second < 100)) return;   // not the main view
        Tex* d = find_tex(ds);
        if (!d || !d->f.depth) return;
        uint32_t W = (d->gw + 3) / 4, H = (d->gh + 3) / 4;
        if (d->gw < 256 || W > PalHiZ::kMaxW || H > PalHiZ::kMaxH) return;
        if (!occ_state) occ_state = occ_init() ? 1 : -1;
        if (occ_state < 0) { vlog("[vk] occlusion: depth reduction unavailable, culling off\n"); g_pal_occlusion = false; return; }
        occ_collect();
        OccSlot* slot = nullptr;
        for (OccSlot& o : occ) if (!o.pending) { slot = &o; break; }
        if (!slot) return;
        occ_done = serial;
        occ_main_rt = rt[0].id;
        if (occ_tracing()) vlog("[occtrace] %llu capture ds %u (%u draws)%s\n", (unsigned long long)serial, ds, n->second, main_known ? " marked" : "");
        VkCommandBuffer cb = touch(d);
        barrier(cb, d, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        VkDescriptorImageInfo ii{occ_smp, d->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkDescriptorBufferInfo bi{vkbuf(slot->out), slot->out.off, (VkDeviceSize)W * H * 4};
        VkWriteDescriptorSet wr[2] = {
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, slot->set, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, slot->set, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &bi, nullptr}};
        vkUpdateDescriptorSets(dev, 2, wr, 0, nullptr);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, occ_pipe);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, occ_playout, 0, 1, &slot->set, 0, nullptr);
        int32_t size[2] = {(int32_t)W, (int32_t)H};
        vkCmdPushConstants(cb, occ_playout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 8, size);
        vkCmdDispatch(cb, (W + 7) / 8, (H + 7) / 8, 1);
        VkBufferMemoryBarrier mb{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, nullptr, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT,
                                 VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, vkbuf(slot->out), slot->out.off, (VkDeviceSize)W * H * 4};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1, &mb, 0, nullptr);
        tstamp(cb, "occlusion depth reduce (compute)");
        // the compute bind points are separate from the graphics ones: the draw caches stay right
        slot->serial = serial; slot->w = W; slot->h = H; slot->pending = true;
    }
    void occ_collect()
    {
        OccSlot* best = nullptr;
        for (OccSlot& o : occ)
            if (o.pending && o.serial < frames_done && (!best || o.serial > best->serial)) best = &o;
        if (!best) return;
        for (OccSlot& o : occ) if (o.pending && o.serial <= best->serial) o.pending = false;   // older ones: of no use now
        uint32_t W = best->w, H = best->h;
        uint32_t q = g_pal_hiz.seq.load(std::memory_order_relaxed);
        g_pal_hiz.seq.store(q + 1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        g_pal_hiz.frame = (uint32_t)best->serial; g_pal_hiz.w = W; g_pal_hiz.h = H;
        memcpy(g_pal_hiz.z, ptr(best->out), (size_t)W * H * sizeof(float));
        g_pal_hiz.seq.store(q + 2, std::memory_order_release);
        if (!occ_published++) vlog("[vk] occlusion: first depth map %ux%u (frame %llu, published at %llu)\n", W, H,
                                   (unsigned long long)best->serial, (unsigned long long)serial);
    }

    // ---- samplers -----------------------------------------------------------------------------------
    VkSampler sampler(const uint32_t* s, bool depth)
    {
        std::vector<uint32_t> key = {s[1], s[2], s[3], s[4], s[5], s[6], s[7], s[8], s[9], depth};
        auto it = samplers.find(key);
        if (it != samplers.end()) return it->second;
        auto addr = [](uint32_t a) {
            switch (a)
            {
            case 2: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
            case 3: case 5: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            case 4: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
            default: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
            }
        };
        VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        si.magFilter = s[5] >= 2 && !depth ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        si.minFilter = s[6] >= 2 && !depth ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        si.mipmapMode = s[7] == 2 && !depth ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
        si.addressModeU = addr(s[1]); si.addressModeV = addr(s[2]); si.addressModeW = addr(s[3]);
        si.mipLodBias = fl(s[8]);
        si.minLod = (float)s[9];
        si.maxLod = (s[7] == 0 || depth) ? (float)s[9] : VK_LOD_CLAMP_NONE;     // no mip filter: the top level only
        // D3D's border colour is any colour; Vulkan's three fixed ones cover what the game uses (0 / black / white)
        uint32_t bc = s[4];
        si.borderColor = bc == 0 ? VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK
                       : (bc & 0xffffff) == 0xffffff ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE : VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
        VkSampler smp = VK_NULL_HANDLE;
        ok(vkCreateSampler(dev, &si, nullptr, &smp), "vkCreateSampler");
        return samplers[key] = smp;
    }

    // ---- clears, fills, stretches (outside render passes; stage 4 moves partial ones into the pass) --------------
    Tex* find_tex(uint32_t id)
    {
        auto it = tex.find(id);
        return it == tex.end() || !it->second->img ? nullptr : it->second.get();
    }
    static VkClearColorValue argb(uint32_t c)
    {
        VkClearColorValue v;
        v.float32[0] = ((c >> 16) & 255) / 255.f; v.float32[1] = ((c >> 8) & 255) / 255.f;
        v.float32[2] = (c & 255) / 255.f; v.float32[3] = (c >> 24) / 255.f;
        return v;
    }
    // ---- render passes ------------------------------------------------------------------------------------------------
    VkImageView att_view(Tex* t, uint32_t face, uint32_t level)
    {
        uint32_t k = face << 8 | level;
        auto it = t->att_views.find(k);
        if (it != t->att_views.end()) return it->second;
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = t->img;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = t->format;
        vi.subresourceRange = {t->aspect(), level, 1, t->kind == 1 ? face : 0, 1};
        VkImageView v = VK_NULL_HANDLE;
        ok(vkCreateImageView(dev, &vi, nullptr, &v), "vkCreateImageView(attachment)");
        return t->att_views[k] = v;
    }
    Tex* substitute_depth(uint32_t w, uint32_t h)
    {
        auto& d = sub_depth[{w, h}];
        if (!d)
        {
            d = std::make_unique<Tex>();
            d->id = 0; d->kind = 4; d->fmt = 75; d->w = d->gw = w; d->h = d->gh = h;
            d->render = true; d->f = format_of(75, true);
            if (!make_image(d.get(), d->f.vk)) return nullptr;
        }
        return d->img ? d.get() : nullptr;
    }
    // attachments: [0..3] colour, 4 depth; `clear` bits as pclear
    VkRenderPass render_pass(Tex* const* att, int ncolor, uint32_t clear, int dmode = 0)
    {
        uint32_t fmt[5];
        for (int i = 0; i < 5; ++i) fmt[i] = att[i] ? (uint32_t)att[i]->format : 0;
        return render_pass_fmt(fmt, ncolor, clear, dmode);
    }
    // by attachment formats (0 = none): pipeline list records name their pass this way. dmode: the depth mode (pdmode;
    // load/store ops do not affect render pass compatibility, so pipelines and framebuffers made with mode 0 fit)
    VkRenderPass render_pass_fmt(const uint32_t* fmt, int ncolor, uint32_t clear, int dmode = 0)
    {
        std::vector<uint32_t> key = {(uint32_t)ncolor, clear | (uint32_t)dmode << 8};
        for (int i = 0; i < 5; ++i) key.push_back(fmt[i]);
        auto it = render_passes.find(key);
        if (it != render_passes.end()) return it->second;
        VkAttachmentDescription ad[5];
        VkAttachmentReference cref[4], dref;
        uint32_t n = 0;
        for (int i = 0; i < ncolor; ++i)
        {
            if (!fmt[i]) { cref[i] = {VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_UNDEFINED}; continue; }
            ad[n] = {0, (VkFormat)fmt[i], VK_SAMPLE_COUNT_1_BIT, (clear >> i) & 1 ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD,
                     VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
                     VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
            cref[i] = {n++, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        }
        if (fmt[4])
        {
            // FNV_VK_DEPTH_DISCARD=1 (measurement only: later passes that load depth see garbage): what the depth and
            // stencil write-back at the end of every pass costs
            static const bool ddis = getenv("FNV_VK_DEPTH_DISCARD") && atoi(getenv("FNV_VK_DEPTH_DISCARD"));
            const VkAttachmentLoadOp kLoadNone = (VkAttachmentLoadOp)1000400000;     // VK_ATTACHMENT_LOAD_OP_NONE_KHR
            const VkAttachmentStoreOp kStoreNone = (VkAttachmentStoreOp)1000301000;  // VK_ATTACHMENT_STORE_OP_NONE
            const VkAttachmentStoreOp dst = ddis ? VK_ATTACHMENT_STORE_OP_DONT_CARE : dmode ? kStoreNone : VK_ATTACHMENT_STORE_OP_STORE;
            const VkAttachmentLoadOp dld = dmode == 2 ? kLoadNone : VK_ATTACHMENT_LOAD_OP_LOAD;
            ad[n] = {0, (VkFormat)fmt[4], VK_SAMPLE_COUNT_1_BIT, clear & 16 ? VK_ATTACHMENT_LOAD_OP_CLEAR : dld,
                     dst, clear & 32 ? VK_ATTACHMENT_LOAD_OP_CLEAR : dld,
                     dst, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                     VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
            dref = {n++, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
        }
        VkSubpassDescription sd{};
        sd.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        sd.colorAttachmentCount = (uint32_t)ncolor;
        sd.pColorAttachments = cref;
        sd.pDepthStencilAttachment = fmt[4] ? &dref : nullptr;
        VkRenderPassCreateInfo ci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, nullptr, 0, n, ad, 1, &sd, 0, nullptr};
        VkRenderPass rp = VK_NULL_HANDLE;
        ok(vkCreateRenderPass(dev, &ci, nullptr, &rp), "vkCreateRenderPass");
        return render_passes[key] = rp;
    }
    // the targets the D3D state names; the pass becomes PENDING for them unless it is already theirs
    bool target_pass()
    {
        PassKey k;
        Tex* att[5] = {};
        uint32_t w = 0, h = 0;
        int ncolor = 0;
        float sx = 1.f, sy = 1.f;
        for (int i = 0; i < 4; ++i)
        {
            const uint32_t id = map_id(rt[i].id);
            Tex* t = find_tex(id);
            if (!t || t->f.depth || !t->render || t->kind == 2) continue;
            uint32_t lw = std::max(t->gw >> rt[i].level, 1u), lh = std::max(t->gh >> rt[i].level, 1u);
            if (!ncolor && t->gw != t->w >> t->skip) { sx = (float)t->gw / t->w; sy = (float)t->gh / t->h; }
            k.id[i] = id; k.face[i] = rt[i].face; k.level[i] = rt[i].level;
            att[i] = t;
            w = w ? std::min(w, lw) : lw;
            h = h ? std::min(h, lh) : lh;
            ncolor = i + 1;
        }
        Tex* d = find_tex(ds);
        if (d && d->f.depth)
        {
            if (ncolor && (d->gw < w || d->gh < h))
            {
                d = substitute_depth(w, h);
                k.id[4] = ~0u; k.face[4] = w; k.level[4] = h;
            }
            else k.id[4] = ds;
            att[4] = d;
            if (d && !ncolor)
            {
                w = d->gw; h = d->gh;
                if (d->gw != d->w) { sx = (float)d->gw / d->w; sy = (float)d->gh / d->h; }
            }
        }
        if (!ncolor && !att[4]) return false;
        if (pstate != P_NONE && k == pkey) return true;
        close_pass();
        pkey = k;
        memcpy(patt, att, sizeof patt);
        pw = w; ph = h; pncolor = ncolor;
        cur_sx = sx; cur_sy = sy;
        pclear = 0;
        if (ui_depth_clear && ui_phase && k.id[4] == ~0u && att[4])
        {                                   // the interface over a scaled depth surface: a native substitute, cleared once
            ui_depth_clear = false;
            pclear_val[4].depthStencil = {1.f, 0};
            pclear |= 16 | ((att[4]->aspect() & VK_IMAGE_ASPECT_STENCIL_BIT) ? 32 : 0);
        }
        pstate = P_PENDING;
        return true;
    }
    // dneed: what the first operation does with depth/stencil (bit0 tests it, bit1 writes it); 3 (the default) for
    // anything not known to leave it alone
    void begin_pass(uint32_t dneed = 3)
    {
        if (pstate != P_PENDING) return;
        VkCommandBuffer cb = main_cb();
        for (int i = 0; i < 5; ++i)
        {
            Tex* t = patt[i];
            if (!t) continue;
            t->used = serial;
            if (i < 4) barrier(cb, t, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                               VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
            else barrier(cb, t, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                         VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                         VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT);
        }
        // attachments written by an earlier pass (same layout, no transition above)
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr,
                           VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                           VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                               VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                 VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                             0, 1, &mb, 0, nullptr, 0, nullptr);
        prp_compat = render_pass(patt, pncolor, 0);
        if (ds_none && patt[4])
        {
            if (!pdcont)
            {
                pdkey = (uint64_t)pdidx++ << 48 ^ (uint64_t)patt[4]->id << 24 ^ (patt[0] ? (uint64_t)patt[0]->id : 0) ^ (uint64_t)pncolor << 44;
                pdseen = 0;
                auto it = dhist.find(pdkey);
                if (it != dhist.end()) dneed |= it->second;
            }
            pdseen |= (uint8_t)dneed | ((pclear & 48) ? 2 : 0);
        }
        pdcont = false;
        pdmode = !ds_none || !patt[4] || (pclear & 48) || (dneed & 2) ? 0 : dneed & 1 ? 1 : 2;
        if (patt[4]) ++dpass[pdmode];
        VkRenderPass rp = pclear || pdmode ? render_pass(patt, pncolor, pclear, pdmode) : prp_compat;
        if (vkt)
        {
            char lb[96];
            snprintf(lb, sizeof lb, "pass %s%u %ux%u %dc%s%s clear %c%c%c", tpass_in_frame >= 12 ? ">=" : "#",
                     std::min(tpass_in_frame, 12u), pw, ph, pncolor, patt[4] ? (pdmode == 2 ? "+d(none)" : pdmode ? "+d(test)" : "+d") : "",
                     pncolor && patt[0] && patt[0]->id == 1 ? " back" : "", pclear & 15 ? 'C' : '-', pclear & 16 ? 'D' : '-',
                     pclear & 32 ? 'S' : '-');
            tcur = std::string(lb) + " rt" + std::to_string(patt[0] ? patt[0]->id : 0);
            ++tpass_in_frame;
            tdraws_pass = 0; tverts_pass = 0; tbig = 0;
        }
        // framebuffer: [compatible pass, views..., w, h]
        std::vector<uint64_t> fk = {(uint64_t)prp_compat};
        VkImageView views[5];
        VkClearValue cv[5];
        uint32_t n = 0;
        for (int i = 0; i < 5; ++i)
        {
            if (!patt[i]) continue;
            views[n] = att_view(patt[i], i < 4 ? pkey.face[i] : 0, i < 4 ? pkey.level[i] : 0);
            cv[n] = pclear_val[i];
            fk.push_back((uint64_t)views[n]);
            ++n;
        }
        fk.push_back(pw); fk.push_back(ph);
        VkFramebuffer& fb = framebuffers[fk];
        if (!fb)
        {
            VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, nullptr, 0, prp_compat, n, views, pw, ph, 1};
            ok(vkCreateFramebuffer(dev, &fi, nullptr, &fb), "vkCreateFramebuffer");
        }
        VkRenderPassBeginInfo bi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, nullptr, rp, fb, {{0, 0}, {pw, ph}}, n, cv};
        vkCmdBeginRenderPass(cb, &bi, VK_SUBPASS_CONTENTS_INLINE);
        pstate = P_OPEN;
        pclear = 0;
        ++pass_begins;
    }
    void close_pass()
    {
        if (pstate == P_PENDING && pclear) begin_pass(0);      // clears with nothing drawn after them (a depth clear: mode 0)
        if (pstate == P_OPEN)
        {
            if (ds_none && patt[4]) { if (dhist.size() > 8192) dhist.clear(); dhist[pdkey] = pdseen; }
            vkCmdEndRenderPass(main_cb());
            if (vkt)
            {
                tstamp(main_cb(), tcur);
                tdraws[tcur] += tdraws_pass;
                tverts[tcur] += tverts_pass;
                if (tbig) tbig_ids[tcur] = {tbig_vs, tbig_ps};
                if (tbig) tbigs[tcur] = "largest draw " + std::to_string(tbig) + " verts, vs " + std::to_string(tbig_vs) +
                                        " ps " + std::to_string(tbig_ps);
            }
        }
        pstate = P_NONE;
    }

    // ---- clears and fills ---------------------------------------------------------------------------------------------
    void clear(const uint32_t* w)
    {
        uint32_t flags = w[0];
        if (!target_pass()) return;
        bool stencil_ok = patt[4] && (patt[4]->aspect() & VK_IMAGE_ASPECT_STENCIL_BIT);
        uint32_t bits = 0;
        if (flags & 1) for (int i = 0; i < pncolor; ++i) if (patt[i]) bits |= 1u << i;
        if ((flags & 2) && patt[4]) bits |= 16;
        if ((flags & 4) && stencil_ok) bits |= 32;
        if (!bits) return;
        // D3D clears the viewport rectangle (and the scissor rectangle when scissoring is on)
        int32_t x0 = viewport[0], y0 = viewport[1], x1 = viewport[0] + viewport[2], y1 = viewport[1] + viewport[3];
        if (rs[RS_SCISSORTESTENABLE])
        {
            x0 = std::max(x0, scissor[0]); y0 = std::max(y0, scissor[1]); x1 = std::min(x1, scissor[2]); y1 = std::min(y1, scissor[3]);
        }
        if (cur_sx != 1.f || cur_sy != 1.f) { int32_t q[4] = {x0, y0, x1, y1}; scale_rect(q); x0 = q[0]; y0 = q[1]; x1 = q[2]; y1 = q[3]; }
        x0 = std::max(x0, 0); y0 = std::max(y0, 0); x1 = std::min(x1, (int32_t)pw); y1 = std::min(y1, (int32_t)ph);
        if (x1 <= x0 || y1 <= y0) return;
        VkClearValue col, dsv;
        col.color = argb(w[1]);
        dsv.depthStencil = {fl(w[2]), w[3] & 255};
        bool full = x0 == 0 && y0 == 0 && x1 == (int32_t)pw && y1 == (int32_t)ph;
        ++clears;
        if (pstate == P_PENDING && full)
        {
            for (int i = 0; i < 4; ++i) if (bits & (1u << i)) pclear_val[i] = col;
            if (bits & 16) pclear_val[4].depthStencil.depth = dsv.depthStencil.depth;
            if (bits & 32) pclear_val[4].depthStencil.stencil = dsv.depthStencil.stencil;
            pclear |= bits;
            return;
        }
        ++clears_partial;
        if (pstate == P_OPEN && patt[4] && (bits & 48))   // a depth write
        {
            pdseen |= 2;
            if (pdmode) { close_pass(); ++dsplits; target_pass(); pdcont = true; }
        }
        begin_pass(bits & 48 ? 3 : 0);
        VkClearAttachment ca[5];
        uint32_t n = 0;
        for (int i = 0; i < 4; ++i) if (bits & (1u << i)) ca[n++] = {VK_IMAGE_ASPECT_COLOR_BIT, (uint32_t)i, col};
        if (bits & 48)
            ca[n++] = {(bits & 16 ? (VkImageAspectFlags)VK_IMAGE_ASPECT_DEPTH_BIT : 0u) | (bits & 32 ? (VkImageAspectFlags)VK_IMAGE_ASPECT_STENCIL_BIT : 0u),
                       0, dsv};
        VkClearRect r{{{x0, y0}, {(uint32_t)(x1 - x0), (uint32_t)(y1 - y0)}}, 0, 1};
        vkCmdClearAttachments(main_cb(), n, ca, 1, &r);
    }
    void color_fill(const uint32_t* w)
    {
        Tex* t = find_tex(map_id(w[0]));
        if (!t || t->f.depth) return;
        int32_t l = (int32_t)w[3], tp = (int32_t)w[4], r = (int32_t)w[5], b = (int32_t)w[6];
        if (!(l == -1 && r == -1)) { int32_t q[4] = {l, tp, r, b}; scale_tex_rect(t, q); l = q[0]; tp = q[1]; r = q[2]; b = q[3]; }
        if (!(l == -1 && r == -1) && (l > 0 || tp > 0 || (uint32_t)r < t->gw || (uint32_t)b < t->gh))
        {
            // part of the surface: a render pass on it alone, cleared in the rectangle
            if (!t->render || t->kind == 2) { warn("partial colour fill of a non-target surface skipped"); return; }
            close_pass();
            Target save_rt[4];
            memcpy(save_rt, rt, sizeof rt);
            uint32_t save_ds = ds;
            for (auto& x : rt) x = Target();
            rt[0] = {w[0], t->kind == 1 ? w[1] : 0, w[2]};   // the D3D id (target_pass maps the back buffer again)
            ds = 0;
            if (target_pass())
            {
                begin_pass();
                int32_t x0 = std::max(l, 0), y0 = std::max(tp, 0), x1 = std::min(r, (int32_t)pw), y1 = std::min(b, (int32_t)ph);
                if (x1 > x0 && y1 > y0)
                {
                    VkClearAttachment ca{VK_IMAGE_ASPECT_COLOR_BIT, 0, {}};
                    ca.clearValue.color = argb(w[7]);
                    VkClearRect cr{{{x0, y0}, {(uint32_t)(x1 - x0), (uint32_t)(y1 - y0)}}, 0, 1};
                    vkCmdClearAttachments(main_cb(), 1, &ca, 1, &cr);
                }
                close_pass();
            }
            memcpy(rt, save_rt, sizeof rt);
            ds = save_ds;
            return;
        }
        VkCommandBuffer cb = touch(t);
        barrier(cb, t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkClearColorValue c = argb(w[7]);
        VkImageSubresourceRange rg{VK_IMAGE_ASPECT_COLOR_BIT, w[2], 1, t->kind == 1 ? w[1] : 0, 1};
        vkCmdClearColorImage(cb, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &c, 1, &rg);
    }

    // ---- draws --------------------------------------------------------------------------------------------------------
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
    // per-frame ring: `n` bytes, aligned; null when it does not fit a chunk
    uint8_t* transient(VkDeviceSize n, VkDeviceSize align, VkBuffer* buf, VkDeviceSize* off)
    {
        if (n > kChunk) return nullptr;
        VkDeviceSize o = (tused + align - 1) & ~(align - 1);
        if (tchunk.block < 0 || o + n > kChunk)
        {
            release(tchunk);
            tchunk = alloc(1, kChunk + kSlack, std::max<VkDeviceSize>(256, ubo_align), 0);
            if (tchunk.block < 0) return nullptr;
            o = 0;
            for (auto& v : ubo_ver) v = ~0ull;      // constants live in the chunk: written again
        }
        tused = o + n;
        *buf = vkbuf(tchunk);
        *off = tchunk.off + o;
        return ptr(tchunk) + o;
    }
    VkDescriptorSet ubo_set(VkBuffer b)
    {
        auto it = ubo_sets.find(b);
        if (it != ubo_sets.end()) return it->second;
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, ubo_pool, 1, &ubo_layout};
        VkDescriptorSet set = VK_NULL_HANDLE;
        if (!ok(vkAllocateDescriptorSets(dev, &ai, &set), "vkAllocateDescriptorSets(constants)")) return VK_NULL_HANDLE;
        VkDescriptorBufferInfo bi[4] = {{b, 0, 256 * 16}, {b, 0, 224 * 16}, {b, 0, VK_INT_BLOCK_BYTES}, {b, 0, VK_INT_BLOCK_BYTES}};
        VkWriteDescriptorSet wr[4];
        for (uint32_t i = 0; i < 4; ++i)
            wr[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, i, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, nullptr, &bi[i], nullptr};
        vkUpdateDescriptorSets(dev, 4, wr, 0, nullptr);
        return ubo_sets[b] = set;
    }
    // the four constant blocks for this draw (re-written when changed); false: no ring space
    bool constants(const Shader* vsh, const Shader* psh, VkDescriptorSet* set, uint32_t offs[4])
    {
        VkBuffer b; VkDeviceSize o;
        // room for all four first, so they share one chunk (one descriptor set)
        if (!transient(256 * 16 + 224 * 16 + 2 * VK_INT_BLOCK_BYTES + 4 * ubo_align, 1, &b, &o)) return false;
        tused -= 256 * 16 + 224 * 16 + 2 * VK_INT_BLOCK_BYTES + 4 * ubo_align;
        uint32_t vn = (uint32_t)vsh->info.const_count, pn = (uint32_t)psh->info.const_count;
        auto put = [&](int k, const void* src, uint32_t bytes, uint64_t ver) {
            if (ubo_ver[k] == ver && (k >= 2 || ubo_cnt[k] >= bytes)) return;
            uint8_t* p = transient(bytes ? bytes : 16, ubo_align, &b, &o);
            if (bytes) memcpy(p, src, bytes);
            ubo_off[k] = (uint32_t)o;                // (the descriptor covers its block's buffer from 0)
            ubo_ver[k] = ver;
            if (k < 2) ubo_cnt[k] = bytes;
        };
        put(0, vsc, vn * 16, vver);
        put(1, psc, pn * 16, pver);
        if (vsh->info.uses_int || vsh->info.uses_bool)
        {
            int32_t blk[128] = {};
            memcpy(blk, vsi, 256);
            for (int i = 0; i < 16; ++i) blk[64 + i * 4] = vsb[i];
            put(2, blk, VK_INT_BLOCK_BYTES, viver);
        }
        if (psh->info.uses_int || psh->info.uses_bool)
        {
            int32_t blk[128] = {};
            memcpy(blk, psi, 256);
            for (int i = 0; i < 16; ++i) blk[64 + i * 4] = psb[i];
            put(3, blk, VK_INT_BLOCK_BYTES, piver);
        }
        *set = ubo_set(vkbuf(tchunk));
        for (int k = 0; k < 4; ++k) offs[k] = ubo_off[k];
        return *set != VK_NULL_HANDLE;
    }
    VkDescriptorSet alloc_tex_set()
    {
        Frame& f = cur();
        for (;;)
        {
            if (f.dpool == f.dpools.size())
            {
                VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2048 * 6};
                VkDescriptorPoolCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 2048, 1, &ps};
                VkDescriptorPool p = VK_NULL_HANDLE;
                if (!ok(vkCreateDescriptorPool(dev, &ci, nullptr, &p), "vkCreateDescriptorPool")) return VK_NULL_HANDLE;
                f.dpools.push_back(p);
            }
            VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, f.dpools[f.dpool], 1, &tex_layout};
            VkDescriptorSet set = VK_NULL_HANDLE;
            VkResult r = vkAllocateDescriptorSets(dev, &ai, &set);
            if (r == VK_SUCCESS) return set;
            ++f.dpool;                                       // full: the next pool
        }
    }
    bool bound_as_target(uint32_t id)
    {
        if (!id) return false;
        for (auto& r : rt) if (r.id == id) return true;
        return ds == id;
    }

    void draw(uint32_t op, const uint32_t* w, uint32_t bytes)
    {
        query_flush();
        ++draws;
        if (!vs || !ps) { ++skip_ff; return; }
        Program* pr = program(vs, ps);
        if (!pr) { ++skip_prog; return; }
        const Shader* vsh = shaders[vs].get();
        const Shader* psh = shaders[ps].get();
        if (ssr_div && psh->water && occ_main_rt && rt[0].id == occ_main_rt && ssr_done != serial) ssr_probe();   // FNV_SSR_PROBE
        // FNV_WATER_SSR: the reflection texture for this frame's water, bound in place of the reflection map (s0)
        uint32_t ssr_saved = ~0u;
        if (psh->water && occ_main_rt && rt[0].id == occ_main_rt && ssr_enabled())
        {
            if (ssr2_done != serial) ssr2_run();
            if (find_tex(kSsrTex)) { ssr_saved = stage_tex[0]; stage_tex[0] = kSsrTex; }
        }
        struct SsrRestore { uint32_t* slot; uint32_t v; ~SsrRestore() { if (v != ~0u) *slot = v; } } ssr_restore{&stage_tex[0], ssr_saved};
        if (!target_pass()) { ++skip_other; return; }
        const std::vector<Elem>* el = elements();
        if (!el) { ++skip_other; return; }
        uint32_t prim = w[0], count = 0, start = 0;
        int32_t base = 0;
        bool indexed = false, up = false, up_idx32 = false;
        uint32_t up_stride = 0;
        VkBuffer up_vb = VK_NULL_HANDLE, up_ib = VK_NULL_HANDLE;
        VkDeviceSize up_vo = 0, up_io = 0;
        const uint8_t* data = (const uint8_t*)w;
        if (prim == 1) { warn("point list draws skipped"); ++skip_other; return; }
        if (op == OP_DRAW) { start = w[1]; count = prim_vertices(prim, w[2]); }
        else if (op == OP_DRAW_INDEXED) { base = (int32_t)w[1]; start = w[4]; count = prim_vertices(prim, w[5]); indexed = true; }
        else if (op == OP_DRAW_UP)
        {
            count = prim_vertices(prim, w[1]); up_stride = w[2];
            if (16 + w[3] > bytes) return;
            uint8_t* p = transient(w[3], 16, &up_vb, &up_vo);
            if (!p) { warn("draw-UP data larger than a ring chunk skipped"); return; }
            memcpy(p, data + 16, w[3]);
            up = true;
        }
        else
        {
            count = prim_vertices(prim, w[3]); up_idx32 = w[4] != 0; up_stride = w[5];
            uint32_t ib = w[6], vb = w[7], vstart = 32 + ((ib + 3) & ~3u);
            if (vstart + vb > bytes) return;
            uint8_t* pi = transient(ib, 16, &up_ib, &up_io);
            uint8_t* pv = pi ? transient(vb, 16, &up_vb, &up_vo) : nullptr;
            if (!pv) { warn("draw-UP data larger than a ring chunk skipped"); return; }
            memcpy(pi, data + 32, ib);
            memcpy(pv, data + vstart, vb);
            up = indexed = true;
        }
        if (!count) return;

        // textures: what each sampler register reads; layouts fixed before the pass begins
        Tex* tsel[VK_SAMPLERS] = {};
        bool need_transition = false;
        for (int pass = 0; pass < 2; ++pass)
        {
            const D3dShaderInfo& info = pass ? psh->info : vsh->info;
            for (auto& sm : info.samplers)
            {
                int binding = pass ? sm.reg : VK_VS_SAMPLER_BASE + sm.reg;
                int stage = binding;
                if (binding >= VK_SAMPLERS) continue;
                uint32_t want_kind = sm.type == 3 ? 1 : sm.type == 4 ? 2 : 0;
                Tex* t = find_tex(stage_tex[stage]);
                if (t && (t->kind == 1 ? 1u : t->kind == 2 ? 2u : 0u) != want_kind) t = nullptr;
                if (t && bound_as_target(t->id)) t = nullptr;
                if (!t) t = dummy[want_kind].get();
                tsel[binding] = t;
                if (t->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) need_transition = true;
            }
        }
        if (need_transition)
        {
            if (pstate == P_OPEN) { close_pass(); ++pass_breaks; target_pass(); }
            for (Tex* t : tsel)
                if (t && t->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
                    barrier(main_cb(), t, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_READ_BIT,
                            VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
        }
        // what this draw does with depth/stencil (as the pipeline below: no depth write without the test; stencil
        // counts as a write); an open pass whose depth mode is too weak for it ends and continues in a stronger one
        uint32_t dneed = 0;
        if (patt[4])
        {
            bool zt = rs[RS_ZENABLE] != 0, st = rs[RS_STENCILENABLE] && (patt[4]->aspect() & VK_IMAGE_ASPECT_STENCIL_BIT);
            dneed = (zt || st ? 1u : 0u) | ((zt && rs[RS_ZWRITEENABLE]) || st ? 2u : 0u);
        }
        if (pstate == P_OPEN && patt[4])
        {
            pdseen |= (uint8_t)dneed;
            if (pdmode && ((dneed & 2) || ((dneed & 1) && pdmode == 2))) { close_pass(); ++dsplits; target_pass(); pdcont = true; }
        }
        begin_pass(dneed);
        VkCommandBuffer cb = main_cb();

        // vertex input
        bool instanced = (streams[0].freq & 0x40000000u) != 0;
        uint32_t instances = instanced ? (streams[0].freq & 0xffff ? streams[0].freq & 0xffff : 1) : 1;
        VkVertexInputAttributeDescription va[16];
        VkVertexInputBindingDescription vb[16];
        VkBuffer vbuf[16];
        VkDeviceSize voff[16];
        uint32_t na = 0, nb = 0, bgra = 0, bound = 0;
        bool dummy_used = false;
        for (auto& in : vsh->info.inputs)
        {
            if (in.reg >= 16) continue;
            const Elem* e = nullptr;
            for (auto& x : *el) if (x.usage == (uint32_t)in.usage && x.index == (uint32_t)in.index) { e = &x; break; }
            if (!e || (e->stream & 15) == 15)
            {
                va[na++] = {(uint32_t)in.reg, 15, VK_FORMAT_R32G32B32A32_SFLOAT, 0};
                dummy_used = true;
                continue;
            }
            bool rgba;
            VkFormat f = decl_format(e->type, bgra_vertex, &rgba);
            if (rgba) bgra |= 1u << in.reg;
            uint32_t s_ = e->stream & 15;
            va[na++] = {(uint32_t)in.reg, s_, f, e->offset};
            if (bound & (1u << s_)) continue;
            bound |= 1u << s_;
            if (up && s_ == 0) { vbuf[nb] = up_vb; voff[nb] = up_vo; vb[nb] = {0, up_stride, VK_VERTEX_INPUT_RATE_VERTEX}; }
            else
            {
                const Stream& st = streams[s_];
                auto bi = bufs.find(st.id);
                if (bi == bufs.end() || bi->second->r.block < 0) { ++skip_other; return; }
                Buf& b = *bi->second;
                b.used = serial;
                vbuf[nb] = vkbuf(b.r); voff[nb] = b.r.off + st.offset;
                bool per_inst = instanced && (st.freq & 0x80000000u);
                vb[nb] = {s_, st.stride, per_inst ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
            }
            ++nb;
        }
        if (dummy_used) { vbuf[nb] = vkbuf(dummy_vb); voff[nb] = dummy_vb.off; vb[nb++] = {15, 0, VK_VERTEX_INPUT_RATE_VERTEX}; }

        // fixed-function state
        bool has_depth = patt[4] != nullptr;
        uint32_t afunc = rs[RS_ALPHATESTENABLE] ? rs[RS_ALPHAFUNC] : 8;
        uint32_t ztest = has_depth && rs[RS_ZENABLE], zwrite = has_depth && rs[RS_ZWRITEENABLE];
        uint32_t st_on = has_depth && rs[RS_STENCILENABLE] && (patt[4]->aspect() & VK_IMAGE_ASPECT_STENCIL_BIT);
        uint32_t blend = rs[RS_ALPHABLENDENABLE] != 0;
        float bias = fl(rs[RS_DEPTHBIAS]), slope = fl(rs[RS_SLOPESCALEDEPTHBIAS]);
        uint32_t bias_on = has_depth && (bias != 0 || slope != 0);
        uint32_t cull = rs[RS_CULLMODE];
        uint32_t drop = 0;   // not inside an occlusion query: a dropped fragment would not be counted
        if (blend_drop)
        {
            bool q = false;
            for (int i = 0; i < 64 && !q; ++i) q = qopen[i] || qdefer[i];
            if (!q) drop = blend_drop_mode(blend, zwrite, st_on, rs[RS_SEPARATEALPHABLENDENABLE], rs[RS_SRCBLEND], rs[RS_DESTBLEND],
                                           rs[RS_BLENDOP], rs[RS_COLORWRITEENABLE]);
            if (drop) ++drop_draws;
        }
        // pipeline
        PipeDesc& d = pdesc;
        d.vs = pr->vs; d.fs = pr->fs; d.rp = prp_compat; d.ncolor = (uint32_t)pncolor;
        d.prim = prim; d.cull = cull; d.ztest = ztest; d.zwrite = zwrite; d.st_on = st_on; d.bias_on = bias_on; d.blend = blend;
        d.afunc = afunc; d.bgra = bgra; d.drop = drop;
        desc_from_rs(d);
        d.na = na; d.nb = nb;
        memcpy(d.va, va, na * sizeof va[0]);
        memcpy(d.vb, vb, nb * sizeof vb[0]);
        std::vector<uint64_t>& k = kbuf;
        pipe_key(k, pr, d);
        VkPipeline pipe;
        if (k == last_key && last_pipe) pipe = last_pipe;   // consecutive draws with the same state skip the map
        else
        {
            auto pit = pipelines.find(k);
            pipe = pit != pipelines.end() ? pit->second : VK_NULL_HANDLE;
            if (!pipe)
            {
                record_pipeline(vsh, psh, d);   // the full state: lists stay valid with dynamic state on or off
                const uint64_t skey = store_dir.empty() || vsh->sha.empty() || psh->sha.empty() ? 0 : store_key(vsh->sha, psh->sha);
                PipeDesc dn = d;
                eds_norm(dn);
                if (pipe_async || pj_flight.count(k))
                {
                    // the worker builds it (or is already building it for the warm-up): skip this draw meanwhile
                    if (!pj_flight.count(k)) pj_submit(k, dn, false, skey);
                    ++async_skips; ++skip_other;
                    return;
                }
                double ms = 0;
                pipe = build_stored(dn, skey, &ms);
                if (!pipe) { warn("vkCreateGraphicsPipelines failed"); ++skip_other; return; }
                pipe_ms += ms;
                ++new_pipelines;
                pipelines[k] = pipe;
            }
            last_key = k; last_pipe = pipe;
        }
        if (pipe != cur_pipe) { vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe); cur_pipe = pipe; }
        if (eds)
        {
            const uint32_t cm = cull == 3 ? VK_CULL_MODE_BACK_BIT : cull == 2 ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_NONE;
            if (cm != cur_dyn[0]) { p_cull(cb, cm); cur_dyn[0] = cm; }
            const uint32_t tp = topology(prim);
            if (tp != cur_dyn[1]) { p_topo(cb, (VkPrimitiveTopology)tp); cur_dyn[1] = tp; }
            if (ztest != cur_dyn[2]) { p_zt(cb, ztest); cur_dyn[2] = ztest; }
            if (zwrite != cur_dyn[3]) { p_zw(cb, zwrite); cur_dyn[3] = zwrite; }
            const uint32_t zop = ztest ? cmp_op(rs[RS_ZFUNC]) : VK_COMPARE_OP_ALWAYS;
            if (zop != cur_dyn[4]) { p_zop(cb, (VkCompareOp)zop); cur_dyn[4] = zop; }
            if (st_on != cur_dyn[5]) { p_st(cb, st_on); cur_dyn[5] = st_on; }
            if (st_on)
            {
                const bool two = rs[RS_TWOSIDEDSTENCILMODE] != 0;
                uint32_t o[8] = {stencil_op(rs[RS_STENCILFAIL]), stencil_op(rs[RS_STENCILPASS]), stencil_op(rs[RS_STENCILZFAIL]),
                                 cmp_op(rs[RS_STENCILFUNC]), 0, 0, 0, 0};
                if (two) { o[4] = stencil_op(rs[RS_CCW_STENCILFAIL]); o[5] = stencil_op(rs[RS_CCW_STENCILPASS]);
                           o[6] = stencil_op(rs[RS_CCW_STENCILZFAIL]); o[7] = cmp_op(rs[RS_CCW_STENCILFUNC]); }
                else memcpy(o + 4, o, 16);
                if (memcmp(o, cur_sops, 16))
                { p_sop(cb, VK_STENCIL_FACE_FRONT_BIT, (VkStencilOp)o[0], (VkStencilOp)o[1], (VkStencilOp)o[2], (VkCompareOp)o[3]); memcpy(cur_sops, o, 16); }
                if (memcmp(o + 4, cur_sops + 4, 16))
                { p_sop(cb, VK_STENCIL_FACE_BACK_BIT, (VkStencilOp)o[4], (VkStencilOp)o[5], (VkStencilOp)o[6], (VkCompareOp)o[7]); memcpy(cur_sops + 4, o + 4, 16); }
            }
            if (eds2 && bias_on != cur_dyn[6]) { p_bias(cb, bias_on); cur_dyn[6] = bias_on; }
        }

        // dynamic state
        float vp[6] = {(float)viewport[0], (float)viewport[1], (float)std::max(viewport[2], 1), (float)std::max(viewport[3], 1), zmin, zmax};
        if (cur_sx != 1.f || cur_sy != 1.f) { vp[0] *= cur_sx; vp[1] *= cur_sy; vp[2] *= cur_sx; vp[3] *= cur_sy; }
#ifdef FNV_GAME_TES5
        // D3D9 pixel centres are at integers, Vulkan's at half-integers: the viewport moves half a pixel right and down
        // (the GLES backend shifts gl_Position instead: gfx_d3dbc.cpp u_hpx). Skyrim only for now.
        vp[0] += 0.5f; vp[1] += 0.5f;
#endif
        if (memcmp(vp, cur_vp, sizeof vp))
        {
            VkViewport v{vp[0], vp[1], vp[2], vp[3], vp[4], vp[5]};
            vkCmdSetViewport(cb, 0, 1, &v);
            memcpy(cur_vp, vp, sizeof vp);
        }
        int32_t sc[4] = {0, 0, (int32_t)pw, (int32_t)ph};
        if (rs[RS_SCISSORTESTENABLE])
        {
            int32_t q[4] = {scissor[0], scissor[1], scissor[2], scissor[3]};
            if (cur_sx != 1.f || cur_sy != 1.f) scale_rect(q);
            sc[0] = std::max(q[0], 0); sc[1] = std::max(q[1], 0);
            sc[2] = std::max(std::min(q[2], (int32_t)pw) - sc[0], 0); sc[3] = std::max(std::min(q[3], (int32_t)ph) - sc[1], 0);
        }
        if (memcmp(sc, cur_sc, sizeof sc))
        {
            VkRect2D r{{sc[0], sc[1]}, {(uint32_t)sc[2], (uint32_t)sc[3]}};
            vkCmdSetScissor(cb, 0, 1, &r);
            memcpy(cur_sc, sc, sizeof sc);
        }
        if (bias_on && (cur_bias[0] != rs[RS_DEPTHBIAS] || cur_bias[1] != rs[RS_SLOPESCALEDEPTHBIAS]))
        {
            vkCmdSetDepthBias(cb, bias * 16777216.f, 0, slope);
            cur_bias[0] = rs[RS_DEPTHBIAS]; cur_bias[1] = rs[RS_SLOPESCALEDEPTHBIAS];
        }
        if (blend && cur_bf != rs[RS_BLENDFACTOR])
        {
            uint32_t bf = rs[RS_BLENDFACTOR];
            float c[4] = {((bf >> 16) & 255) / 255.f, ((bf >> 8) & 255) / 255.f, (bf & 255) / 255.f, (bf >> 24) / 255.f};
            vkCmdSetBlendConstants(cb, c);
            cur_bf = bf;
        }
        if (st_on)
        {
            if (cur_st[0] != (rs[RS_STENCILMASK] & 255)) { vkCmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, rs[RS_STENCILMASK] & 255); cur_st[0] = rs[RS_STENCILMASK] & 255; }
            if (cur_st[1] != (rs[RS_STENCILWRITEMASK] & 255)) { vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, rs[RS_STENCILWRITEMASK] & 255); cur_st[1] = rs[RS_STENCILWRITEMASK] & 255; }
            if (cur_st[2] != (rs[RS_STENCILREF] & 255)) { vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, rs[RS_STENCILREF] & 255); cur_st[2] = rs[RS_STENCILREF] & 255; }
        }
        float aref = (rs[RS_ALPHAREF] & 255) / 255.f;
        if (afunc != 8 && aref != cur_aref)
        {
            vkCmdPushConstants(cb, playout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 4, &aref);
            cur_aref = aref;
        }
        if (cur_fcs[0] != 1.f / cur_sx || cur_fcs[1] != 1.f / cur_sy)
        {
            cur_fcs[0] = 1.f / cur_sx; cur_fcs[1] = 1.f / cur_sy;
            vkCmdPushConstants(cb, playout, VK_SHADER_STAGE_FRAGMENT_BIT, 8, 8, cur_fcs);
        }

        // descriptor sets
        VkDescriptorSet set0;
        uint32_t offs[4];
        if (!constants(vsh, psh, &set0, offs)) { ++skip_other; return; }
        if (set0 != cur_set0 || memcmp(offs, cur_offs, sizeof offs))
        {
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, playout, 0, 1, &set0, 4, offs);
            cur_set0 = set0;
            memcpy(cur_offs, offs, sizeof offs);
        }
        k.clear();
        for (int i = 0; i < VK_SAMPLERS; ++i)
            if (tsel[i])
            {
                tsel[i]->used = serial;
                texstream::State& st = tsel[i]->st;
                if (st.pk)
                {
                    st.last_used = (uint32_t)serial;
                    st.note(tex_need, (uint32_t)serial, bud.set.min_age);
                    if (!st.asked && !st.in_flight && st.res > st.target()) { st.asked = true; stream_asks.push_back(tsel[i]->id); }
                }
                VkSampler smp = sampler(ss[i], tsel[i]->f.depth);
                k.push_back((uint64_t)i); k.push_back((uint64_t)tsel[i]->view); k.push_back((uint64_t)smp);
            }
        if (!k.empty())
        {
            VkDescriptorSet& set1 = tex_sets[k];
            if (!set1)
            {
                set1 = alloc_tex_set();
                if (!set1) { ++skip_other; tex_sets.erase(k); return; }
                VkDescriptorImageInfo ii[VK_SAMPLERS];
                VkWriteDescriptorSet wr[VK_SAMPLERS];
                uint32_t n = 0;
                for (size_t j = 0; j < k.size(); j += 3, ++n)
                {
                    ii[n] = {(VkSampler)k[j + 2], (VkImageView)k[j + 1], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                    wr[n] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set1, (uint32_t)k[j], 0, 1,
                             VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii[n], nullptr, nullptr};
                }
                vkUpdateDescriptorSets(dev, n, wr, 0, nullptr);
            }
            if (set1 != cur_set1)
            {
                vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, playout, 1, 1, &set1, 0, nullptr);
                cur_set1 = set1;
            }
        }

        // the draw
        for (uint32_t i = 0; i < nb; ++i) vkCmdBindVertexBuffers(cb, vb[i].binding, 1, &vbuf[i], &voff[i]);
        if (nodraw) { ++drawn; ++tdraws_pass; return; }
        // a water surface in the main view: count its samples (pal_occlusion.h g_pal_water_*). Not while a game query is
        // open (the blob faults on overlapping queries)
        uint32_t wslot = serial % kFrames, wqi = ~0u;
        if (psh->water && occ_main_rt && rt[0].id == occ_main_rt && wq[wslot] && wq_serial[wslot] == serial && wqn[wslot] < kWaterQueries)
        {
            bool busy = false;
            for (int i = 0; i < 64; ++i) busy |= qopen[i];
            if (!busy) { wqi = wqn[wslot]++; vkCmdBeginQuery(cb, wq[wslot], wqi, qprecise ? VK_QUERY_CONTROL_PRECISE_BIT : 0); }   // imprecise: Mali gives 1 per passing draw
        }
        struct WqEnd { VkCommandBuffer cb; VkQueryPool p; uint32_t i; ~WqEnd() { if (i != ~0u) vkCmdEndQuery(cb, p, i); } } wq_end{cb, wq[wslot], wqi};
        if (up && indexed)
        {
            vkCmdBindIndexBuffer(cb, up_ib, up_io, up_idx32 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
            vkCmdDrawIndexed(cb, count, 1, 0, 0, 0);
        }
        else if (indexed)
        {
            auto ib = bufs.find(indices);
            if (ib == bufs.end() || ib->second->r.block < 0) { ++skip_other; return; }
            Buf& b = *ib->second;
            b.used = serial;
            vkCmdBindIndexBuffer(cb, vkbuf(b.r), b.r.off, b.kind == 2 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
            vkCmdDrawIndexed(cb, count, instances, start, base, 0);
        }
        else vkCmdDraw(cb, count, instances, start, 0);
        ++drawn;
        ++tdraws_pass;
        if (vkt)
        {
            uint64_t nv = (uint64_t)count * std::max(instances, 1u);
            tverts_pass += nv;
            if (nv > tbig) { tbig = nv; tbig_vs = vs; tbig_ps = ps; }
        }
        if (g_pal_occlusion && ds) ++ds_draws[ds];
        if (occ_tracing())
            vlog("[occtrace] %llu draw %u ds %u rt %u z %u/%u f%u vp %.2f..%.2f vs %u %.8s ps %u %.8s n %u\n", (unsigned long long)serial, (unsigned)drawn, ds, rt[0].id,
                 rs[RS_ZENABLE], rs[RS_ZWRITEENABLE], rs[RS_ZFUNC], zmin, zmax, vs, vsh->sha.c_str(), ps, psh->sha.c_str(), count);
    }

    // Everything a graphics pipeline is made from, by value: the draw path fills it from the D3D state, a pipeline list
    // record from its text, and the pipeline worker builds from it alone (no renderer state read there).
    struct PipeDesc
    {
        VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
        VkRenderPass rp = VK_NULL_HANDLE;
        uint32_t ncolor = 0;
        uint32_t prim = 0, cull = 0, ztest = 0, zwrite = 0, st_on = 0, bias_on = 0, blend = 0, afunc = 8, bgra = 0, drop = 0;
        uint32_t zfunc = 0, cw = 15, sb = 0, db = 0, bo = 0, sep = 0, sba = 0, dba = 0, boa = 0;
        uint32_t sfunc = 0, sfail = 0, szfail = 0, spass = 0, two = 0, csfunc = 0, csfail = 0, cszfail = 0, cspass = 0;
        uint32_t na = 0, nb = 0;
        VkVertexInputAttributeDescription va[16];
        VkVertexInputBindingDescription vb[16];
    };
    PipeDesc pdesc;                            // draw-path scratch
    // the D3D render states a pipeline depends on (the rest come from the draw)
    void desc_from_rs(PipeDesc& d) const
    {
        d.zfunc = rs[RS_ZFUNC]; d.cw = rs[RS_COLORWRITEENABLE] & 15;
        d.sb = rs[RS_SRCBLEND]; d.db = rs[RS_DESTBLEND]; d.bo = rs[RS_BLENDOP]; d.sep = rs[RS_SEPARATEALPHABLENDENABLE] != 0;
        d.sba = rs[RS_SRCBLENDALPHA]; d.dba = rs[RS_DESTBLENDALPHA]; d.boa = rs[RS_BLENDOPALPHA];
        d.sfunc = rs[RS_STENCILFUNC]; d.sfail = rs[RS_STENCILFAIL]; d.szfail = rs[RS_STENCILZFAIL]; d.spass = rs[RS_STENCILPASS];
        d.two = rs[RS_TWOSIDEDSTENCILMODE] != 0;
        d.csfunc = rs[RS_CCW_STENCILFUNC]; d.csfail = rs[RS_CCW_STENCILFAIL]; d.cszfail = rs[RS_CCW_STENCILZFAIL]; d.cspass = rs[RS_CCW_STENCILPASS];
    }
    // the pipelines map key (the program and compatible render pass by pointer, the state by value)
    // FNV_VK_EDS=1 (off by default): cull, depth test/write/compare, stencil test/ops, depth-bias enable and the
    // topology within its class are dynamic state, set per draw. H700 Strip: 156 -> 118 pipelines, but the Mali
    // compiler takes longer per pipeline (cold total 10.1 s vs 9.9 s), fps equal (15.06/15.01 vs 14.96/15.09): no gain
    // while the warm-up already moves the compiles to the menu.
    bool eds = false, eds2 = false;
    PFN_vkCmdSetCullModeEXT p_cull = nullptr;
    PFN_vkCmdSetPrimitiveTopologyEXT p_topo = nullptr;
    PFN_vkCmdSetDepthTestEnableEXT p_zt = nullptr;
    PFN_vkCmdSetDepthWriteEnableEXT p_zw = nullptr;
    PFN_vkCmdSetDepthCompareOpEXT p_zop = nullptr;
    PFN_vkCmdSetStencilTestEnableEXT p_st = nullptr;
    PFN_vkCmdSetStencilOpEXT p_sop = nullptr;
    PFN_vkCmdSetDepthBiasEnableEXT p_bias = nullptr;
    uint32_t cur_dyn[8];                       // cull, topology, ztest, zwrite, zop, stencil on, bias on, (spare)
    uint32_t cur_sops[8];                      // front fail/pass/zfail/func, back the same
    void dyn_reset() { memset(cur_dyn, 0xff, sizeof cur_dyn); memset(cur_sops, 0xff, sizeof cur_sops); }
    static uint32_t prim_class(uint32_t p) { return p >= 4 ? 4 : p; }   // triangles (list/strip/fan), lines, points
    // the static part of a description under dynamic state (what the pipeline is built from and keyed by)
    void eds_norm(PipeDesc& d) const
    {
        if (!eds) return;
        d.prim = prim_class(d.prim);
        d.cull = 0; d.ztest = 0; d.zwrite = 0; d.zfunc = 0; d.st_on = 0;
        d.sfunc = d.sfail = d.szfail = d.spass = d.two = d.csfunc = d.csfail = d.cszfail = d.cspass = 0;
        if (eds2) d.bias_on = 0;
    }
    void pipe_key(std::vector<uint64_t>& k, const Program* pr, const PipeDesc& d) const
    {
        k.clear();
        k.push_back((uint64_t)pr); k.push_back((uint64_t)d.rp);
        if (eds)
        {
            k.push_back(prim_class(d.prim) | (eds2 ? 0u : d.bias_on << 15) | (uint64_t)(d.cw & 15) << 16 | (uint64_t)d.afunc << 20 |
                        (uint64_t)d.bgra << 32 | (uint64_t)d.drop << 48 | 1ull << 60);
            if (d.blend)
                k.push_back(1 | d.sb << 1 | d.db << 6 | d.bo << 11 |
                            (d.sep ? (uint64_t)(d.sba | d.dba << 5 | d.boa << 10 | 1u << 15) << 16 : 0));
            for (uint32_t i = 0; i < d.na; ++i) k.push_back(d.va[i].location | d.va[i].binding << 5 | (uint64_t)d.va[i].format << 10 | (uint64_t)d.va[i].offset << 32);
            for (uint32_t i = 0; i < d.nb; ++i) k.push_back(d.vb[i].binding | d.vb[i].inputRate << 5 | (uint64_t)d.vb[i].stride << 8 | 1ull << 63);
            return;
        }
        k.push_back(d.prim | d.cull << 4 | d.ztest << 8 | d.zwrite << 9 | (d.ztest ? d.zfunc : 0) << 10 | d.st_on << 14 | d.bias_on << 15 |
                    (uint64_t)(d.cw & 15) << 16 | (uint64_t)d.afunc << 20 | (uint64_t)d.bgra << 32 | (uint64_t)d.drop << 48);
        if (d.blend)
            k.push_back(1 | d.sb << 1 | d.db << 6 | d.bo << 11 |
                        (d.sep ? (uint64_t)(d.sba | d.dba << 5 | d.boa << 10 | 1u << 15) << 16 : 0));
        if (d.st_on)
            k.push_back(d.sfunc | d.sfail << 4 | d.szfail << 8 | d.spass << 12 | (d.two ? 1u : 0u) << 16 |
                        (uint64_t)(d.csfunc | d.csfail << 4 | d.cszfail << 8 | d.cspass << 12) << 20);
        for (uint32_t i = 0; i < d.na; ++i) k.push_back(d.va[i].location | d.va[i].binding << 5 | (uint64_t)d.va[i].format << 10 | (uint64_t)d.va[i].offset << 32);
        for (uint32_t i = 0; i < d.nb; ++i) k.push_back(d.vb[i].binding | d.vb[i].inputRate << 5 | (uint64_t)d.vb[i].stride << 8 | 1ull << 63);
    }
    // any thread: vkCreateGraphicsPipelines on the shared (internally synchronised) pipeline cache
    VkPipeline build_pipeline(const PipeDesc& d, double* ms, VkPipelineCache cache = VK_NULL_HANDLE, bool use_global = true) const
    {
        VkSpecializationMapEntry me[3] = {{0, 0, 4}, {1, 4, 4}, {2, 8, 4}};
        int32_t spec[3] = {(int32_t)d.afunc, (int32_t)d.bgra, (int32_t)d.drop};
        VkSpecializationInfo si{3, me, 12, spec};
        VkPipelineShaderStageCreateInfo stages[2] = {
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, d.vs, "main", &si},
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, d.fs, "main", &si}};
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, nullptr, 0, d.nb, d.vb, d.na, d.va};
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr, 0, topology(d.prim), VK_FALSE};
        VkPipelineViewportStateCreateInfo vps{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0, 1, nullptr, 1, nullptr};
        VkPipelineRasterizationStateCreateInfo rz{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rz.polygonMode = VK_POLYGON_MODE_FILL;
        // D3DCULL_CCW (3) culls D3D's counter-clockwise faces = back faces, D3D's front being clockwise
        rz.cullMode = d.cull == 3 ? VK_CULL_MODE_BACK_BIT : d.cull == 2 ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_NONE;
        static const bool ccw = getenv("FNV_VK_CCW") != nullptr;
        rz.frontFace = ccw ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
        rz.depthBiasEnable = d.bias_on;
        rz.lineWidth = 1;
        VkPipelineMultisampleStateCreateInfo ms_{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms_.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineDepthStencilStateCreateInfo dss{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        dss.depthTestEnable = d.ztest;
        dss.depthWriteEnable = d.zwrite;
        dss.depthCompareOp = d.ztest ? cmp_op(d.zfunc) : VK_COMPARE_OP_ALWAYS;
        dss.stencilTestEnable = d.st_on;
        if (d.st_on)
        {
            dss.front = {stencil_op(d.sfail), stencil_op(d.spass), stencil_op(d.szfail), cmp_op(d.sfunc), 0xff, 0xff, 0};
            dss.back = d.two ? VkStencilOpState{stencil_op(d.csfail), stencil_op(d.cspass), stencil_op(d.cszfail), cmp_op(d.csfunc), 0xff, 0xff, 0}
                             : dss.front;
        }
        VkPipelineColorBlendAttachmentState ba[4];
        for (int i = 0; i < 4; ++i)
        {
            VkPipelineColorBlendAttachmentState& a = ba[i];
            a = {};
            a.colorWriteMask = d.cw & 15;
            a.blendEnable = d.blend;
            if (d.blend)
            {
                VkBlendFactor s_ = blend_factor(d.sb), dd = blend_factor(d.db);
                if (d.sb == 12) dd = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
                if (d.sb == 13) dd = VK_BLEND_FACTOR_SRC_ALPHA;
                VkBlendFactor sa = s_, da = dd;
                VkBlendOp op = blend_op(d.bo), opa = op;
                if (d.sep) { sa = blend_factor(d.sba); da = blend_factor(d.dba); opa = blend_op(d.boa); }
                // alpha factors cannot be colour ones
                auto alpha_of = [](VkBlendFactor f) {
                    switch (f)
                    {
                    case VK_BLEND_FACTOR_SRC_COLOR: return VK_BLEND_FACTOR_SRC_ALPHA;
                    case VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
                    case VK_BLEND_FACTOR_DST_COLOR: return VK_BLEND_FACTOR_DST_ALPHA;
                    case VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
                    default: return f;
                    }
                };
                a.srcColorBlendFactor = s_; a.dstColorBlendFactor = dd; a.colorBlendOp = op;
                a.srcAlphaBlendFactor = alpha_of(sa); a.dstAlphaBlendFactor = alpha_of(da); a.alphaBlendOp = opa;
            }
        }
        VkPipelineColorBlendStateCreateInfo cbs{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cbs.attachmentCount = d.ncolor;
        cbs.pAttachments = ba;
        VkDynamicState dyn[16] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_DEPTH_BIAS,
                                  VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
                                  VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE};
        uint32_t ndyn = 7;
        if (eds)
        {
            for (VkDynamicState x : {VK_DYNAMIC_STATE_CULL_MODE_EXT, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY_EXT, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE_EXT,
                                     VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE_EXT, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP_EXT,
                                     VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE_EXT, VK_DYNAMIC_STATE_STENCIL_OP_EXT})
                dyn[ndyn++] = x;
            if (eds2) dyn[ndyn++] = VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE_EXT;
        }
        VkPipelineDynamicStateCreateInfo ds_{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, nullptr, 0, ndyn, dyn};
        VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        ci.stageCount = 2;
        ci.pStages = stages;
        ci.pVertexInputState = &vi;
        ci.pInputAssemblyState = &ia;
        ci.pViewportState = &vps;
        ci.pRasterizationState = &rz;
        ci.pMultisampleState = &ms_;
        ci.pDepthStencilState = &dss;
        ci.pColorBlendState = &cbs;
        ci.pDynamicState = &ds_;
        ci.layout = playout;
        ci.renderPass = d.rp;
        uint64_t t0 = SDL_GetPerformanceCounter();
        VkPipeline p = VK_NULL_HANDLE;
        if (vkCreateGraphicsPipelines(dev, cache ? cache : use_global ? pcache : VK_NULL_HANDLE, 1, &ci, nullptr, &p) != VK_SUCCESS)
            p = VK_NULL_HANDLE;
        if (ms) *ms = (SDL_GetPerformanceCounter() - t0) * 1000.0 / SDL_GetPerformanceFrequency();
        return p;
    }
    // ---- pipeline store (FNV_VK_PIPESTORE, default 1) ------------------------------------------------------------------
    // The driver-cache data of the pipelines of one shader pair kept together, in one append-only pack,
    // vkshaders/p_<driver stamp>.pack, with an index file next to it (.idx: hash, offset, length per entry; the last
    // entry of a hash wins), instead of one shared VkPipelineCache: the shared one is read whole at start-up and stays
    // in memory (the full shipped list made it 35 MB on the H700, +16-21 MB rss at the menu); the store reads a pair's
    // entry (tens of KB) when a draw first needs one of its pipelines, into a temporary cache (the build is a cache
    // hit), and appends the entry again when a build added to it. Per pair, not per pipeline: per-pipeline caches lost
    // the reuse of compiled shaders between a pair's pipelines (the H700's full list took 489 s instead of 212 s, 61 MB
    // instead of 35 MB). One pack, not a file each: those took 675 MB of the card (large allocation units). Any thread.
    const bool pipe_store = !getenv("FNV_VK_PIPESTORE") || atoi(getenv("FNV_VK_PIPESTORE"));
    std::string store_dir;   // the pack's path, set by vk_create (with the stamp); empty: the shared cache as before
    mutable std::mutex store_mx;
    mutable std::unordered_map<uint64_t, std::pair<uint64_t, uint32_t>> store_index;   // pair hash -> data offset, length
    mutable int store_fd = -1, store_ifd = -1;
    mutable uint64_t store_end = 0;
    mutable std::atomic<uint64_t> store_hits{0}, store_new{0}, store_grown{0};
    // the shared cache's file: with the store it holds only the renderer's own few pipelines (occlusion, FXAA, depth
    // copy), under another name so an old pipelines.bin (all of a session's pipelines) is not read any more
    const char* pcache_file() const { return store_dir.empty() ? "/pipelines.bin" : "/internal.bin"; }
    static uint64_t store_key(const std::string& vs, const std::string& ps) { return hash64(vs + " " + ps, 0x2545f4914f6cdd1dull); }
    void store_open()
    {
        store_fd = open(store_dir.c_str(), O_RDWR | O_CREAT, 0644);
        store_ifd = open((store_dir + ".idx").c_str(), O_RDWR | O_CREAT, 0644);
        struct stat st, si;
        if (store_fd < 0 || store_ifd < 0 || fstat(store_fd, &st) != 0 || fstat(store_ifd, &si) != 0)
        {
            if (store_fd >= 0) close(store_fd);
            if (store_ifd >= 0) close(store_ifd);
            store_fd = store_ifd = -1; store_dir.clear(); return;
        }
        std::vector<uint64_t> idx((size_t)si.st_size / 16 * 2);
        size_t ni = idx.empty() || pread(store_ifd, idx.data(), idx.size() * 8, 0) == (ssize_t)(idx.size() * 8) ? idx.size() / 2 : 0;
        uint64_t end = 0;
        size_t k = 0;
        for (; k < ni; ++k)
        {
            uint64_t h = idx[2 * k], ol = idx[2 * k + 1], off = ol & 0xffffffffffull, len = ol >> 40;
            if (!len || off + len > (uint64_t)st.st_size) break;   // a torn tail (a crash mid-append)
            store_index[h] = {off, (uint32_t)len};
            end = std::max(end, off + len);
        }
        store_end = end;
        if (ftruncate(store_fd, (off_t)end) != 0 || ftruncate(store_ifd, (off_t)(k * 16)) != 0) {}
        vlog("[vk] pipeline store %s: %zu shader pairs, %.1f MB\n", store_dir.c_str(), store_index.size(), end / 1048576.0);
    }
    std::vector<uint8_t> store_get(uint64_t key) const
    {
        std::vector<uint8_t> data;
        std::unique_lock<std::mutex> lk(store_mx);
        auto it = store_index.find(key);
        if (it == store_index.end()) return data;
        auto e = it->second;
        lk.unlock();
        data.resize(e.second);
        if (pread(store_fd, data.data(), e.second, (off_t)e.first) != (ssize_t)e.second) data.clear();
        return data;
    }
    // a cache's data as the pair's entry (appended; the index's newest entry wins)
    void store_put(uint64_t key, VkPipelineCache c) const
    {
        size_t n = 0;
        if (vkGetPipelineCacheData(dev, c, &n, nullptr) != VK_SUCCESS || !n || n >= (1u << 24)) return;
        std::vector<uint8_t> out(n);
        if (vkGetPipelineCacheData(dev, c, &n, out.data()) != VK_SUCCESS) return;
        std::lock_guard<std::mutex> lk(store_mx);
        if (pwrite(store_fd, out.data(), n, (off_t)store_end) != (ssize_t)n) return;
        uint64_t rec[2] = {key, store_end | (uint64_t)n << 40};
        struct stat si;
        if (fstat(store_ifd, &si) != 0 || pwrite(store_ifd, rec, 16, si.st_size) != 16) return;
        store_index[key] = {store_end, (uint32_t)n};
        store_end += n;
    }
    VkPipelineCache store_cache(const std::vector<uint8_t>& data) const
    {
        VkPipelineCacheCreateInfo cci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, nullptr, 0, data.size(), data.data()};
        VkPipelineCache c = VK_NULL_HANDLE;
        if (vkCreatePipelineCache(dev, &cci, nullptr, &c) == VK_SUCCESS) return c;
        cci.initialDataSize = 0; cci.pInitialData = nullptr;
        return vkCreatePipelineCache(dev, &cci, nullptr, &c) == VK_SUCCESS ? c : VK_NULL_HANDLE;
    }
    // one pipeline of the pair `key` (0: the shared cache, as without the store)
    VkPipeline build_stored(const PipeDesc& d, uint64_t key, double* ms) const
    {
        if (store_dir.empty() || !key) return build_pipeline(d, ms);
        std::vector<uint8_t> data = store_get(key);
        VkPipelineCache c = store_cache(data);
        if (!c) return build_pipeline(d, ms);
        VkPipeline p = build_pipeline(d, ms, c);
        if (p)
        {   // a build the entry did not cover grew the cache: store the grown entry
            size_t n = 0;
            if (vkGetPipelineCacheData(dev, c, &n, nullptr) == VK_SUCCESS && n > data.size())
            { store_put(key, c); ++(data.empty() ? store_new : store_grown); }
            else ++store_hits;
        }
        vkDestroyPipelineCache(dev, c, nullptr);
        return p;
    }

    // ---- pipeline list and worker (FNV_VK_PIPELIST / FNV_VK_PREWARM / FNV_VK_PIPE_ASYNC) ------------------------------
    // Every pipeline a session creates is appended to <cache>/pipelines.txt as a text record (shaders by bytecode
    // hash, attachment formats, the state of PipeDesc), so the list survives driver or cache changes and can be
    // shipped. At start-up the listed pipelines are built on a low-priority worker while the menu and loading
    // screens run and destroyed again: that fills the driver's pipeline cache, so a first use costs a cache hit
    // (~0.3 ms on the H700) instead of a compile (~70 ms), and holds no memory for pipelines the area never uses
    // (FNV_VK_PREWARM, default 2; 1 = keep them, ~0.16 MB each; 0 = off);
    // FNV_VK_PIPELIST names more list files (comma-separated) to warm from (default: vkpipelines.txt in the game
    // folder, if there is one). FNV_VK_PIPE_ASYNC=1: a draw that needs a
    // pipeline nobody has built skips while the worker builds it (no stall; the object is missing for a few frames).
    struct PipeJob { std::vector<uint64_t> key; PipeDesc d; bool warm = false; uint64_t skey = 0; };
    struct PipeRes { std::vector<uint64_t> key; VkPipeline p = VK_NULL_HANDLE; double ms = 0; bool warm = false; };
    std::mutex pj_mx; std::condition_variable pj_cv;
    std::deque<PipeJob> pj_jobs; std::deque<PipeRes> pj_results;
    std::unordered_set<std::vector<uint64_t>, WordHash> pj_flight;   // keys queued or building (renderer thread only)
    std::thread pj_thread;
    bool pj_started = false;
    const int prewarm = getenv("FNV_VK_PREWARM") ? atoi(getenv("FNV_VK_PREWARM")) : 2;
    const bool pipe_async = getenv("FNV_VK_PIPE_ASYNC") && atoi(getenv("FNV_VK_PIPE_ASYNC"));
    const bool pipe_record = !getenv("FNV_VK_PIPELIST_RECORD") || atoi(getenv("FNV_VK_PIPELIST_RECORD"));
    struct WarmRec { std::string vs, ps, line; uint32_t fmt[5] = {}; PipeDesc d; uint64_t retry = 0; };
    std::vector<WarmRec> warm;                 // records not yet built (renderer thread)
    size_t warm_cur = 0;
    std::unordered_set<std::string> rec_seen;  // records already in the local list
    // the GLES program list (glprograms.txt, "G1 <vs sha> <ps sha> <flags>": the shipped cell-tour list) as shader pairs
    // whose Vulkan modules are compiled at the menu (FNV_VK_GLWARM, default 1): a pipeline first met in play then only
    // builds the pipeline, its modules come from vkshaders/*.spv
    struct PairRec { std::string vs, ps; uint64_t retry = 0; };
    std::vector<PairRec> pair_warm;
    size_t pair_cur = 0;
    uint64_t pair_total = 0, pair_done = 0, pair_dropped = 0;
    bool pair_logged = false;
    uint64_t warm_built = 0, warm_hit = 0, warm_dropped = 0, warm_total = 0, async_skips = 0, async_built = 0, pj_dups = 0;
    double warm_ms = 0, async_ms = 0;
    double warm_t0 = 0, warm_t1 = 0;           // seconds since start: first warm job, list finished

    void pj_start()
    {
        if (pj_started) return;   // (detached: joinable() is false afterwards)
        pj_started = true;
        pj_thread = std::thread([this] {
#ifdef __linux__
            setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 10);   // behind the game, renderer and culling threads
#endif
            for (;;)
            {
                PipeJob j;
                {
                    std::unique_lock<std::mutex> lk(pj_mx);
                    pj_cv.wait(lk, [&] { return !pj_jobs.empty(); });
                    j = std::move(pj_jobs.front()); pj_jobs.pop_front();
                }
                PipeRes r; r.key = std::move(j.key); r.warm = j.warm;
                r.p = build_stored(j.d, j.skey, &r.ms);
                if (r.p && j.warm && prewarm == 2) { vkDestroyPipeline(dev, r.p, nullptr); r.p = VK_NULL_HANDLE; }
                std::lock_guard<std::mutex> lk(pj_mx);
                pj_results.push_back(std::move(r));
            }
        });
        pj_thread.detach();
    }
    void pj_submit(const std::vector<uint64_t>& key, const PipeDesc& d, bool w, uint64_t skey = 0)
    {
        pj_start();
        pj_flight.insert(key);
        std::lock_guard<std::mutex> lk(pj_mx);
        pj_jobs.push_back(PipeJob{key, d, w, skey});
        pj_cv.notify_one();
    }
    // renderer thread, each frame: install finished pipelines
    void pj_collect()
    {
        if (pj_flight.empty()) return;
        std::deque<PipeRes> done;
        {
            std::lock_guard<std::mutex> lk(pj_mx);
            done.swap(pj_results);
        }
        for (auto& r : done)
        {
            pj_flight.erase(r.key);
            if (r.warm) { ++warm_built; warm_ms += r.ms; } else { ++async_built; async_ms += r.ms; }
            ++new_pipelines;   // (also for prewarm 2's destroyed ones: the driver cache grew, save it)
            if (!r.p) continue;
            VkPipeline& slot = pipelines[r.key];
            if (slot) { vkDestroyPipeline(dev, r.p, nullptr); ++pj_dups; }   // the draw path built it meanwhile
            else slot = r.p;
        }
        if (warm_t0 && !warm_t1 && warm.empty() && pj_flight.empty())
        {
            warm_t1 = SDL_GetTicks() / 1000.0;
            vlog("[vk] pipeline warm-up done at %.1f s: %llu built (%.0f ms on the worker), %llu already present, %llu dropped (shaders "
                 "not loaded), %llu shaders from the game files\n", warm_t1, (unsigned long long)warm_built, warm_ms,
                 (unsigned long long)warm_hit, (unsigned long long)warm_dropped, (unsigned long long)src_used);
            shsrc_release();
        }
    }
    // the text record of a pipeline (one line)
    static std::string pipe_record_line(const std::string& vs, const std::string& ps, const uint32_t fmt[5], const PipeDesc& d)
    {
        char b[2048];
        int n = snprintf(b, sizeof b, "P1 %s %s %u %u %u %u %u %u  %u %u %u %u %u %u %u %u %u %u  %u %u %u %u %u %u %u %u %u  %u %u %u %u %u %u %u %u %u  %u",
                         vs.c_str(), ps.c_str(), d.ncolor, fmt[0], fmt[1], fmt[2], fmt[3], fmt[4],
                         d.prim, d.cull, d.ztest, d.zwrite, d.st_on, d.bias_on, d.blend, d.afunc, d.bgra, d.drop,
                         d.zfunc, d.cw, d.sb, d.db, d.bo, d.sep, d.sba, d.dba, d.boa,
                         d.sfunc, d.sfail, d.szfail, d.spass, d.two, d.csfunc, d.csfail, d.cszfail, d.cspass, d.na);
        for (uint32_t i = 0; i < d.na && n < (int)sizeof b - 64; ++i)
            n += snprintf(b + n, sizeof b - n, " %u %u %u %u", d.va[i].location, d.va[i].binding, (uint32_t)d.va[i].format, d.va[i].offset);
        n += snprintf(b + n, sizeof b - n, "  %u", d.nb);
        for (uint32_t i = 0; i < d.nb && n < (int)sizeof b - 64; ++i)
            n += snprintf(b + n, sizeof b - n, " %u %u %u", d.vb[i].binding, (uint32_t)d.vb[i].inputRate, d.vb[i].stride);
        return std::string(b, n);
    }
    static bool parse_record(const std::string& line, WarmRec& w)
    {
        char vs[64], ps[64];
        PipeDesc& d = w.d;
        int used = 0;
        if (sscanf(line.c_str(), "P1 %63s %63s %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u%n",
                   vs, ps, &d.ncolor, &w.fmt[0], &w.fmt[1], &w.fmt[2], &w.fmt[3], &w.fmt[4],
                   &d.prim, &d.cull, &d.ztest, &d.zwrite, &d.st_on, &d.bias_on, &d.blend, &d.afunc, &d.bgra, &d.drop,
                   &d.zfunc, &d.cw, &d.sb, &d.db, &d.bo, &d.sep, &d.sba, &d.dba, &d.boa,
                   &d.sfunc, &d.sfail, &d.szfail, &d.spass, &d.two, &d.csfunc, &d.csfail, &d.cszfail, &d.cspass, &d.na, &used) != 37)
            return false;
        if (d.na > 16 || d.ncolor > 4) return false;
        const char* p = line.c_str() + used;
        for (uint32_t i = 0; i < d.na; ++i)
        {
            unsigned a, b_, c, e; int k = 0;
            if (sscanf(p, "%u %u %u %u%n", &a, &b_, &c, &e, &k) != 4) return false;
            d.va[i] = {a, b_, (VkFormat)c, e}; p += k;
        }
        int k = 0;
        if (sscanf(p, "%u%n", &d.nb, &k) != 1 || d.nb > 16) return false;
        p += k;
        for (uint32_t i = 0; i < d.nb; ++i)
        {
            unsigned a, b_, c; k = 0;
            if (sscanf(p, "%u %u %u%n", &a, &b_, &c, &k) != 3) return false;
            d.vb[i] = {a, c, (VkVertexInputRate)b_}; p += k;
        }
        w.vs = vs; w.ps = ps; w.line = line;
        return true;
    }
    void load_pipe_lists()
    {
        auto read = [&](const std::string& path, bool local) {
            FILE* f = fopen(path.c_str(), "r");
            if (!f) return 0;
            int n = 0;
            char buf[2048];
            while (fgets(buf, sizeof buf, f))
            {
                std::string line(buf);
                while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
                if (line.compare(0, 3, "P1 ")) continue;
                bool fresh = rec_seen.insert(line).second;
                if (!fresh && !local) continue;            // a shipped record the local list already has
                if (prewarm)
                {
                    WarmRec w;
                    if (parse_record(line, w)) { warm.push_back(std::move(w)); ++n; }
                }
            }
            fclose(f);
            return n;
        };
        int local = read(cache_dir + "/pipelines.txt", true), extra = 0;
        size_t derived = 0;
        // a list shipped next to the game (vkpipelines.txt), unless FNV_VK_PIPELIST names others
        const char* e = getenv("FNV_VK_PIPELIST");
        if (!e) { struct stat st; if (stat("vkpipelines.txt", &st) == 0) e = "vkpipelines.txt"; }
        if (e)
        {
            std::string all = e;
            for (size_t a = 0; a <= all.size();)
            {
                size_t b = all.find(',', a);
                if (b == std::string::npos) b = all.size();
                if (b > a) extra += read(all.substr(a, b - a), false);
                a = b + 1;
            }
        }
        // Skyrim's lighting shaders (pal_ps_variants): every record again with each shader the current settings draw in
        // place of its pixel shader (Interior Lighting Fast's twin, Specular Off's no-specular one, or the game's own for
        // a variant recorded under other settings), unless a list has it; then the records of shaders never drawn go
        size_t unused = 0;
        if (prewarm)
        {
            for (size_t i = 0, n0 = warm.size(); i < n0; ++i)
                for (const std::string& v : pal_ps_variants(warm[i].ps))
                    {
                        std::string line = warm[i].line;
                        const size_t at = line.find(" " + warm[i].ps + " ");
                        if (at == std::string::npos) continue;
                        line.replace(at + 1, warm[i].ps.size(), v);
                        if (!rec_seen.insert(line).second) continue;
                        WarmRec w = warm[i];
                        w.ps = v; w.line = std::move(line);
                        warm.push_back(std::move(w));
                        ++derived;
                    }
            const size_t n1 = warm.size();
            warm.erase(std::remove_if(warm.begin(), warm.end(), [](const WarmRec& w) { return pal_ps_variant_unused(w.ps); }), warm.end());
            unused = n1 - warm.size();
        }
        warm_total = warm.size();
        const bool glwarm = prewarm && (!getenv("FNV_VK_GLWARM") || atoi(getenv("FNV_VK_GLWARM")));
        if (glwarm)
        {
            const char* g = getenv("FNV_GL_PROGLIST");
            if (!g) { struct stat st; if (stat("glprograms.txt", &st) == 0) g = "glprograms.txt"; }
            std::unordered_set<std::string> pairs;
            for (const WarmRec& w : warm) pairs.insert(w.vs + " " + w.ps);   // their modules come with the pipelines
            std::string all = g ? g : "";
            for (size_t a = 0; a < all.size();)
            {
                size_t b = all.find(',', a);
                if (b == std::string::npos) b = all.size();
                if (FILE* f = b > a ? fopen(all.substr(a, b - a).c_str(), "r") : nullptr)
                {
                    char buf[256], vs[64], ps[64]; unsigned fl;
                    while (fgets(buf, sizeof buf, f))
                        if (sscanf(buf, "G1 %63s %63s %u", vs, ps, &fl) == 3 && pairs.insert(std::string(vs) + " " + ps).second)
                            pair_warm.push_back(PairRec{vs, ps});
                    fclose(f);
                }
                a = b + 1;
            }
            pair_total = pair_warm.size();
        }
        {   // the listed shaders not created yet: looked for in the game's shader files on a thread
            std::unordered_set<std::string> need;
            for (const WarmRec& w : warm)
                for (const std::string* k : {&w.vs, &w.ps})
                    if (!by_sha.count(*k)) need.insert(*k);
            for (const PairRec& w : pair_warm)
                for (const std::string* k : {&w.vs, &w.ps})
                    if (!by_sha.count(*k)) need.insert(*k);
            shsrc_start(need);
        }
        if (pair_total) vlog("[vk] GLES program list: %llu more shader pairs to compile\n", (unsigned long long)pair_total);
        vlog("[vk] pipeline list: %zu records (%d local, %d from FNV_VK_PIPELIST, %zu shader variants added, %zu never drawn left out) to warm, mode %d\n", warm.size(), local, extra, derived, unused, prewarm);
    }
    void record_pipeline(const Shader* vsh, const Shader* psh, const PipeDesc& d)
    {
        if (!pipe_record || vsh->sha.empty() || psh->sha.empty()) return;
        uint32_t fmt[5];
        for (int i = 0; i < 5; ++i) fmt[i] = patt[i] ? (uint32_t)patt[i]->format : 0;
        std::string line = pipe_record_line(vsh->sha, psh->sha, fmt, d);
        if (!rec_seen.insert(line).second) return;
        if (FILE* f = fopen((cache_dir + "/pipelines.txt").c_str(), "a")) { fputs(line.c_str(), f); fputc('\n', f); fclose(f); }
    }
    // renderer thread, each frame: queue a few listed pipelines whose shaders exist (the game creates its shaders at
    // start-up, so most records resolve during the main menu)
    // renderer thread, each frame after the pipeline records: a few GLES-list pairs' modules (program_sh compiles them,
    // asynchronously when sh_async; a pair whose modules are pending comes back later)
    void pair_step()
    {
        if (pair_warm.empty())
        {
            if (pair_total && !pair_logged)
            {
                pair_logged = true;
                vlog("[vk] GLES-list shader pairs done at %.1f s: %llu compiled or cached, %llu dropped (shaders not found)\n",
                     SDL_GetTicks() / 1000.0, (unsigned long long)pair_done, (unsigned long long)pair_dropped);
            }
            return;
        }
        int looked = 0, made = 0;
        while (!pair_warm.empty() && looked < 32 && made < 4)
        {
            if (pair_cur >= pair_warm.size()) pair_cur = 0;
            PairRec& w = pair_warm[pair_cur];
            ++looked;
            if (w.retry > serial) { ++pair_cur; continue; }
            auto v = by_sha.find(w.vs), p = by_sha.find(w.ps);
            Shader* vsh = v != by_sha.end() ? v->second.get() : src_shader(w.vs);
            Shader* psh = p != by_sha.end() ? p->second.get() : src_shader(w.ps);
            Program* pr = vsh && psh ? program_sh(vsh, psh) : nullptr;
            if (pr) { ++pair_done; ++made; w = std::move(pair_warm.back()); pair_warm.pop_back(); continue; }
            if (serial > 36000 || (vsh && psh && (!vsh->ok || !psh->ok)))
            { ++pair_dropped; w = std::move(pair_warm.back()); pair_warm.pop_back(); continue; }
            w.retry = serial + 30; ++pair_cur;
        }
    }
    void warm_step()
    {
        if (precompiling) return;
        if (warm.empty()) { pair_step(); return; }
        int looked = 0, queued = 0;
        std::vector<uint64_t> key;
        while (!warm.empty() && looked < 64 && queued < 8 && pj_flight.size() < 32)
        {
            if (warm_cur >= warm.size()) warm_cur = 0;
            WarmRec& w = warm[warm_cur];
            ++looked;
            if (w.retry > serial) { ++warm_cur; continue; }
            auto v = by_sha.find(w.vs), p = by_sha.find(w.ps);
            Shader* vsh = v != by_sha.end() ? v->second.get() : src_shader(w.vs);
            Shader* psh = p != by_sha.end() ? p->second.get() : src_shader(w.ps);
            Program* pr = nullptr;
            if (vsh && psh) pr = program_sh(vsh, psh);
            if (!pr)
            {
                // shaders not created yet, or modules still compiling: retry later; give up after ~10 minutes of frames
                if (serial > 36000) { ++warm_dropped; w = std::move(warm.back()); warm.pop_back(); continue; }
                w.retry = serial + 60; ++warm_cur; continue;
            }
            PipeDesc d = w.d;
            d.vs = pr->vs; d.fs = pr->fs;
            d.rp = render_pass_fmt(w.fmt, (int)d.ncolor, 0);
            pipe_key(key, pr, d);
            eds_norm(d);
            if (pipelines.count(key) || pj_flight.count(key)) ++warm_hit;
            else { if (!warm_t0) warm_t0 = SDL_GetTicks() / 1000.0; pj_submit(key, d, true, store_dir.empty() ? 0 : store_key(w.vs, w.ps)); ++queued; }
            w = std::move(warm.back()); warm.pop_back();
        }
    }
    void save_pipeline_cache()
    {
        if (new_pipelines == saved_pipelines || !pcache) return;
        size_t n = 0;
        if (vkGetPipelineCacheData(dev, pcache, &n, nullptr) != VK_SUCCESS || !n) return;
        std::vector<uint8_t> d(n);
        if (vkGetPipelineCacheData(dev, pcache, &n, d.data()) != VK_SUCCESS) return;
        std::string path = cache_dir + pcache_file(), tmp = path + ".tmp";
        if (FILE* f = fopen(tmp.c_str(), "wb"))
        {
            bool w = fwrite(d.data(), 1, n, f) == n;
            if (fclose(f) == 0 && w) rename(tmp.c_str(), path.c_str());
        }
        saved_pipelines = new_pipelines;
    }

    // ---- the "Compiling shaders" screen (FNV_PRECOMPILE, default 1; needs FNV_VK_PREWARM) -----------------------------
    // Before the game's first frame, the listed pipelines (vkpipelines.txt, the local pipelines.txt) and the GLES list's
    // shader pairs whose work is not done yet are compiled on every core but one, with a progress screen: SPIR-V into
    // vkshaders/*.spv, pipelines into the driver's cache (pipelines.bin; built and destroyed, as FNV_VK_PREWARM=2).
    // vkshaders/precompiled.txt holds the records done (a hash each) under a stamp of the driver's pipeline-cache UUID
    // and version: a later start with nothing new shows no screen, a driver update compiles again. The modules made
    // for it are destroyed afterwards (play makes them again from the .spv files). B (or Escape) skips: what is left
    // goes to the menu-time warm-up as before.
    bool precompiling = false;
    std::string pc_stamp() const
    {
        std::string st = "S1 ";
        char b[8];
        for (int i = 0; i < VK_UUID_SIZE; ++i) { snprintf(b, sizeof b, "%02x", props.pipelineCacheUUID[i]); st += b; }
        char t[64];
        snprintf(t, sizeof t, " %08x %08x %08x", props.driverVersion, props.vendorID, props.deviceID);
        return st + t;
    }
    // the time left from the current phase's own rate (shaders compile far faster than pipelines build: one rate for
    // both promised 3 minutes where 7 were left on the clone): phase work done / total since phase_t0
    double phase_t0 = 0; uint64_t phase_base = 0;
    bool pc_eta = false;   // only in the pipeline phase (the bulk; the shader phase's rate says nothing about it)
    void pc_screen(const char* title, uint64_t done, uint64_t total, double t0, bool skippable)
    {
        char txt[256];
        double now = SDL_GetTicks() / 1000.0, el = now - t0;
        if (el < 0.5) return;   // a little work (a few new records): no screen flash
        int pct = total ? (int)(100 * done / total) : 0;
        char eta[64] = "";
        const uint64_t pd = done > phase_base ? done - phase_base : 0;
        const double pel = now - (phase_t0 ? phase_t0 : t0);
        if (pc_eta && pd >= 8 && done < total && pel > 2)
        {
            double left = pel / pd * (total - done);
            if (left >= 90) snprintf(eta, sizeof eta, "\nABOUT %d MIN LEFT", (int)(left / 60 + 0.5));
            else snprintf(eta, sizeof eta, "\nABOUT %d SEC LEFT", (int)left + 1);
        }
        snprintf(txt, sizeof txt, "\x05%s\n\n%llu OF %llu  %d%%%s%s", title, (unsigned long long)done, (unsigned long long)total,
                 pct, eta, skippable ? "\n\nPRESS B TO SKIP" : "");
        ov_text = txt;
        present();
        begin_frame();
    }
    // renderer thread, after a Present: a shader-related setting changed (OP_SHADER_SETTINGS). The lists are read
    // again (their variants follow the new settings), and what is not compiled yet gets the screen as at start
    void settings_recompile(bool (*tick)())
    {
        warm.clear(); pair_warm.clear(); rec_seen.clear();
        warm_cur = pair_cur = 0; warm_t1 = 0;
        load_pipe_lists();
        precompile(tick);
    }
    // renderer thread, right after vk_create; tick() pumps events and says whether to skip
    void precompile(bool (*tick)())
    {
        if (!prewarm || (getenv("FNV_PRECOMPILE") && !atoi(getenv("FNV_PRECOMPILE")))) return;
        if (warm.empty() && pair_warm.empty()) return;
        const std::string list = cache_dir + "/precompiled.txt", stamp = pc_stamp();
        std::unordered_set<uint64_t> done;
        struct stat st;
        bool have_cache = !store_dir.empty() ? !store_index.empty()
                                             : stat((cache_dir + "/pipelines.bin").c_str(), &st) == 0 && st.st_size > 0;
        if (FILE* f = have_cache ? fopen(list.c_str(), "r") : nullptr)
        {
            char b[256];
            if (fgets(b, sizeof b, f) && std::string(b).find(stamp) == 0)
                while (fgets(b, sizeof b, f)) done.insert(strtoull(b, nullptr, 16));
            fclose(f);
        }
        auto rec_h = [](const std::string& line) { return hash64(line); };
        auto pair_h = [](const PairRec& p) { return hash64(p.vs + " " + p.ps, 0x7f4a7c159e3779b9ull); };
        // the done ones leave the warm-up lists (their pipelines are in the driver cache, their modules on disk)
        size_t before = warm.size() + pair_warm.size();
        warm.erase(std::remove_if(warm.begin(), warm.end(), [&](const WarmRec& w) { return done.count(rec_h(w.line)) > 0; }), warm.end());
        pair_warm.erase(std::remove_if(pair_warm.begin(), pair_warm.end(), [&](const PairRec& w) { return done.count(pair_h(w)) > 0; }),
                        pair_warm.end());
        warm_total = warm.size(); pair_total = pair_warm.size();
        vlog("[vk] precompile: %zu of %zu listed records done before (%s)\n", before - warm.size() - pair_warm.size(), before,
             done.empty() ? "none" : "stamp matches");
        if (warm.empty() && pair_warm.empty()) return;
        precompiling = true;
        const double t0 = SDL_GetTicks() / 1000.0;
        const std::string saved_ov = ov_text;
        bool skip = false;
        // 1. the shader bytecode scan of the game files (gfx_shsrc; ~0.1 s): no screen for the first second
        while (!shsrc_done() && !(skip = tick()))
        {
            pc_screen("READING SHADERS", 0, 1, t0, true);
            SDL_Delay(20);
        }
        auto shader_of = [&](const std::string& sha) -> Shader* {
            auto it = by_sha.find(sha);
            return it != by_sha.end() ? it->second.get() : src_shader(sha);
        };
        {   // nothing whose shaders the files hold: no screen (the rest waits for the game to create its shaders)
            size_t can = 0;
            for (const WarmRec& w : warm) can += shader_of(w.vs) && shader_of(w.ps);
            for (const PairRec& w : pair_warm) can += shader_of(w.vs) && shader_of(w.ps);
            if (!can && !skip)
            {
                vlog("[vk] precompile: nothing to do (%zu records, %zu pairs need shaders the game has not made yet)\n", warm.size(),
                     pair_warm.size());
                ov_text = saved_ov; precompiling = false;
                return;
            }
        }
        // 2. SPIR-V: queue every missing module (program_sh queues them, sh_async), compile on the spare cores
        std::unordered_set<uint64_t> mods_before;
        for (auto& kv : modules) mods_before.insert(kv.first);
        const bool was_async = sh_async;
        sh_async = true;
        size_t pend0 = 0;
        for (const WarmRec& w : warm) if (Shader *v = shader_of(w.vs), *p = shader_of(w.ps); v && p) program_sh(v, p);
        for (const PairRec& w : pair_warm) if (Shader *v = shader_of(w.vs), *p = shader_of(w.ps); v && p) program_sh(v, p);
        {
            std::lock_guard<std::mutex> lk(sh_mx);
            pend0 = sh_pending.size();
        }
        unsigned nthreads = std::max(1u, std::min(8u, std::thread::hardware_concurrency()) - 1);
        std::atomic<bool> stop{false};
        std::vector<std::thread> th;
#ifdef FNV_VK_GLSLANG
        for (unsigned i = 0; i < nthreads; ++i)
            th.emplace_back([this, &stop] {
                for (;;)
                {
                    ShJob j;
                    {
                        std::lock_guard<std::mutex> lk(sh_mx);
                        if (stop || sh_jobs.empty()) return;
                        j = std::move(sh_jobs.front()); sh_jobs.pop_front();
                    }
                    sh_do(j);
                }
            });
#endif
        phase_t0 = SDL_GetTicks() / 1000.0; phase_base = 0;
        while (!skip && !sh_pending.empty())
        {
            collect_shaders();
            pc_screen("COMPILING SHADERS", pend0 - sh_pending.size(), pend0 + warm.size(), t0, true);   // pipelines follow
            skip = tick();
            SDL_Delay(50);
        }
        stop = true;
        for (auto& t : th) t.join();
        th.clear();
        collect_shaders();
        sh_async = was_async;
        // 3. pipelines: descriptions on this thread (render passes), builds on the spare cores, destroyed when done
        std::vector<PipeDesc> descs;
        std::vector<uint64_t> dkeys;   // the store's pair key of each desc
        std::vector<size_t> owner;   // warm index of each desc
        std::vector<char> rec_ok(warm.size(), 0), pair_ok(pair_warm.size(), 0);
        std::vector<uint64_t> key;
        size_t miss_vs = 0, miss_ps = 0, bad_tr = 0, bad_prog = 0;
        for (size_t i = 0; i < pair_warm.size() && !skip; ++i)
        {
            Shader *v = shader_of(pair_warm[i].vs), *p = shader_of(pair_warm[i].ps);
            pair_ok[i] = v && p && program_sh(v, p) != nullptr;
        }
        for (size_t i = 0; i < warm.size() && !skip; ++i)
        {
            WarmRec& w = warm[i];
            Shader *v = shader_of(w.vs), *p = shader_of(w.ps);
            Program* pr = v && p ? program_sh(v, p) : nullptr;
            if (!pr)
            {
                ++(!v ? miss_vs : !p ? miss_ps : !v->ok || !p->ok ? bad_tr : bad_prog);
                // FNV_PRECOMPILE_MISSLOG=<file> (diagnostics): one line per record not built, "vs|ps <its vs> <its ps>"
                static FILE* ml = [] { const char* e = getenv("FNV_PRECOMPILE_MISSLOG"); return e ? fopen(e, "w") : nullptr; }();
                if (ml && (!v || !p)) { fprintf(ml, "%s %s %s\n", !v ? "vs" : "ps", w.vs.c_str(), w.ps.c_str()); fflush(ml); }
                continue;
            }
            PipeDesc d = w.d;
            d.vs = pr->vs; d.fs = pr->fs;
            d.rp = render_pass_fmt(w.fmt, (int)d.ncolor, 0);
            pipe_key(key, pr, d);
            eds_norm(d);
            if (pipelines.count(key)) { rec_ok[i] = 1; continue; }
            descs.push_back(d); dkeys.push_back(store_dir.empty() ? 0 : store_key(w.vs, w.ps)); owner.push_back(i);
        }
        // one job per shader pair: its pipelines in one temporary cache (compiled shaders reused), stored once
        std::vector<std::vector<size_t>> groups;
        {
            std::unordered_map<uint64_t, size_t> gi;
            for (size_t k = 0; k < descs.size(); ++k)
            {
                if (!dkeys[k]) { groups.push_back({k}); continue; }
                auto it = gi.emplace(dkeys[k], groups.size()).first;
                if (it->second == groups.size()) groups.emplace_back();
                groups[it->second].push_back(k);
            }
        }
        std::atomic<size_t> next{0}, built{0};
        std::vector<char> desc_ok(descs.size(), 0);
        for (unsigned i = 0; i < nthreads + 1 && !skip; ++i)
            th.emplace_back([&] {
                for (;;)
                {
                    if (skip_flag.load()) return;
                    size_t g = next++;
                    if (g >= groups.size()) return;
                    const uint64_t key = dkeys[groups[g][0]];
                    VkPipelineCache c = key ? store_cache(store_get(key)) : VK_NULL_HANDLE;
                    for (size_t k : groups[g])
                    {
                        double ms = 0;
                        VkPipeline pl = build_pipeline(descs[k], &ms, c);
                        if (pl) { vkDestroyPipeline(dev, pl, nullptr); desc_ok[k] = 1; }
                        ++built;
                    }
                    if (c) { store_put(key, c); vkDestroyPipelineCache(dev, c, nullptr); }
                }
            });
        phase_t0 = SDL_GetTicks() / 1000.0; phase_base = pend0; pc_eta = true;
        while (!skip && built.load() < descs.size())
        {
            pc_screen("COMPILING SHADERS", pend0 + built.load(), pend0 + descs.size(), t0, true);
            skip = tick();
            SDL_Delay(50);
        }
        skip_flag = true;
        for (auto& t : th) t.join();
        skip_flag = false;
        new_pipelines += built.load();
        for (size_t k = 0; k < descs.size(); ++k) if (desc_ok[k]) rec_ok[owner[k]] = 1;
        // 4. what is done: written down, out of the warm-up lists
        size_t nrec = 0, npair = 0;
        for (size_t i = 0; i < warm.size(); ++i) if (rec_ok[i]) { done.insert(rec_h(warm[i].line)); ++nrec; }
        for (size_t i = 0; i < pair_warm.size(); ++i) if (pair_ok[i]) { done.insert(pair_h(pair_warm[i])); ++npair; }
        {
            size_t k = 0;
            for (size_t i = 0; i < warm.size(); ++i) if (!rec_ok[i]) warm[k++] = std::move(warm[i]);
            warm.resize(k);
            k = 0;
            for (size_t i = 0; i < pair_warm.size(); ++i) if (!pair_ok[i]) pair_warm[k++] = std::move(pair_warm[i]);
            pair_warm.resize(k);
        }
        warm_total = warm.size(); pair_total = pair_warm.size();
        save_pipeline_cache();
        std::string tmp = list + ".tmp";
        if (FILE* f = fopen(tmp.c_str(), "w"))
        {
            fprintf(f, "%s\n", stamp.c_str());
            for (uint64_t h : done) fprintf(f, "%016llx\n", (unsigned long long)h);
            if (fclose(f) == 0) rename(tmp.c_str(), list.c_str());
        }
        // 5. the modules made here go (the game makes its own when it needs them, from the .spv files)
        std::unordered_set<VkShaderModule> gone;
        for (auto it = modules.begin(); it != modules.end();)
        {
            if (mods_before.count(it->first)) { ++it; continue; }
            if (it->second) { gone.insert(it->second); vkDestroyShaderModule(dev, it->second, nullptr); }
            it = modules.erase(it);
        }
        for (auto& kv : by_sha) if (gone.count(kv.second->fs)) kv.second->fs = VK_NULL_HANDLE;
        for (auto it = programs.begin(); it != programs.end();)
            if (gone.count(it->second.vs) || gone.count(it->second.fs)) it = programs.erase(it); else ++it;
        vlog("[vk] precompile %s at %.1f s (%.1f s): %llu shaders compiled, %zu pipelines built, %zu records and %zu shader pairs "
             "done, %zu records and %zu pairs left to the warm-up; %zu modules released\n", skip ? "skipped" : "finished",
             SDL_GetTicks() / 1000.0, SDL_GetTicks() / 1000.0 - t0, (unsigned long long)pend0, built.load(), nrec, npair,
             warm.size(), pair_warm.size(), gone.size());
        vlog("[vk] precompile: records not built: %zu without the vertex shader, %zu without the pixel shader (not in the game's "
             "shader files), %zu not translated, %zu without modules\n", miss_vs, miss_ps, bad_tr, bad_prog);
        ov_text = saved_ov;
        precompiling = false;
    }
    std::atomic<bool> skip_flag{false};

    void stretch(const uint32_t* w)
    {
        Tex* st = find_tex(map_id(w[0]));
        Tex* dt = find_tex(map_id(w[7]));
        if (!st || !dt || st->f.depth != dt->f.depth) return;
        if (st->f.depth && st->format != dt->format) return;
        if (st == dt) { warn("stretch within one texture skipped"); return; }
        uint32_t sl = w[2], dl = w[9];
        int32_t sw = (int32_t)std::max(st->gw >> sl, 1u), sh = (int32_t)std::max(st->gh >> sl, 1u);
        int32_t dw = (int32_t)std::max(dt->gw >> dl, 1u), dh = (int32_t)std::max(dt->gh >> dl, 1u);
        int32_t sr[4] = {0, 0, sw, sh}, dr[4] = {0, 0, dw, dh};
        if ((int32_t)w[5] != -1 && w[5]) { sr[0] = w[3]; sr[1] = w[4]; sr[2] = w[5]; sr[3] = w[6]; scale_tex_rect(st, sr); }
        if ((int32_t)w[12] != -1 && w[12]) { dr[0] = w[10]; dr[1] = w[11]; dr[2] = w[12]; dr[3] = w[13]; scale_tex_rect(dt, dr); }
        VkCommandBuffer cb = touch(st);
        touch(dt);
        barrier(cb, st, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        barrier(cb, dt, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkImageBlit b{};
        b.srcSubresource = {st->aspect(), sl, st->kind == 1 ? w[1] : 0, 1};
        b.dstSubresource = {dt->aspect(), dl, dt->kind == 1 ? w[8] : 0, 1};
        b.srcOffsets[0] = {sr[0], sr[1], 0}; b.srcOffsets[1] = {sr[2], sr[3], 1};
        b.dstOffsets[0] = {dr[0], dr[1], 0}; b.dstOffsets[1] = {dr[2], dr[3], 1};
        vkCmdBlitImage(cb, st->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dt->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b,
                       st->f.depth || w[14] == 1 ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
        if (vkt)
        {
            char lb[64];
            snprintf(lb, sizeof lb, "stretch blit %dx%d -> %dx%d%s", sr[2] - sr[0], sr[3] - sr[1], dr[2] - dr[0], dr[3] - dr[1],
                     st->f.depth ? " (depth)" : "");
            tstamp(cb, lb);
        }
    }
    void resize(uint32_t w, uint32_t h, uint32_t ww = 0, uint32_t wh = 0)
    {
        if (const char* e = getenv("FNV_WORLD_RES")) { ww = (uint32_t)atoi(e); const char* x = strchr(e, 'x'); wh = x ? (uint32_t)atoi(x + 1) : 0; }
        if (!ww || !wh || ww >= w || wh >= h) ww = wh = 0;
        // native-resolution AA: with no world downscale the FXAA pass would have nowhere to run, so route the world draws
        // through the stand-in at back-buffer size and let the upscale pass's FXAA copy do the smoothing (applies at start-up)
        if (!ww && fnv_fxaa()) { ww = w; wh = h; }
        auto it = tex.find(1);
        if (it != tex.end() && it->second->w == w && it->second->h == h && ww == world_w && wh == world_h) return;
        close_pass();
        world_w = 0; world_h = 0;               // the back buffer unscaled, its stand-in at the world size
        bb_dw = w; bb_dh = h;
        uint32_t c[8] = {1, 3, 22, w, h, 1, 1, 1};
        create_texture(c);
        world_w = ww; world_h = wh;
        if (world_w)
        {
            uint32_t cw[8] = {kWorldBB, 3, 22, w, h, 1, 1, 1};
            create_texture(cw);
            vlog("[vk] world %ux%u under a native %ux%u interface\n", world_w, world_h, w, h);
        }
        ui_phase = false;
        viewport[0] = 0; viewport[1] = 0; viewport[2] = (int32_t)w; viewport[3] = (int32_t)h;
        vlog("[vk] back buffer %ux%u\n", w, h);
    }
    // OP_UI_BEGIN: the world is done; blit it into the native back buffer, the interface draws there
    void ui_begin()
    {
        if (!world_w || ui_phase) return;
        upscale_world();
        ui_phase = true;
        ui_depth_clear = true;
    }
    // Settings > Display "Anti-aliasing" (fnv_fxaa(), default FXAA): the world -> native upscale as one full-screen
    // pass with FXAA (the GLES renderer's shader: 9 taps, edge-contrast early-out), instead of the linear blit.
    int fx_state = 0;                                   // 0 not tried, 1 ready, -1 unavailable (blit)
    VkDescriptorSetLayout fx_layout = VK_NULL_HANDLE;
    VkPipelineLayout fx_playout = VK_NULL_HANDLE;
    VkPipeline fx_pipe = VK_NULL_HANDLE;
    VkRenderPass fx_rp = VK_NULL_HANDLE;
    VkFormat fx_fmt = VK_FORMAT_UNDEFINED;
    VkSampler fx_smp = VK_NULL_HANDLE;
    VkDescriptorSet fx_set[kFrames] = {};
    bool fx_init(Tex* d)
    {
        static const char* vsrc = "#version 450\nvoid main() { gl_Position = vec4(float(gl_VertexIndex == 1) * 4.0 - 1.0, "
                                  "float(gl_VertexIndex == 2) * 4.0 - 1.0, 0.0, 1.0); }\n";
        static const char* fsrc =
            "#version 450\nprecision mediump float;\nlayout(set = 0, binding = 0) uniform mediump sampler2D t;\n"
            "layout(push_constant) uniform P { highp vec4 r; } pc; // xy 1/src size, zw 1/dst size\n"
            "layout(location = 0) out vec4 o;\n"
            "void main() {\n"
            "  highp vec2 uv = gl_FragCoord.xy * pc.r.zw; highp vec2 p = pc.r.xy;\n"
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
            "  highp vec2 dd = clamp(dir * rcpmin, vec2(-8.0), vec2(8.0)) * p;\n"
            "  vec3 a = 0.5 * (texture(t, uv + dd * (1.0 / 3.0 - 0.5)).rgb + texture(t, uv + dd * (2.0 / 3.0 - 0.5)).rgb);\n"
            "  vec3 b = a * 0.5 + 0.25 * (texture(t, uv - dd * 0.5).rgb + texture(t, uv + dd * 0.5).rgb);\n"
            "  float lb = dot(b, L);\n"
            "  o = vec4((lb < lo || lb > hi) ? a : b, 1.0);\n}\n";
        VkShaderModule vm = module(0, vsrc), fm = module(1, fsrc);
        if (!vm || !fm) return false;
        VkDescriptorSetLayoutBinding bd{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 1, &bd};
        if (!ok(vkCreateDescriptorSetLayout(dev, &li, nullptr, &fx_layout), "FXAA set layout")) return false;
        VkPushConstantRange pr{VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
        VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &fx_layout, 1, &pr};
        if (!ok(vkCreatePipelineLayout(dev, &pl, nullptr, &fx_playout), "FXAA pipeline layout")) return false;
        Tex* att[5] = {d, nullptr, nullptr, nullptr, nullptr};
        fx_rp = render_pass(att, 1, 0);
        fx_fmt = d->format;
        VkPipelineShaderStageCreateInfo st[2] = {
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vm, "main", nullptr},
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fm, "main", nullptr}};
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr, 0,
                                                  VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE};
        VkPipelineViewportStateCreateInfo vps{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0, 1, nullptr, 1, nullptr};
        VkPipelineRasterizationStateCreateInfo rz{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rz.polygonMode = VK_POLYGON_MODE_FILL; rz.cullMode = VK_CULL_MODE_NONE; rz.lineWidth = 1;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineDepthStencilStateCreateInfo dss{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        VkPipelineColorBlendAttachmentState ba{};
        ba.colorWriteMask = 15;
        VkPipelineColorBlendStateCreateInfo cbs{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cbs.attachmentCount = 1; cbs.pAttachments = &ba;
        VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo ds_{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, nullptr, 0, 2, dyn};
        VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        ci.stageCount = 2; ci.pStages = st; ci.pVertexInputState = &vi; ci.pInputAssemblyState = &ia;
        ci.pViewportState = &vps; ci.pRasterizationState = &rz; ci.pMultisampleState = &ms; ci.pDepthStencilState = &dss;
        ci.pColorBlendState = &cbs; ci.pDynamicState = &ds_; ci.layout = fx_playout; ci.renderPass = fx_rp;
        if (!ok(vkCreateGraphicsPipelines(dev, pcache, 1, &ci, nullptr, &fx_pipe), "FXAA pipeline")) return false;
        VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, (uint32_t)kFrames};
        VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, (uint32_t)kFrames, 1, &ps};
        VkDescriptorPool pool;
        if (!ok(vkCreateDescriptorPool(dev, &pci, nullptr, &pool), "FXAA pool")) return false;
        for (int i = 0; i < kFrames; ++i)
        {
            VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, pool, 1, &fx_layout};
            if (vkAllocateDescriptorSets(dev, &ai, &fx_set[i]) != VK_SUCCESS) return false;
        }
        VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        si.magFilter = si.minFilter = VK_FILTER_LINEAR;
        si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        if (!ok(vkCreateSampler(dev, &si, nullptr, &fx_smp), "FXAA sampler")) return false;
        vlog("[vk] FXAA on the world upscale\n");
        return true;
    }
    bool fx_upscale(Tex* s, Tex* d)
    {
        if (!fx_state) fx_state = fx_init(d) ? 1 : -1;
        if (fx_state < 0 || d->format != fx_fmt) return false;
        VkCommandBuffer cb = touch(s);
        touch(d);
        barrier(cb, s, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
        barrier(cb, d, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
        VkDescriptorSet set = fx_set[serial % kFrames];
        VkDescriptorImageInfo ii{fx_smp, s->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkWriteDescriptorSet wr{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii, nullptr, nullptr};
        vkUpdateDescriptorSets(dev, 1, &wr, 0, nullptr);
        VkImageView view = att_view(d, 0, 0);
        std::vector<uint64_t> fk = {(uint64_t)fx_rp, (uint64_t)view, d->gw, d->gh};
        VkFramebuffer& fb = framebuffers[fk];
        if (!fb)
        {
            VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, nullptr, 0, fx_rp, 1, &view, d->gw, d->gh, 1};
            if (!ok(vkCreateFramebuffer(dev, &fi, nullptr, &fb), "vkCreateFramebuffer(FXAA)")) return false;
        }
        VkRenderPassBeginInfo bi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, nullptr, fx_rp, fb, {{0, 0}, {d->gw, d->gh}}, 0, nullptr};
        vkCmdBeginRenderPass(cb, &bi, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, fx_pipe);
        VkViewport vp{0, 0, (float)d->gw, (float)d->gh, 0, 1};
        VkRect2D sc{{0, 0}, {d->gw, d->gh}};
        vkCmdSetViewport(cb, 0, 1, &vp);
        vkCmdSetScissor(cb, 0, 1, &sc);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, fx_playout, 0, 1, &set, 0, nullptr);
        float r[4] = {1.0f / s->gw, 1.0f / s->gh, 1.0f / d->gw, 1.0f / d->gh};
        vkCmdPushConstants(cb, fx_playout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, r);
        vkCmdDraw(cb, 3, 1, 0, 0);
        vkCmdEndRenderPass(cb);
        tstamp(cb, "FXAA upscale");
        // the game's draws rebind everything after this (as at the start of a frame)
        cur_pipe = VK_NULL_HANDLE; cur_set0 = cur_set1 = VK_NULL_HANDLE; dyn_reset();
        for (auto& o : cur_offs) o = ~0u;
        cur_vp[0] = -1; cur_sc[0] = -1; cur_aref = -1; cur_bias[0] = ~0u; cur_bf = ~0u; cur_fcs[0] = -1;
        for (auto& x : cur_st) x = ~0u;
        return true;
    }
    // OP_DEPTH_COPY (pal_d3d9.h): dst.r = src depth (Skyrim's R32F depth pass, replaced by this copy)
    int dc_state = 0;                                   // 0 not tried, 1 ready, -1 unavailable
    VkDescriptorSetLayout dc_layout = VK_NULL_HANDLE;
    VkPipelineLayout dc_playout = VK_NULL_HANDLE;
    VkPipeline dc_pipe = VK_NULL_HANDLE;
    VkRenderPass dc_rp = VK_NULL_HANDLE;
    VkFormat dc_fmt = VK_FORMAT_UNDEFINED;
    VkSampler dc_smp = VK_NULL_HANDLE;
    static const int kDcSets = 4 * kFrames;             // a few copies a frame
    VkDescriptorSet dc_set[kDcSets] = {};
    uint32_t dc_next = 0;
    bool dc_init(Tex* d)
    {
        static const char* vsrc = "#version 450\nvoid main() { gl_Position = vec4(float(gl_VertexIndex == 1) * 4.0 - 1.0, "
                                  "float(gl_VertexIndex == 2) * 4.0 - 1.0, 0.0, 1.0); }\n";
        static const char* fsrc =
            "#version 450\nlayout(set = 0, binding = 0) uniform highp sampler2D t;\n"
            "layout(push_constant) uniform P { highp vec2 sc; } pc;\n"
            "layout(location = 0) out highp vec4 o;\n"
            "void main() { o = vec4(texelFetch(t, ivec2(gl_FragCoord.xy * pc.sc), 0).r, 0.0, 0.0, 1.0); }\n";
        VkShaderModule vm = module(0, vsrc), fm = module(1, fsrc);
        if (!vm || !fm) return false;
        VkDescriptorSetLayoutBinding bd{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 1, &bd};
        if (!ok(vkCreateDescriptorSetLayout(dev, &li, nullptr, &dc_layout), "depth copy set layout")) return false;
        VkPushConstantRange pr{VK_SHADER_STAGE_FRAGMENT_BIT, 0, 8};
        VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &dc_layout, 1, &pr};
        if (!ok(vkCreatePipelineLayout(dev, &pl, nullptr, &dc_playout), "depth copy pipeline layout")) return false;
        Tex* att[5] = {d, nullptr, nullptr, nullptr, nullptr};
        dc_rp = render_pass(att, 1, 0);
        dc_fmt = d->format;
        VkPipelineShaderStageCreateInfo st[2] = {
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vm, "main", nullptr},
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fm, "main", nullptr}};
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr, 0,
                                                  VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE};
        VkPipelineViewportStateCreateInfo vps{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0, 1, nullptr, 1, nullptr};
        VkPipelineRasterizationStateCreateInfo rz{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rz.polygonMode = VK_POLYGON_MODE_FILL; rz.cullMode = VK_CULL_MODE_NONE; rz.lineWidth = 1;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineDepthStencilStateCreateInfo dss{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        VkPipelineColorBlendAttachmentState ba{};
        ba.colorWriteMask = 15;
        VkPipelineColorBlendStateCreateInfo cbs{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cbs.attachmentCount = 1; cbs.pAttachments = &ba;
        VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo ds_{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, nullptr, 0, 2, dyn};
        VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        ci.stageCount = 2; ci.pStages = st; ci.pVertexInputState = &vi; ci.pInputAssemblyState = &ia;
        ci.pViewportState = &vps; ci.pRasterizationState = &rz; ci.pMultisampleState = &ms; ci.pDepthStencilState = &dss;
        ci.pColorBlendState = &cbs; ci.pDynamicState = &ds_; ci.layout = dc_playout; ci.renderPass = dc_rp;
        if (!ok(vkCreateGraphicsPipelines(dev, pcache, 1, &ci, nullptr, &dc_pipe), "depth copy pipeline")) return false;
        VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, (uint32_t)kDcSets};
        VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, (uint32_t)kDcSets, 1, &ps};
        VkDescriptorPool pool;
        if (!ok(vkCreateDescriptorPool(dev, &pci, nullptr, &pool), "depth copy pool")) return false;
        for (int i = 0; i < kDcSets; ++i)
        {
            VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, pool, 1, &dc_layout};
            if (vkAllocateDescriptorSets(dev, &ai, &dc_set[i]) != VK_SUCCESS) return false;
        }
        VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        si.magFilter = si.minFilter = VK_FILTER_NEAREST;
        si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        if (!ok(vkCreateSampler(dev, &si, nullptr, &dc_smp), "depth copy sampler")) return false;
        vlog("[vk] depth copy: Skyrim's R32F depth pass replaced by a copy of the main depth\n");
        return true;
    }
    void depth_copy(const uint32_t* w)
    {
        Tex* d = find_tex(w[0]);
        Tex* s = find_tex(w[1]);
        static int why = 0;
        if (!d || !s || !s->f.depth || d->f.depth)
        {
            if (why++ < 3) vlog("[vk] depth copy %u -> %u skipped: dst %p src %p (src depth %d, dst depth %d)\n", w[1], w[0], (void*)d, (void*)s,
                                s ? (int)s->f.depth : -1, d ? (int)d->f.depth : -1);
            return;
        }
        close_pass();
        {   // Skyrim: the main view's depth before the transparent effects: the occlusion map is taken here (see gfx_gles.cpp)
            static const bool mark = !getenv("FNV_OCC_MARK") || atoi(getenv("FNV_OCC_MARK"));
            if (mark && g_pal_occlusion && occ_done != serial)
            {
                const uint32_t ds0 = ds;
                ds = w[1];
                occ_capture(true);
                ds = ds0;
            }
        }
        if (!dc_state) dc_state = dc_init(d) ? 1 : -1;
        if (dc_state < 0 || d->format != dc_fmt) { if (why++ < 3) vlog("[vk] depth copy unavailable (state %d)\n", dc_state); return; }
        VkCommandBuffer cb = touch(s);
        touch(d);
        barrier(cb, s, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
        barrier(cb, d, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
        VkDescriptorSet set = dc_set[dc_next++ % kDcSets];
        VkDescriptorImageInfo ii{dc_smp, s->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkWriteDescriptorSet wr{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii, nullptr, nullptr};
        vkUpdateDescriptorSets(dev, 1, &wr, 0, nullptr);
        VkImageView view = att_view(d, 0, 0);
        std::vector<uint64_t> fk = {(uint64_t)dc_rp, (uint64_t)view, d->gw, d->gh};
        VkFramebuffer& fb = framebuffers[fk];
        if (!fb)
        {
            VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, nullptr, 0, dc_rp, 1, &view, d->gw, d->gh, 1};
            if (!ok(vkCreateFramebuffer(dev, &fi, nullptr, &fb), "vkCreateFramebuffer(depth copy)")) return;
        }
        // the target's clear (a pass just closed) must land before this pass writes it: same layout, so barrier() above
        // adds nothing (as begin_pass's barrier for attachments written by an earlier pass)
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr,
                           VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                           VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
        VkRenderPassBeginInfo bi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, nullptr, dc_rp, fb, {{0, 0}, {d->gw, d->gh}}, 0, nullptr};
        vkCmdBeginRenderPass(cb, &bi, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, dc_pipe);
        VkViewport vp{0, 0, (float)d->gw, (float)d->gh, 0, 1};
        VkRect2D sc{{0, 0}, {d->gw, d->gh}};
        vkCmdSetViewport(cb, 0, 1, &vp);
        vkCmdSetScissor(cb, 0, 1, &sc);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, dc_playout, 0, 1, &set, 0, nullptr);
        float r[2] = {(float)s->gw / d->gw, (float)s->gh / d->gh};
        vkCmdPushConstants(cb, dc_playout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 8, r);
        vkCmdDraw(cb, 3, 1, 0, 0);
        vkCmdEndRenderPass(cb);
        tstamp(cb, "depth copy");
        static const bool dclog = getenv("FNV_DC_LOG") != nullptr;   // a row of the copy and of the depth, read back frames later
        if (dclog)
        {
            static Range rb;
            static uint64_t rb_serial = 0;
            static uint32_t rb_w = 0, n = 0;
            static VkFormat rb_dfmt = VK_FORMAT_UNDEFINED;
            if (rb.block < 0 || !rb_w) { rb = alloc(1, 2 * 4096 * 4, 256, 0); }
            if (rb_serial && serial >= rb_serial + 4)
            {
                const float* c = (const float*)ptr(rb);
                const uint32_t* z = (const uint32_t*)(ptr(rb) + 4096 * 4);
                char b[400]; int k = snprintf(b, sizeof b, "[vk] depth copy row (dfmt %d):", (int)rb_dfmt);
                for (uint32_t x = 0; x < rb_w; x += rb_w / 6)
                {
                    float zf; memcpy(&zf, &z[x], 4);
                    float zd = rb_dfmt == VK_FORMAT_D32_SFLOAT || rb_dfmt == VK_FORMAT_D32_SFLOAT_S8_UINT ? zf : (z[x] & 0xffffff) / 16777215.f;
                    k += snprintf(b + k, sizeof b - k, " %.5f/%.5f", c[x], zd);
                }
                snprintf(b + k, sizeof b - k, "\n");
                vlog("%s", b);
                rb_serial = 0;
            }
            if (!rb_serial && n++ % 300 == 0 && d->gw <= 4096 && s->gw <= 4096)
            {
                rb_w = d->gw; rb_dfmt = s->format; rb_serial = serial;
                barrier(cb, d, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
                VkBufferImageCopy r{};
                r.bufferOffset = rb.off;
                r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                r.imageOffset = {0, (int32_t)(d->gh / 2), 0};
                r.imageExtent = {d->gw, 1, 1};
                vkCmdCopyImageToBuffer(cb, d->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, vkbuf(rb), 1, &r);
                barrier(cb, s, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
                r.bufferOffset = rb.off + 4096 * 4;
                r.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
                r.imageOffset = {0, (int32_t)(s->gh / 2), 0};
                r.imageExtent = {s->gw, 1, 1};
                vkCmdCopyImageToBuffer(cb, s->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, vkbuf(rb), 1, &r);
            }
        }
        cur_pipe = VK_NULL_HANDLE; cur_set0 = cur_set1 = VK_NULL_HANDLE; dyn_reset();
        for (auto& o : cur_offs) o = ~0u;
        cur_vp[0] = -1; cur_sc[0] = -1; cur_aref = -1; cur_bias[0] = ~0u; cur_bf = ~0u; cur_fcs[0] = -1;
        for (auto& x : cur_st) x = ~0u;
    }
    void upscale_world()
    {
        Tex* s = find_tex(kWorldBB);
        Tex* d = find_tex(1);
        if (!s || !d) return;
        close_pass();
        if (fnv_fxaa() && fx_upscale(s, d)) return;
        VkCommandBuffer cb = touch(s);
        touch(d);
        barrier(cb, s, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        barrier(cb, d, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkImageBlit b{};
        b.srcSubresource = b.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        b.srcOffsets[1] = {(int32_t)s->gw, (int32_t)s->gh, 1};
        b.dstOffsets[1] = {(int32_t)d->gw, (int32_t)d->gh, 1};
        vkCmdBlitImage(cb, s->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, VK_FILTER_LINEAR);
    }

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
    // on-screen keyboard panel (Select + Right Stick Click): bottom 30% of the swapchain, key cells with glyphs
    Tex* keyboard_image()
    {
        if (!g_kb_active) return nullptr;
        int ph = (int)swap_ext.height * 3 / 10, pw = (int)swap_ext.width;
        std::vector<uint32_t> px((size_t)pw * ph);
        pal_kb_render(px.data(), pw, ph, glyph);
        if (!ov || ov->gw != pw || ov->gh != ph)
        {
            if (ov) retire(ov.get());
            ov = std::make_unique<Tex>();
            ov->fmt = 21; ov->f = format_of(21, false);
            ov->w = ov->gw = pw; ov->h = ov->gh = ph;
            if (!make_image(ov.get(), ov->f.vk)) { ov.reset(); return nullptr; }
        }
        copy_to_image(ov.get(), 0, 0, 0, 0, pw, ph, 1, pw, ph, px.data(), (uint32_t)(px.size() * 4));
        return ov.get();
    }

    // the overlay image for ov_text (null when there is no text)
    Tex* overlay_image()
    {
        if (ov_text.empty()) return nullptr;
        if (ov_text == ov_drawn && ov && ov->img) return ov.get();
        ov_drawn = ov_text;
        // leading flags: \x01 thermal throttling (red text), \x03 a lowered clock ceiling (amber), \x02 top-left corner (else top centre); '\n' lines
        size_t k = 0;
        bool hot = false, capped = false;
        ov_left = false; ov_bottom = false; ov_mid = false;   // \x05: the middle of the screen, larger (the precompile screen)
        for (; k < ov_text.size() && (ov_text[k] >= '\x01' && ov_text[k] <= '\x05'); ++k)
            (ov_text[k] == '\x01' ? hot : ov_text[k] == '\x03' ? capped : ov_text[k] == '\x04' ? ov_bottom : ov_text[k] == '\x05' ? ov_mid : ov_left) = true;
        std::vector<std::string> lines(1);
        for (; k < ov_text.size(); ++k) if (ov_text[k] == '\n') lines.emplace_back(); else lines.back() += ov_text[k];
        size_t n = 0;
        for (auto& l : lines) n = std::max(n, l.size());
        int scale = (swap_ext.height >= 400 ? 2 : 1) + (ov_mid ? 1 : 0);
        uint32_t ink = hot ? 0xffff3030u : capped ? 0xffffb000u : 0xffffffffu;                           // BGRA bytes (A8R8G8B8)
        uint32_t w = (uint32_t)(((int)n * 6 + 3) * scale), h = (uint32_t)(((int)lines.size() * 9 + 2) * scale);
        std::vector<uint32_t> px((size_t)w * h, 0xff000000u);              // opaque black box, white (or red) text
        for (size_t ln = 0; ln < lines.size(); ++ln)
            for (size_t i = 0; i < lines[ln].size(); ++i)
            {
                const uint8_t* g = glyph(lines[ln][i]);
                for (int y = 0; y < 7; ++y)
                    for (int x = 0; x < 5; ++x)
                        if (g[y] >> (4 - x) & 1)
                            for (int sy = 0; sy < scale; ++sy)
                                for (int sx = 0; sx < scale; ++sx)
                                    px[(size_t)((2 + (int)ln * 9 + y) * scale + sy) * w + (2 + (int)i * 6 + x) * scale + sx] = ink;
            }
        if (!ov || ov->gw != w || ov->gh != h)
        {
            if (ov) retire(ov.get());
            ov = std::make_unique<Tex>();
            ov->fmt = 21; ov->f = format_of(21, false);
            ov->w = ov->gw = w; ov->h = ov->gh = h;
            if (!make_image(ov.get(), ov->f.vk)) { ov.reset(); return nullptr; }
        }
        copy_to_image(ov.get(), 0, 0, 0, 0, w, h, 1, w, h, px.data(), (uint32_t)(px.size() * 4));
        return ov.get();
    }

    bool make_swapchain();
    void present();
};

#ifdef FNV_ANDROID
bool Vk::make_swapchain()
{
    if (!swap_images.empty()) return true;
    int w = 0, h = 0;
    drawable_size(win, &w, &h);
    an_link = an_ahb_props && android_sdl::link_connect(w, h);
    swap_fmt = VK_FORMAT_R8G8B8A8_UNORM;
    swap_ext = {(uint32_t)w, (uint32_t)h};
    for (int i = 0; i < android_sdl::kRing; ++i)
    {
        VkAndroidHardwareBufferFormatPropertiesANDROID fp{VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID};
        VkAndroidHardwareBufferPropertiesANDROID pp{VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID, &fp};
        if (an_link && !ok(an_ahb_props(dev, android_sdl::link.ahb[i], &pp), "vkGetAndroidHardwareBufferPropertiesANDROID")) return false;
        VkExternalMemoryImageCreateInfo ei{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, nullptr,
                                           VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID};
        VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, an_link ? &ei : nullptr};
        ci.imageType = VK_IMAGE_TYPE_2D;
        ci.format = swap_fmt;
        ci.extent = {(uint32_t)w, (uint32_t)h, 1};
        ci.mipLevels = ci.arrayLayers = 1;
        ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        ci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImage img;
        if (!ok(vkCreateImage(dev, &ci, nullptr, &img), "vkCreateImage (frame)")) return false;
        VkMemoryRequirements mr;
        vkGetImageMemoryRequirements(dev, img, &mr);
        VkImportAndroidHardwareBufferInfoANDROID imp{VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID, nullptr,
                                                     an_link ? android_sdl::link.ahb[i] : nullptr};
        VkMemoryDedicatedAllocateInfo ded{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, &imp, img, VK_NULL_HANDLE};
        const uint32_t bits = an_link ? pp.memoryTypeBits : mr.memoryTypeBits;
        uint32_t type = 0;
        while (type < 32 && !(bits & (1u << type))) ++type;
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, an_link ? &ded : nullptr,
                                an_link ? pp.allocationSize : mr.size, type};
        VkDeviceMemory mem;
        if (!ok(vkAllocateMemory(dev, &ai, nullptr, &mem), "vkAllocateMemory (frame)")) return false;
        if (!ok(vkBindImageMemory(dev, img, mem, 0), "vkBindImageMemory (frame)")) return false;
        swap_images.push_back(img);
        an_mem.push_back(mem);
    }
    vlog("[vk] frames: %dx%d, %d images %s\n", w, h, android_sdl::kRing,
         an_link ? "imported from the app link's AHardwareBuffers" : "offscreen (no app link)");
    return true;
}
#else
bool Vk::make_swapchain()
{
    if (nopresent)
    {
        if (!swap_images.empty()) return true;
        int w = 0, h = 0;
        drawable_size(win, &w, &h);
        swap_fmt = VK_FORMAT_B8G8R8A8_UNORM;
        swap_ext = {(uint32_t)w, (uint32_t)h};
        for (int i = 0; i < 2; ++i)
        {
            VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
            ci.imageType = VK_IMAGE_TYPE_2D;
            ci.format = swap_fmt;
            ci.extent = {(uint32_t)w, (uint32_t)h, 1};
            ci.mipLevels = ci.arrayLayers = 1;
            ci.samples = VK_SAMPLE_COUNT_1_BIT;
            ci.tiling = VK_IMAGE_TILING_OPTIMAL;
            ci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
            ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            VkImage img;
            if (!ok(vkCreateImage(dev, &ci, nullptr, &img), "vkCreateImage (offscreen frame)")) return false;
            VkMemoryRequirements mr;
            vkGetImageMemoryRequirements(dev, img, &mr);
            uint32_t type = 0;
            while (type < memprops.memoryTypeCount && !((mr.memoryTypeBits >> type) & 1
                   && (memprops.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))) ++type;
            if (type == memprops.memoryTypeCount) { type = 0; while (!((mr.memoryTypeBits >> type) & 1)) ++type; }
            VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, type};
            VkDeviceMemory mem;
            if (!ok(vkAllocateMemory(dev, &ai, nullptr, &mem), "vkAllocateMemory (offscreen frame)")) return false;
            if (!ok(vkBindImageMemory(dev, img, mem, 0), "vkBindImageMemory (offscreen frame)")) return false;
            swap_images.push_back(img);
        }
        vlog("[vk] no present: frames to 2 offscreen %dx%d images, format %d\n", w, h, (int)swap_fmt);
        return true;
    }
    VkSurfaceCapabilitiesKHR caps;
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pd, surface, &caps);
    uint32_t n = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(pd, surface, &n, nullptr);
    std::vector<VkSurfaceFormatKHR> fmts(n);
    vkGetPhysicalDeviceSurfaceFormatsKHR(pd, surface, &n, fmts.data());
    VkSurfaceFormatKHR f = fmts.empty() ? VkSurfaceFormatKHR{VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR} : fmts[0];
    for (auto& c : fmts)
        if (c.format == VK_FORMAT_B8G8R8A8_UNORM || c.format == VK_FORMAT_R8G8B8A8_UNORM) { f = c; break; }
    uint32_t np = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(pd, surface, &np, nullptr);
    std::vector<VkPresentModeKHR> modes(np);
    vkGetPhysicalDeviceSurfacePresentModesKHR(pd, surface, &np, modes.data());
    // like the GLES path's swap interval 0 unless FNV_VSYNC: mailbox, else immediate, else FIFO
    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
    const bool vsync = getenv("FNV_VSYNC") && atoi(getenv("FNV_VSYNC"));
    if (!vsync)
        for (VkPresentModeKHR want : {VK_PRESENT_MODE_MAILBOX_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR})
            for (auto m : modes)
                if (m == want && mode == VK_PRESENT_MODE_FIFO_KHR) mode = m;
    VkExtent2D ext = caps.currentExtent;
    if (ext.width == 0xffffffffu) { int w, h; drawable_size(win, &w, &h); ext = {(uint32_t)w, (uint32_t)h}; }
    VkSwapchainCreateInfoKHR si{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    si.surface = surface;
    si.minImageCount = caps.minImageCount + 1 <= (caps.maxImageCount ? caps.maxImageCount : 8) ? caps.minImageCount + 1 : caps.minImageCount;
    si.imageFormat = f.format;
    si.imageColorSpace = f.colorSpace;
    si.imageExtent = ext;
    si.imageArrayLayers = 1;
    si.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    si.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    si.preTransform = caps.currentTransform;
    si.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if (!(caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR))
        si.compositeAlpha = (VkCompositeAlphaFlagBitsKHR)(caps.supportedCompositeAlpha & -caps.supportedCompositeAlpha);
    si.presentMode = mode;
    si.clipped = VK_TRUE;
    si.oldSwapchain = swapchain;
    VkSwapchainKHR sc;
    if (!ok(vkCreateSwapchainKHR(dev, &si, nullptr, &sc), "vkCreateSwapchainKHR")) return false;
    if (swapchain) { vkDeviceWaitIdle(dev); vkDestroySwapchainKHR(dev, swapchain, nullptr); }
    swapchain = sc;
    swap_fmt = f.format;
    swap_ext = ext;
    uint32_t ni = 0;
    vkGetSwapchainImagesKHR(dev, sc, &ni, nullptr);
    swap_images.resize(ni);
    vkGetSwapchainImagesKHR(dev, sc, &ni, swap_images.data());
    vlog("[vk] swapchain %ux%u, format %d, %u images, present mode %d, blit to it %s\n", ext.width, ext.height, (int)f.format,
         ni, (int)mode, supports(f.format, VK_FORMAT_FEATURE_BLIT_DST_BIT) ? "yes" : "NO");
    return true;
}
#endif

void Vk::present()
{
    if (g_pal_occlusion) { occ_capture(); occ_collect(); ds_draws.clear(); }
    close_pass();
    if (world_w && !ui_phase) upscale_world();     // no interface this frame (loading screens): the world alone
    ui_phase = false;
    Frame& f = cur();
    VkCommandBuffer cb = main_cb();
    uint32_t idx = 0;
#ifdef FNV_ANDROID
    // the next frame buffer, once the compositor has let go of it (its release fence waited here, at most 100 ms)
    idx = an_next;
    an_next = (an_next + 1) % (uint32_t)swap_images.size();
    if (an_link)
        if (int rf = android_sdl::link_take_release((int)idx); rf >= 0)
        {
            pollfd pf{rf, POLLIN, 0};
            poll(&pf, 1, 100);
            close(rf);
        }
    VkResult r = VK_SUCCESS;
    bool have_image = true;
#else
    VkResult r = VK_SUCCESS;
    if (nopresent) { idx = np_next; np_next = (np_next + 1) % (uint32_t)swap_images.size(); }
    else r = vkAcquireNextImageKHR(dev, swapchain, UINT64_MAX, f.acquired, VK_NULL_HANDLE, &idx);
    bool have_image = r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR;
#endif
    Tex* back = find_tex(1);
    if (have_image)
    {
        VkImage dst = swap_images[idx];
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = dst;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
#ifdef FNV_ANDROID
        if (an_foreign) { b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT; b.dstQueueFamilyIndex = family; }   // back from the compositor
#endif
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
#ifdef FNV_ANDROID
        {   // the bars beside a picture of another shape: black (the buffer's old contents are undefined)
            VkClearColorValue black{};
            vkCmdClearColorImage(cb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &b.subresourceRange);
        }
#endif
        if (precompiling)
        {   // the precompile screen: black under the overlay (the back buffer holds nothing yet); opaque (kmsgrab
            // showed alpha-0 black as white)
            VkClearColorValue black{{0.0f, 0.0f, 0.0f, 1.0f}};
            vkCmdClearColorImage(cb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &b.subresourceRange);
        }
        else if (back)
        {
            touch(back);
            barrier(cb, back, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            // keep the aspect ratio (the window is 640x480 on the device)
            int32_t dw = (int32_t)swap_ext.width, dh = (int32_t)swap_ext.height;
            int32_t sw = (int32_t)back->gw, sh = (int32_t)back->gh;
            int32_t ow = dw, oh = (int32_t)((int64_t)dw * sh / sw);
            if (oh > dh) { oh = dh; ow = (int32_t)((int64_t)dh * sw / sh); }
            VkImageBlit bl{};
            bl.srcSubresource = bl.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            bl.srcOffsets[1] = {sw, sh, 1};
            bl.dstOffsets[0] = {(dw - ow) / 2, (dh - oh) / 2, 0};
            bl.dstOffsets[1] = {(dw + ow) / 2, (dh + oh) / 2, 1};
            vkCmdBlitImage(cb, back->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl,
                           VK_FILTER_LINEAR);
        }
        if (Tex* o = g_kb_active ? keyboard_image() : overlay_image())
        {
            // its upload (if new) is in this frame's upload or main command buffer, before this
            o->used = serial;
            barrier(cb, o, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            int32_t ow = (int32_t)o->gw, oh = (int32_t)o->gh, x0 = ov_left ? 0 : ((int32_t)swap_ext.width - ow) / 2;
            if (x0 >= 0 && oh <= (int32_t)swap_ext.height)
            {
                VkImageBlit bl{};
                bl.srcSubresource = bl.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                bl.srcOffsets[1] = {ow, oh, 1};
                int32_t y0 = (ov_bottom || g_kb_active) ? (int32_t)swap_ext.height - oh : ov_mid ? ((int32_t)swap_ext.height - oh) / 2 : 0;
                bl.dstOffsets[0] = {x0, y0, 0};
                bl.dstOffsets[1] = {x0 + ow, y0 + oh, 1};
                vkCmdBlitImage(cb, o->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl,
                               VK_FILTER_NEAREST);
            }
        }
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.newLayout = nopresent ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = 0;
#ifdef FNV_ANDROID
        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;                      // to the compositor (another API, another process)
        b.srcQueueFamilyIndex = an_foreign ? family : VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = an_foreign ? VK_QUEUE_FAMILY_FOREIGN_EXT : VK_QUEUE_FAMILY_IGNORED;
#endif
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    }
    tstamp(cb, "present: blit to swapchain + overlay");
    query_close_all();
    vkEndCommandBuffer(cb);
    VkCommandBuffer cbs[2];
    uint32_t ncb = 0;
    if (f.upload_open) { vkEndCommandBuffer(f.upload); cbs[ncb++] = f.upload; }
    cbs[ncb++] = cb;
    vkResetFences(dev, 1, &f.fence);
    VkPipelineStageFlags wait = VK_PIPELINE_STAGE_TRANSFER_BIT;
#ifdef FNV_ANDROID
    // no acquire to wait for; the frame's completion goes to the app as a sync fence (the semaphore exported as a fd)
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, ncb, cbs, an_link ? 1u : 0u, &f.rendered};
    ok(vkQueueSubmit(queue, 1, &si, f.fence), "vkQueueSubmit");
    query_poll();
    f.submitted = true;
    if (an_link)
    {
        int fd = -1;
        VkSemaphoreGetFdInfoKHR gi{VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR, nullptr, f.rendered,
                                   VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT};
        if (!an_sem_fd || an_sem_fd(dev, &gi, &fd) != VK_SUCCESS)
        {
            fd = -1;
            vkWaitForFences(dev, 1, &f.fence, VK_TRUE, UINT64_MAX);   // no fence for the app: finish here
        }
        android_sdl::link_post((int)idx, fd);
    }
    (void)r;
#else
    const bool sems = have_image && !nopresent;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, sems ? 1u : 0u, &f.acquired, &wait, ncb, cbs,
                    sems ? 1u : 0u, &f.rendered};
    ok(vkQueueSubmit(queue, 1, &si, f.fence), "vkQueueSubmit");
    query_poll();
    f.submitted = true;
    if (sems)
    {
        VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, nullptr, 1, &f.rendered, 1, &swapchain, &idx};
        r = vkQueuePresentKHR(queue, &pi);
    }
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) make_swapchain();
#endif
    ++serial;
    world_prev = world_now; world_now = false;
    extern volatile uint32_t g_frame_draws;               // pal_d3d9.cpp: last frame's submitted draws (load detection)
    static uint64_t prev_draws = 0;
    g_frame_draws = (uint32_t)(draws - prev_draws); prev_draws = draws;
    static const int stat_every = g_vk_attr ? 60 : 300;
    if (serial % stat_every == 0)
    {
        if (blend_drop) vlog("[vk] blend drop: %llu draws with a drop rule\n", (unsigned long long)drop_draws);
        size_t live_tex = 0;
        for (auto& kv : tex) live_tex += kv.second->img != VK_NULL_HANDLE;
        // unchained textures (not in a pack): outside the streaming budget, never evicted. GPU bytes by level.
        uint64_t unchained_bytes = 0; size_t unchained_n = 0;
        for (auto& kv : tex)
        {
            Tex* t = kv.second.get();
            if (t->chained || !t->img) continue;
            ++unchained_n;
            bool comp = t->format >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && t->format <= VK_FORMAT_ASTC_12x12_SFLOAT_BLOCK;
            uint32_t blk = (t->format == VK_FORMAT_BC1_RGB_UNORM_BLOCK || t->format == VK_FORMAT_BC1_RGB_SRGB_BLOCK
                            || t->format == VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK || t->format == VK_FORMAT_ETC2_R8G8B8_SRGB_BLOCK) ? 8 : 16;
            for (uint32_t l = 0; l < t->glevels; ++l)
            {
                uint32_t w = t->gw >> l ? t->gw >> l : 1, h = t->gh >> l ? t->gh >> l : 1;
                unchained_bytes += comp ? (uint64_t)((w + 3) / 4) * ((h + 3) / 4) * blk : (uint64_t)w * h * t->f.bpp;
            }
        }
        vlog("[vk] unchained textures: %zu, %.1f MB GPU\n", unchained_n, unchained_bytes / 1e6);
        vlog("[vk] frame %llu: draws %llu, drawn %llu (skipped: %llu fixed-function, %llu no program, %llu other); passes %llu "
             "(%llu broken for texture layouts); pipelines %zu (%.0f ms); %llu clears (%llu not load-op)\n",
             (unsigned long long)serial, (unsigned long long)draws, (unsigned long long)drawn, (unsigned long long)skip_ff,
             (unsigned long long)skip_prog, (unsigned long long)skip_other, (unsigned long long)pass_begins,
             (unsigned long long)pass_breaks, pipelines.size(), pipe_ms, (unsigned long long)clears, (unsigned long long)clears_partial);
        if (ds_none)
            vlog("[vk] depth passes: %llu load+store, %llu test only, %llu untouched; %llu upgraded mid-pass\n",
                 (unsigned long long)dpass[0], (unsigned long long)dpass[1], (unsigned long long)dpass[2], (unsigned long long)dsplits);
        if (!store_dir.empty())
            vlog("[vk] pipeline store: %llu builds from it, %llu new pairs, %llu pairs grown\n", (unsigned long long)store_hits.load(),
                 (unsigned long long)store_new.load(), (unsigned long long)store_grown.load());
        if (warm_total || async_built || async_skips)
            vlog("[vk] pipeline worker: warm %llu/%llu built (%.0f ms), %llu present, %zu pending; async %llu built (%.0f ms), %llu draws "
                 "skipped; %llu duplicates\n", (unsigned long long)warm_built, (unsigned long long)warm_total, warm_ms,
                 (unsigned long long)warm_hit, warm.size(), (unsigned long long)async_built, async_ms,
                 (unsigned long long)async_skips, (unsigned long long)pj_dups);
        vlog("[vk] %zu textures in %.1f MB (%zu blocks, %.1f MB committed), %zu buffers in %.1f MB (%zu blocks, %.1f MB committed); uploads %llu (%.1f MB, %llu in-frame), buffer renames %llu (%llu DISCARD without a copy, %.1f MB not copied; %.1f MB copied); "
             "pack %llu hits, %llu encoded (%.0f ms), textures from mip chains %llu (%.1f MB); shaders %llu compiled (%.0f ms), %llu from cache, %llu failed; programs %llu, "
             "%llu unusable\n",
             live_tex, pools[0].live / 1048576.0, pools[0].blocks.size(), pools[0].committed / 1048576.0, bufs.size(), pools[1].live / 1048576.0,
             pools[1].blocks.size(), pools[1].committed / 1048576.0, (unsigned long long)uploads, upload_bytes / 1048576.0, (unsigned long long)inline_uploads,
             (unsigned long long)renames, (unsigned long long)renames_nocopy, nocopy_bytes / 1048576.0, copy_bytes / 1048576.0, (unsigned long long)pack_hits, (unsigned long long)pack_misses, encode_ms,
             (unsigned long long)chain_textures, chain_bytes / 1048576.0, (unsigned long long)sh_compiled, sh_ms, (unsigned long long)sh_cached,
             (unsigned long long)sh_failed, (unsigned long long)prog_ok, (unsigned long long)prog_bad);
        if (bud.set.on && bud.next_uid > 1)
            vlog("[vk] texture streaming: %.1f of %.0f MB resident, %.1f MB in flight; %llu reads (%llu short of the wanted size), "
                 "%llu swaps (%.1f MB), %llu evictions, %llu shrinks, %llu dropped, %llu new; loader %.0f ms for %.1f MB\n",
                 bud.resident / 1048576.0, bud.set.budget / 1048576.0, bud.pending / 1048576.0, (unsigned long long)bud.requests,
                 (unsigned long long)bud.partial, (unsigned long long)bud.swaps, bud.swap_bytes / 1048576.0,
                 (unsigned long long)bud.evictions, (unsigned long long)bud.shrinks, (unsigned long long)bud.dropped, (unsigned long long)bud.firsts, loader.read_ms(), loader.read_bytes() / 1048576.0);
        if (bud.set.on && bud.next_uid > 1) log_churn();
        if (rt_linear) vlog("[vk] colour render targets: %u linear, %u optimal (format without linear support)\n", rt_linear_n, rt_optimal_n);
        {
            size_t sh_glsl = 0;
            for (auto& kv : by_sha) sh_glsl += kv.second->info.glsl.size();
            vlog("[vk] shader cache: %zu entries, %.2f MB GLSL\n", by_sha.size(), sh_glsl / 1048576.0);
        }
        if (g_vk_attr)
        {
            size_t priv_n = 0; VkDeviceSize priv_b = 0;
            for (auto& kv : bufs) for (auto& ps : kv.second->priv) { ++priv_n; priv_b += ps.first.size; }
            size_t res_n = 0;
            for (auto& kv : buf_reserve) res_n += kv.second.size();
            vlog("[vk] attr: buf create %llu, renames %llu, reaped %llu; ring %llu/%llu, pool %llu/%llu, priv %llu/%llu (+%llu over, %llu flush, held %zu slots %.1f MB), res %llu/%llu (+%llu push, +%llu evict, miss noent/young %llu/%llu, held %zu in %zu sizes %.1f MB); p1 %.1f MB committed, %.1f MB live\n",
                 (unsigned long long)pa_create, (unsigned long long)pa_rename, (unsigned long long)pf_reap_buf,
                 (unsigned long long)pa_ring_hit, (unsigned long long)pa_ring_miss,
                 (unsigned long long)pa_pool_hit, (unsigned long long)pa_pool_miss,
                 (unsigned long long)pa_priv_hit, (unsigned long long)pa_priv_miss,
                 (unsigned long long)pa_priv_over, (unsigned long long)pa_priv_flush, priv_n, (double)(priv_b / 1048576.0),
                 (unsigned long long)pa_res_hit, (unsigned long long)pa_res_miss,
                 (unsigned long long)pa_res_push, (unsigned long long)pa_res_evict,
                 (unsigned long long)pa_res_noent, (unsigned long long)pa_res_young,
                 res_n, buf_reserve.size(), (double)(reserve_bytes / 1048576.0),
                 pools[1].committed / 1048576.0, pools[1].live / 1048576.0);
            std::vector<std::pair<uint64_t, uint32_t>> top;   // (pushes, size): top 8 by pushes, selection-sorted
            for (auto& kv : res_stats) if (kv.second.push) top.push_back({kv.second.push, kv.first});
            for (size_t i = 0; i < 8 && i < top.size(); ++i)
            {
                size_t m = i;
                for (size_t j = i + 1; j < top.size(); ++j) if (top[j].first > top[m].first) m = j;
                if (m != i) { auto t = top[i]; top[i] = top[m]; top[m] = t; }
            }
            std::string hs;
            for (size_t i = 0; i < 8 && i < top.size(); ++i)
            {
                ResSizeStat& st = res_stats[top[i].second];
                hs += " " + std::to_string(top[i].second) + ":" + std::to_string(st.push) + "/" + std::to_string(st.hit) + "/" + std::to_string(st.evict) + "(" + std::to_string((unsigned)(st.bytes_push >> 20)) + "M)";
            }
            vlog("[vk] res sizes (push/hit/evict MB):%s\n", hs.c_str());
            vlog("[vk] blocks: merged holes %llu, allocs after a merge %llu\n", (unsigned long long)nb_merge, (unsigned long long)nb_merge_hit);
            vlog("[vk] blocks: ded %llu (%.1f MB), bump-open %llu; shared allocs create %llu (%.1f MB) / rename %llu (%.1f MB)\n",
                 (unsigned long long)nb_ded, (double)(ded_bytes / 1048576.0), (unsigned long long)nb_bump,
                 (unsigned long long)ca_create, (double)(ca_create_b / 1048576.0),
                 (unsigned long long)ca_rename, (double)(ca_rename_b / 1048576.0));
            std::vector<std::pair<VkDeviceSize, uint32_t>> at;   // (bytes, size): top 8 shared allocs by bytes
            for (auto& kv : alloc_hist) at.push_back({kv.second.second, kv.first});
            for (size_t i = 0; i < 8 && i < at.size(); ++i)
            {
                size_t m = i;
                for (size_t j = i + 1; j < at.size(); ++j) if (at[j].first > at[m].first) m = j;
                if (m != i) { auto t = at[i]; at[i] = at[m]; at[m] = t; }
            }
            std::string as;
            for (size_t i = 0; i < 8 && i < at.size(); ++i)
            {
                auto& e = alloc_hist[at[i].second];
                as += " " + std::to_string(at[i].second) + ":" + std::to_string(e.first) + "/" + std::to_string((unsigned)(e.second >> 20)) + "M";
            }
            vlog("[vk] alloc sizes (count MB):%s\n", as.c_str());
            // per-block state summary for pool 1: where is the committed memory?
            {
                VkDeviceSize tot_room = 0, tot_mat = 0, tot_yng = 0, tot_live = 0; uint64_t tot_hn = 0; size_t nb = 0;
                VkDeviceSize min_top = ~0ull, max_top = 0;
                for (auto& b : pools[1].blocks)
                {
                    if (!b.mem || b.dedicated || b.dying) continue;
                    ++nb; tot_live += b.live;
                    VkDeviceSize r = (b.top + 15) & ~(VkDeviceSize)15;
                    if (r < b.size) tot_room += b.size - r;
                    if (b.top < min_top) min_top = b.top;
                    if (b.top > max_top) max_top = b.top;
                    for (auto& h : b.holes) { ++tot_hn; if (h.second.second < frames_done) tot_mat += h.second.first; else tot_yng += h.second.first; }
                }
                vlog("[vk] p1 blocks: %zu shared, live %.1f MB, bump room %.1f MB, holes %llu (%.1f MB matured / %.1f MB young), top range [%llu..%llu]\n",
                     nb, (double)(tot_live / 1048576.0), (double)(tot_room / 1048576.0),
                     (unsigned long long)tot_hn, (double)(tot_mat / 1048576.0), (double)(tot_yng / 1048576.0),
                     (unsigned long long)min_top, (unsigned long long)max_top);
            }
        }
    }
    if (serial % 600 == 0) save_pipeline_cache();
    begin_frame();
}

Vk* vk_create(SDL_Window* win, int window_w, int window_h)
{
    Vk* v = new Vk;
    v->win = win;
    std::vector<const char*> exts;
    unsigned next = 0;
    if (g_vk_headless)
    {
        headless_w = window_w; headless_h = window_h;
        void* lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
        gipa = lib ? (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr") : nullptr;
        if (!gipa) { vlog("[vk] no Vulkan loader (libvulkan.so.1) for the headless surface\n"); return nullptr; }
        exts = {"VK_KHR_surface", "VK_EXT_headless_surface"}; next = (unsigned)exts.size();
    }
    else
    {
        gipa = (PFN_vkGetInstanceProcAddr)SDL_Vulkan_GetVkGetInstanceProcAddr();
        if (!gipa) { vlog("[vk] no Vulkan loader: %s\n", SDL_GetError()); return nullptr; }
        SDL_Vulkan_GetInstanceExtensions(win, &next, nullptr);
        exts.resize(next);
        SDL_Vulkan_GetInstanceExtensions(win, &next, exts.data());
    }
    pvkCreateInstance = (PFN_vkCreateInstance)gipa(VK_NULL_HANDLE, "vkCreateInstance");
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "Fallout: New Vegas", 1, "fnv-handheld", 1, VK_API_VERSION_1_1};
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &app, 0, nullptr, next, exts.data()};
    VkResult ir = pvkCreateInstance(&ici, nullptr, &v->inst);
    if (ir == VK_ERROR_INCOMPATIBLE_DRIVER)
    {   // the spec lets a Vulkan 1.0 driver refuse apiVersion 1.1 (PanVK on the G31 reports 1.0 but takes 1.1 through
        // the loader; kept as a fallback); nothing here needs 1.1 (no negative viewports)
        app.apiVersion = VK_API_VERSION_1_0;
        ir = pvkCreateInstance(&ici, nullptr, &v->inst);
        if (ir == VK_SUCCESS) vlog("[vk] Vulkan 1.0 instance (the driver refused 1.1)\n");
    }
    if (!ok(ir, "vkCreateInstance")) return nullptr;
#ifdef FNV_ANDROID   // no surface / swapchain extensions there (frames go to the app as AHardwareBuffers)
#define VK_LOAD(f) f = (PFN_##f)gipa(v->inst, #f); if (!f && !strstr(#f, "KHR")) { vlog("[vk] missing %s\n", #f); return nullptr; }
#else
#define VK_LOAD(f) f = (PFN_##f)gipa(v->inst, #f); if (!f) { vlog("[vk] missing %s\n", #f); return nullptr; }
#endif
    VK_FUNCS(VK_LOAD)
    if (g_vk_headless)
    {
        auto mk = (PFN_vkCreateHeadlessSurfaceEXT)gipa(v->inst, "vkCreateHeadlessSurfaceEXT");
        VkHeadlessSurfaceCreateInfoEXT hci{VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT};
        if (!mk || mk(v->inst, &hci, nullptr, &v->surface) != VK_SUCCESS) { vlog("[vk] no headless surface\n"); return nullptr; }
        vlog("[vk] headless surface %dx%d (SDL offscreen)\n", window_w, window_h);
    }
    else if (!SDL_Vulkan_CreateSurface(win, v->inst, &v->surface)) { vlog("[vk] SDL_Vulkan_CreateSurface: %s\n", SDL_GetError()); return nullptr; }
    uint32_t n = 1;
    // a driver that refuses the GPU (PanVK on Bifrost without PAN_I_WANT_A_BROKEN_VULKAN_DRIVER=1) fails here: the
    // count is then not to be trusted, and the caller falls back to GLES
    VkResult er = vkEnumeratePhysicalDevices(v->inst, &n, &v->pd);
    if ((er != VK_SUCCESS && er != VK_INCOMPLETE) || !n || !v->pd) { vlog("[vk] no physical device (%d)\n", (int)er); return nullptr; }
    if (g_vk_headless)   // (handhelds: the first device, as before) headless: the first that presents there, a discrete GPU first
    {
        VkPhysicalDevice all[8]; uint32_t na = 8;
        vkEnumeratePhysicalDevices(v->inst, &na, all);
        VkPhysicalDevice pick = VK_NULL_HANDLE; bool pick_discrete = false;
        for (uint32_t i = 0; i < na; ++i)
        {
            VkPhysicalDeviceProperties pp; vkGetPhysicalDeviceProperties(all[i], &pp);
            uint32_t nqf = 0; vkGetPhysicalDeviceQueueFamilyProperties(all[i], &nqf, nullptr);
            std::vector<VkQueueFamilyProperties> q(nqf); vkGetPhysicalDeviceQueueFamilyProperties(all[i], &nqf, q.data());
            bool can = false;
            for (uint32_t f = 0; f < nqf && !can; ++f)
            {
                VkBool32 pr = VK_FALSE; vkGetPhysicalDeviceSurfaceSupportKHR(all[i], f, v->surface, &pr);
                can = pr && (q[f].queueFlags & VK_QUEUE_GRAPHICS_BIT);
            }
            bool disc = pp.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
            vlog("[vk] device %u: %s, %s, headless present %s\n", i, pp.deviceName, disc ? "discrete" : "other", can ? "yes" : "no");
            if (can && (!pick || (disc && !pick_discrete))) { pick = all[i]; pick_discrete = disc; }
        }
        // FNV_VK_DEVICE=<name part> (PC tours): that device, without present if it cannot present here (NVIDIA: its
        // driver has no headless surface; Mesa's ICD must be loaded too for the instance extension)
        if (const char* want = getenv("FNV_VK_DEVICE"))
            for (uint32_t i = 0; i < na; ++i)
            {
                VkPhysicalDeviceProperties pp; vkGetPhysicalDeviceProperties(all[i], &pp);
                if (!strstr(pp.deviceName, want)) continue;
                uint32_t nqf = 0; vkGetPhysicalDeviceQueueFamilyProperties(all[i], &nqf, nullptr);
                VkBool32 any = VK_FALSE;
                for (uint32_t f = 0; f < nqf && !any; ++f) vkGetPhysicalDeviceSurfaceSupportKHR(all[i], f, v->surface, &any);
                pick = all[i];
                if (!any) { v->nopresent = true; vlog("[vk] FNV_VK_DEVICE: %s, rendering without present\n", pp.deviceName); }
                else vlog("[vk] FNV_VK_DEVICE: %s\n", pp.deviceName);
                break;
            }
        if (!pick)
        {   // nothing presents there (NVIDIA): the first discrete GPU (else the first), frames to offscreen images
            for (uint32_t i = 0; i < na && !pick; ++i)
            {
                VkPhysicalDeviceProperties pp; vkGetPhysicalDeviceProperties(all[i], &pp);
                if (pp.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) pick = all[i];
            }
            if (!pick) pick = all[0];
            v->nopresent = true;
            vlog("[vk] no device presents to the headless surface: rendering without present\n");
        }
        v->pd = pick;
    }
    vkGetPhysicalDeviceProperties(v->pd, &v->props);
    vkGetPhysicalDeviceMemoryProperties(v->pd, &v->memprops);
    VkPhysicalDeviceFeatures have{}, want{};
    vkGetPhysicalDeviceFeatures(v->pd, &have);
    want.textureCompressionETC2 = have.textureCompressionETC2;
    want.occlusionQueryPrecise = have.occlusionQueryPrecise;
    v->qprecise = have.occlusionQueryPrecise;
    vlog("[vk] occlusion queries: %s\n", v->qprecise ? "precise sample counts" : "imprecise (driver may return any non-zero count)");
    v->etc2 = have.textureCompressionETC2 && !(getenv("FNV_VK_NO_ETC2") && atoi(getenv("FNV_VK_NO_ETC2")));
    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(v->pd, &nq, nullptr);
    std::vector<VkQueueFamilyProperties> qf(nq);
    vkGetPhysicalDeviceQueueFamilyProperties(v->pd, &nq, qf.data());
    for (v->family = 0; v->family < nq; ++v->family)
    {
        VkBool32 present = VK_FALSE;
#ifdef FNV_ANDROID
        present = VK_TRUE;                 // the app presents
#else
        if (v->nopresent) present = VK_TRUE;
        else vkGetPhysicalDeviceSurfaceSupportKHR(v->pd, v->family, v->surface, &present);
#endif
        if ((qf[v->family].queueFlags & VK_QUEUE_GRAPHICS_BIT) && present) break;
    }
    if (v->family == nq) { vlog("[vk] no graphics queue that can present\n"); return nullptr; }
    float prio = 1;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, v->family, 1, &prio};
    const char* dext[16] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    uint32_t ndext = 1;
#ifdef FNV_ANDROID
    {   // AHardwareBuffer import, the foreign queue family (hand-over to the compositor), sync-fd export, and what the
        // driver lists of their dependencies (core in 1.1, some drivers still want the names)
        ndext = 0;
        auto enum_ext = (PFN_vkEnumerateDeviceExtensionProperties)gipa(v->inst, "vkEnumerateDeviceExtensionProperties");
        uint32_t n = 0;
        if (enum_ext) enum_ext(v->pd, nullptr, &n, nullptr);
        std::vector<VkExtensionProperties> e(n);
        if (enum_ext) enum_ext(v->pd, nullptr, &n, e.data());
        auto has = [&](const char* x) { for (auto& p : e) if (!strcmp(p.extensionName, x)) return true; return false; };
        static const char* const want[] = {
            VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME, VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME,
            VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME, VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME,
            VK_KHR_EXTERNAL_SEMAPHORE_EXTENSION_NAME, VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME,
            VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME, VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME,
            VK_KHR_BIND_MEMORY_2_EXTENSION_NAME, VK_KHR_MAINTENANCE1_EXTENSION_NAME};
        std::string got;
        for (const char* x : want)
            if (has(x)) { dext[ndext++] = x; got += std::string(" ") + x; }
        v->an_foreign = has(VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME);
        vlog("[vk] Android: %s %u.%u.%u, extensions:%s\n", v->props.deviceName, VK_VERSION_MAJOR(v->props.apiVersion),
             VK_VERSION_MINOR(v->props.apiVersion), VK_VERSION_PATCH(v->props.apiVersion), got.c_str());
        if (!has(VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME))
            vlog("[vk] no AHardwareBuffer import: frames cannot reach the app\n");
    }
#endif
    // depth/stencil load/store elision (pdmode): LOAD_OP_NONE / STORE_OP_NONE from VK_KHR_load_store_op_none (or the
    // EXT, same values); FNV_VK_DEPTH_NONE=0 keeps every depth attachment LOAD + STORE
    if (!(getenv("FNV_VK_DEPTH_NONE") && !atoi(getenv("FNV_VK_DEPTH_NONE"))))
    {
        auto enum_ext = (PFN_vkEnumerateDeviceExtensionProperties)gipa(v->inst, "vkEnumerateDeviceExtensionProperties");
        if (enum_ext)
        {
            uint32_t n = 0;
            enum_ext(v->pd, nullptr, &n, nullptr);
            std::vector<VkExtensionProperties> e(n);
            enum_ext(v->pd, nullptr, &n, e.data());
            const char* pick = nullptr;
            for (const char* want : {"VK_KHR_load_store_op_none", "VK_EXT_load_store_op_none"})
                for (auto& x : e)
                    if (!pick && !strcmp(x.extensionName, want)) pick = want;
            if (pick && ndext < sizeof dext / sizeof dext[0])
            {
                dext[ndext++] = pick;
                v->ds_none = true;
            }
            vlog("[vk] depth load/store elision: %s\n", pick ? pick : "no load_store_op_none extension: off");
        }
    }
    // extended dynamic state (1 and, for the depth-bias enable, 2) where the driver has both extension and feature
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT f_eds{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT};
    VkPhysicalDeviceExtendedDynamicState2FeaturesEXT f_eds2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT};
    void* dnext = nullptr;
    if (getenv("FNV_VK_EDS") && atoi(getenv("FNV_VK_EDS")))
    {
        auto enum_ext = (PFN_vkEnumerateDeviceExtensionProperties)gipa(v->inst, "vkEnumerateDeviceExtensionProperties");
        auto feat2 = (PFN_vkGetPhysicalDeviceFeatures2)gipa(v->inst, "vkGetPhysicalDeviceFeatures2");
        bool has1 = false, has2 = false;
        if (enum_ext)
        {
            uint32_t n = 0;
            enum_ext(v->pd, nullptr, &n, nullptr);
            std::vector<VkExtensionProperties> e(n);
            enum_ext(v->pd, nullptr, &n, e.data());
            for (auto& x : e)
            {
                has1 |= !strcmp(x.extensionName, VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME);
                has2 |= !strcmp(x.extensionName, VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME);
            }
        }
        if (has1 && feat2)
        {
            f_eds.pNext = has2 ? &f_eds2 : nullptr;
            VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f_eds};
            feat2(v->pd, &f2);
            if (f_eds.extendedDynamicState)
            {
                v->eds = true;
                dext[ndext++] = VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME;
                f_eds.pNext = nullptr;
                dnext = &f_eds;
                if (has2 && f_eds2.extendedDynamicState2)
                {
                    v->eds2 = true;
                    dext[ndext++] = VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME;
                    f_eds2.extendedDynamicState2LogicOp = VK_FALSE; f_eds2.extendedDynamicState2PatchControlPoints = VK_FALSE;
                    f_eds2.pNext = nullptr;
                    f_eds.pNext = &f_eds2;
                }
            }
        }
    }
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.pNext = dnext;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = ndext;
    dci.ppEnabledExtensionNames = dext;
    dci.pEnabledFeatures = &want;
    if (!ok(vkCreateDevice(v->pd, &dci, nullptr, &v->dev), "vkCreateDevice")) return nullptr;
    if (v->eds)
    {
        auto gdpa = (PFN_vkGetDeviceProcAddr)gipa(v->inst, "vkGetDeviceProcAddr");
        auto get = [&](const char* n) { return gdpa ? gdpa(v->dev, n) : nullptr; };
        v->p_cull = (PFN_vkCmdSetCullModeEXT)get("vkCmdSetCullModeEXT");
        v->p_topo = (PFN_vkCmdSetPrimitiveTopologyEXT)get("vkCmdSetPrimitiveTopologyEXT");
        v->p_zt = (PFN_vkCmdSetDepthTestEnableEXT)get("vkCmdSetDepthTestEnableEXT");
        v->p_zw = (PFN_vkCmdSetDepthWriteEnableEXT)get("vkCmdSetDepthWriteEnableEXT");
        v->p_zop = (PFN_vkCmdSetDepthCompareOpEXT)get("vkCmdSetDepthCompareOpEXT");
        v->p_st = (PFN_vkCmdSetStencilTestEnableEXT)get("vkCmdSetStencilTestEnableEXT");
        v->p_sop = (PFN_vkCmdSetStencilOpEXT)get("vkCmdSetStencilOpEXT");
        if (v->eds2) v->p_bias = (PFN_vkCmdSetDepthBiasEnableEXT)get("vkCmdSetDepthBiasEnableEXT");
        if (!v->p_cull || !v->p_topo || !v->p_zt || !v->p_zw || !v->p_zop || !v->p_st || !v->p_sop) v->eds = v->eds2 = false;
        if (v->eds2 && !v->p_bias) v->eds2 = false;
    }
#ifdef FNV_ANDROID
    {
        auto gdpa = (PFN_vkGetDeviceProcAddr)gipa(v->inst, "vkGetDeviceProcAddr");
        v->an_sem_fd = (PFN_vkGetSemaphoreFdKHR)gdpa(v->dev, "vkGetSemaphoreFdKHR");
        v->an_ahb_props = (PFN_vkGetAndroidHardwareBufferPropertiesANDROID)gdpa(v->dev, "vkGetAndroidHardwareBufferPropertiesANDROID");
    }
#endif
    v->dyn_reset();
    vlog("[vk] extended dynamic state: %s\n", v->eds ? (v->eds2 ? "on (with depth-bias enable)" : "on") : "off");
    vkGetDeviceQueue(v->dev, v->family, 0, &v->queue);
    {
        VkQueryPoolCreateInfo qp{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, 0, VK_QUERY_TYPE_OCCLUSION, 64};
        if (!ok(vkCreateQueryPool(v->dev, &qp, nullptr, &v->qpool), "vkCreateQueryPool (occlusion)")) return nullptr;
        VkQueryPoolCreateInfo wqp{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, 0, VK_QUERY_TYPE_OCCLUSION, Vk::kWaterQueries};
        for (int i = 0; i < kFrames; ++i)
            if (vkCreateQueryPool(v->dev, &wqp, nullptr, &v->wq[i]) != VK_SUCCESS) { v->wq[i] = VK_NULL_HANDLE; vlog("[vk] water queries unavailable\n"); }
    }
    if (v->vkt)
    {
        if (qf[v->family].timestampValidBits && v->props.limits.timestampPeriod > 0)
        {
            VkQueryPoolCreateInfo qp{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, 0, VK_QUERY_TYPE_TIMESTAMP, Vk::kTimeQueries};
            for (auto& q : v->tq) vkCreateQueryPool(v->dev, &qp, nullptr, &q);
            vlog("[vkt] GPU timing on: timestamps %u bits, %.1f ns per tick\n", qf[v->family].timestampValidBits,
                 v->props.limits.timestampPeriod);
        }
        else vlog("[vkt] FNV_VK_TIMING: this queue has no timestamps\n");
    }
    for (VkFormat d : {VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D32_SFLOAT_S8_UINT, VK_FORMAT_D32_SFLOAT})
        if (v->supports(d, VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) { v->depth_fmt = d; break; }
    if (!v->make_swapchain()) return nullptr;
    VkCommandPoolCreateInfo cpi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr,
                                VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, v->family};
    vkCreateCommandPool(v->dev, &cpi, nullptr, &v->pool);
    for (Frame& f : v->fr)
    {
        VkCommandBuffer cbs[2];
        VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, v->pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 2};
        vkAllocateCommandBuffers(v->dev, &cai, cbs);
        f.main = cbs[0]; f.upload = cbs[1];
        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, VK_FENCE_CREATE_SIGNALED_BIT};
        vkCreateFence(v->dev, &fci, nullptr, &f.fence);
        VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        vkCreateSemaphore(v->dev, &sci, nullptr, &f.acquired);
#ifdef FNV_ANDROID
        VkExportSemaphoreCreateInfo xsi{VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO, nullptr, VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT};
        if (v->an_sem_fd) sci.pNext = &xsi;     // the frame's completion as a sync fd for the app
#endif
        vkCreateSemaphore(v->dev, &sci, nullptr, &f.rendered);
    }
    // memory pools: images in 16 MB device-local blocks; buffers (and upload staging) in host-visible blocks.
    // Buffer block size: 4 MB default; FNV_VK_BLOCK_MB overrides (clone cold-start transient benefits from larger
    // blocks -- fewer bump-exhaustion events per menu-toggle burst, less committed growth before reserve warms up).
    v->pools[0].block_size = 16u << 20; v->pools[0].buffers = false;
    { const char* bm = getenv("FNV_VK_BLOCK_MB"); uint32_t mb = bm ? (uint32_t)atoi(bm) : 4; if (mb < 1) mb = 1; if (mb > 64) mb = 64;
      v->pools[1].block_size = (VkDeviceSize)mb << 20; }
    v->pools[1].buffers = true;
    {
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.size = 65536;
        bi.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                   VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VkBuffer probe;
        vkCreateBuffer(v->dev, &bi, nullptr, &probe);
        VkMemoryRequirements rq;
        vkGetBufferMemoryRequirements(v->dev, probe, &rq);
        vkDestroyBuffer(v->dev, probe, nullptr);
        v->pools[1].buf_type = v->mem_type(rq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                           VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (v->pools[1].buf_type == ~0u) { vlog("[vk] no host-visible coherent memory for buffers\n"); return nullptr; }
    }
    for (uint32_t i = 0; i < v->memprops.memoryTypeCount; ++i)
        vlog("[vk] memory type %u: flags %#x heap %u (%llu MB)\n", i, v->memprops.memoryTypes[i].propertyFlags,
             v->memprops.memoryTypes[i].heapIndex,
             (unsigned long long)(v->memprops.memoryHeaps[v->memprops.memoryTypes[i].heapIndex].size >> 20));
    v->cache_dir = getenv("FNV_VK_SHADER_CACHE") ? getenv("FNV_VK_SHADER_CACHE") : "vkshaders";
    mkdir(v->cache_dir.c_str(), 0755);
    v->sh_start();
    if (const char* s = getenv("FNV_TEX_SKIP")) v->tex_skip = (uint32_t)atoi(s);
    v->bud.set.load();
    v->tex_max = v->bud.set.on ? 512 : 256;          // streaming: size from the screen and the budget, tops capped at 512
    if (const char* s = getenv("FNV_TEX_MAX")) v->tex_max = (uint32_t)atoi(s);
    v->tex_max_low = v->tex_max / 2;
    if (const char* s = getenv("FNV_TEX_MAX_LOW")) v->tex_max_low = (uint32_t)atoi(s);
    if (const char* s = getenv("FNV_VK_RT_LINEAR")) v->rt_linear = atoi(s) != 0;
    v->load_packs();
    v->no_textures = v->packs.empty();
    if (const char* s = getenv("FNV_GFX_NOTEX")) v->no_textures = atoi(s) != 0;
    for (auto& s : v->ss) { s[1] = s[2] = s[3] = 1; s[5] = s[6] = 1; s[7] = 0; s[10] = 1; }
    g_pal_buf_readback = true;                          // read_buffer answers OP_READ_BUFFER
    v->ubo_align = std::max<VkDeviceSize>(16, v->props.limits.minUniformBufferOffsetAlignment);
    v->bgra_vertex = (v->fprops(VK_FORMAT_B8G8R8A8_UNORM).bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) != 0;
    for (uint32_t t = 0; t <= 16; ++t)
    {
        bool rgba;
        VkFormat f = decl_format(t, v->bgra_vertex, &rgba);
        if (!(v->fprops(f).bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT)) vlog("[vk] vertex format %d (D3DDECLTYPE %u) unsupported\n", (int)f, t);
    }
    {
        VkDescriptorSetLayoutBinding b0[4], b1[VK_SAMPLERS];
        for (uint32_t i = 0; i < 4; ++i)
            b0[i] = {i, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        for (uint32_t i = 0; i < VK_SAMPLERS; ++i)
            b1[i] = {i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo l0{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 4, b0};
        VkDescriptorSetLayoutCreateInfo l1{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, VK_SAMPLERS, b1};
        vkCreateDescriptorSetLayout(v->dev, &l0, nullptr, &v->ubo_layout);
        vkCreateDescriptorSetLayout(v->dev, &l1, nullptr, &v->tex_layout);
        VkDescriptorSetLayout sets[2] = {v->ubo_layout, v->tex_layout};
        VkPushConstantRange pc{VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};   // u_alpha_ref, u_fcs
        VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 2, sets, 1, &pc};
        if (!ok(vkCreatePipelineLayout(v->dev, &pl, nullptr, &v->playout), "vkCreatePipelineLayout")) return nullptr;
        VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1024};
        VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 256, 1, &ps};
        vkCreateDescriptorPool(v->dev, &pci, nullptr, &v->ubo_pool);
        if (v->pipe_store)
        {
            char b[40];
            snprintf(b, sizeof b, "/p_%016llx.pack", (unsigned long long)hash64(v->pc_stamp()));
            v->store_dir = v->cache_dir + b;
            mkdir(v->cache_dir.c_str(), 0755);
            v->store_open();
        }
        v->load_pipe_lists();
        // pipeline cache from the last run
        std::vector<uint8_t> data;
        if (FILE* f = fopen((v->cache_dir + v->pcache_file()).c_str(), "rb"))
        {
            fseek(f, 0, SEEK_END);
            long n = ftell(f);
            fseek(f, 0, SEEK_SET);
            if (n > 0) { data.resize(n); if (fread(data.data(), 1, n, f) != (size_t)n) data.clear(); }
            fclose(f);
        }
        VkPipelineCacheCreateInfo cci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, nullptr, 0, data.size(), data.data()};
        if (vkCreatePipelineCache(v->dev, &cci, nullptr, &v->pcache) != VK_SUCCESS)
        {
            cci.initialDataSize = 0; cci.pInitialData = nullptr;
            vkCreatePipelineCache(v->dev, &cci, nullptr, &v->pcache);
        }
        vlog("[vk] pipeline cache: %zu bytes loaded\n", data.size());
    }
    v->begin_frame();
    // unbound samplers read black as in D3D (white without textures); missing vertex attributes read (0, 0, 0, 1)
    for (uint32_t kind = 0; kind < 3; ++kind)
    {
        auto t = std::make_unique<Tex>();
        t->kind = kind; t->fmt = 21; t->f = v->format_of(21, false);
        t->layers = kind == 1 ? 6 : 1;
        if (!v->make_image(t.get(), t->f.vk)) return nullptr;
        uint8_t px[4] = {0, 0, 0, 255};
        if (v->no_textures) px[0] = px[1] = px[2] = 255;
        for (uint32_t l = 0; l < t->layers; ++l) v->copy_to_image(t.get(), l, 0, 0, 0, 1, 1, 1, 1, 1, px, 4);
        v->dummy[kind] = std::move(t);
    }
    v->dummy_vb = v->alloc(1, 16, 16, 0);
    if (v->dummy_vb.block < 0) return nullptr;
    const float one[4] = {0, 0, 0, 1};
    memcpy(v->ptr(v->dummy_vb), one, 16);
    v->rs[RS_ZENABLE] = 1; v->rs[RS_ZWRITEENABLE] = 1; v->rs[RS_SRCBLEND] = 2; v->rs[RS_DESTBLEND] = 1; v->rs[RS_CULLMODE] = 3;
    v->rs[RS_ZFUNC] = 4; v->rs[RS_ALPHAFUNC] = 8; v->rs[RS_STENCILFAIL] = 1; v->rs[RS_STENCILZFAIL] = 1; v->rs[RS_STENCILPASS] = 1;
    v->rs[RS_STENCILFUNC] = 8; v->rs[RS_STENCILMASK] = 0xffffffff; v->rs[RS_STENCILWRITEMASK] = 0xffffffff;
    v->rs[RS_COLORWRITEENABLE] = 15; v->rs[RS_BLENDOP] = 1; v->rs[RS_CCW_STENCILFAIL] = 1; v->rs[RS_CCW_STENCILZFAIL] = 1;
    v->rs[RS_CCW_STENCILPASS] = 1; v->rs[RS_CCW_STENCILFUNC] = 8; v->rs[RS_BLENDFACTOR] = 0xffffffff; v->rs[RS_SRCBLENDALPHA] = 2;
    v->rs[RS_DESTBLENDALPHA] = 1; v->rs[RS_BLENDOPALPHA] = 1;
    v->rt[0].id = 1;
    v->resize((uint32_t)window_w, (uint32_t)window_h);
    vlog("[vk] %s, Vulkan %u.%u.%u, driver %#x; window %dx%d; ETC2 %s, depth format %d, textures %s, top mips dropped %u "
         "(stage 4: draws; uniform offset alignment %llu, BGRA vertex colours %s)\n",
         v->props.deviceName, VK_API_VERSION_MAJOR(v->props.apiVersion), VK_API_VERSION_MINOR(v->props.apiVersion),
         VK_API_VERSION_PATCH(v->props.apiVersion), v->props.driverVersion, window_w, window_h, v->etc2 ? "yes" : "no",
         (int)v->depth_fmt, v->no_textures ? "off" : "on", v->tex_skip, (unsigned long long)v->ubo_align, v->bgra_vertex ? "yes" : "no");
    return v;
}

void vk_packet(Vk* v, uint32_t op, const uint32_t* w, uint32_t bytes)
{
    switch (op)
    {
    case OP_CREATE_TEXTURE: v->create_texture(w); break;
    case OP_DESTROY: v->destroy(w[0]); v->decls.erase(w[0]); break;
    case OP_UPLOAD_TEXTURE: v->upload_texture(w, bytes); break;
    case OP_CREATE_BUFFER: v->create_buffer(w, bytes); break;
    case OP_UPLOAD_BUFFER: v->upload_buffer(w, bytes); break;
    case OP_READ_BUFFER: v->read_buffer(w); break;
    case OP_CREATE_SHADER: v->create_shader(w, bytes); break;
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
        v->decls[w[0]] = el;
        break;
    }
    case OP_RENDER_STATE: if (w[0] < 256) v->rs[w[0]] = w[1]; break;
    case OP_SAMPLER_STATE: if (w[0] < 20 && w[1] < 14) v->ss[w[0]][w[1]] = w[2]; break;
    case OP_SET_TEXTURE: if (w[0] < 20) v->stage_tex[w[0]] = w[1]; break;
    case OP_SET_SHADER: if (w[0]) v->ps = w[1]; else v->vs = w[1]; break;
    case OP_SHADER_CONST:
    {
        uint32_t stage = w[0], start = w[1], n = w[2], max = stage ? 224 : 256;
        if (start >= max) break;
        if (start + n > max) n = max - start;
        if (12 + n * 16 > bytes) break;
        memcpy((stage ? v->psc : v->vsc) + start * 4, w + 3, n * 16);
        if (stage) ++v->pver; else ++v->vver;
        break;
    }
    case OP_SHADER_CONST_I:
    {
        uint32_t stage = w[0], start = w[1], n = w[2];
        if (start + n > 16 || 12 + n * 16 > bytes) break;
        memcpy((stage ? v->psi : v->vsi) + start * 4, w + 3, n * 16);
        if (stage) ++v->piver; else ++v->viver;
        break;
    }
    case OP_SHADER_CONST_B:
    {
        uint32_t stage = w[0], start = w[1], n = w[2];
        if (start + n > 16 || 12 + n * 4 > bytes) break;
        memcpy((stage ? v->psb : v->vsb) + start, w + 3, n * 4);
        if (stage) ++v->piver; else ++v->viver;
        break;
    }
    case OP_SET_STREAM: if (w[0] < 16) { v->streams[w[0]].id = w[1]; v->streams[w[0]].offset = w[2]; v->streams[w[0]].stride = w[3]; } break;
    case OP_STREAM_FREQ: if (w[0] < 16) v->streams[w[0]].freq = w[1]; break;
    case OP_SET_INDICES: v->indices = w[0]; break;
    case OP_SET_DECL: v->decl = w[0]; break;
    case OP_SET_FVF: v->fvf = w[0]; v->decl = 0; break;
    case OP_SET_TARGET: if (w[0] < 4) { v->rt[w[0]].id = w[1]; v->rt[w[0]].face = w[2]; v->rt[w[0]].level = w[3]; } break;
    case OP_SET_DEPTH: v->ds = w[0]; break;
    case OP_VIEWPORT:
        for (int i = 0; i < 4; ++i) v->viewport[i] = (int32_t)w[i];
        v->zmin = fl(w[4]); v->zmax = fl(w[5]);
        break;
    case OP_SCISSOR: for (int i = 0; i < 4; ++i) v->scissor[i] = (int32_t)w[i]; break;
    case OP_CLEAR: if (g_pal_occlusion) v->occ_on_clear(w); v->clear(w); break;
    case OP_COLOR_FILL: v->color_fill(w); break;
    case OP_OCC_MARK:   // the main view's opaque geometry is done: take the occlusion map before the transparent passes,
        {               // so depth-writing effects (smoke, fire glow, glass) do not hide what is behind them (FNV_OCC_MARK=0:
                        // off; it ends the render pass there: in Skyrim the game switches targets at that point anyway)
            static const bool on = !getenv("FNV_OCC_MARK") || atoi(getenv("FNV_OCC_MARK"));
            if (on && g_pal_occlusion) v->occ_capture();
        }
        break;
    case OP_QUERY_BEGIN: v->query_begin(w[0]); break;
    case OP_QUERY_END: v->query_end(w[0]); break;
    case OP_STRETCH: v->stretch(w); break;
    case OP_DEPTH_COPY: v->depth_copy(w); break;
    case OP_RESIZE: if (w[0] && w[1]) v->resize(w[0], w[1], bytes >= 16 ? w[2] : 0, bytes >= 16 ? w[3] : 0); break;
    case OP_TEX_NEED: v->tex_need = w[0]; break;
    case OP_WORLD: v->world_seen = v->world_now = true; break;
    case OP_UI_BEGIN: v->ui_begin(); break;
    case OP_DRAW: case OP_DRAW_INDEXED: case OP_DRAW_UP: case OP_DRAW_INDEXED_UP: v->draw(op, w, bytes); break;
    default: break;
    }
}

void vk_present(Vk* v) { v->present(); }
void vk_overlay(Vk* v, const char* text) { v->ov_text = text ? text : ""; }
void vk_precompile(Vk* v, bool (*tick)()) { v->precompile(tick); }
void vk_settings_recompile(Vk* v, bool (*tick)()) { v->settings_recompile(tick); }
