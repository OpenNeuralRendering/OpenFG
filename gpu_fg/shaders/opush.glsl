// SPDX-License-Identifier: GPL-3.0-or-later
// OutputPush (mode 0, not final) and OutputPushFine (modes 1, 2; n = 10..13, L = n - 9) of ref/kernels/interm.py, one workgroup
// per 16x16 block as the DLL: the two shared windows push1 (100) / push2 (36) start as NaN and keep stale cells
// between stages; reads outside the array or of unwritten cells are NaN (_gather).
// mode 0: L0..L4 = Q..Q+4 (f16 x 4); P0..P5 pulled in the workgroup from the 32x32 corner of L4; Qo = pushed Q (f16
//         RNE), (W, H) = size of Q.
// mode 1: L1 .. L(L - 1) = levels, L(L) = pushed level L (f16 x 4), (W, H) full size; out = qun8(mask > 0 ? pushed : color).
// mode 2: as 1, out = RGBA8 that already holds qun8(color); only pixels with mask > 0 are written.
// PUSH (each .comp that includes this file): 0 all the modes; the runtime's preset A takes 1 to 3:
// 1 the pyramid P0..P5 of mode 0, the same for every workgroup, once into top; 2 the rest of mode 0, reading it;
// 3 mode 2 alone (without mode 0's shared memory), only in the blocks with a hole (hf, a word per block, pull_out.comp),
//   straight into the output texture's 8-bit format (rows pitch bytes apart, bgr = 1: BGRA)
#if PUSH != 0
#define HW_FTZ
#endif
#include "fg_common.glsl"
#include "interm_common.glsl"
layout(local_size_x = 256) in;
layout(push_constant, scalar) uniform P {
    uint64_t L0, L1, L2, L3, L4, Qo, color, mask, out_;
    int W, H, mode, n;
#if PUSH != 0
    uint64_t top, hf;
    uint pitch;
    int bgr;
#endif
} p;

layout(buffer_reference, scalar, buffer_reference_align = 8) buffer U2Buf { uvec2 v[]; };
#if PUSH != 1
shared vec4 push1[100], push2[36];
#endif
#if PUSH < 2
shared vec4 s0[1024], s1[256], s2[64], s3[16], s4[4], s5[1];
#endif

