// Tradução do microcódigo da Xenos para GLSL. Formato das instruções (R400 / Adreno A2xx):
//   - controle (CF): 48 bits, duas a cada 3 palavras, opcode nos bits 44-47; o programa de controle vai da
//     palavra 0 até o primeiro endereço de exec;
//   - fetch e ALU: 96 bits (3 palavras), endereçadas em unidades de 3 palavras. A sequência de um exec diz,
//     2 bits por instrução, se é fetch (bit 0) ou ALU.
// Swizzles de ALU são relativos (componente i lê ((s >> 2i) + i) & 3); os de fetch são absolutos.
#include "xenos_shader.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <set>

namespace xenos
{
    namespace
    {
        uint32_t Bits(uint64_t v, int lo, int n) { return uint32_t((v >> lo) & ((1ull << n) - 1)); }

        const char XYZW[] = "xyzw";

        // instrução de ALU
        struct Alu
        {
            uint32_t w0, w1, w2;
            uint32_t VectorDest() const { return Bits(w0, 0, 6); }
            bool AbsConstants() const { return Bits(w0, 7, 1); }
            uint32_t ScalarDest() const { return Bits(w0, 8, 6); }
            bool Export() const { return Bits(w0, 15, 1); }
            uint32_t VectorMask() const { return Bits(w0, 16, 4); }
            uint32_t ScalarMask() const { return Bits(w0, 20, 4); }
            bool VectorClamp() const { return Bits(w0, 24, 1); }
            bool ScalarClamp() const { return Bits(w0, 25, 1); }
            uint32_t ScalarOp() const { return Bits(w0, 26, 6); }
            uint32_t Swizzle(int i) const { return Bits(w1, 16 - 8 * i, 8); }   // i = 0, 1, 2 -> src1, src2, src3
            bool Negate(int i) const { return Bits(w1, 26 - i, 1); }
            bool PredCondition() const { return Bits(w1, 27, 1); }
            bool Predicated() const { return Bits(w1, 28, 1); }
            bool AddressAbsolute() const { return Bits(w1, 29, 1); }
            bool ConstRelative(int slot) const { return Bits(w1, 31 - slot, 1); }   // slot 0 = bit 31, 1 = bit 30
            uint32_t Register(int i) const { return Bits(w2, 16 - 8 * i, 8); }
            uint32_t VectorOp() const { return Bits(w2, 24, 5); }
            bool IsTemp(int i) const { return Bits(w2, 31 - i, 1); }
        };

        struct Translator
        {
            const uint32_t* words;
            uint32_t count;
            bool pixel;
            Shader out;
            std::string code;
            std::set<uint32_t> outputs;   // interpoladores escritos (vértice)
            uint32_t maxRegister = 0;
            uint32_t lastFullFetch = ~0u;  // índice em out.fetches do último vfetch completo (para os "mini")
            bool conditional = false;      // há saltos ou trechos que podem não executar

            void Fail(const std::string& why)
            {
                if (out.error.empty())
                    out.error = why;
            }

            void Line(const std::string& s) { code += "    " + s + "\n"; }

            std::string Reg(uint32_t index)
            {
                maxRegister = std::max(maxRegister, index);
                return "r" + std::to_string(index);   // variáveis soltas: um vetor r[N] vai para a memória em alguns drivers
            }

            // ---- ALU ----
            // constante: qual dos dois "slots" de constante a fonte usa (o primeiro operando constante usa o 0)
            std::string SourceBase(const Alu& a, int i)
            {
                uint32_t reg = a.Register(i);
                std::string base;
                if (a.IsTemp(i))
                {
                    if (reg & 0x40)
                        Fail("registro com endereçamento relativo (aL)");
                    base = Reg(reg & 0x3F);
                    if (reg & 0x80)
                        base = "abs(" + base + ")";
                }
                else
                {
                    int slot = 0;
                    for (int k = 0; k < i; k++)
                        if (!a.IsTemp(k))
                            slot = 1;
                    std::string index = std::to_string(reg);
                    // relativo: ao registrador de endereço a0 (address_absolute) ou ao contador de laço aL
                    if (a.ConstRelative(slot))
                    {
                        if (a.AddressAbsolute())
                            index = "clamp(" + index + " + addr, 0, 255)";
                        else
                            Fail("constante relativa ao contador de laço (aL)");
                    }
                    base = std::string(pixel ? "PC" : "VC") + "[" + index + "]";
                    if (a.AbsConstants())
                        base = "abs(" + base + ")";
                }
                if (a.Negate(i))
                    base = "(-" + base + ")";
                return base;
            }

            std::string VectorSource(const Alu& a, int i)
            {
                uint32_t s = a.Swizzle(i);
                std::string sw;
                for (int c = 0; c < 4; c++)
                    sw += XYZW[(Bits(s, 2 * c, 2) + c) & 3];
                std::string base = SourceBase(a, i);
                return sw == "xyzw" ? base : base + "." + sw;
            }

            // operandos escalares saem de src3: "a" = componente do slot w, "b" = componente do slot x
            void ScalarSources(const Alu& a, std::string& sa, std::string& sb)
            {
                uint32_t s = a.Swizzle(2);
                std::string base = SourceBase(a, 2);
                sa = base + "." + XYZW[(Bits(s, 6, 2) + 3) & 3];
                sb = base + "." + XYZW[Bits(s, 0, 2)];
            }

