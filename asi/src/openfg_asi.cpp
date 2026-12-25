// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 OpenNR
//
// openfg-amd.asi: Self-contained native OptiScaler v3 plugin providing OpenFG via
// RegisterProvider("OpenFG", OptiProvider_Dlssg, ...) with statically compiled core engine
// and embedded SPIR-V shaders. Zero external runtime.dll, zero NGX MinHook interception.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <dxgi.h>

#include "gpu.hpp"
#include "ofg_ngx_abi.hpp"
#include "ofg_path_u8.hpp"
#include "ofg_settings.hpp"
#include "openfg_api.h"
#include "optiscaler_plugin.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifndef OPENFG_BUILD_STAMP
#define OPENFG_BUILD_STAMP "dev"
#endif

#ifdef _MSC_VER
#include <intrin.h>
#define OFG_RETURN_ADDRESS() _ReturnAddress()
#else
#define OFG_RETURN_ADDRESS() __builtin_return_address(0)
#endif

namespace fs = std::filesystem;

namespace {

constexpr unsigned kHandleBase = 0x4F464700u;   // "OFG"
constexpr D3D12_RESOURCE_STATES kBackbufferState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
constexpr D3D12_RESOURCE_STATES kInputState = D3D12_RESOURCE_STATE_COPY_DEST;
constexpr D3D12_RESOURCE_STATES kOutputState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

HMODULE g_self = nullptr;
std::once_flag g_init_once;
std::atomic<bool> g_asi_ready{false};
std::atomic<bool> g_blocked{false};   // OpenFG cannot run here (GPU, driver, weights): off for the session
std::atomic<bool> g_ngx_inited{false};
std::atomic<unsigned> g_next_handle_id{kHandleBase};

std::mutex g_ngx_m;
ID3D12Device* g_init_device = nullptr;
std::vector<std::wstring> g_ngx_feature_paths;

std::mutex g_dlssg_m;
std::wstring g_dlssg;
std::string g_dlssg_shown;
ULONGLONG g_dlssg_missed_at = 0;
size_t g_dlssg_paths_then = 0;

std::string file_version_w(const std::wstring& path) {
    DWORD dummy = 0;
    const DWORD n = GetFileVersionInfoSizeW(path.c_str(), &dummy);
    if (!n || n > (4u << 20)) return {};
    std::vector<uint8_t> buf(n);
    VS_FIXEDFILEINFO* fi = nullptr;
    UINT len = 0;
    if (!GetFileVersionInfoW(path.c_str(), 0, n, buf.data()) ||
        !VerQueryValueW(buf.data(), L"\\", reinterpret_cast<void**>(&fi), &len) || !fi) {
        return {};
    }
    char v[64];
    snprintf(v, sizeof v, "%u.%u.%u.%u", HIWORD(fi->dwFileVersionMS), LOWORD(fi->dwFileVersionMS),
             HIWORD(fi->dwFileVersionLS), LOWORD(fi->dwFileVersionLS));
    return v;
}

std::wstring find_dlssg() {
    std::lock_guard<std::mutex> l(g_dlssg_m);
    if (!g_dlssg.empty()) return g_dlssg;

    std::vector<std::wstring> ngx_paths;
    {
        std::lock_guard<std::mutex> nl(g_ngx_m);
        ngx_paths = g_ngx_feature_paths;
    }

    const ULONGLONG now = GetTickCount64();
    if (g_dlssg_missed_at && (now - g_dlssg_missed_at) < 3000 && g_dlssg_paths_then == ngx_paths.size()) {
        return {};
    }
    g_dlssg_missed_at = now;
    g_dlssg_paths_then = ngx_paths.size();

    const ofg::asi::Settings cfg = ofg::asi::current_settings();
    std::error_code ec;
    struct Found {
        std::wstring path;
        const char* source = "";
    };
    Found hit;

    auto try_file = [&](const fs::path& p, const char* src) -> bool {
        if (!hit.path.empty()) return true;
        if (p.empty()) return false;
        if (fs::is_regular_file(p, ec)) {
            hit = {p.wstring(), src};
            return true;
        }
        return false;
    };
    auto try_dir = [&](const fs::path& d, const char* src) -> bool {
        if (!hit.path.empty() || d.empty()) return !hit.path.empty();
        return try_file(d / L"nvngx_dlssg.dll", src);
    };

    // 1. Explicit [Plugin.openfg-amd] DlssgPath (file or directory)
    if (!cfg.dlssg_path.empty()) {
        const fs::path p = ofg::u8::path(cfg.dlssg_path);
        if (!try_file(p, "Plugin.openfg-amd DlssgPath")) {
            try_dir(p, "Plugin.openfg-amd DlssgPath");
        }
    }

    // 2. NGX Init PathListInfo paths (Streamline / game passed)
    for (const auto& p : ngx_paths) {
        if (try_dir(p, "NGX Init PathListInfo")) break;
    }

    // 3. OptiScaler folder & plugin folder
    try_dir(ofg::asi::host_dir_w(), "OptiScaler folder");
    try_dir(ofg::asi::self_dir_w(), "plugin folder");

    // 4. Already loaded nvngx_dlssg.dll in process
    if (hit.path.empty()) {
        if (HMODULE m = GetModuleHandleW(L"nvngx_dlssg.dll")) {
            wchar_t p[MAX_PATH * 4] = {};
            if (GetModuleFileNameW(m, p, DWORD(std::size(p)))) try_file(p, "loaded in process");
        }
    }

    // 5. Game executable folder
    wchar_t exe[MAX_PATH * 4] = {};
    if (GetModuleFileNameW(nullptr, exe, DWORD(std::size(exe)))) {
        const fs::path exe_dir = fs::path(exe).parent_path();
        try_dir(exe_dir, "game exe folder");

        // 6. Bounded game tree search (e.g. Unreal Engine Streamline plugin folder)
        if (hit.path.empty()) {
            fs::path top = exe_dir;
            for (int i = 0; i < 3 && top.has_parent_path() && top.parent_path() != top; ++i) top = top.parent_path();
            size_t visited = 0;
            for (auto it = fs::recursive_directory_iterator(top, fs::directory_options::skip_permission_denied, ec);
                 it != fs::recursive_directory_iterator() && visited < 40000; it.increment(ec), ++visited) {
                if (ec) break;
                if (it.depth() > 8) {
                    it.disable_recursion_pending();
                    continue;
                }
                if (_wcsicmp(it->path().filename().c_str(), L"nvngx_dlssg.dll") == 0) {
                    if (try_file(it->path(), "game folder")) break;
                }
            }
        }
    }

    if (hit.path.empty()) return {};

    const std::string ver = file_version_w(hit.path);
    g_dlssg = hit.path;
    g_dlssg_shown = "nvngx_dlssg.dll " + (ver.empty() ? std::string("(no version)") : ver) + " (" + hit.source + ")";
    ofg::asi::log_msg(OptiLog_Info, "found nvngx_dlssg.dll %s (%s): %s",
                      ver.empty() ? "(no version)" : ver.c_str(), hit.source, ofg::u8::narrow(hit.path).c_str());
    return g_dlssg;
}

std::string weights_shown() {
    std::lock_guard<std::mutex> l(g_dlssg_m);
    return g_dlssg_shown;
}

DXGI_FORMAT plain_format(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default: return f;
    }
}

