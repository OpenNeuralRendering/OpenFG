// SPDX-License-Identifier: GPL-3.0-or-later
// Stage B live-GPU verification fixture:
//   1. R9G9B9E5_SHAREDEXP (DXGI 67) D3D12 input (HUDLess R9G9B9E5 -> RGBA16F HDR output)
//   2. R9G9B9E5_SHAREDEXP (DXGI 67) D3D12 output (full R9G9B9E5 backbuffer + HUDLess + generated output)
//   3. VK_FORMAT_E5B9G9R9_UFLOAT_PACK32 (VkFormat 123) Vulkan input + output via OfgCreateVk
//   4. Tier 1 cache optimizations: lazy VkCompiler (unused on cache hit), ReadFile I/O,
//      and in-process memory ELF + weight caches (isolated by content + device + driver identity).
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <vulkan/vulkan.h>

#include "gpu.hpp"
#include "openfg_api.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef OPENFG_LAZY_VK
extern "C" void ofg_vk_load(void);
#endif

namespace {

void check_hr(HRESULT hr, const char* what) {
    if (FAILED(hr)) {
        char buf[160];
        snprintf(buf, sizeof buf, "%s failed (0x%08lx)", what, static_cast<unsigned long>(hr));
        throw std::runtime_error(buf);
    }
}

void check_vk(VkResult r, const char* what) {
    if (r != VK_SUCCESS) throw std::runtime_error(std::string(what) + " failed (" + std::to_string(int(r)) + ")");
}

uint16_t f32_to_f16(float f) {
    uint32_t x = 0;
    memcpy(&x, &f, 4);
    const uint32_t sign = (x >> 16) & 0x8000u;
    int exp = int((x >> 23) & 0xFFu) - 127 + 15;
    uint32_t mant = (x >> 13) & 0x3FFu;
    if (exp <= 0) return uint16_t(sign);
    if (exp >= 31) return uint16_t(sign | 0x7C00u);
    return uint16_t(sign | (uint32_t(exp) << 10) | mant);
}

float f16_to_f32(uint16_t h) {
    const uint32_t sign = uint32_t(h & 0x8000u) << 16;
    const uint32_t exp = (h >> 10) & 0x1Fu;
    const uint32_t mant = h & 0x3FFu;
    uint32_t out = 0;
    if (exp == 0) {
        if (mant == 0) out = sign;
        else {
            float v = float(mant) * std::ldexp(1.0f, -24);
            return (h & 0x8000u) ? -v : v;
        }
    } else if (exp == 31) {
        out = sign | 0x7F800000u | (mant << 13);
    } else {
        out = sign | ((exp + 112u) << 23) | (mant << 13);
    }
    float f = 0.f;
    memcpy(&f, &out, 4);
    return f;
}

uint32_t encode_rgb9e5_cpu(float r, float g, float b) {
    auto cl = [](float v) { return std::isnan(v) ? 0.f : std::clamp(v, 0.f, 65408.f); };
    r = cl(r); g = cl(g); b = cl(b);
    const float mx = std::max({r, g, b});
    if (mx <= 0.f) return 0u;
    int exp_s = std::clamp(int(std::floor(std::log2(mx))) + 16, 0, 31);
    float denom = std::ldexp(1.0f, exp_s - 24);
    if (int(std::floor(mx / denom + 0.5f)) >= 512) {
        exp_s = std::min(exp_s + 1, 31);
        denom = std::ldexp(1.0f, exp_s - 24);
    }
    const uint32_t rm = std::min(511u, uint32_t(std::floor(r / denom + 0.5f)));
    const uint32_t gm = std::min(511u, uint32_t(std::floor(g / denom + 0.5f)));
    const uint32_t bm = std::min(511u, uint32_t(std::floor(b / denom + 0.5f)));
    return rm | (gm << 9) | (bm << 18) | (uint32_t(exp_s) << 27);
}

void decode_rgb9e5_cpu(uint32_t w, float& r, float& g, float& b) {
    const int e = int(w >> 27) - 24;
    const float scale = std::ldexp(1.0f, e);
    r = float(w & 511u) * scale;
    g = float((w >> 9) & 511u) * scale;
    b = float((w >> 18) & 511u) * scale;
}

std::vector<std::string> g_logs;
void log_cb(int lvl, const char* msg) {
    if (msg) {
        g_logs.emplace_back(msg);
        printf("  [ofg %d] %s\n", lvl, msg);
    }
}

struct D3dHarness {
    ID3D12Device* dev = nullptr;
    ID3D12CommandQueue* q = nullptr;
    ID3D12CommandAllocator* ca = nullptr;
    ID3D12GraphicsCommandList* cl = nullptr;
    ID3D12Fence* fence = nullptr;
    uint64_t fv = 0;

    ~D3dHarness() {
        if (fence) fence->Release();
        if (cl) cl->Release();
        if (ca) ca->Release();
        if (q) q->Release();
        if (dev) dev->Release();
    }

