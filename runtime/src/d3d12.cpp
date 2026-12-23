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

#include "gpu.hpp"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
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

uint64_t fnv(const void* p, size_t n, uint64_t h = 1469598103934665603ull) {
    auto b = static_cast<const uint8_t*>(p);
    for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 1099511628211ull;
    return h;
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
        if (e[i] == 0xce) { need(i, 5), i += 5; continue; }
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

D3dGpu::~D3dGpu() {
    if (q_ && fence_ && (stuck_ || !wait_own())) return;   // our queue still holds work: everything it may read stays
    for (auto& g : grave_) g.second->Release();
    release(qrb_), release(qh_), release(fence_), release(own_), release(ca_), release(q_), release(rs_);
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
    cl_->SetComputeRootSignature(rs_);
}

void D3dGpu::unbind() {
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

void D3dGpu::copy_texture_to_buffer(const Img& img, const Buffer& dst, uint64_t off, uint32_t pitch, uint32_t w, uint32_t h) {
    auto* tex = static_cast<ID3D12Resource*>(img.res);
    const uint32_t state = img.state;
    auto* d = static_cast<ID3D12Resource*>(dst.res);
    if (dirty_) barrier();
    D3D12_RESOURCE_BARRIER bar[2] = {transition(d, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST),
                                     transition(tex, D3D12_RESOURCE_STATES(state), D3D12_RESOURCE_STATE_COPY_SOURCE)};
    const UINT nb = state == D3D12_RESOURCE_STATE_COPY_SOURCE ? 1 : 2;
    cl_->ResourceBarrier(nb, bar);
    D3D12_RESOURCE_DESC rd = tex->GetDesc();
    rd.Alignment = 0;   // GetCopyableFootprints refuses USE_TIGHT_ALIGNMENT with an alignment
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    dev_->GetCopyableFootprints(&rd, 0, 1, off, &fp, nullptr, nullptr, nullptr);
    fp.Footprint.Width = w, fp.Footprint.Height = h, fp.Footprint.RowPitch = pitch;
    D3D12_TEXTURE_COPY_LOCATION to{d, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    to.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION from{tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    from.SubresourceIndex = 0;
    D3D12_BOX box{0, 0, 0, w, h, 1};
    cl_->CopyTextureRegion(&to, 0, 0, 0, &from, &box);
    for (auto& x : bar) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
    cl_->ResourceBarrier(nb, bar);
    if (prof_) stamp("copy_t2b");
}

void D3dGpu::copy_buffer_to_texture(const Buffer& src, uint32_t pitch, const Img& img, uint32_t w, uint32_t h) {
    auto* tex = static_cast<ID3D12Resource*>(img.res);
    const uint32_t state = img.state;
    auto* s = static_cast<ID3D12Resource*>(src.res);
    if (dirty_) barrier();
    D3D12_RESOURCE_BARRIER bar[2] = {transition(s, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE),
                                     transition(tex, D3D12_RESOURCE_STATES(state), D3D12_RESOURCE_STATE_COPY_DEST)};
    const UINT nb = state == D3D12_RESOURCE_STATE_COPY_DEST ? 1 : 2;
    cl_->ResourceBarrier(nb, bar);
    D3D12_RESOURCE_DESC rd = tex->GetDesc();
    rd.Alignment = 0;   // GetCopyableFootprints refuses USE_TIGHT_ALIGNMENT with an alignment
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    dev_->GetCopyableFootprints(&rd, 0, 1, 0, &fp, nullptr, nullptr, nullptr);
    fp.Footprint.Width = w, fp.Footprint.Height = h, fp.Footprint.RowPitch = pitch;
    D3D12_TEXTURE_COPY_LOCATION from{s, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    from.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION to{tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    to.SubresourceIndex = 0;
    D3D12_BOX box{0, 0, 0, w, h, 1};
    cl_->CopyTextureRegion(&to, 0, 0, 0, &from, &box);
    for (auto& t : bar) std::swap(t.Transition.StateBefore, t.Transition.StateAfter);
    cl_->ResourceBarrier(nb, bar);
    if (prof_) stamp("copy_b2t");
}

std::vector<uint8_t> D3dGpu::elf_of(const std::filesystem::path& spv_path, uint32_t subgroup) {
    std::ifstream f(spv_path, std::ios::binary);
    if (!f) throw std::runtime_error("cannot open " + text(spv_path));
    std::vector<char> spv((std::istreambuf_iterator<char>(f)), {});
    uint64_t key = fnv(spv.data(), spv.size(), fnv(&subgroup, 4));
    std::filesystem::path file;
    if (!cache_.empty()) {
        file = std::filesystem::path(cache_) / (spv_path.stem().string() + "-" + hex(key) + ".elf");
        std::ifstream c(file, std::ios::binary);
        std::vector<uint8_t> d((std::istreambuf_iterator<char>(c)), {});
        uint64_t h = 0;
        if (d.size() > 16 && !memcmp(d.data(), kCacheMagic, 8) && (memcpy(&h, d.data() + 8, 8), h == fnv(d.data() + 16, d.size() - 16))) {
            ++hits_;
            return std::vector<uint8_t>(d.begin() + 16, d.end());
        }
    }
    std::vector<uint8_t> elf = compiler()->pipeline_elf(spv_path, subgroup);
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
    if (desc_ < 0) desc_ = !getenv("OFG_ELF_ONLY") && desc_works(spv_path.parent_path() / "fill32.spv");   // env: tests, A/B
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
    try {
        Kernel k = load_elf(fill32_spv, 0, true);
        destroy(k);
    } catch (const std::exception&) {
        return false;
    }
    if (fill_check(fill32_spv, true)) return true;
    if (!fill_check(fill32_spv, false)) throw std::runtime_error("pipeline checks failed: wrong output with and without root signature");   // no ELF path that works
    return false;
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
    std::vector<uint8_t> elf = elf_of(spv_path, subgroup);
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
    if (dirty_) barrier();   // every dispatch sees the previous ones (the chain is a strict sequence)
    if (bound_ != &k) cl_->SetPipelineState(static_cast<ID3D12PipelineState*>(k.pso)), bound_ = &k;
    uint32_t rc[kRootDwords];
    root_constants(push, push_size, rc);
    cl_->SetComputeRoot32BitConstants(0, kRootDwords, rc, 0);
    if (gx && gy && gz) cl_->Dispatch(gx, gy, gz);
    dirty_ = true;
    if (prof_) stamp(k.name.c_str());
}

void D3dGpu::barrier() {
    if (!cl_) return;
    D3D12_RESOURCE_BARRIER u{};
    u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    cl_->ResourceBarrier(1, &u);
    dirty_ = false;
}

void D3dGpu::stamp(const char* label) {
    if (cl_ && nquery_ < kSlotQueries) cl_->EndQuery(qh_, D3D12_QUERY_TYPE_TIMESTAMP, slot_ * kSlotQueries + nquery_++), lab_[slot_].push_back(label);
}

}  // namespace ofg
