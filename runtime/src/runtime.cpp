// SPDX-License-Identifier: GPL-3.0-or-later
// OpenFG runtime: the FG Lite (preset C) chain of tools/fg_gpu.py build() (docs/FASE7-GPU-CADEIA.md), or preset A
// (build_a: fused blend, DL2Net, output pull / push), recorded into the host's D3D12 lists, with the state between real
// frames (RENAME, FIACAO §4.1) as two buffer sets swapped per real frame. docs/FASE8-RUNTIME.md, docs/FASE9-PRESET-A.md.
// The same chain on a Vulkan game's own device (OfgCreateVk): VkHostGpu, vkhost.cpp.
// Outside Windows (a Vulkan layer in a Linux game process) only the Vulkan host is built.
#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <shlobj.h>
#else
#include <dlfcn.h>
#endif
#include <vulkan/vulkan.h>

#define OPENFG_BUILD
#include "openfg_api.h"

#include "fnv.hpp"
#include "gpu.hpp"
#include "vkinst.hpp"
#include "net.hpp"
#include "weights.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>

namespace fs = std::filesystem;
using namespace ofg;

namespace {

// the kernels this build's push constants fit; one whose layout changes takes a new name too, for the older builds
constexpr struct { const char* name; uint64_t id; } kKernelIds[] = {
#include "kernel_ids.inc"
};

thread_local std::string g_create_error;   // OfgGetLastError(null): the last create on the calling thread

// texture formats the ingest / pack_a kernels know (codes as in the shaders)
enum Fmt { F_NONE = 0, F_RGBA8 = 1, F_BGRA8, F_RGB10A2, F_RGBA16F, F_RG16F, F_RG32F, F_R32F, F_R16F, F_R16, F_R11G11B10F, F_RGBA32F, F_D24, F_RGB9E5 = 13, F_BGR10A2 };   // F_BGR10A2: VK_FORMAT_A2R10G10B10 (R and B swapped)

#ifdef _WIN32
Fmt fmt_of(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case DXGI_FORMAT_R8G8B8A8_TYPELESS: return F_RGBA8;
    case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8X8_TYPELESS: return F_BGRA8;
    case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R10G10B10A2_TYPELESS: return F_RGB10A2;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_TYPELESS: return F_RGBA16F;
    case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R16G16_TYPELESS: return F_RG16F;
    case DXGI_FORMAT_R32G32_FLOAT: case DXGI_FORMAT_R32G32_TYPELESS: return F_RG32F;
    case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_D32_FLOAT: case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: return F_R32F;
    case DXGI_FORMAT_R16_FLOAT: return F_R16F;
    case DXGI_FORMAT_R16_UNORM: case DXGI_FORMAT_D16_UNORM: case DXGI_FORMAT_R16_TYPELESS: return F_R16;
    case DXGI_FORMAT_R11G11B10_FLOAT: return F_R11G11B10F;
    case DXGI_FORMAT_R9G9B9E5_SHAREDEXP: return F_RGB9E5;
    case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R32G32B32A32_TYPELESS: return F_RGBA32F;
    case DXGI_FORMAT_D24_UNORM_S8_UINT: case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: return F_D24;
    default: return F_NONE;
    }
}
#endif
Fmt fmt_of_vk(uint32_t f) {
    switch (VkFormat(f)) {
    case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_A8B8G8R8_UNORM_PACK32: case VK_FORMAT_A8B8G8R8_SRGB_PACK32:
        return F_RGBA8;
    case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB: return F_BGRA8;
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return F_RGB10A2;
    case VK_FORMAT_A2R10G10B10_UNORM_PACK32: return F_BGR10A2;
    case VK_FORMAT_R16G16B16A16_SFLOAT: return F_RGBA16F;
    case VK_FORMAT_R16G16_SFLOAT: return F_RG16F;
    case VK_FORMAT_R32G32_SFLOAT: return F_RG32F;
    case VK_FORMAT_R32_SFLOAT: case VK_FORMAT_D32_SFLOAT: case VK_FORMAT_D32_SFLOAT_S8_UINT: return F_R32F;
    case VK_FORMAT_R16_SFLOAT: return F_R16F;
    case VK_FORMAT_R16_UNORM: case VK_FORMAT_D16_UNORM: case VK_FORMAT_D16_UNORM_S8_UINT: return F_R16;
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32: return F_R11G11B10F;
    case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32: return F_RGB9E5;
    case VK_FORMAT_R32G32B32A32_SFLOAT: return F_RGBA32F;
    case VK_FORMAT_D24_UNORM_S8_UINT: case VK_FORMAT_X8_D24_UNORM_PACK32: return F_D24;
    default: return F_NONE;
    }
}
uint32_t bpp(Fmt f) {
    switch (f) {
    case F_RGBA16F: case F_RG32F: return 8;
    case F_R16F: case F_R16: return 2;
    case F_RGBA32F: return 16;
    default: return 4;
    }
}
bool rgb10(Fmt f) { return f == F_RGB10A2 || f == F_BGR10A2; }
uint32_t pitch_of(uint32_t w, Fmt f) { return (w * bpp(f) + 255u) & ~255u; }

// push constants packed as the plan runner does: u64 addresses 8-aligned, 4-byte scalars in order
struct PC {
    uint8_t b[256] = {};
    uint32_t n = 0;
    PC& a(const Buffer& x) { return a(x.addr); }
    PC& a(uint64_t v) {
        n = (n + 7) & ~7u;
        memcpy(b + n, &v, 8), n += 8;
        return *this;
    }
    PC& i(int32_t v) { memcpy(b + n, &v, 4), n += 4; return *this; }
    PC& u(uint32_t v) { memcpy(b + n, &v, 4), n += 4; return *this; }
    PC& f(float v) { memcpy(b + n, &v, 4), n += 4; return *this; }
    PC& f(double v) { return f(float(v)); }
};

uint32_t gdiv(uint32_t a, uint32_t b) { return (a + b - 1) / b; }
uint32_t cdiv(uint32_t a, uint32_t k) { return (a + (1u << k) - 1) >> k; }   // interm.py _ceil_div

// a host texture as the chain sees it: size and format from the D3D12 resource or the OfgVkImage
struct TexD {
    Img img;
    uint32_t w = 0, h = 0, raw = 0;
    uint32_t usage = 0;   // Vulkan host: VkImageUsageFlags, 0 when the host does not say (vk_usage)
    Fmt f = F_NONE;
    void* d3d = nullptr;   // ID3D12Resource*
};

// views.glsl: an Img code with kView is game_in[address], format | xfer << 8
constexpr int kView = 1 << 30;
enum { V_BB, V_HL, V_UI, V_DEP, V_MV, V_OUT };   // game_in, and the outputs (OfgContext::direct)
static_assert(V_OUT == kViewIn && OFG_MAX_GENERATED == kViewOut);

struct Slot {
    Buffer depth, mv, hl, ui;   // raw copies
    Fmt fd = F_NONE, fm = F_NONE, fh = F_NONE, fu = F_NONE;
    uint32_t dw = 0, dh = 0, mw = 0, mh = 0, hw = 0, hh = 0, uw = 0, uh = 0;
    float mvs[2] = {};
    float M[16] = {}, Mi[16] = {};
    int inverted = 1;
    bool reset = false, valid = false;
    TexD tex[kViewIn];  // by V_*: the host's textures; with keep they are read when the real frame is made
    void* list = nullptr;   // keep: the list that must be on
    uint32_t live = 0;      // bits V_*: the inputs not copied by frame_inputs (keep: all; late)
    bool est = false;   // no matrices from the host: ClipToPrevClip estimated from depth + MVs (mfit)
    bool has_ui() const { return fu != F_NONE || fh != F_NONE; }   // UI given, or estimated from the HUD-less
};

}  // namespace

struct OfgContext {
    std::mutex m;
    std::string err;
    OfgLogFn logfn = nullptr;
    std::unique_ptr<Gpu> gpu;
    bool vk = false;               // the Vulkan host (OfgCreateVk): OfgTexture.resource is an OfgVkImage*, state a VkImageLayout
    void* vk_device = nullptr;     // its VkDevice (OfgDestroyNow)
    bool vk_usage = false;         // OfgVkDevice.image_usage
    VkHostGpu* vkd3d = nullptr;    // Proton: gpu on vkd3d-proton's VkDevice, the textures D3D12 resources read as its images
    std::unique_ptr<Net> net, net2;
    std::map<std::string, Kernel> k;
    fs::path spv;
    // h = (hw, hh): the motion chain (W / 2); l = (lw, lh): the DL1Net side (W / d2, d2 = 4 above 1440 lines);
    // n: log2 size of the Prev2Curr fill, ps = n - 9 its first pushed level (pipeline.Dims, prev2curr_fill)
    uint32_t W = 0, H = 0, hw = 0, hh = 0, lw = 0, lh = 0, d2 = 2, n = 10, ps = 1, Wt = 0, Ht = 0, pl = 0, pr = 0, pt = 0, pb = 0;
    // preset A (pipeline.py Dims): fused pyramid k, its grid (W2, H2), DL2Net size (wl, hl), output levels nl (interm.py n)
    bool A = false;
    uint32_t ka = 0, W2 = 0, H2 = 0, wl = 0, hl = 0, nl = 0;
    Fmt fout = F_NONE;
    uint32_t raw_bb = 0;   // the backbuffer format given at Create (for the log)
    bool wide = false, hdr = false;
    bool hdr10 = false;   // RGB10A2 is HDR10 (PQ BT.2020): worked on in the SDR-like space (OfgCreateInfo.color_space 1, OFG_HDR10 for tests)
    bool cubic = false;   // blend_lite cubic: Catmull-Rom re-sampling where the candidates agree (OfgCreateInfo.cubic_warp, OFG_CUBIC for tests)
    float pw = 2.5f;   // HDR paper white of the SDR-like space, scRGB units (OfgCreateInfo.hdr_paper_white / 80, OFG_HDR_PW nits for tests)
    bool est_m = false;   // estimate ClipToPrevClip when the host gives none (OfgCreateInfo.estimate_camera, OFG_EST_M for tests)
    static constexpr uint32_t kMfitGroups = 64;   // mfit workgroups (256 lanes, one part each); msolve sums the parts 16 at a time
    // where the Downsample reads bb, HUD-less and UI this frame, and how (4: f32 copy; < 0: 8-bit texture as copied)
    uint64_t a_bb = 0, a_hl = 0, a_ui = 0;
    int c_bb = 4, c_hl = 4, c_ui = 4;
    uint64_t a_dep = 0, a_mv = 0;   // where imp reads depth and MVs (c 0: in_depth / in_mv, < 0: the copy as is)
    int c_dep = 0, c_mv = 0;
    float k20[3] = {};   // fg_common.glsl mv20: how the frame's 0x20 is kept
    uint32_t tap_rw = 0, tap_rh = 0;   // the render size of `taps`
    int c_lo = 0;   // low-size colour 0x11: f16 RGBA (q16 values; -(lw * 8 + 3))
    int c_st = 4;   // full-size state 0x1 / 0xe / 0x2 / 0xf: f16 RGBA (it only holds f16 values)   // 10-bit / FP16 outputs: f32 out, no 8-bit step; FP16 = scRGB, worked on in PQ
    float ui_thr = 0.f;
    // full-size MV warp where f-1 and f agree (blend_lite hmv; OfgCreateInfo.sharp_warp, or OFG_HQ_WARP = threshold for tests)
    float hq_thr = 0.f;
    float cand_pick = 0.f;   // blend_lite cpick: the nearer side where the weights take both moved frames that still differ (OfgCreateInfo.candidate_pick, OFG_CAND_PICK for tests)
    float cand_gate = 0.f;   // blend_lite cgate: the candidate blend only where the DLSS-FG weights take both moved frames (OfgCreateInfo.candidate_gate, OFG_CAND_GATE for tests)
    float cand_thr = 0.f;   // blend_lite cthr: the moved candidates blended by t where they agree (OfgCreateInfo.candidate_blend, OFG_CAND_BLEND for tests)
    // (only on frames with a HUD-less: without one the UI moves with the scene and the blend by t smears it, UI area -9 dB)
    int uirc = 0;   // UI recomposition in blend_lite: 1 = the nearer real frame's UI (OfgCreateInfo.ui_recompose, OFG_UI_RECOMP for tests)
    // 3 = auto: 1 on frames with a HUD-less and a UI texture from the host, else 0; any mode needs the HUD-less
    // scRGB working space (ingest xfer): 3 = SDR-like knee in BT.2020, paper white 200 nits at 0.85 (the
    // chain and the DL1Net were made for SDR codes); 1 = PQ BT.2020 (OfgCreateInfo.hdr_space 1, or OFG_HDR_SPACE for tests)
    int hdr_x = 3;
    uint32_t mv_rw = 0, mv_rh = 0;
    float mv_s[2] = {};
    // buffers
    std::map<std::string, Buffer> b;
    struct State {
        Buffer s0e, s0f, s11, s13, s14, s07, s15, s21, s23, lz;
        Buffer hlr, uir;   // the 8-bit HUD-less and UI kept from the slot (low, ua)
        uint64_t low = 0, ua = 0;   // blend_lite's low0 / low1 of this frame, and the UI texture its .w comes from (0: low's own)
        int c_low = 0, c_ua = 0;
        int c_col = 0;   // s0e: c_st (f16), or RGBA8 with alpha 255 = UI (the same values) from an 8-bit backbuffer / HUD-less
    } st[2];
    int ds_flags = 0;   // the downsample's `flags` this frame
    // bits V_*: the game's textures read and stored into through views (OFG_DIRECT: tests, A/B)
    int direct = 0;
    uint32_t nout = 0;   // outputs stored through views in this recording
    // preset C: the downsample decodes a 10-bit / FP16 / RGB9E5 backbuffer and HUD-less itself, no ingest into f32. (Its
    // HUD-less bilinear at a pixel's centre is that pixel while the values are finite: not FP16 taken as is)
    bool ds_view = false;   // the downsample's *_v kernel
    bool wide_in(Fmt f, uint32_t w, uint32_t h, int x) const { return !A && w == W && h == H && (rgb10(f) || f == F_RGB9E5 || (f == F_RGBA16F && x)); }
    bool wide_ui(const Slot& s) const { return !A && s.uw == W && s.uh == H && (rgb10(s.fu) || s.fu == F_RGBA16F); }   // its alpha read as given
    int xf_bb() const { return hdr ? hdr_x : hdr10 ? 5 : 0; }
    // a float HUD-less beside an scRGB/HDR backbuffer is linear float too; other formats are taken as the backbuffer's encoding
    int xf_hl(Fmt f) const { return hdr && (f == F_RGBA16F || f == F_RGBA32F || f == F_R11G11B10F || f == F_RGB9E5) ? hdr_x : hdr10 && rgb10(f) ? 5 : 0; }
    int cur = 0;
    int history = 0;
    bool sig_ok = false;
    int last_presence = -1;   // UI / HUD-less given: a change resets the history (FIACAO §6 (c))
    Slot slots[OFG_SLOTS];
    uint32_t gen_slot = 0;
    uint32_t stamp_counts[Gpu::kSlots] = {};
    OfgInfo info{};
    // OFG_PROF=<file>: per-dispatch timestamps, mean per kernel (R = real frame, G = per generated, I = inputs) at destroy
    std::map<std::string, std::pair<double, int>> prof;
    std::vector<std::string> prof_order;
    int prof_reads = 0;
    void prof_add(uint32_t ring, bool inputs) {
        if (!gpu->prof()) return;
        const auto& lab = gpu->labels(ring);
        std::vector<uint64_t> ts(lab.size());
        if (ts.size() < 2 || !gpu->read_stamps(ring, ts)) return;
        if (++prof_reads < 40) return;
        const double f = 1000.0 / double(gpu->timestamp_frequency());
        int marks = 0;
        for (size_t i = 0; i < lab.size(); ++i) {
            if (lab[i] == "#") { ++marks; continue; }
            if (i == 0) continue;
            std::string key = std::string(inputs ? "I " : marks <= 1 ? "R " : "G ") + lab[i];
            if (!prof.count(key)) prof_order.push_back(key);
            auto& e = prof[key];
            e.first += double(ts[i] - ts[i - 1]) * f, e.second += 1;
        }
    }

