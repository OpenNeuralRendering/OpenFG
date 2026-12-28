// SPDX-License-Identifier: GPL-3.0-or-later
// D3dGpu: OpenRR's D3dDevice (OpenNR-Denoiser gpu/src/d3d12.cpp, ours, commit 3d36ea5) without image views,
// sampler table and indirect dispatch; texture copies with a box.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <winternl.h>
#include <d3dkmthk.h>
#include <cfgmgr32.h>
#include <initguid.h>
#include <devpkey.h>
#pragma comment(lib, "cfgmgr32.lib")

#include "fnv.hpp"
#include "gpu.hpp"
#include "selftest_mark.hpp"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <stdexcept>

namespace ofg {

namespace {

// The AMD D3D12 driver extension (amdxc64.dll, AmdExtD3DCreateInterface). Only the vtable order and the structure
// used here, as in OpenRR (layout of the Radeon Developer Tool Suite samples, AmdDxExt).
struct __declspec(uuid("014937EC-9288-446F-A9AC-D75A8E3A984F")) AmdFactory : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE CreateInterface(IUnknown* outer, REFIID riid, void** out) = 0;
};
struct AmdElfInfo {
    uint32_t type = 2;   // pipeline ELF
    void* next = nullptr;
    const void* elf = nullptr;
    size_t size = 0;
    uint32_t threads[3] = {1, 1, 1};
};
struct __declspec(uuid("BDC14598-B7D2-4A8D-9CA5-67848E2AF745")) AmdDevice5 : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE CreateGraphicsPipelineState(const void*, const void*, REFIID, void**) = 0;
    virtual void STDMETHODCALLTYPE PushMarker(ID3D12GraphicsCommandList*, const char*) = 0;
    virtual void STDMETHODCALLTYPE PopMarker(ID3D12GraphicsCommandList*) = 0;
    virtual void STDMETHODCALLTYPE SetMarker(ID3D12GraphicsCommandList*, const char*) = 0;
    virtual HRESULT STDMETHODCALLTYPE CheckExtFeatureSupport(uint32_t, void*, size_t) const = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateComputePipelineState(const void*, const void*, REFIID, void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreatePipelineState(const void*, const void*, REFIID, void**) = 0;
    virtual void STDMETHODCALLTYPE SetPrimitiveTopology(ID3D12GraphicsCommandList*, uint32_t) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateComputePipelineFromElf(AmdElfInfo*, REFIID, void**) = 0;
};

void check(HRESULT hr, const char* what) {
    if (FAILED(hr)) {
        char b[160];
        snprintf(b, sizeof b, "%s failed (0x%08lx)", what, (unsigned long)hr);
        throw std::runtime_error(b);
    }
}

template <class T> void release(T*& p) {
    if (p) p->Release(), p = nullptr;
}

ID3D12Resource* buffer(ID3D12Device* dev, uint64_t size, D3D12_HEAP_TYPE heap, D3D12_RESOURCE_STATES state, bool uav) {
    D3D12_HEAP_PROPERTIES hp{heap};
    D3D12_RESOURCE_DESC rd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, std::max<uint64_t>(size, 256), 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                           D3D12_TEXTURE_LAYOUT_ROW_MAJOR, uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE};
    ID3D12Resource* r = nullptr;
    check(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(&r)), "CreateCommittedResource");
    return r;
}

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    D3D12_RESOURCE_BARRIER x{};
    x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    x.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b};
    return x;
}

std::string hex(uint64_t v) {
    char b[17];
    snprintf(b, sizeof b, "%016llx", (unsigned long long)v);
    return b;
}

constexpr char kCacheMagic[8] = {'O', 'F', 'G', 'E', 'L', 'F', '1', 0};

}  // namespace

