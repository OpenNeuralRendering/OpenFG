// SPDX-License-Identifier: GPL-3.0-or-later
// PTX-style f32 arithmetic of ref/kernels/interm.py (OutputPull / Push chain, presets A/B): .ftz on the inputs and
// the result of every op, rcp / ex2 correctly rounded (the reference's f64 value rounded to f32), div = a * rcp(b).
// Include after fg_common.glsl.
const float FLT_MIN_ = 1.1754943508222875e-38;
#define EPS_W uintBitsToFloat(0x2B8CBCCCu)
#define NEG_LOG2E uintBitsToFloat(0xBFB8AA3Bu)

#ifdef HW_FTZ   // the driver's f32 mode flushes denormals already, and 1 / b is correctly rounded for a normal b and result (tools/check_rcp.py)
#define ftz(x) (x)
float ircp(float a) { precise float r = 1.0 / a; return r; }
#endif
bool signbit_(float x) { return (floatBitsToUint(x) & 0x80000000u) != 0u; }
#ifndef HW_FTZ
float ftz(float x) { return abs(x) < FLT_MIN_ ? uintBitsToFloat(floatBitsToUint(x) & 0x80000000u) : x; }
vec3 ftz(vec3 v) { return vec3(ftz(v.x), ftz(v.y), ftz(v.z)); }
vec4 ftz(vec4 v) { return vec4(ftz(v.x), ftz(v.y), ftz(v.z), ftz(v.w)); }
#endif

float iadd(float a, float b) { precise float r = ftz(a) + ftz(b); return ftz(r); }
float isub(float a, float b) { precise float r = ftz(a) - ftz(b); return ftz(r); }
float imul(float a, float b) { precise float r = ftz(a) * ftz(b); return ftz(r); }
float ifma(float a, float b, float c) { return ftz(pfma(ftz(a), ftz(b), ftz(c))); }
#ifndef HW_FTZ
float ircp(float a) { return ftz(fdiv(1.0, ftz(a))); }
#endif
float idiv(float a, float b) { return imul(a, ircp(b)); }
float ifmax(float a, float b) { return fmaxn(ftz(a), ftz(b)); }
float ifmin(float a, float b) { return fminn(ftz(a), ftz(b)); }
float isat(float x) { x = ftz(x); return isnan(x) ? 0.0 : clamp(x, 0.0, 1.0); }

// 2^a correctly rounded to f32 (the reference: np.exp2 in f64, then f32), ftz
float iex2(float a) {
    a = ftz(a);
    if (isnan(a)) return a;
    if (a >= 128.0) return uintBitsToFloat(0x7f800000u);
    if (a < -127.0) return 0.0;                     // below FLT_MIN: flushed
    double n = floor(double(a));
    double f = (double(a) - n) * 0.6931471805599453094lf;   // e^(f ln2), 0 <= f < 0.694
    // Taylor to degree 20 (error < 1e-19 relative)
    double s = 1.0lf;
    for (int k = 20; k >= 1; --k) s = 1.0lf + s * f / double(k);
    return ftz(float(ldexp(s, int(n))));
}

// cvt.r*i.s32.f32 with saturation (NaN -> 0); floor / trunc of an f32 is exact in f32, no f64 needed
int sat_i(float d) { return d >= 2147483648.0 ? 2147483647 : (d < -2147483648.0 ? int(0x80000000u) : int(d)); }
int ifloor_i(float x) { x = ftz(x); return isnan(x) ? 0 : sat_i(floor(x)); }
int itrunc_i(float x) { x = ftz(x); return isnan(x) ? 0 : sat_i(trunc(x)); }
// f16 RNE of ftz(x), as interm.f16
uint if16_bits(float x) { return f16_rn_bits(ftz(x)); }
