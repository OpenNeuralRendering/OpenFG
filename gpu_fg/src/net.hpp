// SPDX-License-Identifier: GPL-3.0-or-later
// DL1Net / DL2Net on convf.comp inside ofg_fgrun (docs/FASE7-GPU-CADEIA.md, "Redes no mesmo processo").
// Copied from OpenFG gpu/src/main.cpp (2026-11-13, commit 7daa8d9: struct Net, unchanged except that the Vulkan
// context is shared with the plan runner and the input tensors can be plan buffers, see bind()); the shaders are
// copies of gpu/shaders/convf.comp + include/ in gpu_fg/shaders/net/. gpu/ keeps its own copy.
#pragma once
#include "vk.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using ofg::Buffer;
using ofg::Kernel;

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
// weights repacked for convf.comp: per head [k*k][CB][OB][32 lanes][8], then the bias [heads][OB*16]
struct Packed {
    size_t off = 0, boff = 0;   // bytes in pw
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
struct Slice {
    std::string name;
    int c0, C;
};

struct Net {
    ofg::Vk& vk;
    explicit Net(ofg::Vk& v) : vk(v) {}
    std::map<std::string, Kernel> k;
    std::map<std::string, Layer> layers;
    std::vector<uint16_t> wh;   // weights.bin
    Buffer pw;
    size_t pw_used = 0;
    std::map<std::string, Packed> packs;
    std::map<std::string, Tensor> t;
    std::map<std::string, std::vector<Slice>> splits;   // fused tensors: the reference tensors they hold
    std::vector<std::string> order;   // tensors in creation order (dump)
    std::vector<std::string> ops;     // what each launch was (timing)
    bool timing = false, isolate = false, acc16 = false;
    int tr = 1;   // transposed product (convf.comp TR)
    bool uselds = true;
    int chainmin = 3000;
    int sep = 0;   // convf.comp SEP
    bool k1cb = true;   // 1x1 convs: input blocks as a constant (convf.comp K1CB)
    int keep32 = 1;   // convf.comp KEEP32 (measured a little faster, same results)
    int cfg[3] = {0, 0, 0};
    std::vector<const Tensor*> io_in;   // isolate: what the next launch reads (loaded from ref/) and writes
    const Tensor* io_out = nullptr;
    void io(std::vector<const Tensor*> in, const Tensor& out) { io_in = std::move(in), io_out = &out; }
    fs::path dir;
    std::map<std::string, std::string> meta;