// The adapter's PCI ids from Plug and Play (the display interface whose adapter has this LUID): a GPU spoofer that
// rewrites D3DKMT's device ids (AmdSpoofing.asi) does not change the device's instance id
static bool pnp_ids(const uint8_t luid[8], RealAdapterInfo& out) {
    GUID display = {0x1ca05180, 0xa699, 0x450a, {0x9a, 0x0c, 0xde, 0x4f, 0xbe, 0x3d, 0xdd, 0x89}};   // GUID_DISPLAY_DEVICE_ARRIVAL
    ULONG n = 0;
    if (CM_Get_Device_Interface_List_SizeW(&n, &display, nullptr, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS || n < 2) return false;
    std::vector<wchar_t> list(n);
    if (CM_Get_Device_Interface_ListW(&display, nullptr, list.data(), n, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS) return false;
    for (const wchar_t* i = list.data(); *i; i += wcslen(i) + 1) {
        D3DKMT_OPENADAPTERFROMDEVICENAME o{i};
        if (D3DKMTOpenAdapterFromDeviceName(&o) != 0) continue;
        D3DKMT_CLOSEADAPTER c{o.hAdapter};
        D3DKMTCloseAdapter(&c);
        if (memcmp(&o.AdapterLuid, luid, 8)) continue;
        wchar_t id[512] = {};
        DEVPROPTYPE t;
        ULONG size = sizeof id - sizeof(wchar_t);
        unsigned v = 0, d = 0, r = 0;
        if (CM_Get_Device_Interface_PropertyW(i, &DEVPKEY_Device_InstanceId, &t, reinterpret_cast<PBYTE>(id), &size, 0) != CR_SUCCESS ||
            swscanf(id, L"PCI\\VEN_%x&DEV_%x", &v, &d) != 2)
            return false;
        if (const wchar_t* rev = wcsstr(id, L"&REV_")) swscanf(rev, L"&REV_%x", &r);
        out.ok = true, out.vendor_id = v, out.device_id = d, out.rev_id = r;
        return true;
    }
    return false;
}

RealAdapterInfo query_real_adapter_info(const uint8_t luid[8]) {
    RealAdapterInfo out;
    D3DKMT_OPENADAPTERFROMLUID open{};
    memcpy(&open.AdapterLuid, luid, 8);
    if (D3DKMTOpenAdapterFromLuid(&open) != 0) return out;
    D3DKMT_QUERYADAPTERINFO q{};
    q.hAdapter = open.hAdapter;
    D3DKMT_QUERY_DEVICE_IDS ids{};
    q.Type = KMTQAITYPE_PHYSICALADAPTERDEVICEIDS;
    q.pPrivateDriverData = &ids;
    q.PrivateDriverDataSize = sizeof ids;
    if (D3DKMTQueryAdapterInfo(&q) == 0 && ids.DeviceIds.VendorID) {
        out.ok = true;
        out.vendor_id = ids.DeviceIds.VendorID, out.device_id = ids.DeviceIds.DeviceID, out.rev_id = ids.DeviceIds.RevisionID;
    }
    D3DKMT_ADAPTERREGISTRYINFO reg{};
    q.Type = KMTQAITYPE_ADAPTERREGISTRYINFO;
    q.pPrivateDriverData = &reg;
    q.PrivateDriverDataSize = sizeof reg;
    if (D3DKMTQueryAdapterInfo(&q) == 0) {
        reg.AdapterString[MAX_PATH - 1] = 0;
        char b[256];
        if (WideCharToMultiByte(CP_UTF8, 0, reg.AdapterString, -1, b, sizeof b, nullptr, nullptr)) out.name = b;
    }
    D3DKMT_CLOSEADAPTER close{open.hAdapter};
    D3DKMTCloseAdapter(&close);
    pnp_ids(luid, out);
    return out;
}

// Vulkan (XGL) user data: entry 0 global table, entries 1..64 push constant dwords 0..63, entry 65 descriptor set 0;
// entries at or past the spill threshold are read from the spill table at byte 4 * entry. D3D12: entries 0..3 are
// the driver's and root parameter 0 starts at entry 4. Root constants = push dwords 3..60 (entries 4..61 as in
// Vulkan), then dwords 0..2 (entries 62..64); only the SGPRs that held entries 1..3 are pointed at 62..64 (OpenRR
// FASE9/FASE10, unchanged).
std::vector<uint8_t> patch_elf(const std::vector<uint8_t>& vk) {
    std::vector<uint8_t> e = vk;
    // every read inside the ELF (it comes from the driver or from the cache on disk)
    auto need = [&](uint64_t at, uint64_t n) {
        if (at > e.size() || n > e.size() - at) throw std::runtime_error("ELF: truncated");
    };
    auto rd = [&](uint64_t at, int n) {
        need(at, n);
        uint64_t v = 0;
        memcpy(&v, e.data() + at, n);
        return v;
    };
    auto find = [&](const char* key, size_t n) {
        auto k = reinterpret_cast<const uint8_t*>(key);
        auto it = std::search(e.begin(), e.end(), k, k + n);
        if (it == e.end() || std::search(it + 1, e.end(), k, k + n) != e.end()) throw std::runtime_error(std::string("ELF: one ") + (key + 1) + " expected");
        return size_t(it - e.begin()) + n;
    };
    // a layout newer than the one this knows is refused here, before the driver or the GPU sees the ELF
    const size_t ver = find("\xae" "amdpal.version", 15);
    need(ver, 3);
    if (e[ver] != 0x92 || e[ver + 1] != 3 || (e[ver + 2] > 6 && !driver_path("trust")))
        throw std::runtime_error("PAL metadata version " + std::to_string(e[ver + 1]) + "." + std::to_string(e[ver + 2]) +
                                 ", 3.6 expected: this driver is newer than OpenFG");
    size_t t = find("\xb0.spill_threshold", 17);
    need(t, 3);
    const uint32_t thr = e[t] < 0x80 ? e[t] : e[t] == 0xcc ? e[t + 1] : e[t] == 0xcd ? uint32_t(e[t + 1] << 8 | e[t + 2]) : 0;
    if (thr <= 3) {
        const uint64_t shoff = rd(0x28, 8);
        const uint32_t shsize = uint32_t(rd(0x3a, 2)), shnum = uint32_t(rd(0x3c, 2)), shstr = uint32_t(rd(0x3e, 2));
        if (shsize < 0x40 || shstr >= shnum) throw std::runtime_error("ELF: bad section table");
        need(shoff, uint64_t(shnum) * shsize);
        const uint64_t names = rd(shoff + uint64_t(shstr) * shsize + 0x18, 8), names_size = rd(shoff + uint64_t(shstr) * shsize + 0x20, 8);
        need(names, names_size);
        bool text = false;
        for (uint32_t s = 0; s < shnum; ++s) {
            const uint64_t h = shoff + uint64_t(s) * shsize;
            const uint64_t nm = rd(h, 4);
            if (nm >= names_size || names_size - nm < 6 || memcmp(e.data() + names + nm, ".text", 6)) continue;
            text = true;
            const uint64_t off = rd(h + 0x18, 8), size = rd(h + 0x20, 8);
            need(off, size);
            for (uint64_t a = off; a + 8 <= off + size; a += 4) {
                const uint32_t w0 = uint32_t(rd(a, 4)), w1 = uint32_t(rd(a + 4, 4));
                const uint32_t imm = w1 & 0xffffff;
                if ((w0 & 0xfc000000u) == 0xf4000000u && imm >= 4 * std::max(thr, 1u) && imm < 16)
                    throw std::runtime_error("ELF: a scalar load may read push constant dwords 0..2 through the spill table");
            }
        }
        if (!text) throw std::runtime_error("ELF: no .text");
    }
    size_t i = find("\xb2.user_data_reg_map", 19);
    need(i, 3);
    if (e[i] != 0xdc) throw std::runtime_error("ELF: reg map is not an array16");
    uint32_t n = (e[i + 1] << 8) | e[i + 2];
    i += 3;
    for (uint32_t s = 0; s < n; ++s) {
        need(i, 1);
        if (e[i] == 0xce) {
            const uint32_t x = _byteswap_ulong(uint32_t(rd(i + 1, 4)));
            if (x != 0xffffffff && x != 0x10000000 && x != 0x10000002 && x != 0x10000006) throw std::runtime_error("ELF: unknown user data in the reg map");
            i += 5;
            continue;
        }
        uint8_t v = e[i];
        if (v >= 0x80) throw std::runtime_error("ELF: reg map entry is not a fixint");
        if (v >= 1 && v <= 3) e[i] = uint8_t(62 + (v - 1));
        else if (v >= 62 && v != 65) throw std::runtime_error("ELF: an SGPR reads push constant dwords past 60");
        ++i;
    }
    i = find("\xb0.user_data_limit", 17);
    need(i, 1);
    if (e[i] >= 0x80) throw std::runtime_error("ELF: user_data_limit is not a fixint");
    e[i] = uint8_t(4 + kRootDwords);
    return e;
}

void elf_threads(const std::vector<uint8_t>& e, uint32_t t[3]) {
    const char key[] = "\xb7.threadgroup_dimensions";
    auto k = reinterpret_cast<const uint8_t*>(key);
    auto it = std::search(e.begin(), e.end(), k, k + 24);
    if (it == e.end() || e.end() - it < 25 + 9 || it[24] != 0x93) throw std::runtime_error("ELF: no threadgroup_dimensions");   // 3 x up to 3 bytes
    for (int d = 0, i = 25; d < 3; ++d) {
        uint8_t c = it[i];
        uint32_t v = c < 0x80 ? c : c == 0xcc ? it[i + 1] : c == 0xcd ? uint32_t(it[i + 1] << 8 | it[i + 2]) : 0;
        if (!v) throw std::runtime_error("ELF: unexpected threadgroup_dimensions encoding");
        i += c < 0x80 ? 1 : c == 0xcc ? 2 : 3;
        t[d] = v;
    }
}

static void root_constants(const void* push, uint32_t size, uint32_t* rc) {
    if (size > kMaxPushBytes) throw std::runtime_error("push constants past 244 bytes do not fit the root signature");
    uint32_t w[61] = {};
    memcpy(w, push, size);
    for (uint32_t i = 3; i < 61; ++i) rc[i - 3] = w[i];
    for (uint32_t i = 0; i < 3; ++i) rc[58 + i] = w[i];
    rc[61] = 0;
}

D3dGpu::D3dGpu() = default;

D3dGpu::~D3dGpu() {
    if (q_ && fence_ && (stuck_ || !wait_own())) return;   // our queue still holds work: everything it may read stays
    for (auto& g : grave_) g.second->Release();
    release(heap_), release(qrb_), release(qh_), release(fence_), release(own_), release(ca_), release(q_), release(rs_);
    if (ext_) static_cast<IUnknown*>(ext_)->Release();
    release(dev_);
}

bool D3dGpu::init(ID3D12Device* dev, const RealAdapterInfo& adapter, const std::wstring& cache_dir, std::string& err) {
    try {
        dev_ = dev;
        dev_->AddRef();
        const LUID luid = dev_->GetAdapterLuid();
        memcpy(luid_, &luid, 8);
        HMODULE umd = GetModuleHandleA("amdxc64.dll");
        auto create = umd ? reinterpret_cast<HRESULT(__cdecl*)(IUnknown*, REFIID, void**)>(GetProcAddress(umd, "AmdExtD3DCreateInterface")) : nullptr;
        if (!create) throw std::runtime_error("amdxc64.dll (the AMD D3D12 driver) has no AmdExtD3DCreateInterface");
        AmdFactory* f = nullptr;
        check(create(dev_, __uuidof(AmdFactory), (void**)&f), "AmdExtD3DCreateInterface");
        AmdDevice5* x = nullptr;
        HRESULT hr = f->CreateInterface(dev_, __uuidof(AmdDevice5), (void**)&x);
        f->Release();
        check(hr, "IAmdExtD3DDevice5");
        ext_ = x;

        LARGE_INTEGER umd_ver{};
        IDXGIFactory4* fac = nullptr;
        if (SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(&fac)))) {
            IDXGIAdapter* ad = nullptr;
            if (SUCCEEDED(fac->EnumAdapterByLuid(dev_->GetAdapterLuid(), IID_PPV_ARGS(&ad)))) {
                ad->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd_ver);
                ad->Release();
            }
            fac->Release();
        }
        // the ELF cache key without a Vulkan device: the kernel driver's PCI ids and the D3D12 driver version (the
        // driver that takes the ELF). Without D3DKMT, the Vulkan compiler's name and driver as before.
        std::string key;
        if (adapter.ok) {
            char ids[64];
            snprintf(ids, sizeof ids, "pci %04x:%04x:%02x|", adapter.vendor_id, adapter.device_id, adapter.rev_id);
            key = ids + std::to_string(umd_ver.QuadPart) + "|patch 1";
        } else {
            key = compiler()->name + "|" + std::to_string(compiler_->driver_version) + "|" + compiler_->driver_info + "|" +
                  std::to_string(umd_ver.QuadPart) + "|patch 1";
        }
        if (!cache_dir.empty()) cache_ = cache_dir + L"\\elf-" + std::filesystem::path(hex(fnv(key.data(), key.size()))).wstring();

        D3D12_ROOT_PARAMETER rp{};
        rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        rp.Constants.Num32BitValues = kRootDwords;
        D3D12_ROOT_SIGNATURE_DESC rsd{1, &rp};
        ID3DBlob *blob = nullptr, *msg = nullptr;
        check(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &msg), "D3D12SerializeRootSignature");
        // made on the device under any wrapper (a heap's GetDevice), so the ELF pipelines get a root signature the
        // driver made, not a layer's
        D3D12_HEAP_DESC hd{D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT, {D3D12_HEAP_TYPE_DEFAULT}, 0, D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS};
        ID3D12Heap* heap = nullptr;
        ID3D12Device* native = nullptr;
        if (SUCCEEDED(dev_->CreateHeap(&hd, IID_PPV_ARGS(&heap)))) heap->GetDevice(IID_PPV_ARGS(&native)), heap->Release();
        hr = (native ? native : dev_)->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&rs_));
        release(native);
        blob->Release();
        if (msg) msg->Release();
        check(hr, "CreateRootSignature");

        D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
        check(dev_->CreateCommandQueue(&qd, IID_PPV_ARGS(&q_)), "CreateCommandQueue");
        check(dev_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&ca_)), "CreateCommandAllocator");
        check(dev_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ca_, nullptr, IID_PPV_ARGS(&own_)), "CreateCommandList");
        own_->Close();
        check(dev_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_)), "CreateFence");
        check(q_->GetTimestampFrequency(&ts_freq_), "GetTimestampFrequency");
        D3D12_QUERY_HEAP_DESC qhd{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, kSlots * kSlotQueries};
        check(dev_->CreateQueryHeap(&qhd, IID_PPV_ARGS(&qh_)), "CreateQueryHeap");
        qrb_ = buffer(dev_, uint64_t(kSlots) * kSlotQueries * 8, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, false);
        void* m = nullptr;
        check(qrb_->Map(0, nullptr, &m), "Map");
        memset(m, 0, size_t(kSlots) * kSlotQueries * 8);
        qrb_->Unmap(0, nullptr);
        return true;
    } catch (const std::exception& e) {
        err = e.what();
        return false;
    }
}

