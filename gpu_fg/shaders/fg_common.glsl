// SPDX-License-Identifier: GPL-3.0-or-later
// Shared helpers of the FG Lite chain (gpu_fg, docs/FASE7-GPU-CADEIA.md). Every buffer by device address from the
// push constants (as OpenFG gpu/shaders/include/ofg_common.glsl). Images are plain arrays (H, W, C) of f32, as in
// the numpy reference (ref/kernels/common.py); f16 / unorm8 quantization is done at the write, bit-exact helpers
// below. All arithmetic `precise` (no fma contraction), divisions in f64 rounded to f32 (= IEEE f32 division).
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_buffer_reference2 : require
#extension GL_EXT_scalar_block_layout : require
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require
#extension GL_EXT_shader_explicit_arithmetic_types_float16 : require
#extension GL_EXT_shader_16bit_storage : require
#extension GL_EXT_shader_explicit_arithmetic_types_int16 : require
#extension GL_EXT_shader_atomic_int64 : require
#extension GL_EXT_spirv_intrinsics : require
#if defined(VIEWS_IN) || defined(VIEW_OUT)
#extension GL_EXT_samplerless_texture_functions : require
#endif

layout(buffer_reference, scalar, buffer_reference_align = 4) buffer FBuf { float v[]; };
layout(buffer_reference, scalar, buffer_reference_align = 4) buffer UBuf { uint v[]; };
layout(buffer_reference, scalar, buffer_reference_align = 8) buffer H4Buf { uvec2 v[]; };
layout(buffer_reference, scalar, buffer_reference_align = 8) buffer I64Buf { int64_t v[]; };
layout(buffer_reference, scalar, buffer_reference_align = 2) buffer HBuf { uint16_t v[]; };
// element i of a buffer as base + a 32-bit byte offset: the base stays in SGPRs and the offset in one VGPR (global_load
// saddr) instead of a sign-extended 64-bit index and a 64-bit add per load (offsets below 4 GB)
#define AT(T, a, i, sh) T((a) + uint64_t(uint(i) << (sh))).v[0]

const float F32_MAX = 3.402823466e38;

// fused multiply-add with one rounding (fma.rn): `precise` makes the driver keep it fused
float pfma(float a, float b, float c) { precise float r = fma(a, b, c); return r; }
vec3 pfma(vec3 a, vec3 b, vec3 c) { precise vec3 r = fma(a, b, c); return r; }

bool isfin(float x) { return !isnan(x) && !isinf(x); }
float next_up(float x);
float next_dn(float x);
// IEEE f32 division (numpy). The driver's f64 division is not correctly rounded (it matched a * rcp(b) in f32), so:
// approximate quotient, then the neighbour with the smallest exact residual pfma(-q, b, a).
float fdiv(float a, float b) {
    precise float q = a / b;
    if (isnan(q) || isinf(q) || q == 0.0 || isinf(b) || b == 0.0) return float(double(a) / double(b));
    float best = q;
    precise float r0 = pfma(-q, b, a);
    float br = abs(r0);
    // q finite and nonzero here: its neighbours up / down are the bits +-1 (next_up / next_dn without their checks)
    uint qb = floatBitsToUint(q);
    float qs[2] = float[2](uintBitsToFloat(q > 0.0 ? qb + 1u : qb - 1u), uintBitsToFloat(q > 0.0 ? qb - 1u : qb + 1u));
    for (int i = 0; i < 2; ++i) {
        precise float r = pfma(-qs[i], b, a);
        if (abs(r) < br) { br = abs(r); best = qs[i]; }
    }
    return best;
}
float frcp(float b) { return fdiv(1.0, b); }
// k / 255 for an integer k in 0..255, the same f32 as fdiv(k, 255) / numpy, integer only: in binary k / 255 is k's
// 8 bits repeated, so k * 0x01010101 holds its first 32 bits; | 1 stands for the nonzero tail in the RNE uint -> f32
// conversion (exact for k >= 2: at least 2 bits dropped; k = 0, 1 given). Checked for all 256 k. (A k * rn(1/255)
// form with an fma correction is exact in IEEE arithmetic but the driver folds the fma: not usable.)
float div255(uint k) {
    float r = float((k * 0x01010101u) | 1u) * uintBitsToFloat(0x2F800000u);   // * 2^-32, exact
    return k <= 1u ? (k == 0u ? 0.0 : uintBitsToFloat(0x3B808081u)) : r;
}
// max.f32 / min.f32: NaN loses. GLSL.std.450 NMax / NMin say exactly that (one v_max / v_min; the select form with
// the two isnan costs ~5 instructions)
spirv_instruction(set = "GLSL.std.450", id = 80) float nmax_(float a, float b);
spirv_instruction(set = "GLSL.std.450", id = 79) float nmin_(float a, float b);
float fmaxn(float a, float b) { return nmax_(a, b); }
float fminn(float a, float b) { return nmin_(a, b); }
// clamp to [0, 1] with NaN -> 0: NClamp (NMax then NMin: NaN loses to 0)
spirv_instruction(set = "GLSL.std.450", id = 81) float nclamp_(float x, float lo, float hi);
float sat(float x) { return nclamp_(x, 0.0, 1.0); }

