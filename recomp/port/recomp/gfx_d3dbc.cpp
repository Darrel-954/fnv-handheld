// D3D9 shader bytecode -> GLSL ES 3.00 (gfx_d3dbc.h). Token format: the D3D9 DDK's "Direct3D shader codes"
// (instruction tokens, destination/source parameter tokens, relative addressing tokens, dcl/def/comment tokens).
#include "gfx_d3dbc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <map>
#include <set>

namespace {

enum RegType
{
    R_TEMP = 0, R_INPUT = 1, R_CONST = 2, R_ADDR = 3 /* VS a0; PS: t# */, R_RASTOUT = 4, R_ATTROUT = 5,
    R_TEXCRDOUT = 6 /* SM3: o# */, R_CONSTINT = 7, R_COLOROUT = 8, R_DEPTHOUT = 9, R_SAMPLER = 10, R_CONST2 = 11,
    R_CONST3 = 12, R_CONST4 = 13, R_CONSTBOOL = 14, R_LOOP = 15, R_TEMPFLOAT16 = 16, R_MISCTYPE = 17, R_LABEL = 18,
    R_PREDICATE = 19,
};

const char* kUsage[] = {"POSITION", "BLENDWEIGHT", "BLENDINDICES", "NORMAL", "PSIZE", "TEXCOORD", "TANGENT",
                        "BINORMAL", "TESSFACTOR", "POSITIONT", "COLOR", "FOG", "DEPTH", "SAMPLE"};

struct Param
{
    uint32_t tok = 0;
    bool rel = false;
    uint32_t rel_tok = 0;           // SM2+: the relative-address register (a0 or aL) and its component
    int type() const { return (int)(((tok >> 28) & 7) | ((tok >> 8) & 0x18)); }
    int num() const { return (int)(tok & 0x7ff); }
};

struct Ins
{
    uint32_t op = 0, ctl = 0;       // opcode, opcode-specific control (bits 16..23)
    std::vector<Param> p;
    std::vector<uint32_t> imm;      // def/defi/defb values
    uint32_t dcl = 0;               // dcl: the usage/sampler-type token
};

struct Tr
{
    D3dShaderInfo& out;
    bool vs;
    int major, minor;
    std::vector<Ins> code;
    std::string err;
    // declarations
    std::map<int, int> temps, inputs, addr_or_tex, outputs_sm3, colorout;
    std::map<int, std::pair<int, int>> in_sem;      // input reg -> usage, index (VS attributes; SM3 PS inputs)
    std::map<int, std::pair<int, int>> out_sem;     // SM3 VS output reg -> usage, index
    std::map<int, int> sampler_type;
    std::map<int, std::string> defs;                 // c# compiled in
    std::map<int, std::string> defis;                // i#
    std::map<int, std::string> defbs;                // b#
    int max_const = -1;
    bool rel_const = false, uses_int = false, uses_bool = false;
    bool uses_loop = false, uses_vpos = false, uses_vface = false;
    std::set<int> rast_written, attr_written, texout_written;   // SM1/2 VS outputs: oPos/oFog/oPts, oD#, oT#
    bool depth_written = false;
    int max_label = -1;

    Tr(D3dShaderInfo& o, bool v, int ma, int mi) : out(o), vs(v), major(ma), minor(mi) {}

    void fail(const std::string& m) { if (err.empty()) err = m; }

    // ---- parsing ------------------------------------------------------------------------------------------------
    bool parse(const uint32_t* t, size_t n)
    {
        size_t i = 1;
        while (i < n)
        {
            uint32_t tok = t[i];
            uint32_t op = tok & 0xffff;
            if (op == 0xffff) break;                                   // end
            if (op == 0xfffe) { i += 1 + ((tok >> 16) & 0x7fff); continue; }   // comment
            size_t len;
            if (major >= 2) len = (tok >> 24) & 0xf;
            else if (op == 81) len = 5;                                // SM1 def
            else
            {
                len = 0;
                while (i + 1 + len < n && (t[i + 1 + len] & 0x80000000u)) ++len;
            }
            if (i + 1 + len > n) { fail("truncated instruction"); return false; }
            Ins ins;
            ins.op = op;
            ins.ctl = (tok >> 16) & 0xff;
            const uint32_t* a = t + i + 1;
            if (op == 31)                                              // dcl: usage token, destination
            {
                ins.dcl = a[0];
                Param p; p.tok = a[1];
                ins.p.push_back(p);
            }
            else if (op == 81 || op == 47 || op == 48)                  // def, defb, defi: destination, values
            {
                Param p; p.tok = a[0];
                ins.p.push_back(p);
                for (size_t k = 1; k < len; ++k) ins.imm.push_back(a[k]);
            }
            else
            {
                for (size_t k = 0; k < len; ++k)
                {
                    Param p; p.tok = a[k];
                    if (p.tok & 0x2000)
                    {
                        p.rel = true;
                        if (major >= 2 && k + 1 < len) p.rel_tok = a[++k];
                    }
                    ins.p.push_back(p);
                }
            }
            code.push_back(ins);
            i += 1 + len;
        }
        return err.empty();
    }

    // ---- registers ----------------------------------------------------------------------------------------------
    void note_reg(const Param& p, bool dst)
    {
        int ty = p.type(), n = p.num();
        switch (ty)
        {
        case R_TEMP: temps[n] = 1; break;
        case R_INPUT: inputs[n] = 1; break;
        case R_CONST:
            if (p.rel) rel_const = true;
            if (n > max_const) max_const = n;
            break;
        case R_ADDR: addr_or_tex[n] = 1; break;
        case R_CONSTINT: uses_int = true; break;
        case R_CONSTBOOL: uses_bool = true; break;
        case R_LOOP: uses_loop = true; break;
        case R_MISCTYPE: if (n == 0) uses_vpos = true; else uses_vface = true; break;
        case R_RASTOUT: if (dst) rast_written.insert(n); break;
        case R_ATTROUT: if (dst) attr_written.insert(n); break;
        case R_TEXCRDOUT: if (dst) { if (major >= 3) outputs_sm3[n] = 1; else texout_written.insert(n); } break;
        case R_COLOROUT: colorout[n] = 1; break;
        case R_DEPTHOUT: depth_written = true; break;
        case R_LABEL: if (n > max_label) max_label = n; break;
        case R_SAMPLER: if (!sampler_type.count(n)) sampler_type[n] = 2; break;
        default: break;
        }
        if (p.rel && major >= 2 && p.rel_tok)
        {
            Param r; r.tok = p.rel_tok;
            if (r.type() == R_LOOP) uses_loop = true;
            else if (r.type() == R_ADDR) addr_or_tex[r.num()] = 1;
        }
    }