VkCompiler* D3dGpu::compiler() {
    if (!compiler_) {
        auto c = std::make_unique<VkCompiler>();
        std::string e;
        if (!c->init(luid_, e)) throw std::runtime_error("Vulkan compiler: " + e);
        compiler_ = std::move(c);
    }
    return compiler_.get();
}

bool D3dGpu::wait_own() {
    if (fence_->GetCompletedValue() >= fv_) return true;
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    fence_->SetEventOnCompletion(fv_, ev);
    WaitForSingleObject(ev, 20000);
    CloseHandle(ev);
    return fence_->GetCompletedValue() >= fv_;
}

void D3dGpu::begin_own() {
    if (stuck_) throw std::runtime_error("our own D3D12 queue did not finish its last list");
    std::unique_lock<std::mutex> l(own_m_);
    check(ca_->Reset(), "CommandAllocator::Reset");
    check(own_->Reset(ca_, nullptr), "CommandList::Reset");
    bind(own_, kSlots - 1);
    l.release();   // submit_own unlocks
}

void D3dGpu::submit_own() {
    unbind();
    HRESULT hr = own_->Close();
    if (SUCCEEDED(hr)) {
        ID3D12CommandList* l = own_;
        q_->ExecuteCommandLists(1, &l);
        hr = q_->Signal(fence_, ++fv_);
        if (SUCCEEDED(hr)) stuck_ = !wait_own();
    }
    own_m_.unlock();
    check(hr, "own list");
    check(dev_->GetDeviceRemovedReason(), "the D3D12 device was removed");
    // the allocator and whatever the list reads are still the GPU's: no Reset, no Release from here on
    if (stuck_) throw std::runtime_error("our own D3D12 queue did not finish a list in 20 s");
}