            static std::string Mask(uint32_t m)
            {
                std::string s;
                for (int c = 0; c < 4; c++)
                    if (m >> c & 1)
                        s += XYZW[c];
                return s;
            }

            std::string ExportName(uint32_t d)
            {
                if (!pixel)
                {
                    if (d == 62)
                        return "opos";
                    if (d == 63)
                        return "opts";
                    if (d < Interpolators)
                    {
                        outputs.insert(d);
                        return "v" + std::to_string(d);
                    }
                    Fail("exportação de vértice " + std::to_string(d));
                    return "odummy";
                }
                if (d == 0)
                    return "color0";
                if (d == 61)
                {
                    out.writesDepth = true;
                    return "odepth";
                }
                return "odummy";   // render targets 1-3 ainda não usados
            }

            void EmitAlu(const Alu& a)
            {
                uint32_t vop = a.VectorOp(), sop = a.ScalarOp();
                uint32_t vmask = a.VectorMask(), smask = a.ScalarMask();
                bool exportData = a.Export();

                std::string pre = "{";
                conditional |= a.Predicated();
                if (a.Predicated())
                    pre = std::string("if (") + (a.PredCondition() ? "p" : "!p") + ") {";
                Line(pre);

                // ---- operação vetorial ----
                static const int VecArgs[] = { 2, 2, 2, 2, 2, 2, 2, 2, 1, 1, 1, 3, 3, 3, 3, 2, 2, 3, 2, 1, 2, 2, 2, 2, 2, 2, 2, 2, 2, 1 };
                bool vectorUsed = vmask != 0 || (vop >= 20 && vop <= 27) || vop == 29;
                if (vectorUsed)
                {
                    int n = vop < 30 ? VecArgs[vop] : 0;
                    if (n >= 1)
                        Line("    vec4 va = " + VectorSource(a, 0) + ";");
                    if (n >= 2)
                        Line("    vec4 vb = " + VectorSource(a, 1) + ";");
                    if (n >= 3)
                        Line("    vec4 vc = " + VectorSource(a, 2) + ";");
                    std::string e;
                    switch (vop)
                    {
                    case 0: e = "va + vb"; break;
                    case 1: e = "va * vb"; break;
                    case 2: e = "max(va, vb)"; break;
                    case 3: e = "min(va, vb)"; break;
                    case 4: e = "vec4(equal(va, vb))"; break;
                    case 5: e = "vec4(greaterThan(va, vb))"; break;
                    case 6: e = "vec4(greaterThanEqual(va, vb))"; break;
                    case 7: e = "vec4(notEqual(va, vb))"; break;
                    case 8: e = "fract(va)"; break;
                    case 9: e = "trunc(va)"; break;
                    case 10: e = "floor(va)"; break;
                    case 11: e = "va * vb + vc"; break;
                    case 12: e = "mix(vc, vb, equal(va, vec4(0.0)))"; break;
                    case 13: e = "mix(vc, vb, greaterThanEqual(va, vec4(0.0)))"; break;
                    case 14: e = "mix(vc, vb, greaterThan(va, vec4(0.0)))"; break;
                    case 15: e = "vec4(dot(va, vb))"; break;
                    case 16: e = "vec4(dot(va.xyz, vb.xyz))"; break;
                    case 17: e = "vec4(va.x * vb.x + va.y * vb.y + vc.x)"; break;
                    case 19: e = "vec4(max(max(va.x, va.y), max(va.z, va.w)))"; break;
                    case 20: Line("    p = va.w == 0.0 && vb.w == 0.0;"); e = "vec4(va.x == 0.0 && vb.x == 0.0 ? 0.0 : va.x + 1.0)"; break;
                    case 21: Line("    p = va.w != 0.0 && vb.w == 0.0;"); e = "vec4(va.x != 0.0 && vb.x == 0.0 ? 0.0 : va.x + 1.0)"; break;
                    case 22: Line("    p = va.w > 0.0 && vb.w == 0.0;"); e = "vec4(va.x > 0.0 && vb.x == 0.0 ? 0.0 : va.x + 1.0)"; break;
                    case 23: Line("    p = va.w >= 0.0 && vb.w == 0.0;"); e = "vec4(va.x >= 0.0 && vb.x == 0.0 ? 0.0 : va.x + 1.0)"; break;
                    case 24: case 25: case 26: case 27:
                    {
                        static const char* Cmp[] = { "equal", "greaterThan", "greaterThanEqual", "notEqual" };
                        std::string c = std::string("any(") + Cmp[vop - 24] + "(va, vb))";
                        if (pixel)
                            Line("    if (" + c + ") discard;");
                        out.kills = true;
                        e = "vec4(" + c + " ? 1.0 : 0.0)";
                        break;
                    }
                    case 28: e = "vec4(1.0, va.y * vb.y, va.z, vb.w)"; break;
                    case 29: Line("    addr = int(clamp(floor(va.w + 0.5), -256.0, 255.0));"); e = "vec4(0.0)"; break;
                    default:
                        Fail("operação vetorial " + std::to_string(vop));
                        e = "vec4(0.0)";
                    }
                    if (a.VectorClamp())
                        e = "clamp(" + e + ", 0.0, 1.0)";
                    Line("    vec4 vr = " + e + ";");
                }

                // ---- operação escalar ----
                bool scalarUsed = sop != 50 || smask != 0;
                if (scalarUsed)
                {
                    std::string sa, sb;
                    if (sop >= 42 && sop <= 47)
                    {
                        // constante (src3) vezes/mais/menos um registro temporário codificado no swizzle e no opcode
                        uint32_t s = a.Swizzle(2);
                        uint32_t reg = (sop & 1) | (s & 0x3C) | (uint32_t(a.IsTemp(2)) << 1);
                        std::string c = std::string(pixel ? "PC" : "VC") + "[" + std::to_string(a.Register(2)) + "]";
                        if (a.AbsConstants())
                            c = "abs(" + c + ")";
                        if (a.Negate(2))
                            c = "(-" + c + ")";
                        sa = c + "." + XYZW[(Bits(s, 6, 2) + 3) & 3];
                        sb = Reg(reg) + "." + XYZW[Bits(s, 0, 2)];
                    }
                    else
                    {
                        ScalarSources(a, sa, sb);
                    }
                    Line("    float sa = " + sa + ", sb = " + sb + ";");
                    std::string e;
                    switch (sop)
                    {
                    case 0: e = "sa + sb"; break;
                    case 1: e = "sa + ps"; break;
                    case 2: e = "sa * sb"; break;
                    case 3: e = "sa * ps"; break;
                    case 4: e = "(ps == -3.402823e38 || isinf(ps) || isinf(sb) || sb <= 0.0) ? -3.402823e38 : sa * ps"; break;
                    case 5: e = "max(sa, sb)"; break;
                    case 6: e = "min(sa, sb)"; break;
                    case 7: e = "sa == 0.0 ? 1.0 : 0.0"; break;
                    case 8: e = "sa > 0.0 ? 1.0 : 0.0"; break;
                    case 9: e = "sa >= 0.0 ? 1.0 : 0.0"; break;
                    case 10: e = "sa != 0.0 ? 1.0 : 0.0"; break;
                    case 11: e = "fract(sa)"; break;
                    case 12: e = "trunc(sa)"; break;
                    case 13: e = "floor(sa)"; break;
                    case 14: e = "exp2(sa)"; break;
                    case 15: e = "sa == 0.0 ? -3.402823e38 : log2(sa)"; break;
                    case 16: e = "log2(sa)"; break;
                    case 17: case 18: e = "clamp(1.0 / sa, -3.402823e38, 3.402823e38)"; break;
                    case 19: e = "1.0 / sa"; break;
                    case 20: case 21: e = "clamp(inversesqrt(sa), -3.402823e38, 3.402823e38)"; break;
                    case 22: e = "inversesqrt(sa)"; break;
                    case 23: Line("    addr = int(clamp(floor(sa + 0.5), -256.0, 255.0));"); e = "max(sa, sb)"; break;
                    case 24: Line("    addr = int(clamp(floor(sa), -256.0, 255.0));"); e = "max(sa, sb)"; break;
                    case 25: e = "sa - sb"; break;
                    case 26: e = "sa - ps"; break;
                    case 27: Line("    p = sa == 0.0;"); e = "p ? 0.0 : 1.0"; break;
                    case 28: Line("    p = sa != 0.0;"); e = "p ? 0.0 : 1.0"; break;
                    case 29: Line("    p = sa > 0.0;"); e = "p ? 0.0 : 1.0"; break;
                    case 30: Line("    p = sa >= 0.0;"); e = "p ? 0.0 : 1.0"; break;
                    case 31: Line("    p = sa == 1.0;"); e = "p ? 0.0 : (sa == 0.0 ? 1.0 : sa)"; break;
                    case 32: Line("    p = sa - 1.0 <= 0.0;"); e = "p ? 0.0 : sa - 1.0"; break;
                    case 33: Line("    p = false;"); e = "3.402823e38"; break;
                    case 34: Line("    p = sa == 0.0;"); e = "sa"; break;
                    case 35: case 36: case 37: case 38: case 39:
                    {
                        static const char* Cmp[] = { "sa == 0.0", "sa > 0.0", "sa >= 0.0", "sa != 0.0", "sa == 1.0" };
                        if (pixel)
                            Line(std::string("    if (") + Cmp[sop - 35] + ") discard;");
                        out.kills = true;
                        e = std::string("(") + Cmp[sop - 35] + ") ? 1.0 : 0.0";
                        break;
                    }
                    case 40: e = "sqrt(sa)"; break;
                    case 42: case 43: e = "sa * sb"; break;
                    case 44: case 45: e = "sa + sb"; break;
                    case 46: case 47: e = "sa - sb"; break;
                    case 48: e = "sin(sa)"; break;
                    case 49: e = "cos(sa)"; break;
                    case 50: e = "ps"; break;
                    default:
                        Fail("operação escalar " + std::to_string(sop));
                        e = "0.0";
                    }
                    if (a.ScalarClamp())
                        e = "clamp(" + e + ", 0.0, 1.0)";
                    Line("    float sr = " + e + ";");
                }

                // ---- escrita ----
                if (exportData)
                {
                    std::string dest = ExportName(a.VectorDest());
                    uint32_t vOnly = vmask & ~smask, sOnly = smask & ~vmask, ones = vmask & smask;
                    if (vectorUsed && vOnly)
                        Line("    " + dest + "." + Mask(vOnly) + " = vr." + Mask(vOnly) + ";");
                    if (scalarUsed && sOnly)
                        Line("    " + dest + "." + Mask(sOnly) + " = vec4(sr)." + Mask(sOnly) + ";");
                    if (ones)
                        Line("    " + dest + "." + Mask(ones) + " = vec4(1.0)." + Mask(ones) + ";");
                }
                else
                {
                    if (vectorUsed && vmask)
                        Line("    " + Reg(a.VectorDest()) + "." + Mask(vmask) + " = vr." + Mask(vmask) + ";");
                    if (scalarUsed && smask)
                        Line("    " + Reg(a.ScalarDest()) + "." + Mask(smask) + " = vec4(sr)." + Mask(smask) + ";");
                }
                if (scalarUsed)
                    Line("    ps = sr;");
                Line("}");
            }

