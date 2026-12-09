// SPDX-License-Identifier: GPL-3.0-or-later
// DL1Net / DL2Net on convf.comp for the runtime. Copied from gpu_fg/src/net.hpp (itself from gpu/src/main.cpp, commit
// 7daa8d9): same packing, same tile choice, same kernel names; here on Gpu (D3D12 or Vulkan host), no reference I/O. One Net per net. The packed
// weights are built on the host in a dry pass (prepare) and uploaded once; the convf variants are precompiled SPIR-V
// (shader_dir/net/<name>.spv), built by glslang at prepare time only on a development machine (OFG_GLSLANG and
// OFG_SHADER_SRC set).
#pragma once
#include "gpu.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

namespace ofg {

namespace fs = std::filesystem;

struct Tensor {
    Buffer b;
    int H = 0, W = 0, C = 0;
    std::string name;
    size_t bytes() const { return size_t(H) * W * C * 2; }
};
struct Layer {
    int O = 0, I = 0, k = 0;
    size_t woff = 0, boff = 0;
};
struct Packed {
    size_t off = 0, boff = 0;
    int I = 0, k = 0, CB = 0, OB = 0, wz = 0, nz = 1;
};
#pragma pack(push, 4)
struct ConvPC {
    uint64_t x, y, yp, w, b, r, s, s2, w2, b2, o8, u8;
    int H, W, I, ics, ico, zic, CB, OB, wz, ocs, pcs, rcs, rmode, k;
    int oco[3], O[3], act[3], rco[3];
    float scale[3];
    int Hx, Wx;
    float sy, sx;
    int act1;
};
#pragma pack(pop)
static_assert(sizeof(ConvPC) <= kMaxPushBytes, "ConvPC must fit the root constants");

struct Net {
    Gpu& gpu;
    fs::path spv_dir;
    bool gfx11;   // net-gfx11* sets: the RX 7000 variant choice (*-ks: with the RDNA4 split-K variants, timing on RX 7000)
    static bool is_gfx11(const std::wstring& n) { return n.rfind(L"net-gfx11", 0) == 0 && !(n.size() > 3 && n.substr(n.size() - 3) == L"-ks"); }
    explicit Net(Gpu& g, fs::path dir) : gpu(g), spv_dir(std::move(dir)), gfx11(is_gfx11(spv_dir.filename().wstring())) {}
    ~Net() {
        for (auto& [n, x] : t)
            if (!bound.count(n)) gpu.destroy(x.b);
        gpu.destroy(pw);
        for (auto& [n, kk] : k) gpu.destroy(kk);
    }
    std::map<std::string, Kernel> k;
    std::map<std::string, Layer> layers;
    std::vector<uint16_t> wh;   // weights in the gpu_case.py blob layout
    Buffer pw;
    std::vector<uint8_t> pwh;   // packed weights on the host until upload
    size_t pw_used = 0;
    std::map<std::string, Packed> packs;
    std::map<std::string, Tensor> t;
    std::map<std::string, bool> bound;
    bool dry = false;
    int tr = 1, chainmin = 5000, sep = 0, keep32 = 1;
    bool uselds = true, k1cb = true, acc16 = false;
    std::vector<std::string>* list_only = nullptr;   // validate/net_names.cpp: list the variants, load nothing