void D3dGpu::bury(IUnknown* u) {
    if (u) grave_.push_back({binds_ + kSlots + 2, u});
}

void D3dGpu::bind(void* cl, uint32_t slot) {
    ++binds_;
    std::erase_if(grave_, [&](auto& g) { return g.first <= binds_ && (g.second->Release(), true); });
    cl_ = static_cast<ID3D12GraphicsCommandList*>(cl);
    slot_ = slot % kSlots;
    nquery_ = 0;
    lab_[slot_].clear();
    bound_ = nullptr;
    dirty_ = false;
    pend_.clear(), back_.clear();
    rec_ = (rec_ + 1) % kViewRecs;
    cl_->SetComputeRootSignature(rs_);
}

void D3dGpu::unbind() {
    views_done(), settle();
    if (cl_ && nquery_) cl_->ResolveQueryData(qh_, D3D12_QUERY_TYPE_TIMESTAMP, slot_ * kSlotQueries, nquery_, qrb_, uint64_t(slot_) * kSlotQueries * 8);
    cl_ = nullptr;
    bound_ = nullptr;
}

bool D3dGpu::read_stamps(uint32_t slot, std::vector<uint64_t>& ts) {
    const size_t n = ts.size();
    if (!n || n > kSlotQueries) return false;
    slot %= kSlots;
    D3D12_RANGE r{size_t(slot) * kSlotQueries * 8, size_t(slot) * kSlotQueries * 8 + n * 8};
    uint8_t* m = nullptr;
    if (FAILED(qrb_->Map(0, &r, reinterpret_cast<void**>(&m)))) return false;
    memcpy(ts.data(), m + r.Begin, n * 8);
    bool ok = ts.front() && ts.back() && ts.back() >= ts.front();
    memset(m + r.Begin, 0, n * 8);   // for our next read only: the GPU never reads a readback heap
    const D3D12_RANGE none{};
    qrb_->Unmap(0, &none);
    return ok;
}

Buffer D3dGpu::create(uint64_t size) {
    Buffer b;
    ID3D12Resource* r = buffer(dev_, size, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, true);
    b.res = r;
    b.addr = r->GetGPUVirtualAddress();
    b.size = size;
    return b;
}

void D3dGpu::destroy(Buffer& b) {
    bury(static_cast<ID3D12Resource*>(b.res));
    b = Buffer{};
}

