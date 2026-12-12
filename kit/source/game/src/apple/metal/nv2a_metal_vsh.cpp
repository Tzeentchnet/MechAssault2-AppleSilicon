/*
 * NV2A vertex program -> MSL.
 *
 * Each uploaded program is translated once into straight-line MSL, one block
 * per instruction. Field positions, register selection, paired MAC/ILU writes,
 * the scalar fog output and the output defaults follow nv2a_vsh_interp.c,
 * which stays the reference; the D3D11 HLSL generator (nv2a_gpu_vsh.c) has
 * the same structure. The renderer compiles the result with safe math so
 * infinities and NaNs behave as they do on the CPU.
 *
 * Generated function:
 *   vertex Varying ma2_program_vertex(
 *       uint id [[vertex_id]],
 *       const device float4 *in [[buffer(0)]],      // used attributes, packed
 *       constant Viewport &viewport [[buffer(1)]],
 *       constant ProgramConstants &k [[buffer(2)]])
 */
#include "nv2a_metal_vsh.h"
#include "nv2a_metal_shader.h"

#include <cstdarg>
#include <cstdio>

namespace {

uint32_t field(const uint32_t *i, int dw, int bit, int size)
{
    return (i[dw] >> bit) & ((1u << size) - 1u);
}

void emit(std::string &s, const char *format, ...)
{
    char buffer[512];
    va_list args;
    va_start(args, format);
    int n = vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);
    if (n > 0) s.append(buffer, (size_t)n < sizeof(buffer) ? (size_t)n : sizeof(buffer) - 1);
}

/* Operand a, b or c of one instruction, as an MSL float4 expression. */
std::string operand(const uint32_t *i, int which, uint32_t inputs)
{
    uint32_t neg, swz, mux, reg;
    if (which == 0) {
        neg = field(i, 1, 8, 1); swz = field(i, 1, 0, 8);
        mux = field(i, 2, 26, 2); reg = field(i, 2, 28, 4);
    } else if (which == 1) {
        neg = field(i, 2, 25, 1); swz = field(i, 2, 17, 8);
        mux = field(i, 2, 11, 2); reg = field(i, 2, 13, 4);
    } else {
        neg = field(i, 2, 10, 1); swz = field(i, 2, 2, 8);
        mux = field(i, 3, 28, 2); reg = (field(i, 2, 0, 2) << 2) | field(i, 3, 30, 2);
    }
    char base[96];
    if (mux == 1) {
        if (reg == 12) snprintf(base, sizeof(base), "opos");
        else snprintf(base, sizeof(base), "R[%u]", reg < 12 ? reg : 0);
    } else if (mux == 2) {
        uint32_t a = field(i, 1, 9, 4);
        snprintf(base, sizeof(base), "v[%d]", __builtin_popcount(inputs & ((1u << a) - 1u)));
    } else {
        int ci = (int)field(i, 1, 13, 8);
        if (field(i, 3, 1, 1))
            snprintf(base, sizeof(base), "k.c[(%d + a0 >= 0 && %d + a0 < 192) ? %d + a0 : 0]",
                     ci, ci, ci);
        else
            snprintf(base, sizeof(base), "k.c[%d]", ci < NV2A_VSH_CONSTANTS ? ci : 0);
    }
    const char *sw = "xyzw";
    char out[160];
    snprintf(out, sizeof(out), "%s%s.%c%c%c%c", neg ? "-" : "", base,
             sw[(swz >> 6) & 3], sw[(swz >> 4) & 3], sw[(swz >> 2) & 3], sw[swz & 3]);
    return out;
}

void masked(std::string &s, const char *dest, const char *value, uint32_t mask)
{
    const char *sw = "xyzw";
    for (int j = 0; j < 4; ++j)
        if (mask & (8u >> j)) emit(s, "%s.%c = %s.%c; ", dest, sw[j], value, sw[j]);
}

const char kProgramHeader[] = R"metal(
struct ProgramConstants {
    float4 c[192];
    float4 fog;     // x, y: fog parameters
    uint4 flags;    // x: fog enable, y: fog mode, z: register combiners, w: texcoord mask
};