const char* preset_name(uint32_t p) { return p == OFG_PRESET_A ? "A" : "C"; }

void runtime_log(int level, const char* msg) {
    const OptiLogLevel ol = level >= 2 ? OptiLog_Error : level == 1 ? OptiLog_Warn : OptiLog_Info;
    ofg::asi::log_msg(ol, "[core] %s", msg ? msg : "");
}

// Balanced resource copy: leaves both dst and src in their exact entry states. Of textures of different sizes, the
// part both have; another format has no copy and is left alone.
void copy_resource_balanced(ID3D12GraphicsCommandList* list, ID3D12Resource* dst, D3D12_RESOURCE_STATES dst_state,
                            ID3D12Resource* src, D3D12_RESOURCE_STATES src_state) {
    const auto x = dst->GetDesc(), y = src->GetDesc();
    if (plain_format(x.Format) != plain_format(y.Format)) return;
    D3D12_RESOURCE_BARRIER b[2] = {};
    UINT n = 0;
    auto add = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
        if (from == to) return;
        b[n].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b[n].Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
        ++n;
    };
    add(dst, dst_state, D3D12_RESOURCE_STATE_COPY_DEST);
    add(src, src_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    if (n) list->ResourceBarrier(n, b);
    if (x.Width == y.Width && x.Height == y.Height) {
        list->CopyResource(dst, src);
    } else {
        const D3D12_TEXTURE_COPY_LOCATION to{dst, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}}, from{src, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        const D3D12_BOX box{0, 0, 0, UINT(std::min(x.Width, y.Width)), std::min(x.Height, y.Height), 1};
        list->CopyTextureRegion(&to, 0, 0, 0, &from, &box);
    }
    for (UINT i = 0; i < n; ++i) std::swap(b[i].Transition.StateBefore, b[i].Transition.StateAfter);
    if (n) list->ResourceBarrier(n, b);
}

// Zeroes DLSSG.OutputDisableInterpolation: Streamline drops the generated frame when it is set, and makes its buffer
// again, with whatever the memory held, after every resize.
void clear_disable_interpolation(ID3D12GraphicsCommandList* list, ID3D12Resource* flag, ID3D12Device* device) {
    constexpr UINT64 size = 256;
    static std::mutex m;
    static ID3D12Resource* zeros = nullptr;
    static ID3D12Device* owner = nullptr;
    if (!flag || flag->GetDesc().Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) return;
    std::lock_guard<std::mutex> l(m);
    if (!zeros || owner != device) {
        if (zeros) zeros->Release();
        zeros = nullptr;
        D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_UPLOAD};
        const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, size, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&zeros)))) return;
        // written: the memory can come with garbage
        void* data = nullptr;
        const D3D12_RANGE none{};
        if (FAILED(zeros->Map(0, &none, &data))) {
            zeros->Release();
            zeros = nullptr;
            return;
        }
        memset(data, 0, size);
        zeros->Unmap(0, nullptr);
        owner = device;
    }
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {flag, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST};
    list->ResourceBarrier(1, &b);
    list->CopyBufferRegion(flag, 0, zeros, 0, std::min(flag->GetDesc().Width, size));
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    list->ResourceBarrier(1, &b);
}

enum class Phase { Idle = 0, Building = 1, Ready = 2, Failed = 3 };

struct Feature {
    ID3D12Device* device = nullptr;
    std::mutex m;
    std::condition_variable built;
    std::thread build_thread;   // joinable, NEVER detached!
    Phase phase = Phase::Idle;
    std::string reason;
    std::string gpu_name;
    OfgContext* ctx = nullptr;
    uint64_t build_id = 0;
    uint32_t w = 0, h = 0;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    bool hdr10 = false;
    ofg::asi::Settings build_cfg;
    unsigned opts_gen = 0;
    float gpu_real = 0.f, gpu_gen = 0.f;
    uint32_t status_at = 0;
    bool slot_ready[OFG_SLOTS] = {};
    uint32_t real_frames = 0, slot = 0;
    ID3D12Resource* last_bb = nullptr;
    uint32_t last_index = 0;
    uint32_t last_count = 1;
    bool refused = false;          // the last output did not fit: the real frame repeated until one does (a rebuild cures none)
    bool gap = false;              // a real frame the runtime did not take: the next one starts without history
    bool fatal = false;            // Failed for good, not for this configuration
    uint64_t evals = 0;
    double sum_real = 0.0, sum_gen = 0.0;
    uint32_t timed = 0;

