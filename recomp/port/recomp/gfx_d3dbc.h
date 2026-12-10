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
    std::string error;              // empty when the translation worked
};

bool d3dbc_translate(const uint32_t* tokens, size_t count, D3dShaderInfo& out);
// The vertex shader's source for linking with `ps`: declares and zeroes the varyings `ps` reads that `vs` lacks.
std::string d3dbc_link_vs(const D3dShaderInfo& vs, const D3dShaderInfo& ps);
// Pixel shader: output alpha 1 (before the alpha test), for drawing the water surface opaque.
void d3dbc_force_opaque(D3dShaderInfo& ps);
