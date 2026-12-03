// SPDX-License-Identifier: GPL-3.0-or-later
// ofg_asi_test: plays a DLSS-G game against an OptiScaler (the fake one of the tests or a real one) with OpenFG.asi in
// its plugins folder. Loads the host DLL, then drives its NVSDK_NGX_D3D12_* exports as Streamline's DLSS-G does: Init
// (with the folder of nvngx_dlssg.dll as the path list), capability parameters, feature requirements, CreateFeature
// (FrameGeneration), one EvaluateFeature per generated frame with the DLSSG.* keys (the kit's raw frames, as
// ofg_rt_validate feeds the DLL), ReleaseFeature. Generated frames are written like ofg_rt_validate's.
//   ofg_asi_test <host dll> <scene dir> <M dir> <out dir> <frames> <mult> <save,...> [--size WxH] [--rsize WxH]
//                [--other N] [--dlssg-dir D]
// --size: backbuffer size without the kit (zero textures; refusal tests). --other N: also create, evaluate and release
// feature N (must reach the host). Exit code 0 when every call returned success.
// The plugin's on-screen box: --present bgra8|rgba8 presents a grey frame after every real frame on a hidden window,
// --keys "F:key,F:key" sends key presses to the plugin (its OnrAsiKey export, and OpenSR.asi's when loaded: Ctrl+F10,
// Insert, Space, Enter, Escape, Tab, arrows, F1-F12, letters) before frame F, --shot <file.bmp> saves the last presented frame and prints how many pixels are not the grey.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>

#include <onr_asi/ngx.h>

#include <cstdio>
#include <cstring>
#include <fstream>
#include <set>
#include <sstream>
#include <stdexcept>
#include <tuple>
#include <string>
#include <vector>

namespace ngx = onr_asi::ngx;

static void check(HRESULT hr, const char* w) {
    if (FAILED(hr)) {
        char b[128];
        snprintf(b, sizeof b, "%s failed 0x%08lx", w, (unsigned long)hr);
        throw std::runtime_error(b);
    }
}

struct Gpu {
    ID3D12Device* dev = nullptr;
    ID3D12CommandQueue* q = nullptr;
    ID3D12CommandAllocator* ca = nullptr;
    ID3D12GraphicsCommandList* cl = nullptr;
    ID3D12Fence* fence = nullptr;
    uint64_t fv = 0;
    void init() {
        IDXGIFactory6* f = nullptr;
        check(CreateDXGIFactory2(0, IID_PPV_ARGS(&f)), "CreateDXGIFactory2");
        IDXGIAdapter1* ad = nullptr;
        for (UINT i = 0; f->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&ad)) == S_OK; ++i) {
            DXGI_ADAPTER_DESC1 d;
            ad->GetDesc1(&d);
            if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) break;
            ad->Release(), ad = nullptr;
        }
        if (!ad) throw std::runtime_error("no adapter");
        check(D3D12CreateDevice(ad, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev)), "D3D12CreateDevice");
        ad->Release(), f->Release();
        D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
        check(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)), "queue");
        check(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&ca)), "alloc");
        check(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ca, nullptr, IID_PPV_ARGS(&cl)), "list");
        cl->Close();
        check(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "fence");
    }
    void begin() {
        check(ca->Reset(), "alloc reset");
        check(cl->Reset(ca, nullptr), "list reset");
    }
    void submit() {
        check(cl->Close(), "close");
        ID3D12CommandList* l = cl;
        q->ExecuteCommandLists(1, &l);
        q->Signal(fence, ++fv);
        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        fence->SetEventOnCompletion(fv, ev);
        WaitForSingleObject(ev, 30000);
        CloseHandle(ev);
        check(dev->GetDeviceRemovedReason(), "device removed");
    }
    ID3D12Resource* tex(uint32_t w, uint32_t h, DXGI_FORMAT f, D3D12_RESOURCE_STATES st) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC rd{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, w, h, 1, 1, f, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
                               D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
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
    // copies between a texture in state st and tight rows, through a staging buffer
    void xfer(ID3D12Resource* t, std::vector<char>& data, uint32_t bpp, D3D12_RESOURCE_STATES st, bool up) {
        D3D12_RESOURCE_DESC rd = t->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
        UINT64 total = 0;
        dev->GetCopyableFootprints(&rd, 0, 1, 0, &fp, nullptr, nullptr, &total);
        ID3D12Resource* s = buf(total, up ? D3D12_HEAP_TYPE_UPLOAD : D3D12_HEAP_TYPE_READBACK,
                                up ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COPY_DEST);
        const size_t row = size_t(rd.Width) * bpp;
        char* m = nullptr;
        if (up) {
            s->Map(0, nullptr, (void**)&m);
            for (UINT y = 0; y < rd.Height; ++y) memcpy(m + size_t(y) * fp.Footprint.RowPitch, data.data() + y * row, row);
            s->Unmap(0, nullptr);
        }
        const auto via = up ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COPY_SOURCE;
        begin();
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {t, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, st, via};
        if (st != via) cl->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION tl{t, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}}, sl{s, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        sl.PlacedFootprint = fp;
        if (up) cl->CopyTextureRegion(&tl, 0, 0, 0, &sl, nullptr);
        else cl->CopyTextureRegion(&sl, 0, 0, 0, &tl, nullptr);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        if (st != via) cl->ResourceBarrier(1, &b);
        submit();
        if (!up) {
            data.resize(row * rd.Height);
            s->Map(0, nullptr, (void**)&m);
            for (UINT y = 0; y < rd.Height; ++y) memcpy(data.data() + y * row, m + size_t(y) * fp.Footprint.RowPitch, row);
            s->Unmap(0, nullptr);
        }
        s->Release();
    }
};

