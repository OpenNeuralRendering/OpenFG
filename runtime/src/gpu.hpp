// SPDX-License-Identifier: GPL-3.0-or-later
// The kernels on the host's D3D12 device (or its Vulkan device, VkHostGpu). As OpenRR (OpenNR-Denoiser, ours, commit 3d36ea5,
// gpu/include/opennr_rr/d3d12.hpp + gpu/src/d3d12.cpp, docs/FASE10-D3D12-RUNTIME.md): the pipeline ELF the AMD
// Vulkan driver builds for our SPIR-V goes to the AMD D3D12 driver (IAmdExtD3DDevice5::CreateComputePipelineFromElf)
// with the push constants moved to root constants; buffers are reached by GPU virtual address. The *_v kernels also reach
// the game's textures through set 0, a descriptor heap of ours the list is not told about (init_views).
// Trimmed here: no sampler table, no indirect dispatch.
#pragma once
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct ID3D12Device;
struct ID3D12CommandQueue;
struct ID3D12CommandAllocator;
struct ID3D12GraphicsCommandList;
struct ID3D12Fence;
struct ID3D12RootSignature;
struct ID3D12QueryHeap;
struct ID3D12DescriptorHeap;
struct D3D12_RESOURCE_BARRIER;
struct ID3D12Resource;
struct IUnknown;

namespace ofg {

// ExitProcess state for a host that links the runtime in and has its own DllMain (openfg-amd.asi)
void set_process_exiting();
bool is_process_exiting();
// Accepted for openfg-amd.asi's Shutdown: OfgDestroy already frees a context 2 s later, nothing is waited on here
void drain_retired_contexts(uint32_t timeout_ms);

// a path for a message, in UTF-8: path::string() throws on a name the ANSI code page does not have
inline std::string text(const std::filesystem::path& p) {
    const auto s = p.u8string();
    return {s.begin(), s.end()};
}

struct VkInst;   // vkinst.hpp

struct Buffer {
    void* res = nullptr;   // ID3D12Resource* / VkBuffer
    uint64_t addr = 0;
    uint64_t size = 0;
    void* mem = nullptr;   // VkDeviceMemory (Vulkan host)
};

struct Kernel {
    void* pso = nullptr;   // ID3D12PipelineState* / VkPipeline
    std::string name;
    bool views = false;    // Vulkan: a *_v kernel (its pipeline layout has set 0)
};

// a host texture: ID3D12Resource* + D3D12_RESOURCE_STATES, or VkImage + VkImageLayout + VkFormat; bpp: bytes a texel
// of what is copied (the depth aspect of a depth/stencil image)
struct Img {
    void* res = nullptr;
    uint32_t state = 0;
    uint32_t format = 0;
    uint32_t bpp = 4;
};
// texture (subresource 0, box from (0, 0)) -> buffer, rows `pitch` bytes apart (multiple of 256)
struct TexCopy {
    Img tex;
    const Buffer* dst;
    uint32_t pitch, w, h;
};
// the *_v kernels' set 0 (views.glsl): game_in, then game_out
constexpr uint32_t kViewIn = 5, kViewOut = 5, kViews = kViewIn + kViewOut;

// The adapter as the kernel driver and Plug and Play report it (by LUID), not what a DXGI / Vulkan / D3DKMT vendor spoof shows
struct RealAdapterInfo {
    bool ok = false;
    uint32_t vendor_id = 0, device_id = 0, rev_id = 0;
    std::string name;
};
RealAdapterInfo query_real_adapter_info(const uint8_t luid[8]);

struct PipeBin {
    std::vector<uint8_t> key, data;
};

// A Vulkan device on the same adapter that only compiles: SPIR-V -> the driver's pipeline ELF, or (binaries) its
// VK_KHR_pipeline_binary for another device whose driver key is pipeline_key().
class VkCompiler {
public:
    VkCompiler();
    ~VkCompiler();
    bool init(const uint8_t luid[8], std::string& err, bool binaries = false);
    std::vector<uint8_t> pipeline_key();
    std::vector<PipeBin> pipeline_binaries(const std::filesystem::path& spv_path, uint32_t subgroup);
    std::vector<uint8_t> pipeline_elf(const std::filesystem::path& spv_path, uint32_t subgroup);
    std::string name, driver_info;
    uint32_t driver_version = 0;
    bool coopmat = false;

private:
    void* pipeline(const std::filesystem::path& spv_path, uint32_t subgroup, uint32_t flags, const void* next = nullptr);
    struct Impl;
    std::unique_ptr<Impl> p_;
};

constexpr uint32_t kRootDwords = 62;
constexpr uint32_t kMaxPushBytes = 61 * 4;
std::vector<uint8_t> patch_elf(const std::vector<uint8_t>& vk_elf);
void elf_threads(const std::vector<uint8_t>& elf, uint32_t t[3]);

// What the chain records with on the host's device: D3dGpu (D3D12 lists) or VkHostGpu (Vulkan command buffers)
class Gpu {
public:
    static constexpr uint32_t kSlots = 8;          // recordings in flight (upload ring, timestamps)
    static constexpr uint32_t kSlotQueries = 512;

