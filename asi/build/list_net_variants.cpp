// SPDX-License-Identifier: GPL-3.0-or-later
// Build-time host tool: enumerates every DL1Net / DL2Net convf variant that runtime/src/net.hpp
// can ever request across all supported resolutions (1026..4096 wide, up to 2880 lines; preset C & A),
// without needing nvngx_dlssg.dll. Used by asi/build/build_shaders.py.
#include "net.hpp"

#include <algorithm>
#include <cstdio>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

using namespace ofg;

namespace {

class NoGpu : public Gpu {
public:
    void bind(void*, uint32_t) override {}
    void unbind() override {}
    void* list() const override { return nullptr; }
    bool read_stamps(uint32_t, std::vector<uint64_t>&) override { return false; }
    Buffer create(uint64_t size) override { return Buffer{nullptr, 0, size, nullptr}; }
    void destroy(Buffer&) override {}
    void upload(const Buffer&, const void*, uint64_t, uint64_t) override {}
    void download(const Buffer&, void*, uint64_t, uint64_t) override {}
    Kernel load(const std::string&, uint32_t) override { return {}; }
    void destroy(Kernel&) override {}
    void dispatch(const Kernel&, const void*, uint32_t, uint32_t, uint32_t, uint32_t) override {}
    void barrier() override {}
    void stamp(const char*) override {}
    void copy_texture_to_buffer(const Img&, const Buffer&, uint64_t, uint32_t, uint32_t, uint32_t) override {}
    void copy_buffer_to_texture(const Buffer&, uint32_t, const Img&, uint32_t, uint32_t) override {}
};

uint32_t c32(uint32_t x) { return (x + 31) / 32 * 32; }
uint32_t gdiv(uint32_t a, uint32_t b) { return (a + b - 1) / b; }

struct Dims {
    bool ok = false, a = false;
    uint32_t Wt = 0, Ht = 0, wl = 0, hl = 0;
};

Dims dims(uint32_t W, uint32_t H) {
    Dims d;
    const uint32_t hw = W / 2, hh = H / 2, d2 = H > 1440 ? 4 : 2, lw = W / d2, lh = H / d2;
    uint32_t n = 9;
    while ((1u << n) < std::max(hw, hh)) ++n;
    const uint32_t ps = n - 9;
    if (H > 2880 || ps < 1 || ps > 2 || lw < 64 || lh < 64) return d;
    d.ok = true;
    d.Wt = c32(lw / 2), d.Ht = c32(lh / 2);
    uint32_t nl = 1;
    while ((1u << nl) < std::max(W, H)) ++nl;
    d.a = nl >= 10 && nl <= 12 && H <= 1440;
    uint32_t ka = 1;
    while (H > 480 * ka) ka *= 2;
    d.wl = gdiv(W, 16 * ka) * 16, d.hl = gdiv(H, 16 * ka) * 16;
    return d;
}

std::map<std::string, Layer> dl1_layers() {
    struct L1 { const char* name; int cin, cout, k; };
    const L1 kDL1[] = {{"e0", 48, 32, 3}, {"e1", 32, 64, 1}, {"e2", 64, 128, 3}, {"e3", 128, 128, 3}, {"e4", 128, 256, 3},
                       {"m0", 256, 512, 1}, {"m1", 512, 256, 1}, {"d4a", 256, 256, 1}, {"d4b", 256, 128, 1}, {"d3a", 128, 128, 1},
                       {"d3b", 128, 128, 1}, {"d2a", 128, 128, 1}, {"d2b", 128, 64, 1}, {"d1a", 64, 64, 1}, {"d1b", 64, 32, 1},
                       {"d0a", 32, 32, 1}, {"d0b", 32, 16, 1}};
    std::map<std::string, Layer> m;
    for (auto& L : kDL1) m[L.name] = Layer{L.cout, L.cin, L.k, 0, 0};
    return m;
}

std::map<std::string, Layer> dl2_layers() {
    struct L2 { std::string name; int cin, cout, heads; };
    std::vector<L2> tab{{"b0_pre", 10, 32, 1}, {"b0_c0", 32, 32, 1}, {"b0_c1", 32, 64, 1}};
    for (int i = 0; i < 8; ++i) tab.push_back({"b0_r" + std::to_string(i / 2) + "ab"[i % 2], 64, 64, 1});
    tab.push_back({"b0_bot0", 64, 32, 3}), tab.push_back({"b0_bot1", 32, 8, 1});
    tab.push_back({"b1_c0", 18, 16, 1}), tab.push_back({"b1_c1", 16, 32, 1});
    for (int i = 0; i < 8; ++i) tab.push_back({"b1_r" + std::to_string(i / 2) + "ab"[i % 2], 32, 32, 1});
    tab.push_back({"b1_bot0", 32, 16, 3}), tab.push_back({"b1_bot1", 16, 8, 1});
    std::map<std::string, Layer> m;
    for (auto& L : tab) {
        const std::string tail = L.name.size() >= 5 ? L.name.substr(L.name.size() - 5) : std::string();
        if (tail == "_bot0") {
            for (int z = 0; z < 3; ++z) m[L.name + ".z" + std::to_string(z)] = Layer{L.cout, L.cin, 3, 0, 0};
        } else if (tail == "_bot1") {
            const int off[4] = {0, 4, 5, 8};
            for (int z = 0; z < 3; ++z) m[L.name + ".z" + std::to_string(z)] = Layer{off[z + 1] - off[z], L.cin, 3, 0, 0};
        } else {
            m[L.name] = Layer{L.cout, L.cin, 3, 0, 0};
        }
    }
    return m;
}

std::vector<std::string> run(const std::map<std::string, Layer>& layers, const std::wstring& set, bool two, uint32_t a, uint32_t b) {
    NoGpu g;
    std::vector<std::string> names;
    Net net(g, fs::path(L"openfg") / set);
    net.list_only = &names;
    net.wh.resize(1u << 20, 0);
    net.layers = layers;
    if (two) {
        net.bind("e0", g.create(uint64_t(a) * b * 2), int(b), int(a), 1);
        net.bind("e1", g.create(uint64_t(a) * b * 8), int(b), int(a), 4);
        net.bind("e2", g.create(uint64_t(a) * b * 8), int(b), int(a), 4);
    } else {
        net.bind("x", g.create(uint64_t(a) * b * 96), int(b), int(a), 48);
    }
    net.prepare(two);
    return names;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: list_net_variants <net|net-gfx11>\n");
        return 2;
    }
    const std::string ss = argv[1];
    const std::wstring set(ss.begin(), ss.end());
    const auto l1 = dl1_layers();
    const auto l2 = dl2_layers();
    std::set<std::pair<uint32_t, uint32_t>> one, two;
    for (uint32_t H = 64; H <= 2880; ++H) {
        for (uint32_t W = 64; W <= 4096; ++W) {
            const Dims d = dims(W, H);
            if (!d.ok) continue;
            one.insert({d.Wt, d.Ht});
            if (d.a) two.insert({d.wl, d.hl});
        }
    }
    std::set<std::string> all;
    for (auto& [a, b] : one)
        for (auto& n : run(l1, set, false, a, b)) all.insert(n);
    for (auto& [a, b] : two)
        for (auto& n : run(l2, set, true, a, b)) all.insert(n);
    for (auto& n : all) printf("%s\n", n.c_str());
    return 0;
}
