// SPDX-License-Identifier: GPL-3.0-or-later
// openfg-amd.asi loaded by a stand-in OptiScaler (plugin API v3, the menu included), driven through its DLSSG provider:
// frame generation has to come back after a refused configuration (preset A above 1440 lines or on RGBA16F), and
// outputs that never match the backbuffer have to stop the rebuilds without closing the way back. A GPU or weights that
// never work have to stay an error, with frame generation no longer offered.
//   test_openfg_recovery <openfg-amd.asi> [folder with nvngx_dlssg.dll] [outputs | memory | warp | broken]
// needs an RX 9000 / RX 7000. outputs: only the outputs part, from preset C. memory: the same after a first
// build that found none. warp: on Microsoft's software adapter, a GPU
// OpenFG does not run on. broken: the folder's nvngx_dlssg.dll is not one.
// OpenFG.asi: give a folder's stand-in OptiScaler.dll (asi-legacy/test/fake_opti.cpp) in place of the plugin, with
// OpenFG.ini beside it (Preset=A, or C for outputs; [Debug] WaitForBuild=true); no menu changes there.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>

#include "ofg_ngx_abi.hpp"
#include "optiscaler_plugin.h"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <stdexcept>
#include <string>

namespace {

void check(HRESULT hr, const char* what) {
    if (FAILED(hr)) throw std::runtime_error(std::string(what) + " failed");
}

// ---- the parameter block ----

struct Value {
    void* p = nullptr;
    double d = 0;
    bool ptr = false;
};
struct Params : NVSDK_NGX_Parameter {
    std::map<std::string, Value> v;
    Params();
};
Value& at(NVSDK_NGX_Parameter* p, const char* n) { return static_cast<Params*>(p)->v[n]; }
template <class T> void OFG_NGX_MSABI set_num(NVSDK_NGX_Parameter* p, const char* n, T x) { at(p, n) = {nullptr, double(x), false}; }
template <class T> void OFG_NGX_MSABI set_ptr(NVSDK_NGX_Parameter* p, const char* n, T* x) { at(p, n) = {x, 0, true}; }
template <class T> NVSDK_NGX_Result OFG_NGX_MSABI get_num(const NVSDK_NGX_Parameter* p, const char* n, T* x) {
    const auto& v = static_cast<const Params*>(p)->v;
    const auto it = v.find(n);
    if (it == v.end() || it->second.ptr) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    *x = T(it->second.d);
    return NVSDK_NGX_Result_Success;
}
template <class T> NVSDK_NGX_Result OFG_NGX_MSABI get_ptr(const NVSDK_NGX_Parameter* p, const char* n, T** x) {
    const auto& v = static_cast<const Params*>(p)->v;
    const auto it = v.find(n);
    if (it == v.end() || !it->second.ptr) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    *x = static_cast<T*>(it->second.p);
    return NVSDK_NGX_Result_Success;
}
void OFG_NGX_MSABI reset(NVSDK_NGX_Parameter* p) { static_cast<Params*>(p)->v.clear(); }
const NVSDK_NGX_ParameterVtbl kVtbl = {
    set_ptr<void>, set_ptr<ID3D12Resource>, set_ptr<ID3D11Resource>, set_num<int>, set_num<unsigned>, set_num<double>, set_num<float>,
    set_num<unsigned long long>, get_ptr<void>, get_ptr<ID3D12Resource>, get_ptr<ID3D11Resource>, get_num<int>, get_num<unsigned>,
    get_num<double>, get_num<float>, get_num<unsigned long long>, reset};
Params::Params() : NVSDK_NGX_Parameter{&kVtbl} {}

// ---- OptiScaler ----

OptiGetProcFn g_get_proc = nullptr;
HMODULE g_host = nullptr;   // the stand-in OptiScaler.dll with OpenFG.asi in its plugins folder
bool g_real = false;       // a real OptiScaler: its frame generation makes the frames after a hand-over
bool g_warp = false;
OptiDrawTabFn g_draw = nullptr;
int g_max = -1;    // the same for the maximum: 0 = 2X, 1 = 3X
int g_pick = -1;   // the preset the next menu draw selects: 0 = C, 1 = A
const char* g_preset = "A";   // the one in OptiScaler.ini
int g_builds = 0;
std::string g_failure;

void nop_text(const char*) {}
OptiPluginApi make_api() {
    OptiPluginApi a{};
    a.size = sizeof a, a.version = 3;
    a.RegisterTab = [](OptiPlugin*, const char*, const char*, OptiDrawTabFn d, void*) { g_draw = d; return true; };
    a.Section = a.ItemTooltip = a.Text = a.TextDisabled = nop_text;
    a.Spacing = [] {};
    a.TextColored = [](float, float, float, float, const char*) {};
    a.Button = [](const char*) { return false; };
    a.Checkbox = [](const char*, bool*) { return false; };
    a.SliderInt = [](const char*, int32_t*, int32_t, int32_t, const char*) { return false; };
    a.Combo = [](const char* label, int32_t* cur, const char* const*, int32_t, const bool*) {
        int& pick = strstr(label, "##ofg_preset") ? g_pick : g_max;
        if (pick < 0 || !(strstr(label, "##ofg_preset") || strstr(label, "##ofg_max"))) return false;
        *cur = std::exchange(pick, -1);
        return true;
    };
    a.GetBool = [](OptiPlugin*, const char* key, bool def) { return !strcmp(key, "WaitForBuild") ? true : def; };
    a.GetString = [](OptiPlugin*, const char* key, char* buf, size_t n, const char* def) {
        snprintf(buf, n, "%s", !strcmp(key, "Preset") ? g_preset : def);
        return true;
    };
    a.Log = [](OptiPlugin*, OptiLogLevel, const char* m) {
        if (strstr(m, "building OpenFG")) ++g_builds;
        if (const char* f = strstr(m, "failed: ")) g_failure = f + 8;
    };
    a.RegisterProvider = [](OptiPlugin*, const char*, OptiProviderKind, OptiGetProcFn f, void*) { g_get_proc = f; return true; };
    return a;
}
void menu_preset(char p) {
    g_pick = p == 'A' ? 1 : 0;
    g_draw(nullptr);
}

void menu_max(int generated) {
    g_max = generated - 1;
    g_draw(nullptr);
}

// ---- the device out of memory while g_no_memory is on: every default-heap resource refused ----

bool g_no_memory = false;
using PfnCommitted = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
                                                 D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
PfnCommitted g_committed = nullptr;
HRESULT STDMETHODCALLTYPE committed(ID3D12Device* d, const D3D12_HEAP_PROPERTIES* hp, D3D12_HEAP_FLAGS f, const D3D12_RESOURCE_DESC* rd,
                                    D3D12_RESOURCE_STATES s, const D3D12_CLEAR_VALUE* c, REFIID id, void** out) {
    return g_no_memory && hp && hp->Type == D3D12_HEAP_TYPE_DEFAULT ? E_OUTOFMEMORY : g_committed(d, hp, f, rd, s, c, id, out);
}
void patch_committed(ID3D12Device* d) {
    void** slot = *reinterpret_cast<void***>(d) + 27;
    DWORD old = 0;
    g_committed = reinterpret_cast<PfnCommitted>(*slot);
    VirtualProtect(slot, sizeof *slot, PAGE_EXECUTE_READWRITE, &old);
    *slot = reinterpret_cast<void*>(&committed);
    VirtualProtect(slot, sizeof *slot, old, &old);
}

// ---- the game ----

template <class T> T proc(const char* n) {
    return g_host ? reinterpret_cast<T>(reinterpret_cast<void*>(GetProcAddress(g_host, n))) : reinterpret_cast<T>(g_get_proc(nullptr, n));
}
std::ifstream plugin_log() {
    wchar_t p[MAX_PATH] = {};
    GetModuleFileNameW(g_host, p, MAX_PATH);
    return std::ifstream(std::filesystem::path(p).parent_path() / L"OpenFG-plugin.log");
}
// whether the feature is OptiScaler's now, from OpenFG.asi's log
bool handed_over() {
    bool h = false;
    auto f = plugin_log();
    for (std::string l; std::getline(f, l);) {
        if (l.find("handed to the host") != std::string::npos) h = true;
        if (l.find("taken back") != std::string::npos || l.find("created, handle") != std::string::npos) h = false;
    }
    return h;
}
// FrameGeneration evaluates that reached the stand-in OptiScaler
int host_evaluates() {
    int c[8] = {};
    if (g_host && !g_real) proc<void (*)(int*)>("FakeCounts")(c);
    return c[2];
}
int builds() {
    if (!g_host) return g_builds;
    int n = 0;
    auto f = plugin_log();
    for (std::string l; std::getline(f, l);) n += l.find("building for") != std::string::npos;
    return n;
}

constexpr auto kBackbuffer = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
constexpr auto kOutput = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
constexpr unsigned N = 2;   // 3X

struct Game {
    ID3D12Device* dev = nullptr;
    ID3D12CommandQueue* q = nullptr;
    ID3D12CommandAllocator* ca = nullptr;
    ID3D12GraphicsCommandList* cl = nullptr;
    ID3D12Fence* fence = nullptr;
    ID3D12DescriptorHeap* rtv = nullptr;
    ID3D12Resource* rb = nullptr;
    uint64_t fv = 0;
    NVSDK_NGX_Handle* fg = nullptr;
    ID3D12Resource *bb = nullptr, *dp = nullptr, *mv = nullptr, *out[N] = {};
    int frame = 0;
    ULONGLONG last_eval = 0;
    bool late = false;   // the last real frame came after a pause OpenFG.asi takes as a cut (over 500 ms): no history, the frame repeated