    Tensor& make(const std::string& n, int H, int W, int C) {
        auto it = t.find(n);
        if (it != t.end()) return it->second;
        Tensor& x = t[n];
        x.H = H, x.W = W, x.C = C, x.name = n;
        x.b = gpu.create(x.bytes());
        return x;
    }
    const Kernel& kernel(const std::string& n) {
        auto it = k.find(n);
        if (it != k.end()) return it->second;
        if (list_only) {
            list_only->push_back(n);
            return k[n] = Kernel{nullptr, n};
        }
        fs::path spv = spv_dir / (n + ".spv");
        if (!fs::exists(spv)) {
            const char* gl = getenv("OFG_GLSLANG");
            const char* src = getenv("OFG_SHADER_SRC");
            if (!gl || !src) throw std::runtime_error("missing DL1Net kernel " + spv.string());
            int R, NB, SG, V, U, PL, TR, CH, LD, SP, KP, OR, K1, KS = 1;
            if (const char* xs = strstr(n.c_str(), "_x")) KS = atoi(xs + 2);
            sscanf(n.c_str(), "cf_r%d_n%d_s%d_v%d_u%d_p%d_t%d_c%d_l%d_e%d_k%d_o%d_q%d", &R, &NB, &SG, &V, &U, &PL, &TR, &CH, &LD, &SP, &KP, &OR, &K1);
            fs::create_directories(spv_dir);
            char cmd[2048];
            snprintf(cmd, sizeof cmd, "\"\"%s\" -V --target-env vulkan1.3 -DR=%d -DNB=%d -DSG=%d -DVEC=%d -DUPIN=%d -DPOOL=%d -DTR=%d -DCHAIN=%d -DLDS=%d -DSEP=%d -DKEEP32=%d -DOR=%d -DK1CB=%d -DKS=%d -DACC16=%d -I%s/include -o %s %s/convf.comp > nul\"",
                     gl, R, NB, SG, V, U, PL, TR, CH, LD, SP, KP, OR, K1, KS, int(n.size() > 2 && n.substr(n.size() - 2) == "_a"), src, spv.string().c_str(), src);
            if (spv_dir.filename() == L"net-gfx11") {   // the RX 7000 set: OFG_GFX11 moves (other net-gfx11* sets: tools/build_net.py)
                std::string c = cmd;
                c.insert(c.find(" -I"), " -DOFG_GFX11=1");
                snprintf(cmd, sizeof cmd, "%s", c.c_str());
            }
            if (system(cmd) != 0) throw std::runtime_error("glslang failed: " + n);
        }
        return k[n] = gpu.load(spv.string(), 32);
    }
    void launch(const std::string& kn, const void* pc, uint32_t size, uint32_t gx, uint32_t gy = 1, uint32_t gz = 1) {
        const Kernel& K = kernel(kn);
        if (!dry) gpu.dispatch(K, pc, size, gx, gy, gz);
    }

    const Packed& pack(const std::vector<std::string>& names, bool concat) {
        std::string key;
        for (auto& n : names) key += n + (concat ? "+" : "|");
        auto it = packs.find(key);
        if (it != packs.end()) return it->second;
        if (!dry) throw std::runtime_error("pack outside prepare: " + key);
        const Layer& L0 = layers.at(names[0]);
        std::vector<std::vector<const Layer*>> groups;
        if (concat) groups.emplace_back();
        for (auto& n : names) {
            const Layer& L = layers.at(n);
            if (L.I != L0.I || L.k != L0.k) throw std::runtime_error("pack " + key);
            if (concat) groups[0].push_back(&L);
            else groups.push_back({&L});
        }
        Packed P;
        P.I = L0.I, P.k = L0.k, P.CB = (P.I + 15) / 16, P.nz = int(groups.size());
        for (auto& g : groups) {
            int o = 0;
            for (auto* L : g) o += L->O;
            P.OB = std::max(P.OB, (o + 15) / 16);
        }
        const int taps = P.k * P.k;
        P.wz = taps * P.CB * P.OB * 32;
        size_t wn = size_t(P.nz) * P.wz * 8, bn = size_t(P.nz) * P.OB * 16;
        pw_used = (pw_used + 255) & ~size_t(255);
        P.off = pw_used, P.boff = pw_used + wn * 2;
        pw_used = P.boff + bn * 2;
        if (pwh.size() < pw_used) pwh.resize(pw_used);
        auto* Wd = reinterpret_cast<uint16_t*>(pwh.data() + P.off);
        auto* Bd = reinterpret_cast<uint16_t*>(pwh.data() + P.boff);
        for (int z = 0; z < P.nz; ++z) {
            std::vector<std::pair<const Layer*, int>> cols;
            for (auto* L : groups[z])
                for (int o = 0; o < L->O; ++o) cols.push_back({L, o});
            cols.resize(size_t(P.OB) * 16, {nullptr, 0});
            for (int tap = 0; tap < taps; ++tap)
                for (int cb = 0; cb < P.CB; ++cb)
                    for (int ob = 0; ob < P.OB; ++ob)
                        for (int l = 0; l < 32; ++l)
                            for (int e = 0; e < 8; ++e) {
                                int c = cb * 16 + 8 * (l / 16) + e;
                                auto [L, o] = cols[size_t(ob) * 16 + l % 16];
                                uint16_t v = (L && c < P.I) ? wh[L->woff + (size_t(tap) * P.I + c) * L->O + o] : 0;
                                Wd[((((size_t(z) * taps + tap) * P.CB + cb) * P.OB + ob) * 32 + l) * 8 + e] = v;
                            }
            for (int i = 0; i < P.OB * 16; ++i) Bd[size_t(z) * P.OB * 16 + i] = cols[i].first ? wh[cols[i].first->boff + cols[i].second] : 0;
        }
        return packs[key] = P;
    }

