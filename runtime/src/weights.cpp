// SPDX-License-Identifier: GPL-3.0-or-later
// DL1Net / DL2Net weights from the player's nvngx_dlssg.dll: C++ port of tools/dlssg_weights.py (uploads, find_net,
// dl1_layer, dl2_layer)
// and of the blob layout of tools/gpu_case.py write_weights (per conv w as [ky][kx][I][O] f16, then the bias f16, both
// 64-half aligned). Nothing is written to disk.
#include "weights.hpp"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <map>
#include <stdexcept>

namespace ofg {

namespace {

struct Sec { std::string name; uint32_t rva, vsize, raw, rsize; };

struct Pe {
    std::vector<uint8_t> d;
    std::vector<Sec> secs;
    uint32_t pdata_rva = 0, pdata_size = 0;
    template <class T> T at(size_t o) const {
        if (o + sizeof(T) > d.size()) throw std::runtime_error("nvngx_dlssg.dll: truncated");
        T v;
        memcpy(&v, d.data() + o, sizeof v);
        return v;
    }
    const Sec& sec(const char* n) const {
        for (auto& s : secs)
            if (s.name == n) return s;
        throw std::runtime_error(std::string("nvngx_dlssg.dll: no section ") + n);
    }
    int64_t off(uint32_t rva) const {
        for (auto& s : secs)
            if (s.rva <= rva && rva - s.rva < std::max(s.vsize, s.rsize)) return rva - s.rva >= s.rsize ? -1 : int64_t(s.raw) + (rva - s.rva);
        return -1;
    }
};

Pe load_pe(const std::wstring& path) {
    Pe p;
    std::ifstream f(fs::path(path), std::ios::binary);
    if (!f) throw std::runtime_error("cannot open nvngx_dlssg.dll");
    p.d.assign(std::istreambuf_iterator<char>(f), {});
    if (p.d.size() < 0x400) throw std::runtime_error("nvngx_dlssg.dll: too small");
    if (p.at<uint16_t>(0) != 0x5a4d) throw std::runtime_error("nvngx_dlssg.dll: not a PE");
    uint32_t e = p.at<uint32_t>(0x3c);
    if (p.at<uint32_t>(e) != 0x4550) throw std::runtime_error("nvngx_dlssg.dll: not a PE");
    uint16_t nsec = p.at<uint16_t>(e + 6), optsz = p.at<uint16_t>(e + 20);
    size_t opt = e + 24;
    if (p.at<uint16_t>(opt) != 0x20b) throw std::runtime_error("nvngx_dlssg.dll: not PE32+");
    if (optsz < 112 + 8 * 4 || p.at<uint32_t>(opt + 108) < 4) throw std::runtime_error("nvngx_dlssg.dll: no exception directory");
    p.pdata_rva = p.at<uint32_t>(opt + 112 + 8 * 3), p.pdata_size = p.at<uint32_t>(opt + 112 + 8 * 3 + 4);
    for (int i = 0; i < nsec; ++i) {
        size_t o = opt + optsz + 40 * i;
        Sec s;
        s.vsize = p.at<uint32_t>(o + 8), s.rva = p.at<uint32_t>(o + 12), s.rsize = p.at<uint32_t>(o + 16), s.raw = p.at<uint32_t>(o + 20);
        char nm[9] = {};
        memcpy(nm, p.d.data() + o, 8);   // within the checked reads above
        s.name = nm;
        p.secs.push_back(s);
    }
    return p;
}

struct L1 { const char* name; int cin, cout, k; };
const L1 kDL1[] = {{"e0", 48, 32, 3}, {"e1", 32, 64, 1}, {"e2", 64, 128, 3}, {"e3", 128, 128, 3}, {"e4", 128, 256, 3},
                   {"m0", 256, 512, 1}, {"m1", 512, 256, 1}, {"d4a", 256, 256, 1}, {"d4b", 256, 128, 1}, {"d3a", 128, 128, 1},
                   {"d3b", 128, 128, 1}, {"d2a", 128, 128, 1}, {"d2b", 128, 64, 1}, {"d1a", 64, 64, 1}, {"d1b", 64, 32, 1},
                   {"d0a", 32, 32, 1}, {"d0b", 32, 16, 1}};

// {function begin rva: [(src rva, size)]} of the calls to the upload function (mov r9d, imm32 / lea r8, [rip+disp32]
// before the call), as uploads() in dlssg_weights.py
std::map<uint32_t, std::vector<std::pair<uint32_t, uint32_t>>> uploads(const Pe& pe) {
    const Sec& text = pe.sec(".text");
    const Sec& rd = pe.sec(".rdata");
    const auto& d = pe.d;
    size_t base = text.raw, end = std::min<size_t>(d.size(), size_t(text.raw) + text.rsize);
    struct Hit { uint32_t at, tgt, src, size; };
    std::vector<Hit> found;
    size_t prev = base;
    for (size_t i = base; i + 5 <= end; ++i) {
        if (d[i] != 0xe8) continue;
        int32_t rel;
        memcpy(&rel, &d[i + 1], 4);
        uint32_t tgt = uint32_t(text.rva + (i - base) + 5 + int64_t(rel));
        if (!(text.rva <= tgt && tgt < text.rva + text.vsize)) continue;
        size_t w0 = std::max(prev, i >= 96 ? i - 96 : 0);
        prev = i + 5;
        // last lea r8, [rip+x] (4c 8d 05) and last mov r9d, imm (41 b9) in the window
        int64_t j = -1, k = -1;
        for (size_t q = w0; q + 3 <= i; ++q)
            if (d[q] == 0x4c && d[q + 1] == 0x8d && d[q + 2] == 0x05) j = int64_t(q);
        for (size_t q = w0; q + 2 <= i; ++q)
            if (d[q] == 0x41 && d[q + 1] == 0xb9) k = int64_t(q);
        if (j < 0 || k < 0 || size_t(j) + 7 > i || size_t(k) + 6 > i) continue;
        int32_t disp;
        memcpy(&disp, &d[size_t(j) + 3], 4);
        uint32_t src = uint32_t(text.rva + (size_t(j) + 7 - base) + int64_t(disp));
        uint32_t size;
        memcpy(&size, &d[size_t(k) + 2], 4);
        found.push_back({uint32_t(text.rva + (i - base)), tgt, src, size});
    }
    std::map<uint32_t, int> cand;
    for (auto& h : found)
        if (rd.rva <= h.src && h.src < rd.rva + rd.vsize && h.size > 0 && h.size < (1u << 24)) ++cand[h.tgt];
    if (cand.empty()) throw std::runtime_error("nvngx_dlssg.dll: no weight upload found");
    uint32_t up = std::max_element(cand.begin(), cand.end(), [](auto& a, auto& b) { return a.second < b.second; })->first;
    int64_t po = pe.off(pe.pdata_rva);
    if (po < 0) throw std::runtime_error("nvngx_dlssg.dll: no exception directory");
    std::vector<std::pair<uint32_t, uint32_t>> funcs;
    for (uint32_t n = 0; n < pe.pdata_size / 12; ++n) funcs.push_back({pe.at<uint32_t>(size_t(po) + 12 * n), pe.at<uint32_t>(size_t(po) + 12 * n + 4)});
    std::sort(funcs.begin(), funcs.end());
    std::map<uint32_t, std::vector<std::pair<uint32_t, uint32_t>>> by;
    for (auto& h : found) {
        if (h.tgt != up) continue;
        auto it = std::upper_bound(funcs.begin(), funcs.end(), std::make_pair(h.at, 0xffffffffu));
        uint32_t fb = 0;
        if (it != funcs.begin() && (it - 1)->first <= h.at && h.at < (it - 1)->second) fb = (it - 1)->first;
        by[fb].push_back({h.src, h.size});
    }
    return by;
}

// the one upload sequence of a net (same in every variant that has it)
const std::vector<std::pair<uint32_t, uint32_t>>& find_net(const std::map<uint32_t, std::vector<std::pair<uint32_t, uint32_t>>>& by,
                                                          const std::vector<uint32_t>& sizes, const char* net, int& hits) {
    const std::vector<std::pair<uint32_t, uint32_t>>* lst = nullptr;
    hits = 0;
    for (auto& [f, l] : by) {
        if (l.size() != sizes.size()) continue;
        bool ok = true;
        for (size_t i = 0; i < l.size() && ok; ++i) ok = l[i].second == sizes[i];
        if (!ok) continue;
        if (!lst) lst = &l;
        else if (*lst != l) throw std::runtime_error(std::string("nvngx_dlssg.dll: ") + net + " sources differ between variants");
        ++hits;
    }
    if (!lst) throw std::runtime_error(std::string("nvngx_dlssg.dll: no upload sequence matches the ") + net + " table (structure changed?)");
    return *lst;
}

const uint16_t* source(const Pe& pe, std::pair<uint32_t, uint32_t> s) {
    int64_t so = pe.off(s.first);
    if (so < 0 || size_t(so) + s.second > pe.d.size()) throw std::runtime_error("nvngx_dlssg.dll: weight source outside the file");
    return reinterpret_cast<const uint16_t*>(pe.d.data() + so);
}

size_t put(Weights& out, const std::vector<uint16_t>& a) {
    size_t o = out.wh.size();
    out.wh.insert(out.wh.end(), a.begin(), a.end());
    out.wh.resize(out.wh.size() + ((64 - a.size() % 64) % 64), 0);
    return o;
}

using Uploads = std::map<uint32_t, std::vector<std::pair<uint32_t, uint32_t>>>;

void dl1(const Pe& pe, const Uploads& by, Weights& out, std::string& log) {
    std::vector<uint32_t> sizes;
    for (auto& L : kDL1) sizes.push_back(uint32_t(2 * (2 * L.cout * L.cin * L.k * L.k + L.cout * 16)));
    int hits = 0;
    const auto& lst = find_net(by, sizes, "DL1Net", hits);
    out.wh.clear();
    out.layers.clear();
    for (size_t li = 0; li < sizes.size(); ++li) {
        const L1& L = kDL1[li];
        const uint16_t* buf = source(pe, lst[li]);
        const int O = L.cout, I = L.cin, k = L.k;
        const size_t n = size_t(O) * I * k * k;
        // mma B fragments (dlssg_weights.py dl1_layer) -> [ky][kx][I][O]
        std::vector<uint16_t> w(n), b(O);
        for (int o = 0; o < O; ++o)
            for (int i = 0; i < I; ++i)
                for (int tap = 0; tap < k * k; ++tap) {
                    int kk = i % 16;
                    size_t idx = ((size_t(o / 8) * k * k + tap) * (I / 16) + i / 16) * 128 + ((o % 8) * 4 + (kk % 8) / 2) * 4 + kk % 2 + 2 * (kk >= 8);
                    w[(size_t(tap) * I + i) * O + o] = buf[idx];
                }
        // f16 bias -> f32 -> f16 is the identity except for signalling NaNs (none here)
        for (int o = 0; o < O; ++o) b[o] = buf[2 * n + size_t(o / 8) * 128 + o % 8];
        Layer lay;
        lay.O = O, lay.I = I, lay.k = k;
        lay.woff = put(out, w);
        lay.boff = put(out, b);
        out.layers[L.name] = lay;
    }
    log += "DL1Net: 17 layers from " + std::to_string(hits) + " upload sequences";
}

// DL2Net (dlssg_weights.py DL2 / dl2_layer): all 3x3, weights and bias as two uploads per layer; b8 layout =
// [O/8][tap][Ip/8][8 o][8 i] (Ip = cin rounded up to 8, b0_pre 16), ohwi = dense [O][tap][I]. Units as gpu_case.py:
// bot0 split per head (.z0..2), bot1 by output rows 0:4, 4:5, 5:8.
struct L2 {
    std::string name;
    int cin, cout, heads, ip;
    bool ohwi;
};
std::vector<L2> dl2_table() {
    std::vector<L2> t{{"b0_pre", 10, 32, 1, 16, false}, {"b0_c0", 32, 32, 1, 32, false}, {"b0_c1", 32, 64, 1, 32, false}};
    for (int i = 0; i < 8; ++i) t.push_back({"b0_r" + std::to_string(i / 2) + "ab"[i % 2], 64, 64, 1, 64, false});
    t.push_back({"b0_bot0", 64, 32, 3, 64, false}), t.push_back({"b0_bot1", 32, 8, 1, 32, false});
    t.push_back({"b1_c0", 18, 16, 1, 18, true}), t.push_back({"b1_c1", 16, 32, 1, 16, false});
    for (int i = 0; i < 8; ++i) t.push_back({"b1_r" + std::to_string(i / 2) + "ab"[i % 2], 32, 32, 1, 32, false});
    t.push_back({"b1_bot0", 32, 16, 3, 32, false}), t.push_back({"b1_bot1", 16, 8, 1, 16, false});
    return t;
}

void dl2(const Pe& pe, const Uploads& by, Weights& out, std::string& log) {
    const auto tab = dl2_table();
    std::vector<uint32_t> sizes;
    for (auto& L : tab) sizes.push_back(uint32_t(2 * L.heads * L.cout * L.ip * 9)), sizes.push_back(uint32_t(2 * L.heads * L.cout));
    int hits = 0;
    const auto& lst = find_net(by, sizes, "DL2Net", hits);
    out.wh.clear();
    out.layers.clear();
    for (size_t li = 0; li < tab.size(); ++li) {
        const L2& L = tab[li];
        const uint16_t *wb = source(pe, lst[2 * li]), *bb = source(pe, lst[2 * li + 1]);
        const int I = L.cin;
        const size_t per = size_t(L.cout) * L.ip * 9;
        auto at = [&](int z, int o, int i, int tap) {
            size_t idx = L.ohwi ? (size_t(o) * 9 + tap) * I + i : ((size_t(o / 8) * 9 + tap) * L.ip + size_t(i / 8) * 8) * 8 + (o % 8) * 8 + i % 8;
            return wb[z * per + idx];
        };
        // one unit: head z, outputs o0 .. o0 + O - 1 -> [ky][kx][I][O] + bias
        auto unit = [&](const std::string& n, int z, int o0, int O) {
            std::vector<uint16_t> w(size_t(9) * I * O), b(O);
            for (int tap = 0; tap < 9; ++tap)
                for (int i = 0; i < I; ++i)
                    for (int o = 0; o < O; ++o) w[(size_t(tap) * I + i) * O + o] = at(z, o0 + o, i, tap);
            for (int o = 0; o < O; ++o) b[o] = bb[size_t(z) * L.cout + o0 + o];
            Layer lay;
            lay.O = O, lay.I = I, lay.k = 3;
            lay.woff = put(out, w);
            lay.boff = put(out, b);
            out.layers[n] = lay;
        };
        const std::string tail = L.name.substr(L.name.size() - 5);
        if (tail == "_bot0")
            for (int z = 0; z < 3; ++z) unit(L.name + ".z" + std::to_string(z), z, 0, L.cout);
        else if (tail == "_bot1") {
            const int off[4] = {0, 4, 5, 8};
            for (int z = 0; z < 3; ++z) unit(L.name + ".z" + std::to_string(z), 0, off[z], off[z + 1] - off[z]);
        } else unit(L.name, 0, 0, L.cout);
    }
    log += ", DL2Net: " + std::to_string(tab.size()) + " layers from " + std::to_string(hits) + " upload sequences";
}

}  // namespace

void load_weights(const std::wstring& dll, Weights& w1, Weights* w2, std::string& log) {
    Pe pe = load_pe(dll);
    auto by = uploads(pe);
    log.clear();
    dl1(pe, by, w1, log);
    if (w2) dl2(pe, by, *w2, log);
}

}  // namespace ofg