    void join_build_unlocked() {
        std::thread t;
        {
            std::lock_guard<std::mutex> l(m);
            t.swap(build_thread);
        }
        if (t.joinable()) {
            if (ofg::is_process_exiting()) t.detach();   // cannot join under ExitProcess loader lock
            else t.join();
        }
    }

    void teardown() {
        {
            std::lock_guard<std::mutex> l(m);
            ++build_id;
        }
        join_build_unlocked();
        if (ofg::is_process_exiting()) return;
        OfgContext* c = nullptr;
        ID3D12Device* d = nullptr;
        {
            std::lock_guard<std::mutex> l(m);
            c = ctx;
            ctx = nullptr;
            d = device;
            device = nullptr;
        }
        if (c) OfgDestroy(c);
        if (d) d->Release();
    }

    ~Feature() { teardown(); }
};

std::mutex g_features_m;
std::map<unsigned, std::shared_ptr<Feature>> g_features;

void publish_status_locked(const Feature& f) {
    ofg::asi::StatusSnapshot st;
    const Phase phase = f.refused ? Phase::Failed : f.phase;
    st.phase = int(phase);
    st.width = f.w;
    st.height = f.h;
    st.preset = f.build_cfg.preset;
    st.last_count = f.last_count;
    st.hdr10 = f.hdr10;
    st.sharp_warp = f.build_cfg.sharp_warp;
    st.reflection_guard = f.build_cfg.sharp_warp && f.build_cfg.reflection_guard;
    st.gpu_ms_real = f.gpu_real;
    st.gpu_ms_gen = f.gpu_gen;
    st.evals = f.evals;
    st.gpu_name = f.gpu_name;
    st.weights_info = weights_shown();
    if (phase == Phase::Failed) st.message = f.reason;
    ofg::asi::update_status(st);
}

// The runtime answers OFG_UNSUPPORTED for a size, format or preset and for a GPU or driver alike: whether plain 1080p
// preset C builds here tells them apart.
bool runs_here(OfgCreateInfo ci) {
    ci.width = 1920, ci.height = 1080, ci.format = DXGI_FORMAT_R8G8B8A8_UNORM, ci.color_space = 0, ci.preset = OFG_PRESET_C;
    OfgContext* ctx = nullptr;
    if (OfgCreate(&ci, &ctx) != OFG_OK) return false;
    OfgDestroyNow(ctx);
    return true;
}

std::atomic<bool> g_runs{false};   // a build worked in this session: a refusal is about the configuration

// Called with f->m held. Joins any finished prior build thread safely (temporarily releasing lock if needed).
void start_build(const std::shared_ptr<Feature>& f, std::unique_lock<std::mutex>& lk,
                 uint32_t w, uint32_t h, DXGI_FORMAT fmt, bool hdr10) {
    std::thread old_thread;
    old_thread.swap(f->build_thread);
    if (old_thread.joinable()) {
        ++f->build_id;
        lk.unlock();
        if (ofg::is_process_exiting()) old_thread.detach();
        else old_thread.join();
        lk.lock();
    }

    if (f->ctx) {
        OfgDestroy(f->ctx);
        f->ctx = nullptr;
    }
    std::fill(std::begin(f->slot_ready), std::end(f->slot_ready), false);
    f->w = w;
    f->h = h;
    f->fmt = fmt;
    f->hdr10 = hdr10;
    f->phase = Phase::Building;
    f->reason.clear();
    f->refused = f->gap = false;
    f->fatal = false;
    f->opts_gen = ofg::asi::settings_generation();
    f->build_cfg = ofg::asi::current_settings();
    f->status_at = 0;
    const uint64_t id = ++f->build_id;
    const std::wstring dll = find_dlssg();
    const ofg::asi::Settings cfg = f->build_cfg;

    if (dll.empty()) {
        f->phase = Phase::Failed;
        f->fatal = true;
        f->reason = "nvngx_dlssg.dll not found (provide via game folder or [Plugin.openfg-amd] DlssgPath)";
        ofg::asi::log_msg(OptiLog_Error, "cannot build OpenFG: %s", f->reason.c_str());
        publish_status_locked(*f);
        return;
    }

    ofg::asi::log_msg(OptiLog_Info, "building OpenFG for %ux%u format %u, preset %s (sharp_warp=%d, guard=%d, ui_recompose=%u, hdr10=%d)",
                      w, h, unsigned(fmt), preset_name(cfg.preset), cfg.sharp_warp, cfg.reflection_guard, cfg.ui_recompose, hdr10);
    publish_status_locked(*f);

    f->device->AddRef();
    ID3D12Device* dev = f->device;
    f->build_thread = std::thread([f, dev, id, w, h, fmt, hdr10, dll, cfg]() {
        OfgContext* ctx = nullptr;
        OfgResult r = OFG_ERROR;
        std::string err_msg;
        std::string gpu_name;
        if (!ofg::is_process_exiting()) {
            OfgCreateInfo ci{};
            ci.size = sizeof ci;
            ci.device = dev;
            ci.width = w;
            ci.height = h;
            ci.format = uint32_t(fmt);
            ci.dlssg_dll = dll.c_str();
            ci.shader_dir = nullptr;   // use embedded precompiled SPIR-V shaders
            ci.log = runtime_log;
            ci.preset = cfg.preset;
            ci.candidate_blend = cfg.sharp_warp ? 0.25f : 0.f;
            ci.hdr_space = cfg.hdr_pq ? 1 : 0;
            ci.ui_recompose = cfg.ui_recompose;
            ci.color_space = hdr10 ? 1 : 0;
            ci.estimate_camera = cfg.estimate_camera ? 1 : 0;
            ci.hdr_paper_white = cfg.hdr_paper_white;
            ci.cubic_warp = cfg.cubic_warp ? 1 : 0;
            ci.candidate_gate = (cfg.sharp_warp && cfg.reflection_guard) ? 0.02f : 0.f;
            ci.candidate_pick = (cfg.sharp_warp && cfg.reflection_guard) ? 0.2f : 0.f;
            r = OfgCreate(&ci, &ctx);
            if (r == OFG_OK && ctx) {
                OfgInfo inf{sizeof inf};
                if (OfgGetInfo(ctx, &inf) == OFG_OK) gpu_name = inf.gpu_name;
            } else {
                const char* e = OfgGetLastError(nullptr);
                err_msg = (e && *e) ? e : "OfgCreate failed";
                if (r == OFG_UNSUPPORTED && !g_runs && runs_here(ci)) g_runs = true;
            }
        }
        if (!ofg::is_process_exiting()) {
            {
                std::lock_guard<std::mutex> l(f->m);
                if (id != f->build_id) {
                    if (ctx) OfgDestroy(ctx);
                } else if (r != OFG_OK || !ctx) {
                    f->phase = Phase::Failed;
                    const bool memory = err_msg.find("(0x8007000e)") != std::string::npos;   // of the moment, not of the session
                    f->fatal = !memory && (r != OFG_UNSUPPORTED || !g_runs);
                    f->reason = err_msg;
                    ofg::asi::log_msg(OptiLog_Error, "OpenFG build failed: %s", f->reason.c_str());
                    publish_status_locked(*f);
                } else {
                    f->ctx = ctx;
                    g_runs = true;
                    f->gpu_name = gpu_name;
                    f->phase = Phase::Ready;
                    ofg::asi::log_msg(OptiLog_Info, "OpenFG ready at %ux%u (%s)", w, h, gpu_name.c_str());
                    publish_status_locked(*f);
                }
            }
            f->built.notify_all();
            dev->Release();
        }
    });
}