    ~OfgContext() {
        if (!gpu) return;
        if (const char* pf = getenv("OFG_PROF"); pf && *pf && !prof.empty()) {
            if (FILE* fo = fopen(pf, "w")) {
                // per real frame: R entries once, G entries per generated (count / reads), I once
                for (auto& key : prof_order) {
                    auto& e = prof[key];
                    fprintf(fo, "%s %.4f %d\n", key.c_str(), e.first / e.second, e.second);
                }
                fclose(fo);
            }
        }
        net.reset(), net2.reset();
        for (auto& [n, x] : b) gpu->destroy(x);
        for (auto& s : st)
            for (Buffer* x : {&s.s0e, &s.s0f, &s.s11, &s.s13, &s.s14, &s.s07, &s.s15, &s.s21, &s.s23, &s.lz, &s.hlr, &s.uir}) gpu->destroy(*x);
        for (auto& s : slots)
            for (Buffer* x : {&s.depth, &s.mv, &s.hl, &s.ui}) gpu->destroy(*x);
        for (auto& [n, x] : k) gpu->destroy(x);
    }
    void log(int lvl, const char* fmt, ...) {
        if (!logfn) return;
        char buf[1024];
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(buf, sizeof buf, fmt, ap);
        va_end(ap);
        logfn(lvl, buf);
    }
    Buffer& B(const char* n) { return b.at(n); }
    Buffer& mk(const std::string& n, uint64_t size) {
        auto it = b.find(n);
        if (it == b.end()) it = b.emplace(n, gpu->create(size)).first;
        return it->second;
    }
    const Kernel& K(const char* n) {
        auto it = k.find(n);
        if (it != k.end()) return it->second;
        return k[n] = gpu->load(spv / (std::string(n) + ".spv"));
    }
    void run(const char* n, uint32_t gx, uint32_t gy, uint32_t gz, const PC& pc) { gpu->dispatch(K(n), pc.b, pc.n, gx, gy, gz); }
    void run(const char* n, std::pair<uint32_t, uint32_t> g, const PC& pc) { run(n, g.first, g.second, 1, pc); }
    static std::pair<uint32_t, uint32_t> g16(uint32_t w, uint32_t h) { return {gdiv(w, 16), gdiv(h, 16)}; }
    // level k of the half-resolution pyramid, and the window of PushFine at level k (prev2curr_push_fine sh(k))
    std::pair<uint32_t, uint32_t> lv(uint32_t kk) const { return {(hw + (1u << kk) - 1) >> kk, (hh + (1u << kk) - 1) >> kk}; }
    std::pair<uint32_t, uint32_t> fine(uint32_t kk) const {
        auto [w, h] = lv(kk);
        return {std::min(1u << (n - kk), w + 2), std::min(1u << (n - kk), h + 2)};
    }

    void ensure(Buffer& x, uint64_t size) {
        if (x.res && x.size >= size) return;
        if (x.res) gpu->destroy(x);
        x = gpu->create(size);
    }

    TexD tex(const OfgTexture& t) const {
        TexD d;
        if (!t.resource) return d;
        if (vk) {
            auto* v = static_cast<const OfgVkImage*>(t.resource);
            d.img = {reinterpret_cast<void*>(uintptr_t(v->image)), t.state, v->format}, d.w = v->width, d.h = v->height, d.raw = v->format;
            d.f = fmt_of_vk(v->format), d.usage = vk_usage ? v->usage : 0;
        } else {
#ifdef _WIN32
            auto* r = static_cast<ID3D12Resource*>(t.resource);
            D3D12_RESOURCE_DESC rd = r->GetDesc();
            d.img = vkd3d ? vkd3d->d3d12_image(r, t.state) : Img{r, t.state, uint32_t(rd.Format)};
            d.d3d = r, d.w = uint32_t(rd.Width), d.h = rd.Height, d.raw = uint32_t(rd.Format);
            d.f = fmt_of(rd.Format);
#endif
        }
        d.img.bpp = bpp(d.f);
        return d;
    }
    // outputs and backbuffers take W x H copies with the backbuffer's pitch: another texel size would copy past the rows
    void check_size(const OfgTexture& t, const char* what) {
        const TexD d = tex(t);
        if (d.w < W || d.h < H) throw std::invalid_argument(std::string(what) + " smaller than the frame: recreate");
        if (d.f != fout) {
            const std::string e = std::string(what) + " format " + std::to_string(d.raw) + " is not the backbuffer's (" +
                                  std::to_string(raw_bb) + "): recreate";
            log(1, "OpenFG: %s", e.c_str());
            throw std::invalid_argument(e);
        }
    }
    // an output / backbuffer copied as the frame format
    Img img(const OfgTexture& t) const {
        if (vkd3d) {
            Img i = vkd3d->d3d12_image(t.resource, t.state);
            i.bpp = bpp(fout);
            return i;
        }
        if (!vk) return {t.resource, t.state, 0, bpp(fout)};
        auto* v = static_cast<const OfgVkImage*>(t.resource);
        return {v ? reinterpret_cast<void*>(uintptr_t(v->image)) : nullptr, t.state, v ? v->format : 0, bpp(fout)};
    }

    Fmt fmt_raw(uint32_t f) const {   // DXGI_FORMAT, or VkFormat on the Vulkan host
#ifdef _WIN32
        if (!vk) return fmt_of(DXGI_FORMAT(f));
#endif
        return fmt_of_vk(f);
    }
    bool is8(Fmt f) const { return f == F_RGBA8 || f == F_BGRA8; }   // read as copied

    void create(const OfgCreateInfo& ci, const OfgVkDevice* vd);
    void describe(Slot& s, const TexD& dt, const TexD& mt, const TexD& h, const TexD& u, uint32_t rw, uint32_t rh) const;
    void slot_bufs(Slot& s, const Slot& d, uint32_t skip = 0);
    std::vector<TexCopy> slot_copies(const Slot& s, uint32_t skip = 0) const;
    bool on(int v) const { return direct >> v & 1; }
    uint32_t view_fmt(const TexD& t, int v) const;
    uint32_t slot_view(const Slot& s, int v) const;
    bool low8(const Slot& s, bool rc, bool hl_view) const;
    void in_bufs(const Slot& s, uint32_t skip);
    uint32_t late_views(const Slot& s, uint32_t late) const;
    void frame_inputs(void* cl, uint32_t slot, const OfgFrameInputs& in);
    bool generate(void* cl, uint32_t slot, const OfgGenerateDesc& d, OfgAfterFrameFn after = nullptr, void* user = nullptr);
    bool generate_indexed(void* cl, uint32_t slot, const OfgTexture& bb, const OfgTexture& out, uint32_t k, uint32_t n);
    bool begin_pair(void* cl, uint32_t slot, const OfgTexture& bb, uint32_t n);
    void close_pair();
    void hold(const OfgTexture& bb, const OfgTexture& out);
    bool pair_open = false, pair_hist = false;   // a real frame made, its generated frames still coming
    uint32_t pair_n = 0, pair_si = 0, cur_ring = 0;
    // UI recomposition of this pair (blend_lite uirc; 0 off): as the DLL with recomposition, the DL1Net then works on the
    // HUD-less without the UI force, and the state's full-size colour (0x1 / 0xe) is the HUD-less, its copy (0x2 / 0xf)
    // the backbuffer (+ UI alpha)
    int pair_rc = 0, last_rc = -1;
    void ingest(const Buffer& raw, Fmt f, uint32_t pitch, uint32_t sw, uint32_t sh, const Buffer& dst, uint32_t dw, uint32_t dh, int ch, int xfer = 0) {
        run("ingest", g16(dw, dh), PC().a(raw).a(dst).u(pitch).i(int(sw)).i(int(sh)).i(int(dw)).i(int(dh)).i(int(f)).i(ch).i(xfer).f(pw));
    }
    void fill(const Buffer& x, uint64_t n32, uint32_t v0, uint32_t v1, uint32_t v2, uint32_t v3) {
        for (uint64_t i = 0, n; i < n32; i += n) {   // D3D12 takes 65535 groups a dispatch
            n = std::min<uint64_t>(n32 - i, 65535 * 256);
            run("fill4", gdiv(uint32_t(n), 256), 1, 1, PC().a(x.addr + i * 4).u(uint32_t(n)).u(v0).u(v1).u(v2).u(v3));
        }
    }
    void real_frame(const Slot& s);
    void gen_frame(int k, int N, const OfgTexture& out);
    void gen_a(float t, const Buffer& o8, uint32_t pitch, bool bgr);
};

void OfgContext::create(const OfgCreateInfo& ci, const OfgVkDevice* vd) {
#ifdef _WIN32
    auto* dev = static_cast<ID3D12Device*>(ci.device);
#else
    if (!vd) throw std::invalid_argument("D3D12 hosts need the Windows build");
#endif
    vk = vd != nullptr;
    W = ci.width, H = ci.height;
    hw = W / 2, hh = H / 2;
    d2 = H > 1440 ? 4 : 2;
    lw = W / d2, lh = H / d2;
    const uint32_t side = std::max(hw, hh);
    n = 9;
    while ((1u << n) < side) ++n;
    ps = n - 9;
    // the Push block pyramid needs level s + 4 within 32x32: half resolution up to 2048 (W 4096); H <= 2880 (d1 = 2)
    if (H > 2880 || ps < 1 || ps > 2 || lw < 64 || lh < 64)
        throw std::invalid_argument("size " + std::to_string(W) + "x" + std::to_string(H) +
                                    " not supported (1026 to 4096 wide, up to 2880 lines)");
    A = ci.preset == OFG_PRESET_A;
    nl = 1;
    while ((1u << nl) < std::max(W, H)) ++nl;
    // the output chain runs for n = 10..12; H > 1440 also needs the fused blend on 0x14 at quarter size (Dims d2 = 4)
    if (A && (nl < 10 || nl > 12 || H > 1440))
        throw std::invalid_argument("preset A: " + std::to_string(W) + "x" + std::to_string(H) + " not supported yet (up to 1440 lines)");
    ka = 1;
    while (H > 480 * ka) ka *= 2;
    W2 = gdiv(W, 16 * ka) * 16 * ka, H2 = gdiv(H, 16 * ka) * 16 * ka;
    wl = W2 / ka, hl = H2 / ka;
    raw_bb = ci.format;
    fout = fmt_raw(ci.format);
    if (fout != F_RGBA8 && fout != F_BGRA8 && !rgb10(fout) && fout != F_RGBA16F && fout != F_RGB9E5)
        throw std::invalid_argument("backbuffer format " + std::to_string(ci.format) + " not supported (RGBA8, BGRA8, RGB10A2, RGBA16F, R9G9B9E5)");
    wide = rgb10(fout) || fout == F_RGBA16F || fout == F_RGB9E5;
    c_st = -int(W * 8 + 3), c_lo = -int(lw * 8 + 3);
    if (ci.preset == OFG_PRESET_A) {   // its output chain writes RGBA8
        if (fout == F_RGBA16F || fout == F_RGB9E5) throw std::invalid_argument("preset A: HDR (RGBA16F / R9G9B9E5) not supported yet");
        wide = false;
    }
    hdr = fout == F_RGBA16F || fout == F_RGB9E5;
    if (hdr10 && (!rgb10(fout) || A)) hdr10 = false;   // HDR10 working space: preset C on an RGB10A2 swapchain
    auto c32 = [](uint32_t x) { return (x + 31) / 32 * 32; };
    Wt = c32(lw / 2), Ht = c32(lh / 2);
    uint32_t w2 = lw / 2, h2 = lh / 2, pw_ = Wt - w2, ph_ = Ht - h2;
    pl = pw_ / 2, pr = pw_ - pw_ / 2, pt = ph_ / 2, pb = ph_ - ph_ / 2;

    // shader folder
    if (ci.shader_dir && *ci.shader_dir) spv = ci.shader_dir;
    else {
#ifdef _WIN32
        HMODULE self = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&OfgGetAbiVersion), &self);
        wchar_t p[MAX_PATH] = {};
        GetModuleFileNameW(self, p, MAX_PATH);
        const fs::path dir = fs::path(p).parent_path();
        spv = dir / L"openfg";
        // openfg-amd.asi (OptiScaler\plugins): openfg-amd\shaders beside the plugin or up to two folders above, as its
        // menu texts (openfg-amd\lang)
        std::error_code ec;
        if (!fs::is_directory(spv, ec))
            for (fs::path d = dir; ; d = d.parent_path()) {
                if (fs::exists(d / L"openfg-amd" / L"shaders" / L"fill32.spv", ec)) { spv = d / L"openfg-amd" / L"shaders"; break; }
                if (d == dir.parent_path().parent_path() || !d.has_parent_path() || d == d.parent_path()) break;
            }