            // ---- fetch ----
            void EmitDestSwizzle(uint32_t dst, uint32_t dsw, const std::string& value)
            {
                for (int c = 0; c < 4; c++)
                {
                    uint32_t sel = Bits(dsw, 3 * c, 3);
                    std::string target = Reg(dst) + "." + XYZW[c];
                    if (sel < 4)
                        Line("    " + target + " = " + value + "." + XYZW[sel] + ";");
                    else if (sel == 4)
                        Line("    " + target + " = 0.0;");
                    else if (sel == 5)
                        Line("    " + target + " = 1.0;");
                }
            }

            void EmitFetch(uint32_t w0, uint32_t w1, uint32_t w2)
            {
                uint32_t op = Bits(w0, 0, 5);
                uint32_t src = Bits(w0, 5, 6), dst = Bits(w0, 12, 6);
                uint32_t dsw = Bits(w1, 0, 12);
                bool predicated = Bits(w1, 31, 1);   // pred_select
                bool cond = Bits(w2, 31, 1);
                conditional |= predicated;
                Line(predicated ? std::string("if (") + (cond ? "p" : "!p") + ") {" : "{");
                if (op == 0)
                {
                    if (pixel)
                        Fail("vfetch no shader de pixel");
                    VertexFetch f;
                    bool mini = Bits(w1, 30, 1);
                    f.slot = Bits(w0, 20, 5) * 3 + Bits(w0, 25, 2);
                    f.stride = Bits(w2, 0, 8);
                    int32_t offset = int32_t(Bits(w2, 8, 23) << 9) >> 9;
                    f.offset = uint32_t(offset);
                    f.format = Bits(w1, 16, 6);
                    f.isSigned = Bits(w1, 12, 1);
                    f.isInteger = Bits(w1, 13, 1);
                    f.expAdjust = int32_t(Bits(w1, 24, 6) << 26) >> 26;
                    if (mini && lastFullFetch != ~0u)
                    {
                        f.slot = out.fetches[lastFullFetch].slot;
                        f.stride = out.fetches[lastFullFetch].stride;
                    }
                    uint32_t index = uint32_t(out.fetches.size());
                    if (!mini)
                        lastFullFetch = index;
                    out.fetches.push_back(f);
                    if (index >= 16)
                        Fail("mais de 16 vfetch");
                    if (VertexComponents(f.format) == 0)
                        Fail("formato de vértice " + std::to_string(f.format));
                    EmitDestSwizzle(dst, dsw, "f" + std::to_string(index));
                }
                else if (op == 1)
                {
                    uint32_t slot = Bits(w0, 20, 5);
                    uint32_t ssw = Bits(w0, 26, 6);
                    bool denorm = Bits(w0, 25, 1);
                    uint32_t dimension = Bits(w2, 14, 2);
                    if (dimension > 1)
                        Fail("textura de dimensão " + std::to_string(dimension));
                    out.textureMask |= 1u << slot;
                    std::string t = "T" + std::to_string(slot);
                    std::string coords = std::string("vec2(") + Reg(src) + "." + XYZW[Bits(ssw, 0, 2)] + ", " + Reg(src) + "." +
                        XYZW[Bits(ssw, 2, 2)] + ")";
                    if (denorm)
                    {
                        out.sizeMask |= 1u << slot;
                        coords = coords + " / S" + std::to_string(slot);
                    }
                    Line("    vec4 tex = texture(" + t + ", " + coords + ");");
                    EmitDestSwizzle(dst, dsw, "tex");
                }
                else
                {
                    Fail("fetch opcode " + std::to_string(op));
                }
                Line("}");
            }