bool record_inputs(Feature& f, ID3D12GraphicsCommandList* list, const NVSDK_NGX_Parameter* p) {
    OfgFrameInputs in{};
    in.size = sizeof in;
    in.depth = {ofg_ngx::get_d3d12(p, "DLSSG.Depth"), uint32_t(kInputState)};
    in.motion_vectors = {ofg_ngx::get_d3d12(p, "DLSSG.MVecs"), uint32_t(kInputState)};
    in.hudless = {ofg_ngx::get_d3d12(p, "DLSSG.HUDLess"), uint32_t(kInputState)};
    in.ui = {ofg_ngx::get_d3d12(p, "DLSSG.UI"), uint32_t(kInputState)};
    if (!in.depth.resource || !in.motion_vectors.resource) return false;
    ofg_ngx::get_uint(p, "DLSSG.DepthSubrectWidth", in.render_width);
    ofg_ngx::get_uint(p, "DLSSG.DepthSubrectHeight", in.render_height);
    unsigned int inverted = 0, reset = 0;
    ofg_ngx::get_uint(p, "DLSSG.DepthInverted", inverted);
    ofg_ngx::get_uint(p, "DLSSG.Reset", reset);
    in.depth_inverted = inverted ? 1u : 0u;
    in.reset = reset || f.gap ? 1u : 0u;
    in.keep = 1;   // index 1 comes next, on this list
    float scale[2] = {};
    ofg_ngx::get_float(p, "DLSSG.MvecScaleX", scale[0]);
    ofg_ngx::get_float(p, "DLSSG.MvecScaleY", scale[1]);
    const auto mv = static_cast<ID3D12Resource*>(in.motion_vectors.resource)->GetDesc();
    const float rw = in.render_width ? float(in.render_width) : float(mv.Width);
    const float rh = in.render_height ? float(in.render_height) : float(mv.Height);
    in.mv_scale[0] = rw > 0.f ? scale[0] / rw : scale[0];
    in.mv_scale[1] = rh > 0.f ? scale[1] / rh : scale[1];
    void* m = nullptr;
    if (NVSDK_NGX_SUCCEED(p->Get("DLSSG.ClipToPrevClip", &m)) && m) memcpy(in.clip_to_prev_clip, m, sizeof in.clip_to_prev_clip);
    m = nullptr;
    if (NVSDK_NGX_SUCCEED(p->Get("DLSSG.PrevClipToClip", &m)) && m) memcpy(in.prev_clip_to_clip, m, sizeof in.prev_clip_to_clip);
    const OfgResult r = OfgRecordFrameInputs(f.ctx, list, f.slot % OFG_SLOTS, &in);
    if (r == OFG_OK) {
        f.slot_ready[f.slot % OFG_SLOTS] = true;
        return true;
    }
    if (r == OFG_ERROR) {
        f.phase = Phase::Failed;
        f.fatal = true;
        f.reason = OfgGetLastError(f.ctx);
        ofg::asi::log_msg(OptiLog_Error, "OfgRecordFrameInputs failed: %s", f.reason.c_str());
    } else if (f.evals < 20 || f.evals % 600 == 0) {
        ofg::asi::log_msg(OptiLog_Warn, "OfgRecordFrameInputs refused: %s", OfgGetLastError(f.ctx));
    }
    return false;
}

void after_generate(Feature& f, OfgResult r, bool real) {
    if (real) f.gap = r != OFG_OK;
    f.refused = r == OFG_BAD_ARGS;
    if (r == OFG_OK) {
        if (!real) return;
        OfgInfo info{sizeof info};
        if (OfgGetInfo(f.ctx, &info) == OFG_OK && info.gpu_ms_real > 0.f) {
            f.gpu_real = info.gpu_ms_real;
            f.gpu_gen = info.gpu_ms_generated;
            f.sum_real += info.gpu_ms_real;
            f.sum_gen += info.gpu_ms_generated;
            if (++f.timed >= 300) {
                ofg::asi::log_msg(OptiLog_Info, "timing: real %.3f ms, gen %.3f ms/frame, count %u, preset %s, %ux%u (%u frames, %u interp)",
                                  f.sum_real / f.timed, f.sum_gen / f.timed, info.last_count, preset_name(info.preset),
                                  f.w, f.h, info.frames, info.interpolated);
                f.timed = 0;
                f.sum_real = 0.0;
                f.sum_gen = 0.0;
            }
        }
        return;
    }
    const std::string error = OfgGetLastError(f.ctx);
    if (r == OFG_ERROR) {
        f.phase = Phase::Failed;
        f.fatal = true;
        ofg::asi::log_msg(OptiLog_Error, "OfgRecordGenerateIndexed failed: %s", error.c_str());
    } else if (error != f.reason) {
        ofg::asi::log_msg(OptiLog_Warn, "OfgRecordGenerateIndexed refused: %s", error.c_str());
    }
    f.reason = error;
}

