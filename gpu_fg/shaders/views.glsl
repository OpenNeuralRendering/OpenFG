// SPDX-License-Identifier: GPL-3.0-or-later
// The *_v kernels: the game's textures through set 0 (runtime/src/gpu.hpp kViewIn / kViewOut) instead of copies. An Img
// with VIEW in its code is the texture game_in[a], code F_* | xfer << 8 | VIEW; its texels are the values the copy's decode
// gives (a unorm code is taken back from the fetched value and divided as there). views_check_v tests both ways at create.
layout(set = 0, binding = 0) uniform texture2D game_in[5];
layout(set = 0, binding = 1) uniform writeonly image2D game_out[5];
const int VIEW = 1 << 30;

vec4 view_texel(int s, int fmt, int x, int y) {
    vec4 t = texelFetch(game_in[s], ivec2(x, y), 0);
    if (fmt <= 2) {   // BGRA8: the view swaps
        uvec4 k = uvec4(roundEven(t * 255.0));
        return vec4(div255(k.x), div255(k.y), div255(k.z), div255(k.w));
    }
    if (fmt == 3) {
        vec4 k = roundEven(t * vec4(1023.0, 1023.0, 1023.0, 3.0));
        return vec4(fdiv(k.x, 1023.0), fdiv(k.y, 1023.0), fdiv(k.z, 1023.0), fdiv(k.w, 3.0));
    }
    return t;
}
// unorm codes k of n: a value the typed store turns into them
vec4 view_unorm(uvec4 k, vec4 n) { return (vec4(k) + 0.25) / n; }