    ID3D12Resource* res(D3D12_HEAP_TYPE t, D3D12_RESOURCE_DIMENSION dim, UINT64 w, UINT h, DXGI_FORMAT f, D3D12_RESOURCE_FLAGS fl, D3D12_RESOURCE_STATES st) {
        D3D12_HEAP_PROPERTIES hp{t};
        D3D12_RESOURCE_DESC rd{dim, 0, w, h, 1, 1, f, {1, 0}, dim == D3D12_RESOURCE_DIMENSION_BUFFER ? D3D12_TEXTURE_LAYOUT_ROW_MAJOR : D3D12_TEXTURE_LAYOUT_UNKNOWN, fl};
        ID3D12Resource* r = nullptr;
        check(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, st, nullptr, IID_PPV_ARGS(&r)), "CreateCommittedResource");
        return r;
    }
    ID3D12Resource* tex(UINT w, UINT h, DXGI_FORMAT f, D3D12_RESOURCE_FLAGS fl, D3D12_RESOURCE_STATES st) {
        return res(D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_DIMENSION_TEXTURE2D, w, h, f, fl, st);
    }

    void init() {
        IDXGIFactory6* f = nullptr;
        IDXGIAdapter1* ad = nullptr;
        check(CreateDXGIFactory2(0, IID_PPV_ARGS(&f)), "CreateDXGIFactory2");
        check(g_warp ? f->EnumWarpAdapter(IID_PPV_ARGS(&ad)) : f->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&ad)),
              "adapter");
        check(D3D12CreateDevice(ad, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev)), "D3D12CreateDevice");
        D3D12_COMMAND_QUEUE_DESC qd{};
        check(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)), "CreateCommandQueue");
        check(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&ca)), "CreateCommandAllocator");
        check(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ca, nullptr, IID_PPV_ARGS(&cl)), "CreateCommandList");
        cl->Close();
        check(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "CreateFence");
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
        check(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtv)), "CreateDescriptorHeap");
        rb = res(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_DIMENSION_BUFFER, 1024, 1, DXGI_FORMAT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    }
    void begin() {
        check(ca->Reset(), "allocator Reset");
        check(cl->Reset(ca, nullptr), "list Reset");
    }
    void submit() {
        check(cl->Close(), "Close");
        ID3D12CommandList* l = cl;
        q->ExecuteCommandLists(1, &l);
        q->Signal(fence, ++fv);
        check(fence->SetEventOnCompletion(fv, nullptr), "fence");
        check(dev->GetDeviceRemovedReason(), "device");
    }
    void outputs(UINT w, UINT h, UINT w2, UINT h2, DXGI_FORMAT f) {
        for (unsigned k = 0; k < N; ++k) {
            if (out[k]) out[k]->Release();
            out[k] = tex(k ? w2 : w, k ? h2 : h, f, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, kOutput);
        }
    }
    void swapchain(UINT w, UINT h, DXGI_FORMAT f) {
        for (auto** r : {&bb, &dp, &mv})
            if (*r) (*r)->Release();
        bb = tex(w, h, f, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, kBackbuffer);
        dp = tex(w, h, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
        mv = tex(w, h, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
        outputs(w, h, w, h, f);
    }
    void barrier(ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
        D3D12_RESOURCE_BARRIER x{};
        x.Transition = {r, 0, a, b};
        cl->ResourceBarrier(1, &x);
    }
    void create() {
        Params p;
        p.Set("Width", unsigned(bb->GetDesc().Width)), p.Set("Height", bb->GetDesc().Height);
        begin();
        const auto r = proc<decltype(&create_t)>("NVSDK_NGX_D3D12_CreateFeature")(cl, NVSDK_NGX_Feature_FrameGeneration, &p, &fg);
        submit();
        if (NVSDK_NGX_FAILED(r)) fg = nullptr;
    }
    void release() {
        if (fg) proc<decltype(&release_t)>("NVSDK_NGX_D3D12_ReleaseFeature")(fg);
        fg = nullptr;
    }
    // one real frame in a flat colour. Returns "generated" when generated frame 1 is neither this frame nor untouched, "repeated", "failed", or "OptiScaler's" when the
    // plugin handed the feature over.
    std::string real(unsigned n = N) {
        if (!fg) return "no feature";
        static float eye[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        const float c = 0.2f + 0.2f * float(frame++ % 4), col[4] = {c, c, c, 1};
        const auto fmt = bb->GetDesc().Format;
        bool failed = false;
        const int host = host_evaluates();
        for (unsigned k = 1; k <= n; ++k) {
            begin();
            if (k == 1) {
                dev->CreateRenderTargetView(bb, nullptr, rtv->GetCPUDescriptorHandleForHeapStart());
                barrier(bb, kBackbuffer, D3D12_RESOURCE_STATE_RENDER_TARGET);
                cl->ClearRenderTargetView(rtv->GetCPUDescriptorHandleForHeapStart(), col, 0, nullptr);
                barrier(bb, D3D12_RESOURCE_STATE_RENDER_TARGET, kBackbuffer);
            }
            Params p;
            p.Set("DLSSG.Backbuffer", bb);
            p.Set("DLSSG.OutputInterpolated", out[k - 1]);
            p.Set("DLSSG.Depth", dp);
            p.Set("DLSSG.MVecs", mv);
            const auto size = bb->GetDesc();
            for (const char* key : {"DLSSG.DepthSubrectWidth", "DLSSG.MVecsSubrectWidth"}) p.Set(key, unsigned(size.Width));
            for (const char* key : {"DLSSG.DepthSubrectHeight", "DLSSG.MVecsSubrectHeight"}) p.Set(key, size.Height);
            p.Set("DLSSG.MvecScaleX", 1.0f);
            p.Set("DLSSG.MvecScaleY", 1.0f);
            p.Set("DLSSG.CameraNear", 0.1f);
            p.Set("DLSSG.CameraFar", 1000.0f);
            p.Set("DLSSG.CameraFOV", 1.0f);
            p.Set("DLSSG.ClipToPrevClip", static_cast<void*>(eye));
            p.Set("DLSSG.PrevClipToClip", static_cast<void*>(eye));
            p.Set("DLSSG.MultiFrameIndex", k);
            p.Set("DLSSG.MultiFrameCount", n);
            p.Set("DLSSG.EnableInterp", 1);
            p.Set("DLSSG.IsRecording", 1);   // without it dlssg-to-fsr3 opens and closes the list itself
            p.Set("DLSSG.CmdQueue", static_cast<void*>(q));
            p.Set("DLSSG.CmdAlloc", static_cast<void*>(ca));
            if (k == 1) {
                if (const char* ms = getenv("OFG_TEST_STALL"); ms && frame % 5 == 0) Sleep(DWORD(atoi(ms)));
                late = last_eval && GetTickCount64() - last_eval > 450;
            }
            failed |= NVSDK_NGX_FAILED(proc<decltype(&evaluate_t)>("NVSDK_NGX_D3D12_EvaluateFeature")(cl, fg, &p, nullptr));
            last_eval = GetTickCount64();
            submit();
        }
        if (host_evaluates() > host) return "OptiScaler's";
        if (failed) return "failed";
        const uint64_t a = pixel(bb, kBackbuffer, fmt), b = pixel(out[0], kOutput, fmt);
        const std::string what = a == b ? "repeated" : b == 0 ? "untouched" : "generated";
        return g_real && handed_over() ? "OptiScaler's, " + what : what;
    }
    uint64_t pixel(ID3D12Resource* t, D3D12_RESOURCE_STATES st, DXGI_FORMAT f) {
        const auto d = t->GetDesc();
        D3D12_TEXTURE_COPY_LOCATION from{t, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}}, to{rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        to.PlacedFootprint.Footprint = {f, 1, 1, 1, 256};
        const UINT x = UINT(d.Width / 2), y = d.Height / 2;
        const D3D12_BOX box{x, y, 0, x + 1, y + 1, 1};
        begin();
        barrier(t, st, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cl->CopyTextureRegion(&to, 0, 0, 0, &from, &box);
        barrier(t, D3D12_RESOURCE_STATE_COPY_SOURCE, st);
        submit();
        uint64_t v = 0;
        void* m = nullptr;
        check(rb->Map(0, nullptr, &m), "Map");
        memcpy(&v, m, f == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8 : 4);
        rb->Unmap(0, nullptr);
        return v;
    }
    std::string shows(int k) { return pixel(out[k], kOutput, out[k]->GetDesc().Format) == pixel(bb, kBackbuffer, bb->GetDesc().Format) ? "yes" : "no"; }
    // the same frame a few times over: the last answer that no pause of this machine decided
    std::string settle(int n = 4, unsigned generated = N) {
        std::string s;
        while (n--) s = real(generated);
        for (int i = 0; i < 20 && late; ++i) s = real(generated);
        return s;
    }

    static NVSDK_NGX_Result OFG_NGX_MSABI create_t(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
    static NVSDK_NGX_Result OFG_NGX_MSABI release_t(NVSDK_NGX_Handle*);
    static NVSDK_NGX_Result OFG_NGX_MSABI evaluate_t(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*, NVSDK_NGX_Parameter*, PFN_NVSDK_NGX_ProgressCallback);
    static NVSDK_NGX_Result OFG_NGX_MSABI init_t(unsigned long long, const wchar_t*, ID3D12Device*, NVSDK_NGX_Version);
    static NVSDK_NGX_Result OFG_NGX_MSABI populate_t(NVSDK_NGX_Parameter*);
    static NVSDK_NGX_Result OFG_NGX_MSABI shutdown_t();
};

int g_bad = 0;
void expect(const char* what, const std::string& got, const std::string& want) {
    const bool ok = got == want;
    g_bad += !ok;
    printf("%s  %-62s %s%s\n", ok ? "ok  " : "FAIL", what, got.c_str(), ok ? "" : (" (expected " + want + ")").c_str());
}
std::string available() {
    Params own;
    NVSDK_NGX_Parameter* p = &own;
    if (g_host) proc<NVSDK_NGX_Result(OFG_NGX_MSABI*)(NVSDK_NGX_Parameter**)>("NVSDK_NGX_D3D12_GetCapabilityParameters")(&p);
    else proc<decltype(&Game::populate_t)>("NVSDK_NGX_D3D12_PopulateParameters_Impl")(p);
    int a = 0, n = 0;   // OptiScaler's own answer has neither
    p->Get("FrameGeneration.Available", &a);
    p->Get("DLSSG.MultiFrameCountMax", &n);
    return "available=" + std::to_string(a) + " max=" + std::to_string(n);
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 2) return 2;
    const std::wstring mode = argc > 3 ? argv[3] : L"";
    const bool memory = mode == L"memory", outputs = memory || mode == L"outputs", never = mode == L"warp" || mode == L"broken";
    g_warp = mode == L"warp";
    if (outputs) g_preset = "C";
    try {
        const HMODULE asi = LoadLibraryW(argv[1]);
        if (!asi) throw std::runtime_error("LoadLibrary: error " + std::to_string(GetLastError()));
        static const OptiPluginApi api = make_api();
        const auto init = reinterpret_cast<PFN_OptiPluginInit>(reinterpret_cast<void*>(GetProcAddress(asi, OPTI_PLUGIN_INIT_NAME)));
        if (GetProcAddress(asi, "NVSDK_NGX_D3D12_CreateFeature")) g_host = asi, g_real = !GetProcAddress(asi, "FakeCounts");
        else if (!init || !init(&api, reinterpret_cast<OptiPlugin*>(&g_builds)) || !g_get_proc || !g_draw) throw std::runtime_error("OptiPluginInit");
        constexpr auto RGBA8 = DXGI_FORMAT_R8G8B8A8_UNORM, FP16 = DXGI_FORMAT_R16G16B16A16_FLOAT;
        if (getenv("OFG_TEST_DEBUG")) {
            ID3D12Debug* d = nullptr;
            if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&d)))) d->EnableDebugLayer();
        }
        Game g;
        g.init();
        const wchar_t* folder = argc > 2 ? argv[2] : L"";
        if (g_host) {
            const void* none[8] = {};   // no path list
            proc<NVSDK_NGX_Result(OFG_NGX_MSABI*)(unsigned long long, const wchar_t*, ID3D12Device*, int, const void*)>("NVSDK_NGX_D3D12_Init_Ext")(
                1, folder, g.dev, int(NVSDK_NGX_Version_API), none);
        } else {
            proc<decltype(&Game::init_t)>("NVSDK_NGX_D3D12_Init")(1, folder, g.dev, NVSDK_NGX_Version_API);
        }

        if (never) {
            const char* gone = g_real ? "OptiScaler's, generated" : g_host ? "OptiScaler's" : "failed";
            printf("-- %s\n", g_warp ? "a GPU OpenFG does not run on, preset A at 3840x2160" : "an nvngx_dlssg.dll that is not one, preset A at 1920x1080");
            g.swapchain(g_warp ? 3840 : 1920, g_warp ? 2160 : 1080, RGBA8);
            g.create();
            expect("first frame", g.real(), gone);
            printf("      reason: %s\n", g_failure.c_str());
            expect("what the game is told", available(), g_real ? "available=1 max=1" : "available=0 max=0");
            const int n = builds();
            expect("builds tried", std::to_string(n), "1");
            g.swapchain(1280, 720, RGBA8);
            expect("another size", g.settle(), gone);
            expect("builds after the first", std::to_string(builds() - n), "0");
            g.release();
            g.create();
            expect("new feature", g.real(), g_host ? gone : "no feature");
            g.release();
            printf(g_bad ? "RECOVERY: %d FAILED\n" : "RECOVERY: ALL OK\n", g_bad);
            return g_bad != 0;
        }

        if (g_host && !outputs) {
            const std::string opti = g_real ? "OptiScaler's, generated" : "OptiScaler's";
            const std::string own = available();
            printf("-- OpenFG.asi, preset A: 3840x2160, then 1920x1080, RGBA16F and back\n");
            g.swapchain(3840, 2160, RGBA8);
            g.create();
            expect("A 4K", g.settle(), opti);
            expect("A 4K: builds for four real frames", std::to_string(builds()), "1");
            printf("      what the game is told: %s, then %s\n", own.c_str(), available().c_str());
            expect("A 4K, 2X", g.settle(4, 1), opti);
            g.release();
            g.create();
            expect("A 4K, new feature", g.settle(), opti);
            expect("A 4K, new feature: builds", std::to_string(builds()), "1");
            g.swapchain(1920, 1080, RGBA8);
            expect("A 1080p, same feature", g.settle(), "generated");
            expect("A 1080p: what the game is told", available(), own);
            g.swapchain(1920, 1080, FP16);
            expect("A RGBA16F", g.settle(), opti);
            g.swapchain(1920, 1080, RGBA8);
            expect("A RGBA8", g.settle(), "generated");
            const int n = builds();
            for (int i = 0; i < 6; ++i) {
                g.swapchain(3840, 2160, RGBA8);
                expect("A 4K again", g.settle(), opti);
                g.swapchain(1920, 1080, RGBA8);
                expect("A 1080p again", g.settle(), "generated");
            }
            expect("builds for the six returns", std::to_string(builds() - n), "6");
        } else if (!outputs) {
            printf("-- preset A at 3840x2160, then C from the menu\n");
            g.swapchain(3840, 2160, RGBA8);
            g.create();
            expect("A 4K", g.settle(), "repeated");
            printf("      reason: %s\n", g_failure.c_str());
            expect("A 4K: builds for four real frames", std::to_string(g_builds), "1");
            expect("A 4K: what the game is told", available(), "available=1 max=2");
            menu_preset('C');
            expect("C 4K, same feature", g.settle(), "generated");

            printf("-- the game makes its feature again while refused\n");
            menu_preset('A');
            g.settle();
            g.release();
            g.create();
            menu_preset('C');
            expect("C 4K, new feature", g.settle(), "generated");

            printf("-- preset A: a smaller window\n");
            menu_preset('A');
            g.settle();
            g.swapchain(1920, 1080, RGBA8);
            expect("A 1080p", g.settle(), "generated");
            expect("A 1080p: what the game is told", available(), "available=1 max=2");

            printf("-- preset A on RGBA16F, then C, then A on RGBA8\n");
            g.swapchain(1920, 1080, FP16);
            expect("A RGBA16F", g.settle(), "repeated");
            printf("      reason: %s\n", g_failure.c_str());
            menu_preset('C');
            expect("C RGBA16F", g.settle(), "generated");
            menu_preset('A');
            g.settle();
            g.swapchain(1920, 1080, RGBA8);
            expect("A RGBA8", g.settle(), "generated");
            menu_preset('C');
            expect("C RGBA8", g.settle(), "generated");

            printf("-- \"Up to 2X\" picked while the game goes on at 3X\n");
            menu_max(1);
            expect("first generated frame", g.settle(), "generated");
            expect("the second one shows the real frame", g.shows(1), "no");
            menu_max(2);
            g.settle();
        } else {
            g.swapchain(1920, 1080, RGBA8);
            g.create();
            if (memory) {
                printf("-- no memory for the first build\n");
                patch_committed(g.dev);
                g_no_memory = true;
                expect("no memory", g.real(), g_real ? "OptiScaler's, generated" : g_host ? "OptiScaler's" : "repeated");
                g_no_memory = false;
                printf("      reason: %s\n", g_failure.c_str());
                if (g_host) {
                    const int n = builds();
                    expect("memory again, the same size", g.settle(), g_real ? "OptiScaler's, generated" : "OptiScaler's");
                    expect("builds within the minute", std::to_string(builds() - n), "0");
                    Sleep(61000);
                }
                else g.release(), g.create();
            }
            expect("C RGBA8", g.settle(), "generated");
        }

        for (const bool both : {true, false}) {
            printf("-- %s smaller than the backbuffer\n", both ? "both outputs" : "only the second output");
            g.outputs(both ? 1280 : 1920, both ? 720 : 1080, 1280, 720, RGBA8);
            const int n = builds();
            for (int i = 0; i < 30; ++i) g.real();
            expect("builds in 30 real frames", std::to_string(builds() - n), "0");
            expect("the smaller output shows this real frame", g.shows(both ? 0 : 1), "yes");
            g.outputs(1920, 1080, 1920, 1080, RGBA8);
            if (both) expect("right size again, no history over the skipped frames", g.real(), "repeated");
            expect("outputs of the right size again", g.settle(1), "generated");
        }

        for (const bool sizes : {false, true}) {
            printf("-- the second output smaller, %s\n", sizes ? "another size every frame" : "3X and 2X in turns");
            g.outputs(1920, 1080, 1280, 720, RGBA8);
            const int n = builds();
            for (int i = 0; i < 16; ++i) {
                if (sizes) g.outputs(1920, 1080, 1280 + 16 * i, 720, RGBA8);
                g.real(sizes || i % 2 ? 2 : 1);
            }
            expect("builds in 16 real frames", std::to_string(builds() - n), "0");
            g.outputs(1920, 1080, 1920, 1080, RGBA8);
            expect("outputs of the right size again", g.settle(1), "generated");
        }

        g.release();
        if (!g_host) proc<decltype(&Game::shutdown_t)>("NVSDK_NGX_D3D12_Shutdown")();
        printf(g_bad ? "RECOVERY: %d FAILED\n" : "RECOVERY: ALL OK\n", g_bad);
        return g_bad != 0;
    } catch (const std::exception& e) {
        printf("RECOVERY: stopped: %s\n", e.what());
        return 1;
    }
}