// a * b with 0 * anything = 0, as the NV2A multiplier (and the interpreter).
static float4 nv_mul(float4 a, float4 b)
{
    float4 r = a * b;
    if (a.x == 0.0 || b.x == 0.0) r.x = 0.0;
    if (a.y == 0.0 || b.y == 0.0) r.y = 0.0;
    if (a.z == 0.0 || b.z == 0.0) r.z = 0.0;
    if (a.w == 0.0 || b.w == 0.0) r.w = 0.0;
    return r;
}

// The executor's fog_factor(): oFog to the factor the final combiner uses.
static float nv_fog(float d, constant ProgramConstants &k)
{
    if (k.flags.x == 0) return 1.0;
    uint mode = k.flags.y;
    float px = k.fog.x, py = k.fog.y, f;
    if (mode == 0x800 || mode == 0x802) f = px + exp2(d * py * 16.0) - 1.5;
    else if (mode == 0x801 || mode == 0x803) f = px + exp2(-d * d * py * py * 32.0) - 1.5;
    else f = px + d * py - 1.0;
    if (mode == 0x802 || mode == 0x803 || mode == 0x804) f = abs(f);
    if (isinf(d) || isnan(f)) f = (mode == 0x800 || mode == 0x2601) ? 1.0 : 0.0;
    float limit = as_type<float>(0x7f7fffffu);
    return clamp(f, -limit, limit);
}

vertex Varying ma2_program_vertex(uint id [[vertex_id]],
                                  const device float4 *in [[buffer(0)]],
                                  constant Viewport &viewport [[buffer(1)]],
                                  constant ProgramConstants &k [[buffer(2)]])
{
    const float INF = as_type<float>(0x7f800000u);
    float4 R[12];
    for (int j = 0; j < 12; ++j) R[j] = float4(0.0);
    float4 opos = float4(0, 0, 0, 1);
    // o[3] diffuse, o[4] specular, o[5] fog, o[9..12] texture coordinates.
    float4 O[13];
    for (int j = 0; j < 13; ++j) O[j] = float4(0.0);
    O[3].w = 1; O[4].w = 1;
    O[9].w = 1; O[10].w = 1; O[11].w = 1; O[12].w = 1;
    int a0 = 0;
    (void)INF; (void)a0;
)metal";

const char kProgramFooter[] = R"metal(
    uint tex = k.flags.w;
    bool rc = k.flags.z != 0;
    return ma2_varying(opos, O[3], rc ? O[4] : float4(0.0), rc ? nv_fog(O[5].x, k) : 0.0,
                       (tex & 1) ? O[9] : float4(0.0), (tex & 2) ? O[10] : float4(0.0),
                       (tex & 4) ? O[11] : float4(0.0), (tex & 8) ? O[12] : float4(0.0),
                       viewport);
}
)metal";

} // namespace

uint32_t ma2_metal_vsh_inputs(const Nv2aVshProgram *program)
{
    uint32_t inputs = 0;
    for (uint32_t k = 0; k < program->count && k < NV2A_VSH_SLOTS; ++k) {
        const uint32_t *w = program->words[k];
        if (field(w, 2, 26, 2) == 2 || field(w, 2, 11, 2) == 2 || field(w, 3, 28, 2) == 2)
            inputs |= 1u << field(w, 1, 9, 4);
    }
    return inputs;
}