float next_up(float x) {
    if (isnan(x) || (isinf(x) && x > 0.0)) return x;
    if (x == 0.0) return uintBitsToFloat(1u);
    uint b = floatBitsToUint(x);
    return uintBitsToFloat(x > 0.0 ? b + 1u : b - 1u);
}
float next_dn(float x) { return -next_up(-x); }

// mul.rp / mul.rm: exact product in f64, rounded in the asked direction
float mul_dir(float a, float b, bool up) {
    double p = double(a) * double(b);
    float r = float(p);
    if (up && double(r) < p) r = next_up(r);
    if (!up && double(r) > p) r = next_dn(r);
    return r;
}

// f32 -> f16 bits, round to nearest even (numpy astype(float16))
uint f16_rn_bits(float x) {
    uint b = floatBitsToUint(x);
    uint s = (b >> 16) & 0x8000u;
    uint e = (b >> 23) & 0xffu;
    uint m = b & 0x7fffffu;
    if (e == 0xffu) return s | 0x7c00u | (m != 0u ? 0x200u : 0u);
    int ex = int(e) - 127;
    if (ex > 15) return s | 0x7c00u;
    if (ex >= -14) {                                   // normal f16
        uint h = (uint(ex + 15) << 10) | (m >> 13);
        uint r = m & 0x1fffu;
        if (r > 0x1000u || (r == 0x1000u && (h & 1u) != 0u)) h += 1u;   // may carry into exponent / inf: correct
        return s | h;
    }
    // subnormal f16: quantum 2^-24, value exact in f32 / f64
    float a = abs(x) * 16777216.0;                    // exact (power of two)
    uint q = uint(roundEven(a));
    return s | q;
}
// f32 -> f16 bits, round toward zero (the RTX sust.p f16 writes, pipeline.q16 'rz')
uint f16_rz_bits(float x) {
    uint b = floatBitsToUint(x);
    uint s = (b >> 16) & 0x8000u;
    uint e = (b >> 23) & 0xffu;
    uint m = b & 0x7fffffu;
    if (e == 0xffu) return s | 0x7c00u | (m != 0u ? 0x200u : 0u);
    int ex = int(e) - 127;
    if (ex > 15) return s | 0x7bffu;
    if (ex >= -14) return s | (uint(ex + 15) << 10) | (m >> 13);
    return s | uint(floor(abs(x) * 16777216.0));
}
// f16 to nearest even, two values (x in the low half). The driver folds a product and its conversion into one v_fma_mixlo_f16,
// rounded once; f16_rn_bits rounds the f32 product: the max (nothing else changes) keeps the two apart
uint f16pk(vec2 v) { return packFloat2x16(f16vec2(nmax_(v.x, -F32_MAX), nmax_(v.y, -F32_MAX))); }
float h2f(uint h) { return unpackHalf2x16(h).x; }
// f16 'rz' as f32. The driver lowers packHalf2x16 to v_cvt_pk_rtz_f16_f32 (round toward zero, f16 denormals kept,
// overflow to the largest finite, inf kept): the same values as f16_rz_bits for every non-NaN f32 (all exponents and
// signs checked on the GPU against the bit path; a NaN stays a NaN, only its payload may differ). Two values per instruction
vec2 q16rz2(vec2 x) { return unpackHalf2x16(packHalf2x16(x)); }
float q16rz(float x) { return q16rz2(vec2(x, 0.0)).x; }
float q16rn(float x) { return h2f(f16_rn_bits(x)); }
// unorm8: round(clip(nan_to_num(x), 0, 1) * 255) / 255
float qun8(float x) {
    if (isnan(x)) x = 0.0;
    precise float y = clamp(x, 0.0, 1.0) * 255.0;
    return div255(uint(roundEven(y)));
}

