// GLSL ES 3.00 from the D3D shader translator (gfx_d3dbc.h) -> GLSL ES 3.10 for Vulkan (compiled to SPIR-V by
// glslang in gfx_vk.cpp). Interface of the result:
//   set 0, dynamic uniform buffers (std140): binding 0 `vc[N]` (VS float constants), 1 `pc[N]` (PS), 2 VS int/bool
//          constants (`ivec4 vci[16]` at 0, `int vcb[16]` at 256, 16-byte stride), 3 the PS ones;
//   set 1, combined image samplers: binding R for PS sampler sR, 16 + R for VS sampler vs_sR;
//   specialization constants: 0 u_alpha_func (PS, D3DCMPFUNC; 8 = always: no discard), 1 u_bgra (VS, bit R: attribute R
//          is a D3DCOLOR fetched as RGBA); push constants (PS): float u_alpha_ref at 0, vec2 u_fcs at 8 (vPos scale);
//   varyings: location = index of the name in the pixel shader's `ins` (VS outputs it does not read become globals);
//   gl_Position: y negated, z left in D3D's [0, w] (Vulkan's clip range).
#pragma once
#include <string>
#include <vector>

#include "gfx_d3dbc.h"

// `src`: info.glsl, or d3dbc_link_vs(vs, ps) for a vertex shader; `ps_ins`: the pixel shader's info.ins
// `mediump`: pixel shader: mediump default precision; vertex shader: the outputs the pixel shader reads are mediump
// `drop`: pixel shader gets the blended-fragment drop (gfx_d3dbc.h blend_drop_mode) as specialization constant 2.
std::string vk_glsl(const D3dShaderInfo& info, const std::string& src, const std::vector<std::string>& ps_ins, bool mediump,
                    bool drop = false);

enum { VK_SET_UBO = 0, VK_SET_TEX = 1, VK_BIND_VC = 0, VK_BIND_PC = 1, VK_BIND_VI = 2, VK_BIND_PI = 3, VK_VS_SAMPLER_BASE = 16,
       VK_SAMPLERS = 20, VK_INT_BLOCK_BYTES = 512 };
