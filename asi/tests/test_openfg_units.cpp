// SPDX-License-Identifier: GPL-3.0-or-later
// Unit tests for Stage A P0/P1 invariants:
//   1. Embedded SPIR-V shader completeness (all base + net + net-gfx11 shaders present)
//   2. PE/ELF bounds checks reject truncated/malformed inputs cleanly (no OOB / crash)
//   3. OfgGetLastError thread-safety (concurrent error writes & reads)
//   4. D3DKMTQueryAdapterInfo real AMD hardware & driver query by LUID
//   5. create_carrier_root_signature() on live D3D12 device
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>

#include "embedded_shaders.hpp"
#include "gpu.hpp"
#include "ofg_lang.hpp"
#include "openfg_api.h"
#include "weights.hpp"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

int g_pass = 0, g_fail = 0;

void expect(bool cond, const char* name) {
    if (cond) {
        ++g_pass;
        printf("[PASS] %s\n", name);
    } else {
        ++g_fail;
        printf("[FAIL] %s\n", name);
    }
}

void test_embedded_shaders() {
    expect(ofg::has_embedded_shaders(), "has_embedded_shaders() == true");
    const char* req[] = {"fill4", "fill32", "ingest", "pack_a", "blend_lite", "blend_lite_raw", "blend_lite_8", "blend_lite_mix", "downsample_tex", "downsample4_tex",
                         "taps", "imp_lz", "linz", "p2c_scatter", "unpack", "close_pull", "block", "push",
                         "scatter3d", "initmask", "dl1_input", "dl1_output", "interm_splat", "wbw",
                         "setm", "mfit", "msolve"};
    bool all_ok = true;
    for (const char* k : req) {
        auto sh = ofg::find_embedded_shader(k);
        if (!sh.data || sh.size < 64 || (sh.size % 4) != 0) {
            printf("  missing embedded shader: %s\n", k);
            all_ok = false;
        }
    }
    expect(all_ok, "all required base SPIR-V shaders embedded & 4-byte aligned");
    auto missing = ofg::find_embedded_shader("does_not_exist");
    expect(missing.data == nullptr && missing.size == 0, "missing embedded shader returns null");
}

void test_elf_bounds() {
    // 1. Too small / bad magic
    bool threw = false;
    try { (void)ofg::patch_elf({0x7f, 'E', 'L', 'F'}); } catch (const std::exception&) { threw = true; }
    expect(threw, "patch_elf rejects truncated 4-byte ELF");

    // 2. ELF with spill_threshold at EOF (no value byte)
    std::vector<uint8_t> e(64, 0);
    memcpy(e.data(), "\x7f" "ELF", 4);
    e[4] = 2; e[5] = 1;
    const char* k = "\xb0.spill_threshold";
    e.insert(e.end(), reinterpret_cast<const uint8_t*>(k), reinterpret_cast<const uint8_t*>(k) + 17);
    threw = false;
    try { (void)ofg::patch_elf(e); } catch (const std::exception&) { threw = true; }
    expect(threw, "patch_elf rejects spill_threshold truncated at EOF");

    // 3. ELF with huge shoff / shnum overflow
    e.push_back(0);   // thr = 0 -> enters section table check
    uint64_t bad_shoff = 0xFFFFFFFFFFFF0000ull;
    memcpy(e.data() + 0x28, &bad_shoff, 8);
    uint16_t shsize = 64, shnum = 10, shstr = 1;
    memcpy(e.data() + 0x3a, &shsize, 2);
    memcpy(e.data() + 0x3c, &shnum, 2);
    memcpy(e.data() + 0x3e, &shstr, 2);
    threw = false;
    try { (void)ofg::patch_elf(e); } catch (const std::exception&) { threw = true; }
    expect(threw, "patch_elf rejects out-of-bounds section header table");

    // 4. elf_threads truncated right after key
    std::vector<uint8_t> et(40, 0);
    const char* tk = "\xb7.threadgroup_dimensions";
    memcpy(et.data(), tk, 24);
    et[24] = 0x93;
    et[25] = 0xcd;   // u16 marker but truncated
    et.resize(26);
    uint32_t t[3] = {};
    threw = false;
    try { ofg::elf_threads(et, t); } catch (const std::exception&) { threw = true; }
    expect(threw, "elf_threads rejects truncated msgpack u16");
}