            void EmitExec(uint64_t cf, uint32_t op)
            {
                uint32_t address = Bits(cf, 0, 12), n = Bits(cf, 12, 3), sequence = Bits(cf, 16, 12);
                std::string condition = "!done";
                conditional |= op >= 3;
                if (op == 3 || op == 4 || op == 13 || op == 14)
                {
                    uint32_t b = Bits(cf, 34, 8);
                    bool want = Bits(cf, 42, 1);
                    condition += " && ((B[" + std::to_string(b >> 5) + "] >> " + std::to_string(b & 31) + "u) & 1u) == " +
                        (want ? "1u" : "0u");
                }
                else if (op == 5 || op == 6)
                {
                    condition += std::string(" && ") + (Bits(cf, 42, 1) ? "p" : "!p");
                }
                code += "if (" + condition + ") {\n";
                for (uint32_t k = 0; k < n; k++)
                {
                    uint32_t slot = address + k;
                    if (3 * slot + 2 >= count)
                    {
                        Fail("instrução fora do programa");
                        break;
                    }
                    const uint32_t* w = words + 3 * slot;
                    out.steps.push_back({ (sequence >> (2 * k) & 1) != 0, { w[0], w[1], w[2] } });
                    if (sequence >> (2 * k) & 1)
                        EmitFetch(w[0], w[1], w[2]);
                    else
                        EmitAlu(Alu{ w[0], w[1], w[2] });
                }
                if (op == 2 || op == 4 || op == 6 || op == 14)
                    code += "    done = true;\n";
                code += "}\n";
            }