    std::string fmtf(uint32_t bits)
    {
        float f;
        memcpy(&f, &bits, 4);
        char b[48];
        if (f != f) return "0.0";                                       // NaN: not expressible as a literal
        if (f > 3.0e38f) return "3.0e38";
        if (f < -3.0e38f) return "-3.0e38";
        snprintf(b, sizeof b, "%.9g", f);
        std::string s = b;
        if (s.find_first_of(".e") == std::string::npos) s += ".0";
        return s;
    }

    std::string addr_expr(const Param& p)
    {
        // SM1: a0.x implied; SM2+: the relative token names a0 (component) or aL
        if (major < 2) return "a0.x";
        Param r; r.tok = p.rel_tok;
        if (r.type() == R_LOOP) return "aL";
        int comp = (p.rel_tok >> 16) & 3;
        return std::string("a0.") + "xyzw"[comp];
    }

    // the register as a vec4 expression, `offset` registers further on (matrix instructions)
    std::string reg(const Param& p, int offset = 0)
    {
        int ty = p.type(), n = p.num() + offset;
        char b[96];
        switch (ty)
        {
        case R_TEMP: snprintf(b, sizeof b, "r%d", n); return b;
        case R_INPUT: snprintf(b, sizeof b, "v%d", n); return b;
        case R_CONST:
            if (p.rel)
            {
                snprintf(b, sizeof b, "%s[clamp(%s + %d, 0, %d)]", vs ? "vc" : "pc", addr_expr(p).c_str(), n, out.const_count - 1);
                return b;
            }
            if (defs.count(n)) return defs[n];
            snprintf(b, sizeof b, "%s[%d]", vs ? "vc" : "pc", n);
            return b;
        case R_ADDR: snprintf(b, sizeof b, vs ? "vec4(a%d)" : "t%d", n); return b;
        case R_CONSTINT:
            if (defis.count(n)) return "vec4(" + defis[n] + ")";
            snprintf(b, sizeof b, "vec4(%s[%d])", vs ? "vci" : "pci", n);
            return b;
        case R_CONSTBOOL: snprintf(b, sizeof b, "vec4(float(%s[%d]))", vs ? "vcb" : "pcb", n); return b;
        case R_LOOP: return "vec4(float(aL))";
        case R_MISCTYPE: return n == 0 ? "vPos" : "vFace";
        case R_TEXCRDOUT: snprintf(b, sizeof b, major >= 3 ? "o%d" : "oT%d", n); return b;
        case R_ATTROUT: snprintf(b, sizeof b, "oD%d", n); return b;
        case R_RASTOUT: return n == 0 ? "oPos" : n == 1 ? "oFog" : "oPts";
        case R_COLOROUT: snprintf(b, sizeof b, "oC%d", n); return b;
        case R_DEPTHOUT: return "oDepth";
        case R_PREDICATE: fail("predicate register"); return "vec4(0.0)";
        default:
            snprintf(b, sizeof b, "register type %d", ty);
            fail(b);
            return "vec4(0.0)";
        }
    }

    static std::string swz_str(uint32_t sw)
    {
        std::string s;
        for (int i = 0; i < 4; ++i) s += "xyzw"[(sw >> (2 * i)) & 3];
        return s;
    }

    std::string src(const Param& p, int offset = 0)
    {
        std::string r = reg(p, offset);
        uint32_t sw = (p.tok >> 16) & 0xff;
        if (sw != 0xe4) r = "(" + r + ")." + swz_str(sw);
        int mod = (p.tok >> 24) & 0xf;
        switch (mod)
        {
        case 0: return r;
        case 1: return "(-" + r + ")";
        case 2: return "(" + r + " - 0.5)";
        case 3: return "(0.5 - " + r + ")";
        case 4: return "(" + r + " * 2.0 - 1.0)";
        case 5: return "(1.0 - " + r + " * 2.0)";
        case 6: return "(1.0 - " + r + ")";
        case 7: return "(" + r + " * 2.0)";
        case 8: return "(" + r + " * -2.0)";
        case 9: return "(" + r + " / (" + r + ").zzzz)";
        case 10: return "(" + r + " / (" + r + ").wwww)";
        case 11: return "abs(" + r + ")";
        case 12: return "(-abs(" + r + "))";
        default: fail("source modifier not"); return r;
        }
    }

    std::string mask_str(const Param& d)
    {
        uint32_t m = (d.tok >> 16) & 0xf;
        std::string s;
        for (int i = 0; i < 4; ++i) if (m & (1u << i)) s += "xyzw"[i];
        return s.empty() ? "xyzw" : s;
    }

    // ---- code generation ------------------------------------------------------------------------------------------
    std::string body;
    int indent = 1;
    int loop_depth = 0;

    void line(const std::string& s)
    {
        body.append(indent * 4, ' ');
        body += s;
        body += '\n';
    }

    void assign(const Param& d, const std::string& expr)
    {
        std::string m = mask_str(d);
        std::string e = "(" + expr + ")";
        if ((d.tok >> 20) & 1) e = "clamp(" + e + ", 0.0, 1.0)";
        int ty = d.type();
        if (vs && ty == R_ADDR)                                       // a0 (integer)
        {
            line("a" + std::to_string(d.num()) + "." + m + " = ivec4(" + e + ")." + m + ";");
            return;
        }
        std::string dst = reg(d);
        if (ty == R_RASTOUT && d.num() >= 1) { line(dst + ".x = " + e + ".x;"); return; }   // oFog, oPts: scalars
        if (ty == R_DEPTHOUT) { line(dst + ".x = " + e + ".x;"); return; }
        line(dst + "." + m + " = " + e + "." + m + ";");
    }

    static const char* cmp_op(uint32_t c)
    {
        switch (c) { case 1: return ">"; case 2: return "=="; case 3: return ">="; case 4: return "<"; case 5: return "!=";
                     case 6: return "<="; default: return "=="; }
    }

    std::string sampler_name(int n) { return (vs ? "vs_s" : "s") + std::to_string(n); }

    std::string tex_coord(int n, const std::string& s)
    {
        int ty = sampler_type.count(n) ? sampler_type[n] : 2;
        return ty == 2 ? "(" + s + ").xy" : "(" + s + ").xyz";
    }