// ---- images: (H, W, C) f32 by address; tex4 completes with (0, 0, 0, 1)
struct Img { uint64_t a; int w, h, c; };
vec4 ld(Img t, int x, int y) {
    vec4 r = vec4(0, 0, 0, 1);
    uint base = (uint(y) * uint(t.w) + uint(x)) * uint(t.c);
    for (int i = 0; i < t.c; ++i) r[i] = AT(FBuf, t.a, base + uint(i), 2);
    return r;
}
vec4 fetch(Img t, int x, int y) { return ld(t, clamp(x, 0, t.w - 1), clamp(y, 0, t.h - 1)); }
void st(Img t, int x, int y, vec4 v) {
    uint base = (uint(y) * uint(t.w) + uint(x)) * uint(t.c);
    for (int i = 0; i < t.c; ++i) AT(FBuf, t.a, base + uint(i), 2) = v[i];
}

// tex.2d normalized, clamp; filt 0 = bilinear (8-bit weights, f16 'rz' result as COM.FILTER_F16), 1 = point
vec4 sample_tex(Img t, float u, float v, int filt) {
    if (!(isfin(u) && isfin(v))) { u = 0.0; v = 0.0; }
    if (filt == 1) {
        int xi = int(clamp(floor(double(u) * double(t.w)), 0.0lf, double(t.w - 1)));
        int yi = int(clamp(floor(double(v) * double(t.h)), 0.0lf, double(t.h - 1)));
        return ld(t, xi, yi);
    }
    double xf = double(u) * double(t.w) - 0.5lf;
    double yf = double(v) * double(t.h) - 0.5lf;
    double x0 = floor(xf), y0 = floor(yf);
    float a = float(roundEven((xf - x0) * 256.0lf) / 256.0lf);
    float b = float(roundEven((yf - y0) * 256.0lf) / 256.0lf);
    int xa = int(clamp(x0, 0.0lf, double(t.w - 1))), xb = int(clamp(x0 + 1.0lf, 0.0lf, double(t.w - 1)));
    int ya = int(clamp(y0, 0.0lf, double(t.h - 1))), yb = int(clamp(y0 + 1.0lf, 0.0lf, double(t.h - 1)));
    vec4 t00 = ld(t, xa, ya), t01 = ld(t, xb, ya), t10 = ld(t, xa, yb), t11 = ld(t, xb, yb);
    precise float w00 = (1.0 - a) * (1.0 - b);
    precise float w01 = a * (1.0 - b);
    precise float w10 = (1.0 - a) * b;
    precise float w11 = a * b;
    vec4 r;
    for (int i = 0; i < 4; ++i) {
        precise float p0 = w00 * t00[i];
        precise float p1 = w01 * t01[i];
        precise float p2 = w10 * t10[i];
        precise float p3 = w11 * t11[i];
        precise float s = ((p0 + p1) + p2) + p3;
        r[i] = s;
    }
    return vec4(q16rz2(r.xy), q16rz2(r.zw));
}

// sub-rectangle coordinates (common.rect_coords)
float rect1(float c, float b, float s, float i) {
    precise float p0 = i * pfma(c, s, b);
    float lo = mul_dir(b + 0.5, i, true);
    precise float bs = b + s;
    precise float bh = bs + -0.5;
    float hi = mul_dir(bh, i, false);
    float p1 = p0 >= hi ? hi : p0;
    return p1 <= lo ? lo : p1;
}