            // cond_jmp: bits 0-12 destino (índice da instrução de controle), 13 incondicional, 14 pelo predicado;
            // senão pela constante booleana dos bits 34-41; bit 42 o valor exigido
            void EmitJump(uint64_t cf)
            {
                uint32_t target = Bits(cf, 0, 13);
                bool want = Bits(cf, 42, 1);
                std::string condition = "!done";
                if (!Bits(cf, 13, 1))
                {
                    if (Bits(cf, 14, 1))
                        condition += std::string(" && ") + (want ? "p" : "!p");
                    else
                    {
                        uint32_t b = Bits(cf, 34, 8);
                        condition += " && ((B[" + std::to_string(b >> 5) + "] >> " + std::to_string(b & 31) + "u) & 1u) == " +
                            (want ? "1u" : "0u");
                    }
                }
                code += "if (" + condition + ") { pc = " + std::to_string(target) + "; continue; }\n";
            }

            void Run()
            {
                // programa de controle: da palavra 0 até o primeiro endereço de exec
                std::vector<uint64_t> cfs;
                uint32_t firstExec = count / 3;
                for (uint32_t slot = 0; slot < firstExec && 3 * slot + 2 < count; slot++)
                {
                    const uint32_t* w = words + 3 * slot;
                    uint64_t pair[2] = { w[0] | (uint64_t(w[1] & 0xFFFF) << 32), (w[1] >> 16) | (uint64_t(w[2]) << 16) };
                    for (uint64_t cf : pair)
                    {
                        cfs.push_back(cf);
                        uint32_t op = Bits(cf, 44, 4);
                        if (op == 1 || op == 2 || (op >= 3 && op <= 6) || op == 13 || op == 14)
                            firstExec = std::min(firstExec, Bits(cf, 0, 12));
                    }
                }
                // com saltos (cond_jmp), o programa vira uma máquina de estados: cada instrução de controle é um case
                // do switch (o endereço do salto é o índice dela) e o salto troca o case; sem saltos, código em sequência
                bool jumps = false;
                for (uint64_t cf : cfs)
                    jumps |= Bits(cf, 44, 4) == 11;
                conditional |= jumps;
                if (jumps)
                    code += "int pc = 0, steps = 0;\nwhile (pc >= 0 && ++steps < 1024) {\nswitch (pc) {\n";
                for (size_t index = 0; index < cfs.size(); index++)
                {
                    uint64_t cf = cfs[index];
                    uint32_t op = Bits(cf, 44, 4);
                    if (jumps)
                        code += "case " + std::to_string(index) + ":\n";
                    switch (op)
                    {
                    case 0: case 12: case 15: break;   // nop, alloc, mark_vs_fetch_done
                    case 1: case 2: case 3: case 4: case 5: case 6: case 13: case 14: EmitExec(cf, op); break;
                    case 11: EmitJump(cf); break;
                    default: Fail("instrução de controle " + std::to_string(op)); break;
                    }
                }
                if (jumps)
                    code += "break;\n}\npc = -1;\n}\n";   // o GLSL exige um comando depois do último case
            }

            // valor do atributo i: os formatos inteiros chegam como números inteiros em float e são escalados aqui (o mesmo
            // que a GPU do console faz; no OpenGL 3.3 a normalização com sinal do próprio GL usa outra fórmula)
            static std::string AttributeValue(const VertexFetch& f, size_t i)
            {
                std::string a = "a" + std::to_string(i);
                uint32_t n = VertexComponents(f.format), bits;
                switch (f.format)
                {
                case 6: bits = 8; break;
                case 7: bits = 10; break;
                case 25: case 26: bits = 16; break;
                case 33: case 34: case 35: bits = 32; break;
                default: return a;   // floats
                }
                std::string scale, exponent;
                double e = std::ldexp(1.0, f.expAdjust);
                for (uint32_t c = 0; c < 4; c++)
                {
                    uint32_t b = f.format == 7 && c == 3 ? 2 : bits;
                    double s = 1.0;
                    if (c < n && !f.isInteger)
                        s = 1.0 / double((1ull << (f.isSigned ? b - 1 : b)) - 1);
                    char text[64];
                    snprintf(text, sizeof(text), "%s%.10e", c ? ", " : "", s);
                    scale += text;
                    snprintf(text, sizeof(text), "%s%.10e", c ? ", " : "", c < n ? e : 1.0);
                    exponent += text;
                }
                std::string v = f.isInteger ? a : a + " * vec4(" + scale + ")";
                if (f.isSigned && !f.isInteger)
                    v = "max(" + v + ", vec4(-1.0))";
                if (f.expAdjust)
                    v = "(" + v + ") * vec4(" + exponent + ")";
                return v;
            }

