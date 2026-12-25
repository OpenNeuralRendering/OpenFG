// SPDX-License-Identifier: GPL-3.0-or-later
// ldv with one more kind, c > 255: a 10-bit / FP16 / RGB9E5 texture as copied, c = F_* | xfer << 8 | (row pitch / 4) << 12,
// decoded in place as runtime/shaders/ingest.comp decodes it into f32
#include "hdr.glsl"
vec4 ldw(Img t, int x, int y, float pw) {
    if (t.c <= 255) return ldv(t, x, y);
    int fmt = t.c & 255, xfer = (t.c >> 8) & 15;
    uint row = uint(y) * uint(t.c >> 12);
    vec4 v = vec4(0, 0, 0, 1);
#ifdef VIEWS_IN
    if (t.c >= VIEW) v = view_texel(int(t.a), fmt, x, y);
    else
#endif
    if (fmt == 4) {
        uvec2 h = AT(H4Buf, t.a + uint64_t(row) * 4ul, x, 3);
        v = vec4(unpackHalf2x16(h.x), unpackHalf2x16(h.y));
    } else {
        uint w = AT(UBuf, t.a, row + uint(x), 2);
        if (fmt == 13) v.xyz = vec3(float(w & 511u), float((w >> 9) & 511u), float((w >> 18) & 511u)) * exp2(float(int(w >> 27) - 24));
        else {
            v = vec4(fdiv(float(w & 1023u), 1023.0), fdiv(float((w >> 10) & 1023u), 1023.0), fdiv(float((w >> 20) & 1023u), 1023.0), fdiv(float(w >> 30), 3.0));
            if (fmt == 14) v = v.zyxw;
        }
    }
    if (pw != PW) {
        if (xfer == 5) v.xyz = hdr10_to_work_pw(v.xyz, pw);
        else if (xfer != 0) v.xyz = scrgb_to_work_pw(v.xyz, xfer, pw);
    } else if (xfer == 5) v.xyz = hdr10_to_work(v.xyz);
    else if (xfer != 0) v.xyz = scrgb_to_work(v.xyz, xfer);
    return v;
}