#else
        Dl_info self{};
        dladdr(reinterpret_cast<void*>(&OfgGetAbiVersion), &self);
        spv = fs::path(self.dli_fname ? self.dli_fname : "").parent_path() / "openfg";
#endif
    }
    for (const auto& x : kKernelIds) {
        std::ifstream f(spv / (std::string(x.name) + ".spv"), std::ios::binary);
        const std::vector<char> d((std::istreambuf_iterator<char>(f)), {});
        if (fnv(d.data(), d.size()) != x.id)
            throw std::invalid_argument("the kernels in " + text(spv) + " are not this build's (" + x.name + ".spv " + (d.empty() ? "missing" : "differs") +
                                        "): the runtime and its kernel folder must come from the same package");
    }
    std::wstring cache;
#ifdef _WIN32
    if (ci.cache_dir && *ci.cache_dir) cache = ci.cache_dir;
    else {
        PWSTR la = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &la))) cache = std::wstring(la) + L"\\OpenFG";
        CoTaskMemFree(la);
    }
#endif

    auto t0 = std::chrono::steady_clock::now();
    std::string e;
    if (vk) {   // the game's device; one of our own only where the host lets it through its Vulkan hooks (own_instance)
        // a layer host's own instance functions (the trailing fields), else the loader's
        const bool chain = vd->size >= offsetof(OfgVkDevice, instance) + sizeof(vd->instance) && vd->get_instance_proc_addr;
        const VkInst vi = vk_inst(chain ? vd->get_instance_proc_addr : nullptr, chain ? vd->instance : nullptr);
        if (!vi.ok()) throw std::invalid_argument("Vulkan host: no instance functions (OfgVkDevice.get_instance_proc_addr)");
        VkPhysicalDeviceIDProperties id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceProperties2 pp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &id};
        vi.GetPhysicalDeviceProperties2(static_cast<VkPhysicalDevice>(vd->physical_device), &pp);
        // the vendor and name the game sees can be spoofed (OptiScaler [Spoofing]); the kernel driver's are not
        const RealAdapterInfo real = id.deviceLUIDValid ? query_real_adapter_info(id.deviceLUID) : RealAdapterInfo{};
        if ((real.ok ? real.vendor_id : pp.properties.vendorID) != 0x1002)
            throw std::invalid_argument("GPU " + (real.name.empty() ? std::string(pp.properties.deviceName) : real.name) + " is not an AMD Radeon");
        snprintf(info.gpu_name, sizeof info.gpu_name, "%s", real.name.empty() ? pp.properties.deviceName : real.name.c_str());
        vk_device = vd->device;
        vk_usage = vd->size >= offsetof(OfgVkDevice, image_usage) + sizeof vd->image_usage && vd->image_usage == 1;
        auto g = std::make_unique<VkHostGpu>();
        if (!g->init(vi, vd->physical_device, vd->device, vd->get_device_proc_addr, e)) throw std::invalid_argument("Vulkan host: " + e);
        if (vd->size >= offsetof(OfgVkDevice, own_instance) + sizeof(vd->own_instance) && vd->own_instance && id.deviceLUIDValid) {
            const bool apart = g->compile_apart(id.deviceLUID, cache, e);
            log(apart ? 0 : 1, "OpenFG: Vulkan host, kernels compiled %s%s", apart ? "apart from the game's driver profile" : "under the game's driver profile: ",
                apart ? "" : e.c_str());
        }
        gpu = std::move(g);
#ifdef _WIN32
    } else if (VkHostGpu::is_vkd3d(dev)) {
        // Proton: vkd3d-proton's own VkDevice through its interop, the lists recorded into as Vulkan command buffers
        // (no AMD D3D12 driver there, and D3DKMT does not name the GPU); the vendor and generation from that device
        auto g = std::make_unique<VkHostGpu>();
        std::string note;
        if (!g->init_vkd3d(dev, e, note)) throw std::invalid_argument("vkd3d-proton: " + e);
        log(1, "OpenFG: vkd3d-proton interop, the chain on its own Vulkan device%s%s%s", note.empty() ? "" : " (not enabled there: ", note.c_str(),
            note.empty() ? "" : ")");
        snprintf(info.gpu_name, sizeof info.gpu_name, "%s", g->name.c_str());
        vkd3d = g.get();
        gpu = std::move(g);
    } else {
        LUID luid = dev->GetAdapterLuid();
        // the kernel driver's vendor (OptiScaler's [Spoofing] changes what DXGI and Vulkan report); without it, the
        // AMD D3D12 driver loaded in the process
        const RealAdapterInfo real = query_real_adapter_info(reinterpret_cast<const uint8_t*>(&luid));
        if (real.ok ? real.vendor_id != 0x1002 : !GetModuleHandleW(L"amdxc64.dll")) {
            char m[96];
            snprintf(m, sizeof m, "GPU %s (PCI vendor 0x%04x) is not an AMD Radeon", real.name.c_str(), real.vendor_id);
            throw std::invalid_argument(m);
        }
        auto g = std::make_unique<D3dGpu>();
        if (!g->init(dev, real, cache, e)) throw std::invalid_argument("D3D12 path: " + e);
        snprintf(info.gpu_name, sizeof info.gpu_name, "%s", !real.name.empty() ? real.name.c_str() : g->compiler_made() ? g->compiler_made()->name.c_str() : "AMD Radeon");
        gpu = std::move(g);
#endif
    }

    // The GPU generation from the driver's own ELF of a small kernel: the DL1Net kernels place matrix elements in
    // RDNA4's register layout, so anything else would run and give wrong frames. RX 7000 / RDNA 3.5 take the
    // net-gfx11 set when it is installed (OFG_GFX11 build of convf); unknown never counts as RDNA4.
    K("fill4");
    const uint32_t mach = gpu->mach();
    const bool gfx12 = mach == 0x48 || mach == 0x4e;
    const bool gfx11 = mach == 0x41 || mach == 0x43 || mach == 0x44 || mach == 0x46 || mach == 0x47 || mach == 0x4a || mach == 0x55 || mach == 0x58;
    if (gpu->mach_named()) log(1, "OpenFG: GPU generation from the Vulkan device's name / PCI id (gfx MACH 0x%02x): no driver ELF on this device", mach);
    fs::path netdir = spv / L"net";
    if (const char* ns = getenv("OFG_NET_SET"); ns && *ns) {   // a named set on any GPU (checks and test kits)
        netdir = spv / ns;
        if (!fs::is_directory(netdir)) throw std::invalid_argument(std::string("OFG_NET_SET: no openfg\\") + ns);
        log(1, "OpenFG: DL1Net kernels from %s (OFG_NET_SET, gfx MACH 0x%02x)", ns, mach);
    } else if (gfx11 && fs::is_directory(spv / L"net-gfx11")) {
        netdir = spv / L"net-gfx11";
        log(1, "OpenFG: RX 7000 / RDNA3 GPU (gfx MACH 0x%02x), experimental: DL1Net kernels from net-gfx11", mach);
    } else if (!gfx12 && !getenv("OFG_ANY_GPU")) {
        char m[64];
        snprintf(m, sizeof m, " (gfx MACH 0x%02x)", mach);
        throw std::invalid_argument(std::string(info.gpu_name) + m + (gfx11 ? ": RX 7000 needs the openfg\\net-gfx11 kernels, not installed" :": OpenFG runs on RX 9000 (RDNA4) and RX 7000 / RDNA 3.5 only"));
    }

    // weights + DL1Net (+ DL2Net)
    if (!ci.dlssg_dll || !*ci.dlssg_dll) throw std::invalid_argument("no nvngx_dlssg.dll given (the DL1Net weights come from it)");
    Weights wts, wts2;
    std::string wlog;
    load_weights(ci.dlssg_dll, wts, A ? &wts2 : nullptr, wlog);
    log(0, "%s", wlog.c_str());

    // buffers (fg_gpu.py build(), preset C)
    const uint64_t F = uint64_t(W) * H, Hf = uint64_t(hw) * hh, Lf = uint64_t(lw) * lh;
    // in_* (f32 copies), bb_raw, out_raw: made at their first use, most frames read and write the textures in place (in_bufs and
    // below make the ones this host will use); s0e takes 4 bytes a pixel while the state is 8-bit (begin_pair)
    mk("M", 256), mk("mfit_part", kMfitGroups * 77 * 4);
    for (auto& x : st) {
        x.s0e = gpu->create(F * (!A && is8(fout) ? 4 : 8)), x.s11 = gpu->create(Lf * 8), x.s13 = gpu->create((Lf + 1) / 2 * 4);
        x.s14 = gpu->create(Lf * 4), x.s07 = gpu->create((Lf + 1) / 2 * 4), x.s15 = gpu->create((Lf + 1) / 2 * 4), x.s21 = gpu->create(Hf * 4);
        x.s23 = gpu->create((Hf + 1) / 2 * 4), x.lz = gpu->create(Hf * 4);
    }
    const uint64_t raw = uint64_t(pitch_of(W, fout)) * H;
    for (auto [nm, sz] : std::initializer_list<std::pair<const char*, uint64_t>>{
             {"r_12", (Lf + 1) / 2 * 4}, {"taps", (hw + hh) * 12ull}, {"r_20", Hf * 8}, {"p2c", Hf * 4}, {"bits", (Hf + 1) / 2 * 4}, {"flags", (Hf + 1) / 2 * 4},
             {"T", std::max(uint64_t(Wt) * Ht * 48 * 2, Hf * 8)},   // also p2c_scatter's keys, read by unpack before dl1_input writes T
             {"r_18", (Lf + 1) / 2 * 4}, {"r_16", Lf * 4}, {"r_17", Lf * 4}, {"k25", Hf * 8},
             {"k26", Hf * 8}, {"r_1f", Hf * 4}})
        mk(nm, sz);
    // pyramid buffers of the Prev2Curr pull / push (fg_gpu.py: L1..L(ps+3), PG*, Lsp, PF1..PF(ps-1)); the rest of it stays in
    // the shared memory of close and block
    {
        for (uint32_t kk = 1; kk <= ps + 3; ++kk) {
            auto [w, h] = lv(kk);
            mk("L" + std::to_string(kk), uint64_t(w) * h * 6);
        }
        auto [Ws, Hs] = lv(ps);
        const uint32_t T[4] = {0, 256, 128, 64};
        for (int kk = 3; kk >= 1; --kk) {
            uint32_t aw = (Ws + (1u << kk) - 1) >> kk, ah = (Hs + (1u << kk) - 1) >> kk;
            mk("PG" + std::to_string(kk), uint64_t(std::min(T[kk], aw + 2)) * std::min(T[kk], ah + 2) * 12);
        }
        mk("Lsp", uint64_t(Ws) * Hs * 6);
        for (uint32_t kk = 1; kk < ps; ++kk) {
            auto [w, h] = fine(kk);
            mk("PF" + std::to_string(kk), uint64_t(w) * h * 12);
        }
    }

    if (A) {   // fg_gpu.py build_a
        const uint64_t Fl = uint64_t(wl) * hl;
        for (auto [nm, sz] : std::initializer_list<std::pair<const char*, uint64_t>>{
                 {"oa", F * 8}, {"ob", F * 8}, {"om", uint64_t(W2 / 16) * H2 * 2}, {"hf", uint64_t(cdiv(W, 4)) * cdiv(H, 4) * 4}, {"ptop", 1364 * 16}, {"sigt", 65536 * 4}, {"pa", Fl * 8}, {"pb", Fl * 8}, {"pm", Fl * 2}, {"osig", Fl * 4}, {"mask", F * 4}, {"gout8", F * 4}})
            mk(nm, sz);
        uint32_t w = W, h = H;
        for (int lv = 1; lv <= 4; ++lv) {   // OutputPull levels
            w = (w + 1) / 2, h = (h + 1) / 2;
            mk("OL" + std::to_string(lv), uint64_t(w) * h * 8);
        }
        for (uint32_t lv = 5; lv <= nl - 5; ++lv) {   // OutputPullMiddle: L5 .. L(n - 5)
            w = (w + 1) / 2, h = (h + 1) / 2;
            mk("MS" + std::to_string(lv), uint64_t(w) * h * 16), mk("ML" + std::to_string(lv), uint64_t(w) * h * 8);
        }
        mk("PQ", uint64_t(cdiv(W, nl - 9)) * cdiv(H, nl - 9) * 8);
    }

    std::vector<std::string> names{"ingest", "fill4", "pack_a", "setm", "mfit", "msolve", "taps", "imp_lz", "clear64", "p2c_scatter", "unpack", "close_pull", "block", "push",
                                   "fill32", "scatter3d", "initmask", "dl1_input", "h2f", "dl1_output", "interm_splat", "wbw", "linz"};
    if (A) names.insert(names.end(), {"downsample_a_tex", "fused_bits", "osig_tab", "pull_out", "opl", "push_top", "push_mid", "push_fine"});
    else names.insert(names.end(), {d2 == 4 ? "downsample4_tex" : "downsample_tex", "blend_lite", "blend_lite_raw", "blend_lite_8", "blend_lite_mix"});
#ifdef _WIN32
    auto* const d3 = dynamic_cast<D3dGpu*>(gpu.get());