    Tensor& make(const std::string& n, int H, int W, int C) {
        auto it = t.find(n);
        if (it != t.end()) return it->second;
        Tensor& x = t[n];
        x.H = H, x.W = W, x.C = C, x.name = n;
        x.b = vk.create(x.bytes());
        order.push_back(n);
        return x;
    }
    const Kernel& kernel(const std::string& n) {
        auto it = k.find(n);
        if (it != k.end()) return it->second;
        std::string spv = std::string(OFG_SPV_DIR) + "/" + n + ".spv";
        fs::create_directories(OFG_SPV_DIR);
        auto newer = [&](const char* src) { return fs::last_write_time(fs::path(OFG_SHADER_SRC) / src) > fs::last_write_time(spv); };
        if (n.rfind("cf_", 0) == 0 && (!fs::exists(spv) || newer("convf.comp") || newer("include/ofg_common.glsl") || newer("include/ofg_central.glsl"))) {   // convf variants: built on first use
            int R, NB, SG, V, U, PL, TR, CH, LD, SP, KP, OR, K1;
            sscanf(n.c_str(), "cf_r%d_n%d_s%d_v%d_u%d_p%d_t%d_c%d_l%d_e%d_k%d_o%d_q%d", &R, &NB, &SG, &V, &U, &PL, &TR, &CH, &LD, &SP, &KP, &OR, &K1);
            char cmd[2048];
            snprintf(cmd, sizeof cmd, "\"\"%s\" -V --target-env vulkan1.3 -DR=%d -DNB=%d -DSG=%d -DVEC=%d -DUPIN=%d -DPOOL=%d -DTR=%d -DCHAIN=%d -DLDS=%d -DSEP=%d -DKEEP32=%d -DOR=%d -DK1CB=%d -DACC16=%d -I%s/include -o %s %s/convf.comp > nul\"",
                     OFG_GLSLANG, R, NB, SG, V, U, PL, TR, CH, LD, SP, KP, OR, K1, int(n.size() > 2 && n.substr(n.size() - 2) == "_a"), OFG_SHADER_SRC, spv.c_str(), OFG_SHADER_SRC);
            if (system(cmd) != 0) throw std::runtime_error("glslang failed: " + n);
        }
        return k[n] = vk.load(spv, 32);
    }
    // reference tensor (or the slices of a fused one) into x
    void read_ref(const Tensor& x) {
        auto* dst = static_cast<uint16_t*>(x.b.map);
        size_t np = size_t(x.H) * x.W;
        auto sp = splits.find(x.name);
        if (sp == splits.end()) {
            std::ifstream f(dir / "ref" / (x.name + ".f16"), std::ios::binary);
            if (f) f.read(reinterpret_cast<char*>(dst), std::streamsize(x.bytes()));
            return;
        }
        for (auto& s : sp->second) {
            std::vector<uint16_t> v(np * s.C);
            std::ifstream(dir / "ref" / (s.name + ".f16"), std::ios::binary).read(reinterpret_cast<char*>(v.data()), std::streamsize(v.size() * 2));
            for (size_t p = 0; p < np; ++p)
                for (int c = 0; c < s.C; ++c) dst[p * x.C + s.c0 + c] = v[p * s.C + c];
        }
    }
    void write_tensor(const fs::path& d, const Tensor& x, const std::string& as = "") {
        auto* src = static_cast<const uint16_t*>(x.b.map);
        size_t np = size_t(x.H) * x.W;
        auto sp = splits.find(x.name);
        if (sp == splits.end()) {
            std::ofstream(d / ((as.empty() ? x.name : as) + ".f16"), std::ios::binary).write(reinterpret_cast<const char*>(src), std::streamsize(x.bytes()));
            return;
        }
        for (auto& s : sp->second) {
            std::vector<uint16_t> v(np * s.C);
            for (size_t p = 0; p < np; ++p)
                for (int c = 0; c < s.C; ++c) v[p * s.C + c] = src[p * x.C + s.c0 + c];
            std::ofstream(d / (s.name + ".f16"), std::ios::binary).write(reinterpret_cast<const char*>(v.data()), std::streamsize(v.size() * 2));
        }
    }
    void launch(const std::string& kn, const std::string& op, const void* pc, uint32_t size, uint32_t gx, uint32_t gy = 1, uint32_t gz = 1) {
        const Kernel& K = kernel(kn);
        if (isolate) {   // each launch alone on the reference's inputs, its output saved to gpu_iso/
            for (auto* x : io_in) read_ref(*x);
            vk.begin();
            vk.dispatch(K, pc, size, gx, gy, gz);
            vk.submit();
            fs::create_directories(dir / "gpu_iso");
            write_tensor(dir / "gpu_iso", *io_out);
            return;
        }
        vk.dispatch(K, pc, size, gx, gy, gz);
        vk.barrier();
        if (timing) {
            vk.stamp();
            ops.push_back(op);
        }
    }

