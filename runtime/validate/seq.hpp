// SPDX-License-Identifier: GPL-3.0-or-later
// OFG_VAL_SEQ="f,hudless,ui;...": from frame f on, what the host gives (both validators), until the next entry.
//   hudless: 1 as the backbuffer, 0 none, 2 half its width and height, 3 the other 32-bit format (8 / 10 bits); ui: 1 / 0
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

struct Seq {
    int hl = 1, ui = 1;
};
inline Seq seq_at(int f) {
    Seq s;
    for (const char* p = getenv("OFG_VAL_SEQ"); p; p = strchr(p, ';') ? strchr(p, ';') + 1 : nullptr) {
        int at = 0, h = 1, u = 1;
        if (sscanf(p, "%d,%d,%d", &at, &h, &u) == 3 && at <= f) s = {h, u};
    }
    return s;
}
inline std::vector<char> seq_half(const std::vector<char>& v, uint32_t w, uint32_t h, uint32_t bpp) {
    std::vector<char> o;
    for (uint32_t y = 0; y < h / 2; ++y)
        for (uint32_t x = 0; x < w / 2; ++x) {
            const char* p = &v[(size_t(y) * 2 * w + x * 2) * bpp];
            o.insert(o.end(), p, p + bpp);
        }
    return o;
}
// RGBA8 <-> R10G10B10A2
inline std::vector<char> seq_other(std::vector<char> v, bool from10) {
    for (size_t i = 0; i + 4 <= v.size(); i += 4) {
        uint32_t w, o = 0;
        memcpy(&w, &v[i], 4);
        for (int k = 0; k < 3; ++k)
            o |= from10 ? (((w >> (10 * k)) & 1023u) * 255 + 511) / 1023 << (8 * k) : (((w >> (8 * k)) & 255u) * 1023 + 127) / 255 << (10 * k);
        o |= from10 ? 0xFF000000u : 0xC0000000u;
        memcpy(&v[i], &o, 4);
    }
    return v;
}