    bool gen(const Ins& in)
    {
        auto S = [&](int k) { return k < (int)in.p.size() ? src(in.p[k]) : std::string("vec4(0.0)"); };
        auto need = [&](size_t k) { if (in.p.size() < k) { fail("missing operands for opcode " + std::to_string(in.op)); return false; } return true; };
        switch (in.op)
        {
        case 0: return true;                                                       // nop
        case 1: if (!need(2)) return false;                                        // mov (to a0 in vs_1_1: floor)
            if (vs && in.p[0].type() == R_ADDR) assign(in.p[0], "floor(" + S(1) + ")");
            else assign(in.p[0], S(1));
            return true;
        case 2: if (!need(3)) return false; assign(in.p[0], S(1) + " + " + S(2)); return true;
        case 3: if (!need(3)) return false; assign(in.p[0], S(1) + " - " + S(2)); return true;
        case 4: if (!need(4)) return false; assign(in.p[0], S(1) + " * " + S(2) + " + " + S(3)); return true;
        case 5: if (!need(3)) return false; assign(in.p[0], S(1) + " * " + S(2)); return true;
        case 6: if (!need(2)) return false; assign(in.p[0], "vec4(1.0 / " + S(1) + ".x)"); return true;
        case 7: if (!need(2)) return false; assign(in.p[0], "vec4(inversesqrt(abs(" + S(1) + ".x)))"); return true;
        case 8: if (!need(3)) return false; assign(in.p[0], "vec4(dot(" + S(1) + ".xyz, " + S(2) + ".xyz))"); return true;
        case 9: if (!need(3)) return false; assign(in.p[0], "vec4(dot(" + S(1) + ", " + S(2) + "))"); return true;
        case 10: if (!need(3)) return false; assign(in.p[0], "min(" + S(1) + ", " + S(2) + ")"); return true;
        case 11: if (!need(3)) return false; assign(in.p[0], "max(" + S(1) + ", " + S(2) + ")"); return true;
        case 12: if (!need(3)) return false; assign(in.p[0], "vec4(lessThan(" + S(1) + ", " + S(2) + "))"); return true;
        case 13: if (!need(3)) return false; assign(in.p[0], "vec4(greaterThanEqual(" + S(1) + ", " + S(2) + "))"); return true;
        case 14: if (!need(2)) return false; assign(in.p[0], "vec4(exp2(" + S(1) + ".x))"); return true;
        case 15: if (!need(2)) return false; assign(in.p[0], "vec4(log2(abs(" + S(1) + ".x)))"); return true;
        case 78: if (!need(2)) return false;                                       // expp
            assign(in.p[0], "vec4(exp2(floor(" + S(1) + ".x)), fract(" + S(1) + ".x), exp2(" + S(1) + ".x), 1.0)");
            return true;
        case 79: if (!need(2)) return false; assign(in.p[0], "vec4(log2(abs(" + S(1) + ".x)))"); return true;   // logp
        case 16: if (!need(2)) return false;                                       // lit
        {
            std::string s = S(1);
            assign(in.p[0], "vec4(1.0, max(" + s + ".x, 0.0), (" + s + ".x > 0.0) ? pow(max(" + s + ".y, 0.0), clamp(" + s +
                                ".w, -127.9961, 127.9961)) : 0.0, 1.0)");
            return true;
        }
        case 17: if (!need(3)) return false;                                       // dst
            assign(in.p[0], "vec4(1.0, " + S(1) + ".y * " + S(2) + ".y, " + S(1) + ".z, " + S(2) + ".w)");
            return true;
        case 18: if (!need(4)) return false; assign(in.p[0], "mix(" + S(3) + ", " + S(2) + ", " + S(1) + ")"); return true;
        case 19: if (!need(2)) return false; assign(in.p[0], "fract(" + S(1) + ")"); return true;
        case 20: case 21: case 22: case 23: case 24:                               // m4x4 m4x3 m3x4 m3x3 m3x2
        {
            if (!need(3)) return false;
            int rows = in.op == 20 ? 4 : in.op == 21 ? 3 : in.op == 22 ? 4 : in.op == 23 ? 3 : 2;
            bool four = in.op == 20 || in.op == 21;
            std::string a = S(1), e = "vec4(";
            for (int k = 0; k < 4; ++k)
            {
                if (k) e += ", ";
                if (k < rows)
                {
                    std::string m = src(in.p[2], k);
                    e += four ? "dot(" + a + ", " + m + ")" : "dot(" + a + ".xyz, " + m + ".xyz)";
                }
                else e += "0.0";
            }
            assign(in.p[0], e + ")");
            return true;
        }
        case 32: if (!need(3)) return false; assign(in.p[0], "vec4(pow(abs(" + S(1) + ".x), " + S(2) + ".x))"); return true;
        case 33: if (!need(3)) return false; assign(in.p[0], "vec4(cross(" + S(1) + ".xyz, " + S(2) + ".xyz), 0.0)"); return true;
        case 34: if (!need(2)) return false; assign(in.p[0], "sign(" + S(1) + ")"); return true;
        case 35: if (!need(2)) return false; assign(in.p[0], "abs(" + S(1) + ")"); return true;
        case 36: if (!need(2)) return false;                                       // nrm
            assign(in.p[0], S(1) + " * inversesqrt(max(dot(" + S(1) + ".xyz, " + S(1) + ".xyz), 1e-37))");
            return true;
        case 37: if (!need(2)) return false;                                       // sincos
            assign(in.p[0], "vec4(cos(" + S(1) + ".x), sin(" + S(1) + ".x), 0.0, 0.0)");
            return true;
        case 46: if (!need(2)) return false; assign(in.p[0], "floor(" + S(1) + " + 0.5)"); return true;   // mova
        case 88: if (!need(4)) return false;                                       // cmp
            assign(in.p[0], "mix(" + S(3) + ", " + S(2) + ", greaterThanEqual(" + S(1) + ", vec4(0.0)))");
            return true;
        case 80: if (!need(4)) return false;                                       // cnd
            assign(in.p[0], "mix(" + S(3) + ", " + S(2) + ", greaterThan(" + S(1) + ", vec4(0.5)))");
            return true;
        case 90: if (!need(4)) return false;                                       // dp2add
            assign(in.p[0], "vec4(dot(" + S(1) + ".xy, " + S(2) + ".xy) + " + S(3) + ".x)");
            return true;
        case 91: if (!need(2)) return false; assign(in.p[0], "dFdx(" + S(1) + ")"); return true;
        case 92: if (!need(2)) return false; assign(in.p[0], "dFdy(" + S(1) + ")"); return true;
        case 65:                                                                   // texkill
        {
            if (!need(1)) return false;
            std::string m = mask_str(in.p[0]);
            std::string r = reg(in.p[0]);
            if (m.size() == 1) line("if ((" + r + ")." + m + " < 0.0) discard;");
            else line("if (any(lessThan((" + r + ")." + m + ", vec" + std::to_string(m.size()) + "(0.0)))) discard;");
            return true;
        }
        case 66:                                                                   // texld / texldp / texldb
        {
            if (major < 2) { fail("ps_1_x tex"); return false; }
            if (!need(3)) return false;
            int sn = in.p[2].num();
            std::string s = S(1), name = sampler_name(sn);
            int ty = sampler_type.count(sn) ? sampler_type[sn] : 2;
            std::string coord = tex_coord(sn, s);
            std::string e;
            // FNV_TEX_BIAS=<mips> (pixel shaders): sample that many mip levels smaller (less memory traffic per pixel,
            // blurrier textures); unset/0 leaves the shader source as it was (program cache keys unchanged)
            static const std::string bias = [] {
                const char* e = getenv("FNV_TEX_BIAS");
                float b = e ? (float)atof(e) : 0.f;
                if (!(b > 0.f)) return std::string();
                char buf[32]; snprintf(buf, sizeof buf, ", %.3f", b); return std::string(buf);
            }();
            if (in.ctl == 1)                                                       // projected
                e = ty == 2 ? "texture(" + name + ", (" + s + ").xy / (" + s + ").w" + bias + ")" : "texture(" + name + ", (" + s + ").xyz / (" + s + ").w" + bias + ")";
            else if (in.ctl == 2) e = "texture(" + name + ", " + coord + ", (" + s + ").w)";
            else e = (vs ? "textureLod(" + name + ", " + coord + ", 0.0)" : "texture(" + name + ", " + coord + bias + ")");
            uint32_t sw = (in.p[2].tok >> 16) & 0xff;
            if (sw != 0xe4) e = "(" + e + ")." + swz_str(sw);
            assign(in.p[0], e);
            return true;
        }
        case 95:                                                                   // texldl
        {
            if (!need(3)) return false;
            int sn = in.p[2].num();
            std::string s = S(1);
            assign(in.p[0], "textureLod(" + sampler_name(sn) + ", " + tex_coord(sn, s) + ", (" + s + ").w)");
            return true;
        }
        case 93:                                                                   // texldd
        {
            if (!need(5)) return false;
            int sn = in.p[2].num();
            int ty = sampler_type.count(sn) ? sampler_type[sn] : 2;
            std::string c = ty == 2 ? ".xy" : ".xyz";
            assign(in.p[0], "textureGrad(" + sampler_name(sn) + ", " + tex_coord(sn, S(1)) + ", " + S(3) + c + ", " + S(4) + c + ")");
            return true;
        }
        case 40:                                                                   // if b#
            if (!need(1)) return false;
            line("if (" + bool_expr(in.p[0]) + ") {");
            ++indent;
            return true;
        case 41: if (!need(2)) return false;                                       // ifc
            line("if (" + S(0) + ".x " + cmp_op(in.ctl) + " " + S(1) + ".x) {");
            ++indent;
            return true;
        case 42: --indent; line("} else {"); ++indent; return true;
        case 43: --indent; line("}"); return true;
        case 38:                                                                   // rep i#
        {
            if (!need(1)) return false;
            std::string k = "rep" + std::to_string(loop_depth++);
            // a defi count is written as a literal, without the 255 guard: the Mali blob (g29p1) then unrolls the
            // loop itself; with `k < ivec4(2, 0, 0, 0).x && k < 255` it does not (Skyrim's p401 specular lighting:
            // 9.05 -> 8.11 ms per 640x480 pass on the H700, 2026-12-30). Counts from the c-buffer keep the guard.
            static const bool guard = getenv("FNV_REP_GUARD") && atoi(getenv("FNV_REP_GUARD"));   // diagnosis: the old form
            if (defis.count(in.p[0].num()) && !guard)
            {
                int n = 0;
                sscanf(defis[in.p[0].num()].c_str(), "ivec4(%d", &n);
                n = n < 0 ? 0 : n > 255 ? 255 : n;
                line("for (int " + k + " = 0; " + k + " < " + std::to_string(n) + "; ++" + k + ") {");
                ++indent;
                return true;
            }
            std::string cnt = int_reg(in.p[0]) + ".x";
            line("for (int " + k + " = 0; " + k + " < " + cnt + " && " + k + " < 255; ++" + k + ") {");
            ++indent;
            return true;
        }
        case 39: --indent; --loop_depth; line("}"); return true;
        case 27:                                                                   // loop aL, i#
        {
            if (!need(2)) return false;
            std::string k = "rep" + std::to_string(loop_depth++);
            std::string i = int_reg(in.p[1]);
            line("aL = " + i + ".y;");
            line("for (int " + k + " = 0; " + k + " < " + i + ".x && " + k + " < 255; ++" + k + ", aL += " + i + ".z) {");
            ++indent;
            return true;
        }
        case 29: --indent; --loop_depth; line("}"); return true;
        case 44: line("break;"); return true;
        case 45: if (!need(2)) return false;                                       // breakc
            line("if (" + S(0) + ".x " + cmp_op(in.ctl) + " " + S(1) + ".x) break;");
            return true;
        case 25: if (!need(1)) return false; line("sub" + std::to_string(in.p[0].num()) + "();"); return true;
        case 26: if (!need(2)) return false;
            line("if (" + bool_expr(in.p[1]) + ") sub" + std::to_string(in.p[0].num()) + "();");
            return true;
        case 31: case 81: case 47: case 48: return true;                           // handled in the prepass
        default:
            fail("opcode " + std::to_string(in.op));
            return false;
        }
    }