#endif
    auto* const vh = dynamic_cast<VkHostGpu*>(gpu.get());
    // a first start (no cache) builds these beside the network, but the first load's (fill32, or fill4 on Vulkan)
    std::vector<std::filesystem::path> spvs;
    for (auto& n : names) {
        if (n != (vh ? "fill4" : "fill32")) spvs.push_back(spv / (n + ".spv"));
        if (!vh && (A || n != "pack_a")) spvs.push_back(spv / (n + "_v.spv"));
    }
    if (vh) vh->precompile(std::move(spvs));
#ifdef _WIN32
    if (d3) d3->precompile(std::move(spvs));
#endif
    net = std::make_unique<Net>(*gpu, netdir);
    net->wh = std::move(wts.wh);
    net->layers = std::move(wts.layers);
    net->bind("x", B("T"), int(Ht), int(Wt), 48);
    net->prepare();
    if (A) {
        net2 = std::make_unique<Net>(*gpu, netdir);
        net2->wh = std::move(wts2.wh);
        net2->layers = std::move(wts2.layers);
        net2->bind("e0", B("pm"), int(hl), int(wl), 1), net2->bind("e1", B("pa"), int(hl), int(wl), 4), net2->bind("e2", B("pb"), int(hl), int(wl), 4);
        net2->prepare(true);
    }
    if (vh) vh->precompiled();
#ifdef _WIN32
    if (d3) d3->precompiled();
#endif
    for (auto& n : names) K(n.c_str());
    {
        const char* ev = getenv("OFG_DIRECT");
        direct = ev ? atoi(ev) & 63 : 63;
        std::string why = !direct ? "turned off (OFG_DIRECT=0)" : vk && !vk_usage ? "the host does not give their usage" : "";
#ifdef _WIN32
        if (why.empty() && d3) why = d3->init_views(spv / "views_check_v.spv");
        else
#endif
        if (why.empty()) why = static_cast<VkHostGpu&>(*gpu).init_views();
        if (!why.empty()) direct = 0;
        const uint32_t of = view_fmt({{}, W, H, raw_bb, VK_IMAGE_USAGE_STORAGE_BIT, fout}, V_OUT);
#ifdef _WIN32
        D3D12_FEATURE_DATA_FORMAT_SUPPORT fs{DXGI_FORMAT(of)};
        if (of && !vk && (FAILED(dev->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof fs)) || !(fs.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE)))
            direct &= ~(1 << V_OUT);
#endif
        if (!of) direct &= ~(1 << V_OUT);
        log(0, "OpenFG: %s%s%s", direct ? "the game's textures through views" : "the game's textures copied: ", why.c_str(), direct && !on(V_OUT) ? ", the generated frame copied" : "");
        names.clear();
        if (direct) names = {A ? "downsample_a_tex_v" : d2 == 4 ? "downsample4_tex_v" : "downsample_tex_v", "imp_lz_v"};
        if (on(V_OUT) && A) names.push_back("pack_a_v");
        else if (on(V_OUT)) names.insert(names.end(), {"blend_lite_v", "blend_lite_raw_v", "blend_lite_8_v", "blend_lite_mix_v"});
        if (vh) {
            spvs.clear();
            for (auto& n : names) spvs.push_back(spv / (n + ".spv"));
            vh->precompile(std::move(spvs)), vh->precompiled();
        }
        for (auto& n : names) K(n.c_str());
    }
    if (!view_fmt({{}, W, H, raw_bb, VK_IMAGE_USAGE_SAMPLED_BIT, fout}, V_BB)) mk("bb_raw", raw);
    if (!on(V_OUT)) mk("out_raw", raw);
    // the inputs the host expects: their slot copies and the first real frame's input buffers made now, not while the
    // host's list records the first frames (59 MB each at 1440p, tens of ms on a full VRAM)
    if (ci.size >= offsetof(OfgCreateInfo, render_height) + sizeof ci.render_height) {
        TexD t[4];
        for (int i = 0; i < 4; ++i) t[i].f = fmt_raw(ci.inputs[i].format), t[i].w = ci.inputs[i].width, t[i].h = ci.inputs[i].height, t[i].usage = VK_IMAGE_USAGE_SAMPLED_BIT;
        Slot d;
        for (int i = 0; i < 4; ++i) t[i].raw = ci.inputs[i].format;
        d.tex[V_DEP] = t[0], d.tex[V_MV] = t[1], d.tex[V_HL] = t[2], d.tex[V_UI] = t[3];
        describe(d, t[0], t[1], t[2], t[3], ci.render_width, ci.render_height);
        if (d.fd != F_NONE && d.fm != F_NONE && d.dw && d.dh && d.mw && d.mh) {
            uint32_t skip = 0;
            const bool keep = ci.size >= offsetof(OfgCreateInfo, inputs_keep) + sizeof ci.inputs_keep && ci.inputs_keep;
            skip = keep ? late_views(d, ~0u) : ci.size >= offsetof(OfgCreateInfo, inputs_late) + sizeof ci.inputs_late ? late_views(d, ci.inputs_late) : 0;
            for (auto& s : slots) slot_bufs(s, d, skip);
            for (auto& x : st) {
                if (A || d.fh == F_NONE) continue;
                const bool rcm = uirc == 3 ? d.fu != F_NONE : uirc != 0;
                if (!is8(rcm ? fout : d.fh)) ensure(x.s0f, F * 8);
                else if (!rcm || low8(d, rcm, false)) ensure(x.hlr, uint64_t(pitch_of(W, F_RGBA8)) * H);
                else if (mk("bb_alt", raw); is8(d.fu)) ensure(x.uir, uint64_t(pitch_of(d.uw, d.fu)) * d.uh);
            }
            in_bufs(d, skip);
        }
    }
    auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
#ifdef _WIN32
    const auto* d3d = dynamic_cast<const D3dGpu*>(gpu.get());
#else
    const struct { bool rs_on_pso() const { return true; } const void* compiler_made() const { return this; } }* d3d = nullptr;
#endif
    log(0, "OpenFG ready (%s): %ux%u, preset %c, %s, pipelines %u cached / %u built, %.0f ms%s%s", OFG_RUNTIME_VERSION, W, H, A ? 'A' : 'C', info.gpu_name, gpu->cache_hits(),
        gpu->cache_misses(), ms, vk ? ", Vulkan host" : vkd3d ? ", vkd3d-proton interop" : d3d && !d3d->rs_on_pso() ? ", PSOs without root signature" : "",
        d3d && !d3d->compiler_made() ? ", no Vulkan compiler device" : "");
    if (vk) {
        auto* g = static_cast<VkHostGpu*>(gpu.get());
        g->compile_done();
        if (const std::string& w = g->apart_error(); !w.empty())
            log(1, "OpenFG: Vulkan host, kernels compiled under the game's driver profile from some point on: %s", w.c_str());
    }
}

static bool invert4(const float m[16], float out[16]) {
    double a[4][8];
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 8; ++c) a[r][c] = c < 4 ? m[r * 4 + c] : (c - 4 == r ? 1.0 : 0.0);
    for (int c = 0; c < 4; ++c) {
        int piv = c;
        for (int r = c + 1; r < 4; ++r)
            if (std::fabs(a[r][c]) > std::fabs(a[piv][c])) piv = r;
        if (std::fabs(a[piv][c]) < 1e-30) return false;
        if (piv != c)
            for (int x = 0; x < 8; ++x) std::swap(a[c][x], a[piv][x]);
        double d = a[c][c];
        for (int x = 0; x < 8; ++x) a[c][x] /= d;
        for (int r = 0; r < 4; ++r)
            if (r != c) {
                double f = a[r][c];
                for (int x = 0; x < 8; ++x) a[r][x] -= f * a[c][x];
            }
    }
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) out[r * 4 + c] = float(a[r][c + 4]);
    return true;
}

// the slot's sizes and formats for these inputs (the host's textures, or OfgCreateInfo.inputs)
void OfgContext::describe(Slot& s, const TexD& dt, const TexD& mt, const TexD& h, const TexD& u, uint32_t rw, uint32_t rh) const {
    s.fd = dt.f, s.fm = mt.f;
    s.dw = rw ? std::min<uint32_t>(rw, dt.w) : dt.w;
    s.dh = rh ? std::min<uint32_t>(rh, dt.h) : dt.h;
    // MVs: the same render area when they are at depth size, else the whole texture
    s.mw = mt.w == dt.w && mt.h == dt.h ? s.dw : mt.w;
    s.mh = mt.w == dt.w && mt.h == dt.h ? s.dh : mt.h;
    s.fh = s.fu = F_NONE;
    if (const Fmt f = h.f; f != F_NONE && f != F_RG16F && f != F_RG32F && f != F_R32F && f != F_R16F && f != F_R16 && f != F_D24)
        s.fh = f, s.hw = std::min<uint32_t>(h.w, W), s.hh = std::min<uint32_t>(h.h, H);
    if (const Fmt f = u.f; f == F_RGBA8 || f == F_BGRA8 || rgb10(f) || f == F_RGBA16F || f == F_RGBA32F)
        s.fu = f, s.uw = std::min<uint32_t>(u.w, W), s.uh = std::min<uint32_t>(u.h, H);
}

// the copies of slot s for inputs as d describes (skip: bits V_* that need none)
void OfgContext::slot_bufs(Slot& s, const Slot& d, uint32_t skip) {
    if (!(skip >> V_DEP & 1)) ensure(s.depth, uint64_t(pitch_of(d.dw, d.fd)) * d.dh);
    if (!(skip >> V_MV & 1)) ensure(s.mv, uint64_t(pitch_of(d.mw, d.fm)) * d.mh);
    if (d.fh != F_NONE && !(skip >> V_HL & 1)) ensure(s.hl, uint64_t(pitch_of(d.hw, d.fh)) * d.hh);
    if (d.fu != F_NONE && !(skip >> V_UI & 1)) ensure(s.ui, uint64_t(pitch_of(d.uw, d.fu)) * d.uh);
}
std::vector<TexCopy> OfgContext::slot_copies(const Slot& s, uint32_t skip) const {
    std::vector<TexCopy> c;
    if (!(skip >> V_DEP & 1)) c.push_back({s.tex[V_DEP].img, &s.depth, pitch_of(s.dw, s.fd), s.dw, s.dh});
    if (!(skip >> V_MV & 1)) c.push_back({s.tex[V_MV].img, &s.mv, pitch_of(s.mw, s.fm), s.mw, s.mh});
    if (s.fh != F_NONE && !(skip >> V_HL & 1)) c.push_back({s.tex[V_HL].img, &s.hl, pitch_of(s.hw, s.fh), s.hw, s.hh});
    if (s.fu != F_NONE && !(skip >> V_UI & 1)) c.push_back({s.tex[V_UI].img, &s.ui, pitch_of(s.uw, s.fu), s.uw, s.uh});
    return c;
}

// the DXGI format of a view of a texture of format f whose texels are what the kernels decode from a copy of it, as V_*; 0: none
// (sRGB, unorm depth: those are copied)
#ifdef _WIN32
static uint32_t dxgi_view(DXGI_FORMAT f, int v) {
    if (v == V_DEP) {
        if (f == DXGI_FORMAT_R32_FLOAT || f == DXGI_FORMAT_R32_TYPELESS || f == DXGI_FORMAT_D32_FLOAT) return DXGI_FORMAT_R32_FLOAT;
        if (f == DXGI_FORMAT_R32G8X24_TYPELESS || f == DXGI_FORMAT_D32_FLOAT_S8X24_UINT || f == DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS)
            return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        return f == DXGI_FORMAT_R16_FLOAT ? f : 0;
    }
    if (f == DXGI_FORMAT_R16G16B16A16_FLOAT || f == DXGI_FORMAT_R16G16B16A16_TYPELESS) return DXGI_FORMAT_R16G16B16A16_FLOAT;
    if (v == V_MV) return f == DXGI_FORMAT_R16G16_FLOAT || f == DXGI_FORMAT_R16G16_TYPELESS ? DXGI_FORMAT_R16G16_FLOAT : 0;   // RG32F: copied
    if (f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_R8G8B8A8_TYPELESS) return DXGI_FORMAT_R8G8B8A8_UNORM;
    if (f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_B8G8R8A8_TYPELESS) return DXGI_FORMAT_B8G8R8A8_UNORM;
    if (f == DXGI_FORMAT_R10G10B10A2_UNORM || f == DXGI_FORMAT_R10G10B10A2_TYPELESS) return DXGI_FORMAT_R10G10B10A2_UNORM;
    return f == DXGI_FORMAT_R9G9B9E5_SHAREDEXP && v != V_OUT && v != V_UI ? f : 0;
}
#endif

// that of t, 0 also when turned off; the Vulkan host's: the image's own VkFormat
uint32_t OfgContext::view_fmt(const TexD& t, int v) const {
    if (!on(v)) return 0;
    if (vk) {
        if (!(t.usage & (v == V_OUT ? VK_IMAGE_USAGE_STORAGE_BIT : VK_IMAGE_USAGE_SAMPLED_BIT))) return 0;
        const bool rgba16 = t.raw == VK_FORMAT_R16G16B16A16_SFLOAT, u8 = t.raw == VK_FORMAT_R8G8B8A8_UNORM || t.raw == VK_FORMAT_B8G8R8A8_UNORM;
        const bool ok = v == V_DEP  ? t.raw == VK_FORMAT_R32_SFLOAT || t.raw == VK_FORMAT_D32_SFLOAT || t.raw == VK_FORMAT_D32_SFLOAT_S8_UINT || t.raw == VK_FORMAT_R16_SFLOAT
                        : v == V_MV ? t.raw == VK_FORMAT_R16G16_SFLOAT   // RG32F: copied
                        : v == V_UI ? u8 || rgba16 || t.raw == VK_FORMAT_A2B10G10R10_UNORM_PACK32
                                    : u8 || rgba16 || t.raw == VK_FORMAT_A2B10G10R10_UNORM_PACK32 || (v != V_OUT && t.raw == VK_FORMAT_E5B9G9R9_UFLOAT_PACK32);
        return ok ? t.raw : 0;
    }
#ifdef _WIN32
    if (auto* r = static_cast<ID3D12Resource*>(t.d3d)) {
        const D3D12_RESOURCE_DESC d = r->GetDesc();
        if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.SampleDesc.Count != 1 ||
            (v == V_OUT ? !(d.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) : d.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) return 0;
    }
    const uint32_t f = dxgi_view(DXGI_FORMAT(t.raw), v);
    return vkd3d && t.d3d && !vkd3d->viewable(t.img, t.raw, f) ? 0 : f;
#else
    return 0;
#endif
}