    struct CF {
        const Tensor* x = nullptr;
        int ico = 0, zic = 0, upin = 0;
        const Tensor *skip = nullptr, *skip2 = nullptr;
        float t = 0;
        const Packed* P2 = nullptr;
        int act1 = 0;
        const Tensor *o8 = nullptr, *u8 = nullptr, *y = nullptr, *yp = nullptr;
        int pool = 0;
        const Tensor* r = nullptr;
        int rmode = 0;
        int oco[3] = {0, 0, 0}, O[3] = {0, 0, 0}, act[3] = {0, 0, 0}, rco[3] = {0, 0, 0};
        float scale[3] = {1, 1, 1};
    };
    void convf(const CF& a, const Packed& P) {
        const Tensor& x = *a.x;
        int H = a.upin == 1 ? 2 * x.H : a.upin == 2 ? a.skip->H : x.H, W = a.upin == 1 ? 2 * x.W : a.upin == 2 ? a.skip->W : x.W;
        int ocs = a.y ? a.y->C : a.yp->C;
        ConvPC pc{x.b.addr, a.y ? a.y->b.addr : 0, a.yp ? a.yp->b.addr : 0, pw.addr + P.off, pw.addr + P.boff,
                  a.r ? a.r->b.addr : 0, a.skip ? a.skip->b.addr : 0, a.skip2 ? a.skip2->b.addr : 0, a.P2 ? pw.addr + a.P2->off : 0,
                  a.P2 ? pw.addr + a.P2->boff : 0, a.o8 ? a.o8->b.addr : 0, a.u8 ? a.u8->b.addr : 0, H, W, P.I, x.C, a.ico, a.zic, P.CB, P.OB,
                  P.wz, ocs, a.yp ? a.yp->C : 0, a.r ? a.r->C : 0, a.rmode, P.k, {}, {}, {}, {}, {}, x.H, x.W,
                  a.upin == 3 ? a.t : float(x.H - 1) / float(2 * x.H - 1), float(x.W - 1) / float(2 * x.W - 1), a.act1};
        if (a.upin == 3) pc.I = 10, pc.ics = 10;
        if (a.upin == 4) pc.I = 18, pc.ics = 18, pc.sy = a.t;
        if (a.upin == 2 && a.skip->C != x.C) throw std::runtime_error("skip channels");
        for (int z = 0; z < 3; ++z) {
            pc.oco[z] = a.oco[z], pc.O[z] = a.O[z] ? a.O[z] : P.OB * 16, pc.act[z] = a.act[z], pc.rco[z] = a.rco[z];
            pc.scale[z] = a.scale[z];
        }
        const int px = H * W;
        int R = a.pool ? 2 : 1, SG = 4, NB = P.OB % 2 ? 1 : 2, ks = 1;
        auto tiles = [&](int r) { return ((H + r - 1) / r) * ((W + 15) / 16); };
        if (P.k == 3 && !a.pool && px < 10000 && P.OB <= 4) NB = 1, SG = 2;
        if (P.k == 3 && P.OB == 8 && px < 4000) NB = 4;
        if (P.k == 1 && px < 1000) NB = 1;
        if (a.upin == 1 && P.nz > 1) SG = 8, NB = 1;
        // low-resolution 1x1 (DL1 m0, m1, d4a/b, d3a): latency-bound chains of 16-32 steps on few workgroups; split-K
        // over the subgroups of a workgroup (KS), wider NB where the input is the upscale + skip fusion (with it d3 at
        // 1440p, 3840 px, is faster as two launches than chained: chainmin 5000). Not on the RX 7000 set (untested there)
        if (tr && k1cb && !gfx11 && P.k == 1 && !a.P2 && P.CB >= 8 && (px < 1000 || (a.upin == 2 && px < 5000))) {
            ks = P.CB >= 32 || (a.upin == 2 && P.CB >= 16) ? 8 : 4;
            NB = a.upin != 2 ? 1 : P.CB >= 16 ? 2 : 4;
            if (P.OB % NB) NB = 1;
            if (P.CB % ks) ks = 1;
        }
        if (a.P2) R = 1, NB = P.OB, SG = 4;
        if (a.P2 && (P.k != 1 || a.P2->k != 1 || a.P2->CB != P.OB || !tr)) throw std::runtime_error("chain");
        int lds = ((uselds || a.upin == 4) && P.k == 3) ? P.CB * 16 : 0;
        if (ks > 1) SG = ks;
        if (lds && ((ks > 1 ? R + 2 : SG * R + 2) * 18 + (a.upin == 1 ? (SG * R / 2 + 4) * 13 : 0)) * (lds + 8) * 2 > 64 * 1024) lds = 0;
        if (a.upin == 4 && lds != 32) throw std::runtime_error("central fusion needs the LDS path");
        int omax = std::max({pc.O[0], P.nz > 1 ? pc.O[1] : 0, P.nz > 2 ? pc.O[2] : 0});
        const int kp = sep || acc16 ? 0 : keep32;
        int orows = kp && tr && P.OB == 1 && omax < 8 ? omax : 8;
        bool vec = P.I % 8 == 0 && x.C % 8 == 0 && a.ico % 8 == 0 && a.zic % 8 == 0;
        char kn[80], kx[16] = "";
        if (ks > 1) snprintf(kx, sizeof kx, "_x%d", ks);
        snprintf(kn, sizeof kn, "cf_r%d_n%d_s%d_v%d_u%d_p%d_t%d_c%d_l%d_e%d_k%d_o%d_q%d%s%s", R, NB, SG, int(vec), a.upin, a.pool, tr, a.P2 ? a.P2->OB : 0,
                 lds, sep, kp, orows, k1cb && P.k == 1 ? P.CB : 0, kx, acc16 ? "_a" : "");
        uint32_t gx = uint32_t((tiles(R) + SG - 1) / SG);
        if (ks > 1) gx = uint32_t(tiles(R));
        if (lds) gx = uint32_t(((H + SG * R - 1) / (SG * R)) * ((W + 15) / 16));
        if (lds && ks > 1) gx = uint32_t(tiles(R));
        launch(kn, &pc, sizeof pc, gx, uint32_t(P.OB / NB), uint32_t(P.nz));
    }
    void conv(const Tensor& x, const Tensor* y, const std::string& layer, int act, const Tensor* r = nullptr, const Tensor* yp = nullptr,
              int pool = 0) {
        CF a;
        a.x = &x, a.y = y, a.yp = yp, a.pool = pool, a.r = r, a.rmode = r ? 1 : 0;
        a.act[0] = act, a.O[0] = layers.at(layer).O;
        convf(a, pack({layer}, false));
    }
    void bind(const std::string& n, const Buffer& b, int H, int W, int C) {
        Tensor& x = t[n];
        if (b.size < size_t(H) * W * C * 2) throw std::runtime_error("bind: buffer too small for " + n);
        x.b = b, x.H = H, x.W = W, x.C = C, x.name = n;
        bound[n] = true;
    }
    // dry pass: packs the weights, loads the kernels, makes the tensors; then the upload
    void prepare(bool two = false) {
        dry = true;
        if (two) dl2(0.5f);
        else dl1();
        dry = false;
        pw = gpu.create(std::max<size_t>(pwh.size(), 256));
        gpu.upload(pw, pwh.data(), pwh.size());
        pwh.clear(), pwh.shrink_to_fit();
    }
    const Tensor& out() const { return t.at("d0b"); }
    const Tensor& out2() const { return t.at("b1_bot1"); }