    std::string bool_expr(const Param& p)
    {
        if (p.type() == R_CONSTBOOL)
        {
            if (defbs.count(p.num())) return defbs[p.num()];
            return std::string("(") + (vs ? "vcb[" : "pcb[") + std::to_string(p.num()) + "] != 0)";
        }
        fail("predicate condition");
        return "false";
    }
    std::string int_reg(const Param& p)
    {
        if (defis.count(p.num())) return defis[p.num()];
        uses_int = true;
        return std::string(vs ? "vci[" : "pci[") + std::to_string(p.num()) + "]";
    }

    // PS precision: true when an interpolated input combined with a uniform (not def) constant by add/sub/mad (a
    // position minus the eye or a light) reaches a dot product or nrm, directly or through mov/add/sub/mul/mad. Such
    // squared distances exceed fp16's 65504 at ~256 units (the water's pale circle at Lake Mead under mediump).
    // Straight-line approximation: control flow is ignored, temps are tracked per register, not per component.
    // rule 1: position differences only (2026-12-10); rule 2 adds dot/nrm directly on an interpolated input and inputs
    // scaled or copied before the difference (2026-12-20, the water disc seam); rule 3 is rule 2 limited to squaring:
    // nrm of an input (or a temp copied/scaled from one), or a dot product with the same input on both sides. A dot
    // of an input with another vector (a unit normal . the interpolated light direction) cannot overflow.
    bool wants_highp(int rule = 2) const
    {
        std::set<int> pos;                                            // temps holding a position difference
        std::set<int> in_derived;                                     // temps derived from an interpolated input
        auto is_in = [&](const Param& p) { return p.type() == R_INPUT || p.type() == R_ADDR; };
        auto is_uc = [&](const Param& p) { return p.type() == R_CONST && (p.rel || !defs.count(p.num())); };
        auto is_pos = [&](const Param& p) { return p.type() == R_TEMP && pos.count(p.num()); };
        auto is_in_derived = [&](const Param& p) { return p.type() == R_TEMP && in_derived.count(p.num()); };
        for (const Ins& in : code)
        {
            if (in.p.empty()) continue;
            const uint32_t op = in.op;
            if (op == 8 || op == 9 || op == 90 || op == 36)          // dp3 dp4 dp2add nrm
            {
                if (rule == 3)
                {
                    auto big = [&](const Param& q) { return is_pos(q) || is_in(q) || is_in_derived(q); };
                    if (op == 36 && in.p.size() > 1 && big(in.p[1])) return true;
                    if (op != 36 && in.p.size() > 2 && big(in.p[1]) && in.p[1].type() == in.p[2].type() &&
                        in.p[1].num() == in.p[2].num()) return true;
                }
                for (size_t k = 1; k < in.p.size(); ++k)
                    if (is_pos(in.p[k]) || (rule == 2 && is_in(in.p[k]))) return true;   // a position may arrive as the input itself
            }
            if (op == 31 || op == 81 || op == 47 || op == 48) continue;
            const Param& d = in.p[0];
            if (d.type() != R_TEMP) continue;
            bool src_in = false, src_uc = false, src_pos = false, src_derived = false;
            for (size_t k = 1; k < in.p.size(); ++k)
            {
                src_in |= is_in(in.p[k]);
                src_uc |= is_uc(in.p[k]);
                src_pos |= is_pos(in.p[k]);
                src_derived |= is_in_derived(in.p[k]);
            }
            const bool arith = op == 2 || op == 3 || op == 4;         // add sub mad
            const bool carry = op == 1 || arith || op == 5;           // mov, add/sub/mad, mul
            // an interpolated position scaled (mul) or copied first, then differenced against a uniform constant
            if (rule >= 2 && (op == 1 || op == 5) && (src_in || src_derived)) in_derived.insert(d.num());   // 2 and 3
            if ((arith && (src_in || src_derived) && src_uc) || (carry && src_pos)) pos.insert(d.num());
            else if (!(d.tok & 0x000f0000) || (d.tok & 0x000f0000) == 0x000f0000)
            {                                                         // full write
                pos.erase(d.num());
                if (!((op == 1 || op == 5) && (src_in || src_derived))) in_derived.erase(d.num());
            }
        }
        return false;
    }