vec2 pixel_uv(int x, int y, int W, int H) {
    return vec2(sat(fdiv(float(x) + 0.5, float(W))), sat(fdiv(float(y) + 0.5, float(H))));
}
// the same with rW = 1 / W, rH = 1 / H rounded to f32 (the host's float(1.0 / W): equal for W <= 16384): q0 = a rW,
// its exact residual r = a - q0 W, then fma(r, rW, q0) is the IEEE quotient a / W for every a = x + 1/2, x < W <= 16384
// (exhaustive check, 134 M pairs: tools note in the C-07 idea of the r4 round)
float uv1(int x, int W, float rW) {
    float a = float(x) + 0.5;
    if (W > 16384) return sat(fdiv(a, float(W)));
    precise float q0 = a * rW;
    float r = pfma(-q0, float(W), a);
    return sat(pfma(r, rW, q0));
}
vec2 pixel_uv(int x, int y, int W, int H, float rW, float rH) { return vec2(uv1(x, W, rW), uv1(y, H, rH)); }
// the same with rW = 0 standing for "not given" (by division then)
vec2 pixel_uv_r(int x, int y, int W, int H, float rW, float rH) { return rW != 0.0 ? pixel_uv(x, y, W, H, rW, rH) : pixel_uv(x, y, W, H); }

float luma3(vec3 c) {
    precise float t = c.g * 0.587;
    float t2 = pfma(c.r, 0.299, t);
    return sat(pfma(c.b, 0.114, t2));
}

float sigmoid_diff(float a, float b) {
    precise float d = abs(a - b) * -1.44269502;
    float e = exp2(d);
    precise float e1 = e + 1.0;
    return fdiv(a > b ? 1.0 : e, e1);
}

// sigmoid_diff with e / e1 from the correctly rounded y = 1 / e1 (the driver's; tools/check_rcp.py) and one correction of e y
// (Markstein: correctly rounded too); e below 2^-126 is 0 in both
float sigmoid_diffn(float a, float b) {
    precise float d = abs(a - b) * -1.44269502;
    float e = exp2(d);
    precise float e1 = e + 1.0;
    precise float y = 1.0 / e1;
    float n = a > b ? 1.0 : e;
    precise float q = n * y;
    float r = pfma(-q, e1, n);
    return pfma(r, y, q);
}

// ---- fast paths (2026-11-13, item 3 of FASE7): same bits as the functions above, without f64 or scalar loads
layout(buffer_reference, scalar, buffer_reference_align = 16) buffer V4Buf { vec4 v[]; };
layout(buffer_reference, scalar, buffer_reference_align = 8) buffer V2Buf { vec2 v[]; };

// mul_dir with f32 only: p = round(a * b), the exact error fma(a, b, -p) gives the direction. Falls back to f64 when
// the error term could be inexact (p tiny or not finite).
float mul_dir32(float a, float b, bool up) {
    precise float pr = a * b;
    if (!isfin(pr) || abs(pr) < 1e-20 || abs(pr) > 1e30) return mul_dir(a, b, up);   // error term may be subnormal (flushed)
    float e = pfma(a, b, -pr);
    if (up && e > 0.0) return next_up(pr);
    if (!up && e < 0.0) return next_dn(pr);
    return pr;
}
// rect1 with b = 0 and its bounds precomputed (lo = mul_dir(0.5, i, up), hi = mul_dir(s - 0.5, i, down))
float rect1_lohi(float c, float s, float i, float lo, float hi) {
    precise float p0 = i * pfma(c, s, 0.0);
    float p1 = p0 >= hi ? hi : p0;
    return p1 <= lo ? lo : p1;
}
vec2 rect_bounds(float s, float i) {
    precise float bh = s + -0.5;
    return vec2(mul_dir32(0.5, i, true), mul_dir32(bh, i, false));
}

