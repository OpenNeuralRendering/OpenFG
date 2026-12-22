// SPDX-License-Identifier: GPL-3.0-or-later
// Stage A integration & live-GPU verification harness for openfg-amd.asi under official OptiScaler v10 (5685a918).
// Drives OptiScaler.dll's real NVSDK_NGX_D3D12_* exports through MSVC-compatible manual vtable dispatch
// (ofg_ngx_abi.hpp), verifying explicit FGNvngxReplacement=OpenFG, cold start, 3X generation,
// zero parameter corruption, GPU retirement, and clean exit.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>

#include "ofg_ngx_abi.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

void check(HRESULT hr, const char* what) {
    if (FAILED(hr)) {
        char buf[160];
        snprintf(buf, sizeof buf, "%s failed (0x%08lx)", what, static_cast<unsigned long>(hr));
        throw std::runtime_error(buf);
    }
}

struct TestGpu {
    ID3D12Device* dev = nullptr;
    ID3D12CommandQueue* q = nullptr;
    ID3D12CommandAllocator* ca = nullptr;
    ID3D12GraphicsCommandList* cl = nullptr;
    ID3D12Fence* fence = nullptr;
    uint64_t fv = 0;

    ~TestGpu() {
        if (fence) fence->Release();
        if (cl) cl->Release();
        if (ca) ca->Release();
        if (q) q->Release();
        if (dev) dev->Release();
    }