    // ---- whole shader --------------------------------------------------------------------------------------------
    bool run()
    {
        // prepass: declarations, constants, register use
        for (Ins& in : code)
        {
            if (in.op == 31)
            {
                const Param& d = in.p[0];
                int ty = d.type(), n = d.num();
                int usage = in.dcl & 0x1f, uidx = (in.dcl >> 16) & 0xf;
                if (ty == R_SAMPLER) sampler_type[n] = (in.dcl >> 27) & 0xf;
                else if (ty == R_INPUT) { in_sem[n] = {usage, uidx}; inputs[n] = 1; }
                else if (ty == R_TEXCRDOUT && major >= 3) { out_sem[n] = {usage, uidx}; outputs_sm3[n] = 1; }
                else if (ty == R_ADDR && !vs) addr_or_tex[n] = 1;
                else if (ty == R_MISCTYPE) { if (n == 0) uses_vpos = true; else uses_vface = true; }
                continue;
            }
            if (in.op == 81 && in.imm.size() >= 4)
            {
                defs[in.p[0].num()] = "vec4(" + fmtf(in.imm[0]) + ", " + fmtf(in.imm[1]) + ", " + fmtf(in.imm[2]) + ", " + fmtf(in.imm[3]) + ")";
                continue;
            }
            if (in.op == 48 && in.imm.size() >= 4)
            {
                char b[96];
                snprintf(b, sizeof b, "ivec4(%d, %d, %d, %d)", (int)in.imm[0], (int)in.imm[1], (int)in.imm[2], (int)in.imm[3]);
                defis[in.p[0].num()] = b;
                continue;
            }
            if (in.op == 47 && in.imm.size() >= 1)
            {
                defbs[in.p[0].num()] = in.imm[0] ? "true" : "false";
                continue;
            }
            bool has_dst = !(in.op == 40 || in.op == 41 || in.op == 42 || in.op == 43 || in.op == 38 || in.op == 39 || in.op == 27 ||
                             in.op == 29 || in.op == 44 || in.op == 45 || in.op == 25 || in.op == 26 || in.op == 28 || in.op == 30 ||
                             in.op == 0);
            for (size_t k = 0; k < in.p.size(); ++k) note_reg(in.p[k], has_dst && k == 0);
        }
        if (!vs)
        {
            // FNV_HIGHP_RULE (default 2): the highest rule applied; FNV_HIGHP_FORCE=<hash>,...: these PS highp regardless
            // FNV_HIGHP_RULE: 3 (default) = rules 1 and 3; 2 = rules 1 and 2 (the 2026-12-20 rule, which includes 3);
            // 1 = rule 1 only (brings the water disc seam back). Rule 3 fixes the seam (clone, Save 130: the culprit is
            // SLS2090/2158/2159/NOLIGHTWF or SLS2140, eye-distance shaders) and leaves the common lit surface shaders
            // (SLS2000-2003, 2082: only dot products of unit vectors) mediump: H700 Strip 14.65 -> 15.17 fps (+3.5%).
            static const int use = getenv("FNV_HIGHP_RULE") ? atoi(getenv("FNV_HIGHP_RULE")) : 3;
            static const char* force = getenv("FNV_HIGHP_FORCE");
            out.highp_rule = wants_highp(1) ? 1 : wants_highp(3) ? 3 : wants_highp(2) ? 2 : 0;
            out.needs_highp = out.highp_rule == 1 || (out.highp_rule == 3 && use >= 2) || (out.highp_rule == 2 && use == 2);
            if (force)
            {
                char hx[16];
                snprintf(hx, sizeof hx, "%08x", out.hash);
                if (strstr(force, hx)) out.needs_highp = true;
            }
        }
        out.const_count = rel_const ? (vs ? 256 : 224) : max_const + 1;
        if (out.const_count < 0) out.const_count = 0;

        // body: main until the first top-level ret, then labelled subroutines
        std::string main_body, subs, protos;
        bool in_sub = false;
        int depth = 0;
        for (const Ins& in : code)
        {
            if (in.op == 30)                                                       // label
            {
                if (in_sub) { --indent; line("}"); subs += body; body.clear(); }
                else { main_body = body; body.clear(); }
                in_sub = true;
                std::string name = "sub" + std::to_string(in.p.empty() ? 0 : in.p[0].num());
                protos += "void " + name + "();\n";
                indent = 0;
                line("void " + name + "() {");
                indent = 1;
                depth = 0;
                continue;
            }
            if (in.op == 28)                                                       // ret
            {
                if (depth == 0)
                {
                    if (in_sub) { --indent; line("}"); subs += body; body.clear(); in_sub = false; indent = 1; }
                    continue;
                }
                line("return;");
                continue;
            }
            if (in.op == 40 || in.op == 41 || in.op == 38 || in.op == 27) ++depth;
            if (in.op == 43 || in.op == 39 || in.op == 29) --depth;
            if (!gen(in)) break;
        }
        if (in_sub) { --indent; line("}"); subs += body; body.clear(); }
        else if (main_body.empty()) main_body = body;
        else main_body += body;
        if (!err.empty()) return false;

        // declarations
        std::string h = "#version 300 es\nprecision highp float;\nprecision highp int;\n";
        const char* pre_ = vs ? "v" : "p";
        if (out.const_count) h += std::string("uniform vec4 ") + pre_ + "c[" + std::to_string(out.const_count) + "];\n";
        if (uses_int) h += std::string("uniform ivec4 ") + pre_ + "ci[16];\n";
        if (uses_bool) h += std::string("uniform int ") + pre_ + "cb[16];\n";
        for (auto& kv : sampler_type)
        {
            const char* t = kv.second == 3 ? "samplerCube" : kv.second == 4 ? "sampler3D" : "sampler2D";
            h += std::string("uniform highp ") + t + " " + sampler_name(kv.first) + ";\n";
            out.samplers.push_back({kv.first, kv.second});
        }
        std::string g, locals;                                                     // globals; shader_main's locals
        // working registers: locals of shader_main when there are no subroutines (they would need globals)
        std::string& regs = subs.empty() ? locals : g;
        for (auto& kv : temps) regs += std::string(subs.empty() ? "    " : "") + "vec4 r" + std::to_string(kv.first) + " = vec4(0.0);\n";
        if (uses_loop) regs += std::string(subs.empty() ? "    " : "") + "int aL = 0;\n";
        std::string pre, post;
        if (vs)
        {
            h += "uniform int u_bgra;\n";
            for (auto& kv : inputs)
            {
                int r = kv.first;
                std::string n = std::to_string(r);
                h += "layout(location = " + n + ") in vec4 in_v" + n + ";\n";
                g += "vec4 v" + n + ";\n";
                pre += "    v" + n + " = ((u_bgra >> " + n + ") & 1) != 0 ? in_v" + n + ".zyxw : in_v" + n + ";\n";
                auto it = in_sem.find(r);
                out.inputs.push_back({r, it != in_sem.end() ? it->second.first : 0, it != in_sem.end() ? it->second.second : r});
            }
            for (auto& kv : addr_or_tex) regs += std::string(subs.empty() ? "    " : "") + "ivec4 a" + std::to_string(kv.first) + " = ivec4(0);\n";
            std::string pos = "oPos";
            if (major >= 3)
            {
                pos.clear();
                for (auto& kv : outputs_sm3)
                {
                    std::string n = std::to_string(kv.first);
                    g += "vec4 o" + n + " = vec4(0.0);\n";
                    auto it = out_sem.find(kv.first);
                    int usage = it != out_sem.end() ? it->second.first : 5, idx = it != out_sem.end() ? it->second.second : kv.first;
                    if (usage == 0 && idx == 0 && pos.empty()) { pos = "o" + n; continue; }
                    if (usage == 4) { post += "    gl_PointSize = o" + n + ".x;\n"; continue; }
                    std::string v = std::string("vary_") + (usage < 14 ? kUsage[usage] : "UNKNOWN") + std::to_string(idx);
                    h += "out vec4 " + v + ";\n";
                    post += "    " + v + " = o" + n + ";\n";
                    out.outs.push_back(v);
                }
                if (pos.empty()) { g += "vec4 oPos = vec4(0.0, 0.0, 0.0, 1.0);\n"; pos = "oPos"; }
            }
            else
            {
                g += "vec4 oPos = vec4(0.0, 0.0, 0.0, 1.0);\nvec4 oFog = vec4(0.0);\nvec4 oPts = vec4(1.0);\n";
                for (int n : attr_written)
                {
                    std::string s = std::to_string(n);
                    g += "vec4 oD" + s + " = vec4(0.0);\n";
                    h += "out vec4 vary_COLOR" + s + ";\n";
                    post += "    vary_COLOR" + s + " = clamp(oD" + s + ", 0.0, 1.0);\n";
                    out.outs.push_back("vary_COLOR" + s);
                }
                for (int n : texout_written)
                {
                    std::string s = std::to_string(n);
                    g += "vec4 oT" + s + " = vec4(0.0);\n";
                    h += "out vec4 vary_TEXCOORD" + s + ";\n";
                    post += "    vary_TEXCOORD" + s + " = oT" + s + ";\n";
                    out.outs.push_back("vary_TEXCOORD" + s);
                }
                if (rast_written.count(1))
                {
                    h += "out vec4 vary_FOG0;\n";
                    post += "    vary_FOG0 = vec4(oFog.x);\n";
                    out.outs.push_back("vary_FOG0");
                }
                if (rast_written.count(2)) post += "    gl_PointSize = oPts.x;\n";
            }
#ifdef FNV_GAME_TES5
            // D3D9 samples pixels at integer coordinates, GL/Vulkan at half-integers: shift by half a pixel of the
            // viewport (u_hpx = 1/width, 1/height; Wine's posFixup). Without it Skyrim's full-screen passes missed their
            // last row and column, and the 2x2 -> 1x1 luminance step wrote nothing: the tone map exposed to black.
            // Skyrim only for now (New Vegas and Fallout 3 are tuned without it).
            h += "uniform highp vec2 u_hpx;\n";
            post += "    gl_Position = vec4(" + pos + ".x + " + pos + ".w * u_hpx.x, -" + pos + ".y + " + pos + ".w * u_hpx.y, " + pos +
                    ".z * 2.0 - " + pos + ".w, " + pos + ".w);\n";
#else
            post += "    gl_Position = vec4(" + pos + ".x, -" + pos + ".y, " + pos + ".z * 2.0 - " + pos + ".w, " + pos + ".w);\n";
#endif
            h += "//@LINK_OUTS\n";
            post += "//@LINK_ASSIGN\n";
        }
        else
        {
            h += "uniform int u_alpha_func;\nuniform float u_alpha_ref;\n";
            auto add_in = [&](const std::string& var, const std::string& vary) {
                h += "in vec4 " + vary + ";\n";
                g += "vec4 " + var + ";\n";
                pre += "    " + var + " = " + vary + ";\n";
                out.ins.push_back(vary);
            };
            if (major >= 3)
            {
                for (auto& kv : inputs)
                {
                    auto it = in_sem.find(kv.first);
                    int usage = it != in_sem.end() ? it->second.first : 5, idx = it != in_sem.end() ? it->second.second : kv.first;
                    add_in("v" + std::to_string(kv.first), std::string("vary_") + (usage < 14 ? kUsage[usage] : "UNKNOWN") + std::to_string(idx));
                }
            }
            else
            {
                for (auto& kv : inputs) add_in("v" + std::to_string(kv.first), "vary_COLOR" + std::to_string(kv.first));
                for (auto& kv : addr_or_tex) add_in("t" + std::to_string(kv.first), "vary_TEXCOORD" + std::to_string(kv.first));
            }
            if (uses_vpos) { h += "uniform highp vec2 u_fcs;\n"; g += "vec4 vPos;\n"; pre += "    vPos = vec4(gl_FragCoord.xy * u_fcs - 0.5, 0.0, 1.0);\n"; }
            if (uses_vface) { g += "vec4 vFace;\n"; pre += "    vFace = vec4(gl_FrontFacing ? 1.0 : -1.0);\n"; }
            if (colorout.empty()) colorout[0] = 1;
            for (auto& kv : colorout)
            {
                std::string n = std::to_string(kv.first);
                g += "vec4 oC" + n + " = vec4(0.0);\n";
                h += "layout(location = " + n + ") out vec4 frag_" + n + ";\n";
            }
            if (depth_written) g += "vec4 oDepth = vec4(0.0);\n";
            post += "    float at = oC0.a;\n";
            post += "    bool pass = u_alpha_func == 2 ? at < u_alpha_ref : u_alpha_func == 3 ? abs(at - u_alpha_ref) < 0.002 :"
                    " u_alpha_func == 4 ? at <= u_alpha_ref : u_alpha_func == 5 ? at > u_alpha_ref : u_alpha_func == 6 ?"
                    " abs(at - u_alpha_ref) >= 0.002 : u_alpha_func == 7 ? at >= u_alpha_ref : u_alpha_func != 1;\n";
            post += "    if (!pass) discard;\n";
            for (auto& kv : colorout) post += "    frag_" + std::to_string(kv.first) + " = oC" + std::to_string(kv.first) + ";\n";
            if (depth_written) post += "    gl_FragDepth = clamp(oDepth.x, 0.0, 1.0);\n";
        }
        out.glsl = h + g + protos + "void shader_main() {\n" + locals + main_body + "}\n" + subs + "void main() {\n" + pre +
                   "    shader_main();\n" + post + "}\n";
        out.uses_int = uses_int;
        out.uses_bool = uses_bool;
        return true;
    }
};

}  // namespace