    virtual ~Gpu() = default;
    uint64_t timestamp_frequency() const { return ts_freq_; }
    uint32_t cache_hits() const { return hits_; }
    uint32_t cache_misses() const { return misses_; }
    uint32_t mach() const { return mach_; }   // EF_AMDGPU_MACH of the first driver ELF (0x4e gfx1201), 0 before
    bool mach_named() const { return mach_named_; }   // no ELF: the Vulkan device's name or PCI id told it (VkHostGpu)

    // recording into cl (ID3D12GraphicsCommandList* / VkCommandBuffer) until unbind() (ring slot for timestamps)
    virtual void bind(void* cl, uint32_t slot) = 0;
    virtual void unbind() = 0;
    virtual void* list() const = 0;
    virtual bool read_stamps(uint32_t slot, std::vector<uint64_t>& ts) = 0;

    virtual Buffer create(uint64_t size) = 0;   // zeroed
    virtual void destroy(Buffer& b) = 0;
    virtual void upload(const Buffer& b, const void* src, uint64_t size, uint64_t off = 0) = 0;
    virtual void download(const Buffer& b, void* dst, uint64_t size, uint64_t off = 0) = 0;
    virtual Kernel load(const std::filesystem::path& spv_path, uint32_t subgroup = 0) = 0;
    virtual void destroy(Kernel& k) = 0;
    virtual void dispatch(const Kernel& k, const void* push, uint32_t push_size, uint32_t gx, uint32_t gy = 1, uint32_t gz = 1) = 0;
    virtual void barrier() = 0;   // the dispatches before seen by the ones after (all buffers)
    virtual void stamp(const char* label = "#") = 0;
    bool prof() const { return prof_; }
    const std::vector<std::string>& labels(uint32_t slot) const { return lab_[slot % kSlots]; }
    uint32_t queries() const { return nquery_; }

    // the textures go to a copy state and back to their own, all in one barrier
    virtual void copy_textures_to_buffers(const std::vector<TexCopy>& c) = 0;
    // buffer rows `pitch` apart -> texture (0, 0) w x h, the texture to a copy state and back
    virtual void copy_buffer_to_texture(const Buffer& src, uint32_t pitch, const Img& tex, uint32_t w, uint32_t h) = 0;
    // the w x h texels at (0, 0), between formats a copy takes; both textures to a copy state and back
    virtual void copy_texture(const Img& src, const Img& dst, uint32_t w, uint32_t h) = 0;

    // for the next dispatches of a *_v kernel: game_in[i] / game_out[i] = tex as DXGI format fmt; views_done() gives the
    // textures their own state back; settle(): every state back now (the host records next)
    virtual void view_in(const Img&, uint32_t, uint32_t) {}
    virtual void view_out(const Img&, uint32_t, uint32_t) {}
    virtual void views_done() {}
    virtual void settle() {}

protected:
    uint64_t ts_freq_ = 1;
    uint32_t slot_ = 0, nquery_ = 0;
    std::atomic<uint32_t> hits_{0}, misses_{0};
    uint32_t mach_ = 0;
    bool mach_named_ = false;
    bool prof_ = getenv("OFG_PROF") != nullptr;
    std::vector<std::string> lab_[kSlots];
};

class D3dGpu : public Gpu {
public:
    D3dGpu();
    ~D3dGpu() override;
    bool init(ID3D12Device* dev, const RealAdapterInfo& adapter, const std::wstring& cache_dir, std::string& err);
    ID3D12Device* d3d() const { return dev_; }
    bool rs_on_pso() const { return desc_ == 1; }   // the PSOs carry our root signature (D3dGpu::load)
    VkCompiler* compiler_made() const { return compiler_.get(); }   // null while every ELF came from the cache