void test_pe_bounds() {
    // Write a corrupt PE with bogus e_lfanew & huge section count
    const std::filesystem::path p = std::filesystem::temp_directory_path() / L"ofg_corrupt_pe_test.dll";
    std::vector<uint8_t> d(0x600, 0);
    d[0] = 'M'; d[1] = 'Z';
    uint32_t pe_off = 0x80;
    memcpy(d.data() + 0x3c, &pe_off, 4);
    uint32_t pe_sig = 0x4550u;
    memcpy(d.data() + pe_off, &pe_sig, 4);
    uint16_t nsec = 9999;   // way past file size
    uint16_t optsz = 240;
    memcpy(d.data() + pe_off + 6, &nsec, 2);
    memcpy(d.data() + pe_off + 20, &optsz, 2);
    uint16_t opt_magic = 0x20bu;
    memcpy(d.data() + pe_off + 24, &opt_magic, 2);
    {
        std::ofstream o(p, std::ios::binary);
        o.write(reinterpret_cast<const char*>(d.data()), std::streamsize(d.size()));
    }
    bool threw = false;
    try {
        ofg::Weights w1;
        std::string log;
        ofg::load_weights(p.wstring(), w1, nullptr, log);
    } catch (const std::exception&) {
        threw = true;
    }
    std::error_code ec;
    std::filesystem::remove(p, ec);
    expect(threw, "load_weights rejects PE with out-of-bounds section count");
}

void test_error_concurrency() {
    std::atomic<bool> stop{false};
    std::atomic<bool> ok{true};
    std::thread reader([&] {
        while (!stop.load(std::memory_order_relaxed)) {
            const char* s = OfgGetLastError(nullptr);
            if (!s) ok = false;
            (void)strlen(s);
        }
    });
    for (int i = 0; i < 200; ++i) {
        OfgCreateInfo ci{};
        ci.size = sizeof ci;
        ci.device = nullptr;
        OfgContext* ctx = nullptr;
        (void)OfgCreate(&ci, &ctx);
        void* setup = nullptr;
        uint32_t dummy = 0;
        (void)OfgPrepareVkDevice(&dummy, 0, &dummy, &dummy, &setup);
    }
    stop.store(true, std::memory_order_relaxed);
    reader.join();
    expect(ok.load(), "OfgGetLastError(nullptr) safe under concurrent read/write");
}

void test_d3dkmt_and_carrier_rs() {
    IDXGIFactory6* fac = nullptr;
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&fac)))) {
        expect(false, "CreateDXGIFactory2");
        return;
    }
    IDXGIAdapter1* ad = nullptr;
    for (UINT i = 0; fac->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&ad)) == S_OK; ++i) {
        DXGI_ADAPTER_DESC1 d{};
        ad->GetDesc1(&d);
        if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) break;
        ad->Release();
        ad = nullptr;
    }
    ID3D12Device* dev = nullptr;
    const bool dev_ok = ad && SUCCEEDED(D3D12CreateDevice(ad, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev)));
    if (ad) ad->Release();
    fac->Release();
    expect(dev_ok, "D3D12CreateDevice on hardware adapter");
    if (!dev_ok) return;

    const ofg::RealAdapterInfo info = ofg::query_real_adapter_info(dev);
    printf("  D3DKMT: ok=%d vendor=0x%04X device=0x%04X rev=0x%02X name='%s' dxgi_umd=%llu umd_dll='%s' amdxc='%s'\n",
           info.d3dkmt_ok, info.vendor_id, info.device_id, info.rev_id, info.adapter_name.c_str(),
           static_cast<unsigned long long>(info.dxgi_umd_version), info.umd_dll_version.c_str(), info.amdxc_version.c_str());
    expect(info.d3dkmt_ok && info.vendor_id == 0x1002, "D3DKMTQueryAdapterInfo reports real VendorID == 0x1002");
    expect(!info.adapter_name.empty(), "D3DKMTQueryAdapterInfo reports real AdapterString");
    expect(!info.amdxc_version.empty() || info.dxgi_umd_version != 0, "real UMD driver version queried");

    ID3D12RootSignature* rs = nullptr;
    std::string rs_err;
    const bool rs_ok = ofg::create_carrier_root_signature(dev, ofg::kRootDwords, &rs, &rs_err);
    expect(rs_ok && rs != nullptr, "create_carrier_root_signature succeeds on live D3D12 device");
    if (rs) rs->Release();
    dev->Release();
}

