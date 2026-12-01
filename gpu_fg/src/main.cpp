// SPDX-License-Identifier: GPL-3.0-or-later
// ofg_fgrun: runs a plan of FG Lite kernels (docs/FASE7-GPU-CADEIA.md). The plan is a text file written by
// tools/fg_gpu.py, one command per line:
//   load NAME FILE.npy        buffer with the .npy data (created to its size, or copied into an existing NAME)
//   buf NAME BYTES            zeroed buffer
//   fill NAME U32             every u32 of NAME = U32
//   run SPV GX GY GZ ARGS...  push constants packed in order: a:NAME (u64 address, 8-aligned), u:N, i:N, f:X
//   save NAME FILE            raw bytes
//   dl1 WDIR X OUT HT WT      DL1Net (src/net.hpp, weights of tools/gpu_case.py in WDIR) on X (f16 HT x WT x 48);
//                             OUT = its f16 output (HT x WT x 16), a buffer owned by the net
//   dl2 WDIR E0 E1 E2 OUT H W T  DL2Net on e0 (H x W x 1), e1, e2 (x 4), f16; OUT = the 8-channel head output
//   time                      then runs are recorded in one command buffer with timestamps; `flush` submits
// Each run is its own submit (correctness); `time` mode batches runs between `time` and `flush`.
#include "net.hpp"
#include "vk.hpp"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <sstream>
#include <stdexcept>

using namespace ofg;

static std::vector<char> read_npy(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) throw std::runtime_error("cannot open " + p);
    std::vector<char> d((std::istreambuf_iterator<char>(f)), {});
    if (d.size() < 10 || memcmp(d.data(), "\x93NUMPY", 6)) throw std::runtime_error("not npy " + p);
    size_t hl, off;
    if (d[6] == 1) hl = uint8_t(d[8]) | (uint8_t(d[9]) << 8), off = 10;
    else hl = uint8_t(d[8]) | (uint8_t(d[9]) << 8) | (uint8_t(d[10]) << 16) | (size_t(uint8_t(d[11])) << 24), off = 12;
    std::string h(d.data() + off, hl);
    if (h.find("'fortran_order': True") != std::string::npos) throw std::runtime_error("fortran npy " + p);
    return std::vector<char>(d.begin() + off + hl, d.end());
}

