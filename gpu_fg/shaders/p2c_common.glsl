// SPDX-License-Identifier: GPL-3.0-or-later
// Shared pieces of EstimatePrev2CurrScatter and Prev2CurrUnpackPull (ref/kernels/prev2curr.py _decode_depth,
// _lin_depth, _reproject, _cam_motion).
float lin_depth(float d, float scale, int inverted) {
    precise float t = inverted != 0 ? d : 1.0 - d;
    precise float r = frcp(max(t, 1e-7)) * scale;
    return r;
}
// -> (depth, ox, oy)
vec3 decode_depth(uint r, vec2 off) {
    bool center = (r & 0x60000000u) == 0u;
    uint m = center ? 0x80000000u : 0x20000000u;
    bool p5 = (m & r) == 0u;
    float d = uintBitsToFloat((r & 0x1FFFFFFFu) | (p5 ? 0u : 0x20000000u));
    uint xbit = (p5 ? 1u : 0x40000000u) & r;
    float ox = xbit == 0u ? -off.x : off.x;
    float oy = (r & 0x80000000u) != 0u ? off.y : -off.y;
    if (center) { ox = 0.0; oy = 0.0; }
    return vec3(d, ox, oy);
}
// M row-major 4x4 at address; -> X, Y, cx, cy, cw
void reproject(float u, float v, float ox, float oy, float d, uint64_t Ma, out float X, out float Y, out float cx,
               out float cy, out float cw) {
    FBuf M = FBuf(Ma);
    precise float uo = u + ox;
    X = pfma(uo, 2.0, -1.0);
    precise float t = v + oy;
    precise float tt = t + t;
    precise float Yp = 1.0 - tt;
    Y = Yp;
    precise float a0 = Y * M.v[4], a1 = Y * M.v[5], a3 = Y * M.v[7];
    precise float x0 = pfma(M.v[8], d, pfma(X, M.v[0], a0)) + M.v[12];
    precise float y0 = pfma(M.v[9], d, pfma(X, M.v[1], a1)) + M.v[13];
    precise float w0 = pfma(M.v[11], d, pfma(X, M.v[3], a3)) + M.v[15];
    cx = x0; cy = y0; cw = w0;
}
vec2 cam_motion(float X, float Y, float cx, float cy, float cw, int W, int H) {
    float aw = abs(cw);
    precise float sx = float(W) * -0.5, sy = float(H) * 0.5;
    precise float mx = (X - fdiv(cx, aw)) * sx;
    precise float my = (Y - fdiv(cy, aw)) * sy;
    bool bad = !(cw > 0.0);
    return bad ? vec2(10000.0) : vec2(mx, my);
}
int trunc_s32(float x) {
    if (isnan(x)) return 0;
    if (x >= 2147483647.0) return 2147483647;
    if (x <= -2147483648.0) return -2147483647 - 1;
    return int(trunc(x));
}