#define NAN_ uintBitsToFloat(0x7fc00000u)
int cdiv(int a, int k) { return (a + (1 << k) - 1) >> k; }
int idiv2(int x) { return (x + (x < 0 ? 1 : 0)) >> 1; }
uint64_t lev(int k) { return k == 0 ? p.L0 : k == 1 ? p.L1 : k == 2 ? p.L2 : k == 3 ? p.L3 : p.L4; }
vec4 fetch_level(int k, int X, int Y, int w, int h) {
    if (X < 0 || Y < 0 || X >= w || Y >= h) return vec4(0);
    uvec2 q = U2Buf(lev(k)).v[Y * w + X];
    return vec4(unpackHalf2x16(q.x), unpackHalf2x16(q.y));
}
#if PUSH != 1
vec4 tab(int which, int i) {
    if (which == 1) return (i >= 0 && i < 100) ? push1[i] : vec4(NAN_);
    return (i >= 0 && i < 36) ? push2[i] : vec4(NAN_);
}
// 9/16, 3/16, 3/16, 1/16 of the coarser window
vec4 upsample(int which, int ox, int oy, int stride, int X, int Y, int hi) {
    int bx = idiv2(X), by = idiv2(Y);
    int nx = clamp(bx + ((X & 1) == 1 ? 1 : -1), 0, hi), ny = clamp(by + ((Y & 1) == 1 ? 1 : -1), 0, hi);
    vec3 num = vec3(0);
    float den = 0.0;
    ivec2 at[4] = ivec2[4](ivec2(bx, by), ivec2(nx, by), ivec2(bx, ny), ivec2(nx, ny));
    float kk[4] = float[4](0.5625, 0.1875, 0.1875, 0.0625);
    for (int j = 0; j < 4; ++j) {
        vec4 v = tab(which, (at[j].x - ox) + stride * (at[j].y - oy));
        for (int c = 0; c < 3; ++c) num[c] = ifma(imul(v[c], v.w), kk[j], num[c]);
        den = ifma(v.w, kk[j], den);
    }
    return vec4(num, den);
}
float clamp_den(float d) { return d <= EPS_W ? EPS_W : (d >= 1.0 ? 1.0 : d); }
vec4 combine(vec4 own, vec4 nd) {
    if (own.w > 0.0 || isnan(own.w)) return own;
    float rc = ircp(clamp_den(nd.w));   // idiv(a, b) = imul(a, ircp(b)): one rcp for the three
    return vec4(imul(nd.x, rc), imul(nd.y, rc), imul(nd.z, rc), nd.w);
}
#endif
vec4 norm(vec4 s, int k) {
    float rd = ircp(ifmax(EPS_W, s.w));
    return vec4(imul(s.x, rd), imul(s.y, rd), imul(s.z, rd), idiv(s.w, float(1 << (2 * k))));
}
#if PUSH != 1
// P[k] (32 >> k square), NaN outside (unwritten shared)
vec4 slot(int k, int X, int Y) {
    int n = 32 >> k;
    if (X < 0 || Y < 0 || X >= n || Y >= n) return vec4(NAN_);
    int i = Y * n + X;
#if PUSH == 0
    return norm(k == 0 ? s0[i] : k == 1 ? s1[i] : k == 2 ? s2[i] : s3[i], k);
#else
    return AT(V4Buf, p.top, (k == 0 ? 0 : k == 1 ? 1024 : k == 2 ? 1280 : 1344) + i, 4);
#endif
}
vec4 own_of(int kind, int X, int Y) {   // kind < 0: slot(-kind - 1); else level kind (zeros outside)
    if (kind < 0) return slot(-kind - 1, X, Y);
    return fetch_level(kind, X, Y, cdiv(p.W, kind), cdiv(p.H, kind));
}
// one level: window cols x (T / cols) at the destination level, origin (C >> shift_dst) - 1
void stage(int src, int CX, int CY, int ssrc, int stride, int sdst, int cols, int T, int hi, int kind) {
    int t = int(gl_LocalInvocationIndex);
    vec4 r = vec4(0);
    if (t < T) {
        int X = (CX >> sdst) + t % cols - 1, Y = (CY >> sdst) + t / cols - 1;
        vec4 nd = upsample(src, (CX >> ssrc) - 1, (CY >> ssrc) - 1, stride, X, Y, hi);
        r = combine(own_of(kind, X, Y), nd);
    }
    barrier();
    if (t < T) {
        if (src == 1) push2[t] = r; else push1[t] = r;
    }
    barrier();
}
#endif
vec4 add4(vec4 a, vec4 b) { return vec4(iadd(a.x, b.x), iadd(a.y, b.y), iadd(a.z, b.z), iadd(a.w, b.w)); }

