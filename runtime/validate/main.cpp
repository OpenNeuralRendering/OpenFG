// SPDX-License-Identifier: GPL-3.0-or-later
// ofg_rt_validate: drives OpenFgRuntime.dll on a D3D12 device of its own with the kit's raw frames, as a host would
// (textures in the game's formats, one list per real frame: frame inputs, then generate), and writes the generated
// frames. tools/fg_rt.py prepares the matrices and compares.
//   ofg_rt_validate <scene dir> <M dir> <out dir> <dlssg.dll> <shader dir> <cache dir> <frames> <mult> [save frames,...] [--loop N]
//   ofg_rt_validate --init W H <dlssg.dll> <shader dir> <cache dir>      (create only: builds missing DL1Net / DL2Net kernels)
// OFG_VAL_PRESET=A: preset A. OFG_VAL_KEEP: OfgFrameInputs.keep (and OfgCreateInfo.inputs_keep). OFG_VAL_LATE=bits: .late (and .inputs_late). OFG_VAL_NGX: the states
// of the DLSS-FG hosts (backbuffer readable, inputs COPY_DEST). OFG_VAL_TEX=typeless|srgb|nouav: the textures typeless, sRGB
// (colours, no UAV), or the outputs without the UAV flag.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <dxgi1_6.h>

#include "openfg_api.h"
#include "seq.hpp"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

static void check(HRESULT hr, const char* w) {
    if (FAILED(hr)) {
        char b[128];
        snprintf(b, sizeof b, "%s failed 0x%08lx", w, (unsigned long)hr);
        throw std::runtime_error(b);
    }
}

// CPU time of the runtime's record calls in the current frame (a host's thread, its list open meanwhile)
static double g_rec_ms = 0;
template <class F> static OfgResult timed(F&& f) {
    const auto t = std::chrono::steady_clock::now();
    const OfgResult r = f();
    g_rec_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
    return r;
}