// view_fmt of input v of s, 0 also when the chain reads it through the ingest
uint32_t OfgContext::slot_view(const Slot& s, int v) const {
    auto col = [&](Fmt f, uint32_t w, uint32_t h, int x) { return w == W && h == H && (is8(f) || (A ? rgb10(f) : wide_in(f, w, h, x))); };
    const bool f32_in = s.est || hq_thr > 0.f;   // begin_pair
    if (v == V_DEP) return s.dw <= W && s.dh <= H && !f32_in ? view_fmt(s.tex[v], v) : 0;
    if (v == V_MV) return s.mw == std::min(s.dw, W) && s.mh == std::min(s.dh, H) && !f32_in ? view_fmt(s.tex[v], v) : 0;
    if (v == V_HL) return s.fh != F_NONE && col(s.fh, s.hw, s.hh, xf_hl(s.fh)) ? view_fmt(s.tex[v], v) : 0;
    return (is8(s.fu) && s.uw == W && s.uh == H) || wide_ui(s) ? view_fmt(s.tex[v], v) : 0;
}

// the downsample itself writes this frame's 8-bit low (into State::hlr, with the UI's alpha): its texture is not copied, or
// (rc) the UI texture's alpha need not be kept beside it
bool OfgContext::low8(const Slot& s, bool rc, bool hl_view) const {
    if (A || s.fh == F_NONE) return false;
    if (!rc) return hl_view && is8(s.fh);
    return on(V_BB) && is8(fout) && (s.fu == F_NONE || (is8(s.fu) && s.uw == W && s.uh == H));
}

// the frame-size buffers begin_pair takes for a slot like s (made there too when missing)
void OfgContext::in_bufs(const Slot& s, uint32_t skip) {
    const uint64_t F = uint64_t(W) * H;
    const bool wb = wide_in(fout, W, H, xf_bb()), wh = wide_in(s.fh, s.hw, s.hh, xf_hl(s.fh));
    if (!is8(fout) && !wb) mk("in_bb", F * 16);
    if (s.fh != F_NONE && !(is8(s.fh) && s.hw == W && s.hh == H) && !wh) mk("in_hl", F * 16);
    if (s.fu != F_NONE && !(is8(s.fu) && s.uw == W && s.uh == H) && !wide_ui(s)) mk("in_ui", F * 16);
    if (!(skip >> V_DEP & 1) && (hq_thr > 0.f || s.fd != F_R32F || s.dw > W || s.dh > H)) mk("in_depth", F * 4);
    if (!(skip >> V_MV & 1) && (hq_thr > 0.f || s.fm != F_RG16F || s.mw != std::min(s.dw, W) || s.mh != std::min(s.dh, H))) mk("in_mv", F * 8);
}

// OfgFrameInputs.late / OfgCreateInfo.inputs_late: the V_* bits of those a view can take; one texture given twice is copied
uint32_t OfgContext::late_views(const Slot& s, uint32_t late) const {
    const uint32_t want = (late & OFG_LATE_DEPTH ? 1u << V_DEP : 0) | (late & OFG_LATE_MV ? 1u << V_MV : 0) | (late & OFG_LATE_HUDLESS ? 1u << V_HL : 0) |
                          (late & OFG_LATE_UI ? 1u << V_UI : 0);
    uint32_t r = 0;
    for (int v = V_HL; v < V_OUT; ++v) {
        bool twice = false;
        for (int u = V_HL; u < V_OUT; ++u) twice |= u != v && s.tex[v].img.res && s.tex[u].img.res == s.tex[v].img.res;
        if ((want >> v & 1) && !twice && slot_view(s, v)) r |= 1u << v;
    }
    return r;
}

void OfgContext::frame_inputs(void* cl, uint32_t si, const OfgFrameInputs& in) {
    Slot& s = slots[si % OFG_SLOTS];
    s.valid = false;
    const TexD dt = tex(in.depth), mt = tex(in.motion_vectors), h = tex(in.hudless), u = tex(in.ui);
    if (!dt.img.res || !mt.img.res) throw std::invalid_argument("depth and motion vectors are required");
    describe(s, dt, mt, h.img.res ? h : TexD{}, u.img.res ? u : TexD{}, in.render_width, in.render_height);
    if (!s.fd || s.fm == F_NONE) throw std::invalid_argument("depth / MV format not supported: " + std::to_string(dt.raw) + " / " + std::to_string(mt.raw));
    s.tex[V_DEP] = dt, s.tex[V_MV] = mt, s.tex[V_HL] = h, s.tex[V_UI] = u;
    s.list = in.size >= offsetof(OfgFrameInputs, keep) + sizeof in.keep && in.keep ? cl : nullptr;
    bool zero = true;
    for (float v : in.clip_to_prev_clip) zero &= v == 0.f;
    s.est = zero && est_m;
    s.live = s.list ? ~0u : in.size >= offsetof(OfgFrameInputs, late) + sizeof in.late ? late_views(s, in.late) : 0;
    if (const auto c = slot_copies(s, s.live); !s.list && !c.empty()) {
        prof_add(Gpu::kSlots - 1, true);
        gpu->bind(cl, Gpu::kSlots - 1);
        slot_bufs(s, s, s.live);
        gpu->copy_textures_to_buffers(c);
        gpu->unbind();
    }
    s.mvs[0] = in.mv_scale[0], s.mvs[1] = in.mv_scale[1];
    for (int i = 0; i < 16; ++i) s.M[i] = zero ? (i % 5 == 0 ? 1.f : 0.f) : in.clip_to_prev_clip[i];
    bool zi = true;
    for (float v : in.prev_clip_to_clip) zi &= v == 0.f;
    if (zero || zi) {
        if (!invert4(s.M, s.Mi))
            for (int i = 0; i < 16; ++i) s.Mi[i] = i % 5 == 0 ? 1.f : 0.f;
    } else memcpy(s.Mi, in.prev_clip_to_clip, 64);
    s.inverted = in.depth_inverted ? 1 : 0;
    s.reset = in.reset != 0;
    s.valid = true;
}