// ---- NGX Provider callbacks & exports (OptiProvider_Dlssg) ----

NVSDK_NGX_Result OFG_NGX_MSABI cb_current_settings(NVSDK_NGX_Handle*, NVSDK_NGX_Parameter* p) {
    if (!p || !p->vtbl) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    const ofg::asi::Settings cfg = ofg::asi::current_settings();
    const int max_gen = std::clamp(cfg.max_generated, 1, 2);
    p->Set("DLSSG.MustCallEval", 1);
    p->Set("DLSSG.BurstCaptureRunning", 0);
    p->Set("DLSSG.MultiFrameCountMax", g_blocked.load(std::memory_order_acquire) ? 0 : max_gen);
    return NVSDK_NGX_Result_Success;
}

NVSDK_NGX_Result OFG_NGX_MSABI cb_estimate_vram(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
                                                uint32_t, uint32_t, uint32_t, size_t* size) {
    if (size) *size = size_t(300) << 20;
    return NVSDK_NGX_Result_Success;
}

void record_init_device_and_paths(ID3D12Device* dev, const wchar_t* app_data_path,
                                  const NVSDK_NGX_FeatureCommonInfo* info) {
    std::lock_guard<std::mutex> l(g_ngx_m);
    if (dev && dev != g_init_device) {
        if (g_init_device) g_init_device->Release();
        g_init_device = dev;
        g_init_device->AddRef();
    }
    if (info && info->PathListInfo.Path && info->PathListInfo.Length > 0 && info->PathListInfo.Length <= 64) {
        for (unsigned int i = 0; i < info->PathListInfo.Length; ++i) {
            if (info->PathListInfo.Path[i] && *info->PathListInfo.Path[i]) {
                g_ngx_feature_paths.emplace_back(info->PathListInfo.Path[i]);
            }
        }
    }
    if (app_data_path && *app_data_path) {
        g_ngx_feature_paths.emplace_back(app_data_path);
    }
}

NVSDK_NGX_Result OFG_NGX_MSABI provider_d3d12_init_common(const char* fn_name, unsigned long long app_id,
                                                          const wchar_t* app_data_path, ID3D12Device* dev,
                                                          const NVSDK_NGX_FeatureCommonInfo* info,
                                                          NVSDK_NGX_Version sdk_ver) {
    try {
        if (ofg::is_process_exiting()) return NVSDK_NGX_Result_Fail;
        record_init_device_and_paths(dev, app_data_path, info);
        g_ngx_inited.store(true, std::memory_order_release);
        const std::wstring dll = find_dlssg();
        ofg::asi::log_msg(OptiLog_Info, "%s(app=0x%llx, dev=%p, ver=0x%x, dlssg=%s) -> Success",
                          fn_name, app_id, static_cast<void*>(dev), unsigned(sdk_ver),
                          dll.empty() ? "missing" : "found");
        if (dll.empty()) {
            ofg::asi::StatusSnapshot st = ofg::asi::get_status();
            st.message = "nvngx_dlssg.dll not found";
            ofg::asi::update_status(st);
        }
        return NVSDK_NGX_Result_Success;
    } catch (...) {
        return NVSDK_NGX_Result_Fail;
    }
}

// OptiScaler calls a DLSSG provider as the feature DLL: D3D12_Init without feature info, D3D12_Init_Ext with an
// NVSDK_NGX_Parameter* last (Nvngx_DllProxy.cpp), neither carries NVSDK_NGX_FeatureCommonInfo; find_dlssg() searches the
// other places.
NVSDK_NGX_Result OFG_NGX_MSABI provider_d3d12_init(unsigned long long app_id, const wchar_t* app_data_path,
                                                   ID3D12Device* dev, NVSDK_NGX_Version sdk_ver) {
    return provider_d3d12_init_common("NVSDK_NGX_D3D12_Init", app_id, app_data_path, dev, nullptr, sdk_ver);
}

NVSDK_NGX_Result OFG_NGX_MSABI provider_d3d12_init_ext(unsigned long long app_id, const wchar_t* app_data_path,
                                                       ID3D12Device* dev, NVSDK_NGX_Version sdk_ver,
                                                       NVSDK_NGX_Parameter*) {
    return provider_d3d12_init_common("NVSDK_NGX_D3D12_Init_Ext", app_id, app_data_path, dev, nullptr, sdk_ver);
}

NVSDK_NGX_Result OFG_NGX_MSABI provider_d3d12_populate_params(NVSDK_NGX_Parameter* p) {
    try {
        if (!p || !p->vtbl) return NVSDK_NGX_Result_FAIL_InvalidParameter;
        const ofg::asi::Settings cfg = ofg::asi::current_settings();
        const int max_gen = std::clamp(cfg.max_generated, 1, 2);
        const bool blocked = !cfg.enabled || g_blocked.load(std::memory_order_acquire);
        bool avail = !blocked;
        if (avail && g_ngx_inited.load(std::memory_order_acquire)) {
            avail = !find_dlssg().empty();
        }
        if (avail) {
            p->Set("FrameGeneration.Available", 1);
            p->Set("FrameGeneration.NeedsUpdatedDriver", 0);
            p->Set("FrameGeneration.FeatureInitResult", 1);
            p->Set("FrameInterpolation.Available", 1);
            p->Set("FrameInterpolation.NeedsUpdatedDriver", 0);
            p->Set("FrameInterpolation.FeatureInitResult", 1);
            p->Set("DLSSG.MultiFrameCountMax", max_gen);
            p->Set("DLSSG.GetCurrentSettingsCallback", reinterpret_cast<void*>(&cb_current_settings));
            p->Set("DLSSG.EstimateVRAMCallback", reinterpret_cast<void*>(&cb_estimate_vram));
        } else {
            p->Set("FrameGeneration.Available", 0);
            p->Set("FrameInterpolation.Available", 0);
            p->Set("DLSSG.MultiFrameCountMax", 0);
        }
        ofg::asi::log_msg(OptiLog_Info, "NVSDK_NGX_D3D12_PopulateParameters_Impl -> Available=%d, MultiFrameCountMax=%d (inited=%d)",
                          avail ? 1 : 0, avail ? max_gen : 0, g_ngx_inited.load() ? 1 : 0);
        return NVSDK_NGX_Result_Success;
    } catch (...) {
        return NVSDK_NGX_Result_Fail;
    }
}