struct Host {
    ID3D12Device* dev = nullptr;
    ID3D12CommandQueue* q = nullptr;
    ID3D12CommandAllocator* ca = nullptr;
    ID3D12GraphicsCommandList* cl = nullptr;
    ID3D12Fence* fence = nullptr;
    uint64_t fv = 0;
    // pipe: two lists in flight (timing loop only, OFG_VAL_PIPE): the GPU does not wait on the CPU between frames
    bool pipe = false;
    ID3D12CommandAllocator* ca2[2] = {};
    ID3D12GraphicsCommandList *cl2[2] = {}, *cl0 = nullptr;
    void wait(uint64_t v) {
        if (fence->GetCompletedValue() >= v) return;
        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        fence->SetEventOnCompletion(v, ev);
        WaitForSingleObject(ev, 30000);
        CloseHandle(ev);
    }
    void set_pipe(bool on) {
        if (on && !ca2[0])
            for (int i = 0; i < 2; ++i) {
                check(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&ca2[i])), "alloc");
                check(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ca2[i], nullptr, IID_PPV_ARGS(&cl2[i])), "list");
                cl2[i]->Close();
            }
        if (!on) wait(fv);
        pipe = on;
    }
    void init() {
        IDXGIFactory6* f = nullptr;
        check(CreateDXGIFactory2(0, IID_PPV_ARGS(&f)), "CreateDXGIFactory2");
        IDXGIAdapter1* ad = nullptr;
        for (UINT i = 0; f->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&ad)) == S_OK; ++i) {
            DXGI_ADAPTER_DESC1 d;
            ad->GetDesc1(&d);
            if (d.VendorId == 0x1002) break;
            ad->Release(), ad = nullptr;
        }
        if (!ad) throw std::runtime_error("no AMD adapter");
        debug_layer();
        check(D3D12CreateDevice(ad, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev)), "D3D12CreateDevice");
        debug_messages();
        ad->Release(), f->Release();
        D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
        check(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)), "queue");
        check(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&ca)), "alloc");
        check(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ca, nullptr, IID_PPV_ARGS(&cl)), "list");
        cl->Close();
        check(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "fence");
    }
    // OFG_VAL_D3D12_DEBUG=1: D3D12 debug layer, 2: also GPU-based validation. Every message is counted by text (stdout
    // at exit, `d3d12 debug:` lines); OFG_VAL_D3D12_DENY=id,id,... drops those ids (docs/D3D12-DEBUG.md).
    int dbg = 0;
    DWORD dbg_cookie = 0;
    ID3D12InfoQueue1* iq = nullptr;
    std::map<std::string, int> dbg_msgs;
    std::mutex dbg_m;
    void debug_layer() {
        if (const char* e = getenv("OFG_VAL_D3D12_DEBUG")) dbg = atoi(e);
        if (!dbg) return;
        ID3D12Debug1* d = nullptr;
        check(D3D12GetDebugInterface(IID_PPV_ARGS(&d)), "D3D12GetDebugInterface");
        d->EnableDebugLayer();
        if (dbg >= 2) d->SetEnableGPUBasedValidation(TRUE);
        d->Release();
    }
    void debug_messages() {
        if (!dbg) return;
        check(dev->QueryInterface(IID_PPV_ARGS(&iq)), "ID3D12InfoQueue1");
        std::vector<D3D12_MESSAGE_ID> deny;
        for (const char* p = getenv("OFG_VAL_D3D12_DENY"); p && *p; p = strchr(p, ',') ? strchr(p, ',') + 1 : nullptr)
            deny.push_back(D3D12_MESSAGE_ID(atoi(p)));
        if (!deny.empty()) {
            D3D12_INFO_QUEUE_FILTER flt{};
            flt.DenyList.NumIDs = UINT(deny.size());
            flt.DenyList.pIDList = deny.data();
            check(iq->PushStorageFilter(&flt), "PushStorageFilter");
        }
        auto cb = [](D3D12_MESSAGE_CATEGORY, D3D12_MESSAGE_SEVERITY sev, D3D12_MESSAGE_ID id, LPCSTR text, void* ctx) {
            auto* h = static_cast<Host*>(ctx);
            std::lock_guard<std::mutex> l(h->dbg_m);
            if (getenv("OFG_VAL_D3D12_ECHO")) fprintf(stderr, "d3d12 msg %d: %.90s\n", int(id), text);
            ++h->dbg_msgs["sev " + std::to_string(int(sev)) + " id " + std::to_string(int(id)) + ": " + text];
        };
        check(iq->RegisterMessageCallback(cb, D3D12_MESSAGE_CALLBACK_FLAG_NONE, this, &dbg_cookie), "RegisterMessageCallback");
    }
    void debug_report() {
        if (!iq) return;
        iq->UnregisterMessageCallback(dbg_cookie);   // it writes into this Host
        std::lock_guard<std::mutex> l(dbg_m);
        int n = 0;
        for (auto& [t, c] : dbg_msgs) printf("d3d12 debug: %dx %s\n", c, t.c_str()), n += c;
        printf("d3d12 debug: %d messages\n", n);
    }
    void begin() {
        if (pipe) {   // list i was last submitted as fence value fv - 1: wait for that one only
            const int i = int(fv % 2);
            if (fv >= 2) wait(fv - 1);
            if (!cl0) cl0 = cl;
            cl = cl2[i];
            check(ca2[i]->Reset(), "alloc reset");
            check(cl->Reset(ca2[i], nullptr), "list reset");
            stamp(0);
            return;
        }
        if (cl0) cl = cl0, cl0 = nullptr;
        check(ca->Reset(), "alloc reset");
        check(cl->Reset(ca, nullptr), "list reset");
    }
    void submit() {
        if (pipe) stamp(1), ++lists;
        check(cl->Close(), "close");
        ID3D12CommandList* l = cl;
        q->ExecuteCommandLists(1, &l);
        q->Signal(fence, ++fv);
        if (pipe) return;
        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        fence->SetEventOnCompletion(fv, ev);
        WaitForSingleObject(ev, 30000);
        CloseHandle(ev);
        check(dev->GetDeviceRemovedReason(), "device removed");
    }
    // GPU time of every list between begin() and submit() (timing loop): two timestamps a list
    ID3D12QueryHeap* qh = nullptr;
    uint32_t lists = 0;
    static constexpr uint32_t kLists = 4096;
    void stamp(uint32_t end) {
        if (qh && lists < kLists) cl->EndQuery(qh, D3D12_QUERY_TYPE_TIMESTAMP, lists * 2 + end);
    }
    void time_lists() {
        D3D12_QUERY_HEAP_DESC d{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, kLists * 2};
        check(dev->CreateQueryHeap(&d, IID_PPV_ARGS(&qh)), "query heap");
    }
    double lists_ms() {   // the mean over the last half
        const uint32_t n = lists;
        ID3D12Resource* rb = buf(uint64_t(n) * 16, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        ID3D12QueryHeap* q0 = qh;
        qh = nullptr;
        begin();
        cl->ResolveQueryData(q0, D3D12_QUERY_TYPE_TIMESTAMP, 0, n * 2, rb, 0);
        submit();
        UINT64 f = 1, *t = nullptr;
        q->GetTimestampFrequency(&f);
        rb->Map(0, nullptr, (void**)&t);
        double s = 0;
        for (uint32_t i = n / 2; i < n; ++i) s += double(t[i * 2 + 1] - t[i * 2]);
        rb->Unmap(0, nullptr);
        rb->Release(), q0->Release();
        return s * 1000.0 / double(f) / double(n - n / 2);
    }
    bool no_uav = false;
    ID3D12Resource* tex(uint32_t w, uint32_t h, DXGI_FORMAT f, D3D12_RESOURCE_STATES st) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC rd{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, w, h, 1, 1, f, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
                               no_uav || f == DXGI_FORMAT_R9G9B9E5_SHAREDEXP || f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ? D3D12_RESOURCE_FLAG_NONE : D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        ID3D12Resource* r = nullptr;
        check(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, st, nullptr, IID_PPV_ARGS(&r)), "texture");
        return r;
    }
    ID3D12Resource* buf(uint64_t size, D3D12_HEAP_TYPE t, D3D12_RESOURCE_STATES st) {
        D3D12_HEAP_PROPERTIES hp{t};
        D3D12_RESOURCE_DESC rd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, size, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                               D3D12_RESOURCE_FLAG_NONE};
        ID3D12Resource* r = nullptr;
        check(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, st, nullptr, IID_PPV_ARGS(&r)), "buffer");
        return r;
    }
    // raw rows (w * bpp, tight) -> texture (state `st` before and after)
    void upload(ID3D12Resource* t, const std::vector<char>& data, uint32_t bpp, D3D12_RESOURCE_STATES st) {
        D3D12_RESOURCE_DESC rd = t->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
        UINT64 total = 0;
        dev->GetCopyableFootprints(&rd, 0, 1, 0, &fp, nullptr, nullptr, &total);
        ID3D12Resource* up = buf(total, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        char* m = nullptr;
        up->Map(0, nullptr, (void**)&m);
        const size_t row = size_t(rd.Width) * bpp;
        for (UINT y = 0; y < rd.Height; ++y) memcpy(m + size_t(y) * fp.Footprint.RowPitch, data.data() + y * row, row);
        up->Unmap(0, nullptr);
        begin();
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {t, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, st, D3D12_RESOURCE_STATE_COPY_DEST};
        if (st != D3D12_RESOURCE_STATE_COPY_DEST) cl->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION to{t, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}}, from{up, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        from.PlacedFootprint = fp;
        cl->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        if (st != D3D12_RESOURCE_STATE_COPY_DEST) cl->ResourceBarrier(1, &b);
        submit();
        up->Release();
    }
    std::vector<char> download(ID3D12Resource* t, uint32_t bpp, D3D12_RESOURCE_STATES st) {
        D3D12_RESOURCE_DESC rd = t->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
        UINT64 total = 0;
        dev->GetCopyableFootprints(&rd, 0, 1, 0, &fp, nullptr, nullptr, &total);
        ID3D12Resource* rb = buf(total, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        begin();
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {t, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, st, D3D12_RESOURCE_STATE_COPY_SOURCE};
        cl->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION from{t, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}}, to{rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        to.PlacedFootprint = fp;
        cl->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        cl->ResourceBarrier(1, &b);
        submit();
        std::vector<char> out(size_t(rd.Width) * rd.Height * bpp);
        char* m = nullptr;
        rb->Map(0, nullptr, (void**)&m);
        for (UINT y = 0; y < rd.Height; ++y) memcpy(out.data() + size_t(y) * rd.Width * bpp, m + size_t(y) * fp.Footprint.RowPitch, size_t(rd.Width) * bpp);
        rb->Unmap(0, nullptr);
        rb->Release();
        return out;
    }
};

static std::wstring w(const std::string& s) { return std::filesystem::path(std::u8string(s.begin(), s.end())).wstring(); }
static std::vector<char> rd(const std::string& p) {
    std::ifstream f(w(p), std::ios::binary);
    if (!f) throw std::runtime_error("cannot open " + p);
    return std::vector<char>((std::istreambuf_iterator<char>(f)), {});
}
extern "C" __declspec(dllimport) OfgResult OfgDebugDownload(OfgContext* ctx, const char* name, void* dst, uint64_t* size);

static void logfn(int lvl, const char* m) { fprintf(stderr, "[ofg %d] %s\n", lvl, m); }
static uint32_t preset() {
    const char* p = getenv("OFG_VAL_PRESET");
    return p && *p == 'A' ? OFG_PRESET_A : OFG_PRESET_C;
}

static int run(int argc, char** argv) {
    try {
        Host h;
        h.init();
        if (argc >= 7 && !strcmp(argv[1], "--init")) {
            std::wstring dll = w(argv[4]), sd = w(argv[5]), cd = w(argv[6]);
            OfgCreateInfo ci{sizeof ci, h.dev, uint32_t(atoi(argv[2])), uint32_t(atoi(argv[3])), DXGI_FORMAT_R8G8B8A8_UNORM, dll.c_str(), sd.c_str(), cd.c_str(), logfn, preset()};
            OfgContext* ctx = nullptr;
            OfgResult r = OfgCreate(&ci, &ctx);
            printf("create %ux%u: %d %s\n", ci.width, ci.height, int(r), r ? OfgGetLastError(nullptr) : "");
            OfgDestroy(ctx);
            h.debug_report();
            return r ? 1 : 0;
        }
        if (argc < 9) {
            fprintf(stderr, "usage: see main.cpp\n");
            return 2;
        }
        std::string scene = argv[1], mdir = argv[2], odir = argv[3];
        std::wstring dll = w(argv[4]), sd = w(argv[5]), cd = w(argv[6]);
        int frames = atoi(argv[7]), mult = atoi(argv[8]);
        std::set<int> save;
        int loop = 0, dump = -1;
        for (int i = 9; i < argc; ++i) {
            if (!strcmp(argv[i], "--loop") && i + 1 < argc) loop = atoi(argv[++i]);
            else if (!strcmp(argv[i], "--dump") && i + 1 < argc) dump = atoi(argv[++i]);
            else {
                std::stringstream ss(argv[i]);
                for (std::string t; std::getline(ss, t, ',');) save.insert(atoi(t.c_str()));
            }
        }
        uint32_t W = 1920, H = 1080;
        if (const char* sz = getenv("OFG_VAL_SIZE")) sscanf(sz, "%ux%u", &W, &H);   // a center crop of the kit (tools/fg_rt.py crop)
        uint32_t RW = W, RH = H;   // depth / MVs (render size)
        if (const char* sz = getenv("OFG_VAL_RSIZE")) sscanf(sz, "%ux%u", &RW, &RH);
        // OFG_VAL_SRC=WxH: the raw files are this size, resampled (nearest) to the textures; MVs keep their units (mv_scale
        // follows): other sizes from one scene (test kits)
        uint32_t SW = 0, SH = 0;
        if (const char* sz = getenv("OFG_VAL_SRC")) sscanf(sz, "%ux%u", &SW, &SH);
        auto ld = [&](const std::string& p, uint32_t bpp, uint32_t w, uint32_t hh) {
            std::vector<char> v = rd(p);
            if (!SW || (SW == w && SH == hh)) return v;
            if (v.size() < size_t(SW) * SH * bpp) throw std::runtime_error("OFG_VAL_SRC: " + p + " too small");
            std::vector<char> o(size_t(w) * hh * bpp);
            for (uint32_t y = 0; y < hh; ++y)
                for (uint32_t x = 0; x < w; ++x)
                    memcpy(&o[(size_t(y) * w + x) * bpp], &v[(size_t(uint64_t(y) * SH / hh) * SW + uint64_t(x) * SW / w) * bpp], bpp);
            return o;
        };
        const int N = mult - 1;
        // backbuffer / HUD-less / outputs format (tools/fg_rt.py hdr): raw files already in it
        DXGI_FORMAT cf = DXGI_FORMAT_R8G8B8A8_UNORM;
        uint32_t cb = 4;
        if (const char* f = getenv("OFG_VAL_FMT")) {
            if (!strcmp(f, "rgba16f")) cf = DXGI_FORMAT_R16G16B16A16_FLOAT, cb = 8;
            else if (!strcmp(f, "rgb10a2")) cf = DXGI_FORMAT_R10G10B10A2_UNORM;
            else if (!strcmp(f, "rgb9e5")) cf = DXGI_FORMAT_R9G9B9E5_SHAREDEXP;   // no UAV: the outputs are copy destinations only
            else if (!strcmp(f, "bgra8")) cf = DXGI_FORMAT_B8G8R8A8_UNORM;   // the raw RGBA files read as BGRA (R and B swapped)
        }
        const auto RT = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        const auto IS = getenv("OFG_VAL_NGX") ? D3D12_RESOURCE_STATE_COPY_DEST : RT;   // the inputs
        const std::string kind = getenv("OFG_VAL_TEX") ? getenv("OFG_VAL_TEX") : "";
        auto as = [&](DXGI_FORMAT f) {
            switch (kind == "typeless" ? 1 : kind == "srgb" ? 2 : 0) {
            case 1:
                return f == DXGI_FORMAT_R8G8B8A8_UNORM ? DXGI_FORMAT_R8G8B8A8_TYPELESS : f == DXGI_FORMAT_B8G8R8A8_UNORM ? DXGI_FORMAT_B8G8R8A8_TYPELESS
                     : f == DXGI_FORMAT_R10G10B10A2_UNORM ? DXGI_FORMAT_R10G10B10A2_TYPELESS : f == DXGI_FORMAT_R16G16B16A16_FLOAT ? DXGI_FORMAT_R16G16B16A16_TYPELESS
                     : f == DXGI_FORMAT_R32_FLOAT ? DXGI_FORMAT_R32_TYPELESS : f == DXGI_FORMAT_R16G16_FLOAT ? DXGI_FORMAT_R16G16_TYPELESS : f;
            case 2: return f == DXGI_FORMAT_R8G8B8A8_UNORM ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : f == DXGI_FORMAT_B8G8R8A8_UNORM ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB : f;
            }
            return f;
        };
        // OFG_VAL_UIFMT=bgra8: the UI texture as B8G8R8A8_TYPELESS (UE4 games through Streamline), raw files in BGRA order;
        // rgba16f, rgb10a2: made from the 8-bit files
        const std::string ufs = getenv("OFG_VAL_UIFMT") ? getenv("OFG_VAL_UIFMT") : "";
        const DXGI_FORMAT uf = ufs == "bgra8" ? DXGI_FORMAT_B8G8R8A8_TYPELESS : ufs == "rgba16f" ? DXGI_FORMAT_R16G16B16A16_FLOAT : ufs == "rgb10a2" ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
        auto half = [](float x) {   // 0 .. 1
            int e;
            const float m = frexpf(x, &e);
            return uint16_t(x < 6.103515625e-5f ? lrintf(x * 16777216.f) : ((e + 14) << 10) + lrintf((m * 2.f - 1.f) * 1024.f));
        };
        auto ui_as = [&](const std::vector<char>& v) {
            if (uf != DXGI_FORMAT_R16G16B16A16_FLOAT && uf != DXGI_FORMAT_R10G10B10A2_UNORM) return v;
            const auto* c = reinterpret_cast<const uint8_t*>(v.data());
            std::vector<char> o(v.size() * (uf == DXGI_FORMAT_R16G16B16A16_FLOAT ? 2 : 1));
            for (size_t i = 0; i < v.size(); i += 4)
                if (uf == DXGI_FORMAT_R16G16B16A16_FLOAT)
                    for (size_t k = 0; k < 4; ++k) reinterpret_cast<uint16_t*>(o.data())[i + k] = half(c[i + k] / 255.f);
                else reinterpret_cast<uint32_t*>(o.data())[i / 4] = c[i] * 4u | c[i + 1] * 4u << 10 | c[i + 2] * 4u << 20 | uint32_t(c[i + 3] * 3 + 127) / 255 << 30;
            return o;
        };
        ID3D12Resource *bb = h.tex(W, H, as(cf), RT), *hl = h.tex(W, H, as(cf), IS),
                       *ui = h.tex(W, H, as(uf), IS), *dp = h.tex(RW, RH, as(DXGI_FORMAT_R32_FLOAT), IS),
                       *mv = h.tex(RW, RH, as(DXGI_FORMAT_R16G16_FLOAT), IS);
        // OFG_VAL_SEQ: the HUD-less at half size / in the other 32-bit format
        const bool ten = cf == DXGI_FORMAT_R10G10B10A2_UNORM;
        ID3D12Resource *hl2 = nullptr, *hl3 = nullptr;
        if (getenv("OFG_VAL_SEQ")) hl2 = h.tex(W / 2, H / 2, cf, IS), hl3 = h.tex(W, H, ten ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_R10G10B10A2_UNORM, IS);
        std::vector<ID3D12Resource*> outs;
        const auto OS = cf == DXGI_FORMAT_R9G9B9E5_SHAREDEXP || kind == "nouav" || kind == "srgb" ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        // OFG_VAL_OUTFMT=rgba16f|rgb10a2|rgba8: the outputs in a format other than the backbuffer's; frame 0's generate
        // must be refused (plain and indexed, index 1 and 2) before anything is recorded, then the run stops
        DXGI_FORMAT of = cf;
        const char* ofe = getenv("OFG_VAL_OUTFMT");
        if (ofe) of = !strcmp(ofe, "rgba16f") ? DXGI_FORMAT_R16G16B16A16_FLOAT : !strcmp(ofe, "rgb10a2") ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
        h.no_uav = kind == "nouav";
        for (int k = 0; k < N; ++k) outs.push_back(h.tex(W, H, ofe ? of : as(of), ofe ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : OS));
        bool refused = true;
        h.no_uav = false;
        OfgCreateInfo ci{sizeof ci, h.dev, W, H, uint32_t(as(cf)), dll.c_str(), sd.c_str(), cd.c_str(), logfn, preset()};
        if (!getenv("OFG_VAL_NOPRE")) {   // the inputs as frame() gives them (OfgCreateInfo.inputs); OFG_VAL_NOPRE: none, as older hosts
            ci.inputs[0] = {uint32_t(as(DXGI_FORMAT_R32_FLOAT)), RW, RH}, ci.inputs[1] = {uint32_t(as(DXGI_FORMAT_R16G16_FLOAT)), RW, RH};
            ci.inputs_keep = getenv("OFG_VAL_KEEP") ? 1 : 0;
            ci.inputs_late = getenv("OFG_VAL_LATE") ? atoi(getenv("OFG_VAL_LATE")) : 0;
            if (!getenv("OFG_VAL_NOHL")) ci.inputs[2] = {uint32_t(as(cf)), W, H};
            if (!getenv("OFG_VAL_NOHL") && !getenv("OFG_VAL_NOUI")) ci.inputs[3] = {uint32_t(as(uf)), W, H};
        }
        OfgContext* ctx = nullptr;
        auto t0 = std::chrono::steady_clock::now();
        if (OfgCreate(&ci, &ctx) != OFG_OK) throw std::runtime_error(std::string("OfgCreate: ") + OfgGetLastError(nullptr));
        printf("create %.0f ms\n", std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        auto frame = [&](int f, bool load) {
            char n[32];
            snprintf(n, sizeof n, "%04d.raw", f);
            if (load) {
                h.upload(bb, ld(scene + "/backbuffer/" + n, cb, W, H), cb, RT);
                h.upload(hl, ld(scene + "/hudless/" + n, cb, W, H), cb, IS);
                if (hl2) h.upload(hl2, seq_half(ld(scene + "/hudless/" + n, cb, W, H), W, H, cb), cb, IS);
                if (hl3 && cb == 4) h.upload(hl3, seq_other(ld(scene + "/hudless/" + n, 4, W, H), ten), 4, IS);
                h.upload(ui, ui_as(ld(scene + "/ui/" + n, 4, W, H)), uf == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8 : 4, IS);
                h.upload(dp, ld(scene + "/depth/" + n, 4, RW, RH), 4, IS);
                h.upload(mv, ld(scene + "/motion_vectors/" + n, 4, RW, RH), 4, IS);
            }
            snprintf(n, sizeof n, "/M%04d.bin", f);
            std::vector<char> m = rd(mdir + n);
            OfgFrameInputs in{sizeof in};
            in.depth = {dp, uint32_t(IS)}, in.motion_vectors = {mv, uint32_t(IS)}, in.hudless = {hl, uint32_t(IS)}, in.ui = {ui, uint32_t(IS)};
            in.keep = getenv("OFG_VAL_KEEP") ? 1 : 0;
            in.late = getenv("OFG_VAL_LATE") ? atoi(getenv("OFG_VAL_LATE")) : 0;
            if (getenv("OFG_VAL_NOUI")) in.ui = {};   // HUD-less only (path C)
            if (getenv("OFG_VAL_NOHL")) in.hudless = {}, in.ui = {};   // no HUD-less either (FG Input Upscaler / FSR FG)
            if (const Seq q = seq_at(f); hl2) {
                if (q.hl != 1) in.hudless = {q.hl == 2 ? hl2 : q.hl == 3 ? hl3 : nullptr, uint32_t(IS)};
                if (!q.ui) in.ui = {};
            }
            in.mv_scale[0] = float(1.0 / (SW ? SW : RW)), in.mv_scale[1] = float(1.0 / (SH ? SH : RH));
            memcpy(in.clip_to_prev_clip, m.data(), 64);
            if (m.size() >= 128) memcpy(in.prev_clip_to_clip, m.data() + 64, 64);
            in.depth_inverted = 1;
            in.reset = f == 0;
            OfgGenerateDesc g{sizeof g};
            g.backbuffer = {bb, uint32_t(RT)};
            for (int k = 0; k < N; ++k) g.outputs[k] = {outs[k], uint32_t(OS)};
            g.count = uint32_t(N);
            // "f,candidate_blend,ui_recompose;...": OfgSetOptions before frame f (options changed on the live context)
            for (const char* p = getenv("OFG_VAL_SET"); p; p = strchr(p, ';') ? strchr(p, ';') + 1 : nullptr) {
                int at = -1;
                float cb = 0.f;
                unsigned ur = 0;
                if (load && sscanf(p, "%d,%f,%u", &at, &cb, &ur) == 3 && at == f) OfgSetOptions(ctx, cb, ur);
            }
            g_rec_ms = 0;
            h.begin();
            // a frame whose inputs are not given (refused, as OpenFG.asi then skips its index 1 too)
            const bool skip = getenv("OFG_VAL_SKIP") && atoi(getenv("OFG_VAL_SKIP")) == f;
            if (!skip && timed([&] { return OfgRecordFrameInputs(ctx, h.cl, uint32_t(f) % OFG_SLOTS, &in); }) != OFG_OK) throw std::runtime_error(std::string("inputs: ") + OfgGetLastError(ctx));
            uint32_t interp = 0;
            if (ofe) {
                const OfgResult r[3] = {OfgRecordGenerate(ctx, h.cl, 0, &g, &interp),
                                        OfgRecordGenerateIndexed(ctx, h.cl, 0, &g.backbuffer, &g.outputs[0], 1, uint32_t(N), &interp),
                                        N > 1 ? OfgRecordGenerateIndexed(ctx, h.cl, 0, &g.backbuffer, &g.outputs[1], 2, uint32_t(N), &interp) : OFG_BAD_ARGS};
                const std::string e = OfgGetLastError(ctx);
                for (OfgResult x : r) refused = refused && x == OFG_BAD_ARGS;
                refused = refused && e.find("format") != std::string::npos;
                printf("output format %d, backbuffer %d: generate %d, indexed 1 %d, indexed 2 %d (%s) -> %s\n", int(of), int(cf), int(r[0]),
                       int(r[1]), int(r[2]), e.c_str(), refused ? "refused" : "FAIL");
                h.submit();   // the frame's inputs only
                return 0u;
            }
            if (getenv("OFG_VAL_INDEXED")) {   // one Evaluate per generated frame, each on its own list (a DLSS-FG host)
                const int drop = getenv("OFG_VAL_DROP") ? atoi(getenv("OFG_VAL_DROP")) : -1;   // frame whose last call is lost
                for (int k = 1; k <= N; ++k) {
                    if (f == drop && k == N && N > 1) break;
                    if (skip && k == 1) { h.submit(); continue; }
                    if (k > 1) h.begin();
                    uint32_t it = 0;
                    if (timed([&] { return OfgRecordGenerateIndexed(ctx, h.cl, uint32_t(f) % OFG_SLOTS, &g.backbuffer, &g.outputs[k - 1], uint32_t(k), uint32_t(N), &it); }) != OFG_OK)
                        throw std::runtime_error(std::string("generate indexed: ") + OfgGetLastError(ctx));
                    h.submit();
                    interp |= it;
                }
                return interp;
            }
            if (getenv("OFG_VAL_EACH")) {   // a host barrier after each generated frame (OptiScaler's pacer marks)
                auto after = [](void*, void* cl, uint32_t) {
                    D3D12_RESOURCE_BARRIER b{};
                    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                    static_cast<ID3D12GraphicsCommandList*>(cl)->ResourceBarrier(1, &b);
                };
                if (timed([&] { return OfgRecordGenerateEach(ctx, h.cl, uint32_t(f) % OFG_SLOTS, &g, &interp, after, nullptr); }) != OFG_OK)
                    throw std::runtime_error(std::string("generate each: ") + OfgGetLastError(ctx));
            } else if (timed([&] { return OfgRecordGenerate(ctx, h.cl, uint32_t(f) % OFG_SLOTS, &g, &interp); }) != OFG_OK)
                throw std::runtime_error(std::string("generate: ") + OfgGetLastError(ctx));
            h.submit();
            return interp;
        };
        if (ofe) {
            frame(0, true);
            OfgDestroy(ctx);
            h.wait(h.fv);
            h.debug_report();
            return refused ? 0 : 1;
        }
        for (int f = 0; f <= frames; ++f) {
            uint32_t interp = frame(f, true);
            if (save.count(f))
                for (int k = 0; k < N; ++k) {
                    auto px = h.download(outs[k], cb, OS);
                    char n[64];
                    snprintf(n, sizeof n, "/f%04d_g%d.rgba8", f, k + 1);
                    std::ofstream(w(odir + n), std::ios::binary).write(px.data(), std::streamsize(px.size()));
                }
            if (f == dump) {
                const char* names[] = {"c.0e", "c.0f", "c.11", "c.13", "c.14", "c.07", "c.15", "c.21", "c.23", "p.0e", "p.11", "p.21", "p.23", "r_12",
                                       "r_20", "keys", "p2c", "r_2c", "flags", "T", "r_18", "r_16", "r_17", "k25", "k26", "r_1f", "dl1_out", "in_bb",
                                       "in_hl", "in_ui", "in_depth", "in_mv", "M", "L1", "L5", "L1p", "dl1h"};
                for (const char* nm : names) {
                    std::vector<char> v(64u << 20);
                    uint64_t sz = v.size();
                    if (OfgDebugDownload(ctx, nm, v.data(), &sz) != OFG_OK) { fprintf(stderr, "dump %s: %s\n", nm, OfgGetLastError(ctx)); continue; }
                    std::ofstream(w(odir + "/dump_" + nm + ".bin"), std::ios::binary).write(v.data(), std::streamsize(sz));
                }
            }
            printf("f%d interpolated %u, record %.2f ms\n", f, interp, g_rec_ms);
        }
        if (loop) {   // the last frame again and again (state keeps moving: timing only)
            h.set_pipe(getenv("OFG_VAL_PIPE") != nullptr);
            if (h.pipe) h.time_lists();
            OfgInfo inf{sizeof inf};
            double sr = 0, sg = 0, sc = 0;
            int n = 0;
            for (int i = 0; i < loop; ++i) {
                frame(frames, false);
                OfgGetInfo(ctx, &inf);
                if (i >= loop / 2) sr += inf.gpu_ms_real, sg += inf.gpu_ms_generated, sc += g_rec_ms, ++n;
            }
            h.set_pipe(false);
            if (h.qh) printf("list ms (mean of the last %u): %.4f\n", h.lists - h.lists / 2, h.lists_ms());
            printf("record ms: %.4f\n", sc / n);
            printf("gpu ms (mean of the last %d): real %.3f, per generated %.3f (%s)\n", n, sr / n, sg / n, inf.gpu_name);
        }
        IDXGIFactory4* fa = nullptr;
        IDXGIAdapter3* ad = nullptr;
        if (SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(&fa))) && SUCCEEDED(fa->EnumAdapterByLuid(h.dev->GetAdapterLuid(), IID_PPV_ARGS(&ad)))) {
            DXGI_QUERY_VIDEO_MEMORY_INFO vi{};
            ad->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vi);
            printf("vram MB: %.1f\n", double(vi.CurrentUsage) / 1e6);
            ad->Release(), fa->Release();
        }
        OfgDestroy(ctx);
        h.wait(h.fv);
        h.debug_report();
    } catch (const std::exception& e) {
        fprintf(stderr, "error: %s\n", e.what());
        return 1;
    }
    return 0;
}

// the arguments in UTF-8, whatever the ANSI code page is
int wmain(int argc, wchar_t** argv) {
    std::vector<std::string> s;
    std::vector<char*> a;
    for (int i = 0; i < argc; ++i) {
        const auto u = std::filesystem::path(argv[i]).u8string();
        s.emplace_back(u.begin(), u.end());
    }
    for (auto& x : s) a.push_back(x.data());
    return run(argc, a.data());
}