    // ---- DL2Net (gpu_fg/src/net.hpp) ----
    // the 8-channel head output [z0 4 | z1 1 | z2 3]
    Tensor stage(Tensor x, const std::string& s, const std::vector<std::string>& pre, const Tensor* U) {
        for (auto& n : pre) {
            Tensor& p = make(n + ".p", x.H / 2, x.W / 2, layers.at(n).O);
            conv(x, nullptr, n, 2, nullptr, &p, 1);
            x = p;
        }
        for (int i = 0; i < 4; ++i) {
            std::string a = s + "_r" + std::to_string(i) + "a", b = s + "_r" + std::to_string(i) + "b";
            Tensor& y = make(a, x.H, x.W, x.C);
            conv(x, &y, a, 2);
            Tensor& nx = make(b, x.H, x.W, x.C);
            conv(y, &nx, b, 2, &x);
            x = nx;
        }
        std::vector<std::string> h0 = {s + "_bot0.z0", s + "_bot0.z1", s + "_bot0.z2"};
        int Og = layers.at(h0[0]).O;
        Tensor& g = make(s + "_bot0", 2 * x.H, 2 * x.W, 3 * Og);
        {
            CF a;
            a.x = &x, a.upin = 1, a.y = &g, a.act[0] = 2, a.O[0] = 3 * Og;
            convf(a, pack(h0, true));
        }
        Tensor& o = make(s + "_bot1", 2 * g.H, 2 * g.W, 8);
        CF a;
        a.x = &g, a.upin = 1, a.zic = Og, a.y = &o;
        const int off[3] = {0, 4, 5}, cnt[3] = {4, 1, 3};
        for (int z = 0; z < 3; ++z) a.oco[z] = a.rco[z] = off[z], a.O[z] = cnt[z], a.act[z] = z ? 3 : 0, a.scale[z] = z ? 1.f : 2.f;
        if (U) a.r = U, a.rmode = 2;
        convf(a, pack({s + "_bot1.z0", s + "_bot1.z1", s + "_bot1.z2"}, false));
        return o;
    }
    void dl2(float tt) {
        Tensor &e0 = t.at("e0"), &e1 = t.at("e1"), &e2 = t.at("e2");
        const int H = e0.H, W = e0.W;
        Tensor& p0 = make("b0_pre.p", H / 2, W / 2, layers.at("b0_pre").O);
        {
            CF a;
            a.x = &e0, a.upin = 3, a.skip = &e1, a.skip2 = &e2, a.t = tt, a.yp = &p0, a.pool = 1, a.act[0] = 2, a.O[0] = p0.C;
            convf(a, pack({"b0_pre"}, false));
        }
        Tensor o = stage(p0, "b0", {"b0_c0", "b0_c1"}, nullptr);
        Tensor& U = make("U", 2 * o.H, 2 * o.W, 8);
        Tensor& p1 = make("b1_c0.p", H / 2, W / 2, layers.at("b1_c0").O);
        {
            CF a;
            a.x = &e0, a.upin = 4, a.skip = &e1, a.skip2 = &e2, a.o8 = &o, a.u8 = &U, a.t = tt, a.yp = &p1, a.pool = 1, a.act[0] = 2, a.O[0] = p1.C;
            convf(a, pack({"b1_c0"}, false));
        }
        stage(p1, "b1", {"b1_c1"}, &U);
    }

