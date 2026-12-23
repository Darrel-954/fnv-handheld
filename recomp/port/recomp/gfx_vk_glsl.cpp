// see gfx_vk_glsl.h
#include "gfx_vk_glsl.h"

#include <stdlib.h>
#include <string.h>

namespace {
bool starts(const std::string& s, const char* p) { return s.compare(0, strlen(p), p) == 0; }
}  // namespace

std::string vk_glsl(const D3dShaderInfo& info, const std::string& src, const std::vector<std::string>& ps_ins, bool mediump,
                    bool drop)
{
    const bool vs = info.stage == 0;
    drop = drop && !vs && src.find("frag_1") == std::string::npos;   // one colour output only
    auto loc_of = [&](const std::string& name) -> int {
        for (size_t i = 0; i < ps_ins.size(); ++i) if (ps_ins[i] == name) return (int)i;
        return -1;
    };
    std::string out;
    out.reserve(src.size() + 512);
    bool int_block = false;
    size_t a = 0;
    while (a < src.size())
    {
        size_t b = src.find('\n', a);
        if (b == std::string::npos) b = src.size();
        std::string l = src.substr(a, b - a);
        a = b + 1;
        if (l == "#version 300 es") { out += "#version 310 es\n"; continue; }
        if (l == "precision highp float;")
        {
            out += !vs && mediump ? "precision mediump float;\n" : "precision highp float;\n";
            continue;
        }
        if (l == "precision highp int;")
        {
            out += l + "\n";
            // specialization constants (per pipeline: the alpha-test discard compiles out when the test is off) and the
            // alpha reference as a push constant
            if (vs) out += "layout(constant_id = 1) const int u_bgra = 0;\n";
            else out += "layout(constant_id = 0) const int u_alpha_func = 8;\nlayout(push_constant) uniform Push { highp float u_alpha_ref; highp vec2 u_fcs; };\n";
            if (drop) out += "layout(constant_id = 2) const int u_drop = 0;\n";
            continue;
        }
        if (l == "uniform int u_bgra;" || l == "uniform int u_alpha_func;" || l == "uniform float u_alpha_ref;" ||
            l == "uniform highp vec2 u_fcs;") continue;   // u_fcs (vPos scale, native interface): in the push block
        if (starts(l, "uniform vec4 vc[") || starts(l, "uniform vec4 pc["))
        {
            // uniform vec4 vc[N];
            std::string decl = l.substr(13);                            // vc[N];
            out += std::string("layout(std140, set = 0, binding = ") + (vs ? "0" : "1") + ") uniform " + (vs ? "VConst" : "PConst") +
                   " { highp vec4 " + decl + " };\n";
            continue;
        }
        if (starts(l, "uniform ivec4 vci[") || starts(l, "uniform ivec4 pci[") || starts(l, "uniform int vcb[") ||
            starts(l, "uniform int pcb["))
        {
            if (!int_block)
            {
                const char* p = vs ? "v" : "p";
                out += std::string("layout(std140, set = 0, binding = ") + (vs ? "2" : "3") + ") uniform " + (vs ? "VInt" : "PInt") +
                       " { highp ivec4 " + p + "ci[16]; highp int " + p + "cb[16]; };\n";
                int_block = true;
            }
            continue;
        }
        if (starts(l, "uniform highp sampler"))
        {
            // uniform highp sampler2D s3;   uniform highp samplerCube vs_s1;
            size_t sp = l.rfind(' ');
            std::string name = l.substr(sp + 1, l.size() - sp - 2);
            int reg = starts(name, "vs_s") ? VK_VS_SAMPLER_BASE + atoi(name.c_str() + 4) : atoi(name.c_str() + 1);
            out += "layout(set = 1, binding = " + std::to_string(reg) + ") " + l + "\n";
            continue;
        }
        if (vs && starts(l, "out vec4 vary_"))
        {
            std::string name = l.substr(9, l.size() - 10);
            int loc = loc_of(name);
            // `mediump` for a vertex shader: its pixel shader reads its inputs at mediump, so the outputs are stored
            // at 16 bits (Mali writes every vertex's outputs to memory between the vertex and the fragment stage)
            if (loc >= 0) out += "layout(location = " + std::to_string(loc) + ") " + (mediump ? "out mediump vec4 " + name + ";" : l) + "\n";
            else out += l.substr(4) + "\n";                         // not read by the pixel shader: a global
            continue;
        }
        if (!vs && starts(l, "in vec4 vary_"))
        {
            std::string name = l.substr(8, l.size() - 9);
            out += "layout(location = " + std::to_string(loc_of(name)) + ") " + l + "\n";
            continue;
        }
        if (vs && l == "uniform highp vec2 u_hpx;")   // Skyrim's half-pixel shift: Vulkan moves the viewport instead
        {
            out += "const highp vec2 u_hpx = vec2(0.0);\n";
            continue;
        }
        if (vs && starts(l, "    gl_Position = vec4("))
        {
            // gl_Position = vec4(P.x, -P.y, P.z * 2.0 - P.w, P.w);  ->  z unchanged
            size_t z = l.find(".z * 2.0 - ");
            size_t e = z == std::string::npos ? z : l.find(',', z);
            if (e != std::string::npos) { out += l.substr(0, z + 2) + l.substr(e) + "\n"; continue; }
        }
        if (drop && l == "    frag_0 = oC0;")
        {
            out += "    if (";
            for (int m = 1; m <= 4; ++m)
                out += std::string(m > 1 ? " || " : "") + "(u_drop == " + std::to_string(m) + " && (" + blend_drop_cond(m) + "))";
            out += ") discard;\n";
        }
        out += l + "\n";
    }
    return out;
}