    // repack layers for convf.comp; concat: one conv with the outputs of all (same input), else one head each
    const Packed& pack(const std::vector<std::string>& names, bool concat) {
        std::string key;
        for (auto& n : names) key += n + (concat ? "+" : "|");
        auto it = packs.find(key);
        if (it != packs.end()) return it->second;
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
        if (pw_used > pw.size) throw std::runtime_error("packed weights buffer full");
        auto* Wd = reinterpret_cast<uint16_t*>(static_cast<char*>(pw.map) + P.off);
        auto* Bd = reinterpret_cast<uint16_t*>(static_cast<char*>(pw.map) + P.boff);
        for (int z = 0; z < P.nz; ++z) {
            std::vector<std::pair<const Layer*, int>> cols;   // output column -> (layer, its output)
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
        int ico = 0, zic = 0;
        int upin = 0;                 // 1: input is up2(x); 2: upscale_ac(x) (wrapped) + skip; 3: merge(e0 = x, e1, e2, t)
        const Tensor* skip = nullptr;   // 2: the skip; 3: e1
        const Tensor* skip2 = nullptr;  // 3: e2
        float t = 0;                    // 3: t
        const Packed* P2 = nullptr;     // chained second 1x1 conv (TR): its packing, act1 = the first's activation
        int act1 = 0;
        const Tensor* o8 = nullptr;     // 4: stage-0 heads in; U out
        const Tensor* u8 = nullptr;
        const Tensor* y = nullptr;    // full output (may be null when pooled)
        const Tensor* yp = nullptr;   // pooled output
        int pool = 0;                 // 1 avg, 2 max
        const Tensor* r = nullptr;
        int rmode = 0;
        int oco[3] = {0, 0, 0}, O[3] = {0, 0, 0}, act[3] = {0, 0, 0}, rco[3] = {0, 0, 0};
        float scale[3] = {1, 1, 1};
    };
    void convf(const CF& a, const Packed& P, const std::string& op) {
        const Tensor& x = *a.x;
        int H = a.upin == 1 ? 2 * x.H : a.upin == 2 ? a.skip->H : x.H, W = a.upin == 1 ? 2 * x.W : a.upin == 2 ? a.skip->W : x.W;
        const Tensor* out = a.y ? a.y : a.yp;
        std::vector<const Tensor*> ins{&x};
        if (a.r) ins.push_back(a.r);
        if (a.skip) ins.push_back(a.skip);
        if (a.skip2) ins.push_back(a.skip2);
        if (a.o8) ins.push_back(a.o8);
        io(ins, *out);
        int ocs = a.y ? a.y->C : a.yp->C;
        ConvPC pc{x.b.addr, a.y ? a.y->b.addr : 0, a.yp ? a.yp->b.addr : 0, pw.addr + P.off, pw.addr + P.boff,
                  a.r ? a.r->b.addr : 0, a.skip ? a.skip->b.addr : 0, a.skip2 ? a.skip2->b.addr : 0, a.P2 ? pw.addr + a.P2->off : 0, a.P2 ? pw.addr + a.P2->boff : 0, a.o8 ? a.o8->b.addr : 0, a.u8 ? a.u8->b.addr : 0, H, W, P.I, x.C, a.ico, a.zic, P.CB, P.OB, P.wz, ocs, a.yp ? a.yp->C : 0,
                  a.r ? a.r->C : 0, a.rmode, P.k, {}, {}, {}, {}, {}, x.H, x.W,
                  a.upin == 3 ? a.t : float(x.H - 1) / float(2 * x.H - 1), float(x.W - 1) / float(2 * x.W - 1), a.act1};
        if (a.upin == 3) pc.I = 10, pc.ics = 10;
        if (a.upin == 4) pc.I = 18, pc.ics = 18, pc.sy = a.t;
        if (a.upin == 2 && a.skip->C != x.C) throw std::runtime_error("skip channels " + op);
        for (int z = 0; z < 3; ++z) {
            pc.oco[z] = a.oco[z], pc.O[z] = a.O[z] ? a.O[z] : P.OB * 16, pc.act[z] = a.act[z], pc.rco[z] = a.rco[z];
            pc.scale[z] = a.scale[z];
        }
        // tile: R rows x 16 px x NB output blocks per subgroup, SG subgroups per workgroup
        // (picked from a sweep of R, NB, SG at 1080p, docs/FASE6-GPU.md: one row unless pooling, 2 output blocks, 4
        // subgroups; small 3x3 layers with few outputs on more, smaller workgroups; the up2-input heads on 8 subgroups)
        const int px = H * W;
        int R = a.pool ? 2 : 1, SG = 4, NB = P.OB % 2 ? 1 : 2;
        auto tiles = [&](int r) { return ((H + r - 1) / r) * ((W + 15) / 16); };
        if (P.k == 3 && !a.pool && px < 10000 && P.OB <= 4) NB = 1, SG = 2;
        if (P.k == 3 && P.OB == 8 && px < 4000) NB = 4;
        if (P.k == 1 && px < 1000) NB = 1;
        if (a.upin == 1 && P.nz > 1) SG = 8, NB = 1;
        if (cfg[0]) R = a.pool ? 2 : cfg[0], NB = P.OB % cfg[1] ? 1 : cfg[1], SG = cfg[2];
        if (a.P2) R = 1, NB = P.OB, SG = 4;
        if (a.P2 && (P.k != 1 || a.P2->k != 1 || a.P2->CB != P.OB || !tr)) throw std::runtime_error("chain " + op);
        int lds = ((uselds || a.upin == 4) && P.k == 3) ? P.CB * 16 : 0;   // the central fusion exists only on LDS
        if (lds && ((SG * R + 2) * 18 + (a.upin == 1 ? (SG * R / 2 + 4) * 13 : 0)) * (lds + 8) * 2 > 64 * 1024) lds = 0;
        if (a.upin == 4 && lds != 32) throw std::runtime_error("central fusion needs the LDS path " + op);
        // KEEP32: round only the accumulator rows that hold outputs (TR, every head below 8 outputs)
        int omax = std::max({pc.O[0], P.nz > 1 ? pc.O[1] : 0, P.nz > 2 ? pc.O[2] : 0});
        const int kp = sep || acc16 ? 0 : keep32;   // SEP and ACC16 keep the f16 accumulator
        int orows = kp && tr && P.OB == 1 && omax < 8 ? omax : 8;
        bool vec = P.I % 8 == 0 && x.C % 8 == 0 && a.ico % 8 == 0 && a.zic % 8 == 0;
        char kn[64];
        snprintf(kn, sizeof kn, "cf_r%d_n%d_s%d_v%d_u%d_p%d_t%d_c%d_l%d_e%d_k%d_o%d_q%d%s", R, NB, SG, int(vec), a.upin, a.pool, tr, a.P2 ? a.P2->OB : 0, lds, sep, kp, orows, k1cb && P.k == 1 ? P.CB : 0, acc16 ? "_a" : "");
        uint32_t gx = uint32_t((tiles(R) + SG - 1) / SG);
        if (lds) gx = uint32_t(((H + SG * R - 1) / (SG * R)) * ((W + 15) / 16));
        launch(kn, op, &pc, sizeof pc, gx, uint32_t(P.OB / NB), uint32_t(P.nz));
    }
    // y = act(conv(x)) [+ r]
    void conv(const Tensor& x, const Tensor* y, const std::string& layer, int act, const Tensor* r = nullptr,
              const Tensor* yp = nullptr, int pool = 0) {
        CF a;
        a.x = &x, a.y = y, a.yp = yp, a.pool = pool, a.r = r, a.rmode = r ? 1 : 0;
        a.act[0] = act, a.O[0] = layers.at(layer).O;
        convf(a, pack({layer}, false), layer);
    }
    void load_case() {
        for (std::ifstream f(dir / "meta.txt"); f;) {
            std::string key, rest;
            if (!(f >> key)) break;
            std::getline(f, rest);
            meta[key] = rest.substr(rest.find_first_not_of(' '));
        }
        std::ifstream wf(dir / "weights.txt");
        std::string n;
        Layer L;
        while (wf >> n >> L.O >> L.I >> L.k >> L.woff >> L.boff) layers[n] = L;
        std::ifstream bf(dir / "weights.bin", std::ios::binary);
        std::vector<char> blob((std::istreambuf_iterator<char>(bf)), {});
        if (blob.empty() || layers.empty()) throw std::runtime_error("no weights in " + dir.string());
        wh.resize(blob.size() / 2);
        memcpy(wh.data(), blob.data(), wh.size() * 2);
        pw = vk.create(4 * blob.size() + (1 << 20));   // padding of the small convs and heads
    }
    // a plan buffer as the input tensor n (f16 NHWC H x W x C), not owned
    void bind(const std::string& n, const Buffer& b, int H, int W, int C) {
        Tensor& x = t[n];
        if (b.size < size_t(H) * W * C * 2) throw std::runtime_error("bind: buffer too small for " + n);
        x.b = b, x.H = H, x.W = W, x.C = C, x.name = n;
    }
    void input(const std::string& n, int C) {
        int H = std::stoi(meta.at("H")), W = std::stoi(meta.at("W"));
        Tensor& x = make(n, H, W, C);
        std::ifstream f(dir / "ref" / (n + ".f16"), std::ios::binary);
        f.read(static_cast<char*>(x.b.map), std::streamsize(x.bytes()));
        if (size_t(f.gcount()) != x.bytes()) throw std::runtime_error("short input " + n);
    }

    // ---- DL2Net ----
    // returns the 8-channel head output [z0 4 | z1 1 | z2 3]
    Tensor stage(Tensor x, const std::string& s, const std::vector<std::string>& pre, const Tensor* U) {
        for (auto& n : pre) {   // conv + avgpool fused, the full-resolution output is not kept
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
        // bot0: the three heads share their input up2(x): one conv with their outputs side by side, up2 fused
        std::vector<std::string> h0 = {s + "_bot0.z0", s + "_bot0.z1", s + "_bot0.z2"};
        int Og = layers.at(h0[0]).O;
        Tensor& g = make(s + "_bot0", 2 * x.H, 2 * x.W, 3 * Og);
        splits[g.name] = {{h0[0], 0, Og}, {h0[1], Og, Og}, {h0[2], 2 * Og, Og}};
        {
            CF a;
            a.x = &x, a.upin = 1, a.y = &g, a.act[0] = 2, a.O[0] = 3 * Og;
            convf(a, pack(h0, true), s + "_bot0");
        }
        // bot1: head z = conv(up2(g_z)), one launch over z (gl_WorkGroupID.z), outputs [4 | 1 | 3]. One conv over all of g
        // with block-diagonal weights is exact too (zero blocks add exact zeros) but measured slower (FASE6-GPU.md).
        Tensor& o = make(s + "_bot1", 2 * g.H, 2 * g.W, 8);
        splits[o.name] = {{s + "_bot1.z0", 0, 4}, {s + "_bot1.z1", 4, 1}, {s + "_bot1.z2", 5, 3}};
        CF a;
        a.x = &g, a.upin = 1, a.zic = Og, a.y = &o;
        const int off[3] = {0, 4, 5}, cnt[3] = {4, 1, 3};
        for (int z = 0; z < 3; ++z) a.oco[z] = a.rco[z] = off[z], a.O[z] = cnt[z], a.act[z] = z ? 3 : 0, a.scale[z] = z ? 1.f : 2.f;
        if (U) a.r = U, a.rmode = 2;
        convf(a, pack({s + "_bot1.z0", s + "_bot1.z1", s + "_bot1.z2"}, false), s + "_bot1");
        return o;
    }
    void dl2() {
        Tensor &e0 = t.at("e0"), &e1 = t.at("e1"), &e2 = t.at("e2");
        const int H = e0.H, W = e0.W;
        const float tt = std::stof(meta.at("t"));
        // k_initial_merge fused into b0_pre (x0 is not kept), conv + avgpool
        Tensor& p0 = make("b0_pre.p", H / 2, W / 2, layers.at("b0_pre").O);
        {
            CF a;
            a.x = &e0, a.upin = 3, a.skip = &e1, a.skip2 = &e2, a.t = tt, a.yp = &p0, a.pool = 1, a.act[0] = 2, a.O[0] = p0.C;
            convf(a, pack({"b0_pre"}, false), "b0_pre");
        }
        Tensor o = stage(p0, "b0", {"b0_c0", "b0_c1"}, nullptr);
        Tensor& U = make("U", 2 * o.H, 2 * o.W, 8);
        splits["U"] = {{"U0", 0, 4}, {"U1", 4, 1}, {"U2", 5, 3}};
        // custom_upsample_hf + k_central_block fused into b1_c0 (x1 not kept, U written by it), conv + avgpool
        Tensor& p1 = make("b1_c0.p", H / 2, W / 2, layers.at("b1_c0").O);
        {
            CF a;
            a.x = &e0, a.upin = 4, a.skip = &e1, a.skip2 = &e2, a.o8 = &o, a.u8 = &U, a.t = tt, a.yp = &p1, a.pool = 1, a.act[0] = 2, a.O[0] = p1.C;
            convf(a, pack({"b1_c0"}, false), "b1_c0");
        }
        stage(p1, "b1", {"b1_c1"}, &U);
    }

    // ---- DL1Net ----
    void dl1() {
        static const char* enc[] = {"e0", "e1", "e2", "e3", "e4"};
        static const char* dec[][2] = {{"d4a", "d4b"}, {"d3a", "d3b"}, {"d2a", "d2b"}, {"d1a", "d1b"}, {"d0a", "d0b"}};
        Tensor x = t.at("x");
        std::vector<Tensor> skips;
        for (int i = 0; i < 5; ++i) {   // conv + maxpool fused: both outputs written (skip and next input)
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
            // k_upscale + k_element_wise fused into the input of the first conv; at chainmin pixels and up d?a -> d?b
            // in one kernel (d?a not kept), below that two launches (more subgroups per conv)
            Tensor& yb = make(nb, s.H, s.W, layers.at(nb).O);
            int actb = nb == "d0b" ? 0 : 1;
            CF a;
            a.x = &x, a.upin = 2, a.skip = &s;
            if (tr && s.H * s.W >= chainmin) {
                a.y = &yb, a.act1 = 1, a.act[0] = actb, a.O[0] = yb.C, a.P2 = &pack({nb}, false);
                convf(a, pack({na}, false), na + "+" + nb.substr(2));
            } else {
                Tensor& ya = make(na, s.H, s.W, layers.at(na).O);
                a.y = &ya, a.act[0] = 1, a.O[0] = ya.C;
                convf(a, pack({na}, false), na);
                conv(ya, &yb, nb, actb);
            }
            x = yb;
        }
    }

    void record() {
        if (meta.at("net") == "dl2") dl2();
        else dl1();
    }

    void dump() {
        fs::remove_all(dir / "gpu");
        fs::create_directories(dir / "gpu");
        for (auto& n : order) write_tensor(dir / "gpu", t[n]);
        if (meta.at("net") == "dl2") {
            auto sp = splits.find("b1_bot1");
            auto keep = sp->second;
            splits.erase(sp);
            write_tensor(dir / "gpu", t.at("b1_bot1"), "out");
            splits["b1_bot1"] = keep;
        } else {
            write_tensor(dir / "gpu", t.at("d0b"), "out");
        }
    }
};