bool d3dbc_translate(const uint32_t* t, size_t n, D3dShaderInfo& out)
{
    out = D3dShaderInfo();
    if (n < 2) { out.error = "empty"; return false; }
    uint32_t v = t[0];
    bool vs = (v >> 16) == 0xfffe;
    if (!vs && (v >> 16) != 0xffff) { out.error = "not a shader"; return false; }
    out.stage = vs ? 0 : 1;
    out.major = (v >> 8) & 0xff;
    out.minor = v & 0xff;
    if (!vs && out.major < 2) { out.error = "ps_1_x"; return false; }
    uint32_t hh = 2166136261u;
    for (size_t i = 0; i < n; ++i) { hh ^= t[i]; hh *= 16777619u; }
    out.hash = hh;
    Tr tr(out, vs, out.major, out.minor);
    if (!tr.parse(t, n) || !tr.run())
    {
        out.error = tr.err.empty() ? "translation failed" : tr.err;
        out.glsl.clear();
        return false;
    }
    return true;
}

std::string d3dbc_link_vs(const D3dShaderInfo& vs, const D3dShaderInfo& ps)
{
    std::string decl, assign;
    for (const std::string& v : ps.ins)
    {
        bool have = false;
        for (const std::string& o : vs.outs) have |= o == v;
        if (have) continue;
        decl += "out vec4 " + v + ";\n";
        assign += "    " + v + " = vec4(0.0);\n";
    }
    std::string s = vs.glsl;
    // Image-space fullscreen quads shift their quad by half a destination texel (vc[0] * (-2, 2) + v0): in D3D9
    // texture coordinates are measured from texel centres, so that shift puts fragment-centre UVs on source texel
    // centres. In OpenGL UV 0 is the texel corner and fragment centres already sample at (i + 0.5) / size, so the
    // shift samples half a destination texel right/down in every IS pass and each pass's output lands up-left of
    // the scene (compounding through the bloom chain: the halo ghosts up-left of its source). Drop the shift:
    // the quad then covers the viewport exactly and sampling is centre-aligned, as on the PC.
    static const char kShift[] = "oPos.xy = (r0 * (-vec4(2.0, -2.0, 0.0, 0.0)) + v0).xy;";
    size_t sh = s.find(kShift);
    if (sh != std::string::npos) s.replace(sh, sizeof kShift - 1, "oPos.xy = (v0).xy;");
    static const char kOuts[] = "//@LINK_OUTS\n", kAssign[] = "//@LINK_ASSIGN\n";
    size_t a = s.find(kOuts);
    if (a != std::string::npos) s.replace(a, sizeof kOuts - 1, decl);
    size_t b = s.find(kAssign);
    if (b != std::string::npos) s.replace(b, sizeof kAssign - 1, assign);
    return s;
}

