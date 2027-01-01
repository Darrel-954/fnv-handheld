// Direct3D 9 shader bytecode (vs_1_1 .. vs_3_0, ps_2_0 .. ps_3_0) to GLSL ES 3.00, at run time, for the GLES front end
// (host_linux_gfx.cpp). One translation per shader; a program is a VS/PS pair linked by semantic names
// (d3dbc_link_vs adds the outputs a pixel shader reads that the vertex shader does not write).
//
// Conventions of the generated code:
//   - float constants: `uniform vec4 vc[N]` / `pc[N]` (vertex / pixel; N = highest register used + 1, or the whole
//     file with relative addressing); integer constants `vci`/`pci[16]` (ivec4), bool constants `vcb`/`pcb[16]`
//     (int), only if used. The stage prefix keeps the two stages' uniforms apart (same-named uniforms must match);
//     `def`/`defi`/`defb` values are compiled in.
//   - VS attributes: `layout(location = R) in vec4 in_vR` for input register vR; `uniform int u_bgra` has bit R set
//     when that attribute is a D3DCOLOR (BGRA bytes), and the shader swizzles it.
//   - varyings: `vary_<SEMANTIC><index>` (vary_TEXCOORD0, vary_COLOR1, vary_FOG0), all vec4.
//   - gl_Position gets y negated and z mapped from D3D's [0, w] to GL's [-w, w] (see host_linux_gfx.cpp).
//   - PS outputs: `layout(location = i) out vec4 frag_i`; alpha test via `uniform int u_alpha_func` (D3DCMPFUNC) and
//     `uniform float u_alpha_ref` (0..1).
//   - samplers: `uniform samplerXX s<R>` (vertex texture samplers: `vs_s<R>`).
#pragma once
#include <stdint.h>
#include <stddef.h>

#include <string>
#include <vector>

struct D3dShaderInfo
{
    int stage = 0;                  // 0 vertex, 1 pixel
    int major = 0, minor = 0;
    std::string glsl;
    struct Input { int reg, usage, index; };
    std::vector<Input> inputs;      // VS attributes
    std::vector<std::string> outs;  // VS: varyings written
    std::vector<std::string> ins;   // PS: varyings read
    struct Sampler { int reg, type; };    // type: 2 2D, 3 cube, 4 volume
    std::vector<Sampler> samplers;
    int const_count = 0;            // float constant registers the uniform array holds
    bool uses_int = false, uses_bool = false;
    bool needs_highp = false;       // PS: takes the length of (interpolated position - constant), e.g. water's eye
                                    // distance; fp16 (mediump) overflows past ~256 units, so keep it highp
    int highp_rule = 0;             // PS: which wants_highp rule flagged it: 1 position difference (2026-12-10), 2 only
                                    // dot/nrm on an interpolated input (2026-12-20 seam fix); 0 none
    uint32_t hash = 0;              // FNV-1a of the bytecode (stable across runs; FNV_HIGHP_FORCE takes these)
    std::string error;              // empty when the translation worked
};

bool d3dbc_translate(const uint32_t* tokens, size_t count, D3dShaderInfo& out);
// The vertex shader's source for linking with `ps`: declares and zeroes the varyings `ps` reads that `vs` lacks.
std::string d3dbc_link_vs(const D3dShaderInfo& vs, const D3dShaderInfo& ps);
// Pixel shader: output alpha 1 (before the alpha test), for drawing the water surface opaque.
void d3dbc_force_opaque(D3dShaderInfo& ps);
bool d3dbc_water_flat(D3dShaderInfo& ps, int sampler, int creg);
bool d3dbc_sampler_replace(D3dShaderInfo& ps, int sampler, const std::string& rep);
void d3dbc_water_look(D3dShaderInfo& ps, bool ssr);   // Simple water + FNV_WATER_* (gfx_d3dbc.cpp)   // FNV_WATER_SIMPLE (gfx_d3dbc.cpp)

// Blended-fragment drop (FNV_BLEND_DROP=1; after NVForever's "blended fragments that draw nothing"): a blended draw
// that writes no depth and no stencil leaves the frame exactly as it was where its source term is exactly 0, so the
// pixel shader may discard there. The rule depends on the blend state (D3DBLEND / D3DBLENDOP values):
//   1  SRCALPHA / INVSRCALPHA (or BOTHSRCALPHA), and SRCALPHA / ONE with alpha written: alpha == 0
//   2  SRCALPHA / ONE, alpha not written: alpha == 0 or rgb == 0
//   3  ONE / ONE, alpha not written: rgb == 0
//   4  ONE / ONE, alpha written: rgba == 0
// Only ADD and REVSUBTRACT (dst kept when the source term is 0); no separate alpha blend; 0 = no drop.
inline int blend_drop_mode(bool blend, bool zwrite, bool stencil, bool sep_alpha, uint32_t src, uint32_t dst, uint32_t op,
                           uint32_t mask)
{
    if (!blend || zwrite || stencil || sep_alpha || !(mask & 15) || (op != 1 && op != 3)) return 0;
    const bool aw = (mask & 8) != 0;
    if ((src == 5 && dst == 6) || src == 12) return 1;
    if (dst == 2 && src == 5) return aw ? 1 : 2;
    if (dst == 2 && src == 2) return aw ? 4 : 3;
    return 0;
}
// The GLSL condition for a rule, on the pixel shader's colour output oC0.
inline const char* blend_drop_cond(int mode)
{
    switch (mode)
    {
    case 1: return "oC0.a == 0.0";
    case 2: return "oC0.a == 0.0 || all(equal(oC0.rgb, vec3(0.0)))";
    case 3: return "all(equal(oC0.rgb, vec3(0.0)))";
    case 4: return "all(equal(oC0, vec4(0.0)))";
    }
    return "false";
}
