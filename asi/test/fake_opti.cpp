// SPDX-License-Identifier: GPL-3.0-or-later
// A stand-in for OptiScaler in the tests: loads plugins\*.asi from its own DllMain and calls InitializeASI (as
// OptiScaler does), and exports the NGX entry points it would, counting what reaches them. Its version resource says
// which OptiScaler it plays (FAKE_PRODUCT_VERSION).
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "params.hpp"

#include <atomic>
#include <filesystem>

namespace ngx = onr_asi::ngx;

namespace {
std::atomic<int> g_counts[8];   // FG creates, other creates, FG evaluates, other evaluates, releases, init paths, requirements
std::atomic<unsigned> g_next{1000};
std::atomic<int> g_fg_ids[64];

bool is_fg(unsigned id) {
    for (auto& x : g_fg_ids)
        if (x.load() == int(id)) return true;
    return false;
}

void load_plugins(HMODULE self) {
    wchar_t p[MAX_PATH] = {};
    GetModuleFileNameW(self, p, MAX_PATH);
    std::error_code ec;
    for (auto& e : std::filesystem::directory_iterator(std::filesystem::path(p).parent_path() / L"plugins", ec)) {
        if (e.path().extension() != L".asi") continue;
        if (HMODULE m = LoadLibraryW(e.path().c_str()))
            if (auto init = reinterpret_cast<void (*)()>(GetProcAddress(m, "InitializeASI"))) init();
    }
}
}  // namespace

#define NGX extern "C" __declspec(dllexport) ngx::Result __cdecl

NGX NVSDK_NGX_D3D12_Init_Ext(unsigned long long, const wchar_t*, ID3D12Device*, int, const ngx::FeatureCommonInfo* info) {
    if (info) g_counts[5] += int(info->PathListInfo.Length);
    return ngx::kSuccess;
}
NGX NVSDK_NGX_D3D12_Init(unsigned long long, const wchar_t*, ID3D12Device*, const ngx::FeatureCommonInfo* info, int) {
    if (info) g_counts[5] += int(info->PathListInfo.Length);
    return ngx::kSuccess;
}
NGX NVSDK_NGX_D3D12_GetCapabilityParameters(ngx::Parameter** out) {
    if (!out) return ngx::kInvalidParameter;
    auto* p = new TestParams;
    p->Set("SuperSampling.Available", 1);
    *out = p;
    return ngx::kSuccess;
}
NGX NVSDK_NGX_D3D12_AllocateParameters(ngx::Parameter** out) {
    if (!out) return ngx::kInvalidParameter;
    *out = new TestParams;
    return ngx::kSuccess;
}
NGX NVSDK_NGX_D3D12_DestroyParameters(ngx::Parameter* p) {
    delete static_cast<TestParams*>(p);
    return ngx::kSuccess;
}
NGX NVSDK_NGX_D3D12_GetFeatureRequirements(void*, const int* info, unsigned* out) {
    ++g_counts[6];
    if (out) out[0] = 4;   // adapter unsupported: a "supported" answer comes from the plugin
    return ngx::kFeatureNotSupported;
}
NGX NVSDK_NGX_D3D12_GetScratchBufferSize(int, const ngx::Parameter*, size_t* size) {
    if (size) *size = 52428800;
    return ngx::kSuccess;
}
NGX NVSDK_NGX_D3D12_CreateFeature(ID3D12GraphicsCommandList*, int feature, ngx::Parameter*, ngx::Handle** out) {
    if (!out) return ngx::kInvalidParameter;
    auto* h = new ngx::Handle{g_next++};
    if (feature == ngx::kFrameGeneration) {
        ++g_counts[0];
        for (auto& x : g_fg_ids) {
            int z = 0;
            if (x.compare_exchange_strong(z, int(h->Id))) break;
        }
    } else {
        ++g_counts[1];
    }
    *out = h;
    return ngx::kSuccess;
}
NGX NVSDK_NGX_D3D12_EvaluateFeature(ID3D12GraphicsCommandList*, const ngx::Handle* h, ngx::Parameter*, void*) {
    if (!h) return ngx::kInvalidParameter;
    ++g_counts[is_fg(h->Id) ? 2 : 3];
    return ngx::kSuccess;
}
NGX NVSDK_NGX_D3D12_ReleaseFeature(ngx::Handle* h) {
    if (!h) return ngx::kInvalidParameter;
    ++g_counts[4];
    delete h;
    return ngx::kSuccess;
}

extern "C" __declspec(dllexport) void FakeCounts(int* out) {
    for (int i = 0; i < 8; ++i) out[i] = g_counts[i].load();
}

BOOL WINAPI DllMain(HINSTANCE self, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) load_plugins(self);   // OptiScaler loads its ASI plugins inside DllMain too
    return TRUE;
}