NVSDK_NGX_Result OFG_NGX_MSABI provider_d3d12_get_feat_req(IDXGIAdapter*, const NVSDK_NGX_FeatureDiscoveryInfo* info,
                                                           NVSDK_NGX_FeatureRequirement* out) {
    try {
        if (!info || !out) return NVSDK_NGX_Result_FAIL_InvalidParameter;
        const ofg::asi::Settings cfg = ofg::asi::current_settings();
        if (info->FeatureID != NVSDK_NGX_Feature_FrameGeneration || !cfg.enabled || g_blocked.load(std::memory_order_acquire)) {
            out->FeatureSupported = NVSDK_NGX_FeatureSupportResult_NotImplemented;
            return NVSDK_NGX_Result_FAIL_FeatureNotSupported;
        }
        out->FeatureSupported = NVSDK_NGX_FeatureSupportResult_Supported;
        out->MinHWArchitecture = 0;
        snprintf(out->MinOSVersion, sizeof out->MinOSVersion, "%s", "10.0.10240.16384");
        ofg::asi::log_msg(OptiLog_Info, "NVSDK_NGX_D3D12_GetFeatureRequirements(FeatureID=%d) -> Supported", int(info->FeatureID));
        return NVSDK_NGX_Result_Success;
    } catch (...) {
        return NVSDK_NGX_Result_Fail;
    }
}

NVSDK_NGX_Result OFG_NGX_MSABI provider_d3d12_get_scratch(NVSDK_NGX_Feature feat, const NVSDK_NGX_Parameter*, size_t* size) {
    if (!size) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    if (feat != NVSDK_NGX_Feature_FrameGeneration) return NVSDK_NGX_Result_FAIL_FeatureNotSupported;
    *size = 0;
    return NVSDK_NGX_Result_Success;
}

NVSDK_NGX_Result OFG_NGX_MSABI provider_d3d12_create(ID3D12GraphicsCommandList* list, NVSDK_NGX_Feature feat,
                                                     NVSDK_NGX_Parameter*, NVSDK_NGX_Handle** out_handle) {
    try {
        if (!out_handle) return NVSDK_NGX_Result_FAIL_InvalidParameter;
        *out_handle = nullptr;
        if (ofg::is_process_exiting()) return NVSDK_NGX_Result_Fail;
        if (feat != NVSDK_NGX_Feature_FrameGeneration) return NVSDK_NGX_Result_FAIL_FeatureNotSupported;

        const ofg::asi::Settings cfg = ofg::asi::current_settings();
        if (!cfg.enabled || g_blocked.load(std::memory_order_acquire)) {
            ofg::asi::log_msg(OptiLog_Warn, "NVSDK_NGX_D3D12_CreateFeature refused (enabled=%d, blocked=%d)", cfg.enabled, g_blocked.load());
            return NVSDK_NGX_Result_FAIL_FeatureNotSupported;
        }

        ID3D12Device* dev = nullptr;
        if (list) list->GetDevice(IID_PPV_ARGS(&dev));
        if (!dev) {
            std::lock_guard<std::mutex> l(g_ngx_m);
            if (g_init_device) {
                dev = g_init_device;
                dev->AddRef();
            }
        }
        if (!dev) {
            ofg::asi::log_msg(OptiLog_Error, "NVSDK_NGX_D3D12_CreateFeature failed: no D3D12 device");
            return NVSDK_NGX_Result_FAIL_InvalidParameter;
        }

        auto f = std::make_shared<Feature>();
        f->device = dev;
        const unsigned id = g_next_handle_id.fetch_add(1, std::memory_order_relaxed);
        auto* h = new NVSDK_NGX_Handle{id};
        {
            std::lock_guard<std::mutex> l(g_features_m);
            g_features[id] = f;
        }
        *out_handle = h;
        ofg::asi::log_msg(OptiLog_Info, "NVSDK_NGX_D3D12_CreateFeature(FrameGeneration) -> Success (handle=0x%X, max=%dX)",
                          id, std::clamp(cfg.max_generated, 1, 2) + 1);
        return NVSDK_NGX_Result_Success;
    } catch (...) {
        return NVSDK_NGX_Result_Fail;
    }
}

