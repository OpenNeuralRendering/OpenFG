// SPDX-License-Identifier: GPL-3.0-or-later
// The DL1Net / DL2Net convf variants a kernel set needs, from the same choice the runtime makes (net.hpp), without a GPU.
//   ofg_net_names <nvngx_dlssg.dll> <set> [WxH ...]
// <set> is the folder name the runtime would pick (net, net-gfx11): the RX 7000 sets take another variant choice.
// With sizes: one line per size and preset, "WxH C|A name name ...". Without: the union over every size the runtime
// accepts (1026 to 4096 wide, up to 2880 lines; preset A up to 1440 lines), one name per line. tools/fg_rt.py stage
// builds a set from this list and tools/fg_rt.py check fails a set that misses any of it.
#include "net.hpp"
#include "weights.hpp"

#include <cstdio>
#include <set>
#include <tuple>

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
    Kernel load(const std::filesystem::path&, uint32_t) override { return {}; }
    void destroy(Kernel&) override {}
    void dispatch(const Kernel&, const void*, uint32_t, uint32_t, uint32_t, uint32_t) override {}
    void barrier() override {}
    void stamp(const char*) override {}
    void copy_textures_to_buffers(const std::vector<TexCopy>&) override {}
    void copy_buffer_to_texture(const Buffer&, uint32_t, const Img&, uint32_t, uint32_t) override {}
    void copy_texture(const Img&, const Img&, uint32_t, uint32_t) override {}
};

uint32_t c32(uint32_t x) { return (x + 31) / 32 * 32; }
uint32_t gdiv(uint32_t a, uint32_t b) { return (a + b - 1) / b; }

// OfgContext::create's size rules and the shapes it gives the two nets (runtime.cpp)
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

std::vector<std::string> run(const Weights& w, const std::wstring& set, bool two, uint32_t a, uint32_t b) {
    NoGpu g;
    std::vector<std::string> names;
    Net net(g, fs::path(L"openfg") / set);
    net.list_only = &names;
    net.wh = w.wh, net.layers = w.layers;
    if (two) {
        net.bind("e0", g.create(uint64_t(a) * b * 2), int(b), int(a), 1);
        net.bind("e1", g.create(uint64_t(a) * b * 8), int(b), int(a), 4);
        net.bind("e2", g.create(uint64_t(a) * b * 8), int(b), int(a), 4);
    } else
        net.bind("x", g.create(uint64_t(a) * b * 96), int(b), int(a), 48);
    net.prepare(two);
    return names;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: ofg_net_names <nvngx_dlssg.dll> <set> [WxH ...]\n");
        return 2;
    }
    try {
        std::string ds = argv[1], ss = argv[2];
        Weights w1, w2;
        std::string log;
        load_weights(std::wstring(ds.begin(), ds.end()), w1, &w2, log);
        const std::wstring set(ss.begin(), ss.end());
        if (argc > 3) {
            for (int i = 3; i < argc; ++i) {
                uint32_t W = 0, H = 0;
                if (sscanf(argv[i], "%ux%u", &W, &H) != 2) throw std::invalid_argument(std::string("size ") + argv[i]);
                const Dims d = dims(W, H);
                if (!d.ok) {
                    printf("%s - unsupported\n", argv[i]);
                    continue;
                }
                std::set<std::string> c;
                for (auto& n : run(w1, set, false, d.Wt, d.Ht)) c.insert(n);
                printf("%s C", argv[i]);
                for (auto& n : c) printf(" %s", n.c_str());
                printf("\n");
                if (!d.a) continue;
                for (auto& n : run(w2, set, true, d.wl, d.hl)) c.insert(n);
                printf("%s A", argv[i]);
                for (auto& n : c) printf(" %s", n.c_str());
                printf("\n");
            }
            return 0;
        }
        std::set<std::pair<uint32_t, uint32_t>> one, two;
        for (uint32_t H = 64; H <= 2880; ++H)
            for (uint32_t W = 64; W <= 4096; ++W) {
                const Dims d = dims(W, H);
                if (!d.ok) continue;
                one.insert({d.Wt, d.Ht});
                if (d.a) two.insert({d.wl, d.hl});
            }
        std::set<std::string> all;
        for (auto& [a, b] : one)
            for (auto& n : run(w1, set, false, a, b)) all.insert(n);
        for (auto& [a, b] : two)
            for (auto& n : run(w2, set, true, a, b)) all.insert(n);
        for (auto& n : all) printf("%s\n", n.c_str());
        fprintf(stderr, "%zu DL1Net shapes, %zu DL2Net shapes, %zu variants\n", one.size(), two.size(), all.size());
    } catch (const std::exception& e) {
        fprintf(stderr, "error: %s\n", e.what());
        return 1;
    }
    return 0;
}
