// SPDX-License-Identifier: GPL-3.0-or-later
// DL2 custom_upsample_hf of the stage-0 heads + k_central_block for one pixel (ref/dl2net.py central_block, up2):
// u = up2(o) (8 channels [U0 4 | U1 1 | U2 3]), ch = [warp(e1, U0[0:2]) 4 | warp(e2, U0[2:4]) 4 | U0 4 | U1 1 | e0 1 |
// U2 3 | t]. warp: backward bilinear at (x + 2 fx, y + 2 fy), all in f16, floor, indices clamped. Used by
// convf.comp UPIN 4 (fused into the input of b1_c0).

layout(buffer_reference, scalar, buffer_reference_align = 16) buffer OfgU4 { uvec4 v; };
layout(buffer_reference, scalar, buffer_reference_align = 8) buffer OfgU2 { uvec2 v; };
#define OFG_U4(buf, px) OfgU4(uint64_t(buf) + uint64_t(px) * 16ul).v
#define OFG_U2(buf, px) OfgU2(uint64_t(buf) + uint64_t(px) * 8ul).v

// up2 (ref/dl2net.py up2): source rows / cols and f16 weights of output coordinate d of an input of size n
void up2_axis(int d, int n, out int i0, out int i1, out float16_t w0, out float16_t w1) {
    precise float s = (float(d) - 0.5) * 0.5;
    i0 = max(int(trunc(s)), 0);
    precise float s1 = s + 1.0;
    i1 = int(trunc(s1));
    if (i1 >= n) i0 = i1 = n - 1;
    if (s < 0.0) i0 = i1 = 0;
    precise float a = s - float(i0);
    precise float b = (float(i0) - s) + 1.0;
    w1 = float16_t(a);
    w0 = float16_t(b);
}

void central_warp(F16Buf img, int H, int W, int px, int py, float16_t fx, float16_t fy, out float16_t r4[4]) {
    precise float16_t sx = float16_t(px) + float16_t(2.0) * fx;
    precise float16_t sy = float16_t(py) + float16_t(2.0) * fy;
    float16_t fx0 = floor(sx), fy0 = floor(sy);
    precise float16_t a = sx - fx0;
    precise float16_t b = sy - fy0;
    int x0 = int(clamp(float(fx0), 0.0, float(W - 1))), x1 = int(clamp(float(fx0) + 1.0, 0.0, float(W - 1)));
    int y0 = int(clamp(float(fy0), 0.0, float(H - 1))), y1 = int(clamp(float(fy0) + 1.0, 0.0, float(H - 1)));
    float16_t one = float16_t(1.0);
    precise float16_t w00 = (one - a) * (one - b);
    precise float16_t w01 = a * (one - b);
    precise float16_t w10 = (one - a) * b;
    precise float16_t w11 = a * b;
    // 4 channels = 8 bytes per pixel: one load each
    f16vec4 p00 = f16vec4(unpackFloat2x16(OFG_U2(img, y0 * W + x0).x), unpackFloat2x16(OFG_U2(img, y0 * W + x0).y));
    f16vec4 p01 = f16vec4(unpackFloat2x16(OFG_U2(img, y0 * W + x1).x), unpackFloat2x16(OFG_U2(img, y0 * W + x1).y));
    f16vec4 p10 = f16vec4(unpackFloat2x16(OFG_U2(img, y1 * W + x0).x), unpackFloat2x16(OFG_U2(img, y1 * W + x0).y));
    f16vec4 p11 = f16vec4(unpackFloat2x16(OFG_U2(img, y1 * W + x1).x), unpackFloat2x16(OFG_U2(img, y1 * W + x1).y));
    for (int c = 0; c < 4; ++c) {
        precise float16_t r = w00 * p00[c];
        r = r + w01 * p01[c];
        r = r + w10 * p10[c];
        r = r + w11 * p11[c];
        r4[c] = r;
    }
}

void central_px(F16Buf e0, F16Buf e1, F16Buf e2, F16Buf o, int H, int W, float t, int py, int px,
                out float16_t ch[18], out float16_t u[8]) {
    int Hi = H / 2, Wi = W / 2, y0, y1, x0, x1;
    float16_t wy0, wy1, wx0, wx1;
    up2_axis(py, Hi, y0, y1, wy0, wy1);
    up2_axis(px, Wi, x0, x1, wx0, wx1);
    // 8 channels = 16 bytes per pixel: one load each
    uvec4 qa = OFG_U4(o, y0 * Wi + x0), qb = OFG_U4(o, y0 * Wi + x1), qc = OFG_U4(o, y1 * Wi + x0), qd = OFG_U4(o, y1 * Wi + x1);
    for (int c = 0; c < 8; ++c) {
        float16_t a = unpackFloat2x16(qa[c >> 1])[c & 1], b = unpackFloat2x16(qb[c >> 1])[c & 1];
        float16_t cc = unpackFloat2x16(qc[c >> 1])[c & 1], d = unpackFloat2x16(qd[c >> 1])[c & 1];
        precise float16_t top = wy0 * (wx0 * a + wx1 * b);
        precise float16_t bot = wy1 * (wx0 * cc + wx1 * d);
        precise float16_t v = top + bot;
        u[c] = v;
    }
    float16_t r4[4];
    central_warp(e1, H, W, px, py, u[0], u[1], r4);
    for (int c = 0; c < 4; ++c) ch[c] = r4[c];
    central_warp(e2, H, W, px, py, u[2], u[3], r4);
    for (int c = 0; c < 4; ++c) ch[4 + c] = r4[c];
    for (int c = 0; c < 5; ++c) ch[8 + c] = u[c];
    ch[13] = e0.v[py * W + px];
    for (int c = 0; c < 3; ++c) ch[14 + c] = u[5 + c];
    ch[17] = float16_t(t);
}