void D3dGpu::upload(const Buffer& b, const void* src, uint64_t size, uint64_t off) {
    ID3D12Resource* up = buffer(dev_, size, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, false);
    void* p = nullptr;
    up->Map(0, nullptr, &p);
    memcpy(p, src, size_t(size));
    up->Unmap(0, nullptr);
    try {
        begin_own();
        auto* r = static_cast<ID3D12Resource*>(b.res);
        D3D12_RESOURCE_BARRIER t = transition(r, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        own_->ResourceBarrier(1, &t);
        own_->CopyBufferRegion(r, off, up, 0, size);
        std::swap(t.Transition.StateBefore, t.Transition.StateAfter);
        own_->ResourceBarrier(1, &t);
        submit_own();
    } catch (...) {
        if (!stuck_) up->Release();
        throw;
    }
    up->Release();
}

void D3dGpu::download(const Buffer& b, void* dst, uint64_t size, uint64_t off) {
    ID3D12Resource* rb = buffer(dev_, size, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, false);
    try {
        begin_own();
        auto* r = static_cast<ID3D12Resource*>(b.res);
        D3D12_RESOURCE_BARRIER t = transition(r, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        own_->ResourceBarrier(1, &t);
        own_->CopyBufferRegion(rb, 0, r, off, size);
        std::swap(t.Transition.StateBefore, t.Transition.StateAfter);
        own_->ResourceBarrier(1, &t);
        submit_own();
    } catch (...) {
        if (!stuck_) rb->Release();
        throw;
    }
    void* p = nullptr;
    rb->Map(0, nullptr, &p);
    memcpy(dst, p, size_t(size));
    rb->Unmap(0, nullptr);
    rb->Release();
}

// D3D12_PLACED_SUBRESOURCE_FOOTPRINT of the w x h box of tex's subresource 0 in rows of `pitch` bytes
static D3D12_TEXTURE_COPY_LOCATION placed(ID3D12Device* dev, ID3D12Resource* buf, ID3D12Resource* tex, uint32_t pitch, uint32_t w, uint32_t h) {
    D3D12_RESOURCE_DESC rd = tex->GetDesc();
    rd.Alignment = 0;   // GetCopyableFootprints refuses USE_TIGHT_ALIGNMENT with an alignment
    D3D12_TEXTURE_COPY_LOCATION l{buf, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    dev->GetCopyableFootprints(&rd, 0, 1, 0, &l.PlacedFootprint, nullptr, nullptr, nullptr);
    l.PlacedFootprint.Footprint.Width = w, l.PlacedFootprint.Footprint.Height = h, l.PlacedFootprint.Footprint.RowPitch = pitch;
    return l;
}
static D3D12_TEXTURE_COPY_LOCATION sub0(ID3D12Resource* tex) {
    D3D12_TEXTURE_COPY_LOCATION l{tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    l.SubresourceIndex = 0;
    return l;
}
static D3D12_RESOURCE_BARRIER undo(D3D12_RESOURCE_BARRIER x) {
    std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
    return x;
}

void D3dGpu::copy_textures_to_buffers(const std::vector<TexCopy>& cs) {
    std::vector<D3D12_RESOURCE_BARRIER> bar;
    for (const TexCopy& c : cs) {
        auto* tex = static_cast<ID3D12Resource*>(c.tex.res);
        bar.push_back(transition(static_cast<ID3D12Resource*>(c.dst->res), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST));
        if (c.tex.state != D3D12_RESOURCE_STATE_COPY_SOURCE &&
            std::none_of(bar.begin(), bar.end(), [&](auto& x) { return x.Transition.pResource == tex; }))   // one texture may be two inputs
            bar.push_back(transition(tex, D3D12_RESOURCE_STATES(c.tex.state), D3D12_RESOURCE_STATE_COPY_SOURCE));
    }
    for (auto& x : bar) pend(x);
    settle();
    for (const TexCopy& c : cs) {
        auto* tex = static_cast<ID3D12Resource*>(c.tex.res);
        const D3D12_TEXTURE_COPY_LOCATION to = placed(dev_, static_cast<ID3D12Resource*>(c.dst->res), tex, c.pitch, c.w, c.h), from = sub0(tex);
        const D3D12_BOX box{0, 0, 0, c.w, c.h, 1};
        cl_->CopyTextureRegion(&to, 0, 0, 0, &from, &box);
    }
    for (auto& x : bar) pend(undo(x));
    if (prof_) settle(), stamp("copy_t2b");
}

void D3dGpu::copy_buffer_to_texture(const Buffer& src, uint32_t pitch, const Img& img, uint32_t w, uint32_t h) {
    auto* tex = static_cast<ID3D12Resource*>(img.res);
    auto* s = static_cast<ID3D12Resource*>(src.res);
    const D3D12_RESOURCE_BARRIER bar[2] = {transition(s, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE),
                                           transition(tex, D3D12_RESOURCE_STATES(img.state), D3D12_RESOURCE_STATE_COPY_DEST)};
    const int nb = img.state == D3D12_RESOURCE_STATE_COPY_DEST ? 1 : 2;
    for (int i = 0; i < nb; ++i) pend(bar[i]);
    settle();
    const D3D12_TEXTURE_COPY_LOCATION from = placed(dev_, s, tex, pitch, w, h), to = sub0(tex);
    const D3D12_BOX box{0, 0, 0, w, h, 1};
    cl_->CopyTextureRegion(&to, 0, 0, 0, &from, &box);
    for (int i = 0; i < nb; ++i) pend(undo(bar[i]));
    if (prof_) settle(), stamp("copy_b2t");
}

void D3dGpu::copy_texture(const Img& a, const Img& b, uint32_t w, uint32_t h) {
    auto *src = static_cast<ID3D12Resource*>(a.res), *dst = static_cast<ID3D12Resource*>(b.res);
    const D3D12_RESOURCE_BARRIER bar[2] = {transition(src, D3D12_RESOURCE_STATES(a.state), D3D12_RESOURCE_STATE_COPY_SOURCE),
                                           transition(dst, D3D12_RESOURCE_STATES(b.state), D3D12_RESOURCE_STATE_COPY_DEST)};
    for (auto& x : bar)
        if (x.Transition.StateBefore != x.Transition.StateAfter) pend(x);
    settle();
    const D3D12_TEXTURE_COPY_LOCATION from = sub0(src), to = sub0(dst);
    const D3D12_BOX box{0, 0, 0, w, h, 1};
    cl_->CopyTextureRegion(&to, 0, 0, 0, &from, &box);
    for (auto& x : bar)
        if (x.Transition.StateBefore != x.Transition.StateAfter) pend(undo(x));
    if (prof_) settle(), stamp("copy_t2t");
}

// The ELFs read set 0 at the low 32 bits in its user data entry with the high bits of their own code address, 32 bytes a
// view: the convention of the driver's own descriptor tables, so a shader-visible heap fits (as OpenSR's D3dGpu::init_views,
// OpenRR's D3dDevice::init). Not bound with SetDescriptorHeaps: the game's list keeps its own heaps.
std::string D3dGpu::init_views(const std::filesystem::path& check_spv) {
    if (dev_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) != 32) return "the descriptor size is not 32 bytes";
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kViewRecs * kViews, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    ID3D12DescriptorHeap* h = nullptr;
    if (FAILED(dev_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&h)))) return "CreateDescriptorHeap failed";
    const uint64_t cpu = h->GetCPUDescriptorHandleForHeapStart().ptr;
    // under ReShade's add-on hooks the handles are its own, not the heap's memory and address
    MEMORY_BASIC_INFORMATION mi{};
    if (!VirtualQuery(reinterpret_cast<void*>(cpu), &mi, sizeof mi) || mi.State != MEM_COMMIT ||
        !(mi.Protect & (PAGE_READWRITE | PAGE_WRITECOMBINE | PAGE_NOCACHE))) {
        h->Release();
        return "the descriptor heap is not CPU memory (a layer wraps the device)";
    }
    heap_ = h, heap_cpu_ = cpu, heap_gpu_ = h->GetGPUDescriptorHandleForHeapStart().ptr;
    // the check depends on the driver, not on the context: once per adapter in the process
    static std::mutex m;
    static std::map<uint64_t, std::string> verdicts;
    uint64_t key;
    memcpy(&key, luid_, 8);
    std::lock_guard<std::mutex> l(m);
    auto it = verdicts.find(key);
    if (it == verdicts.end()) {
        std::string why;
        SelfTestMark mark(cache_, dev_, L"views");
        if (mark.left) return "their check never ended on this driver; to try it again delete " + text(mark.run);
        try {
            views_check(check_spv);
            mark.passed = true;
        } catch (const std::exception& e) {
            mark.stuck = stuck_;
            if (stuck_ || FAILED(dev_->GetDeviceRemovedReason())) throw;
            why = e.what();
        }
        it = verdicts.emplace(key, why).first;
    }
    return it->second;
}

// a transition for the next barrier call; one of the same resource still waiting there is taken further (nothing was recorded
// between the two)
void D3dGpu::pend(const D3D12_RESOURCE_BARRIER& b) {
    auto it = std::find_if(pend_.begin(), pend_.end(), [&](auto& x) { return x.Transition.pResource == b.Transition.pResource; });
    if (it == pend_.end()) return void(pend_.push_back(b));
    it->Transition.StateAfter = b.Transition.StateAfter;
    if (it->Transition.StateAfter == it->Transition.StateBefore) pend_.erase(it);
}

void D3dGpu::move(const Img& img, uint32_t want) {
    auto* tex = static_cast<ID3D12Resource*>(img.res);
    if (std::any_of(back_.begin(), back_.end(), [&](auto& x) { return x.Transition.pResource == tex; })) return;
    const D3D12_RESOURCE_BARRIER b = transition(tex, D3D12_RESOURCE_STATES(img.state), D3D12_RESOURCE_STATES(want));
    pend(b);
    back_.push_back(undo(b));
}

void D3dGpu::view_in(const Img& img, uint32_t i, uint32_t fmt) {
    D3D12_SHADER_RESOURCE_VIEW_DESC d{};
    d.Format = DXGI_FORMAT(fmt);
    d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    d.Texture2D.MipLevels = 1;
    dev_->CreateShaderResourceView(static_cast<ID3D12Resource*>(img.res), &d, {size_t(heap_cpu_ + (uint64_t(rec_) * kViews + i) * 32)});
    if (!(img.state & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)) move(img, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
}

void D3dGpu::view_out(const Img& img, uint32_t i, uint32_t fmt) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
    d.Format = DXGI_FORMAT(fmt);
    d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    dev_->CreateUnorderedAccessView(static_cast<ID3D12Resource*>(img.res), nullptr, &d, {size_t(heap_cpu_ + (uint64_t(rec_) * kViews + kViewIn + i) * 32)});
    if (img.state != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) move(img, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
}

void D3dGpu::views_done() {
    for (auto& x : back_) pend(x);
    back_.clear();
}

void D3dGpu::settle() {
    if (dirty_) return barrier();
    if (cl_ && !pend_.empty()) cl_->ResourceBarrier(UINT(pend_.size()), pend_.data());
    pend_.clear();
}

// Known texels through each kind of view, all the unorm codes, and back through the UAVs (views_check_v.comp)
void D3dGpu::views_check(const std::filesystem::path& check_spv) {
    constexpr UINT W = 64, H = 16, N = W * H, P = 512, KIN = 5, KOUT = 3;
    static constexpr DXGI_FORMAT fm[KIN] = {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                            DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R16G16_FLOAT};
    static constexpr UINT bytes[KIN] = {4, 4, 8, 4, 4};
    std::vector<uint32_t> in[KIN], want(N * 15);
    for (UINT k = 0; k < KIN; ++k) in[k].resize(size_t(N) * bytes[k] / 4);
    auto bits = [](float f) { uint32_t u; memcpy(&u, &f, 4); return u; };
    auto half = [&](uint32_t h) {
        const uint32_t s = (h & 0x8000u) << 16, e = (h >> 10) & 31, m = h & 1023;
        return e ? s | ((e + 112u) << 23) | (m << 13) : s | bits(float(m) / 16777216.f);
    };
    auto rnd16 = [](uint32_t i) { const uint32_t h = (i * 2654435761u) >> 13 & 0xffffu; return (h & 0x7c00u) == 0x7c00u ? h & 0xbfffu : h; };   // no inf / NaN
    for (UINT i = 0; i < N; ++i) {
        uint32_t* w = &want[size_t(i) * 15];
        const uint32_t a[4] = {i & 255, (i * 7 + 3) & 255, (255 - i) & 255, (i * 13 + 5) & 255}, b[4] = {i, 1023 - i, (i * 5 + 1) & 1023, i & 3};
        in[0][i] = a[0] | a[1] << 8 | a[2] << 16 | a[3] << 24;
        in[1][i] = b[0] | b[1] << 10 | b[2] << 20 | b[3] << 30;
        for (int c = 0; c < 4; ++c) w[c] = bits(float(a[c]) / 255.f), w[4 + c] = bits(float(b[c]) / (c < 3 ? 1023.f : 3.f));
        for (uint32_t c = 0; c < 4; ++c) {
            const uint32_t h = i * 4 + c < 8 ? i * 4 + c + 1 : rnd16(i * 4 + c);
            in[2][i * 2 + c / 2] |= h << (c % 2 * 16), w[8 + c] = half(h);
        }
        in[3][i] = w[12] = i < 4 ? 0u : (i * 2654435761u) & 0xbf7fffffu;
        const uint32_t m[2] = {rnd16(i * 2 + 9001), rnd16(i * 2 + 9002)};
        in[4][i] = m[0] | m[1] << 16, w[13] = half(m[0]), w[14] = half(m[1]);
    }
    Kernel k = load(check_spv);
    std::vector<ID3D12Resource*> own;
    Buffer got = create(uint64_t(N) * 60);
    auto done = [&] {
        if (stuck_) return;
        for (auto* r : own) r->Release();
        destroy(got), destroy(k);
    };
    try {
        ID3D12Resource* t[KIN + KOUT];
        for (UINT i = 0; i < KIN + KOUT; ++i) {
            D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            D3D12_RESOURCE_DESC rd{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, W, H, 1, 1, fm[i % KIN], {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                   i < KIN ? D3D12_RESOURCE_FLAG_NONE : D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
            check(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&t[i])), "views check texture");
            own.push_back(t[i]);
        }
        ID3D12Resource *up = buffer(dev_, uint64_t(P) * H * KIN, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, false);
        own.push_back(up);
        ID3D12Resource *rb = buffer(dev_, uint64_t(P) * H * KOUT, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, false);
        own.push_back(rb);
        uint8_t* mp = nullptr;
        check(up->Map(0, nullptr, reinterpret_cast<void**>(&mp)), "Map");
        for (UINT i = 0; i < KIN; ++i)
            for (UINT y = 0; y < H; ++y) memcpy(mp + (i * H + y) * P, reinterpret_cast<uint8_t*>(in[i].data()) + size_t(y) * W * bytes[i], size_t(W) * bytes[i]);
        up->Unmap(0, nullptr);
        auto foot = [&](ID3D12Resource* r, UINT i) {
            D3D12_TEXTURE_COPY_LOCATION l{r, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
            l.PlacedFootprint = {UINT64(P) * H * i, {fm[i], W, H, 1, P}};
            return l;
        };
        begin_own();
        for (UINT i = 0; i < KIN; ++i) {
            const D3D12_TEXTURE_COPY_LOCATION to = sub0(t[i]), from = foot(up, i);
            own_->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            view_in({t[i], D3D12_RESOURCE_STATE_COPY_DEST}, i, fm[i]);
        }
        for (UINT i = 0; i < KOUT; ++i) view_out({t[KIN + i], D3D12_RESOURCE_STATE_COPY_DEST}, i, fm[i]);
        const struct { uint64_t dst; int w; } p{got.addr, int(W)};
        dispatch(k, &p, 12, W / 16, H / 16);
        views_done();
        for (UINT i = 0; i < KOUT; ++i) pend(transition(t[KIN + i], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE));
        settle();
        for (UINT i = 0; i < KOUT; ++i) {
            const D3D12_TEXTURE_COPY_LOCATION to = foot(rb, i), from = sub0(t[KIN + i]);
            own_->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        }
        submit_own();
        std::vector<uint32_t> g(want.size());
        download(got, g.data(), g.size() * 4);
        if (g != want) {
            const size_t at = std::mismatch(g.begin(), g.end(), want.begin()).first - g.begin();
            char m[96];
            snprintf(m, sizeof m, "view texel %zu value %zu read %08x, not %08x", at / 15, at % 15, g[at], want[at]);
            throw std::runtime_error(m);
        }
        check(rb->Map(0, nullptr, reinterpret_cast<void**>(&mp)), "Map");
        bool same = true;
        for (UINT i = 0; i < KOUT; ++i)
            for (UINT y = 0; y < H; ++y) same &= !memcmp(mp + (i * H + y) * P, reinterpret_cast<uint8_t*>(in[i].data()) + size_t(y) * W * bytes[i], size_t(W) * bytes[i]);
        const D3D12_RANGE none{};
        rb->Unmap(0, &none);
        if (!same) throw std::runtime_error("a store through a view changed the bits");
    } catch (...) {
        done();
        throw;
    }
    done();
}

bool D3dGpu::cached(const std::filesystem::path& spv_path, uint32_t subgroup, std::filesystem::path& file, std::vector<uint8_t>& elf) const {
    std::ifstream f(spv_path, std::ios::binary);
    if (!f) throw std::runtime_error("cannot open " + text(spv_path));
    std::vector<char> spv((std::istreambuf_iterator<char>(f)), {});
    uint64_t key = fnv(spv.data(), spv.size(), fnv(&subgroup, 4));
    if (cache_.empty()) return false;
    file = std::filesystem::path(cache_) / (spv_path.stem().string() + "-" + hex(key) + ".elf");
    std::ifstream c(file, std::ios::binary);
    std::vector<uint8_t> d((std::istreambuf_iterator<char>(c)), {});
    uint64_t h = 0;
    if (d.size() <= 16 || memcmp(d.data(), kCacheMagic, 8) || (memcpy(&h, d.data() + 8, 8), h != fnv(d.data() + 16, d.size() - 16))) return false;
    elf.assign(d.begin() + 16, d.end());
    return true;
}

void D3dGpu::precompile(std::vector<std::filesystem::path> spvs) {
    std::erase_if(spvs, [this](const std::filesystem::path& p) {
        std::filesystem::path file;
        std::vector<uint8_t> elf;
        std::error_code ec;
        return !std::filesystem::exists(p, ec) || cached(p, 0, file, elf);
    });
    if (spvs.empty()) return;
    compiler();
    std::sort(spvs.begin(), spvs.end(), [](const auto& a, const auto& b) { return std::filesystem::file_size(a) > std::filesystem::file_size(b); });
    auto todo = std::make_shared<const std::vector<std::filesystem::path>>(std::move(spvs));
    auto next = std::make_shared<std::atomic<size_t>>(0);
    for (int t = 0; t < 4; ++t)
        warm_.emplace_back([this, todo, next](std::stop_token stop) {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            for (size_t i; !stop.stop_requested() && (i = (*next)++) < todo->size();)
                try {
                    auto elf = elf_of((*todo)[i], 0);
                    std::lock_guard l(made_m_);
                    made_[(*todo)[i]] = std::move(elf);
                } catch (const std::exception&) {   // load() meets it again and tells
                }
        });
}

void D3dGpu::precompiled() {
    for (auto& t : warm_) t.join();
    warm_.clear();
}

std::vector<uint8_t> D3dGpu::elf_of(const std::filesystem::path& spv_path, uint32_t subgroup) {
    std::filesystem::path file;
    std::vector<uint8_t> elf;
    if (cached(spv_path, subgroup, file, elf)) {
        ++hits_;
        return elf;
    }
    elf = compiler()->pipeline_elf(spv_path, subgroup);
    if (elf.empty()) throw std::runtime_error("the Vulkan driver gave no pipeline ELF for " + text(spv_path));
    ++misses_;
    if (!file.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(file.parent_path(), ec);
        std::filesystem::path tmp = file;
        tmp += L".tmp";
        std::ofstream o(tmp, std::ios::binary);
        uint64_t h = fnv(elf.data(), elf.size());
        o.write(kCacheMagic, 8);
        o.write(reinterpret_cast<const char*>(&h), 8);
        o.write(reinterpret_cast<const char*>(elf.data()), std::streamsize(elf.size()));
        o.close();
        if (o) std::filesystem::rename(tmp, file, ec);
        else std::filesystem::remove(tmp, ec);
    }
    return elf;
}

// The ELF can come chained to a D3D12 desc that carries our root signature and an empty DXIL kernel: the driver runs
// the ELF and the D3D12 runtime knows the PSO's root signature (after CreateComputePipelineFromElf it knows none, and
// the debug layer flags every Dispatch, docs/D3D12-DEBUG.md). Not documented as such, so the first load runs fill32
// built that way and checks what it wrote; anything else and every PSO comes from CreateComputePipelineFromElf.
Kernel D3dGpu::load(const std::filesystem::path& spv_path, uint32_t subgroup) {
    if (desc_ < 0) desc_ = desc_works(spv_path.parent_path() / "fill32.spv");
    if (desc_ == 1) {
        try {
            return load_elf(spv_path, subgroup, true);
        } catch (const std::exception&) {   // this kernel through the plain ELF call
        }
    }
    return load_elf(spv_path, subgroup, false);
}

// Only a PSO the driver refuses is an answer; a list that does not finish or a removed device is thrown (the readback was
// never written, and nothing more of ours should run).
bool D3dGpu::desc_works(const std::filesystem::path& fill32_spv) {
    SelfTestMark mark(cache_, dev_);
    if (mark.left) throw std::runtime_error("the self-test never ended on this driver; to try it again delete " + text(mark.run));
    try {
        bool with = !getenv("OFG_ELF_ONLY");   // env: tests, A/B
        if (with) try {
            Kernel k = load_elf(fill32_spv, 0, true);
            destroy(k);
        } catch (const std::exception&) {
            with = false;
        }
        with = with && fill_check(fill32_spv, true);
        if (!with && !fill_check(fill32_spv, false)) throw std::runtime_error("pipeline checks failed: wrong output with and without root signature");   // no ELF path that works
        mark.passed = true;
        return with;
    } catch (...) {
        mark.stuck = stuck_;
        throw;
    }
}

bool D3dGpu::fill_check(const std::filesystem::path& fill32_spv, bool desc) {
    Kernel k = load_elf(fill32_spv, 0, desc);
    Buffer b = create(256);
    const struct { uint64_t buf; uint32_t n, v; } p{b.addr, 64, 0x0fc0ffeeu};
    begin_own();
    dispatch(k, &p, sizeof p, 1);
    submit_own();
    uint32_t v[64] = {};
    download(b, v, sizeof v);
    destroy(k), destroy(b);
    return std::all_of(v, v + 64, [](uint32_t x) { return x == 0x0fc0ffeeu; });
}

Kernel D3dGpu::load_elf(const std::filesystem::path& spv_path, uint32_t subgroup, bool desc) {
    std::vector<uint8_t> elf;
    {
        std::lock_guard l(made_m_);
        if (auto n = made_.extract(spv_path)) elf = std::move(n.mapped());
    }
    if (elf.empty()) elf = elf_of(spv_path, subgroup);
    if (!mach_ && elf.size() > 0x34 && !memcmp(elf.data(), "\x7f" "ELF", 4)) mach_ = elf[0x30];
    std::vector<uint8_t> patched;
    try {
        patched = patch_elf(elf);
    } catch (const std::exception& x) {
        throw std::runtime_error(spv_path.stem().string() + ": " + x.what());
    }
    AmdElfInfo info;
    info.elf = patched.data();
    info.size = patched.size();
    elf_threads(elf, info.threads);
    Kernel k;
    k.name = spv_path.stem().string();
    ID3D12PipelineState* pso = nullptr;
    if (desc) {
        static constexpr uint8_t kNopCs[] = {
#include "nop_cs.inc"
        };
        D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
        d.pRootSignature = rs_;
        d.CS = {kNopCs, sizeof kNopCs};
        check(static_cast<AmdDevice5*>(ext_)->CreateComputePipelineState(&info, &d, IID_PPV_ARGS(&pso)), ("CreateComputePipelineState (ELF) " + k.name).c_str());
    } else {
        check(static_cast<AmdDevice5*>(ext_)->CreateComputePipelineFromElf(&info, IID_PPV_ARGS(&pso)), ("CreateComputePipelineFromElf " + k.name).c_str());
    }
    pso->SetName(spv_path.stem().wstring().c_str());
    k.pso = pso;
    return k;
}

void D3dGpu::destroy(Kernel& k) {
    bury(static_cast<ID3D12PipelineState*>(k.pso));
    k = Kernel{};
}

void D3dGpu::dispatch(const Kernel& k, const void* push, uint32_t push_size, uint32_t gx, uint32_t gy, uint32_t gz) {
    if (!cl_) throw std::runtime_error("D3dGpu: recording outside bind()");
    settle();   // every dispatch sees the previous ones (the chain is a strict sequence)
    if (bound_ != &k) cl_->SetPipelineState(static_cast<ID3D12PipelineState*>(k.pso)), bound_ = &k;
    uint32_t rc[kRootDwords];
    root_constants(push, push_size, rc);
    rc[61] = heap_ ? uint32_t(heap_gpu_ + uint64_t(rec_) * kViews * 32) : 0;   // set 0 of the *_v kernels
    cl_->SetComputeRoot32BitConstants(0, kRootDwords, rc, 0);
    if (gx && gy && gz) cl_->Dispatch(gx, gy, gz);
    dirty_ = true;
    if (prof_) stamp(k.name.c_str());
}

void D3dGpu::barrier() {
    if (!cl_) return;
    D3D12_RESOURCE_BARRIER u{};
    u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    pend_.insert(pend_.begin(), u);
    dirty_ = false;
    settle();
}

void D3dGpu::stamp(const char* label) {
    if (cl_ && nquery_ < kSlotQueries) cl_->EndQuery(qh_, D3D12_QUERY_TYPE_TIMESTAMP, slot_ * kSlotQueries + nquery_++), lab_[slot_].push_back(label);
}

}  // namespace ofg