            void Assemble()
            {
                std::string h;
                h += "uniform uint B[8];\n";
                if (!pixel)
                {
                    h += "uniform vec4 VC[256];\n";
                    for (size_t i = 0; i < out.fetches.size(); i++)
                        h += "layout(location = " + std::to_string(i) + ") in vec4 a" + std::to_string(i) + ";\n";
                    for (uint32_t i = 0; i < Interpolators; i++)
                        h += "out vec4 v" + std::to_string(i) + ";\n";
                    h += "uniform float wideScale;\n";
                }
                else
                {
                    h += "uniform vec4 PC[256];\n";
                    for (uint32_t i = 0; i < 32; i++)
                        if (out.textureMask >> i & 1)
                        {
                            h += "uniform sampler2D T" + std::to_string(i) + ";\n";
                            if (out.sizeMask >> i & 1)
                                h += "uniform vec2 S" + std::to_string(i) + ";\n";
                        }
                    for (uint32_t i = 0; i < Interpolators; i++)
                        h += "in vec4 v" + std::to_string(i) + ";\n";
                    h += "layout(location = 0) out vec4 color0;\n";
                    h += "#ifdef ALPHA_FUNC\nuniform float alphaRef;\n#endif\n";
                }
                h += "void main()\n{\n";
                for (uint32_t i = 0; i <= maxRegister; i++)
                    h += "    vec4 r" + std::to_string(i) + " = " + (pixel && i < Interpolators ? "v" + std::to_string(i) : "vec4(0.0)") + ";\n";
                h += "    bool p = false, done = false;\n    float ps = 0.0;\n    int addr = 0;\n    vec4 odummy = vec4(0.0);\n";
                if (!pixel)
                {
                    h += "    vec4 opos = vec4(0.0, 0.0, 0.0, 1.0), opts = vec4(0.0);\n";
                    for (uint32_t i = 0; i < Interpolators; i++)
                        h += "    v" + std::to_string(i) + " = vec4(0.0);\n";
                    for (size_t i = 0; i < out.fetches.size(); i++)
                        h += "    vec4 f" + std::to_string(i) + " = " + AttributeValue(out.fetches[i], i) + ";\n";
                }
                else
                {
                    h += "    color0 = vec4(0.0);\n    vec4 odepth = vec4(gl_FragCoord.z);\n";
                }
                std::string tail;
                if (!pixel)
                {
                    // clip space do D3D -> GL: z de [0, w] para [-w, w]; y invertido para as imagens ficarem com a
                    // linha 0 em cima (como as texturas do console)
                    // widescreen (renderer_gl): wideScale < 1 aperta x nas projeções em perspectiva (w != 1), o que abre o
                    // campo de visão para os lados; o 2D (w = 1: HUD, passes de tela cheia) fica como está
                    tail = "    if (abs(opos.w - 1.0) > 1e-5) opos.x *= wideScale;\n"
                           "    gl_Position = vec4(opos.x, -opos.y, 2.0 * opos.z - opos.w, opos.w);\n";
                    // diagnóstico: DMC3_UNLIT troca a cor iluminada (v1) por cinza neutro, para ver só as texturas
                    static const bool unlit = getenv("DMC3_UNLIT") != nullptr;
                    if (unlit)
                        tail += "    v1 = vec4(0.5);\n";
                }
                else
                {
                    // ALPHA_FUNC (0 nunca, 1 <, 2 ==, 3 <=, 4 >, 5 !=, 6 >=) é definido pelo renderer na versão com teste de alfa
                    tail =
                        "#ifdef ALPHA_FUNC\n"
                        "    bool pass = (ALPHA_FUNC == 1 && color0.a < alphaRef) || (ALPHA_FUNC == 2 && color0.a == alphaRef) ||\n"
                        "        (ALPHA_FUNC == 3 && color0.a <= alphaRef) || (ALPHA_FUNC == 4 && color0.a > alphaRef) ||\n"
                        "        (ALPHA_FUNC == 5 && color0.a != alphaRef) || (ALPHA_FUNC == 6 && color0.a >= alphaRef);\n"
                        "    if (!pass) discard;\n"
                        "#endif\n";
                    if (out.writesDepth)
                        tail += "    gl_FragDepth = odepth.x;\n";
                }
                out.body = h + code + tail + "}\n";
            }
        };
    }