// pipeline.real (preset C) on the GPU: fg_gpu.py build() up to DL1Net_Output
void OfgContext::real_frame(const Slot& s) {
    State& c = st[cur];
    State& p = st[cur ^ 1];
    const uint32_t rw = s.dw, rh = s.dh;
    const float invW = float(1.0 / W), invH = float(1.0 / H);
    const uint64_t Hf = uint64_t(hw) * hh, Lf = uint64_t(lw) * lh;
    const int inv = s.inverted;

    if (history == 0) {   // 0x3a680: ClearFloat4 of 0x1, 0x7, 0xa, 0x9; the rest of the state zero (fg_gpu.py --from0)
        p.c_col = c_st, sig_ok = false;
        if (A) fill(p.s0e, uint64_t(W) * H * 2, 0x38003800u, 0x3C000000u, 0x38003800u, 0x3C000000u);   // (0.5, 0.5, 0, 1) in f16; the downsample of C has it (prev8 2)
        fill(p.s11, Lf * 2, 0, 0, 0, 0), fill(p.s13, (Lf + 1) / 2, 0, 0, 0, 0), fill(p.s14, Lf, 0, 0, 0, 0);
        const uint32_t h = 0x38003800u;
        fill(p.s07, (Lf + 1) / 2, h, h, h, h), fill(p.s15, (Lf + 1) / 2, 0, 0, 0, 0), fill(p.s21, Hf, 0, 0, 0, 0), fill(p.s23, (Hf + 1) / 2, 0x10001, 0x10001, 0x10001, 0x10001);
        run("linz", gdiv(uint32_t(Hf), 256), 1, 1, PC().a(p.s21).a(p.lz).u(uint32_t(Hf)).f(1.0f).i(1));
        fill(c.s07, (Lf + 1) / 2, h, h, h, h);   // 0x7 stays 0.5 through the first pair
    }
    // M and its inverse
    {
        PC pc;
        pc.u(0).u(0).u(0).u(0).a(B("M"));
        for (int i = 0; i < 16; ++i) pc.f(s.M[i]);
        for (int i = 0; i < 16; ++i) pc.f(s.Mi[i]);
        run("setm", 1, 1, 1, pc);
    }
    if (s.est) {   // no matrices: fit one to depth + MVs (every 8th render pixel), then twice reweighted (moving objects out)
        const float sig = float(2.0 * 2.0 / rw);   // 2 render pixels in NDC
        for (int pass = 0; pass < 3; ++pass) {
            run("mfit", kMfitGroups, 1, 1, PC().a(B("in_depth")).a(B("in_mv")).a(B("mfit_part")).a(B("M")).i(int(rw)).i(int(rh)).i(8)
                                                .i(pass ? 2 : 0).i(int(kMfitGroups)).f(s.mvs[0]).f(s.mvs[1]).f(sig));
            run("msolve", 1, 1, 1, PC().a(B("in_depth")).a(B("in_mv")).a(B("mfit_part")).a(B("M")).i(int(rw)).i(int(rh)).i(8)
                                    .i(1).i(int(kMfitGroups)).f(s.mvs[0]).f(s.mvs[1]).f(sig));
        }
    }
    const uint64_t Ma = B("M").addr, Mia = B("M").addr + 64;
    const int iw = int(hw), ih = int(hh), jw = int(lw), jh = int(lh);

    // 4. DownsampleRGBAndEstimateUIFused (N = d2: low outputs at l; A: alpha_flag 0, no HUD-less copy)
    if (A)
        run(ds_view ? "downsample_a_tex_v" : "downsample_a_tex", gdiv(W, 32), gdiv(H, 32), 1, PC().a(a_bb).a(a_hl).a(a_ui).a(p.s0e).a(c.s0e).a(uint64_t(0)).a(c.s11).a(B("r_12")).a(c.s13)
                                            .i(int(W)).i(int(H)).i(int(hw)).i(int(hh)).f(invW).f(invH).i(c_bb).i(c_ui).i(c_st).i(c_lo)
                                            .i(c_hl).i(ds_flags >> 1).f(ui_thr));
    else
        run(d2 == 4 ? ds_view ? "downsample4_tex_v" : "downsample4_tex" : ds_view ? "downsample_tex_v" : "downsample_tex", gdiv(W, 32), gdiv(H, 32), 1,
            PC().a(pair_rc ? a_hl : a_bb).a(pair_rc ? a_bb : a_hl).a(a_ui).a(p.s0e).a(c.s0e).a(ds_flags & 8 ? c.hlr : c.s0f).a(c.s11).a(B("r_12")).a(c.s13).i(int(W)).i(int(H)).i(jw).i(jh)
                .f(invW).f(invH).i(pair_rc ? c_hl : c_bb).i(pair_rc ? c_bb : c_hl).i(c_ui).i(c_st).i(s.fu != F_NONE ? 1 : 0).i(c_lo).i(ds_flags).f(ui_thr).f(pw)
                .i(history == 0 ? 2 : p.c_col != c_st).i(c.c_col != c_st));
    k20[0] = s.mvs[0], k20[1] = s.mvs[1], k20[2] = c_mv < 0 || (c_mv >= kView && s.fm != F_RG32F) ? 1.f : 0.f;
    // 5. InputMvecProcessing, and the linear depth the generated frames' interm_splat reads (near 1, depth_flag 1)
    if (history == 0 || tap_rw != rw || tap_rh != rh)
        run("taps", gdiv(hw + hh, 64), 1, 1, PC().a(B("taps")).i(iw).i(ih).i(int(rw)).i(int(rh)).f(1.0 / rw).f(1.0 / rh).f(1.0 / hw).f(1.0 / hh)), tap_rw = rw, tap_rh = rh;
    run(c_dep >= kView || c_mv >= kView ? "imp_lz_v" : "imp_lz", g16(hw, hh), PC().a(a_dep).a(a_mv).a(B("taps")).a(B("r_20")).a(c.s21).a(c.lz).i(iw).i(ih).i(int(rw))
                               .f(s.mvs[0]).f(s.mvs[1]).f(1.0f).i(inv).i(c_dep).i(c_mv).i(k20[2] != 0.f));
    gpu->views_done();
    // 6. ClearUintMax (just before: its keys still in the cache) and EstimatePrev2CurrScatter
    run("clear64", gdiv(uint32_t(Hf), 256), 1, 1, PC().a(B("T")).u(uint32_t(Hf)).u(0x7FFFFFFFu).u(0x7FFFFFFFu));
    const float offx = float(1.0 / rw), offy = float(1.0 / rh);
    run("p2c_scatter", g16(hw, hh), PC().a(B("r_20")).a(c.s21).a(B("T")).a(c.s23).a(Ma).i(iw).i(ih).f(offx).f(offy)
                                       .f(double(H) * H / 900.0).f(double(H) * H / 10000.0).f(1.0f).i(inv).f(1.0 / hw).f(1.0 / hh).f(k20[0]).f(k20[1]).f(k20[2]));
    // Prev2CurrUnpackPull, its closing with the pull levels L1..L4
    run("unpack", g16(hw, hh), PC().a(B("r_20")).a(p.s21).a(p.s23).a(B("T")).a(B("p2c")).a(B("bits")).a(Mia).i(iw).i(ih)
                                  .f(offx).f(offy).f(40.0f).f(1.0f).f(600.0f).i(inv).f(1.0 / hw).f(1.0 / hh).f(k20[0]).f(k20[1]).f(k20[2]));
    auto L = [&](uint32_t kk) -> Buffer& { return b.at("L" + std::to_string(kk)); };
    run("close_pull", g16(hw, hh), PC().a(B("bits")).a(B("p2c")).a(B("flags")).a(L(1)).a(L(2)).a(L(3)).a(L(4)).i(iw).i(ih));
    // Prev2CurrPullMiddle and Prev2CurrPush down to level ps + 3, then on down to L(ps) (f16)
    const auto [Ws, Hs] = lv(ps);
    auto act = [&](int kk) { return std::make_pair(int((Ws + (1u << kk) - 1) >> kk), int((Hs + (1u << kk) - 1) >> kk)); };
    const int cmax[4] = {0, 127, 63, 31}, TT[4] = {0, 256, 128, 64};
    int pw_ = 0, ph_ = 0;
    {
        auto [w4, h4] = lv(4);
        auto [aw, ah] = act(3);
        pw_ = std::min(TT[3], aw + 2), ph_ = std::min(TT[3], ah + 2);
        run("block", 1, 1, 1, PC().a(L(4)).a(ps > 1 ? L(5).addr : uint64_t(0)).a(B("PG3")).i(int(w4)).i(int(h4)).i(int(ps)).i(pw_).i(ph_));
    }
    for (int kk = 2; kk >= 1; --kk) {
        auto [aw, ah] = act(kk);
        int ow = std::min(TT[kk], aw + 2), oh = std::min(TT[kk], ah + 2);
        run("push", g16(ow, oh), PC().a(b.at("PG" + std::to_string(kk + 1))).a(L(ps + kk)).a(b.at("PG" + std::to_string(kk))).a(uint64_t(0)).i(pw_).i(ph_).i(aw).i(ah)
                                         .i(ow).i(oh).i(cmax[kk]).i(2).i(0).i(0).i(0));
        pw_ = ow, ph_ = oh;
    }
    run("push", g16(Ws, Hs), PC().a(B("PG1")).a(L(ps)).a(B("Lsp")).a(uint64_t(0)).i(pw_).i(ph_).i(int(Ws)).i(int(Hs)).i(int(Ws)).i(int(Hs))
                                     .i(511).i(2).i(1).i(0).i(0));
    // Prev2CurrPushFine (n): L(ps) pushed, read raw in its window, pushed up through L(ps - 1) .. L1 windows, then to
    // the full half resolution where flags & 1 (0x28)
    for (uint32_t cc = ps; cc > 1; --cc) {
        auto [cw, ch] = fine(cc);
        auto [fw, fh] = fine(cc - 1);
        auto [aw, ah] = lv(cc - 1);
        const bool raw = cc == ps;
        run("push", g16(fw, fh), PC().a(raw ? B("Lsp") : b.at("PF" + std::to_string(cc))).a(L(cc - 1)).a(b.at("PF" + std::to_string(cc - 1))).a(uint64_t(0))
                                         .i(int(cw)).i(int(ch)).i(int(aw)).i(int(ah)).i(int(fw)).i(int(fh)).i(int((1u << (n - cc)) - 1)).i(2).i(0)
                                         .i(raw ? int(Ws) : 0).i(raw ? int(Hs) : 0));
    }
    {
        auto [cw, ch] = fine(1);
        const bool raw = ps == 1;
        run("push", g16(hw, hh), PC().a(raw ? B("Lsp") : B("PF1")).a(uint64_t(0)).a(B("p2c")).a(B("flags")).i(int(cw)).i(int(ch)).i(0).i(0).i(iw).i(ih)
                                         .i(int((1u << n) - 1)).i(0).i(2).i(raw ? int(Ws) : 0).i(raw ? int(Hs) : 0));
    }
    // Scatter3d (0x28 at h -> 0x15 at l, cleared to 1.0)
    run("fill32", gdiv(uint32_t(Lf), 512), 1, 1, PC().a(c.s15).u(uint32_t((Lf + 1) / 2)).u(0x10001u));
    run("scatter3d", g16(lw, lh), PC().a(B("p2c")).a(c.s15).i(jw).i(jh).i(iw).i(ih).i(0).f(1.0 / lw).f(1.0 / lh));
    if (history == 0) {   // InitMvecQualityMask in place of the DL1Net
        run("initmask", g16(lw, lh), PC().a(c.s11).a(c.s14).i(jw).i(jh).i(c_lo));
        return;
    }
    // DL1Net_Input
    run("dl1_input", g16(2 * Wt, 2 * Ht), PC().a(p.s11).a(c.s11).a(c.s15).a(p.s15).a(p.s14).a(B("r_12")).a(p.s07).a(B("r_20")).a(B("p2c")).a(B("bits"))
                                              .a(B("T")).a(B("r_18")).a(c.s14).i(jw).i(jh).i(iw).i(ih).i(int(Wt)).i(int(Ht)).i(int(pl)).i(int(pt)).f(1.0 / lw).f(1.0 / lh).f(k20[0]).f(k20[1]).f(k20[2]));
    // DL1Net, f16 -> f32
    net->dl1();
    // DL1Net_Output
    // the UI force of DL1Net_Output only with a UI texture (pipeline.py: force = has_ui and not recomp)
    const bool force = s.fu != F_NONE && !pair_rc;
    run("dl1_output", g16(lw, lh), PC().a(net->out().b).a(B("r_18")).a(p.s13).a(c.s13).a(B("r_16")).a(B("r_17")).a(c.s07)
                                      .i(jw).i(jh).i(int(Wt)).i(int(Ht)).i(int(pl)).i(int(pr)).i(int(pt)).i(int(pb)).i(1).i(force));
}
// one generated frame (fg_gpu.py build(), "quadros gerados"): interm scatter, warp weights, FG Lite blend, pack
void OfgContext::gen_frame(int k, int N, const OfgTexture& out) {
    State& c = st[cur];
    State& p = st[cur ^ 1];
    const uint64_t Hf = uint64_t(hw) * hh;
    const float t = float(double(k) / double(N + 1));
    run("clear64", gdiv(uint32_t(Hf), 256), 1, 1, PC().a(B("k25")).u(uint32_t(Hf)).u(0x7FFFFFFFu).u(0x7FFFFFFFu));
    run("clear64", gdiv(uint32_t(Hf), 256), 1, 1, PC().a(B("k26")).u(uint32_t(Hf)).u(0x7FFFFFFFu).u(0x7FFFFFFFu));
    run("interm_splat", gdiv(hw, 16), gdiv(hh, 16), 2,
        PC().a(B("r_20")).a(B("p2c")).a(c.lz).a(p.lz).a(B("k25")).a(B("k26")).i(int(hw)).i(int(hh)).f(t).f(40.0f)
            .f(1.0f / float(hw)).f(1.0f / float(hh)).f(1.0f / float(double(H) * H / 10000.0)).f(k20[0]).f(k20[1]).f(k20[2]));
    run("wbw", g16(hw, hh), PC().a(B("r_16")).a(B("r_17")).a(B("k25")).a(B("k26")).a(B("r_1f")).i(int(hw)).i(int(hh)).i(int(lw)).i(int(lh)).f(1.0 / hw).f(1.0 / hh));
    const int rc = pair_rc;
    info.ui_recompose_active = rc ? 1 : 0;
    const uint32_t pitch = pitch_of(W, fout);
    const uint32_t vf = on(V_OUT) ? view_fmt(tex(out), V_OUT) : 0;
    uint64_t dst = vf ? 0 : mk("out_raw", uint64_t(pitch) * H).addr;
    const bool a8 = A && !vf && is8(fout);   // preset A writes an 8-bit output itself
    if (A) gen_a(t, B(a8 ? "out_raw" : "gout8"), a8 ? pitch : W * 4, a8 && fout == F_BGRA8);
    if (vf) gpu->view_out(img(out), nout, vf), dst = 1 + nout++;
    if (A) {
        if (!a8) run(vf ? "pack_a_v" : "pack_a", g16(W, H), PC().a(B("gout8")).a(dst).u(pitch).i(int(W)).i(int(H)).i(int(fout)));
    } else   // the frame straight into out_raw in the output format
        run((std::string("blend_lite") + (p.c_col != c.c_col ? "_mix" : c.c_col != c_st ? "_8" : p.c_low != c_st || c.c_low != c_st ? "_raw" : "") + (vf ? "_v" : "")).c_str(), g16(W, H),
            PC().a(p.s0e).a(c.s0e).a(B("k25")).a(B("k26")).a(B("r_1f")).a(p.low).a(c.low).a(uint64_t(0)).i(int(W)).i(int(H)).i(int(hw))
                                    .i(int(hh)).f(t).f(float(1.0 / W)).f(float(1.0 / H)).i(wide ? 3 : 1).a(uint64_t(0)).a(dst).i(c_st)
                                    .a(hq_thr > 0.f ? B("in_mv").addr : uint64_t(0)).i(int(mv_rw)).i(int(mv_rh)).f(mv_s[0]).f(mv_s[1]).f(hq_thr).i(rc).f(last_presence & 2 ? cand_thr : 0.f).i(cubic ? 1 : 0).f(cand_gate).f(cand_pick)
                                    .u(pitch).i(int(fout)).i(hdr ? hdr_x : hdr10 ? 5 : 0).f(pw)
                                    .i(p.c_low).i(c.c_low).a(p.ua).a(c.ua).i(p.c_ua).i(c.c_ua).i(p.c_col).i(c.c_col));
    if (vf) gpu->views_done();
    else gpu->copy_buffer_to_texture(B("out_raw"), pitch, img(out), W, H);
}

// preset A after the warp weights (fg_gpu.py build_a, chained): BlendCandidatesFused -> DL2Net -> OutputPull -> levels ->
// OutputPullMiddle -> OutputPush (level n - 9) -> OutputPushFine into o8 (8 bits; the pull already wrote the non-holes)
void OfgContext::gen_a(float t, const Buffer& o8, uint32_t pitch, bool bgr) {
    State& c = st[cur];
    State& p = st[cur ^ 1];
    run("fused_bits", W2 / 16, H2 / 16, 1, PC().a(p.s0e).a(c.s0e).a(c.s14).a(B("k25")).a(B("k26")).a(B("r_1f")).a(B("oa")).a(B("ob")).a(B("om")).a(B("pa"))
                                          .a(B("pb")).a(B("pm")).i(int(W)).i(int(H)).i(int(hw)).i(int(hh)).i(int(W2)).i(int(H2)).i(int(ka)).i(c_st).f(1.0 / W).f(1.0 / H));
    net2->dl2(t);
    const Buffer& lo = net2->out2().b;
    if (!sig_ok) run("osig_tab", 256, 1, 1, PC().a(uint64_t(0)).a(uint64_t(0)).a(B("sigt")).u(0)), sig_ok = true;
    run("osig_tab", gdiv(wl * hl, 256), 1, 1, PC().a(lo).a(B("osig")).a(B("sigt")).u(wl * hl));
    run("pull_out", g16(W, H), PC().a(B("oa")).a(B("ob")).a(B("om")).a(lo).a(B("mask")).a(B("hf")).a(B("osig")).a(B("OL1")).a(B("OL2")).a(B("OL3")).a(B("OL4")).a(o8)
                                   .i(int(W)).i(int(H)).i(int(wl)).i(int(hl)).i(int(ka)).i(int(W2 / 16)).u(pitch).i(bgr));
    uint32_t w = cdiv(W, 4), h = cdiv(H, 4);
    const uint32_t L = nl - 9;
    auto lev = [&](uint32_t k) -> const Buffer& { return b.at((k <= 4 ? "OL" : "ML") + std::to_string(k)); };
    for (uint32_t lv = 5; lv <= L + 4; ++lv) {   // from L4 (f16, kind 1), then from the sums
        uint32_t ow = (w + 1) / 2, oh = (h + 1) / 2;
        const uint64_t src = lv == 5 ? lev(4).addr : b.at("MS" + std::to_string(lv - 1)).addr, so = lv < L + 4 ? b.at("MS" + std::to_string(lv)).addr : 0;
        run("opl", g16(ow, oh), PC().a(src).a(so).a(lev(lv)).i(int(w)).i(int(h)).i(lv == 5 ? 1 : 0).f(float(1u << (2 * (lv - 4)))));
        w = ow, h = oh;
    }
    // OutputPush (not final) at level L, then OutputPushFine (mode 2) into the RGBA8 frame
    const uint32_t Wq = cdiv(W, L), Hq = cdiv(H, L);
    PC mid;
    mid.a(lev(L)).a(lev(L + 1)).a(lev(L + 2)).a(lev(L + 3)).a(lev(L + 4)).a(B("PQ")).a(uint64_t(0)).a(uint64_t(0)).a(uint64_t(0)).i(int(Wq)).i(int(Hq)).i(0).i(0).a(B("ptop")).a(uint64_t(0)).u(0).i(0);
    run("push_top", 1, 1, 1, mid);
    run("push_mid", cdiv(Wq, 4) * cdiv(Hq, 4), 1, 1, mid);
    PC fine;
    fine.a(uint64_t(0));
    for (uint32_t j = 1; j <= 4; ++j) fine.a(j < L ? lev(j).addr : j == L ? B("PQ").addr : 0);
    fine.a(uint64_t(0)).a(uint64_t(0)).a(B("mask")).a(o8).i(int(W)).i(int(H)).i(2).i(int(nl)).a(uint64_t(0)).a(B("hf")).u(pitch).i(bgr);
    run("push_fine", cdiv(W, 4) * cdiv(H, 4), 1, 1, fine);
}