void main() {
    int t = int(gl_LocalInvocationIndex);
#if PUSH == 3
    if (AT(UBuf, p.hf, gl_WorkGroupID.x, 2) == 0u) return;
#endif
#if PUSH != 1
    int nbx = cdiv(p.W, 4);
    int CX = int(gl_WorkGroupID.x % uint(nbx)) * 16, CY = int(gl_WorkGroupID.x / uint(nbx)) * 16;
    if (t < 100) push1[t] = vec4(NAN_);
    if (t < 36) push2[t] = vec4(NAN_);
#endif
#if PUSH != 3
    const vec4 Z = vec4(0);
    if (PUSH != 0 || p.mode == 0) {
#if PUSH < 2
        int w4 = cdiv(p.W, 4), h4 = cdiv(p.H, 4);
        for (int i = t; i < 1024; i += 256) {
            vec4 v = fetch_level(4, i % 32, i / 32, w4, h4);
            s0[i] = vec4(imul(v.x, v.w), imul(v.y, v.w), imul(v.z, v.w), v.w);
        }
        barrier();
        {   // s1: vertical first, + 0
            int x = t % 16, y = t / 16;
            vec4 a00 = s0[(2 * y) * 32 + 2 * x], a10 = s0[(2 * y + 1) * 32 + 2 * x];
            vec4 a01 = s0[(2 * y) * 32 + 2 * x + 1], a11 = s0[(2 * y + 1) * 32 + 2 * x + 1];
            s1[t] = add4(add4(add4(a00, Z), a10), add4(add4(a01, Z), a11));
        }
        barrier();
        if (t < 64) {
            int x = t % 8, y = t / 8;
            vec4 a00 = s1[(2 * y) * 16 + 2 * x], a10 = s1[(2 * y + 1) * 16 + 2 * x];
            vec4 a01 = s1[(2 * y) * 16 + 2 * x + 1], a11 = s1[(2 * y + 1) * 16 + 2 * x + 1];
            s2[t] = add4(add4(add4(a00, Z), a10), add4(add4(a01, Z), a11));
        }
        barrier();
        if (t < 16) {
            int x = t % 4, y = t / 4;
            vec4 a00 = s2[(2 * y) * 8 + 2 * x], a01 = s2[(2 * y) * 8 + 2 * x + 1];
            vec4 a10 = s2[(2 * y + 1) * 8 + 2 * x], a11 = s2[(2 * y + 1) * 8 + 2 * x + 1];
            s3[t] = add4(add4(add4(a00, Z), add4(a01, Z)), add4(add4(a10, Z), add4(a11, Z)));
        }
        barrier();
        if (t < 4) {
            int x = t % 2, y = t / 2;
            s4[t] = add4(add4(s3[(2 * y) * 4 + 2 * x], s3[(2 * y) * 4 + 2 * x + 1]),
                         add4(s3[(2 * y + 1) * 4 + 2 * x], s3[(2 * y + 1) * 4 + 2 * x + 1]));
        }
        barrier();
        if (t == 0) s5[0] = add4(add4(s4[0], s4[1]), add4(s4[2], s4[3]));
        barrier();
#if PUSH == 1
        for (int i = t; i < 1024; i += 256) AT(V4Buf, p.top, i, 4) = norm(s0[i], 0);
        AT(V4Buf, p.top, 1024 + t, 4) = norm(s1[t], 1);
        if (t < 64) AT(V4Buf, p.top, 1280 + t, 4) = norm(s2[t], 2);
        if (t < 16) AT(V4Buf, p.top, 1344 + t, 4) = norm(s3[t], 3);
        if (t < 4) AT(V4Buf, p.top, 1360 + t, 4) = s4[t].w <= 0.0 ? norm(s5[0], 5) : norm(s4[t], 4);
        return;
#else
        if (t < 4) push2[t] = s4[t].w <= 0.0 ? norm(s5[0], 5) : norm(s4[t], 4);
#endif
#else
        barrier();
        if (t < 4) push2[t] = AT(V4Buf, p.top, 1360 + t, 4);
#endif
#if PUSH != 1
        barrier();
        // P3 from the 2x2 (index bx + 2 by, origin 0), then P2, P1, P0 in 3x3 windows, then Q+3 .. Q+1
        {
            vec4 r = vec4(0);
            if (t < 9) {
                int X = (CX >> 7) + t % 3 - 1, Y = (CY >> 7) + t / 3 - 1;
                r = combine(slot(3, X, Y), upsample(2, 0, 0, 2, X, Y, 1));
            }
            barrier();
            if (t < 9) push1[t] = r;
            barrier();
        }
        stage(1, CX, CY, 7, 3, 6, 3, 9, 3, -3);
        stage(2, CX, CY, 6, 3, 5, 3, 9, 7, -2);
        stage(1, CX, CY, 5, 3, 4, 3, 9, 15, -1);
        stage(2, CX, CY, 4, 3, 3, 4, 16, 31, 3);
        stage(1, CX, CY, 3, 4, 2, 6, 36, 63, 2);
        stage(2, CX, CY, 2, 6, 1, 10, 100, 127, 1);
        int X = CX + (t & 15), Y = CY + (t >> 4);
        vec4 nd = upsample(1, (CX >> 1) - 1, (CY >> 1) - 1, 10, X, Y, 511);
        if (X < p.W && Y < p.H) {
            vec4 own = fetch_level(0, X, Y, p.W, p.H);
            vec4 r = combine(own, nd);
#if PUSH == 0
            uint o = 4u * uint(Y * p.W + X);
            for (int c = 0; c < 4; ++c) HBuf(p.Qo).v[o + uint(c)] = uint16_t(if16_bits(r[c]));
#else
            AT(H4Buf, p.Qo, Y * p.W + X, 3) = uvec2(f16pk(r.xy), f16pk(r.zw));
#endif
        }
        return;
#endif
    }
#endif
#if PUSH == 0 || PUSH == 3
    // PushFine (modes 1, 2): level L in an S x S window (push1 when n - 1 is odd), then down to level 1
    const int L = p.n - 9, S = (16 >> L) + 2;
    barrier();
    if (t < S * S) {
        vec4 v = fetch_level(L, (CX >> L) + t % S - 1, (CY >> L) + t / S - 1, cdiv(p.W, L), cdiv(p.H, L));
        if (((p.n - 1) & 1) != 0) push1[t] = v; else push2[t] = v;
    }
    barrier();
    if (L >= 4) stage(2, CX, CY, 4, 3, 3, 4, 16, (1 << (p.n - 4)) - 1, 3);
    if (L >= 3) stage(1, CX, CY, 3, 4, 2, 6, 36, (1 << (p.n - 3)) - 1, 2);
    if (L >= 2) stage(2, CX, CY, 2, 6, 1, 10, 100, (1 << (p.n - 2)) - 1, 1);
    int X = CX + (t & 15), Y = CY + (t >> 4);
    vec4 nd = upsample(1, (CX >> 1) - 1, (CY >> 1) - 1, 10, X, Y, (1 << p.n) - 1);
    if (X >= p.W || Y >= p.H) return;
    uint o = uint(Y * p.W + X);
#if PUSH == 3
    if (AT(FBuf, p.mask, o, 2) > 0.0) {
        float rc = ircp(clamp_den(nd.w));
        vec4 c = vec4(imul(nd.x, rc), imul(nd.y, rc), imul(nd.z, rc), 1.0);
        AT(UBuf, p.out_, uint(Y) * (p.pitch >> 2) + uint(X), 2) = unorm8_pack(p.bgr != 0 ? c.zyxw : c);
    }
#else
    if (p.mode == 2) {   // out_ = RGBA8 frame already holding qun8(color) (opull o8): only the holes change
        if (ftz(FBuf(p.mask).v[o]) > 0.0) {
            float rc = ircp(clamp_den(nd.w));
            UBuf(p.out_).v[o] = unorm8_pack(vec4(imul(nd.x, rc), imul(nd.y, rc), imul(nd.z, rc), 1.0));
        }
        return;
    }
    vec4 r = vec4(FBuf(p.color).v[4u * o], FBuf(p.color).v[4u * o + 1u], FBuf(p.color).v[4u * o + 2u], FBuf(p.color).v[4u * o + 3u]);
    if (ftz(FBuf(p.mask).v[o]) > 0.0) {
        float rc = ircp(clamp_den(nd.w));
        r = vec4(imul(nd.x, rc), imul(nd.y, rc), imul(nd.z, rc), 1.0);
    }
    for (int c = 0; c < 4; ++c) FBuf(p.out_).v[4u * o + uint(c)] = qun8(r[c]);
#endif
#endif
}