    namespace
    {
        // só "r = texture(T, interpolador.xy); cor = r"?
        void FindCopy(Shader& s)
        {
            if (s.steps.size() != 2 || !s.steps[0].fetch || s.steps[1].fetch)
                return;
            const uint32_t* f = s.steps[0].words;
            Alu a{ s.steps[1].words[0], s.steps[1].words[1], s.steps[1].words[2] };
            uint32_t source = Bits(f[0], 5, 6), dest = Bits(f[0], 12, 6);
            bool fetch = Bits(f[0], 0, 5) == 1 && !Bits(f[0], 25, 1) && Bits(f[0], 26, 4) == 0b0100 && Bits(f[1], 0, 12) == 0x688 &&
                source < Interpolators;
            bool copy = a.Export() && a.VectorDest() == 0 && a.VectorOp() == 2 && a.VectorMask() == 15 && a.ScalarMask() == 0 &&
                a.ScalarOp() == 50 && !a.VectorClamp() && a.IsTemp(0) && a.IsTemp(1) && a.Register(0) == dest && a.Register(1) == dest &&
                a.Swizzle(0) == 0 && a.Swizzle(1) == 0 && !a.Negate(0) && !a.Negate(1);
            if (!fetch || !copy)
                return;
            s.copySlot = int32_t(Bits(f[0], 20, 5));
            s.copyCoords = source;
        }
    }

    bool RunVertex(const Shader& s, const float* constants, const float (*attributes)[4], VertexOutput& out)
    {
        if (s.steps.empty())
            return false;
        float r[64][4] = {}, ps = 0;
        size_t fetches = 0;
        out = {};
        out.position[3] = 1;
        for (const Shader::Step& step : s.steps)
        {
            if (step.fetch)
            {
                uint32_t dest = Bits(step.words[0], 12, 6), select = Bits(step.words[1], 0, 12);
                if (Bits(step.words[0], 0, 5) != 0 || fetches >= s.fetches.size())
                    return false;
                const float* value = attributes[fetches++];
                for (int c = 0; c < 4; c++)
                    if (uint32_t sel = Bits(select, 3 * c, 3); sel < 6)
                        r[dest][c] = sel < 4 ? value[sel] : sel == 4 ? 0.0f : 1.0f;
                continue;
            }
            const Alu a{ step.words[0], step.words[1], step.words[2] };
            uint32_t vop = a.VectorOp(), sop = a.ScalarOp(), vmask = a.VectorMask(), smask = a.ScalarMask();
            auto component = [&](const float* base, bool absolute, bool negate, uint32_t c) {
                float v = absolute ? std::fabs(base[c & 3]) : base[c & 3];
                return negate ? -v : v;
            };
            auto source = [&](int i, uint32_t c) {
                uint32_t reg = a.Register(i);
                return a.IsTemp(i) ? component(r[reg & 0x3F], reg & 0x80, a.Negate(i), c)
                                   : component(constants + reg * 4, a.AbsConstants(), a.Negate(i), c);
            };
            for (int i = 0; i < 3; i++)
                if (a.IsTemp(i) && (a.Register(i) & 0x40))
                    return false;
            float vector[4] = {}, scalar = ps;
            if (vmask)
            {
                float v[3][4];
                for (int i = 0; i < 3; i++)
                    for (uint32_t c = 0; c < 4; c++)
                        v[i][c] = source(i, Bits(a.Swizzle(i), int(2 * c), 2) + c);
                float dot = v[0][0] * v[1][0] + v[0][1] * v[1][1];
                for (int c = 0; c < 4; c++)
                {
                    float x = v[0][c], y = v[1][c], z = v[2][c], o;
                    switch (vop)
                    {
                    case 0: o = x + y; break;
                    case 1: o = x * y; break;
                    case 2: o = std::max(x, y); break;
                    case 3: o = std::min(x, y); break;
                    case 4: o = x == y; break;
                    case 5: o = x > y; break;
                    case 6: o = x >= y; break;
                    case 7: o = x != y; break;
                    case 8: o = x - std::floor(x); break;
                    case 9: o = std::trunc(x); break;
                    case 10: o = std::floor(x); break;
                    case 11: o = x * y + z; break;
                    case 12: o = x == 0 ? y : z; break;
                    case 13: o = x >= 0 ? y : z; break;
                    case 14: o = x > 0 ? y : z; break;
                    case 15: o = dot + v[0][2] * v[1][2] + v[0][3] * v[1][3]; break;
                    case 16: o = dot + v[0][2] * v[1][2]; break;
                    case 17: o = dot + v[2][0]; break;
                    default: return false;
                    }
                    vector[c] = a.VectorClamp() ? std::clamp(o, 0.0f, 1.0f) : o;
                }
            }
            else if (vop >= 20)
            {
                return false;   // predicado, descarte ou endereço
            }
            if (sop != 50)
            {
                uint32_t swizzle = a.Swizzle(2);
                float x, y;
                if (sop >= 42 && sop <= 47)
                {
                    uint32_t reg = (sop & 1) | (swizzle & 0x3C) | (uint32_t(a.IsTemp(2)) << 1);
                    x = component(constants + a.Register(2) * 4, a.AbsConstants(), a.Negate(2), Bits(swizzle, 6, 2) + 3);
                    y = r[reg][Bits(swizzle, 0, 2)];
                }
                else
                {
                    x = source(2, Bits(swizzle, 6, 2) + 3);
                    y = source(2, Bits(swizzle, 0, 2));
                }
                switch (sop)
                {
                case 0: case 44: case 45: scalar = x + y; break;
                case 1: scalar = x + ps; break;
                case 2: case 42: case 43: scalar = x * y; break;
                case 3: scalar = x * ps; break;
                case 5: scalar = std::max(x, y); break;
                case 6: scalar = std::min(x, y); break;
                case 7: scalar = x == 0; break;
                case 8: scalar = x > 0; break;
                case 9: scalar = x >= 0; break;
                case 10: scalar = x != 0; break;
                case 19: scalar = 1 / x; break;
                case 25: case 46: case 47: scalar = x - y; break;
                case 26: scalar = x - ps; break;
                default: return false;
                }
                if (a.ScalarClamp())
                    scalar = std::clamp(scalar, 0.0f, 1.0f);
            }
            uint32_t dest = a.VectorDest();
            float unused[4];
            float* to = !a.Export() ? r[dest] : dest == 62 ? out.position : dest < Interpolators ? out.interpolators[dest] : unused;
            float* scalarTo = a.Export() ? to : r[a.ScalarDest()];
            for (uint32_t c = 0; c < 4; c++)
            {
                if (vmask >> c & 1)
                    to[c] = vector[c];
                if (smask >> c & 1)
                    scalarTo[c] = a.Export() && (vmask >> c & 1) ? 1.0f : scalar;
            }
            ps = scalar;
        }
        return true;
    }