    void bind(void* cl, uint32_t slot) override;
    void unbind() override;
    void* list() const override { return cl_; }
    bool read_stamps(uint32_t slot, std::vector<uint64_t>& ts) override;
    // a list of its own (create-time work, tests): begin_own(), recording, submit_own() waits
    void begin_own();
    void submit_own();

    Buffer create(uint64_t size) override;
    void destroy(Buffer& b) override;
    void upload(const Buffer& b, const void* src, uint64_t size, uint64_t off = 0) override;   // own list, waits
    void download(const Buffer& b, void* dst, uint64_t size, uint64_t off = 0) override;       // own list, waits
    Kernel load(const std::filesystem::path& spv_path, uint32_t subgroup = 0) override;
    // the ELFs the cache does not have, compiled on other threads until precompiled(): load() takes them from made_
    void precompile(std::vector<std::filesystem::path> spvs);
    void precompiled();
    void destroy(Kernel& k) override;
    void dispatch(const Kernel& k, const void* push, uint32_t push_size, uint32_t gx, uint32_t gy = 1, uint32_t gz = 1) override;
    void barrier() override;   // UAV barrier (all buffers)
    void stamp(const char* label = "#") override;

    void copy_textures_to_buffers(const std::vector<TexCopy>& c) override;
    void copy_buffer_to_texture(const Buffer& src, uint32_t pitch, const Img& tex, uint32_t w, uint32_t h) override;
    void copy_texture(const Img& src, const Img& dst, uint32_t w, uint32_t h) override;

    // the descriptor heap and the check that the *_v kernels read and store the bits through it; not empty: why not
    std::string init_views(const std::filesystem::path& check_spv);
    void view_in(const Img& tex, uint32_t i, uint32_t fmt) override;
    void view_out(const Img& tex, uint32_t i, uint32_t fmt) override;
    void views_done() override;
    void settle() override;

private:
    void views_check(const std::filesystem::path& check_spv);
    void move(const Img& tex, uint32_t want);
    void pend(const D3D12_RESOURCE_BARRIER& b);
    bool cached(const std::filesystem::path& spv_path, uint32_t subgroup, std::filesystem::path& file, std::vector<uint8_t>& elf) const;
    std::vector<uint8_t> elf_of(const std::filesystem::path& spv_path, uint32_t subgroup);
    Kernel load_elf(const std::filesystem::path& spv_path, uint32_t subgroup, bool desc);
    bool desc_works(const std::filesystem::path& fill32_spv);
    bool fill_check(const std::filesystem::path& fill32_spv, bool desc);
    VkCompiler* compiler();
    bool wait_own();   // false: the own list did not finish in 20 s
    void bury(IUnknown* u);

