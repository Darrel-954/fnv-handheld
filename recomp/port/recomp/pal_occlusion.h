// Occlusion culling from the previous frames' depth (FNV_OCCLUSION, default on in the Linux graphics build).
//
// The PC game culls with the view frustum, fade distances and hand-placed occlusion planes only (its geometry
// occlusion queries, console ToggleOcclusion, are dead code on PC), so everything inside the frustum is drawn even
// behind a wall: ~2/3 of the draws at a Goodsprings wall produced no visible pixel.
//
// Renderer (gfx_gles.cpp): when the main view's depth is complete (its depth-only clear before the first-person pass,
// or Present), a shader reduces the depth buffer to the farthest D3D depth of each 4x4 block, which is read back
// through a PBO without waiting and published here with the frame it belongs to.
// Game thread (fnv_hooks.cpp): BSCullingProcess::Process for the main camera's pass tests each scene-graph object's
// world bounding sphere, projected with the camera of that frame, against the map: an object whose nearest point is
// behind the farthest depth everywhere in its screen rectangle is skipped with its whole subtree. Off-screen there,
// close to the camera, or no recent map: drawn. Cost: an object coming out from behind an occluder can appear a
// frame or two late.
#pragma once
#include <atomic>
#include <stdint.h>

struct PalHiZ
{
    static const uint32_t kMaxW = 160, kMaxH = 120;
    std::atomic<uint32_t> seq{0};    // odd while the renderer writes (seqlock)
    uint32_t frame = 0, w = 0, h = 0;
    float z[kMaxW * kMaxH];          // farthest D3D depth (0 near .. 1 far) per 4x4 block, top row first
};
extern PalHiZ g_pal_hiz;             // fnv_hooks.cpp
extern bool g_pal_occlusion;         // FNV_OCCLUSION (fnv_hooks.cpp)

// Water pixels in the main view (gfx_vk.cpp, 2027-01-01; Fallout 3's reflection gate, fo3_hooks.cpp FNV_WATER_QUERY):
// occlusion queries around the water surface draws (OP_CREATE_SHADER flag 0x100) into the main view's colour target,
// summed per frame and published when the frame's fence is waited on (2 frames late). g_pal_water_frame = the frame
// (renderer serial, ~g_present_count) measured, 0 = never (the GLES backend, or no main view seen yet).
extern std::atomic<uint32_t> g_pal_water_frame, g_pal_water_samples, g_pal_water_draws;   // pal_d3d9.cpp

// Fallout 3 screen-space water reflection (gfx_vk.cpp, FNV_WATER_SSR; 2027-01-01): the main camera's world-to-clip matrix
// per frame (fo3_hooks.cpp occ::begin; clip = M * (x, y, z, 1), rows m[0..3] .. m[12..15], D3D depth 0..1) in a ring by
// frame number (= the renderer's serial), and the water height last seen visible (the IsWaterNodeVisible hook)
struct PalCamRec { std::atomic<uint32_t> frame{0}; float m[16]; };
extern PalCamRec g_pal_cam[16];                  // pal_d3d9.cpp
extern std::atomic<float> g_pal_water_h;         // pal_d3d9.cpp; 0 = none seen