// A swapchain on a hidden window, cleared to grey and presented once per real frame.
struct Screen {
    IDXGISwapChain3* sc = nullptr;
    ID3D12DescriptorHeap* rtv = nullptr;
    DXGI_FORMAT fmt = DXGI_FORMAT_B8G8R8A8_UNORM;
    UINT last = 0;
    void init(Gpu& g, const std::string& kind, uint32_t w, uint32_t h) {
        fmt = kind == "rgba8" ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;
        HWND wnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC", L"ofg_asi_test", WS_POPUP, 0, 0, int(w), int(h), nullptr,
                                   nullptr, nullptr, nullptr);
        IDXGIFactory2* f = nullptr;
        check(CreateDXGIFactory2(0, IID_PPV_ARGS(&f)), "factory");
        DXGI_SWAP_CHAIN_DESC1 d{};
        d.Width = w, d.Height = h, d.Format = fmt, d.SampleDesc = {1, 0}, d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        d.BufferCount = 3, d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        IDXGISwapChain1* s1 = nullptr;
        check(f->CreateSwapChainForHwnd(g.q, wnd, &d, nullptr, nullptr, &s1), "swapchain");
        check(s1->QueryInterface(IID_PPV_ARGS(&sc)), "swapchain3");
        s1->Release(), f->Release();
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
        check(g.dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtv)), "rtv heap");
    }
    void transition(Gpu& g, ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
        D3D12_RESOURCE_BARRIER x{};
        x.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b};
        g.cl->ResourceBarrier(1, &x);
    }
    void show(Gpu& g) {
        last = sc->GetCurrentBackBufferIndex();
        ID3D12Resource* bb = nullptr;
        check(sc->GetBuffer(last, IID_PPV_ARGS(&bb)), "GetBuffer");
        const auto h = rtv->GetCPUDescriptorHandleForHeapStart();
        g.dev->CreateRenderTargetView(bb, nullptr, h);
        g.begin();
        transition(g, bb, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
        const float grey[4] = {0.2f, 0.2f, 0.2f, 1.0f};
        g.cl->ClearRenderTargetView(h, grey, 0, nullptr);
        transition(g, bb, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
        g.submit();
        bb->Release();
        check(sc->Present(0, 0), "Present");
    }
    // the last presented buffer to a 24-bit BMP; returns the pixels that are not the grey
    size_t shot(Gpu& g, const std::string& path) {
        g.begin();
        g.submit();   // the plugin's copy ran on this queue before Present
        ID3D12Resource* bb = nullptr;
        check(sc->GetBuffer(last, IID_PPV_ARGS(&bb)), "GetBuffer");
        std::vector<char> px;
        g.xfer(bb, px, 4, D3D12_RESOURCE_STATE_PRESENT, false);
        const D3D12_RESOURCE_DESC d = bb->GetDesc();
        bb->Release();
        const uint32_t W = uint32_t(d.Width), H = d.Height, row = (W * 3 + 3) & ~3u;
        std::vector<uint8_t> bmp(54 + size_t(row) * H, 0);
        const uint32_t sz = uint32_t(bmp.size());
        memcpy(bmp.data(), "BM", 2), memcpy(&bmp[2], &sz, 4);
        const uint32_t hdr[] = {54, 40, W, H, 0x00180001u, 0, uint32_t(size_t(row) * H), 2835, 2835, 0, 0};
        memcpy(&bmp[10], hdr, sizeof hdr);
        const auto* p = reinterpret_cast<const uint8_t*>(px.data());
        const uint32_t grey = reinterpret_cast<const uint32_t*>(p)[size_t(H / 2) * W + W / 2];   // the middle: no box covers it
        size_t marked = 0;
        for (uint32_t y = 0; y < H; ++y)
            for (uint32_t x = 0; x < W; ++x) {
                const uint8_t* s = p + (size_t(y) * W + x) * 4;
                marked += reinterpret_cast<const uint32_t*>(s)[0] != grey;
                uint8_t* o = &bmp[54 + size_t(H - 1 - y) * row + 3 * x];
                const bool bgra = fmt == DXGI_FORMAT_B8G8R8A8_UNORM;
                o[0] = s[bgra ? 0 : 2], o[1] = s[1], o[2] = s[bgra ? 2 : 0];
            }
        std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(bmp.data()), std::streamsize(bmp.size()));
        return marked;
    }
};

