// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 OpenNR
//
// OpenFG.asi: OpenFG as the game's DLSS Frame Generation under an official OptiScaler (phase 1, D3D12).
//
// The game's Streamline DLSS-G asks NGX for the FrameGeneration feature; under OptiScaler those calls land on
// OptiScaler's NVSDK_NGX_D3D12_* exports (0.9.x: FGInput=Nukems; 10: FGInput=NvngxFG). This plugin hooks those exports
// and answers the FrameGeneration feature itself with the runtime built in; every other feature, and a FrameGeneration
// it cannot serve, goes on to OptiScaler unchanged. Streamline keeps presenting and pacing: one Evaluate per generated
// frame (DLSSG.MultiFrameIndex k of DLSSG.MultiFrameCount N), offered up to 3X (4X and up need our pacer, which only
// lives in our OptiScaler build).
//
// Off in our own OptiScaler build (it carries OpenFgRuntime.dll and the pacer).
//
// Preset, MaxGenerated, SharpWarp and ReflectionGuard are also in the shell's sidebar beside OptiScaler's menu (it opens
// with OptiScaler's menu key, or alone with [Overlay] PanelKey, Ctrl+F10).
#include <onr_asi/asi.h>
#include <onr_asi/ngx.h>
#include <onr_asi/ngx_hooks.h>
#include <onr_asi/nvdll.h>
#include <onr_asi/overlay.h>

#include <d3d12.h>
#include <dxgi.h>

#include "openfg_api.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
namespace ngx = onr_asi::ngx;
using onr_asi::log;