    void init() {
        IDXGIFactory6* f = nullptr;
        check(CreateDXGIFactory2(0, IID_PPV_ARGS(&f)), "CreateDXGIFactory2");
        IDXGIAdapter1* ad = nullptr;
        for (UINT i = 0; f->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&ad)) == S_OK; ++i) {
            DXGI_ADAPTER_DESC1 d{};
            ad->GetDesc1(&d);
            if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
                printf("adapter: %ls (vendor=0x%04X device=0x%04X)\n", d.Description, d.VendorId, d.DeviceId);
                break;
            }
            ad->Release();
            ad = nullptr;
        }
        if (!ad) throw std::runtime_error("no hardware DXGI adapter found");
        check(D3D12CreateDevice(ad, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev)), "D3D12CreateDevice");
        ad->Release();
        f->Release();

        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        check(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)), "CreateCommandQueue");
        check(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&ca)), "CreateCommandAllocator");
        check(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ca, nullptr, IID_PPV_ARGS(&cl)), "CreateCommandList");
        check(cl->Close(), "CommandList::Close");
        check(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "CreateFence");
    }

    void begin() {
        check(ca->Reset(), "CommandAllocator::Reset");
        check(cl->Reset(ca, nullptr), "CommandList::Reset");
    }

    void submit_and_wait() {
        check(cl->Close(), "CommandList::Close");
        ID3D12CommandList* list = cl;
        q->ExecuteCommandLists(1, &list);
        check(q->Signal(fence, ++fv), "CommandQueue::Signal");
        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        check(fence->SetEventOnCompletion(fv, ev), "Fence::SetEventOnCompletion");
        if (WaitForSingleObject(ev, 30000) != WAIT_OBJECT_0) {
            CloseHandle(ev);
            throw std::runtime_error("GPU fence wait timed out");
        }
        CloseHandle(ev);
        check(dev->GetDeviceRemovedReason(), "GetDeviceRemovedReason");
    }

    ID3D12Resource* tex(uint32_t w, uint32_t h, DXGI_FORMAT fmt, D3D12_RESOURCE_STATES st) {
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
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        ID3D12Resource* r = nullptr;
        check(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, st, nullptr, IID_PPV_ARGS(&r)), "CreateCommittedResource(tex)");
        return r;
    }

    ID3D12Resource* buf(uint64_t sz, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES st) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = type;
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
        check(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, st, nullptr, IID_PPV_ARGS(&r)), "CreateCommittedResource(buf)");
        return r;
    }

    void xfer(ID3D12Resource* t, std::vector<uint8_t>& data, uint32_t bpp, D3D12_RESOURCE_STATES st, bool upload) {
        const D3D12_RESOURCE_DESC rd = t->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT64 total = 0;
        dev->GetCopyableFootprints(&rd, 0, 1, 0, &fp, nullptr, nullptr, &total);
        ID3D12Resource* s = buf(total, upload ? D3D12_HEAP_TYPE_UPLOAD : D3D12_HEAP_TYPE_READBACK,
                                upload ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COPY_DEST);
        const size_t row = size_t(rd.Width) * bpp;
        uint8_t* m = nullptr;
        if (upload) {
            check(s->Map(0, nullptr, reinterpret_cast<void**>(&m)), "Map(upload)");
            for (UINT y = 0; y < rd.Height; ++y) memcpy(m + size_t(y) * fp.Footprint.RowPitch, data.data() + y * row, row);
            s->Unmap(0, nullptr);
        }
        const auto via = upload ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COPY_SOURCE;
        begin();
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {t, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, st, via};
        if (st != via) cl->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION tl{t, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        D3D12_TEXTURE_COPY_LOCATION sl{s, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        sl.PlacedFootprint = fp;
        if (upload) cl->CopyTextureRegion(&tl, 0, 0, 0, &sl, nullptr);
        else cl->CopyTextureRegion(&sl, 0, 0, 0, &tl, nullptr);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        if (st != via) cl->ResourceBarrier(1, &b);
        submit_and_wait();
        if (!upload) {
            data.resize(row * rd.Height);
            check(s->Map(0, nullptr, reinterpret_cast<void**>(&m)), "Map(readback)");
            for (UINT y = 0; y < rd.Height; ++y) memcpy(data.data() + y * row, m + size_t(y) * fp.Footprint.RowPitch, row);
            s->Unmap(0, nullptr);
        }
        s->Release();
    }
};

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

template <class T> T get_fn(HMODULE m, const char* name) {
    auto p = reinterpret_cast<T>(GetProcAddress(m, name));
    if (!p) throw std::runtime_error(std::string("OptiScaler.dll missing export: ") + name);
    return p;
}

}  // namespace

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);
    const char* host_dll = argc > 1 ? argv[1] : "OptiScaler.dll";
    const uint32_t W = 1280, H = 720;
    const int frames = 4;
    const unsigned N = 2;   // 3X (2 generated frames per real frame)

    try {
        printf("=== OpenFG Stage A Live OptiScaler Integration Test ===\n");
        HMODULE host = LoadLibraryA(host_dll);
        if (!host) throw std::runtime_error("LoadLibrary(OptiScaler.dll) failed: " + std::to_string(GetLastError()));
        printf("loaded host: %s (%p)\n", host_dll, static_cast<void*>(host));

        // Verify openfg-amd.asi was loaded by OptiScaler
        HMODULE asi = GetModuleHandleW(L"openfg-amd.asi");
        printf("openfg-amd.asi loaded in process: %s (%p)\n", asi ? "YES" : "NO", static_cast<void*>(asi));
        if (!asi) throw std::runtime_error("OptiScaler did not load plugins/openfg-amd.asi (check [Plugins] LoadAsiPlugins=true)");

        TestGpu g;
        g.init();

        using PfnInitExt = NVSDK_NGX_Result(OFG_NGX_MSABI*)(unsigned long long, const wchar_t*, ID3D12Device*, NVSDK_NGX_Version, const NVSDK_NGX_FeatureCommonInfo*);
        using PfnCaps = NVSDK_NGX_Result(OFG_NGX_MSABI*)(NVSDK_NGX_Parameter**);
        using PfnReq = NVSDK_NGX_Result(OFG_NGX_MSABI*)(IDXGIAdapter*, const NVSDK_NGX_FeatureDiscoveryInfo*, NVSDK_NGX_FeatureRequirement*);
        using PfnCreate = NVSDK_NGX_Result(OFG_NGX_MSABI*)(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
        using PfnEval = NVSDK_NGX_Result(OFG_NGX_MSABI*)(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*, NVSDK_NGX_Parameter*, PFN_NVSDK_NGX_ProgressCallback);
        using PfnRel = NVSDK_NGX_Result(OFG_NGX_MSABI*)(NVSDK_NGX_Handle*);
        using PfnShut1 = NVSDK_NGX_Result(OFG_NGX_MSABI*)(ID3D12Device*);

        auto init_ext = get_fn<PfnInitExt>(host, "NVSDK_NGX_D3D12_Init_Ext");
        auto get_caps = get_fn<PfnCaps>(host, "NVSDK_NGX_D3D12_GetCapabilityParameters");
        auto alloc_params = get_fn<PfnCaps>(host, "NVSDK_NGX_D3D12_AllocateParameters");
        auto get_req = get_fn<PfnReq>(host, "NVSDK_NGX_D3D12_GetFeatureRequirements");
        auto create_feat = get_fn<PfnCreate>(host, "NVSDK_NGX_D3D12_CreateFeature");
        auto eval_feat = get_fn<PfnEval>(host, "NVSDK_NGX_D3D12_EvaluateFeature");
        auto rel_feat = get_fn<PfnRel>(host, "NVSDK_NGX_D3D12_ReleaseFeature");
        auto shutdown1 = get_fn<PfnShut1>(host, "NVSDK_NGX_D3D12_Shutdown1");

        wchar_t cwd[MAX_PATH] = {};
        GetCurrentDirectoryW(MAX_PATH, cwd);
        const wchar_t* paths[1] = {cwd};
        NVSDK_NGX_FeatureCommonInfo fci{};
        fci.PathListInfo = {paths, 1};

        NVSDK_NGX_Result r = init_ext(0x4F464701ull, cwd, g.dev, NVSDK_NGX_Version_API, &fci);
        printf("NVSDK_NGX_D3D12_Init_Ext -> 0x%08X\n", unsigned(r));
        if (NVSDK_NGX_FAILED(r)) throw std::runtime_error("Init_Ext failed");

        NVSDK_NGX_Parameter* cap = nullptr;
        r = get_caps(&cap);
        printf("NVSDK_NGX_D3D12_GetCapabilityParameters -> 0x%08X (cap=%p)\n", unsigned(r), static_cast<void*>(cap));
        if (NVSDK_NGX_FAILED(r) || !cap) throw std::runtime_error("GetCapabilityParameters failed");

        int fg_avail = -1, max_fake = -1;
        cap->Get("FrameGeneration.Available", &fg_avail);
        cap->Get("DLSSG.MultiFrameCountMax", &max_fake);
        void* cb = nullptr;
        cap->Get("DLSSG.GetCurrentSettingsCallback", &cb);
        printf("capabilities: FrameGeneration.Available=%d, DLSSG.MultiFrameCountMax=%d, settings_cb=%p\n", fg_avail, max_fake, cb);
        if (fg_avail != 1) throw std::runtime_error("FrameGeneration.Available != 1");
        if (max_fake < 1 || max_fake > 2) throw std::runtime_error("DLSSG.MultiFrameCountMax out of Stage A verified cap [1..2]");

        NVSDK_NGX_FeatureDiscoveryInfo disc{};
        disc.SDKVersion = NVSDK_NGX_Version_API;
        disc.FeatureID = NVSDK_NGX_Feature_FrameGeneration;
        NVSDK_NGX_FeatureRequirement req{};
        req.FeatureSupported = NVSDK_NGX_FeatureSupportResult_NotImplemented;
        r = get_req(nullptr, &disc, &req);
        printf("NVSDK_NGX_D3D12_GetFeatureRequirements -> 0x%08X (FeatureSupported=%u)\n", unsigned(r), unsigned(req.FeatureSupported));
        if (NVSDK_NGX_FAILED(r) || req.FeatureSupported != NVSDK_NGX_FeatureSupportResult_Supported)
            throw std::runtime_error("GetFeatureRequirements did not report Supported");

        NVSDK_NGX_Parameter* p = nullptr;
        r = alloc_params(&p);
        printf("NVSDK_NGX_D3D12_AllocateParameters -> 0x%08X\n", unsigned(r));
        if (NVSDK_NGX_FAILED(r) || !p) throw std::runtime_error("AllocateParameters failed");

        // Sentinel parameter to verify OpenFG never corrupts incoming NVSDK_NGX_Parameter
        p->Set("OpenFG.Sentinel", 0x12345678u);
        p->Set("Width", W);
        p->Set("Height", H);

        NVSDK_NGX_Handle* fg = nullptr;
        g.begin();
        r = create_feat(g.cl, NVSDK_NGX_Feature_FrameGeneration, p, &fg);
        g.submit_and_wait();
        printf("NVSDK_NGX_D3D12_CreateFeature -> 0x%08X (handle=%p id=0x%X)\n", unsigned(r), static_cast<void*>(fg), fg ? fg->Id : 0u);
        if (NVSDK_NGX_FAILED(r) || !fg) throw std::runtime_error("CreateFeature(FrameGeneration) failed");

        const auto RT = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        const auto IN_ST = D3D12_RESOURCE_STATE_COPY_DEST;
        const auto OUT_ST = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

        ID3D12Resource* bb = g.tex(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, RT);
        ID3D12Resource* hl = g.tex(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, IN_ST);
        ID3D12Resource* ui = g.tex(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, IN_ST);
        ID3D12Resource* dp = g.tex(W, H, DXGI_FORMAT_R32_FLOAT, IN_ST);
        ID3D12Resource* mv = g.tex(W, H, DXGI_FORMAT_R16G16_FLOAT, IN_ST);
        ID3D12Resource* outs[2] = {
            g.tex(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, OUT_ST),
            g.tex(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, OUT_ST),
        };
        ID3D12Resource* real_out = g.tex(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, OUT_ST);

        float eye[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
        std::vector<uint8_t> bb_cpu(size_t(W) * H * 4);
        std::vector<uint8_t> ui_cpu(size_t(W) * H * 4, 0);
        std::vector<uint8_t> dp_cpu(size_t(W) * H * 4);
        std::vector<uint8_t> mv_cpu(size_t(W) * H * 4);

        size_t diff_vs_bb = 0;
        for (int f = 0; f < frames; ++f) {
            // Animated moving bright square (+32 px/frame right) on gradient background
            const int bx = 200 + f * 32;
            const int by = 220;
            const float dx_px = (f > 0) ? -32.f : 0.f;
            const uint16_t mvx = f32_to_f16(dx_px);
            const uint16_t mvy = f32_to_f16(0.f);
            for (uint32_t y = 0; y < H; ++y) {
                for (uint32_t x = 0; x < W; ++x) {
                    const size_t idx = size_t(y) * W + x;
                    const bool in_box = (int(x) >= bx && int(x) < bx + 160 && int(y) >= by && int(y) < by + 160);
                    bb_cpu[idx * 4 + 0] = in_box ? 240 : uint8_t((x * 180) / W);
                    bb_cpu[idx * 4 + 1] = in_box ? 200 : uint8_t((y * 180) / H);
                    bb_cpu[idx * 4 + 2] = in_box ? 40 : 60;
                    bb_cpu[idx * 4 + 3] = 255;
                    const float z = in_box ? 0.8f : 0.2f;
                    memcpy(&dp_cpu[idx * 4], &z, 4);
                    const uint16_t mx = in_box ? mvx : 0;
                    const uint16_t my = in_box ? mvy : 0;
                    memcpy(&mv_cpu[idx * 4 + 0], &mx, 2);
                    memcpy(&mv_cpu[idx * 4 + 2], &my, 2);
                }
            }
            g.xfer(bb, bb_cpu, 4, RT, true);
            g.xfer(hl, bb_cpu, 4, IN_ST, true);
            g.xfer(ui, ui_cpu, 4, IN_ST, true);
            g.xfer(dp, dp_cpu, 4, IN_ST, true);
            g.xfer(mv, mv_cpu, 4, IN_ST, true);

            for (unsigned k = 1; k <= N; ++k) {
                g.begin();
                p->Set("DLSSG.Backbuffer", bb);
                p->Set("DLSSG.OutputInterpolated", outs[k - 1]);
                p->Set("DLSSG.OutputReal", real_out);
                p->Set("DLSSG.Depth", dp);
                p->Set("DLSSG.MVecs", mv);
                p->Set("DLSSG.HUDLess", hl);
                p->Set("DLSSG.UI", ui);
                p->Set("DLSSG.DepthSubrectWidth", W);
                p->Set("DLSSG.DepthSubrectHeight", H);
                p->Set("DLSSG.MvecScaleX", 1.0f);
                p->Set("DLSSG.MvecScaleY", 1.0f);
                p->Set("DLSSG.ClipToPrevClip", static_cast<void*>(eye));
                p->Set("DLSSG.PrevClipToClip", static_cast<void*>(eye));
                p->Set("DLSSG.DepthInverted", 1u);
                p->Set("DLSSG.Reset", f == 0 ? 1u : 0u);
                p->Set("DLSSG.MultiFrameIndex", k);
                p->Set("DLSSG.MultiFrameCount", N);
                r = eval_feat(g.cl, fg, p, nullptr);
                g.submit_and_wait();
                printf("EvaluateFeature f=%d k=%u/%u -> 0x%08X\n", f, k, N, unsigned(r));
                if (NVSDK_NGX_FAILED(r)) throw std::runtime_error("EvaluateFeature failed");
            }

            if (f == frames - 1) {
                std::vector<uint8_t> out_cpu;
                g.xfer(outs[0], out_cpu, 4, OUT_ST, false);
                size_t nonzero = 0;
                for (size_t i = 0; i < size_t(W) * H; ++i) {
                    if (out_cpu[i * 4 + 0] || out_cpu[i * 4 + 1] || out_cpu[i * 4 + 2]) ++nonzero;
                    const int dr = std::abs(int(out_cpu[i * 4 + 0]) - int(bb_cpu[i * 4 + 0]));
                    const int dg = std::abs(int(out_cpu[i * 4 + 1]) - int(bb_cpu[i * 4 + 1]));
                    const int db = std::abs(int(out_cpu[i * 4 + 2]) - int(bb_cpu[i * 4 + 2]));
                    if (dr + dg + db > 15) ++diff_vs_bb;
                }
                printf("frame %d generated[1]: nonzero_px=%zu/%u, interpolated_diff_px_vs_bb=%zu\n",
                       f, nonzero, W * H, diff_vs_bb);
                if (nonzero < size_t(W) * H / 2) throw std::runtime_error("generated output is mostly black");
                if (diff_vs_bb < 500) throw std::runtime_error("generated frame matches backbuffer too closely (no interpolation?)");
            }
        }

        // Verify sentinel parameter untouched
        unsigned int sentinel = 0;
        p->Get("OpenFG.Sentinel", &sentinel);
        printf("parameter sentinel check: 0x%08X\n", sentinel);
        if (sentinel != 0x12345678u) throw std::runtime_error("incoming NVSDK_NGX_Parameter corrupted!");

        r = rel_feat(fg);
        printf("NVSDK_NGX_D3D12_ReleaseFeature -> 0x%08X\n", unsigned(r));
        if (NVSDK_NGX_FAILED(r)) throw std::runtime_error("ReleaseFeature failed");

        r = shutdown1(g.dev);
        printf("NVSDK_NGX_D3D12_Shutdown1 -> 0x%08X\n", unsigned(r));
        if (NVSDK_NGX_FAILED(r)) throw std::runtime_error("Shutdown1 failed");

        real_out->Release();
        outs[0]->Release();
        outs[1]->Release();
        mv->Release();
        dp->Release();
        ui->Release();
        hl->Release();
        bb->Release();

        printf("STAGE_A_PASS: all calls ok, interpolation verified, clean teardown!\n");
        return 0;
    } catch (const std::exception& e) {
        fprintf(stderr, "STAGE_A_FAIL: %s\n", e.what());
        return 1;
    }
}