// The real-frame half of slot si on cl (ring slot bound, first stamps taken): false when the slot has no inputs (the
// caller holds the backbuffer then).
bool OfgContext::begin_pair(void* cl, uint32_t si, const OfgTexture& bbt, uint32_t n) {
    Slot& s = slots[si % OFG_SLOTS];
    const TexD bb = tex(bbt);
    if (!bb.img.res) throw std::invalid_argument("no backbuffer");
    if (bb.w != W || bb.h != H || bb.f != fout) throw std::invalid_argument("backbuffer size / format changed: recreate");

    // a throw from here on (no memory for a buffer) leaves half a real frame: the next pair starts over
    struct Undo {
        OfgContext& c;
        Slot& s;
        bool done = false;
        ~Undo() { if (!done) c.history = 0, s.valid = false; }
    } undo{*this, s};

    // timestamps of this ring slot's previous use (7 recordings ago)
    const uint32_t ring = gen_slot++ % (Gpu::kSlots - 1);
    std::vector<uint64_t> ts(2 + OFG_MAX_GENERATED);
    if (gpu->prof()) prof_add(ring, false), stamp_counts[ring] = 0;
    if (stamp_counts[ring] >= 2) {
        ts.resize(stamp_counts[ring]);
        if (gpu->read_stamps(ring, ts)) {
            double f = 1000.0 / double(gpu->timestamp_frequency());
            info.gpu_ms_real = float(double(ts[1] - ts[0]) * f);
            if (ts.size() > 2) info.gpu_ms_generated = float(double(ts.back() - ts[1]) * f / double(ts.size() - 2));
        }
    }
    stamp_counts[ring] = 0;
    cur_ring = ring;
    gpu->bind(cl, ring), nout = 0;
    gpu->stamp();
    const uint32_t bp = pitch_of(W, fout);
    s.tex[V_BB] = bb;
    for (Slot& o : slots)   // keep: this recording is the last one its textures are there for
        if (o.list && (&o != &s || o.list != cl)) o.valid = false;
    auto copy = [&](std::vector<TexCopy> c, bool with_bb) {
        if (with_bb) {
            Buffer& x = mk("bb_raw", uint64_t(bp) * H);
            if (b.count("bb_alt")) std::swap(x, B("bb_alt"));   // the previous frame's is its state's low
            c.push_back({bb.img, &x, bp, W, H});
        }
        if (!c.empty()) gpu->copy_textures_to_buffers(c);
    };
    if (!s.valid) {   // no inputs for this frame: hold, and the next pair starts over
        history = 0;
        return false;
    }
    const int presence = (s.fu != F_NONE ? 1 : 0) | (s.fh != F_NONE ? 2 : 0);
    // UI recomposition needs the HUD-less; auto (3) takes it when the game also marks its UI with a UI texture, whose
    // alpha (kept in the backbuffer copy's .w) then says how much of the scene the UI covers (bit 2)
    const int mode = uirc == 3 ? (presence == 3 ? 1 : 0) : (presence & 2) ? uirc & 3 : 0;
    pair_rc = A ? 0 : mode ? mode | (presence & 1 ? 4 : 0) : 0;
    if (s.reset || (last_presence >= 0 && (presence != last_presence || (pair_rc != 0) != (last_rc != 0)))) history = 0;
    last_presence = presence, last_rc = pair_rc;
    ds_flags = 0;
    // what is read in place: the backbuffer and, with keep, the inputs; a texture given twice
    // is either copied or read in place, not both
    uint32_t vf[V_OUT] = {view_fmt(bb, V_BB)}, skip = 0;
    for (int v = V_HL; v < V_OUT; ++v) vf[v] = s.live >> v & 1 ? slot_view(s, v) : 0;
    for (int v = 0; v < V_OUT; ++v)
        for (int u = 0; u < V_OUT; ++u)
            if (vf[v] && !vf[u] && s.tex[u].img.res == s.tex[v].img.res) vf[v] = 0, v = 0, u = -1;
    for (int v = 0; v < V_OUT; ++v)
        if (vf[v]) skip |= 1u << v, gpu->view_in(s.tex[v].img, uint32_t(v), vf[v]);
    skip |= ~s.live;   // copied by frame_inputs
    slot_bufs(s, s, skip);
    copy(slot_copies(s, skip), !vf[V_BB]);
    // backbuffer, HUD-less and UI for the Downsample: 8-bit textures of the frame size are read as copied (the
    // shader decodes them as the ingest does); others go through the ingest into f32
    auto code8 = [](Fmt f, uint32_t pitch) { return -int((pitch / 4) * 8 + (f == F_BGRA8 ? 2u : 1u)); };
    auto codew = [](Fmt f, uint32_t pitch, int x) { return int(f) | x << 8 | int(pitch / 4) << 12; };   // wide_in.glsl
    const int xb = xf_bb(), xh = xf_hl(s.fh);
    if (vf[V_BB]) a_bb = V_BB, c_bb = kView | int(fout) | xb << 8;
    else if (is8(fout)) a_bb = B("bb_raw").addr, c_bb = code8(fout, bp);
    else if (wide_in(fout, W, H, xb)) a_bb = B("bb_raw").addr, c_bb = codew(fout, bp, xb);
    else ingest(B("bb_raw"), fout, bp, W, H, mk("in_bb", uint64_t(W) * H * 16), W, H, 4, xb), a_bb = B("in_bb").addr, c_bb = 4;
    if (s.fh == F_NONE) a_hl = a_bb, c_hl = c_bb;
    else if (vf[V_HL]) a_hl = V_HL, c_hl = kView | int(s.fh) | xh << 8;
    else if (is8(s.fh) && s.hw == W && s.hh == H) a_hl = s.hl.addr, c_hl = code8(s.fh, pitch_of(s.hw, s.fh));
    else if (wide_in(s.fh, s.hw, s.hh, xh)) a_hl = s.hl.addr, c_hl = codew(s.fh, pitch_of(s.hw, s.fh), xh);
    else ingest(s.hl, s.fh, pitch_of(s.hw, s.fh), s.hw, s.hh, mk("in_hl", uint64_t(W) * H * 16), W, H, 4, xh), a_hl = B("in_hl").addr, c_hl = 4;
    if (vf[V_UI]) a_ui = V_UI, c_ui = kView | int(s.fu);
    else if (s.fu != F_NONE && is8(s.fu) && s.uw == W && s.uh == H) a_ui = s.ui.addr, c_ui = code8(s.fu, pitch_of(s.uw, s.fu));
    else if (wide_ui(s)) a_ui = s.ui.addr, c_ui = codew(s.fu, pitch_of(s.uw, s.fu), 0);
    else if (s.fu != F_NONE) ingest(s.ui, s.fu, pitch_of(s.uw, s.fu), s.uw, s.uh, mk("in_ui", uint64_t(W) * H * 16), W, H, 4), a_ui = B("in_ui").addr, c_ui = 4;
    else ds_flags = s.fh != F_NONE && ui_thr > 0.f ? 2 : 4, a_ui = 0, c_ui = 0;   // UI alpha from the HUD-less (path C) or none
    // blend_lite's low (0x2 / 0xf). Without a HUD-less that is the backbuffer, whose colours s0e holds; an 8-bit texture of the
    // frame's size stays where it was copied (the buffer goes from the slot to the state, the slot takes the one of two frames
    // ago); the others are copied by the downsample into s0f
    State& c = st[cur];
    c.c_low = c_st, c.ua = 0, c.c_ua = 0;
    const int cc = pair_rc ? c_hl : c_bb;
    c.c_col = !A && (cc < 0 || (cc >= kView && is8(Fmt(cc & 255)))) && n <= 3 ? -int(W * 8 + 1) : c_st;   // blend_lite unpacks it: past 3 generated that costs more than the downsample saves
    ensure(c.s0e, uint64_t(W) * H * (c.c_col == c_st ? 8 : 4));
    if (!A) {
        ds_flags |= 1;
        if (!pair_rc && s.fh == F_NONE) c.low = c.s0e.addr, c.c_low = c.c_col;
        else if (low8(s, pair_rc != 0, vf[V_HL] != 0)) ensure(c.hlr, uint64_t(W) * H * 4), c.low = c.hlr.addr, c.c_low = -int(W * 8 + 1), ds_flags |= 8;
        else if (!pair_rc && is8(s.fh) && a_hl == s.hl.addr) c.low = a_hl, c.c_low = c_hl, std::swap(s.hl, c.hlr);
        else if (pair_rc && is8(fout) && (!(pair_rc & 4) || (is8(s.fu) && a_ui == s.ui.addr))) {
            c.low = a_bb, c.c_low = c_bb, mk("bb_alt", B("bb_raw").size);
            if (pair_rc & 4) c.ua = a_ui, c.c_ua = c_ui, std::swap(s.ui, c.uir);
        } else ensure(c.s0f, uint64_t(W) * H * 8), c.low = c.s0f.addr, ds_flags &= ~1;
    }
    ds_view = vf[V_BB] || vf[V_HL] || vf[V_UI] || (ds_flags & 8);
    const uint32_t rw = std::min(s.dw, W), rh = std::min(s.dh, H);
    // R32F depth and RG16F MVs at the render size are read by imp as copied; the camera fit (mfit) and the sharp warp
    // (blend_lite hmv) read the f32 copies
    const bool f32_in = s.est || hq_thr > 0.f;
    if (vf[V_DEP]) a_dep = V_DEP, c_dep = kView | int(s.fd);
    else if (s.fd == F_R32F && s.dw == rw && s.dh == rh && !f32_in) a_dep = s.depth.addr, c_dep = -int(pitch_of(s.dw, s.fd) / 4 * 8 + 4);
    else ingest(s.depth, s.fd, pitch_of(s.dw, s.fd), s.dw, s.dh, mk("in_depth", uint64_t(W) * H * 4), rw, rh, 1), a_dep = B("in_depth").addr, c_dep = 0;
    if (vf[V_MV]) a_mv = V_MV, c_mv = kView | int(s.fm);
    else if (s.fm == F_RG16F && s.mw == rw && s.mh == rh && !f32_in) a_mv = s.mv.addr, c_mv = -int(pitch_of(s.mw, s.fm) / 4 * 8 + 5);
    else ingest(s.mv, s.fm, pitch_of(s.mw, s.fm), s.mw, s.mh, mk("in_mv", uint64_t(W) * H * 8), rw, rh, 2), a_mv = B("in_mv").addr, c_mv = 0;
    mv_rw = rw, mv_rh = rh, mv_s[0] = s.mvs[0], mv_s[1] = s.mvs[1];
    Slot sc = s;
    sc.dw = rw, sc.dh = rh;
    real_frame(sc);
    gpu->stamp();
    s.valid = false;
    pair_open = true;
    pair_hist = history > 0;
    undo.done = true;
    return true;
}

// end of pair: RENAME = swap the state sets
void OfgContext::close_pair() {
    if (!pair_open) return;
    pair_open = false;
    cur ^= 1;
    ++history;
    ++info.frames;
    if (pair_hist) ++info.interpolated;
}

void OfgContext::hold(const OfgTexture& bb, const OfgTexture& out) {
    const Img a = img(bb), o = img(out);
    if (a.res != o.res) gpu->copy_texture(a, o, W, H);
}

bool OfgContext::generate(void* cl, uint32_t si, const OfgGenerateDesc& d, OfgAfterFrameFn after, void* user) {
    if (d.count > OFG_MAX_GENERATED) throw std::invalid_argument("count > " + std::to_string(OFG_MAX_GENERATED));
    for (uint32_t i = 0; i < d.count; ++i) {
        if (!d.outputs[i].resource) throw std::invalid_argument("missing output");
        check_size(d.outputs[i], "output");
    }
    close_pair();
    const bool started = begin_pair(cl, si, d.backbuffer, d.count);
    for (uint32_t i = 0; i < d.count; ++i) {
        if (started && pair_hist) gen_frame(int(i + 1), int(d.count), d.outputs[i]);
        else hold(d.backbuffer, d.outputs[i]);
        if (started) gpu->stamp();
        if (after) {   // vkd3d-proton: the host's D3D12 commands outside the interop
            gpu->settle();
            if (vkd3d) vkd3d->pause();
            after(user, cl, i);
            if (vkd3d) vkd3d->resume();
        }
    }
    if (started) stamp_counts[cur_ring] = gpu->queries();
    gpu->unbind();
    info.last_count = d.count;
    const bool hist = started && pair_hist;
    close_pair();
    return hist;
}

// One generated frame per call, as a DLSS-FG host calls Evaluate: index 1 starts the pair of slot si (closing an open
// one, so a lost last call costs nothing), index k <= count of the open pair makes frame k, index == count closes it.
// Anything else holds the backbuffer given.
bool OfgContext::generate_indexed(void* cl, uint32_t si, const OfgTexture& bbt, const OfgTexture& out,
                                  uint32_t k, uint32_t n) {
    if (!out.resource || !bbt.resource) throw std::invalid_argument("missing backbuffer or output");
    if (n < 1 || n > OFG_MAX_GENERATED || k < 1 || k > n) throw std::invalid_argument("index / count out of range");
    check_size(out, "output"), check_size(bbt, "backbuffer");
    bool made = false;
    if (k == 1) {
        close_pair();
        const bool started = begin_pair(cl, si, bbt, n);
        pair_n = n, pair_si = si % OFG_SLOTS;
        if (started && pair_hist) gen_frame(1, int(n), out), made = true;
        else hold(bbt, out);
        if (started) gpu->stamp(), stamp_counts[cur_ring] = gpu->queries();
        gpu->unbind();
    } else {
        const uint32_t ring = gen_slot++ % (Gpu::kSlots - 1);
        stamp_counts[ring] = 0;
        gpu->bind(cl, ring), nout = 0;
        if (pair_si != si % OFG_SLOTS) {   // a real frame went by without index 1
            if (pair_open) close_pair();
            history = 0;
        }
        if (pair_open && pair_hist && pair_n == n) gen_frame(int(k), int(n), out), made = true;
        else hold(bbt, out);   // no pair for this frame: the backbuffer given now
        gpu->unbind();
    }
    info.last_count = n;
    if (k == n) close_pair();
    return made;
}

// ExitProcess (the detach with a non-null reserved): the other threads are gone and the driver may be half torn down,
// so nothing is released or started from then on (a host's static destructors may still call OfgDestroy)
static std::atomic<bool> g_exiting{false};

namespace ofg {
void set_process_exiting() { g_exiting = true; }
bool is_process_exiting() { return g_exiting; }
void drain_retired_contexts(uint32_t) {}
}  // namespace ofg

extern "C" {

#if defined(_WIN32) && !defined(OPENFG_NO_DLLMAIN)   // openfg-amd.asi has its own and calls set_process_exiting
BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_DETACH && reserved) g_exiting = true;
    return TRUE;
}
#endif

OFG_API uint32_t OfgGetAbiVersion(void) { return OFG_ABI_VERSION; }