bool ma2_metal_vsh_source(const Nv2aVshProgram *program, std::string &out)
{
    out.clear();
    if (!program->count || program->count > NV2A_VSH_SLOTS) return false;
    if (!(program->words[program->count - 1][3] & 1u)) return false;  // no FINAL
    uint32_t inputs = ma2_metal_vsh_inputs(program);
    std::string s;
    s.reserve(64 * 1024);
    s += ma2_metal_prelude_source;
    s += kProgramHeader;
    emit(s, "    const device float4 *v = in + id * %d;\n    (void)v;\n",
         __builtin_popcount(inputs));
    for (uint32_t slot = 0; slot < program->count; ++slot) {
        const uint32_t *i = program->words[slot];
        uint32_t mac = field(i, 1, 21, 4), ilu = field(i, 1, 25, 3), td = field(i, 3, 20, 4);
        uint32_t om = field(i, 3, 12, 4), oa = field(i, 3, 3, 8);
        bool to_constant = om && !field(i, 3, 11, 1);
        if (to_constant && program->context_write) return false;
        emit(s, "    { float4 a = %s, b = %s, c = %s; float4 m = float4(0.0), u = float4(0.0);\n",
             operand(i, 0, inputs).c_str(), operand(i, 1, inputs).c_str(),
             operand(i, 2, inputs).c_str());
        s += "      (void)a; (void)b; (void)c;\n      ";
        switch (mac) {
        case 0: break;
        case 1: s += "m = a;"; break;
        case 2: s += "m = nv_mul(a, b);"; break;
        case 3: s += "m = a + c;"; break;
        case 4: s += "m = nv_mul(a, b) + c;"; break;
        case 5: s += "m = float4(a.x * b.x + a.y * b.y + a.z * b.z);"; break;
        case 6: s += "m = float4(a.x * b.x + a.y * b.y + a.z * b.z + b.w);"; break;
        case 7: s += "m = float4(a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w);"; break;
        case 8: s += "m = float4(1.0, a.y * b.y, a.z, b.w);"; break;
        case 9: s += "m = select(b, a, a < b);"; break;
        case 10: s += "m = select(b, a, a >= b);"; break;
        case 11: s += "m = select(float4(0.0), float4(1.0), a < b);"; break;
        case 12: s += "m = select(float4(0.0), float4(1.0), a >= b);"; break;
        case 13: s += "a0 = (int)floor(a.x + 0.001f); m = a;"; break;
        default: s += "m = a;"; break;
        }
        switch (ilu) {
        case 0: break;
        case 1: s += " u = c;"; break;
        case 2: s += " u = float4(c.x == 0.0 ? INF : 1.0 / c.x);"; break;
        case 3:
            s += " { float r = 1.0 / c.x;"
                 " if (abs(r) < 5.42101e-20f) r = r < 0 ? -5.42101e-20f : 5.42101e-20f;"
                 " if (abs(r) > 1.8446743e19f) r = r < 0 ? -1.8446743e19f : 1.8446743e19f;"
                 " u = float4(r); }";
            break;
        case 4: s += " u = float4(1.0 / sqrt(abs(c.x)));"; break;
        case 5: s += " { float fl = floor(c.x); u = float4(exp2(fl), c.x - fl, exp2(c.x), 1.0); }"; break;
        case 6:
            s += " { float ax = abs(c.x);"
                 " if (ax == 0.0) u = float4(-INF, 1.0, -INF, 1.0);"
                 " else { float e = floor(log2(ax)); u = float4(e, ax / exp2(e), log2(ax), 1.0); } }";
            break;
        case 7:
            s += " { float nl = c.x > 0.0 ? c.x : 0.0, nh = c.y > 0.0 ? c.y : 0.0;"
                 " float p = c.w < -127.9961f ? -127.9961f : (c.w > 127.9961f ? 127.9961f : c.w);"
                 " u = float4(1.0, nl, c.x > 0.0 ? pow(nh, p) : 0.0, 1.0); }";
            break;
        default: s += " u = c;"; break;
        }
        s += "\n      ";
        char dest[16];
        if (mac && mac != 13 && td <= 12 && !(ilu && td == 1)) {
            if (td == 12) snprintf(dest, sizeof(dest), "opos");
            else snprintf(dest, sizeof(dest), "R[%u]", td);
            masked(s, dest, "m", field(i, 3, 24, 4));
        }
        // Paired with a MAC op, the ILU can write only R1.
        uint32_t it = mac ? 1u : td;
        if (ilu && it <= 12) {
            if (it == 12) snprintf(dest, sizeof(dest), "opos");
            else snprintf(dest, sizeof(dest), "R[%u]", it);
            masked(s, dest, "u", field(i, 3, 16, 4));
        }
        if (om && !to_constant) {
            const char *value = field(i, 3, 2, 1) ? "u" : "m";
            if (oa == 0) {
                masked(s, "opos", value, om);
            } else if (oa == 5) {
                // The fog output is scalar: the first enabled lane.
                int lane = (om & 8) ? 0 : (om & 4) ? 1 : (om & 2) ? 2 : 3;
                emit(s, "O[5].x = %s.%c; ", value, "xyzw"[lane]);
            } else if (oa < 13) {
                snprintf(dest, sizeof(dest), "O[%u]", oa);
                masked(s, dest, value, om);
            }
        }
        s += "}\n";
    }
    s += kProgramFooter;
    out.swap(s);
    return true;
}