NVSDK_NGX_Result OFG_NGX_MSABI provider_d3d12_evaluate(ID3D12GraphicsCommandList* list, const NVSDK_NGX_Handle* handle,
                                                       NVSDK_NGX_Parameter* p, PFN_NVSDK_NGX_ProgressCallback) {
    try {
        if (ofg::is_process_exiting()) return NVSDK_NGX_Result_Fail;
        if (!list || !handle || !p || !p->vtbl) return NVSDK_NGX_Result_FAIL_InvalidParameter;

        std::shared_ptr<Feature> f;
        {
            std::lock_guard<std::mutex> l(g_features_m);
            auto it = g_features.find(handle->Id);
            if (it == g_features.end()) return NVSDK_NGX_Result_FAIL_FeatureNotFound;
            f = it->second;
        }

        std::unique_lock<std::mutex> lk(f->m);
        ID3D12Resource* bb = ofg_ngx::get_d3d12(p, "DLSSG.Backbuffer");
        ID3D12Resource* out = ofg_ngx::get_d3d12(p, "DLSSG.OutputInterpolated");
        if (!bb || !out) {
            ofg::asi::log_msg(OptiLog_Error, "NVSDK_NGX_D3D12_EvaluateFeature: missing DLSSG.Backbuffer or DLSSG.OutputInterpolated");
            return NVSDK_NGX_Result_FAIL_MissingInput;
        }

        clear_disable_interpolation(list, ofg_ngx::get_d3d12(p, "DLSSG.OutputDisableInterpolation"), f->device);

        const ofg::asi::Settings cfg = ofg::asi::current_settings();
        unsigned int index = 1, count = 1;
        const bool has_index = ofg_ngx::get_uint(p, "DLSSG.MultiFrameIndex", index);
        ofg_ngx::get_uint(p, "DLSSG.MultiFrameCount", count);
        if (!has_index) index = (bb == f->last_bb) ? (f->last_index + 1) : 1;
        count = std::clamp<unsigned>(std::max(count, index), 1u, OFG_MAX_GENERATED);
        index = std::clamp<unsigned>(index, 1u, count);
        f->last_bb = bb;
        f->last_index = index;
        f->last_count = count;
        ++f->evals;

        if (index == 1) {
            f->slot = f->real_frames++;
            f->slot_ready[f->slot % OFG_SLOTS] = false;
            const auto d = bb->GetDesc();
            const DXGI_FORMAT fmt = plain_format(d.Format);
            unsigned int hdr = 0;
            ofg_ngx::get_uint(p, "DLSSG.ColorBuffersHDR", hdr);
            const bool hdr10 = (fmt == DXGI_FORMAT_R10G10B10A2_UNORM) && hdr && !cfg.hdr_pq;
            const bool same = (f->w == uint32_t(d.Width) && f->h == d.Height && f->fmt == fmt && f->hdr10 == hdr10);
            // a refusal holds for these sizes, formats and options only: any change builds again
            const bool dead = f->phase == Phase::Failed && f->fatal;
            const bool changed = ((f->phase == Phase::Ready || f->phase == Phase::Failed) && f->opts_gen != ofg::asi::settings_generation());
            if (!dead && (f->phase == Phase::Idle || (f->phase != Phase::Building && !same) || changed)) {
                start_build(f, lk, uint32_t(d.Width), d.Height, fmt, hdr10);
            }
            if (f->phase == Phase::Building && cfg.wait_for_build) {
                f->built.wait(lk, [&] { return f->phase != Phase::Building || ofg::is_process_exiting(); });
            }
            if (f->phase == Phase::Failed) publish_status_locked(*f);
            if (f->phase == Phase::Failed && f->fatal) {
                g_blocked.store(true, std::memory_order_release);
                return NVSDK_NGX_Result_FAIL_UnableToInitializeFeature;
            }   // a refused configuration: the real frame again below, as while building
            if (f->phase == Phase::Ready && f->ctx) {
                record_inputs(*f, list, p);
            }
        }

        bool made = false;
        uint32_t interp = 0;
        if (f->phase == Phase::Ready && f->ctx && (index > 1 || f->slot_ready[f->slot % OFG_SLOTS])) {
            if (index == 1) f->slot_ready[f->slot % OFG_SLOTS] = false;
            const OfgTexture tb{bb, uint32_t(kBackbufferState)};
            const OfgTexture to{out, uint32_t(kOutputState)};
            const OfgResult r = OfgRecordGenerateIndexed(f->ctx, list, f->slot % OFG_SLOTS, &tb, &to, index, count, &interp);
            after_generate(*f, r, index == 1);
            made = (r == OFG_OK);
            if (!made) publish_status_locked(*f);
            if (f->phase == Phase::Failed) {
                g_blocked.store(true, std::memory_order_release);
                return NVSDK_NGX_Result_Fail;
            }
        }
        if (!made) {
            copy_resource_balanced(list, out, kOutputState, bb, kBackbufferState);
        }
        if (ID3D12Resource* real = ofg_ngx::get_d3d12(p, "DLSSG.OutputReal")) {
            copy_resource_balanced(list, real, kOutputState, bb, kBackbufferState);
        }

        if (made && index == 1 && f->real_frames >= f->status_at) {
            f->status_at = f->real_frames + 30;
            publish_status_locked(*f);
        }
        if (f->evals <= 5 || f->evals % 6000 == 0) {
            ofg::asi::log_msg(OptiLog_Info, "NVSDK_NGX_D3D12_EvaluateFeature #%llu (handle=0x%X, idx=%u/%u, made=%d, interp=%u)",
                              (unsigned long long)f->evals, handle->Id, index, count, made ? 1 : 0, interp);
        }
        return NVSDK_NGX_Result_Success;
    } catch (...) {
        return NVSDK_NGX_Result_Fail;
    }
}

NVSDK_NGX_Result OFG_NGX_MSABI provider_d3d12_release(NVSDK_NGX_Handle* handle) {
    try {
        if (!handle) return NVSDK_NGX_Result_FAIL_InvalidParameter;
        std::shared_ptr<Feature> f;
        {
            std::lock_guard<std::mutex> l(g_features_m);
            auto it = g_features.find(handle->Id);
            if (it == g_features.end()) return NVSDK_NGX_Result_FAIL_FeatureNotFound;
            f = std::move(it->second);
            g_features.erase(it);
        }
        const unsigned id = handle->Id;
        const uint64_t evals = f ? f->evals : 0;
        if (f) f->teardown();
        delete handle;
        ofg::asi::log_msg(OptiLog_Info, "NVSDK_NGX_D3D12_ReleaseFeature(handle=0x%X) -> Success (after %llu evals)",
                          id, (unsigned long long)evals);
        return NVSDK_NGX_Result_Success;
    } catch (...) {
        return NVSDK_NGX_Result_Fail;
    }
}