    void dl1() {
        static const char* enc[] = {"e0", "e1", "e2", "e3", "e4"};
        static const char* dec[][2] = {{"d4a", "d4b"}, {"d3a", "d3b"}, {"d2a", "d2b"}, {"d1a", "d1b"}, {"d0a", "d0b"}};
        Tensor x = t.at("x");
        std::vector<Tensor> skips;
        for (int i = 0; i < 5; ++i) {
            std::string n = enc[i];
            Tensor& c = make(n, x.H, x.W, layers.at(n).O);
            Tensor& p = make(i < 4 ? std::string(enc[i + 1]) + ".pool" : "m0.pool", x.H / 2, x.W / 2, c.C);
            conv(x, &c, n, 1, nullptr, &p, 2);
            skips.push_back(c);
            x = p;
        }
        Tensor& m0 = make("m0", x.H, x.W, layers.at("m0").O);
        conv(x, &m0, "m0", 1);
        Tensor& m1 = make("m1", x.H, x.W, layers.at("m1").O);
        conv(m0, &m1, "m1", 1);
        x = m1;
        for (int i = 0; i < 5; ++i) {
            std::string na = dec[i][0], nb = dec[i][1];
            const Tensor& s = skips[4 - i];
            Tensor& yb = make(nb, s.H, s.W, layers.at(nb).O);
            int actb = nb == "d0b" ? 0 : 1;
            CF a;
            a.x = &x, a.upin = 2, a.skip = &s;
            if (tr && s.H * s.W >= chainmin) {
                a.y = &yb, a.act1 = 1, a.act[0] = actb, a.O[0] = yb.C, a.P2 = &pack({nb}, false);
                convf(a, pack({na}, false));
            } else {
                Tensor& ya = make(na, s.H, s.W, layers.at(na).O);
                a.y = &ya, a.act[0] = 1, a.O[0] = ya.C;
                convf(a, pack({na}, false));
                conv(ya, &yb, nb, actb);
            }
            x = yb;
        }
    }
};

}  // namespace ofg