static int key_code(const std::string& n) {
    const int mods = n.find("Ctrl+") != std::string::npos ? 0x100 : 0;
    const std::string b = n.substr(n.rfind('+') == std::string::npos ? 0 : n.rfind('+') + 1);
    const int vk = b == "Up" ? VK_UP : b == "Down" ? VK_DOWN : b == "Left" ? VK_LEFT : b == "Right" ? VK_RIGHT
                   : b == "Insert" ? VK_INSERT : b == "Space" ? VK_SPACE : b == "Enter" ? VK_RETURN : b == "Escape" ? VK_ESCAPE : b == "Tab" ? VK_TAB
                   : b[0] == 'F' && b.size() > 1 ? VK_F1 + atoi(b.c_str() + 1) - 1 : b[0];
    return vk | mods;
}

static std::vector<char> rd(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) throw std::runtime_error("cannot open " + p);
    return std::vector<char>((std::istreambuf_iterator<char>(f)), {});
}

template <class T>
static T fn(HMODULE m, const char* name) {
    auto p = reinterpret_cast<T>(GetProcAddress(m, name));
    if (!p) throw std::runtime_error(std::string("host lacks ") + name);
    return p;
}

int main(int argc, char** argv) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);   // a missing DLL fails the run, no dialog
    if (argc < 8) {
        fprintf(stderr, "usage: see asi_host.cpp\n");
        return 2;
    }
    int bad = 0;
    auto expect_ok = [&](ngx::Result r, const char* what) {
        printf("%s: 0x%08X\n", what, r);
        if (ngx::failed(r)) ++bad;
        return r;
    };
    try {
        const std::string host_dll = argv[1], scene = argv[2], mdir = argv[3], odir = argv[4];
        const int frames = atoi(argv[5]), mult = atoi(argv[6]), N = mult - 1;
        std::set<int> save;
        {
            std::stringstream ss(argv[7]);
            for (std::string t; std::getline(ss, t, ',');) save.insert(atoi(t.c_str()));
        }
        uint32_t W = 1920, H = 1080, RW = 0, RH = 0;
        bool synthetic = false;
        int other = 0;
        std::wstring dlssg_dir;
        std::string present, shot;
        std::vector<std::pair<int, int>> presses;   // frame, key code
        for (int i = 8; i + 1 < argc; i += 2) {
            if (!strcmp(argv[i], "--present")) present = argv[i + 1];
            else if (!strcmp(argv[i], "--shot")) shot = argv[i + 1];
            else if (!strcmp(argv[i], "--keys")) {
                std::stringstream ss(argv[i + 1]);
                for (std::string t; std::getline(ss, t, ',');)
                    if (const size_t c = t.find(':'); c != std::string::npos) presses.push_back({atoi(t.c_str()), key_code(t.substr(c + 1))});
            }
            if (!strcmp(argv[i], "--size")) sscanf(argv[i + 1], "%ux%u", &W, &H), synthetic = true;
            else if (!strcmp(argv[i], "--rsize")) sscanf(argv[i + 1], "%ux%u", &RW, &RH);
            else if (!strcmp(argv[i], "--other")) other = atoi(argv[i + 1]);
            else if (!strcmp(argv[i], "--dlssg-dir")) { std::string s = argv[i + 1]; dlssg_dir.assign(s.begin(), s.end()); }
        }
        if (!RW) RW = W, RH = H;

        HMODULE host = LoadLibraryA(host_dll.c_str());
        if (!host) throw std::runtime_error("host DLL did not load: " + std::to_string(GetLastError()));
        printf("host loaded: %s\n", host_dll.c_str());
        Gpu g;
        g.init();
        Screen screen;
        if (!present.empty()) screen.init(g, present, W, H);

        using PfnCaps = ngx::Result(__cdecl*)(ngx::Parameter**);
        using PfnReq = ngx::Result(__cdecl*)(IDXGIAdapter*, const int*, unsigned*);
        auto init_ext = fn<ngx::PfnInitExt>(host, "NVSDK_NGX_D3D12_Init_Ext");
        auto caps = fn<PfnCaps>(host, "NVSDK_NGX_D3D12_GetCapabilityParameters");
        auto alloc = fn<PfnCaps>(host, "NVSDK_NGX_D3D12_AllocateParameters");
        auto req = fn<PfnReq>(host, "NVSDK_NGX_D3D12_GetFeatureRequirements");
        auto create = fn<ngx::PfnCreate>(host, "NVSDK_NGX_D3D12_CreateFeature");
        auto evaluate = fn<ngx::PfnEvaluate>(host, "NVSDK_NGX_D3D12_EvaluateFeature");
        auto release = fn<ngx::PfnRelease>(host, "NVSDK_NGX_D3D12_ReleaseFeature");

        // Streamline passes its folder (where nvngx_dlssg.dll sits) as the path list
        const wchar_t* paths[1] = {dlssg_dir.c_str()};
        ngx::FeatureCommonInfo ci{{paths, dlssg_dir.empty() ? 0u : 1u}, nullptr};
        unsigned char ci_full[64] = {};   // the info has a logging block after these fields
        memcpy(ci_full, &ci, sizeof ci);
        expect_ok(init_ext(0x4F464721, L".", g.dev, 0x15, reinterpret_cast<ngx::FeatureCommonInfo*>(ci_full)), "Init_Ext");

        ngx::Parameter* cap = nullptr;
        expect_ok(caps(&cap), "GetCapabilityParameters");
        int avail = -1, maxc = -1;
        cap->Get("FrameGeneration.Available", &avail);
        cap->Get("DLSSG.MultiFrameCountMax", &maxc);
        void* cb = nullptr;
        cap->Get("DLSSG.GetCurrentSettingsCallback", &cb);
        printf("capability: FrameGeneration.Available %d, DLSSG.MultiFrameCountMax %d, settings callback %s\n", avail, maxc, cb ? "set" : "none");

        int disc[2] = {0x15, ngx::kFrameGeneration};
        unsigned fr[66] = {};
        fr[0] = 0xFFFF;
        const ngx::Result rq = req(nullptr, disc, fr);
        printf("GetFeatureRequirements(FrameGeneration): 0x%08X, FeatureSupported %u\n", rq, fr[0]);

        const auto RT = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        const auto IN_ST = D3D12_RESOURCE_STATE_COPY_DEST;
        const auto OUT_ST = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        ID3D12Resource *bb = g.tex(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, RT), *hl = g.tex(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, IN_ST),
                       *ui = g.tex(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, IN_ST), *dp = g.tex(RW, RH, DXGI_FORMAT_R32_FLOAT, IN_ST),
                       *mv = g.tex(RW, RH, DXGI_FORMAT_R16G16_FLOAT, IN_ST), *real = g.tex(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, OUT_ST);
        std::vector<ID3D12Resource*> outs;
        for (int k = 0; k < N; ++k) outs.push_back(g.tex(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, OUT_ST));

        ngx::Parameter* p = nullptr;
        expect_ok(alloc(&p), "AllocateParameters");
        p->Set("Width", W), p->Set("Height", H);
        ngx::Handle* fg = nullptr;
        g.begin();
        expect_ok(create(g.cl, ngx::kFrameGeneration, p, &fg), "CreateFeature(FrameGeneration)");
        g.submit();
        printf("FrameGeneration handle 0x%X\n", fg ? fg->Id : 0u);

        ngx::Handle* oh = nullptr;
        if (other) {
            ngx::Parameter* op = nullptr;
            alloc(&op);
            g.begin();
            const ngx::Result r = create(g.cl, other, op, &oh);
            printf("CreateFeature(%d): 0x%08X handle 0x%X\n", other, r, oh ? oh->Id : 0u);
            if (oh) printf("EvaluateFeature(%d): 0x%08X\n", other, evaluate(g.cl, oh, op, nullptr));
            g.submit();
        }

        int generated_frames = 0;
        for (int f = 0; f <= frames; ++f) {
            char n[32];
            snprintf(n, sizeof n, "%04d.raw", f);
            std::vector<char> m(128, 0);
            if (!synthetic) {
                for (auto [t, dir, bpp, st] : {std::tuple{bb, "backbuffer", 4u, RT}, {hl, "hudless", 4u, IN_ST}, {ui, "ui", 4u, IN_ST},
                                               {dp, "depth", 4u, IN_ST}, {mv, "motion_vectors", 4u, IN_ST}}) {
                    auto v = rd(scene + "/" + dir + "/" + n);
                    g.xfer(t, v, bpp, st, true);
                }
                char mn[32];
                snprintf(mn, sizeof mn, "/M%04d.bin", f);
                m = rd(mdir + mn);
                m.resize(128, 0);
            }
            for (int k = 1; k <= N; ++k) {
                g.begin();
                p->Set("DLSSG.Backbuffer", bb);
                p->Set("DLSSG.OutputInterpolated", outs[k - 1]);
                p->Set("DLSSG.OutputReal", real);
                p->Set("DLSSG.Depth", dp);
                p->Set("DLSSG.MVecs", mv);
                p->Set("DLSSG.HUDLess", hl);
                p->Set("DLSSG.UI", ui);
                p->Set("DLSSG.DepthSubrectWidth", RW);
                p->Set("DLSSG.DepthSubrectHeight", RH);
                p->Set("DLSSG.MvecScaleX", 1.0f);   // Streamline's mvecScale (1 / render size) times the render size
                p->Set("DLSSG.MvecScaleY", 1.0f);
                p->Set("DLSSG.ClipToPrevClip", static_cast<void*>(m.data()));
                p->Set("DLSSG.PrevClipToClip", static_cast<void*>(m.data() + 64));
                p->Set("DLSSG.DepthInverted", 1u);
                p->Set("DLSSG.Reset", f == 0 ? 1u : 0u);
                p->Set("DLSSG.MultiFrameIndex", unsigned(k));
                p->Set("DLSSG.MultiFrameCount", unsigned(N));
                const ngx::Result r = evaluate(g.cl, fg, p, nullptr);
                if (ngx::failed(r)) printf("EvaluateFeature f%d k%d: 0x%08X\n", f, k, r), ++bad;
                g.submit();
            }
            ++generated_frames;
            if (!present.empty()) {
                for (const auto& [at, code] : presses)
                    if (at == f) {   // to OpenFG.asi, and to OpenSR.asi when it is loaded too (the sidebars side by side)
                        int sent = 0;
                        for (const wchar_t* name : {L"OpenFG.asi", L"OpenSR.asi"}) {
                            HMODULE asi = GetModuleHandleW(name);
                            if (auto key = asi ? reinterpret_cast<void (*)(int)>(GetProcAddress(asi, "OnrAsiKey")) : nullptr) key(code), ++sent;
                        }
                        if (!sent) throw std::runtime_error("no OnrAsiKey in the plugin");
                    }
                screen.show(g);
            }
            if (save.count(f))
                for (int k = 0; k < N; ++k) {
                    std::vector<char> px;
                    g.xfer(outs[k], px, 4, OUT_ST, false);
                    char on[64];
                    snprintf(on, sizeof on, "/f%04d_g%d.rgba8", f, k + 1);
                    std::ofstream(odir + on, std::ios::binary).write(px.data(), std::streamsize(px.size()));
                }
        }
        printf("evaluated %d real frames x %d generated\n", generated_frames, N);
        if (!shot.empty()) printf("shot %s: %zu pixels not the grey\n", shot.c_str(), screen.shot(g, shot));
        expect_ok(release(fg), "ReleaseFeature(FrameGeneration)");
        if (oh) expect_ok(release(oh), "ReleaseFeature(other)");
        if (auto counts = reinterpret_cast<void (*)(int*)>(GetProcAddress(host, "FakeCounts"))) {
            int c[8] = {};
            counts(c);
            printf("host saw: FG creates %d, other creates %d, FG evaluates %d, other evaluates %d, releases %d, init paths %d, "
                   "requirements %d\n", c[0], c[1], c[2], c[3], c[4], c[5], c[6]);
        }
        g.begin();
        g.submit();   // nothing recorded: waits for the GPU
        Sleep(2500);  // contexts are released 2 s after ReleaseFeature
    } catch (const std::exception& e) {
        fprintf(stderr, "error: %s\n", e.what());
        return 1;
    }
    printf("%s\n", bad ? "FAILED CALLS" : "all calls ok");
    return bad ? 1 : 0;
}