    void init() {
        IDXGIFactory6* f = nullptr;
        check_hr(CreateDXGIFactory2(0, IID_PPV_ARGS(&f)), "CreateDXGIFactory2");
        IDXGIAdapter1* ad = nullptr;
        for (UINT i = 0; f->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&ad)) == S_OK; ++i) {
            DXGI_ADAPTER_DESC1 d{};
            ad->GetDesc1(&d);
            if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && d.VendorId == 0x1002) break;
            ad->Release();
            ad = nullptr;
        }
        if (!ad) throw std::runtime_error("no AMD DXGI adapter");
        check_hr(D3D12CreateDevice(ad, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev)), "D3D12CreateDevice");
        ad->Release();
        f->Release();
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        check_hr(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)), "CreateCommandQueue");
        check_hr(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&ca)), "CreateCommandAllocator");
        check_hr(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ca, nullptr, IID_PPV_ARGS(&cl)), "CreateCommandList");
        check_hr(cl->Close(), "Close");
        check_hr(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "CreateFence");
    }

    void begin() {
        check_hr(ca->Reset(), "ca Reset");
        check_hr(cl->Reset(ca, nullptr), "cl Reset");
    }

    void submit() {
        check_hr(cl->Close(), "cl Close");
        ID3D12CommandList* l = cl;
        q->ExecuteCommandLists(1, &l);
        check_hr(q->Signal(fence, ++fv), "Signal");
        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        check_hr(fence->SetEventOnCompletion(fv, ev), "SetEventOnCompletion");
        WaitForSingleObject(ev, 30000);
        CloseHandle(ev);
        check_hr(dev->GetDeviceRemovedReason(), "DeviceRemoved");
    }

    ID3D12Resource* tex(uint32_t w, uint32_t h, DXGI_FORMAT fmt, D3D12_RESOURCE_STATES st, bool allow_uav) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = w;
        rd.Height = h;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.Format = fmt;
        rd.SampleDesc = {1, 0};
        rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        rd.Flags = allow_uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
        ID3D12Resource* r = nullptr;
        check_hr(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, st, nullptr, IID_PPV_ARGS(&r)), "CreateCommittedResource(tex)");
        return r;
    }

    ID3D12Resource* buf(uint64_t sz, D3D12_HEAP_TYPE ht, D3D12_RESOURCE_STATES st) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = ht;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = sz;
        rd.Height = 1;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_UNKNOWN;
        rd.SampleDesc = {1, 0};
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ID3D12Resource* r = nullptr;
        check_hr(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, st, nullptr, IID_PPV_ARGS(&r)), "CreateCommittedResource(buf)");
        return r;
    }

    void xfer(ID3D12Resource* t, std::vector<uint8_t>& data, uint32_t bpp, D3D12_RESOURCE_STATES st, bool up) {
        const D3D12_RESOURCE_DESC rd = t->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT64 total = 0;
        dev->GetCopyableFootprints(&rd, 0, 1, 0, &fp, nullptr, nullptr, &total);
        ID3D12Resource* s = buf(total, up ? D3D12_HEAP_TYPE_UPLOAD : D3D12_HEAP_TYPE_READBACK,
                                up ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COPY_DEST);
        const size_t row = size_t(rd.Width) * bpp;
        uint8_t* m = nullptr;
        if (up) {
            check_hr(s->Map(0, nullptr, reinterpret_cast<void**>(&m)), "Map");
            for (UINT y = 0; y < rd.Height; ++y) memcpy(m + size_t(y) * fp.Footprint.RowPitch, data.data() + y * row, row);
            s->Unmap(0, nullptr);
        }
        const auto via = up ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COPY_SOURCE;
        begin();
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {t, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, st, via};
        if (st != via) cl->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION tl{t, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        D3D12_TEXTURE_COPY_LOCATION sl{s, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        sl.PlacedFootprint = fp;
        if (up) cl->CopyTextureRegion(&tl, 0, 0, 0, &sl, nullptr);
        else cl->CopyTextureRegion(&sl, 0, 0, 0, &tl, nullptr);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        if (st != via) cl->ResourceBarrier(1, &b);
        submit();
        if (!up) {
            data.resize(row * rd.Height);
            check_hr(s->Map(0, nullptr, reinterpret_cast<void**>(&m)), "Map");
            for (UINT y = 0; y < rd.Height; ++y) memcpy(data.data() + y * row, m + size_t(y) * fp.Footprint.RowPitch, row);
            s->Unmap(0, nullptr);
        }
        s->Release();
    }
};

void fill_hdr_scene(uint32_t W, uint32_t H, int frame,
                    std::vector<uint8_t>& rgb9e5_cpu, std::vector<uint8_t>& rgba16f_cpu,
                    std::vector<uint8_t>& dp_cpu, std::vector<uint8_t>& mv_cpu) {
    rgb9e5_cpu.resize(size_t(W) * H * 4);
    rgba16f_cpu.resize(size_t(W) * H * 8);
    dp_cpu.resize(size_t(W) * H * 4);
    mv_cpu.resize(size_t(W) * H * 4);
    const int bx = 220 + frame * 32;
    const int by = 220;
    const uint16_t mvx = f32_to_f16(frame > 0 ? -32.f : 0.f);
    const uint16_t mvy = f32_to_f16(0.f);
    for (uint32_t y = 0; y < H; ++y) {
        for (uint32_t x = 0; x < W; ++x) {
            const size_t i = size_t(y) * W + x;
            const bool in_box = (int(x) >= bx && int(x) < bx + 160 && int(y) >= by && int(y) < by + 160);
            // Bright HDR linear box (3.5, 2.2, 0.4) over smooth SDR/HDR linear background (0.2..1.2)
            const float r = in_box ? 3.5f : (0.2f + 1.0f * float(x) / float(W));
            const float g = in_box ? 2.2f : (0.15f + 0.8f * float(y) / float(H));
            const float b = in_box ? 0.4f : 0.3f;
            const uint32_t e5 = encode_rgb9e5_cpu(r, g, b);
            memcpy(&rgb9e5_cpu[i * 4], &e5, 4);
            const uint16_t h4[4] = {f32_to_f16(r), f32_to_f16(g), f32_to_f16(b), f32_to_f16(1.f)};
            memcpy(&rgba16f_cpu[i * 8], h4, 8);
            const float z = in_box ? 0.8f : 0.2f;
            memcpy(&dp_cpu[i * 4], &z, 4);
            const uint16_t mx = in_box ? mvx : 0;
            const uint16_t my = in_box ? mvy : 0;
            memcpy(&mv_cpu[i * 4 + 0], &mx, 2);
            memcpy(&mv_cpu[i * 4 + 2], &my, 2);
        }
    }
}

void run_d3d12_r9g9b9e5_input_test(D3dHarness& g, const std::wstring& dll, const std::wstring& cache_dir) {
    printf("\n=== [1/4] D3D12 R9G9B9E5_SHAREDEXP Input (HUDLess=DXGI 67 -> Backbuffer/Out=RGBA16F) ===\n");
    const uint32_t W = 1280, H = 720;
    OfgCreateInfo ci{};
    ci.size = sizeof ci;
    ci.device = g.dev;
    ci.width = W;
    ci.height = H;
    ci.format = uint32_t(DXGI_FORMAT_R16G16B16A16_FLOAT);
    ci.dlssg_dll = dll.c_str();
    ci.cache_dir = cache_dir.c_str();
    ci.log = log_cb;
    ci.preset = OFG_PRESET_C;
    ci.ui_recompose = 0;

    OfgContext* ctx = nullptr;
    if (OfgCreate(&ci, &ctx) != OFG_OK) throw std::runtime_error(std::string("OfgCreate(RGBA16F) failed: ") + OfgGetLastError(nullptr));

    const auto RT = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const auto IN_ST = D3D12_RESOURCE_STATE_COPY_DEST;
    const auto OUT_ST = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    ID3D12Resource* bb = g.tex(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, RT, false);
    ID3D12Resource* hl = g.tex(W, H, DXGI_FORMAT_R9G9B9E5_SHAREDEXP, IN_ST, false);   // DXGI format 67 input!
    ID3D12Resource* dp = g.tex(W, H, DXGI_FORMAT_R32_FLOAT, IN_ST, false);
    ID3D12Resource* mv = g.tex(W, H, DXGI_FORMAT_R16G16_FLOAT, IN_ST, false);
    ID3D12Resource* out0 = g.tex(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, OUT_ST, true);

    std::vector<uint8_t> rgb9e5_cpu, rgba16f_cpu, dp_cpu, mv_cpu;
    float eye[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    uint32_t interp = 0;
    for (int f = 0; f < 3; ++f) {
        fill_hdr_scene(W, H, f, rgb9e5_cpu, rgba16f_cpu, dp_cpu, mv_cpu);
        g.xfer(bb, rgba16f_cpu, 8, RT, true);
        g.xfer(hl, rgb9e5_cpu, 4, IN_ST, true);
        g.xfer(dp, dp_cpu, 4, IN_ST, true);
        g.xfer(mv, mv_cpu, 4, IN_ST, true);

        OfgFrameInputs in{};
        in.size = sizeof in;
        in.depth = {dp, uint32_t(IN_ST)};
        in.motion_vectors = {mv, uint32_t(IN_ST)};
        in.hudless = {hl, uint32_t(IN_ST)};
        in.mv_scale[0] = 1.f / float(W);
        in.mv_scale[1] = 1.f / float(H);
        memcpy(in.clip_to_prev_clip, eye, 64);
        memcpy(in.prev_clip_to_clip, eye, 64);
        in.depth_inverted = 1;
        in.reset = (f == 0) ? 1u : 0u;

        OfgGenerateDesc gd{};
        gd.size = sizeof gd;
        gd.backbuffer = {bb, uint32_t(RT)};
        gd.outputs[0] = {out0, uint32_t(OUT_ST)};
        gd.count = 1;

        g.begin();
        if (OfgRecordFrameInputs(ctx, g.cl, uint32_t(f) % OFG_SLOTS, &in) != OFG_OK)
            throw std::runtime_error(std::string("OfgRecordFrameInputs(R9G9B9E5 HL): ") + OfgGetLastError(ctx));
        if (OfgRecordGenerate(ctx, g.cl, uint32_t(f) % OFG_SLOTS, &gd, &interp) != OFG_OK)
            throw std::runtime_error(std::string("OfgRecordGenerate(R9G9B9E5 HL): ") + OfgGetLastError(ctx));
        g.submit();
    }
    if (!interp) throw std::runtime_error("R9G9B9E5 input test: frame 2 was not interpolated");

    std::vector<uint8_t> out_cpu;
    g.xfer(out0, out_cpu, 8, OUT_ST, false);
    size_t nonfinite = 0, hdr_bright = 0, diff_px = 0;
    for (size_t i = 0; i < size_t(W) * H; ++i) {
        uint16_t h4[4];
        memcpy(h4, &out_cpu[i * 8], 8);
        const float r = f16_to_f32(h4[0]), gr = f16_to_f32(h4[1]), b = f16_to_f32(h4[2]);
        if (!std::isfinite(r) || !std::isfinite(gr) || !std::isfinite(b)) ++nonfinite;
        if (r > 1.5f) ++hdr_bright;
        uint16_t bh4[4];
        memcpy(bh4, &rgba16f_cpu[i * 8], 8);
        if (std::fabs(r - f16_to_f32(bh4[0])) > 0.25f) ++diff_px;
    }
    printf("  D3D12 R9G9B9E5 input -> RGBA16F out: nonfinite=%zu, hdr_bright(>1.5)=%zu, interp_diff=%zu\n",
           nonfinite, hdr_bright, diff_px);
    if (nonfinite != 0 || hdr_bright < 5000 || diff_px < 1000)
        throw std::runtime_error("D3D12 R9G9B9E5 input output validation failed");

    OfgDestroy(ctx);
    out0->Release(); mv->Release(); dp->Release(); hl->Release(); bb->Release();
    printf("[PASS_FIXTURE] D3D12 R9G9B9E5_SHAREDEXP input verified\n");
}

void run_d3d12_r9g9b9e5_output_and_cache_test(D3dHarness& g, const std::wstring& dll, const std::wstring& cache_dir) {
    printf("\n=== [2/4] D3D12 R9G9B9E5_SHAREDEXP Output (DXGI 67 end-to-end) + Tier 1 In-Process Cache ===\n");
    const uint32_t W = 1280, H = 720;
    OfgCreateInfo ci{};
    ci.size = sizeof ci;
    ci.device = g.dev;
    ci.width = W;
    ci.height = H;
    ci.format = uint32_t(DXGI_FORMAT_R9G9B9E5_SHAREDEXP);   // DXGI format 67!
    ci.dlssg_dll = dll.c_str();
    ci.cache_dir = cache_dir.c_str();
    ci.log = log_cb;
    ci.preset = OFG_PRESET_C;
    ci.ui_recompose = 0;

    // Context 1: warms/hits disk cache and populates in-process memory ELF + weight caches
    g_logs.clear();
    auto t0 = std::chrono::steady_clock::now();
    OfgContext* ctx = nullptr;
    if (OfgCreate(&ci, &ctx) != OFG_OK) throw std::runtime_error(std::string("OfgCreate(R9G9B9E5) failed: ") + OfgGetLastError(nullptr));
    const double ms1 = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();

    const auto RT = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const auto IN_ST = D3D12_RESOURCE_STATE_COPY_DEST;
    const auto OUT_ST = D3D12_RESOURCE_STATE_COMMON;
    // Notice: allow_uav=false proves R9G9B9E5 output works even without typed UAV support!
    ID3D12Resource* bb = g.tex(W, H, DXGI_FORMAT_R9G9B9E5_SHAREDEXP, RT, false);
    ID3D12Resource* hl = g.tex(W, H, DXGI_FORMAT_R9G9B9E5_SHAREDEXP, IN_ST, false);
    ID3D12Resource* dp = g.tex(W, H, DXGI_FORMAT_R32_FLOAT, IN_ST, false);
    ID3D12Resource* mv = g.tex(W, H, DXGI_FORMAT_R16G16_FLOAT, IN_ST, false);
    ID3D12Resource* out0 = g.tex(W, H, DXGI_FORMAT_R9G9B9E5_SHAREDEXP, OUT_ST, false);
    ID3D12Resource* out1 = g.tex(W, H, DXGI_FORMAT_R9G9B9E5_SHAREDEXP, OUT_ST, false);

    std::vector<uint8_t> rgb9e5_cpu, rgba16f_cpu, dp_cpu, mv_cpu;
    float eye[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    uint32_t interp = 0;
    for (int f = 0; f < 3; ++f) {
        fill_hdr_scene(W, H, f, rgb9e5_cpu, rgba16f_cpu, dp_cpu, mv_cpu);
        g.xfer(bb, rgb9e5_cpu, 4, RT, true);
        g.xfer(hl, rgb9e5_cpu, 4, IN_ST, true);
        g.xfer(dp, dp_cpu, 4, IN_ST, true);
        g.xfer(mv, mv_cpu, 4, IN_ST, true);

        OfgFrameInputs in{};
        in.size = sizeof in;
        in.depth = {dp, uint32_t(IN_ST)};
        in.motion_vectors = {mv, uint32_t(IN_ST)};
        in.hudless = {hl, uint32_t(IN_ST)};
        in.mv_scale[0] = 1.f / float(W);
        in.mv_scale[1] = 1.f / float(H);
        memcpy(in.clip_to_prev_clip, eye, 64);
        memcpy(in.prev_clip_to_clip, eye, 64);
        in.depth_inverted = 1;
        in.reset = (f == 0) ? 1u : 0u;

        OfgGenerateDesc gd{};
        gd.size = sizeof gd;
        gd.backbuffer = {bb, uint32_t(RT)};
        gd.outputs[0] = {out0, uint32_t(OUT_ST)};
        gd.outputs[1] = {out1, uint32_t(OUT_ST)};
        gd.count = 2;

        g.begin();
        if (OfgRecordFrameInputs(ctx, g.cl, uint32_t(f) % OFG_SLOTS, &in) != OFG_OK)
            throw std::runtime_error(std::string("OfgRecordFrameInputs(R9G9B9E5 out): ") + OfgGetLastError(ctx));
        if (OfgRecordGenerate(ctx, g.cl, uint32_t(f) % OFG_SLOTS, &gd, &interp) != OFG_OK)
            throw std::runtime_error(std::string("OfgRecordGenerate(R9G9B9E5 out): ") + OfgGetLastError(ctx));
        g.submit();
    }
    if (!interp) throw std::runtime_error("R9G9B9E5 D3D12 output: frame 2 not interpolated");

    std::vector<uint8_t> out_cpu;
    g.xfer(out0, out_cpu, 4, OUT_ST, false);
    size_t nonfinite = 0, hdr_bright = 0, diff_px = 0;
    double bg_err_sum = 0.0;
    size_t bg_cnt = 0;
    for (uint32_t y = 0; y < H; ++y) {
        for (uint32_t x = 0; x < W; ++x) {
            const size_t i = size_t(y) * W + x;
            uint32_t w = 0, bw = 0;
            memcpy(&w, &out_cpu[i * 4], 4);
            memcpy(&bw, &rgb9e5_cpu[i * 4], 4);
            float r, gr, b, br, bg, bbv;
            decode_rgb9e5_cpu(w, r, gr, b);
            decode_rgb9e5_cpu(bw, br, bg, bbv);
            if (!std::isfinite(r) || !std::isfinite(gr) || !std::isfinite(b)) ++nonfinite;
            if (r > 1.5f) ++hdr_bright;
            if (std::fabs(r - br) > 0.25f) ++diff_px;
            // Static background corner (far from moving box)
            if (x >= 40 && x < 160 && y >= 40 && y < 160) {
                bg_err_sum += std::fabs(r - br) + std::fabs(gr - bg) + std::fabs(b - bbv);
                ++bg_cnt;
            }
        }
    }
    const double bg_mae = bg_err_sum / double(bg_cnt * 3);
    printf("  D3D12 R9G9B9E5 output: nonfinite=%zu, hdr_bright(>1.5)=%zu, interp_diff=%zu, static_bg_MAE=%.4f\n",
           nonfinite, hdr_bright, diff_px, bg_mae);
    if (nonfinite != 0 || hdr_bright < 5000 || diff_px < 1000 || bg_mae > 0.05)
        throw std::runtime_error("D3D12 R9G9B9E5 output validation failed");

    OfgDestroy(ctx);
    out1->Release(); out0->Release(); mv->Release(); dp->Release(); hl->Release(); bb->Release();
    printf("[PASS_FIXTURE] D3D12 R9G9B9E5_SHAREDEXP output verified\n");

    // Context 2 (in-process recreate): must hit 100% RAM ELF cache + RAM weight cache + lazy_unused VkCompiler!
    printf("\n=== [3/4] Tier 1 In-Process Memory Cache & Lazy VkCompiler Proof ===\n");
    g_logs.clear();
    auto t1 = std::chrono::steady_clock::now();
    OfgContext* ctx2 = nullptr;
    if (OfgCreate(&ci, &ctx2) != OFG_OK) throw std::runtime_error(std::string("OfgCreate(ctx2) failed: ") + OfgGetLastError(nullptr));
    const double ms2 = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t1).count();
    OfgDestroy(ctx2);

    bool saw_mem_weights = false, saw_lazy_unused = false, saw_zero_disk_zero_built = false;
    for (const auto& line : g_logs) {
        if (line.find("[mem-cached]") != std::string::npos) saw_mem_weights = true;
        if (line.find("vk_compiler=lazy_unused") != std::string::npos) saw_lazy_unused = true;
        if (line.find("/ 0 disk) / 0 built") != std::string::npos) saw_zero_disk_zero_built = true;
    }
    printf("  ctx1=%.0f ms -> ctx2 (in-process RAM cache)=%.0f ms | mem_weights=%d lazy_unused=%d 100pct_mem_elf=%d\n",
           ms1, ms2, saw_mem_weights, saw_lazy_unused, saw_zero_disk_zero_built);
    if (!saw_mem_weights || !saw_lazy_unused || !saw_zero_disk_zero_built)
        throw std::runtime_error("Tier 1 in-process cache / lazy VkCompiler check failed");
    printf("[PASS_FIXTURE] Tier 1 lazy VkCompiler + ReadFile + in-process ELF/weight cache verified\n");
}

void run_vulkan_r9g9b9e5_output_test(const std::wstring& dll) {
    printf("\n=== [4/4] Vulkan VK_FORMAT_E5B9G9R9_UFLOAT_PACK32 (123) Input + Output via OfgCreateVk ===\n");
#ifdef OPENFG_LAZY_VK
    ofg_vk_load();
#endif
    const uint32_t W = 1280, H = 720;

    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "openfg_stage_b";
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    VkInstance inst = VK_NULL_HANDLE;
    check_vk(vkCreateInstance(&ici, nullptr, &inst), "vkCreateInstance");

    uint32_t nphys = 0;
    check_vk(vkEnumeratePhysicalDevices(inst, &nphys, nullptr), "vkEnumeratePhysicalDevices");
    std::vector<VkPhysicalDevice> phys_list(nphys);
    check_vk(vkEnumeratePhysicalDevices(inst, &nphys, phys_list.data()), "vkEnumeratePhysicalDevices");
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    for (auto pd : phys_list) {
        VkPhysicalDeviceProperties pp{};
        vkGetPhysicalDeviceProperties(pd, &pp);
        if (pp.vendorID == 0x1002 && pp.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
            phys = pd;
            printf("  Vulkan device: %s\n", pp.deviceName);
            break;
        }
    }
    if (!phys) throw std::runtime_error("no discrete AMD Vulkan physical device");

    uint32_t nqf = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(phys, &nqf, nullptr);
    std::vector<VkQueueFamilyProperties> qfs(nqf);
    vkGetPhysicalDeviceQueueFamilyProperties(phys, &nqf, qfs.data());
    uint32_t qfi = 0;
    for (uint32_t i = 0; i < nqf; ++i)
        if (qfs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) { qfi = i; break; }

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = qfi;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    VkDeviceCreateInfo dci_in{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci_in.queueCreateInfoCount = 1;
    dci_in.pQueueCreateInfos = &qci;

    VkDeviceCreateInfo dci_out{};
    void* setup = nullptr;
    if (OfgPrepareVkDevice(phys, VK_API_VERSION_1_3, &dci_in, &dci_out, &setup) != OFG_OK)
        throw std::runtime_error(std::string("OfgPrepareVkDevice failed: ") + OfgGetLastError(nullptr));

    VkDevice dev = VK_NULL_HANDLE;
    VkResult cr = vkCreateDevice(phys, &dci_out, nullptr, &dev);
    OfgFinishVkDevice(setup, cr == VK_SUCCESS ? dev : nullptr);
    check_vk(cr, "vkCreateDevice");

    VkQueue q = VK_NULL_HANDLE;
    vkGetDeviceQueue(dev, qfi, 0, &q);
    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex = qfi;
    VkCommandPool pool = VK_NULL_HANDLE;
    check_vk(vkCreateCommandPool(dev, &cpci, nullptr, &pool), "vkCreateCommandPool");

    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    check_vk(vkAllocateCommandBuffers(dev, &cbai, &cb), "vkAllocateCommandBuffers");

    VkPhysicalDeviceMemoryProperties memp{};
    vkGetPhysicalDeviceMemoryProperties(phys, &memp);
    auto find_mem = [&](uint32_t bits, VkMemoryPropertyFlags want) -> uint32_t {
        for (uint32_t i = 0; i < memp.memoryTypeCount; ++i)
            if ((bits & (1u << i)) && (memp.memoryTypes[i].propertyFlags & want) == want) return i;
        throw std::runtime_error("no matching Vulkan memory type");
    };

    struct VkTex {
        VkImage img = VK_NULL_HANDLE;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        OfgVkImage desc{};
    };
    auto make_tex = [&](VkFormat fmt) -> VkTex {
        VkTex t{};
        VkImageCreateInfo imci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        imci.imageType = VK_IMAGE_TYPE_2D;
        imci.format = fmt;
        imci.extent = {W, H, 1};
        imci.mipLevels = 1;
        imci.arrayLayers = 1;
        imci.samples = VK_SAMPLE_COUNT_1_BIT;
        imci.tiling = VK_IMAGE_TILING_OPTIMAL;
        imci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        imci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        check_vk(vkCreateImage(dev, &imci, nullptr, &t.img), "vkCreateImage");
        VkMemoryRequirements mr{};
        vkGetImageMemoryRequirements(dev, t.img, &mr);
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = find_mem(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        check_vk(vkAllocateMemory(dev, &mai, nullptr, &t.mem), "vkAllocateMemory");
        check_vk(vkBindImageMemory(dev, t.img, t.mem, 0), "vkBindImageMemory");
        t.desc = {uint64_t(uintptr_t(t.img)), uint32_t(fmt), W, H};
        return t;
    };

    VkTex bb = make_tex(VK_FORMAT_E5B9G9R9_UFLOAT_PACK32);
    VkTex hl = make_tex(VK_FORMAT_E5B9G9R9_UFLOAT_PACK32);
    VkTex dp = make_tex(VK_FORMAT_R32_SFLOAT);
    VkTex mv = make_tex(VK_FORMAT_R16G16_SFLOAT);
    VkTex out0 = make_tex(VK_FORMAT_E5B9G9R9_UFLOAT_PACK32);

    // Staging buffer (W*H*4 bytes)
    const VkDeviceSize stage_sz = VkDeviceSize(W) * H * 4;
    VkBuffer stage_buf = VK_NULL_HANDLE;
    VkDeviceMemory stage_mem = VK_NULL_HANDLE;
    {
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = stage_sz;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        check_vk(vkCreateBuffer(dev, &bci, nullptr, &stage_buf), "vkCreateBuffer");
        VkMemoryRequirements mr{};
        vkGetBufferMemoryRequirements(dev, stage_buf, &mr);
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = find_mem(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        check_vk(vkAllocateMemory(dev, &mai, nullptr, &stage_mem), "vkAllocateMemory(stage)");
        check_vk(vkBindBufferMemory(dev, stage_buf, stage_mem, 0), "vkBindBufferMemory");
    }
    void* stage_ptr = nullptr;
    check_vk(vkMapMemory(dev, stage_mem, 0, stage_sz, 0, &stage_ptr), "vkMapMemory");

    auto run_cb = [&](auto&& fn) {
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        check_vk(vkBeginCommandBuffer(cb, &bi), "vkBeginCommandBuffer");
        fn(cb);
        check_vk(vkEndCommandBuffer(cb), "vkEndCommandBuffer");
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cb;
        check_vk(vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE), "vkQueueSubmit");
        check_vk(vkQueueWaitIdle(q), "vkQueueWaitIdle");
    };

    auto transition_img = [](VkCommandBuffer c, VkImage img, VkImageLayout old_l, VkImageLayout new_l) {
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        b.oldLayout = old_l;
        b.newLayout = new_l;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = img;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    };

    // Initialize layouts to GENERAL
    run_cb([&](VkCommandBuffer c) {
        for (VkImage img : {bb.img, hl.img, dp.img, mv.img, out0.img})
            transition_img(c, img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    });

    auto upload_img = [&](VkImage img, const std::vector<uint8_t>& cpu) {
        memcpy(stage_ptr, cpu.data(), cpu.size());
        run_cb([&](VkCommandBuffer c) {
            VkBufferImageCopy r{};
            r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            r.imageExtent = {W, H, 1};
            vkCmdCopyBufferToImage(c, stage_buf, img, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
        });
    };

    OfgCreateInfo ci{};
    ci.size = sizeof ci;
    ci.width = W;
    ci.height = H;
    ci.format = uint32_t(VK_FORMAT_E5B9G9R9_UFLOAT_PACK32);   // VkFormat 123!
    ci.dlssg_dll = dll.c_str();
    ci.log = log_cb;
    ci.preset = OFG_PRESET_C;
    OfgVkDevice vkd{sizeof vkd, phys, dev, nullptr};

    OfgContext* ctx = nullptr;
    if (OfgCreateVk(&ci, &vkd, &ctx) != OFG_OK)
        throw std::runtime_error(std::string("OfgCreateVk(E5B9G9R9) failed: ") + OfgGetLastError(nullptr));

    std::vector<uint8_t> rgb9e5_cpu, rgba16f_cpu, dp_cpu, mv_cpu;
    float eye[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    uint32_t interp = 0;
    for (int f = 0; f < 3; ++f) {
        fill_hdr_scene(W, H, f, rgb9e5_cpu, rgba16f_cpu, dp_cpu, mv_cpu);
        upload_img(bb.img, rgb9e5_cpu);
        upload_img(hl.img, rgb9e5_cpu);
        upload_img(dp.img, dp_cpu);
        upload_img(mv.img, mv_cpu);

        OfgFrameInputs in{};
        in.size = sizeof in;
        in.depth = {&dp.desc, uint32_t(VK_IMAGE_LAYOUT_GENERAL)};
        in.motion_vectors = {&mv.desc, uint32_t(VK_IMAGE_LAYOUT_GENERAL)};
        in.hudless = {&hl.desc, uint32_t(VK_IMAGE_LAYOUT_GENERAL)};
        in.mv_scale[0] = 1.f / float(W);
        in.mv_scale[1] = 1.f / float(H);
        memcpy(in.clip_to_prev_clip, eye, 64);
        memcpy(in.prev_clip_to_clip, eye, 64);
        in.depth_inverted = 1;
        in.reset = (f == 0) ? 1u : 0u;

        OfgGenerateDesc gd{};
        gd.size = sizeof gd;
        gd.backbuffer = {&bb.desc, uint32_t(VK_IMAGE_LAYOUT_GENERAL)};
        gd.outputs[0] = {&out0.desc, uint32_t(VK_IMAGE_LAYOUT_GENERAL)};
        gd.count = 1;

        run_cb([&](VkCommandBuffer c) {
            if (OfgRecordFrameInputs(ctx, c, uint32_t(f) % OFG_SLOTS, &in) != OFG_OK)
                throw std::runtime_error(std::string("Vk OfgRecordFrameInputs: ") + OfgGetLastError(ctx));
            if (OfgRecordGenerate(ctx, c, uint32_t(f) % OFG_SLOTS, &gd, &interp) != OFG_OK)
                throw std::runtime_error(std::string("Vk OfgRecordGenerate: ") + OfgGetLastError(ctx));
        });
    }
    if (!interp) throw std::runtime_error("Vulkan E5B9G9R9 output: frame 2 not interpolated");

    // Readback out0
    run_cb([&](VkCommandBuffer c) {
        VkBufferImageCopy r{};
        r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        r.imageExtent = {W, H, 1};
        vkCmdCopyImageToBuffer(c, out0.img, VK_IMAGE_LAYOUT_GENERAL, stage_buf, 1, &r);
    });
    const auto* out_u32 = static_cast<const uint32_t*>(stage_ptr);
    size_t nonfinite = 0, hdr_bright = 0, diff_px = 0;
    double bg_err_sum = 0.0;
    size_t bg_cnt = 0;
    for (uint32_t y = 0; y < H; ++y) {
        for (uint32_t x = 0; x < W; ++x) {
            const size_t i = size_t(y) * W + x;
            uint32_t bw = 0;
            memcpy(&bw, &rgb9e5_cpu[i * 4], 4);
            float r, gr, b, br, bg, bbv;
            decode_rgb9e5_cpu(out_u32[i], r, gr, b);
            decode_rgb9e5_cpu(bw, br, bg, bbv);
            if (!std::isfinite(r) || !std::isfinite(gr) || !std::isfinite(b)) ++nonfinite;
            if (r > 1.5f) ++hdr_bright;
            if (std::fabs(r - br) > 0.25f) ++diff_px;
            if (x >= 40 && x < 160 && y >= 40 && y < 160) {
                bg_err_sum += std::fabs(r - br) + std::fabs(gr - bg) + std::fabs(b - bbv);
                ++bg_cnt;
            }
        }
    }
    const double bg_mae = bg_err_sum / double(bg_cnt * 3);
    printf("  Vulkan E5B9G9R9 output: nonfinite=%zu, hdr_bright(>1.5)=%zu, interp_diff=%zu, static_bg_MAE=%.4f\n",
           nonfinite, hdr_bright, diff_px, bg_mae);
    if (nonfinite != 0 || hdr_bright < 5000 || diff_px < 1000 || bg_mae > 0.05)
        throw std::runtime_error("Vulkan E5B9G9R9 output validation failed");

    OfgDestroyNow(ctx);
    vkUnmapMemory(dev, stage_mem);
    vkDestroyBuffer(dev, stage_buf, nullptr);
    vkFreeMemory(dev, stage_mem, nullptr);
    for (VkTex* t : {&out0, &mv, &dp, &hl, &bb}) {
        vkDestroyImage(dev, t->img, nullptr);
        vkFreeMemory(dev, t->mem, nullptr);
    }
    vkDestroyCommandPool(dev, pool, nullptr);
    vkDestroyDevice(dev, nullptr);
    vkDestroyInstance(inst, nullptr);
    printf("[PASS_FIXTURE] Vulkan VK_FORMAT_E5B9G9R9_UFLOAT_PACK32 output verified\n");
}

}  // namespace

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);
    if (argc < 3) {
        fprintf(stderr, "usage: test_openfg_stage_b <nvngx_dlssg.dll> <cache_dir>\n");
        return 2;
    }
    try {
        const std::string ds = argv[1], cs = argv[2];
        const std::wstring dll(ds.begin(), ds.end()), cache_dir(cs.begin(), cs.end());
        D3dHarness g;
        g.init();
        run_d3d12_r9g9b9e5_input_test(g, dll, cache_dir);
        run_d3d12_r9g9b9e5_output_and_cache_test(g, dll, cache_dir);
        run_vulkan_r9g9b9e5_output_test(dll);
        printf("\n=== STAGE_B_ALL_PASS ===\n");
        return 0;
    } catch (const std::exception& e) {
        fprintf(stderr, "STAGE_B_FAIL: %s\n", e.what());
        return 1;
    }
}