// u = +-M 2^k exactly; N = M * W (|u W| exact in 37 bits)
void split_mul(float u, int W, out int64_t N, out int k) {
    uint b = floatBitsToUint(u);
    uint e = (b >> 23) & 0xffu;
    uint m = b & 0x7fffffu;
    int64_t M = int64_t(e == 0u ? m : (m | 0x800000u));
    k = e == 0u ? -149 : int(e) - 150;
    N = M * int64_t(W);
    if ((b >> 31) != 0u) N = -N;
}
// floor(double(u) * W) (u finite), as an int clamped to [-2^30, 2^30]
int floor_mul(float u, int W) {
    // 2^-8 <= |u| < 2: u W = hi + lo exactly (f32 product and its error, |hi| < 2^23 so |lo| <= 1/4); floor(u W) is
    // floor(hi), minus 1 where hi is an integer and lo < 0 (same values as below; Python check in the C-04 idea)
    {
        uint e = (floatBitsToUint(u) >> 23) & 0xffu;
        if (e >= 119u && e <= 127u && W <= 4194304) {
            float K = float(W);
            precise float hi = u * K;
            float lo = pfma(u, K, -hi);
            float F = floor(hi);
            return int(F) - (F == hi && lo < 0.0 ? 1 : 0);
        }
    }
    int64_t N; int k;
    split_mul(u, W, N, k);
    if (N == 0l) return 0;
    if (k >= 0) return k > 20 ? (N > 0l ? (1 << 30) : -(1 << 30)) : int(clamp(N << k, -int64_t(1 << 30), int64_t(1 << 30)));
    int s = -k;
    if (s > 50) return N > 0l ? 0 : -1;
    return int(clamp(N >> s, -int64_t(1 << 30), int64_t(1 << 30)));
}
// xf = double(u) * W - 0.5 in f64 (rounded as f64 would), x0 = floor(xf), a = roundEven((xf - x0) * 256) / 256
// coord8 for 2^-16 <= |u| < 2 (s = 142 - e in 15..31) with 32-bit integers only: N = M W (< 2^36) as umulExtended
// (hi, lo), A = N >> s and the class of the dropped bits from lo. Same values as the int64 path below (checked
// against a Python port of it on 355k cases); 0, tiny and large u take the int64 path.
bool coord8_fast(float u, int W, out int x0, out float a) {
    uint e = (floatBitsToUint(u) >> 23) & 0xffu;
    x0 = 0; a = 0.0;
    if (e < 111u || e > 127u || W > 16384) return false;
    // Z = u W 256 - 128 exactly as hi + lo - 128 (the f32 product and its exact error; |hi| < 2^23 so ulp(hi) <= 1/2
    // and |lo| <= 1/4). floor(Z) and round-half-even(Z) come from hi alone, except floor where hi is an integer and the
    // rounding where hi is a half-integer: there lo's sign decides. Same values as the integer form (Python check on
    // 390k cases incl. every tie, tools note in the C-04 idea of the r4 round)
    float K = float(W * 256);
    precise float hi = u * K;
    float lo = pfma(u, K, -hi);
    float F = floor(hi);
    int Zi = int(F) - (F == hi && lo < 0.0 ? 1 : 0) - 128;
    precise float fr = hi - F;
    int R = (fr == 0.5 ? int(F) + (lo > 0.0 ? 1 : (lo < 0.0 ? 0 : (int(F) & 1))) : int(roundEven(hi))) - 128;
    x0 = Zi >> 8;
    a = float(R - (x0 << 8)) * (1.0 / 256.0);
    return true;
}
void coord8(float u, int W, out int x0, out float a) {
    if (coord8_fast(u, W, x0, a)) return;
    int64_t N; int k;
    split_mul(u, W, N, k);
    int t = k + 8;
    int64_t Zi;
    int fcls = 0;   // fraction of Z = N 2^t below the integer part: 0 none, 1 < 1/2, 2 = 1/2, 3 > 1/2
    if (t >= 0) {
        bool big = N != 0l && (k > 40 || abs(N) >= (int64_t(1) << (52 - k)));
        if (big) {   // |u W| >= 2^52: the f64 subtraction of 0.5 rounds to the (even) integer u W
            x0 = N > 0l ? (1 << 30) : -(1 << 30);
            a = 0.0;
            return;
        }
        Zi = (N << t) - 128l;
    } else {
        int s = -t;
        int64_t A;
        if (s > 50) {
            A = N >= 0l ? 0l : -1l;
            fcls = N == 0l ? 0 : (N > 0l ? 1 : 3);
        } else {
            A = N >> s;
            int64_t rem = N - (A << s), hf = int64_t(1) << (s - 1);
            fcls = rem == 0l ? 0 : (rem < hf ? 1 : (rem == hf ? 2 : 3));
        }
        Zi = A - 128l;
    }
    int64_t xi = Zi >> 8;
    int low = int(Zi & 255l);
    int r = low + (fcls == 3 ? 1 : (fcls == 2 ? (low & 1) : 0));
    x0 = int(clamp(xi, -int64_t(1 << 30), int64_t(1 << 30)));
    a = float(r) * (1.0 / 256.0);
}
// coord8 of both axes. For |u| < 4, W <= 4096: u W 256 + 1.5 2^23 has ulp 1 and one rounding, so the fma's bits are
// round-half-even(u W 256) (|u W 256| < 2^22). Where coord8 gives (x0, a = 1) this gives (x0 + 1, 0), the same bilinear.
// Not finite: (0, 0), as sample_tex
int round8(float u, int W) { return floatBitsToInt(pfma(u, float(W * 256), 12582912.0)) - (0x4B400000 + 128); }
void coord2(float u, float v, int W, int H, out int x0, out int y0, out float a, out float b) {
    if (abs(u) < 4.0 && abs(v) < 4.0 && W <= 4096 && H <= 4096) {
        int X = round8(u, W), Y = round8(v, H);
        x0 = X >> 8, y0 = Y >> 8;
        a = float(X & 255) * (1.0 / 256.0), b = float(Y & 255) * (1.0 / 256.0);
        return;
    }
    if (!(isfin(u) && isfin(v))) { u = 0.0; v = 0.0; }
    coord8(u, W, x0, a);
    coord8(v, H, y0, b);
}
#if defined(VIEWS_IN) || defined(VIEW_OUT)
#include "views.glsl"
#endif
// c < 0: packed (runtime): -c = stride in texels * 8 + kind. Kind 1 / 2: an 8-bit RGBA / BGRA texture as copied,
// decoded as the runtime's ingest does (k / 255 by IEEE division), so the same values as its f32 copy. Kind 3: f16
// RGBA (state that only ever holds f16 values: the same values as f32). Kind 4 / 5: an R32F / RG16F texture as copied
// (depth, MVs), (x, 0, 0, 1) / (x, y, 0, 1) as the ingest's 1- / 2-channel f32 copy reads.
vec4 ld8(Img t, int x, int y) {
    uint i = uint(y) * (uint(-t.c) >> 3) + uint(x);
    if (((-t.c) & 7) == 3) {
        uvec2 h = AT(H4Buf, t.a, i, 3);
        return vec4(unpackHalf2x16(h.x), unpackHalf2x16(h.y));
    }
    uint w = AT(UBuf, t.a, i, 2);
    if (((-t.c) & 7) == 4) return vec4(uintBitsToFloat(w), 0.0, 0.0, 1.0);
    if (((-t.c) & 7) == 5) return vec4(unpackHalf2x16(w), 0.0, 1.0);
    vec4 v = vec4(div255(w & 255u), div255((w >> 8) & 255u), div255((w >> 16) & 255u), div255(w >> 24));
    return ((-t.c) & 7) == 2 ? v.zyxw : v;
}
uint u1at(uint64_t t, int i) { return AT(UBuf, t, i, 2); }   // for precise sums, as h2at
// an 8-bit RGBA (kind 1) / BGRA (2) word as the f16 'rz' values of k / 255: k * f32(1 / 255) cut to f16's 10 bits, the same
// for all 256 k (tools/check_div255_rz.py; 1 / 255 is a normal f16)
vec4 un8q(uint w, uint kind) {
    if (kind == 2u) w = (w & 0xFF00FF00u) | ((w >> 16) & 255u) | ((w & 255u) << 16);
    precise vec4 v = vec4(float(w & 255u), float((w >> 8) & 255u), float((w >> 16) & 255u), float(w >> 24)) * uintBitsToFloat(0x3B808081u);
    return uintBitsToFloat(floatBitsToUint(v) & 0xFFFFE000u);
}
vec4 ldv(Img t, int x, int y) {
#ifdef LDV_FAST   // blend_lite of preset C: the state is always f16 RGBA with stride W (c_st = -(W * 8 + 3))
#ifdef STATE8     // the state of the last two frames in 8 bits, alpha 255 = UI
    if (t.c == -1) { uint w = AT(UBuf, t.a, uint(y) * uint(t.w) + uint(x), 2); return vec4(un8q(w, 1u).rgb, float(w >> 31)); }
#endif
    if (t.c == -3) { uvec2 h = AT(H4Buf, t.a, uint(y) * uint(t.w) + uint(x), 3); return vec4(unpackHalf2x16(h.x), unpackHalf2x16(h.y)); }
#endif
#ifdef LOW_RAW   // blend_lite_raw: low0 / low1 are 8-bit copies; as f16 'rz', what the f16 state holds of them
    if (t.c < 0) {
        uint k = uint(-t.c), o = uint(y) * (k >> 3) + uint(x);
        if ((k & 7u) == 3u) { uvec2 h = AT(H4Buf, t.a, o, 3); return vec4(unpackHalf2x16(h.x), unpackHalf2x16(h.y)); }
        return un8q(AT(UBuf, t.a, o, 2), k & 7u);
    }
#endif
    if (t.c < 0) return ld8(t, x, y);
#ifdef VIEWS_IN
    if (t.c >= VIEW) return view_texel(int(t.a), t.c & 255, x, y);
#endif
    uint i = uint(y) * uint(t.w) + uint(x);
    if (t.c == 4) return AT(V4Buf, t.a, i, 4);
    if (t.c == 2) return vec4(AT(V2Buf, t.a, i, 3), 0.0, 1.0);
    return ld(t, x, y);
}
vec4 bilin_at(Img t, int x0, int y0, float a, float b);
// loads for precise sums: glslang takes a buffer read in a precise expression for the object of every write through that buffer
// type and makes what is written precise too; through a function it does not
vec2 h2at(uint64_t t, int i) { return unpackHalf2x16(AT(UBuf, t, i, 2)); }
// texel i of 0x20 (imp_lz.comp): f32, or with k = (scale x, scale y, 1) the game's RG16F MV, scaled here
vec2 mv20(uint64_t a, vec3 k, int i) {
    if (k.z == 0.0) return AT(V2Buf, a, i, 3);
    precise vec2 v = h2at(a, i) * k.xy;
    return v;
}
// sample_tex, same bits
vec4 sample_fast(Img t, float u, float v, int filt) {
    if (filt == 1) {
        if (!(isfin(u) && isfin(v))) { u = 0.0; v = 0.0; }
        int xi = clamp(floor_mul(u, t.w), 0, t.w - 1);
        int yi = clamp(floor_mul(v, t.h), 0, t.h - 1);
        return ldv(t, xi, yi);
    }
    int x0, y0;
    float a, b;
    coord2(u, v, t.w, t.h, x0, y0, a, b);
    return bilin_at(t, x0, y0, a, b);
}
// the bilinear of sample_fast from its tap (x0, y0) and 8-bit weights (a, b)
vec4 bilin_at(Img t, int x0, int y0, float a, float b) {
    int xa = clamp(x0, 0, t.w - 1), xb = clamp(x0 + 1, 0, t.w - 1);
    int ya = clamp(y0, 0, t.h - 1), yb = clamp(y0 + 1, 0, t.h - 1);
    vec4 t00 = ldv(t, xa, ya), t01 = ldv(t, xb, ya), t10 = ldv(t, xa, yb), t11 = ldv(t, xb, yb);
    precise float w00 = (1.0 - a) * (1.0 - b);
    precise float w01 = a * (1.0 - b);
    precise float w10 = (1.0 - a) * b;
    precise float w11 = a * b;
    vec4 r;
    for (int i = 0; i < 4; ++i) {
        precise float p0 = w00 * t00[i];
        precise float p1 = w01 * t01[i];
        precise float p2 = w10 * t10[i];
        precise float p3 = w11 * t11[i];
        precise float s = ((p0 + p1) + p2) + p3;
        r[i] = s;
    }
    return vec4(q16rz2(r.xy), q16rz2(r.zw));
}
// as h2at
f16vec4 h4at(uint64_t t, uint o) { uvec2 q = AT(H4Buf, t, o, 0); return f16vec4(unpackFloat2x16(q.x), unpackFloat2x16(q.y)); }
// sample_fast of a full-size f16 RGBA state: the taps as fma operands (w t + 0 is w t rounded once), and the alpha (the UI mask,
// 0 or 1 a pixel) summed only where a tap has it
vec4 sample_h4(uint64_t st, int W, int H, float u, float v) {
    int x0, y0;
    float a, b;
    coord2(u, v, W, H, x0, y0, a, b);
    uint o = (uint(clamp(y0, 0, H - 1)) * uint(W) + uint(clamp(x0, 0, W - 1))) << 3;
    uint dx = uint(x0) < uint(W - 1) ? 8u : 0u, dy = uint(y0) < uint(H - 1) ? uint(W) << 3 : 0u;
    f16vec4 t0 = h4at(st, o), t1 = h4at(st, o + dx), t2 = h4at(st, o + dy), t3 = h4at(st, o + dx + dy);
    precise float w0 = (1.0 - a) * (1.0 - b), w1 = a * (1.0 - b), w2 = (1.0 - a) * b, w3 = a * b;
    vec4 r = vec4(0.0);
    for (int c = 0; c < 3; ++c) {
        precise float s = ((pfma(w0, float(t0[c]), 0.0) + pfma(w1, float(t1[c]), 0.0)) + pfma(w2, float(t2[c]), 0.0)) + pfma(w3, float(t3[c]), 0.0);
        r[c] = s;
    }
    if (t0.w != float16_t(0.0) || t1.w != float16_t(0.0) || t2.w != float16_t(0.0) || t3.w != float16_t(0.0)) {
        precise float s = ((w0 * float(t0.w) + w1 * float(t1.w)) + w2 * float(t2.w)) + w3 * float(t3.w);
        r.w = s;
    }
    return vec4(q16rz2(r.xy), q16rz2(r.zw));
}
// bilin_at of an f16 x 2 image
vec2 bilin_h2(uint64_t t, int W, int H, int x0, int y0, float a, float b) {
    int xa = clamp(x0, 0, W - 1), xb = clamp(x0 + 1, 0, W - 1), ya = clamp(y0, 0, H - 1) * W, yb = clamp(y0 + 1, 0, H - 1) * W;
    precise float w0 = (1.0 - a) * (1.0 - b), w1 = a * (1.0 - b), w2 = (1.0 - a) * b, w3 = a * b;
    vec2 t0 = h2at(t, ya + xa), t1 = h2at(t, ya + xb), t2 = h2at(t, yb + xa), t3 = h2at(t, yb + xb);
    precise vec2 s = ((w0 * t0 + w1 * t1) + w2 * t2) + w3 * t3;
    return q16rz2(s);
}
// qun8 without the f64 branch of fdiv(0, 255)
float qun8f(float x) {
    precise float y = sat(x) * 255.0;
    float k = roundEven(y);
    return div255(uint(k));
}
// qun8 as RGBA8 bytes (k = roundEven(clamp(nan_to_num(x)) * 255); qun8 = k / 255)
uint unorm8_pack(vec4 x) {
    uint r = 0u;
    for (int i = 0; i < 4; ++i) {
        precise float y = sat(x[i]) * 255.0;
        r |= uint(roundEven(y)) << (8 * i);
    }
    return r;
}

// store of a full-size RGBA state pixel i: f32, or f16 when c is a packed f16 code (values already f16)
void stv(uint64_t a, int c, int i, vec4 v) {
    if (c < 0) {
        AT(H4Buf, a, i, 3) = uvec2(packHalf2x16(v.xy), packHalf2x16(v.zw));
    } else AT(V4Buf, a, i, 4) = v;
}
// the same storing q16rz(v): packHalf2x16 is that rounding already (q16rz2), so the f16 store takes v as it is
void stvq(uint64_t a, int c, int i, vec4 v) {
    if (c < 0) {
        AT(H4Buf, a, i, 3) = uvec2(packHalf2x16(v.xy), packHalf2x16(v.zw));
    } else AT(V4Buf, a, i, 4) = vec4(q16rz2(v.xy), q16rz2(v.zw));
}