namespace {

constexpr const char* kVersion = "0.3.3";
constexpr unsigned kHandleBase = 0x4F464700;   // "OFG": away from OptiScaler's ids, OpenRR's 0x4F525200, OpenSR's 0x4F535200

// As Streamline's DLSS-G hands its resources to the NGX feature
constexpr auto kBackbufferState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
constexpr auto kInputState = D3D12_RESOURCE_STATE_COPY_DEST;
constexpr auto kOutputState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

struct Settings {
    bool enabled = true;
    uint32_t preset = OFG_PRESET_C;
    int max_generated = 2;          // 3X; Streamline's own pacing of 4X+ holds the present ~200 ms per real frame
    bool sharp_warp = false;        // candidate_blend 0.25; trails in fast motion with a low base frame rate
    uint32_t ui_recompose = 3;      // auto
    bool estimate_camera = true;
    bool cubic_warp = false;
    bool reflection_guard = true;   // candidate_gate 0.02 + candidate_pick 0.2, only with sharp_warp
    bool hdr_pq = false;
    float hdr_paper_white = 200.f;
    std::wstring dlssg_path;        // optional: nvngx_dlssg.dll (or its folder)
    std::wstring data_dir;          // default: openfg beside OptiScaler
    bool wait_for_build = false;    // tests: the first real frame waits for the runtime instead of passing frames on
} g_cfg;

std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring w(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
    return w;
}

std::string narrow(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(size_t(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

void read_settings() {
    auto& c = g_cfg;
    c.enabled = onr_asi::ini_bool("OpenFG", "Enabled", true);
    const std::string p = onr_asi::ini_string("OpenFG", "Preset", "C");
    c.preset = (p == "A" || p == "a" || p == "1") ? OFG_PRESET_A : OFG_PRESET_C;
    c.max_generated = std::clamp(onr_asi::ini_int("OpenFG", "MaxGenerated", 2), 1, 2);
    c.sharp_warp = onr_asi::ini_bool("OpenFG", "SharpWarp", false);
    const std::string ui = onr_asi::ini_string("OpenFG", "UiRecompose", "auto");
    c.ui_recompose = ui == "true" || ui == "1" || ui == "on" ? 1u : ui == "false" || ui == "0" || ui == "off" ? 0u : 3u;
    c.estimate_camera = onr_asi::ini_bool("OpenFG", "EstimateCamera", true);
    c.cubic_warp = onr_asi::ini_bool("OpenFG", "CubicWarp", false);
    c.reflection_guard = onr_asi::ini_bool("OpenFG", "ReflectionGuard", true);
    c.hdr_pq = onr_asi::ini_bool("OpenFG", "HdrPQ", false);
    c.hdr_paper_white = float(onr_asi::ini_int("OpenFG", "HdrPaperWhite", 200));
    c.dlssg_path = widen(onr_asi::ini_string("OpenFG", "DlssgPath", ""));
    c.data_dir = widen(onr_asi::ini_string("OpenFG", "DataPath", ""));
    if (c.data_dir.empty()) c.data_dir = (fs::path(onr_asi::host().dir) / L"openfg").wstring();
    c.wait_for_build = onr_asi::ini_bool("Debug", "WaitForBuild", false);
}

// ---- the panel: these four settings live in the shell's options from start on ----

namespace ui = onr_asi::ui;
int g_opt_preset = -1, g_opt_max = -1, g_opt_sharp = -1, g_opt_guard = -1;
std::atomic<unsigned> g_opts_gen{0};   // bumped by a panel change; a running feature rebuilds at its next real frame

// what a build is made with (the runtime reads them only at creation)
struct BuildOptions {
    uint32_t preset = OFG_PRESET_C;
    bool sharp_warp = false, reflection_guard = false;
    bool operator==(const BuildOptions&) const = default;
};

BuildOptions build_options() {
    // the guard only patches the sharp warp: without it the chain is the DLSS-FG's own
    const bool sharp = ui::option_word(g_opt_sharp) == "true";
    return {uint32_t(ui::option_word(g_opt_preset) == "A" ? OFG_PRESET_A : OFG_PRESET_C), sharp, sharp && ui::option_word(g_opt_guard) == "true"};
}

int max_generated() { return ui::option_word(g_opt_max) == "1" ? 1 : 2; }

void add_options() {
    const auto& c = g_cfg;
    g_opt_preset = ui::add_option({ONR_T("Preset"), "OpenFG", "Preset", {"C", "A"}, {ONR_T("C (FG Lite, fastest)"), ONR_T("A (quality)")},
                                   c.preset == OFG_PRESET_A, "", ONR_T("A looks better and costs about four times the GPU time of C per generated frame.")});
    g_opt_max = ui::add_option({ONR_T("Most generated frames"), "OpenFG", "MaxGenerated", {"2", "1"}, {ONR_T("Up to 3X"), ONR_T("Up to 2X")},
                                c.max_generated == 1,
                                ONR_T("The game reads it when it sets up frame generation: turn the game's frame generation off and on after a change."),
                                ONR_T("3X and 2X follow Streamline's own pacing.")});
    g_opt_sharp = ui::add_option({ONR_T("Sharp warp (experimental)"), "OpenFG", "SharpWarp", {"true", "false"}, {}, !c.sharp_warp, "",
                                  ONR_T("Sharper with a high base frame rate; can leave trails in fast motion or with a low base frame rate.")});
    g_opt_guard = ui::add_option({ONR_T("Reflection guard"), "OpenFG", "ReflectionGuard", {"true", "false"}, {}, !c.reflection_guard, "",
                                  ONR_T("Reflections the game's motion vectors do not move (wet floors, glass) show once instead of twice. Only with Sharp warp."),
                                  g_opt_sharp});
    ui::on_change([](int id, int) {
        if (id != g_opt_max) ++g_opts_gen;   // present thread: the evaluate thread rebuilds
    });
}

// ---- the NGX exports hooked here besides the shell's Create / Evaluate / Release ----

struct FeatureRequirement {
    uint32_t FeatureSupported;   // 0 = supported
    unsigned int MinHWArchitecture;
    char MinOSVersion[255];
};
struct FeatureDiscoveryInfo {
    int SDKVersion;
    int FeatureID;
};
using PfnRequirements = ngx::Result(__cdecl*)(IDXGIAdapter*, const FeatureDiscoveryInfo*, FeatureRequirement*);
using PfnScratch = ngx::Result(__cdecl*)(int, const ngx::Parameter*, size_t*);
using PfnParams = ngx::Result(__cdecl*)(ngx::Parameter**);
using PfnPopulate = ngx::Result(__cdecl*)(ngx::Parameter*);
PfnRequirements o_requirements = nullptr;
PfnScratch o_scratch = nullptr;
PfnParams o_capability = nullptr, o_allocate = nullptr, o_get_params = nullptr;
PfnPopulate o_populate = nullptr;

// ---- where the weights come from: the player's nvngx_dlssg.dll ----

std::mutex g_dlssg_m;
std::wstring g_dlssg;                    // found once
std::string g_dlssg_shown;               // its name, version and where it was found, for the sidebar
std::atomic<bool> g_blocked{false};      // OpenFG cannot run here (GPU, driver, weights): FrameGeneration goes on to OptiScaler

std::wstring find_dlssg() {
    std::lock_guard<std::mutex> l(g_dlssg_m);
    if (!g_dlssg.empty()) return g_dlssg;
    // a miss is looked for again at most every 5 s (the capability queries come often), sooner when NGX Init brought paths
    static ULONGLONG missed_at = 0;
    static size_t paths_then = 0;
    const size_t paths = onr_asi::ngx_init().feature_paths.size();
    if (missed_at && GetTickCount64() - missed_at < 5000 && paths_then == paths) return {};
    missed_at = GetTickCount64(), paths_then = paths;
    onr_asi::DllSearch s{L"nvngx_dlssg.dll", g_cfg.data_dir, {}, g_cfg.dlssg_path};
    const auto found = onr_asi::find_nvidia_dll(s);
    if (found.empty()) return {};
    log("nvngx_dlssg.dll %s (%s): %s", found[0].version.c_str(), found[0].source, narrow(found[0].path).c_str());
    g_dlssg_shown = "nvngx_dlssg.dll " + (found[0].version.empty() ? std::string("(no version)") : found[0].version) + " (" + found[0].source + ")";
    return g_dlssg = found[0].path;
}

bool data_ok() {
    static std::atomic<bool> ok{false};
    static std::atomic<ULONGLONG> checked{0};
    if (ok) return true;
    const ULONGLONG now = GetTickCount64();
    if (checked && now - checked < 5000) return false;
    checked = now;
    std::error_code ec;
    const fs::path d = g_cfg.data_dir;
    ok = fs::is_regular_file(d / L"fill4.spv", ec) && (fs::is_directory(d / L"net", ec) || fs::is_directory(d / L"net-gfx11", ec));
    return ok;
}

// ---- configurations the runtime refused: OptiScaler's frame generation runs until another one comes ----

struct Config {
    uint32_t w = 0, h = 0;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    bool hdr10 = false;
    BuildOptions opts;
    bool operator==(const Config&) const = default;
};
struct Refused {
    Config config;
    std::string reason;    // the runtime's
    ULONGLONG until = 0;   // tick it holds to, 0 = for the session
};
std::mutex g_refused_m;
std::vector<Refused> g_refused;
std::atomic<int> g_no_memory{0};     // builds in a row that found none
std::atomic<uint64_t> g_handed{0};   // g_opts_gen + 1 of the refusal OptiScaler generates for, 0 = none

std::string refusal(const Config& c) {
    std::lock_guard<std::mutex> l(g_refused_m);
    std::erase_if(g_refused, [](const Refused& r) { return r.until && GetTickCount64() > r.until; });
    for (const auto& r : g_refused)
        if (r.config == c) return r.reason;
    return {};
}

bool no_memory(const std::string& error) { return error.find("(0x8007000e)") != std::string::npos; }   // of the moment, not of the session

std::atomic<bool> g_runs{false};   // a build worked in this session: a refusal is about the configuration

// Whether FrameGeneration is offered and taken (files only; the GPU is checked when the runtime is built)
bool usable(std::string* why = nullptr) {
    if (!g_cfg.enabled || g_blocked.load()) {
        if (why) *why = g_blocked ? "OpenFG failed earlier in this session" : "turned off";
        return false;
    }
    static std::atomic<int> logged{0};
    const bool data = data_ok();
    const std::wstring dll = data ? find_dlssg() : std::wstring();
    if (!data || dll.empty()) {
        const std::string w = !data ? "no OpenFG data in " + narrow(g_cfg.data_dir)
                                    : std::string("no nvngx_dlssg.dll found (the network comes from the game's copy)");
        if (logged.exchange(1) != 1) log("FrameGeneration left to OptiScaler: %s", w.c_str());
        if (why) *why = w;
        return false;
    }
    if (logged.exchange(2) != 2) log("FrameGeneration offered by OpenFG");
    return true;
}

// after a refusal the game hears OptiScaler's own answers, until the options change
bool offered() { return usable() && g_handed != uint64_t(g_opts_gen) + 1; }

// ---- one FrameGeneration feature ----

enum class Phase { Idle, Building, Ready, Failed };

struct Feature {
    ID3D12Device* device = nullptr;
    std::mutex m;
    std::condition_variable built;
    Phase phase = Phase::Idle;
    std::string reason;
    OfgContext* ctx = nullptr;
    uint64_t build_id = 0;
    uint32_t w = 0, h = 0;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    bool hdr10 = false;
    BuildOptions opts;
    unsigned opts_gen = 0;
    float gpu_real = 0, gpu_gen = 0;   // last measured, for the panel
    uint32_t status_at = 0;            // real frame of the next panel status
    bool slot_ready[OFG_SLOTS] = {};
    uint32_t real_frames = 0, slot = 0;
    ID3D12Resource* last_bb = nullptr;
    uint32_t last_index = 0;
    bool fatal = false;          // Failed for good, not for this configuration
    bool gap = false;            // a real frame the runtime did not take: the next one starts without history
    ULONGLONG last_eval = 0;     // tick at the end of the last Evaluate
    uint64_t evals = 0;
    double sum_real = 0, sum_gen = 0;
    uint32_t timed = 0;

    ~Feature() {
        if (ctx) OfgDestroy(ctx);   // released 2 s later: lists may still run
        if (device) device->Release();
    }
};

// what the shell holds per handle: the build thread keeps the feature alive too
using FeatureRef = std::shared_ptr<Feature>;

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

Config config_of(ID3D12Resource* bb, const ngx::Parameter* p) {
    const auto d = bb->GetDesc();
    const DXGI_FORMAT fmt = plain_format(d.Format);
    unsigned hdr = 0;
    ngx::get_uint(p, "DLSSG.ColorBuffersHDR", hdr);
    return {uint32_t(d.Width), d.Height, fmt, fmt == DXGI_FORMAT_R10G10B10A2_UNORM && hdr && !g_cfg.hdr_pq, build_options()};
}

// sidebar status lines: "Label\tvalue"
std::string row(const char* label, const std::string& value) { return std::string(label) + "\t" + value + "\n"; }

std::string weights_row() {
    std::lock_guard<std::mutex> l(g_dlssg_m);
    return g_dlssg_shown.empty() ? std::string() : row(ONR_T("Weights"), g_dlssg_shown);
}

void status(const std::string& state, const std::string& detail = {}, const char* detail_label = ONR_T("Reason")) {
    ui::set_status(row(ONR_T("State"), state) + (detail.empty() ? std::string() : row(detail_label, detail)) + weights_row());
}

void runtime_log(int level, const char* msg) { log("%s%s", level >= 2 ? "error: " : level == 1 ? "warning: " : "", msg); }

// The runtime answers OFG_UNSUPPORTED for a size, format or preset and for a GPU or driver alike: whether plain 1080p
// preset C builds here tells them apart.
bool runs_here(OfgCreateInfo ci) {
    ci.width = 1920, ci.height = 1080, ci.format = DXGI_FORMAT_R8G8B8A8_UNORM, ci.color_space = 0, ci.preset = OFG_PRESET_C;
    OfgContext* ctx = nullptr;
    if (OfgCreate(&ci, &ctx) != OFG_OK) return false;
    OfgDestroyNow(ctx);
    return true;
}

// f->m held. announce: a notice when it runs (first build and panel changes, not a resize)
void start_build(const std::shared_ptr<Feature>& f, uint32_t w, uint32_t h, DXGI_FORMAT fmt, bool hdr10, bool announce) {
    if (f->ctx) {
        OfgDestroy(f->ctx);
        f->ctx = nullptr;
    }
    std::fill(std::begin(f->slot_ready), std::end(f->slot_ready), false);
    f->w = w, f->h = h, f->fmt = fmt, f->hdr10 = hdr10;
    f->phase = Phase::Building;
    f->reason.clear();
    f->fatal = false;
    f->opts_gen = g_opts_gen.load();
    f->status_at = 0;
    const BuildOptions o = f->opts = build_options();
    const uint64_t id = ++f->build_id;
    const std::wstring dll = find_dlssg();
    log("building for %ux%u format %u, preset %s (sharp warp %d, reflection guard %d, UI recompose %u, HDR10 %d)", w, h,
        unsigned(fmt), preset_name(o.preset), o.sharp_warp, o.reflection_guard, g_cfg.ui_recompose, hdr10);
    status(std::string("~") + ONR_T("Starting"), std::to_string(w) + "x" + std::to_string(h) + ", preset " + preset_name(o.preset), ONR_T("Building"));
    f->device->AddRef();
    std::thread([f, id, w, h, fmt, hdr10, dll, o, announce] {
        OfgCreateInfo ci{};
        ci.size = sizeof ci;
        ci.device = f->device;
        ci.width = w, ci.height = h, ci.format = uint32_t(fmt);
        ci.dlssg_dll = dll.c_str();
        ci.shader_dir = g_cfg.data_dir.c_str();
        ci.log = runtime_log;
        ci.preset = o.preset;
        ci.candidate_blend = o.sharp_warp ? 0.25f : 0.f;
        ci.hdr_space = g_cfg.hdr_pq ? 1 : 0;
        ci.ui_recompose = g_cfg.ui_recompose;
        ci.color_space = hdr10 ? 1 : 0;
        ci.estimate_camera = g_cfg.estimate_camera ? 1 : 0;
        ci.hdr_paper_white = g_cfg.hdr_paper_white;
        ci.cubic_warp = g_cfg.cubic_warp ? 1 : 0;
        ci.candidate_gate = o.reflection_guard ? 0.02f : 0.f;
        ci.candidate_pick = o.reflection_guard ? 0.2f : 0.f;
        OfgContext* ctx = nullptr;
        const OfgResult r = OfgCreate(&ci, &ctx);
        const std::string error = r == OFG_OK ? "" : OfgGetLastError(nullptr);
        if (r == OFG_OK || (r == OFG_UNSUPPORTED && !g_runs && runs_here(ci))) g_runs = true;
        {
            std::lock_guard<std::mutex> l(f->m);
            if (id != f->build_id) {
                if (ctx) OfgDestroy(ctx);
            } else if (r != OFG_OK) {
                f->phase = Phase::Failed;
                f->fatal = !no_memory(error) && (r != OFG_UNSUPPORTED || !g_runs);
                f->reason = error;
                log("not running: %s", f->reason.c_str());
            } else {
                f->ctx = ctx;
                f->phase = Phase::Ready;
                log("running at %ux%u", w, h);
                if (announce)
                    ui::notify("on: up to %dX, preset %s, sharp warp %s, reflection guard %s", max_generated() + 1, preset_name(o.preset),
                               o.sharp_warp ? "on" : "off", o.reflection_guard ? "on" : "off");
            }
        }
        f->built.notify_all();
        f->device->Release();
    }).detach();
}

void copy(ID3D12GraphicsCommandList* list, ID3D12Resource* dst, D3D12_RESOURCE_STATES dst_state, ID3D12Resource* src,
          D3D12_RESOURCE_STATES src_state) {
    const auto x = dst->GetDesc(), y = src->GetDesc();   // another size: the part both have; another format has no copy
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

ID3D12Resource* resource(const ngx::Parameter* p, const char* key) { return ngx::get_d3d12(p, key); }

// The real-frame half: the inputs into this frame's slot (f->m held). False while not ready.
bool record_inputs(Feature& f, ID3D12GraphicsCommandList* list, const ngx::Parameter* p) {
    OfgFrameInputs in{};
    in.size = sizeof in;
    in.depth = {resource(p, "DLSSG.Depth"), uint32_t(kInputState)};
    in.motion_vectors = {resource(p, "DLSSG.MVecs"), uint32_t(kInputState)};
    in.hudless = {resource(p, "DLSSG.HUDLess"), uint32_t(kInputState)};
    in.ui = {resource(p, "DLSSG.UI"), uint32_t(kInputState)};
    if (!in.depth.resource || !in.motion_vectors.resource) return false;
    ngx::get_uint(p, "DLSSG.DepthSubrectWidth", in.render_width);
    ngx::get_uint(p, "DLSSG.DepthSubrectHeight", in.render_height);
    unsigned inverted = 0, reset = 0;
    ngx::get_uint(p, "DLSSG.DepthInverted", inverted);
    ngx::get_uint(p, "DLSSG.Reset", reset);
    in.depth_inverted = inverted ? 1 : 0;
    in.reset = reset || f.gap ? 1 : 0;
    in.keep = 1;   // index 1 comes next, on this list
    // DLSSG.MvecScale is Streamline's mvecScale times the render size
    float scale[2] = {};
    ngx::get_float(p, "DLSSG.MvecScaleX", scale[0]);
    ngx::get_float(p, "DLSSG.MvecScaleY", scale[1]);
    const auto mv = static_cast<ID3D12Resource*>(in.motion_vectors.resource)->GetDesc();
    const float rw = in.render_width ? float(in.render_width) : float(mv.Width);
    const float rh = in.render_height ? float(in.render_height) : float(mv.Height);
    in.mv_scale[0] = rw > 0 ? scale[0] / rw : scale[0];
    in.mv_scale[1] = rh > 0 ? scale[1] / rh : scale[1];
    void* m = nullptr;
    if (p->Get("DLSSG.ClipToPrevClip", &m) == ngx::kSuccess && m) memcpy(in.clip_to_prev_clip, m, sizeof in.clip_to_prev_clip);
    m = nullptr;
    if (p->Get("DLSSG.PrevClipToClip", &m) == ngx::kSuccess && m) memcpy(in.prev_clip_to_clip, m, sizeof in.prev_clip_to_clip);
    const OfgResult r = OfgRecordFrameInputs(f.ctx, list, f.slot % OFG_SLOTS, &in);
    if (r == OFG_OK) return f.slot_ready[f.slot % OFG_SLOTS] = true;
    if (r == OFG_ERROR) {
        f.phase = Phase::Failed;
        f.fatal = true;
        f.reason = OfgGetLastError(f.ctx);
        log("inputs failed, OpenFG off: %s", f.reason.c_str());
    } else if (f.evals < 50 || f.evals % 600 == 0) {
        log("inputs refused: %s", OfgGetLastError(f.ctx));
    }
    return false;
}

// After a generation (f->m held)
void after_generate(Feature& f, OfgResult r, bool real) {
    if (r == OFG_OK) {
        if (!real) return;
        OfgInfo info{sizeof info};
        if (OfgGetInfo(f.ctx, &info) == OFG_OK && info.gpu_ms_real > 0.f) {
            f.gpu_real = info.gpu_ms_real, f.gpu_gen = info.gpu_ms_generated;
            f.sum_real += info.gpu_ms_real, f.sum_gen += info.gpu_ms_generated;
            if (++f.timed >= 300) {
                log("timing: real %.3f ms, generated %.3f ms/frame, count %u, preset %s, %ux%u (%u frames, %u interpolated)",
                    f.sum_real / f.timed, f.sum_gen / f.timed, info.last_count, preset_name(info.preset), f.w, f.h, info.frames,
                    info.interpolated);
                f.timed = 0, f.sum_real = f.sum_gen = 0;
            }
        }
        return;
    }
    // an output that does not fit is refused until one does: a rebuild cures none
    const std::string error = OfgGetLastError(f.ctx);
    if (r == OFG_ERROR) {
        f.phase = Phase::Failed;
        f.fatal = true;
        log("generation failed, OpenFG off: %s", error.c_str());
    } else if (error != f.reason) {
        log("generation refused: %s", error.c_str());
    }
    f.reason = error;
    if (r != OFG_ERROR) status(std::string("!") + ONR_T("Not running with these settings"), f.reason);
}

// ---- the feature, through the shell's NGX hooks ----

void* fg_create(ID3D12GraphicsCommandList* list, ngx::Parameter*, std::string& why) {
    if (!usable(&why)) {
        status(std::string("!") + ONR_T("Not used: OptiScaler's frame generation runs"), why);
        return nullptr;
    }
    ID3D12Device* dev = nullptr;
    if (list) list->GetDevice(IID_PPV_ARGS(&dev));
    else if ((dev = onr_asi::ngx_init().device)) dev->AddRef();
    if (!dev) {
        why = "no D3D12 device";
        return nullptr;
    }
    auto f = std::make_shared<Feature>();
    f->device = dev;
    log("FrameGeneration: OpenFG generates, Streamline presents, up to %dX", max_generated() + 1);
    return new FeatureRef(std::move(f));
}

void fg_release(void* ctx) {
    auto* ref = static_cast<FeatureRef*>(ctx);
    bool failed;
    {
        std::lock_guard<std::mutex> l((*ref)->m);
        ++(*ref)->build_id;   // a build still running drops its context
        failed = (*ref)->phase == Phase::Failed;
        log("FrameGeneration released after %llu calls", (unsigned long long)(*ref)->evals);
    }
    delete ref;
    if (!failed)   // a failure keeps its reason in the panel
        status(onr_asi::enabled() ? ONR_T("Waiting for the game's DLSS Frame Generation") : ONR_T("Off: OptiScaler's frame generation runs"));
}

// Zeroes DLSSG.OutputDisableInterpolation: Streamline drops the generated frame when it is set, and makes its buffer
// again, with whatever the memory held, after every resize.
void clear_disable_interpolation(ID3D12GraphicsCommandList* list, ID3D12Resource* flag) {
    constexpr UINT64 size = 256;
    static std::mutex m;
    static ID3D12Resource* zeros = nullptr;
    static ID3D12Device* owner = nullptr;
    if (!flag || flag->GetDesc().Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) return;
    ID3D12Device* device = nullptr;
    if (FAILED(list->GetDevice(IID_PPV_ARGS(&device)))) return;
    device->Release();   // the list keeps it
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

// One Evaluate: call k of N, one generated frame each. false = OpenFG cannot run here, or not with this configuration:
// the shell hands the feature to OptiScaler (its own frame generation is created with this frame's parameters).
bool fg_evaluate(void* ctx, ID3D12GraphicsCommandList* list, ngx::Parameter* p, std::string& why) {
    const FeatureRef& f = *static_cast<FeatureRef*>(ctx);
    if (!list || !p) {
        why = "no command list";
        return false;
    }
    std::unique_lock<std::mutex> l(f->m);
    ID3D12Resource* bb = resource(p, "DLSSG.Backbuffer");
    ID3D12Resource* out = resource(p, "DLSSG.OutputInterpolated");
    if (!bb || !out) {
        why = "no DLSSG.Backbuffer / DLSSG.OutputInterpolated";
        return false;
    }
    clear_disable_interpolation(list, resource(p, "DLSSG.OutputDisableInterpolation"));
    // without the keys, calls on the same backbuffer are the next frames of the same real one
    unsigned index = 1, count = 1;
    const bool has_index = ngx::get_uint(p, "DLSSG.MultiFrameIndex", index);
    ngx::get_uint(p, "DLSSG.MultiFrameCount", count);
    if (!has_index) index = bb == f->last_bb ? f->last_index + 1 : 1;
    count = std::clamp<unsigned>(std::max(count, index), 1, OFG_MAX_GENERATED);
    index = std::clamp<unsigned>(index, 1, count);
    f->last_bb = bb, f->last_index = index;
    ++f->evals;

    if (index == 1) {
        if (f->last_eval && GetTickCount64() - f->last_eval > 500) f->gap = true;   // the game stopped evaluating a while (menu, alt-tab)
        f->slot = f->real_frames++;
        f->slot_ready[f->slot % OFG_SLOTS] = false;
        const Config now = config_of(bb, p);
        const bool same = f->w == now.w && f->h == now.h && f->fmt == now.fmt && f->hdr10 == now.hdr10;
        const bool dead = f->phase == Phase::Failed && f->fatal;
        // panel: rebuild with the new options
        const bool changed = (f->phase == Phase::Ready || f->phase == Phase::Failed) && f->opts_gen != g_opts_gen.load();
        if (!dead && (f->phase == Phase::Idle || (f->phase != Phase::Building && !same) || changed))
        {
            if (const std::string r = refusal(now); r.empty())
                start_build(f, now.w, now.h, now.fmt, now.hdr10, f->phase == Phase::Idle || changed);
            else {
                f->w = now.w, f->h = now.h, f->fmt = now.fmt, f->hdr10 = now.hdr10, f->opts = now.opts;
                f->phase = Phase::Failed, f->fatal = false, f->reason = r;
            }
        }
        if (f->phase == Phase::Building && g_cfg.wait_for_build) f->built.wait(l, [&] { return f->phase != Phase::Building; });
        if (f->phase == Phase::Failed) {
            if (f->fatal) {
                g_blocked = true;   // later features of this session go straight to OptiScaler
            } else {
                const Config was{f->w, f->h, f->fmt, f->hdr10, f->opts};
                if (refusal(was).empty()) {
                    std::lock_guard<std::mutex> r(g_refused_m);
                    g_refused.push_back({was, f->reason, no_memory(f->reason) && ++g_no_memory < 4 ? GetTickCount64() + 60000 : 0});
                }
                g_handed = uint64_t(g_opts_gen) + 1;
            }
            why = "OpenFG: " + f->reason;
            status(std::string("!") + ONR_T("Handed back to OptiScaler"), f->reason);
            return false;
        }
        if (f->phase == Phase::Ready && f->ctx) {
            g_handed = 0, g_no_memory = 0;
            record_inputs(*f, list, p);
        }
    }
    bool made = false;
    if (f->phase == Phase::Ready && f->ctx && (index > 1 || f->slot_ready[f->slot % OFG_SLOTS])) {
        if (index == 1) f->slot_ready[f->slot % OFG_SLOTS] = false;
        const OfgTexture tb{bb, uint32_t(kBackbufferState)}, to{out, uint32_t(kOutputState)};
        uint32_t interp = 0;
        const OfgResult r = OfgRecordGenerateIndexed(f->ctx, list, f->slot % OFG_SLOTS, &tb, &to, index, count, &interp);
        after_generate(*f, r, index == 1);
        made = r == OFG_OK;
        if (index == 1) f->gap = !made;
    } else if (index == 1) f->gap = true;
    if (!made) copy(list, out, kOutputState, bb, kBackbufferState);   // building or a refused frame: the real frame again
    if (ID3D12Resource* real = resource(p, "DLSSG.OutputReal")) copy(list, real, kOutputState, bb, kBackbufferState);
    if (made && index == 1 && f->real_frames >= f->status_at) {
        f->status_at = f->real_frames + 30;
        char res[48], gpu[96] = "";
        snprintf(res, sizeof res, "%ux%u%s", f->w, f->h, f->hdr10 ? ", HDR10" : "");
        if (f->gpu_real > 0) snprintf(gpu, sizeof gpu, "%.2f / %.2f ms", f->gpu_real, f->gpu_gen);
        const BuildOptions& o = f->opts;
        ui::set_status(row(ONR_T("State"), std::string("+") + ONR_T("Active")) + row(ONR_T("Frame generation"), std::to_string(count + 1) + "X") +
                       row(ONR_T("Preset"), o.preset == OFG_PRESET_A ? "A" : "C (FG Lite)") + row(ONR_T("Resolution"), res) +
                       row(ONR_T("GPU time, real / generated"), gpu[0] ? gpu : ONR_T("measuring")) +
                       row(ONR_T("Sharp warp"), o.sharp_warp ? (o.reflection_guard ? ONR_T("on, reflection guard on") : ONR_T("on")) : ONR_T("off")) +
                       weights_row());
    }
    f->last_eval = GetTickCount64();
    if (f->evals <= 3 || f->evals % 6000 == 0)
        log("evaluate #%llu: index %u of %u, %s", (unsigned long long)f->evals, index, count, made ? "generated" : "real frame repeated");
    return true;
}

// OptiScaler took the feature on a refusal: back with the first real frame of a configuration not refused yet
bool fg_retry(ngx::Parameter* p) {
    if (!g_handed || g_blocked || !p) return false;
    unsigned index = 1;
    ngx::get_uint(p, "DLSSG.MultiFrameIndex", index);
    ID3D12Resource* bb = resource(p, "DLSSG.Backbuffer");
    return index <= 1 && bb && refusal(config_of(bb, p)).empty();
}

// OptiScaler 0.9.5's frame generation ends the game when its create finds no size
void fg_create_keys(ngx::Parameter* p) {
    ID3D12Resource* bb = p ? resource(p, "DLSSG.Backbuffer") : nullptr;
    if (!bb) return;
    const auto d = bb->GetDesc();
    p->Set("Width", unsigned(d.Width));
    p->Set("Height", unsigned(d.Height));
}

// ---- capability and requirement answers for FrameGeneration ----

ngx::Result __cdecl current_settings(ngx::Handle*, ngx::Parameter* p) {
    if (!p) return ngx::kInvalidParameter;
    p->Set("DLSSG.MustCallEval", 1);
    p->Set("DLSSG.BurstCaptureRunning", 0);
    // after a hand-over OptiScaler's frame generation answers the calls: 2X, as OptiScaler offers it
    p->Set("DLSSG.MultiFrameCountMax", g_blocked || g_handed || !onr_asi::enabled() ? 1 : max_generated());
    return ngx::kSuccess;
}

ngx::Result __cdecl estimate_vram(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, size_t* size) {
    if (size) *size = size_t(300) << 20;
    return ngx::kSuccess;
}

void announce(ngx::Parameter* p) {
    if (!p || !usable()) return;
    int host = 0;   // an OptiScaler without frame generation has no answer of its own: OpenFG stays offered
    if (!offered() && ngx::get_int(p, "FrameGeneration.Available", host) && host) return;
    p->Set("FrameGeneration.Available", 1);
    p->Set("FrameGeneration.NeedsUpdatedDriver", 0);
    p->Set("FrameGeneration.FeatureInitResult", 1);
    p->Set("FrameInterpolation.Available", 1);
    p->Set("FrameInterpolation.NeedsUpdatedDriver", 0);
    p->Set("FrameInterpolation.FeatureInitResult", 1);
    p->Set("DLSSG.MultiFrameCountMax", max_generated());
    p->Set("DLSSG.GetCurrentSettingsCallback", reinterpret_cast<void*>(&current_settings));
    p->Set("DLSSG.EstimateVRAMCallback", reinterpret_cast<void*>(&estimate_vram));
}

ngx::Result __cdecl hk_capability(ngx::Parameter** out) {
    const ngx::Result r = o_capability(out);
    if (!ngx::failed(r) && out) announce(*out);
    return r;
}
ngx::Result __cdecl hk_allocate(ngx::Parameter** out) {
    const ngx::Result r = o_allocate(out);
    if (!ngx::failed(r) && out) announce(*out);
    return r;
}
ngx::Result __cdecl hk_get_params(ngx::Parameter** out) {
    const ngx::Result r = o_get_params(out);
    if (!ngx::failed(r) && out) announce(*out);
    return r;
}
ngx::Result __cdecl hk_populate(ngx::Parameter* p) {
    const ngx::Result r = o_populate(p);
    if (!ngx::failed(r)) announce(p);
    return r;
}

ngx::Result __cdecl hk_requirements(IDXGIAdapter* adapter, const FeatureDiscoveryInfo* info, FeatureRequirement* out) {
    if (info && out && info->FeatureID == ngx::kFrameGeneration && usable()) {
        if (!offered() && !ngx::failed(o_requirements(adapter, info, out)) && out->FeatureSupported == 0) return ngx::kSuccess;
        out->FeatureSupported = 0;
        out->MinHWArchitecture = 0;
        strcpy_s(out->MinOSVersion, "10.0.10240.16384");
        return ngx::kSuccess;
    }
    return o_requirements(adapter, info, out);
}

ngx::Result __cdecl hk_scratch(int feature, const ngx::Parameter* p, size_t* size) {
    if (feature == ngx::kFrameGeneration && size && offered()) {
        *size = 0;
        return ngx::kSuccess;
    }
    return o_scratch(feature, p, size);
}

template <class T>
bool hook(HMODULE m, const char* name, T detour, T& original, bool required) {
    const bool ok = onr_asi::hook_export(m, name, reinterpret_cast<void*>(detour), reinterpret_cast<void**>(&original));
    if (!ok && required) log("required export %s not hooked", name);
    return ok || !required;
}

bool start(const onr_asi::Host& host) {
    read_settings();
    if (host.kind == onr_asi::HostKind::OurFork) {
        log("this OptiScaler has OpenFG built in: the plugin stays off");
        return false;
    }
    if (host.kind == onr_asi::HostKind::Unknown) {
        log("no OptiScaler NGX exports: the plugin stays off");
        return false;
    }
    if (!g_cfg.enabled) {
        log("[OpenFG] Enabled=false: off");
        return false;
    }
    add_options();
    status(ONR_T("Waiting for the game's DLSS Frame Generation"));
    HMODULE m = host.module;
    if (!onr_asi::install_ngx_d3d12(m, {ngx::kFrameGeneration, kHandleBase, &fg_create, &fg_evaluate, &fg_release, 0, &fg_retry, &fg_create_keys})) return false;
    hook(m, "NVSDK_NGX_D3D12_GetFeatureRequirements", &hk_requirements, o_requirements, false);
    hook(m, "NVSDK_NGX_D3D12_GetScratchBufferSize", &hk_scratch, o_scratch, false);
    hook(m, "NVSDK_NGX_D3D12_GetCapabilityParameters", &hk_capability, o_capability, false);
    hook(m, "NVSDK_NGX_D3D12_AllocateParameters", &hk_allocate, o_allocate, false);
    hook(m, "NVSDK_NGX_D3D12_GetParameters", &hk_get_params, o_get_params, false);
    hook(m, "NVSDK_NGX_D3D12_PopulateParameters_Impl", &hk_populate, o_populate, false);
    log("hooks in: FrameGeneration (D3D12) is OpenFG's when %s is there; preset %s, up to %dX", narrow(g_cfg.data_dir).c_str(),
        preset_name(build_options().preset), max_generated() + 1);
    return true;
}

constexpr const char* kDefaultIni =
    "; OpenFG.asi: OpenFG as the game's DLSS Frame Generation (D3D12) under OptiScaler\r\n"
    "; Preset, MaxGenerated, SharpWarp and ReflectionGuard can also be changed in game, in the OpenFG sidebar beside\r\n"
    "; OptiScaler's menu: it opens and closes with OptiScaler's menu key (Insert), or alone with Ctrl+F10.\r\n"
    "[General]\r\n"
    "; false: starts off (OptiScaler's frame generation runs) and can be turned on in the sidebar; the sidebar's switch\r\n"
    "; is saved here\r\n"
    "Active=true\r\n"
    "[OpenFG]\r\n"
    "; false = the game's DLSS Frame Generation goes to OptiScaler as before\r\n"
    "Enabled=true\r\n"
    "; C = FG Lite (default, cheapest), A = better quality, ~4x the cost per generated frame\r\n"
    "Preset=C\r\n"
    "; most generated frames per real one offered to the game: 1 (2X) or 2 (3X); the game reads it when it sets up frame\r\n"
    "; generation, so a change in game may need the game's frame generation turned off and on (or a restart)\r\n"
    "MaxGenerated=2\r\n"
    "; experimental: sharper with a high base frame rate, can leave trails in fast motion or with a low base frame rate\r\n"
    "SharpWarp=false\r\n"
    "; auto, true or false\r\n"
    "UiRecompose=auto\r\n"
    "EstimateCamera=true\r\n"
    "CubicWarp=false\r\n"
    "; reflections the game's motion vectors do not move (wet floors, glass, mirrors) show once instead of twice;\r\n"
    "; only with SharpWarp=true\r\n"
    "ReflectionGuard=true\r\n"
    "HdrPQ=false\r\n"
    "HdrPaperWhite=200\r\n"
    "; nvngx_dlssg.dll to read the network from (file or folder); empty = searched (game folder, Streamline's folder)\r\n"
    "DlssgPath=\r\n"
    "; OpenFG's shader folder; empty = openfg beside OptiScaler\r\n"
    "DataPath=\r\n"
    "[Overlay]\r\n"
    "; the plugin's own sidebar, and notices when OpenFG takes over or hands back to OptiScaler\r\n"
    "Enabled=true\r\n"
    "Notifications=true\r\n"
    "; the sidebar opens and closes with OptiScaler's menu: optiscaler = [Menu] ShortcutKey of OptiScaler.ini (Insert);\r\n"
    "; or a key of its own (F9, Ctrl+F7...), or none\r\n"
    "MenuKey=optiscaler\r\n"
    "; a second key that opens / closes the sidebar alone\r\n"
    "PanelKey=Ctrl+F10\r\n"
    "; where the notices show: top-right, top-left, bottom-right, bottom-left\r\n"
    "Position=top-right\r\n"
    "; sidebar size (0.75 to 2); Language: auto (the Windows language), or a file of openfg\\lang (pt-BR, zh-CN); Theme 0-5\r\n"
    "Scale=1.0\r\n"
    "Language=auto\r\n"
    "Theme=0\r\n"
    "[Log]\r\n"
    "Enabled=true\r\n";

const onr_asi::Mod g_mod{"OpenFG", kVersion, kDefaultIni, &start, ONR_T("DLSS Frame Generation"), ONR_T("OptiScaler's frame generation runs")};

}  // namespace

ONR_ASI_ENTRY(g_mod)