static OfgResult create_ctx(const OfgCreateInfo* info, const OfgVkDevice* vd, OfgContext** out) {
    *out = nullptr;
    auto ctx = std::make_unique<OfgContext>();
    ctx->logfn = info->log;
    // HUD-less without UI: the DLL's path C of DownsampleRGBAndEstimateUIFused (ref/kernels/ui.py): UI where
    // max |backbuffer - HUD-less| > 0.07; as alpha 1/0 it gives path B the same mask (a > 0.4)
    ctx->ui_thr = 0.07f;
    if (info->size >= offsetof(OfgCreateInfo, sharp_warp) + sizeof(float)) ctx->hq_thr = info->sharp_warp;
    if (const char* e = getenv("OFG_HQ_WARP")) ctx->hq_thr = float(atof(e));
    if (info->size >= offsetof(OfgCreateInfo, hdr_space) + sizeof(uint32_t) && info->hdr_space == 1) ctx->hdr_x = 1;
    if (const char* e = getenv("OFG_HDR_SPACE")) ctx->hdr_x = atoi(e);
    if (info->size >= offsetof(OfgCreateInfo, ui_recompose) + sizeof(uint32_t)) ctx->uirc = int(info->ui_recompose);
    if (const char* e = getenv("OFG_UI_RECOMP")) ctx->uirc = atoi(e);
    if (info->size >= offsetof(OfgCreateInfo, candidate_blend) + sizeof(float)) ctx->cand_thr = info->candidate_blend;
    if (const char* e = getenv("OFG_CAND_BLEND")) ctx->cand_thr = float(atof(e));
    if (info->size >= offsetof(OfgCreateInfo, candidate_gate) + sizeof(float)) ctx->cand_gate = info->candidate_gate;
    if (const char* e = getenv("OFG_CAND_GATE")) ctx->cand_gate = float(atof(e));
    if (info->size >= offsetof(OfgCreateInfo, candidate_pick) + sizeof(float)) ctx->cand_pick = info->candidate_pick;
    if (const char* e = getenv("OFG_CAND_PICK")) ctx->cand_pick = float(atof(e));
    if (info->size >= offsetof(OfgCreateInfo, color_space) + sizeof(uint32_t)) ctx->hdr10 = info->color_space == 1;
    if (const char* e = getenv("OFG_HDR10")) ctx->hdr10 = atoi(e) == 1;
    if (info->size >= offsetof(OfgCreateInfo, estimate_camera) + sizeof(uint32_t)) ctx->est_m = info->estimate_camera != 0;
    if (info->size >= offsetof(OfgCreateInfo, hdr_paper_white) + sizeof(float) && info->hdr_paper_white >= 40.f)
        ctx->pw = std::min(info->hdr_paper_white, 2000.f) / 80.f;
    if (const char* e = getenv("OFG_HDR_PW")) ctx->pw = float(atof(e)) / 80.f;
    if (info->size >= offsetof(OfgCreateInfo, cubic_warp) + sizeof(uint32_t)) ctx->cubic = info->cubic_warp != 0;
    if (const char* e = getenv("OFG_CUBIC")) ctx->cubic = atoi(e) != 0;
    if (const char* e = getenv("OFG_EST_M")) ctx->est_m = atoi(e) != 0;
    if (info->preset > OFG_PRESET_A) return OFG_BAD_ARGS;
    ctx->info.preset = info->preset;
    try {
        ctx->create(*info, vd);
    } catch (const std::invalid_argument& e) {
        g_create_error = e.what();
        ctx->log(1, "OpenFG not available: %s", e.what());
        return OFG_UNSUPPORTED;
    } catch (const std::exception& e) {
        g_create_error = e.what();
        ctx->log(2, "OpenFG create failed: %s", e.what());
        return OFG_ERROR;
    }
    *out = ctx.release();
    return OFG_OK;
}

OFG_API OfgResult OfgCreate(const OfgCreateInfo* info, OfgContext** out) {
    if (!info || !out || info->size < offsetof(OfgCreateInfo, sharp_warp) || !info->device) return OFG_BAD_ARGS;
    return create_ctx(info, nullptr, out);
}

OFG_API OfgResult OfgCreateVk(const OfgCreateInfo* info, const OfgVkDevice* vk, OfgContext** out) {
    if (!info || !out || !vk || info->size < offsetof(OfgCreateInfo, sharp_warp) || vk->size < offsetof(OfgVkDevice, get_instance_proc_addr) ||
        !vk->physical_device ||
        !vk->device)
        return OFG_BAD_ARGS;
    return create_ctx(info, vk, out);
}

static OfgResult prepare(const VkInst& vi, void* physical_device, uint32_t instance_api_version, const void* create_info, void* out,
                         void** setup) {
    if (!physical_device || !create_info || !out || !setup) return OFG_BAD_ARGS;
    *setup = nullptr;
    std::string why;
    if (!vi.ok()) why = "no Vulkan instance functions";
    else if (instance_api_version < VK_API_VERSION_1_3) why = "the game's Vulkan instance asks for less than 1.3";
    else if (vk_prepare_device(vi, physical_device, create_info, out, setup, why) == 0) return OFG_OK;
    g_create_error = why;
    return OFG_UNSUPPORTED;
}

OFG_API OfgResult OfgPrepareVkDevice(void* physical_device, uint32_t instance_api_version, const void* create_info, void* out, void** setup) {
    return prepare(vk_inst(nullptr, nullptr), physical_device, instance_api_version, create_info, out, setup);
}

OFG_API OfgResult OfgPrepareVkDeviceChain(const OfgVkDevice* vk, uint32_t instance_api_version, const void* create_info, void* out,
                                          void** setup) {
    if (!vk || vk->size < offsetof(OfgVkDevice, own_instance) || !vk->get_instance_proc_addr) return OFG_BAD_ARGS;
    return prepare(vk_inst(vk->get_instance_proc_addr, vk->instance), vk->physical_device, instance_api_version, create_info, out, setup);
}

OFG_API OfgResult OfgFinishVkDevice(void* setup, void* device) {
    std::string added;
    const int r = vk_finish_device(setup, device, &added);
    g_create_error = r == 0 ? "added: " + (added.empty() ? std::string("nothing") : added) : "the device was not made";
    return r == 0 ? OFG_OK : OFG_ERROR;
}

// Vulkan host contexts waiting out OfgDestroy's 2 s; OfgDestroyNow takes those of the same device with it (the game
// may destroy its device soon after)
static std::mutex g_late_m;
static std::vector<OfgContext*> g_late;

// the host's lists may still use the buffers: released 2 s later (as OpenRR's Destroy)
OFG_API void OfgDestroy(OfgContext* ctx) {
    if (!ctx || g_exiting) return;
    if (getenv("OFG_DESTROY_NOW")) {
        delete ctx;
        return;
    }
    if (ctx->vk) {
        {
            std::lock_guard<std::mutex> l(g_late_m);
            g_late.push_back(ctx);
        }
        std::thread([ctx] {
            std::this_thread::sleep_for(std::chrono::seconds(2));
            // under the lock: OfgDestroyNow returns only after this delete
            std::lock_guard<std::mutex> l(g_late_m);
            auto it = std::find(g_late.begin(), g_late.end(), ctx);
            if (it == g_late.end()) return;
            g_late.erase(it);
            delete ctx;
        }).detach();
        return;
    }
    std::thread([ctx] {
        std::this_thread::sleep_for(std::chrono::seconds(2));
        delete ctx;
    }).detach();
}

OFG_API void OfgDestroyNow(OfgContext* ctx) {
    if (!ctx || g_exiting) return;
    std::vector<OfgContext*> gone{ctx};
    {
        std::lock_guard<std::mutex> l(g_late_m);
        std::erase_if(g_late, [&](OfgContext* c) { return c != ctx && c->vk_device == ctx->vk_device && (gone.push_back(c), true); });
        std::erase(g_late, ctx);
    }
    for (OfgContext* c : gone) delete c;
}

OFG_API OfgResult OfgRecordFrameInputs(OfgContext* ctx, void* cl, uint32_t slot, const OfgFrameInputs* in) {
    if (!ctx || !cl || !in || in->size < offsetof(OfgFrameInputs, keep)) return OFG_BAD_ARGS;
    std::lock_guard<std::mutex> l(ctx->m);
    try {
        ctx->frame_inputs(cl, slot, *in);
        return OFG_OK;
    } catch (const std::invalid_argument& e) {
        ctx->err = e.what();
        if (ctx->gpu && ctx->gpu->list()) ctx->gpu->unbind();
        return OFG_BAD_ARGS;
    } catch (const std::exception& e) {
        ctx->err = e.what();
        if (ctx->gpu && ctx->gpu->list()) ctx->gpu->unbind();
        return OFG_ERROR;
    }
}

OFG_API OfgResult OfgRecordGenerate(OfgContext* ctx, void* cl, uint32_t slot, const OfgGenerateDesc* d, uint32_t* interpolated) {
    if (interpolated) *interpolated = 0;
    if (!ctx || !cl || !d || d->size < sizeof(OfgGenerateDesc)) return OFG_BAD_ARGS;
    std::lock_guard<std::mutex> l(ctx->m);
    try {
        bool r = ctx->generate(cl, slot, *d);
        if (interpolated) *interpolated = r ? 1 : 0;
        return OFG_OK;
    } catch (const std::invalid_argument& e) {
        ctx->err = e.what();
        if (ctx->gpu && ctx->gpu->list()) ctx->gpu->unbind();
        return OFG_BAD_ARGS;
    } catch (const std::exception& e) {
        ctx->err = e.what();
        if (ctx->gpu && ctx->gpu->list()) ctx->gpu->unbind();
        return OFG_ERROR;
    }
}

OFG_API OfgResult OfgRecordGenerateEach(OfgContext* ctx, void* cl, uint32_t slot, const OfgGenerateDesc* d, uint32_t* interpolated,
                                        OfgAfterFrameFn after, void* user) {
    if (interpolated) *interpolated = 0;
    if (!ctx || !cl || !d || d->size < sizeof(OfgGenerateDesc) || !after) return OFG_BAD_ARGS;
    std::lock_guard<std::mutex> l(ctx->m);
    try {
        bool r = ctx->generate(cl, slot, *d, after, user);
        if (interpolated) *interpolated = r ? 1 : 0;
        return OFG_OK;
    } catch (const std::invalid_argument& e) {
        ctx->err = e.what();
        if (ctx->gpu && ctx->gpu->list()) ctx->gpu->unbind();
        return OFG_BAD_ARGS;
    } catch (const std::exception& e) {
        ctx->err = e.what();
        if (ctx->gpu && ctx->gpu->list()) ctx->gpu->unbind();
        return OFG_ERROR;
    }
}

OFG_API OfgResult OfgRecordGenerateIndexed(OfgContext* ctx, void* cl, uint32_t slot, const OfgTexture* backbuffer, const OfgTexture* output,
                                           uint32_t index, uint32_t count, uint32_t* interpolated) {
    if (interpolated) *interpolated = 0;
    if (!ctx || !cl || !backbuffer || !output) return OFG_BAD_ARGS;
    std::lock_guard<std::mutex> l(ctx->m);
    try {
        bool r = ctx->generate_indexed(cl, slot, *backbuffer, *output, index, count);
        if (interpolated) *interpolated = r ? 1 : 0;
        return OFG_OK;
    } catch (const std::invalid_argument& e) {
        ctx->err = e.what();
        if (ctx->gpu && ctx->gpu->list()) ctx->gpu->unbind();
        return OFG_BAD_ARGS;
    } catch (const std::exception& e) {
        ctx->err = e.what();
        if (ctx->gpu && ctx->gpu->list()) ctx->gpu->unbind();
        return OFG_ERROR;
    }
}

OFG_API OfgResult OfgGetInfo(OfgContext* ctx, OfgInfo* info) {
    // hosts built before ui_recompose_active pass the shorter struct: filled up to their size
    if (!ctx || !info || info->size < offsetof(OfgInfo, ui_recompose_active)) return OFG_BAD_ARGS;
    std::lock_guard<std::mutex> l(ctx->m);
    const uint32_t n = std::min<uint32_t>(info->size, sizeof(OfgInfo));
    memcpy(info, &ctx->info, n);
    info->size = n;
    return OFG_OK;
}

OFG_API OfgResult OfgSetOptions(OfgContext* ctx, float candidate_blend, uint32_t ui_recompose) {
    if (!ctx) return OFG_BAD_ARGS;
    std::lock_guard<std::mutex> l(ctx->m);
    ctx->cand_thr = candidate_blend;
    ctx->uirc = int(ui_recompose);
    return OFG_OK;
}

// validation only: a buffer of the chain by name (b map, or c./p.<state> of the current / previous set after the last
// generate: c = the set just written, p = the one before), downloaded on the runtime's own queue
OFG_API OfgResult OfgDebugDownload(OfgContext* ctx, const char* name, void* dst, uint64_t* size) {
    if (!ctx || !name || !dst) return OFG_BAD_ARGS;
    std::lock_guard<std::mutex> l(ctx->m);
    try {
        std::string n = name;
        Buffer* x = nullptr;
        if (n == "dl1h") x = const_cast<Buffer*>(&ctx->net->out().b);
        else if (n.size() > 2 && n[1] == '.') {
            auto& s = ctx->st[n[0] == 'c' ? (ctx->cur ^ 1) : ctx->cur];   // generate swapped: cur^1 = just written
            std::map<std::string, Buffer*> m{{"0e", &s.s0e}, {"0f", &s.s0f}, {"11", &s.s11}, {"13", &s.s13}, {"14", &s.s14}, {"07", &s.s07},
                                              {"15", &s.s15}, {"21", &s.s21}, {"23", &s.s23}};
            x = m.at(n.substr(2));
        } else x = &ctx->b.at(n);
        if (!x->res) throw std::runtime_error("no " + n + " in this configuration");
        *size = std::min(*size, x->size);
        ctx->gpu->download(*x, dst, *size);
        return OFG_OK;
    } catch (const std::exception& e) {
        ctx->err = e.what();
        return OFG_ERROR;
    }
}

// a context's error is copied under its lock: another thread's call may be writing it
OFG_API const char* OfgGetLastError(OfgContext* ctx) {
    if (!ctx) return g_create_error.c_str();
    static thread_local std::string copy;
    std::lock_guard<std::mutex> l(ctx->m);
    copy = ctx->err;
    return copy.c_str();
}

}  // extern "C"