// FNV_WATER_SIMPLE (2027-01-01, user: "just use a simple opaque water shader"): the water surface pixel shader's
// reflection map reads (sampler s0, ReflectionMap in the CTAB) become its FogColor constant (c10): the surface keeps
// its colours, waves, sun glint and fog and "reflects" a flat sky; the reflection pass itself is skipped (fo3_hooks.cpp)
bool d3dbc_sampler_replace(D3dShaderInfo& ps, int sampler, const std::string& rep);
bool d3dbc_water_flat(D3dShaderInfo& ps, int sampler, int creg)
{
    return d3dbc_sampler_replace(ps, sampler, "pc[" + std::to_string(creg) + "]");
}
// every read of sampler s<n> in a pixel shader becomes the expression rep (FNV_WATER_FLATNORMAL: the water's NoiseMap
// s2 -> a flat normal, vec4(0.5, 0.5, 1.0, 1.0))
bool d3dbc_sampler_replace(D3dShaderInfo& ps, int sampler, const std::string& rep)
{
    if (ps.stage != 1) return false;
    const std::string key = "texture(s" + std::to_string(sampler) + ",";
    bool any = false;
    for (size_t a = ps.glsl.find(key); a != std::string::npos; a = ps.glsl.find(key, a + rep.size()))
    {
        size_t b = a + 8; int depth = 1;          // just past "texture("
        while (b < ps.glsl.size() && depth) { if (ps.glsl[b] == '(') ++depth; else if (ps.glsl[b] == ')') --depth; ++b; }
        if (depth) break;
        ps.glsl.replace(a, b - a, rep);
        any = true;
    }
    return any;
}
// Simple water (port.ini water=simple, Fallout 3's default since 2027-01-01; pal_simple_water()) and the FNV_WATER_*
// switches it bundles. Called on water surface pixel shaders after d3dbc_force_opaque. Each FNV_WATER_* variable set in
// the environment wins over the Simple water value; unset and Simple water off: nothing changes.
//   FNV_WATER_FLATNORMAL=1      NoiseMap (s2, wave normals) -> a flat normal                 (simple: off, user: ripples "perfect")
//   FNV_WATER_SKY=r,g,b         ReflectionMap (s0) -> that colour                            (simple: 0.45,0.60,0.75)
//   FNV_WATER_DEEP=x[,y]        DepthMap (s4) -> (x, y, y, 1): .x scales the reflection term, .y shallow vs deep
//                               (with refractions off s4 holds a leftover image of the riverbed) (simple: 0.5,1.0)
//   FNV_WATER_ALPHA=a           the output alpha instead of 1.0                              (simple: 0.8)
//   FNV_WATER_BRIGHT=k          the output colour scaled by k                                 (simple: 1)
//   FNV_WATER_BLUE=1 (+ _MIX, _SHALLOW_DEEP, _BLUE_SHALLOW/_DEEP/_REFL): the water type's colours pushed to blues
bool d3dbc_sampler_replace(D3dShaderInfo& ps, int sampler, const std::string& rep);
bool pal_simple_water();   // pal_d3d9.cpp
void d3dbc_water_look(D3dShaderInfo& ps, bool ssr)
{
    if (ps.stage != 1) return;
    const bool simple = pal_simple_water();
    auto env = [](const char* n) { return getenv(n); };
    auto val = [&](const char* n, const char* def) -> const char* { const char* e = env(n); return e ? e : simple ? def : nullptr; };
    std::string& g = ps.glsl;
    if (const char* e = val("FNV_WATER_FLATNORMAL", "0")) if (atoi(e)) d3dbc_sampler_replace(ps, 2, "vec4(0.5, 0.5, 1.0, 1.0)");
    if (const char* e = val("FNV_WATER_SKY", "0.45,0.60,0.75"))
    {
        float r, gg, b;
        if (sscanf(e, "%f,%f,%f", &r, &gg, &b) == 3)
        {
            char t[400];
            if (ssr)   // FNV_WATER_SSR (gfx_vk.cpp): the screen-space reflection at this pixel (1/4 size), the sky colour where empty
                snprintf(t, sizeof t, "vec4(mix(vec3(%.3f, %.3f, %.3f), texture(s0, gl_FragCoord.xy / (vec2(textureSize(s0, 0)) * 4.0)).rgb, "
                                      "texture(s0, gl_FragCoord.xy / (vec2(textureSize(s0, 0)) * 4.0)).a), 1.0)", r, gg, b);
            else snprintf(t, sizeof t, "vec4(%.3f, %.3f, %.3f, 1.0)", r, gg, b);
            d3dbc_sampler_replace(ps, 0, t);
        }
    }
    if (const char* e = val("FNV_WATER_DEEP", "0.5,1.0"))
    {
        float x = 0, y = 0;
        int n = sscanf(e, "%f,%f", &x, &y);
        if (n == 1) y = x;
        if (n >= 1 && (x > 0.f || y > 0.f)) { char t[64]; snprintf(t, sizeof t, "vec4(%.3f, %.3f, %.3f, 1.0)", x, y, y); d3dbc_sampler_replace(ps, 4, t); }
    }
    if (env("FNV_WATER_BLUE") && atoi(env("FNV_WATER_BLUE")))
    {
        auto col = [&](const char* n, const char* def) {
            const char* e = env(n); float r, gg, b;
            if (!e || sscanf(e, "%f,%f,%f", &r, &gg, &b) != 3) sscanf(def, "%f,%f,%f", &r, &gg, &b);
            char t[96]; snprintf(t, sizeof t, "vec4(%.3f, %.3f, %.3f, 1.0)", r, gg, b); return std::string(t);
        };
        const std::string rep[3] = {col("FNV_WATER_BLUE_SHALLOW", "0.22,0.38,0.50"), col("FNV_WATER_BLUE_DEEP", "0.10,0.22,0.36"),
                                    col("FNV_WATER_BLUE_REFL", "0.50,0.64,0.78")};
        const float m = env("FNV_WATER_BLUE_MIX") ? (float)atof(env("FNV_WATER_BLUE_MIX")) : 1.f;
        const float sd = env("FNV_WATER_SHALLOW_DEEP") ? (float)atof(env("FNV_WATER_SHALLOW_DEEP")) : 0.f;
        char ms[32], sds[32]; snprintf(ms, sizeof ms, "%.3f", m); snprintf(sds, sizeof sds, "%.3f", sd);
        std::string ex[3];
        for (int k = 0; k < 3; ++k) ex[k] = "mix(pc[" + std::to_string(2 + k) + "], " + rep[k] + ", " + ms + ")";
        ex[0] = "mix(" + ex[0] + ", " + ex[1] + ", " + sds + ")";
        for (int k = 0; k < 3; ++k)                        // placeholders first: the expressions contain pc[2..4] themselves
        {
            const std::string key = "pc[" + std::to_string(2 + k) + "]", ph = "@WATERC" + std::to_string(k) + "@";
            for (size_t a = g.find(key); a != std::string::npos; a = g.find(key, a + ph.size())) g.replace(a, key.size(), ph);
        }
        for (int k = 0; k < 3; ++k)
        {
            const std::string ph = "@WATERC" + std::to_string(k) + "@";
            for (size_t a = g.find(ph); a != std::string::npos; a = g.find(ph, a + ex[k].size())) g.replace(a, ph.size(), "(" + ex[k] + ")");
        }
    }
    const char* eb = val("FNV_WATER_BRIGHT", nullptr);
    const char* ea = val("FNV_WATER_ALPHA", "0.8");
    if (eb || ea)
    {
        const std::string key = "    oC0.a = 1.0;\n";   // d3dbc_force_opaque's line
        const size_t at = g.find(key);
        char t[96]; snprintf(t, sizeof t, "    oC0.rgb *= %.3f;\n    oC0.a = %.3f;\n", eb ? (float)atof(eb) : 1.f, ea ? (float)atof(ea) : 1.f);
        if (at != std::string::npos) g.replace(at, key.size(), t);
    }
}
void d3dbc_force_opaque(D3dShaderInfo& ps)
{
    const std::string at = "    float at = oC0.a;\n";
    size_t a = ps.glsl.find(at);
    if (ps.stage == 1 && a != std::string::npos) ps.glsl.insert(a, "    oC0.a = 1.0;\n");
}