int main(int argc, char** argv) {
    if (argc < 2) {
        std::cerr << "usage: ofg_fgrun plan.txt\n";
        return 2;
    }
    try {
        Vk vk;
        vk.init();
        std::map<std::string, Buffer> bufs;
        std::map<std::string, Kernel> kers;
        std::map<std::string, std::unique_ptr<Net>> nets;
        std::map<std::string, bool> alias;   // buffers owned by a net
        std::ifstream pf(argv[1]);
        std::string line;
        bool timing = false;
        std::vector<std::string> names;
        auto need = [&](const std::string& n) -> Buffer& {
            auto it = bufs.find(n);
            if (it == bufs.end()) throw std::runtime_error("no buffer " + n);
            return it->second;
        };
        while (std::getline(pf, line)) {
            std::istringstream ss(line);
            std::string cmd;
            if (!(ss >> cmd) || cmd[0] == '#') continue;
            if (cmd == "load") {
                std::string n, p;
                ss >> n >> p;
                auto d = read_npy(p);
                if (!bufs.count(n)) bufs[n] = vk.create(d.size());
                Buffer& b = bufs[n];
                if (b.size < d.size()) throw std::runtime_error("load too big for " + n);
                memcpy(b.map, d.data(), d.size());
            } else if (cmd == "buf") {
                std::string n;
                size_t sz;
                ss >> n >> sz;
                if (!bufs.count(n)) bufs[n] = vk.create(sz);
                memset(bufs[n].map, 0, bufs[n].size);
            } else if (cmd == "fill") {
                std::string n;
                uint32_t v;
                ss >> n >> v;
                Buffer& b = need(n);
                auto* p = static_cast<uint32_t*>(b.map);
                for (size_t i = 0; i < b.size / 4; ++i) p[i] = v;
            } else if (cmd == "save") {
                std::string n, p;
                ss >> n >> p;
                Buffer& b = need(n);
                std::ofstream o(p, std::ios::binary);
                o.write(static_cast<const char*>(b.map), std::streamsize(b.size));
            } else if (cmd == "time") {
                timing = true;
                names.clear();
                vk.begin();
                vk.stamp();
            } else if (cmd == "flush") {
                auto ms = vk.submit();
                for (size_t i = 0; i + 1 < ms.size() && i < names.size(); ++i)
                    printf("time %-40s %.4f ms\n", names[i].c_str(), ms[i + 1] - ms[i]);
                if (!ms.empty()) printf("time total %.4f ms\n", ms.back());
                timing = false;
            } else if (cmd == "dl1" || cmd == "dl2") {
                std::string wd, out;
                std::vector<std::string> in(cmd == "dl1" ? 1 : 3);
                ss >> wd;
                for (auto& n : in) ss >> n;
                int H, W;
                float tt = 0;
                ss >> out >> H >> W;
                if (cmd == "dl2") ss >> tt;
                auto& np = nets[wd];
                if (!np) {
                    np = std::make_unique<Net>(vk);
                    np->dir = wd;
                    np->load_case();
                }
                Net& net = *np;
                if (cmd == "dl1") net.bind("x", need(in[0]), H, W, 48);
                else {
                    net.bind("e0", need(in[0]), H, W, 1), net.bind("e1", need(in[1]), H, W, 4), net.bind("e2", need(in[2]), H, W, 4);
                    char b[32];
                    snprintf(b, sizeof b, "%.9g", tt);
                    net.meta["t"] = b;
                }
                net.timing = timing;
                net.ops.clear();
                if (!timing) vk.begin();
                if (cmd == "dl1") net.dl1(); else net.dl2();
                if (!timing) vk.submit();
                for (auto& o : net.ops) names.push_back(cmd + ":" + o);
                bufs[out] = net.t.at(cmd == "dl1" ? "d0b" : "b1_bot1").b;
                alias[out] = true;
            } else if (cmd == "run") {
                std::string spv, tok;
                uint32_t gx, gy, gz;
                ss >> spv >> gx >> gy >> gz;
                if (!kers.count(spv)) kers[spv] = vk.load(spv);
                uint8_t pc[256] = {};
                size_t o = 0;
                while (ss >> tok) {
                    char t = tok[0];
                    std::string v = tok.substr(2);
                    if (t == 'a') {
                        o = (o + 7) & ~size_t(7);
                        uint64_t a = v == "0" ? 0 : need(v).addr;
                        memcpy(pc + o, &a, 8), o += 8;
                    } else if (t == 'u') {
                        uint32_t x = uint32_t(std::stoul(v));
                        memcpy(pc + o, &x, 4), o += 4;
                    } else if (t == 'i') {
                        int32_t x = std::stoi(v);
                        memcpy(pc + o, &x, 4), o += 4;
                    } else if (t == 'f') {
                        float x = std::stof(v);
                        memcpy(pc + o, &x, 4), o += 4;
                    } else if (t == 'x') {   // f32 by its bits (exact)
                        uint32_t x = uint32_t(std::stoul(v, nullptr, 16));
                        memcpy(pc + o, &x, 4), o += 4;
                    } else throw std::runtime_error("bad arg " + tok);
                    if (o > 256) throw std::runtime_error("push constants > 256 B");
                }
                if (timing) {
                    vk.dispatch(kers[spv], pc, 256, gx, gy, gz);
                    vk.barrier();
                    vk.stamp();
                    names.push_back(spv.substr(spv.find_last_of("/\\") + 1));
                } else {
                    vk.begin();
                    vk.dispatch(kers[spv], pc, 256, gx, gy, gz);
                    vk.submit();
                }
            } else throw std::runtime_error("bad command " + cmd);
        }
        for (auto& [n, b] : bufs)
            if (!alias.count(n)) vk.destroy(b);
        fprintf(stderr, "ok (%s)\n", vk.name.c_str());
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << '\n';
        return 1;
    }
    return 0;
}