    Shader Translate(const uint32_t* words, uint32_t count, bool pixel)
    {
        Translator t{ words, count, pixel };
        t.out.pixel = pixel;
        t.Run();
        if (t.conditional)
            t.out.steps.clear();
        if (pixel)
            FindCopy(t.out);
        t.Assemble();
        t.out.ok = t.out.error.empty();
        // constantes que o código usa (VC[n] / PC[n]); um índice que não é número (relativo ao a0) usa todas
        const std::string name = pixel ? "PC[" : "VC[";
        for (size_t at = t.out.body.find(name); at != std::string::npos; at = t.out.body.find(name, at + 1))
        {
            size_t digits = at + name.size();
            if (t.out.body.compare(digits, 4, "256]") == 0)
                continue;   // a própria declaração "uniform vec4 VC[256]"
            if (digits < t.out.body.size() && isdigit(uint8_t(t.out.body[digits])))
            {
                uint32_t index = uint32_t(strtoul(t.out.body.c_str() + digits, nullptr, 10));
                if (index < 256)
                    t.out.constantMask[index / 32] |= 1u << (index % 32);
            }
            else
            {
                t.out.relativeConstants = true;
            }
        }
        // faixas: buracos de até 4 constantes entram na faixa, para não fazer envios demais
        for (uint32_t c = 0; c < 256; c++)
        {
            if (!t.out.relativeConstants && !(t.out.constantMask[c / 32] >> (c % 32) & 1))
                continue;
            auto& r = t.out.ranges;
            if (!r.empty() && c - (r.back().start + r.back().count) <= 4)
                r.back().count = c - r.back().start + 1;
            else
                r.push_back({ c, 1 });
        }
        auto dense = [&](uint32_t index) {
            uint32_t at = 0;
            for (const Shader::Range& r : t.out.ranges)
            {
                if (index < r.start + r.count)
                    return at + (index > r.start ? index - r.start : 0);
                at += r.count;
            }
            return 0u;
        };
        for (const Shader::Range& r : t.out.ranges)
            t.out.constantCount += r.count;
        if (t.out.relativeConstants || pixel || t.out.steps.size() > 64)
            t.out.steps.clear();
        for (Shader::Step& step : t.out.steps)
        {
            Alu a{ step.words[0], step.words[1], step.words[2] };
            for (int i = 0; i < 3 && !step.fetch; i++)
                if (!a.IsTemp(i) || (i == 2 && a.ScalarOp() >= 42 && a.ScalarOp() <= 47))
                    step.words[2] = (step.words[2] & ~(0xFFu << (16 - 8 * i))) | dense(a.Register(i)) << (16 - 8 * i);
        }
        // no GLSL as constantes ficam na ordem das faixas, sem os buracos: o vetor tem só o tamanho necessário (o driver de
        // muitos celulares copia o vetor inteiro a cada desenho em que algo muda) e vai num envio só
        if (!t.out.relativeConstants)
        {
            const std::string& from = t.out.body;
            std::string to;
            to.reserve(from.size());
            size_t at = 0;
            for (size_t next; (next = from.find(name, at)) != std::string::npos;)
            {
                next += name.size();
                to.append(from, at, next - at);
                char* end;
                uint32_t index = uint32_t(strtoul(from.c_str() + next, &end, 10));
                at = size_t(end - from.c_str());
                to += std::to_string(index < 256 ? dense(index) : std::max(t.out.constantCount, 1u));   // 256: a declaração
            }
            to.append(from, at, std::string::npos);
            t.out.body = std::move(to);
        }
        return t.out;
    }

    uint32_t VertexComponents(uint32_t format)
    {
        switch (format)
        {
        case 6: case 7: case 26: case 32: case 35: case 38: return 4;
        case 57: return 3;
        case 25: case 31: case 34: case 37: return 2;
        case 33: case 36: return 1;
        default: return 0;
        }
    }
}
