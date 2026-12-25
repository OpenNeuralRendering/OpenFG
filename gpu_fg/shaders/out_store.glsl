// SPDX-License-Identifier: GPL-3.0-or-later
// A generated pixel in the output texture's format, rows `pitch` bytes apart, for CopyTextureRegion (blend_lite writes
// the frame this way; pack_a for preset A). Needs fg_common.glsl and hdr.glsl.
const int F_RGBA8 = 1, F_BGRA8 = 2, F_RGB10A2 = 3, F_RGBA16F = 4, F_RGB9E5 = 13, F_BGR10A2 = 14;

// DXGI_FORMAT_R9G9B9E5_SHAREDEXP / VK_FORMAT_E5B9G9R9_UFLOAT_PACK32 encoder (OpenGL/DXGI spec)
uint encode_rgb9e5(vec3 c) {
    const float MAX_VAL = 65408.0;   // 511 * 2^(31 - 24)
    vec3 v = clamp(mix(c, vec3(0.0), isnan(c)), 0.0, MAX_VAL);
    float mx = max(v.r, max(v.g, v.b));
    if (mx <= 0.0) return 0u;
    int exp_s = clamp(int(floor(log2(mx))) + 16, 0, 31);
    float denom = exp2(float(exp_s - 24));
    if (int(floor(mx / denom + 0.5)) >= 512) {
        exp_s = min(exp_s + 1, 31);
        denom = exp2(float(exp_s - 24));
    }
    uvec3 m = min(uvec3(floor(v / denom + 0.5)), uvec3(511u));
    return m.r | (m.g << 9) | (m.b << 18) | (uint(exp_s) << 27);
}

// 10-bit and HDR outputs from the f32 frame c (no 8-bit step); xfer 5: the HDR10 working space back to PQ codes,
// 1..3: the scRGB working space back to scRGB
void store_wide(uint64_t dst, uint pitch, int x, int y, int fmt, int xfer, float pw, vec3 c) {
#ifndef VIEW_OUT
    uint o = uint(y) * pitch;
#endif
    if (xfer == 5) c = pw != PW ? work_to_hdr10_pw(c, pw) : work_to_hdr10(c);
    else if (xfer != 0) c = pw != PW ? work_to_scrgb_pw(c, xfer, pw) : work_to_scrgb(c, xfer);
#ifdef VIEW_OUT   // dst = 1 + the output's view: the same codes, stored by it
    if (fmt == F_RGBA16F) imageStore(game_out[int(dst) - 1], ivec2(x, y), vec4(q16rz2(c.xy), q16rz2(vec2(c.z, 1.0))));
    else imageStore(game_out[int(dst) - 1], ivec2(x, y), view_unorm(uvec4(roundEven(clamp(c, 0.0, 1.0) * 1023.0), 3u), vec4(1023.0, 1023.0, 1023.0, 3.0)));
#else
    if (fmt == F_RGBA16F) {
        uint q = (o >> 2) + 2u * uint(x);
        UBuf(dst).v[q] = packHalf2x16(c.xy);
        UBuf(dst).v[q + 1u] = packHalf2x16(vec2(c.z, 1.0));
    } else if (fmt == F_RGB9E5) {
        UBuf(dst).v[(o >> 2) + uint(x)] = encode_rgb9e5(c);
    } else {
        uvec3 k = uvec3(roundEven(clamp(fmt == F_BGR10A2 ? c.zyx : c, 0.0, 1.0) * 1023.0));
        UBuf(dst).v[(o >> 2) + uint(x)] = k.x | (k.y << 10) | (k.z << 20) | 0xC0000000u;
    }
#endif
}