void shutdown_features(ID3D12Device* filter_dev) {
    std::vector<std::shared_ptr<Feature>> list;
    {
        std::lock_guard<std::mutex> l(g_features_m);
        for (auto it = g_features.begin(); it != g_features.end();) {
            if (!filter_dev || (it->second && it->second->device == filter_dev)) {
                list.push_back(std::move(it->second));
                it = g_features.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto& f : list) {
        if (f) f->teardown();
    }
    if (!ofg::is_process_exiting()) {
        ofg::drain_retired_contexts(2000);
        std::lock_guard<std::mutex> nl(g_ngx_m);
        if (g_init_device && (!filter_dev || g_init_device == filter_dev)) {
            g_init_device->Release();
            g_init_device = nullptr;
        }
    }
}

NVSDK_NGX_Result OFG_NGX_MSABI provider_d3d12_shutdown() {
    try {
        ofg::asi::log_msg(OptiLog_Info, "NVSDK_NGX_D3D12_Shutdown()");
        ofg::asi::flush_pending_font();
        shutdown_features(nullptr);
        return NVSDK_NGX_Result_Success;
    } catch (...) {
        return NVSDK_NGX_Result_Fail;
    }
}

NVSDK_NGX_Result OFG_NGX_MSABI provider_d3d12_shutdown1(ID3D12Device* dev) {
    try {
        ofg::asi::log_msg(OptiLog_Info, "NVSDK_NGX_D3D12_Shutdown1(dev=%p)", static_cast<void*>(dev));
        ofg::asi::flush_pending_font();
        shutdown_features(dev);
        return NVSDK_NGX_Result_Success;
    } catch (...) {
        return NVSDK_NGX_Result_Fail;
    }
}

void* openfg_provider_get_proc(void*, const char* export_name) {
    if (!export_name) return nullptr;
    void* fn = nullptr;
    if (std::strcmp(export_name, "NVSDK_NGX_D3D12_Init") == 0)
        fn = reinterpret_cast<void*>(&provider_d3d12_init);
    else if (std::strcmp(export_name, "NVSDK_NGX_D3D12_Init_Ext") == 0)
        fn = reinterpret_cast<void*>(&provider_d3d12_init_ext);
    else if (std::strcmp(export_name, "NVSDK_NGX_D3D12_Shutdown") == 0)
        fn = reinterpret_cast<void*>(&provider_d3d12_shutdown);
    else if (std::strcmp(export_name, "NVSDK_NGX_D3D12_Shutdown1") == 0)
        fn = reinterpret_cast<void*>(&provider_d3d12_shutdown1);
    else if (std::strcmp(export_name, "NVSDK_NGX_D3D12_GetScratchBufferSize") == 0)
        fn = reinterpret_cast<void*>(&provider_d3d12_get_scratch);
    else if (std::strcmp(export_name, "NVSDK_NGX_D3D12_CreateFeature") == 0)
        fn = reinterpret_cast<void*>(&provider_d3d12_create);
    else if (std::strcmp(export_name, "NVSDK_NGX_D3D12_ReleaseFeature") == 0)
        fn = reinterpret_cast<void*>(&provider_d3d12_release);
    else if (std::strcmp(export_name, "NVSDK_NGX_D3D12_GetFeatureRequirements") == 0)
        fn = reinterpret_cast<void*>(&provider_d3d12_get_feat_req);
    else if (std::strcmp(export_name, "NVSDK_NGX_D3D12_EvaluateFeature") == 0)
        fn = reinterpret_cast<void*>(&provider_d3d12_evaluate);
    else if (std::strcmp(export_name, "NVSDK_NGX_D3D12_PopulateParameters_Impl") == 0)
        fn = reinterpret_cast<void*>(&provider_d3d12_populate_params);

    if (fn) {
        ofg::asi::log_msg(OptiLog_Debug, "GetProc(\"%s\") -> %p", export_name, fn);
    }
    return fn;
}

void ensure_asi_init(void* caller) {
    std::call_once(g_init_once, [caller]() {
        HMODULE host = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(caller), &host);
        if (!host || host == g_self) host = GetModuleHandleW(nullptr);
        ofg::asi::log_init(host, g_self);
        ofg::asi::log_msg(OptiLog_Info, "openfg-amd.asi v%s (%s) initialized (self-contained, embedded SPIR-V)",
                          OFG_RUNTIME_VERSION, OPENFG_BUILD_STAMP);
        g_asi_ready.store(true, std::memory_order_release);
    });
}

}  // namespace

extern "C" __declspec(dllexport) void InitializeASI() {
    try {
        ensure_asi_init(OFG_RETURN_ADDRESS());
    } catch (...) {
    }
}

extern "C" __declspec(dllexport) bool OptiPluginInit(const OptiPluginApi* api, OptiPlugin* plugin) {
    try {
        ensure_asi_init(OFG_RETURN_ADDRESS());
        return ofg::asi::opti_plugin_init(api, plugin, &openfg_provider_get_proc);
    } catch (...) {
        return false;
    }
}

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = module;
        DisableThreadLibraryCalls(module);
    } else if (reason == DLL_PROCESS_DETACH && reserved != nullptr) {
        // Process termination (ExitProcess): mark exiting and avoid COM calls / thread joins under loader lock.
        ofg::set_process_exiting();
        ofg::asi::flush_pending_font();
        if (g_asi_ready.load(std::memory_order_relaxed)) {
            ofg::asi::log_msg(OptiLog_Info, "openfg-amd.asi process exit (DLL_PROCESS_DETACH)");
            ofg::asi::log_flush();
        }
    } else if (reason == DLL_PROCESS_DETACH) {
        // Explicit FreeLibrary while process is still alive.
        ofg::asi::flush_pending_font();
        shutdown_features(nullptr);
        ofg::asi::log_flush();
    }
    return TRUE;
}