    ID3D12Device* dev_ = nullptr;
    void* ext_ = nullptr;   // IAmdExtD3DDevice5
    int desc_ = -1;         // ELF + D3D12 desc works: -1 not tried yet
    uint8_t luid_[8] = {};
    std::unique_ptr<VkCompiler> compiler_;   // made at the first ELF the cache does not have
    std::wstring cache_;
    ID3D12RootSignature* rs_ = nullptr;
    ID3D12CommandQueue* q_ = nullptr;
    ID3D12CommandAllocator* ca_ = nullptr;
    ID3D12GraphicsCommandList* own_ = nullptr;
    ID3D12Fence* fence_ = nullptr;
    uint64_t fv_ = 0;
    bool stuck_ = false;   // a list of ours did not finish: no more own work
    ID3D12QueryHeap* qh_ = nullptr;
    ID3D12Resource* qrb_ = nullptr;
    ID3D12GraphicsCommandList* cl_ = nullptr;
    bool dirty_ = false;
    std::vector<D3D12_RESOURCE_BARRIER> pend_, back_;   // for the next barrier call; the views' textures to their own state
    static constexpr uint32_t kViewRecs = 64;           // recordings (binds) whose descriptors the heap holds
    ID3D12DescriptorHeap* heap_ = nullptr;
    uint64_t heap_cpu_ = 0, heap_gpu_ = 0;
    uint32_t rec_ = 0;
    const Kernel* bound_ = nullptr;
    std::mutex own_m_;
    std::vector<std::pair<uint64_t, IUnknown*>> grave_;
    uint64_t binds_ = 0;
    std::mutex made_m_;
    std::map<std::filesystem::path, std::vector<uint8_t>> made_;
    std::vector<std::jthread> warm_;   // last: joined before what they use goes
};

// The game's own VkDevice (made with OfgPrepareVkDevice's additions): SPIR-V straight to pipelines there, buffers by
// device address, everything recorded into the host's command buffers. No queue of its own: the weights upload and
// the zero fill of new buffers go into the next recording. vkhost.cpp.
class VkHostGpu : public Gpu {
public:
    VkHostGpu();
    ~VkHostGpu() override;
    // vi: the instance-level functions; phys / dev: VkPhysicalDevice / VkDevice; gdpa: PFN_vkGetDeviceProcAddr (null: vi's)
    bool init(const VkInst& vi, void* phys, void* dev, void* gdpa, std::string& err);
    // after init: the kernels compiled on a device of an instance of ours (luid: the GPU's), not on the game's under the
    // driver's profile for that game (Red Dead Redemption 2's turns the compiler's loop unrolling off: 0.5 -> 2.8 ms). cache:
    // the folder their binaries are kept in (empty: none), the instance is made at the first one missing there
    bool compile_apart(const uint8_t luid[8], const std::wstring& cache, std::string& err);
    const std::string& apart_error() const;   // why it stopped at some kernel, the rest on the game's device
    void compile_done();   // our device goes, before OfgCreateVk returns: the host lets it past its hooks only until then
    // Proton: the D3D12 device is vkd3d-proton's. init_vkd3d takes its VkDevice; bind() then takes the game's
    // ID3D12GraphicsCommandList and records into it through vkd3d-proton's interop, d3d12_image() gives a D3D12 texture
    // as vkd3d-proton's image (VkImage, the layout of `state`, its VkFormat). note: features vkd3d-proton did not enable
    static bool is_vkd3d(ID3D12Device* d3d);
    bool init_vkd3d(ID3D12Device* d3d, std::string& err, std::string& note);
    Img d3d12_image(void* resource, uint32_t state) const;
    std::string name;   // vkd3d-proton's Vulkan device (init_vkd3d)
    // vkd3d-proton: out of the interop and back while bound, so the host can record D3D12 commands in between
    void pause();
    void resume();

    void bind(void* cl, uint32_t slot) override;
    void unbind() override;
    void* list() const override;
    bool read_stamps(uint32_t slot, std::vector<uint64_t>& ts) override;

    Buffer create(uint64_t size) override;
    void destroy(Buffer& b) override;
    void upload(const Buffer& b, const void* src, uint64_t size, uint64_t off = 0) override;   // at the next bind
    void download(const Buffer& b, void* dst, uint64_t size, uint64_t off = 0) override;       // not offered (throws)
    Kernel load(const std::filesystem::path& spv_path, uint32_t subgroup = 0) override;
    // as D3dGpu's: the pipelines built on other threads until precompiled(), then load() hands them out
    void precompile(std::vector<std::filesystem::path> spvs);
    void precompiled();
    void destroy(Kernel& k) override;
    void dispatch(const Kernel& k, const void* push, uint32_t push_size, uint32_t gx, uint32_t gy = 1, uint32_t gz = 1) override;
    void barrier() override;
    void stamp(const char* label = "#") override;

    void copy_textures_to_buffers(const std::vector<TexCopy>& c) override;
    void copy_buffer_to_texture(const Buffer& src, uint32_t pitch, const Img& tex, uint32_t w, uint32_t h) override;
    void copy_texture(const Img& src, const Img& dst, uint32_t w, uint32_t h) override;

    // set 0 of the *_v kernels; not empty: why not (the device was made without the features). view_in / view_out take a
    // DXGI format under vkd3d-proton (viewable: its image of a texture of format raw can be seen as that), else the VkFormat
    std::string init_views();
    static bool viewable(const Img& tex, uint32_t raw, uint32_t dxgi);
    void view_in(const Img& tex, uint32_t i, uint32_t fmt) override;
    void view_out(const Img& tex, uint32_t i, uint32_t fmt) override;
    void views_done() override;

private:
    void view(const Img& tex, uint32_t i, uint32_t fmt, bool out);
    struct Impl;
    std::unique_ptr<Impl> p_;
};

// at the game's vkCreateDevice (vkhost.cpp): what the kernels need added to its VkDeviceCreateInfo
int vk_prepare_device(const VkInst& vi, void* phys, const void* in, void* out, void** token, std::string& why);
int vk_finish_device(void* token, void* device, std::string* added);

}  // namespace ofg