void test_i18n_catalogs() {
    expect(ofg::lang::conversions("GPU time: %.2f / %.2f | %llu") == "%.2f%.2f%llu",
           "ofg_lang conversions() extracts printf specifiers");
    expect(ofg::lang::conversions("100 % ok %s") == "%s",
           "ofg_lang conversions() ignores literal percent sign");
    expect(!ofg::lang::has_non_latin("Portugu\xC3\xAAs (Brasil)"),
           "ofg_lang has_non_latin() allows Latin-1 Portuguese");
    expect(ofg::lang::has_non_latin("\xE7\xAE\x80\xE4\xBD\x93\xE4\xB8\xAD\xE6\x96\x87"),
           "ofg_lang has_non_latin() detects CJK");

    const std::string lang_dir = "openfg-amd\\lang";
    const DWORD attrs = ofg::u8::attributes(lang_dir);
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
        const auto langs = ofg::lang::list(lang_dir);
        expect(langs.size() >= 5, "ofg_lang::list finds English + zh-CN/ja/ko/pt-BR");

        const bool zh_ok = ofg::lang::load(lang_dir, "zh-CN");
        expect(zh_ok && ofg::lang::table().entries >= 50 && ofg::lang::table().rejected == 0,
               "zh-CN.txt loads cleanly with 0 rejected format entries");
        expect(std::strcmp(ofg::lang::tr("Frame Generation Settings"), "\xE5\xB8\xA7\xE7\x94\x9F\xE6\x88\x90\xE8\xAE\xBE\xE7\xBD\xAE") == 0,
               "zh-CN tr() translates Frame Generation Settings");
        expect(ofg::lang::needs_non_latin_font(), "zh-CN marks needs_non_latin_font() == true");

        ofg::lang::suspended() = true;
        expect(std::strcmp(ofg::lang::tr("Frame Generation Settings"), "Frame Generation Settings") == 0,
               "ofg_lang suspended() safely falls back to English");
        ofg::lang::suspended() = false;

        expect(ofg::lang::load(lang_dir, "ja") && ofg::lang::table().rejected == 0 && ofg::lang::needs_non_latin_font(),
               "ja.txt loads cleanly with 0 rejected entries");
        expect(ofg::lang::load(lang_dir, "ko") && ofg::lang::table().rejected == 0 && ofg::lang::needs_non_latin_font(),
               "ko.txt loads cleanly with 0 rejected entries");
        expect(ofg::lang::load(lang_dir, "pt-BR") && ofg::lang::table().rejected == 0 && !ofg::lang::needs_non_latin_font(),
               "pt-BR.txt loads cleanly and needs no CJK font");
    }
}

}  // namespace

int main() {
    printf("=== OpenFG Stage A/B Unit Tests ===\n");
    test_embedded_shaders();
    test_elf_bounds();
    test_pe_bounds();
    test_error_concurrency();
    test_d3dkmt_and_carrier_rs();
    test_i18n_catalogs();
    printf("=== Summary: %d passed, %d failed ===\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
