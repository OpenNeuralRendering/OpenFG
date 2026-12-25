// SPDX-License-Identifier: GPL-3.0-or-later
// The Vulkan host: the chain on the game's VkDevice, recorded into the host's command buffers (FG Input Upscaler /
// FSR FG on a Vulkan game). As the D3D12 path, without ELF: the driver builds the SPIR-V straight on the game's device,
// push constants as in gpu_fg/src/vk.cpp (the harness that matched the chain bit for bit). The device setup follows
// OpenRR's (OpenNR-Denoiser runtime/src/vk_host.cpp, ours): what the kernels' OpCapability list needs goes into
// the game's VkDeviceCreateInfo, the game's own structures switched in place and put back after the create. Unlike
// OpenRR no queue is added: the weights upload and the zero fill of new buffers are recorded at the next bind. The
// GPU generation (which DL1Net kernels) comes from the driver's ELF of fill4 on the game's device itself, through
// VK_KHR_pipeline_executable_properties added with the rest (no device of our own: it would go through the host's
// Vulkan hooks); without it the generation is unknown and the runtime refuses, as on D3D12.
//
// Under Proton the D3D12 device is vkd3d-proton's (VkHostGpu::init_vkd3d): the same chain on its own VkDevice, recorded
// into the game's D3D12 lists through vkd3d-proton's interop between two full barriers, the game's textures read as
// vkd3d-proton's images. The approach of TheAutomatic's OpenRR-ASI Linux port (OpenRR d23944a).
#include "gpu.hpp"
#include "vkinst.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#endif
#include <vulkan/vulkan.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <functional>
#include <mutex>
#include <set>
#include <stdexcept>

#ifdef _WIN32
// vkd3d-proton's interop interfaces (include/vkd3d_device_vkd3d_ext.idl, LGPL-2.1-or-later, the vkd3d-proton authors),
// as TheAutomatic's OpenRR-ASI Linux port declares them (asi/src/rr_pe_vkd3d_interop.hpp)
MIDL_INTERFACE("39da4e09-bd1c-4198-9fae-86bbe3be41fd")
ID3D12DXVKInteropDevice : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetDXGIAdapter(REFIID iid, void** object) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetInstanceExtensions(UINT* count, const char** extensions) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeviceExtensions(UINT* count, const char** extensions) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeviceFeatures(const VkPhysicalDeviceFeatures2** features) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetVulkanHandles(VkInstance* instance, VkPhysicalDevice* physical, VkDevice* device) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetVulkanQueueInfo(ID3D12CommandQueue* queue, VkQueue* vk_queue, UINT32* family) = 0;
    virtual void STDMETHODCALLTYPE GetVulkanImageLayout(ID3D12Resource* resource, D3D12_RESOURCE_STATES state, VkImageLayout* layout) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetVulkanResourceInfo(ID3D12Resource* resource, UINT64* handle, UINT64* offset) = 0;
    virtual HRESULT STDMETHODCALLTYPE LockCommandQueue(ID3D12CommandQueue* queue) = 0;
    virtual HRESULT STDMETHODCALLTYPE UnlockCommandQueue(ID3D12CommandQueue* queue) = 0;
};
MIDL_INTERFACE("902d8115-59eb-4406-9518-fe00f991ee65")
ID3D12DXVKInteropDevice1 : public ID3D12DXVKInteropDevice {
    virtual HRESULT STDMETHODCALLTYPE GetVulkanResourceInfo1(ID3D12Resource* resource, UINT64* handle, UINT64* offset, VkFormat* format) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateInteropCommandQueue(const D3D12_COMMAND_QUEUE_DESC* desc, UINT32 family, ID3D12CommandQueue** queue) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateInteropCommandAllocator(D3D12_COMMAND_LIST_TYPE type, UINT32 family, ID3D12CommandAllocator** allocator) = 0;
    virtual HRESULT STDMETHODCALLTYPE BeginVkCommandBufferInterop(ID3D12CommandList* list, VkCommandBuffer* cmd) = 0;
    virtual HRESULT STDMETHODCALLTYPE EndVkCommandBufferInterop(ID3D12CommandList* list) = 0;
};
#else
struct ID3D12DXVKInteropDevice1;   // the interop is vkd3d-proton's, inside the Windows build under Proton
#endif

namespace ofg {

namespace {

// the GPU generation when no driver ELF says it (RADV, or a device made without pipeline executable properties): RADV's
// device name ("... (RADV GFX1201)", older Mesa "(RADV NAVI31)"), else the PCI id; 0 when neither is known
uint32_t mach_of_device(const VkInst& vi, VkPhysicalDevice phys) {
    VkPhysicalDeviceProperties p{};
    vi.GetPhysicalDeviceProperties(phys, &p);
    if (p.vendorID != 0x1002) return 0;
    static const struct { const char* tag; uint32_t mach; } names[] = {
        {"GFX1200", 0x48}, {"GFX1201", 0x4e}, {"GFX1100", 0x41}, {"GFX1101", 0x46}, {"GFX1102", 0x47}, {"GFX1103", 0x44},
        {"GFX1150", 0x43}, {"GFX1151", 0x4a}, {"GFX1152", 0x55}, {"GFX1153", 0x58},
        {"NAVI48", 0x4e}, {"NAVI44", 0x48}, {"NAVI31", 0x41}, {"NAVI32", 0x46}, {"NAVI33", 0x47}, {"PHOENIX", 0x44}};
    for (auto& n : names)
        if (strstr(p.deviceName, n.tag)) return n.mach;
    static const struct { uint16_t id; uint32_t mach; } ids[] = {
        {0x7550, 0x4e}, {0x7551, 0x4e}, {0x7590, 0x48},                                                              // RX 9000
        {0x744c, 0x41}, {0x7448, 0x41}, {0x7449, 0x41}, {0x744a, 0x41}, {0x744b, 0x41}, {0x745e, 0x41},                // Navi 31
        {0x747e, 0x46}, {0x7470, 0x46}, {0x7460, 0x46}, {0x7461, 0x46},                                                // Navi 32
        {0x7480, 0x47}, {0x7481, 0x47}, {0x7483, 0x47}, {0x7487, 0x47}, {0x7489, 0x47}, {0x748b, 0x47}, {0x7499, 0x47},
        {0x749f, 0x47},                                                                                                // Navi 33
        {0x15bf, 0x44}, {0x15c8, 0x44}, {0x150e, 0x43}, {0x1586, 0x4a}, {0x1114, 0x55}};                              // RDNA 3 / 3.5 APUs
    for (auto& d : ids)
        if (d.id == p.deviceID) return d.mach;
    return 0;
}

void check(VkResult r, const char* what) {
    if (r != VK_SUCCESS) throw std::runtime_error(std::string(what) + " failed (" + std::to_string(int(r)) + ")");
}

VkImageAspectFlags aspects(VkFormat f) {
    switch (f) {
    case VK_FORMAT_D16_UNORM: case VK_FORMAT_X8_D24_UNORM_PACK32: case VK_FORMAT_D32_SFLOAT: return VK_IMAGE_ASPECT_DEPTH_BIT;
    case VK_FORMAT_D16_UNORM_S8_UINT: case VK_FORMAT_D24_UNORM_S8_UINT: case VK_FORMAT_D32_SFLOAT_S8_UINT:
        return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    case VK_FORMAT_S8_UINT: return VK_IMAGE_ASPECT_STENCIL_BIT;
    default: return VK_IMAGE_ASPECT_COLOR_BIT;
    }
}

template <class T> T* chain_find(const void* p, VkStructureType s) {
    for (auto* b = static_cast<const VkBaseInStructure*>(p); b; b = b->pNext)
        if (b->sType == s) return reinterpret_cast<T*>(const_cast<VkBaseInStructure*>(b));
    return nullptr;
}

struct Setup {
    VkDeviceCreateInfo out{};
    std::vector<const char*> exts;
    VkPhysicalDeviceFeatures core{};
    VkPhysicalDevice16BitStorageFeatures s16{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES};
    VkPhysicalDeviceShaderFloat16Int8Features f16{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES};
    VkPhysicalDeviceBufferDeviceAddressFeatures bda{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES};
    VkPhysicalDeviceVulkanMemoryModelFeatures vmm{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_MEMORY_MODEL_FEATURES};
    VkPhysicalDeviceScalarBlockLayoutFeatures sbl{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES};
    VkPhysicalDeviceShaderAtomicInt64Features a64{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_INT64_FEATURES};
    VkPhysicalDeviceSubgroupSizeControlFeatures ssc{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES};
    VkPhysicalDeviceCooperativeMatrixFeaturesKHR cm{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR};
    VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR pe{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR};
    bool exec = false;
    std::vector<std::pair<VkBool32*, VkBool32>> restore;   // the game's own structures switched on in place
    std::string added;

    void on(VkBool32& v, const char* name) {
        if (v) return;
        restore.push_back({&v, v});
        v = VK_TRUE;
        added += added.empty() ? name : std::string(" ") + name;
    }
    template <class T> T& ext(T& own) {
        if (T* g = chain_find<T>(out.pNext, own.sType)) return *g;
        own.pNext = const_cast<void*>(out.pNext);
        out.pNext = &own;
        return own;
    }
    // a feature promoted to core: in the game's VkPhysicalDeviceVulkan1xFeatures when it has one, else in the
    // extension's structure (never both in one chain)
    template <class V, class T> void core_on(VkStructureType vs, VkBool32 V::*vm, T& own, VkBool32 T::*tm, const char* name) {
        if (V* v = chain_find<V>(out.pNext, vs)) on(v->*vm, name);
        else on(ext(own).*tm, name);
    }
};

std::mutex g_exec_m;
std::set<void*> g_exec;   // devices made with VK_KHR_pipeline_executable_properties on (vk_finish_device)

bool has_ext(const std::vector<VkExtensionProperties>& e, const char* n) {
    return std::any_of(e.begin(), e.end(), [&](const VkExtensionProperties& x) { return !strcmp(x.extensionName, n); });
}

}  // namespace

int vk_prepare_device(const VkInst& vi, void* physp, const void* inp, void* outp, void** token, std::string& why) {
    auto phys = static_cast<VkPhysicalDevice>(physp);
    auto* in = static_cast<const VkDeviceCreateInfo*>(inp);
    auto* out = static_cast<VkDeviceCreateInfo*>(outp);
    *out = *in;
    *token = nullptr;
    VkPhysicalDeviceProperties props{};
    vi.GetPhysicalDeviceProperties(phys, &props);
    if (props.vendorID != 0x1002) {
        why = "not an AMD GPU";
        return -1;
    }
    if (props.apiVersion < VK_API_VERSION_1_3) {
        why = "the GPU's Vulkan is older than 1.3";
        return -1;
    }
    uint32_t ne = 0;
    vi.EnumerateDeviceExtensionProperties(phys, nullptr, &ne, nullptr);
    std::vector<VkExtensionProperties> exts(ne);
    vi.EnumerateDeviceExtensionProperties(phys, nullptr, &ne, exts.data());
    if (!has_ext(exts, VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME)) {
        why = "the GPU lacks VK_KHR_cooperative_matrix";
        return -1;
    }
    // the EXT buffer device address excludes the core feature the kernels use
    for (uint32_t i = 0; i < in->enabledExtensionCount; ++i)
        if (!strcmp(in->ppEnabledExtensionNames[i], VK_EXT_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME)) {
            why = "the game enables VK_EXT_buffer_device_address";
            return -1;
        }
    VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR pe{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR};
    VkPhysicalDeviceCooperativeMatrixFeaturesKHR cm{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR,
                                                    has_ext(exts, VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME) ? &pe : nullptr};
    VkPhysicalDeviceVulkan13Features v13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &cm};
    VkPhysicalDeviceVulkan12Features v12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &v13};
    VkPhysicalDeviceVulkan11Features v11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &v12};
    VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &v11};
    vi.GetPhysicalDeviceFeatures2(phys, &f2);
    const struct { VkBool32 v; const char* n; } req[] = {
        {f2.features.shaderInt64, "shaderInt64"}, {f2.features.shaderInt16, "shaderInt16"}, {f2.features.shaderFloat64, "shaderFloat64"},
        {v11.storageBuffer16BitAccess, "storageBuffer16BitAccess"}, {v12.shaderFloat16, "shaderFloat16"},
        {v12.bufferDeviceAddress, "bufferDeviceAddress"}, {v12.scalarBlockLayout, "scalarBlockLayout"}, {v12.vulkanMemoryModel, "vulkanMemoryModel"},
        {v12.vulkanMemoryModelDeviceScope, "vulkanMemoryModelDeviceScope"}, {v12.shaderBufferInt64Atomics, "shaderBufferInt64Atomics"},
        {v13.subgroupSizeControl, "subgroupSizeControl"}, {v13.computeFullSubgroups, "computeFullSubgroups"},
        {cm.cooperativeMatrix, "cooperativeMatrix"}};
    for (auto& r : req)
        if (!r.v) {
            why = std::string("the GPU lacks the feature ") + r.n;
            return -1;
        }

    auto st = std::make_unique<Setup>();
    Setup& s = *st;
    s.out = *in;
    s.exts.assign(in->ppEnabledExtensionNames, in->ppEnabledExtensionNames + in->enabledExtensionCount);
    auto add = [&](const char* n) {
        if (std::any_of(s.exts.begin(), s.exts.end(), [&](const char* e) { return !strcmp(e, n); })) return;
        s.exts.push_back(n);
        s.added += s.added.empty() ? n : std::string(" ") + n;
    };
    add(VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME);
    s.exec = pe.pipelineExecutableInfo;
    if (s.exec) add(VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME);
    s.out.enabledExtensionCount = uint32_t(s.exts.size());
    s.out.ppEnabledExtensionNames = s.exts.data();
    if (auto* g2 = chain_find<VkPhysicalDeviceFeatures2>(s.out.pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2)) {
        s.on(g2->features.shaderInt64, "shaderInt64"), s.on(g2->features.shaderInt16, "shaderInt16"), s.on(g2->features.shaderFloat64, "shaderFloat64");
    } else {
        if (in->pEnabledFeatures) s.core = *in->pEnabledFeatures;
        s.out.pEnabledFeatures = &s.core;
        s.on(s.core.shaderInt64, "shaderInt64"), s.on(s.core.shaderInt16, "shaderInt16"), s.on(s.core.shaderFloat64, "shaderFloat64");
    }
    using V11 = VkPhysicalDeviceVulkan11Features;
    using V12 = VkPhysicalDeviceVulkan12Features;
    using V13 = VkPhysicalDeviceVulkan13Features;
    constexpr auto S11 = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, S12 = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
                   S13 = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    s.core_on(S11, &V11::storageBuffer16BitAccess, s.s16, &VkPhysicalDevice16BitStorageFeatures::storageBuffer16BitAccess, "storageBuffer16BitAccess");
    s.core_on(S12, &V12::shaderFloat16, s.f16, &VkPhysicalDeviceShaderFloat16Int8Features::shaderFloat16, "shaderFloat16");
    s.core_on(S12, &V12::bufferDeviceAddress, s.bda, &VkPhysicalDeviceBufferDeviceAddressFeatures::bufferDeviceAddress, "bufferDeviceAddress");
    // push constant blocks with a vec3 across 16 bytes (the kernels' layout): the validation layer asks for it
    s.core_on(S12, &V12::scalarBlockLayout, s.sbl, &VkPhysicalDeviceScalarBlockLayoutFeatures::scalarBlockLayout, "scalarBlockLayout");
    s.core_on(S12, &V12::vulkanMemoryModel, s.vmm, &VkPhysicalDeviceVulkanMemoryModelFeatures::vulkanMemoryModel, "vulkanMemoryModel");
    s.core_on(S12, &V12::vulkanMemoryModelDeviceScope, s.vmm, &VkPhysicalDeviceVulkanMemoryModelFeatures::vulkanMemoryModelDeviceScope,
              "vulkanMemoryModelDeviceScope");
    s.core_on(S12, &V12::shaderBufferInt64Atomics, s.a64, &VkPhysicalDeviceShaderAtomicInt64Features::shaderBufferInt64Atomics, "shaderBufferInt64Atomics");
    s.core_on(S13, &V13::subgroupSizeControl, s.ssc, &VkPhysicalDeviceSubgroupSizeControlFeatures::subgroupSizeControl, "subgroupSizeControl");
    s.core_on(S13, &V13::computeFullSubgroups, s.ssc, &VkPhysicalDeviceSubgroupSizeControlFeatures::computeFullSubgroups, "computeFullSubgroups");
    s.on(s.ext(s.cm).cooperativeMatrix, "cooperativeMatrix");
    if (s.exec) s.on(s.ext(s.pe).pipelineExecutableInfo, "pipelineExecutableInfo");
    *out = s.out;
    *token = st.release();
    return 0;
}

int vk_finish_device(void* token, void* device, std::string* added) {
    std::unique_ptr<Setup> st(static_cast<Setup*>(token));
    if (!st) return -1;
    for (auto it = st->restore.rbegin(); it != st->restore.rend(); ++it) *it->first = it->second;
    if (added) *added = st->added;
    if (device && st->exec) {
        std::lock_guard<std::mutex> l(g_exec_m);
        g_exec.insert(device);
    }
    return device ? 0 : -1;
}

struct VkHostGpu::Impl {
    VkInst vi_fns;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
#define OFG_VK_FN(X)                                                                                                                    \
    X(CreateBuffer) X(DestroyBuffer) X(GetBufferMemoryRequirements) X(AllocateMemory) X(FreeMemory) X(BindBufferMemory) X(MapMemory)    \
    X(GetBufferDeviceAddress) X(CreateShaderModule) X(DestroyShaderModule) X(CreateComputePipelines) X(DestroyPipeline)               \
    X(CreatePipelineLayout) X(DestroyPipelineLayout) X(CreateQueryPool) X(DestroyQueryPool) X(GetQueryPoolResults) X(CmdBindPipeline)  \
    X(CmdPushConstants) X(CmdDispatch) X(CmdPipelineBarrier) X(CmdCopyBuffer) X(CmdFillBuffer) X(CmdCopyImageToBuffer)                 \
    X(CmdCopyBufferToImage) X(CmdResetQueryPool) X(CmdWriteTimestamp)
#define OFG_VK_DECL(n) PFN_vk##n n = nullptr;
    OFG_VK_FN(OFG_VK_DECL)
    PFN_vkGetPipelineExecutableInternalRepresentationsKHR ir = nullptr;   // the device has the extension on
    VkPhysicalDeviceMemoryProperties memp{};
    std::vector<uint32_t> families;
    uint32_t push_max = 256;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkQueryPool qp = VK_NULL_HANDLE;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    bool dirty = false;
    const Kernel* bound = nullptr;
    struct Pend {
        Buffer src, dst;
        uint64_t size = 0, off = 0;
    };
    std::vector<Pend> pend;   // src.res null: zero fill of dst
    std::vector<std::pair<uint64_t, std::function<void()>>> grave;
    uint64_t binds = 0;
    ID3D12DXVKInteropDevice1* vi = nullptr;      // vkd3d-proton: the game's D3D12 list is recorded into through it
    ID3D12GraphicsCommandList* list = nullptr;   // that list while bound

    // vkd3d-proton: the list's Vulkan command buffer from here to interop_end (the compute state bound before is gone)
    void interop_begin() {
#ifdef _WIN32
        cb = VK_NULL_HANDLE;
        if (FAILED(vi->BeginVkCommandBufferInterop(list, &cb)) || !cb) {
            cb = VK_NULL_HANDLE, list = nullptr;
            throw std::runtime_error("vkd3d-proton BeginVkCommandBufferInterop failed");
        }
        bound = nullptr;
        full_barrier();
#endif
    }
    void interop_end() {
#ifdef _WIN32
        if (!vi || !list || !cb) return;
        full_barrier();
        vi->EndVkCommandBufferInterop(list);
        cb = VK_NULL_HANDLE;
#endif
    }

    void kill(Buffer& b) {
        if (b.res) DestroyBuffer(dev, VkBuffer(b.res), nullptr);
        if (b.mem) FreeMemory(dev, VkDeviceMemory(b.mem), nullptr);
        b = Buffer{};
    }
    // a game may have frames in flight: gone 24 recordings later (~12 frames), as D3dGpu's grave
    void bury(std::function<void()> f) { grave.push_back({binds + 24, std::move(f)}); }
    uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want) const {
        for (uint32_t i = 0; i < memp.memoryTypeCount; ++i)
            if ((bits & (1u << i)) && (memp.memoryTypes[i].propertyFlags & want) == want) return i;
        return UINT32_MAX;
    }
    Buffer make(uint64_t size, bool host) {
        Buffer b;
        b.size = size;
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = std::max<VkDeviceSize>(size, 256);
        bci.usage = host ? VK_BUFFER_USAGE_TRANSFER_SRC_BIT
                         : VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                               VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        // the host may record on more than one queue family: no ownership transfers
        if (!host && families.size() > 1) {
            bci.sharingMode = VK_SHARING_MODE_CONCURRENT;
            bci.queueFamilyIndexCount = uint32_t(families.size());
            bci.pQueueFamilyIndices = families.data();
        }
        VkBuffer buf = VK_NULL_HANDLE;
        check(CreateBuffer(dev, &bci, nullptr, &buf), "vkCreateBuffer");
        b.res = buf;
        try {
            VkMemoryRequirements req;
            GetBufferMemoryRequirements(dev, buf, &req);
            uint32_t type = host ? mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)
                                 : mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            if (type == UINT32_MAX) throw std::runtime_error("no memory type for a buffer");
            VkMemoryAllocateFlagsInfo afi{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
            afi.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
            VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, host ? nullptr : &afi};
            mai.allocationSize = req.size;
            mai.memoryTypeIndex = type;
            VkDeviceMemory mem = VK_NULL_HANDLE;
            check(AllocateMemory(dev, &mai, nullptr, &mem), "vkAllocateMemory");
            b.mem = mem;
            check(BindBufferMemory(dev, buf, mem, 0), "vkBindBufferMemory");
            if (!host) {
                VkBufferDeviceAddressInfo dai{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
                dai.buffer = buf;
                b.addr = GetBufferDeviceAddress(dev, &dai);
            }
        } catch (...) {
            kill(b);
            throw;
        }
        return b;
    }
    void mem_barrier(VkPipelineStageFlags src, VkAccessFlags sa, VkPipelineStageFlags dst, VkAccessFlags da) {
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = sa, mb.dstAccessMask = da;
        CmdPipelineBarrier(cb, src, dst, 0, 1, &mb, 0, nullptr, 0, nullptr);
    }
    void full_barrier() {
        mem_barrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                    VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
        dirty = false;
    }
    // host image to `to` (copy layout) and back, around a copy; GENERAL and the copy layout itself stay
    void image(const Img& t, VkImageLayout to, bool back) {
        const auto lay = VkImageLayout(t.state);
        if (lay == to || lay == VK_IMAGE_LAYOUT_GENERAL) return;
        VkImageMemoryBarrier ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        ib.srcAccessMask = back ? (to == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL ? VK_ACCESS_TRANSFER_READ_BIT : VK_ACCESS_TRANSFER_WRITE_BIT)
                                : VK_ACCESS_MEMORY_WRITE_BIT;
        ib.dstAccessMask = back ? VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT
                                : (to == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL ? VK_ACCESS_TRANSFER_READ_BIT : VK_ACCESS_TRANSFER_WRITE_BIT);
        ib.oldLayout = back ? to : lay;
        ib.newLayout = back ? lay : to;
        ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ib.image = VkImage(t.res);
        ib.subresourceRange = {aspects(VkFormat(t.format)), 0, 1, 0, 1};
        CmdPipelineBarrier(cb, back ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                           back ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &ib);
    }
    static VkBufferImageCopy region(const Img& t, uint64_t off, uint32_t pitch, uint32_t w, uint32_t h) {
        VkImageAspectFlags a = aspects(VkFormat(t.format));
        if (a & VK_IMAGE_ASPECT_DEPTH_BIT) a = VK_IMAGE_ASPECT_DEPTH_BIT;   // depth/stencil: the depth plane
        VkBufferImageCopy r{};
        r.bufferOffset = off;
        r.bufferRowLength = pitch / std::max(t.bpp, 1u);
        r.imageSubresource = {a, 0, 0, 1};
        r.imageExtent = {w, h, 1};
        return r;
    }
    static void layout_ok(const Img& t) {
        const auto lay = VkImageLayout(t.state);
        if (!t.res || lay == VK_IMAGE_LAYOUT_UNDEFINED || lay == VK_IMAGE_LAYOUT_PREINITIALIZED)
            throw std::invalid_argument("a Vulkan image without contents (layout " + std::to_string(int(lay)) + ")");
    }
};

VkHostGpu::VkHostGpu() : p_(std::make_unique<Impl>()) {}

VkHostGpu::~VkHostGpu() {
    if (p_->dev) {
        // the host destroys a context only when its recordings are done (OfgDestroy waits, OfgDestroyNow is told so)
        for (auto& g : p_->grave) g.second();
        for (auto& x : p_->pend) p_->kill(x.src);
        if (p_->qp) p_->DestroyQueryPool(p_->dev, p_->qp, nullptr);
        if (p_->layout) p_->DestroyPipelineLayout(p_->dev, p_->layout, nullptr);
    }
#ifdef _WIN32
    if (p_->vi) p_->vi->Release();   // last: it keeps vkd3d-proton's device (and its VkDevice) alive
#endif
}

#ifndef _WIN32
// no D3DKMT: the vendor and name are the Vulkan device's (d3d12.cpp on Windows)
RealAdapterInfo query_real_adapter_info(const uint8_t*) { return {}; }
bool VkHostGpu::is_vkd3d(ID3D12Device*) { return false; }
bool VkHostGpu::init_vkd3d(ID3D12Device*, std::string& err, std::string&) {
    err = "vkd3d-proton interop: Windows build only";
    return false;
}
Img VkHostGpu::d3d12_image(void*, uint32_t) const { throw std::runtime_error("D3D12 textures: Windows build only"); }
#else
bool VkHostGpu::is_vkd3d(ID3D12Device* d3d) {
    ID3D12DXVKInteropDevice* x = nullptr;
    if (!d3d || FAILED(d3d->QueryInterface(__uuidof(ID3D12DXVKInteropDevice), reinterpret_cast<void**>(&x))) || !x) return false;
    x->Release();
    return true;
}

bool VkHostGpu::init_vkd3d(ID3D12Device* d3d, std::string& err, std::string& note) {
    Impl& m = *p_;
    if (FAILED(d3d->QueryInterface(__uuidof(ID3D12DXVKInteropDevice1), reinterpret_cast<void**>(&m.vi))) || !m.vi) {
        m.vi = nullptr;
        err = "vkd3d-proton without ID3D12DXVKInteropDevice1 (too old: use a current Proton)";
        return false;
    }
    VkInstance inst = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    if (FAILED(m.vi->GetVulkanHandles(&inst, &phys, &dev)) || !phys || !dev) {
        err = "vkd3d-proton GetVulkanHandles gave no device";
        return false;
    }
    // what vkd3d-proton enabled; the kernels need these (the rest the GPU has is used as the driver builds it)
    const VkPhysicalDeviceFeatures2* f2 = nullptr;
    const VkPhysicalDeviceVulkan11Features* v11 = nullptr;
    const VkPhysicalDeviceVulkan12Features* v12 = nullptr;
    const VkPhysicalDeviceVulkan13Features* v13 = nullptr;
    const VkPhysicalDeviceCooperativeMatrixFeaturesKHR* cm = nullptr;
    if (FAILED(m.vi->GetDeviceFeatures(&f2)) || !f2) {
        err = "vkd3d-proton GetDeviceFeatures gave none";
        return false;
    }
    v11 = chain_find<const VkPhysicalDeviceVulkan11Features>(f2->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES);
    v12 = chain_find<const VkPhysicalDeviceVulkan12Features>(f2->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES);
    v13 = chain_find<const VkPhysicalDeviceVulkan13Features>(f2->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES);
    cm = chain_find<const VkPhysicalDeviceCooperativeMatrixFeaturesKHR>(f2->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR);
    if (!v12 || !v13 || !v12->bufferDeviceAddress || !v13->subgroupSizeControl) {
        err = "vkd3d-proton's Vulkan device lacks buffer addresses / subgroup size control";
        return false;
    }
    const struct { bool on; const char* n; } want[] = {
        {f2->features.shaderInt64 != 0, "shaderInt64"}, {f2->features.shaderInt16 != 0, "shaderInt16"}, {f2->features.shaderFloat64 != 0, "shaderFloat64"},
        {v11 && v11->storageBuffer16BitAccess, "storageBuffer16BitAccess"}, {v12->shaderFloat16 != 0, "shaderFloat16"},
        {v12->vulkanMemoryModel != 0, "vulkanMemoryModel"}, {v12->vulkanMemoryModelDeviceScope != 0, "vulkanMemoryModelDeviceScope"},
        {v12->shaderBufferInt64Atomics != 0, "shaderBufferInt64Atomics"}, {v13->computeFullSubgroups != 0, "computeFullSubgroups"},
        {cm && cm->cooperativeMatrix, "cooperativeMatrix"}};
    for (auto& w : want)
        if (!w.on) note += (note.empty() ? "" : ", ") + std::string(w.n);
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(phys, &props);
    if (props.vendorID != 0x1002) {
        err = std::string("GPU ") + props.deviceName + " is not an AMD Radeon";
        return false;
    }
    name = props.deviceName;
    return init(vk_inst(nullptr, nullptr), phys, dev, nullptr, err);
}

Img VkHostGpu::d3d12_image(void* resource, uint32_t state) const {
    Img t;
    auto* r = static_cast<ID3D12Resource*>(resource);
    UINT64 h = 0, off = 0;
    VkFormat f = VK_FORMAT_UNDEFINED;
    if (!r || FAILED(p_->vi->GetVulkanResourceInfo1(r, &h, &off, &f)) || !h) throw std::runtime_error("vkd3d-proton gave no Vulkan image for a texture");
    VkImageLayout l = VK_IMAGE_LAYOUT_GENERAL;
    p_->vi->GetVulkanImageLayout(r, D3D12_RESOURCE_STATES(state), &l);
    t.res = reinterpret_cast<void*>(uintptr_t(h)), t.state = uint32_t(l), t.format = uint32_t(f);
    return t;
}
#endif

void VkHostGpu::pause() { p_->interop_end(); }

void VkHostGpu::resume() {
    if (p_->vi && p_->list && !p_->cb) p_->interop_begin();
}

bool VkHostGpu::init(const VkInst& vi, void* phys, void* dev, void* gdpa, std::string& err) {
    try {
        Impl& m = *p_;
        m.vi_fns = vi;
        m.phys = static_cast<VkPhysicalDevice>(phys);
        m.dev = static_cast<VkDevice>(dev);
        auto get = gdpa ? reinterpret_cast<PFN_vkGetDeviceProcAddr>(gdpa) : vi.GetDeviceProcAddr;
#define OFG_VK_LOAD(n)                                                                                \
    if (!(m.n = reinterpret_cast<PFN_vk##n>(get(m.dev, "vk" #n))))                                    \
        throw std::runtime_error("no vk" #n " on the game's device");
        OFG_VK_FN(OFG_VK_LOAD)
        {
            std::lock_guard<std::mutex> l(g_exec_m);
            if (g_exec.count(dev))
                m.ir = reinterpret_cast<PFN_vkGetPipelineExecutableInternalRepresentationsKHR>(get(m.dev, "vkGetPipelineExecutableInternalRepresentationsKHR"));
        }
        vi.GetPhysicalDeviceMemoryProperties(m.phys, &m.memp);
        VkPhysicalDeviceProperties props{};
        vi.GetPhysicalDeviceProperties(m.phys, &props);
        m.push_max = std::min(256u, props.limits.maxPushConstantsSize);
        ts_freq_ = uint64_t(std::llround(1e9 / std::max(double(props.limits.timestampPeriod), 1e-3)));
        uint32_t nq = 0;
        vi.GetPhysicalDeviceQueueFamilyProperties(m.phys, &nq, nullptr);
        for (uint32_t i = 0; i < nq; ++i) m.families.push_back(i);
        VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, m.push_max};
        VkPipelineLayoutCreateInfo lci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        lci.pushConstantRangeCount = 1;
        lci.pPushConstantRanges = &pcr;
        check(m.CreatePipelineLayout(m.dev, &lci, nullptr, &m.layout), "vkCreatePipelineLayout");
        VkQueryPoolCreateInfo qpi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        qpi.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qpi.queryCount = kSlots * kSlotQueries;
        check(m.CreateQueryPool(m.dev, &qpi, nullptr, &m.qp), "vkCreateQueryPool");
        return true;
    } catch (const std::exception& e) {
        err = e.what();
        return false;
    }
}

void VkHostGpu::bind(void* cl, uint32_t slot) {
    Impl& m = *p_;
    ++m.binds;
    for (size_t i = 0; i < m.grave.size();)
        if (m.grave[i].first <= m.binds) m.grave[i].second(), m.grave.erase(m.grave.begin() + ptrdiff_t(i));
        else ++i;
    if (m.vi) m.list = static_cast<ID3D12GraphicsCommandList*>(cl), m.interop_begin();
    else m.cb = static_cast<VkCommandBuffer>(cl);
    slot_ = slot % kSlots;
    nquery_ = 0;
    lab_[slot_].clear();
    m.bound = nullptr;
    // the game's writes and our last frame's, before anything here reads or writes
    m.full_barrier();
    if (!m.pend.empty()) {
        // the zero fills, then the uploads that may land on the same buffers
        bool fill = false;
        for (auto& x : m.pend)
            if (!x.src.res) m.CmdFillBuffer(m.cb, VkBuffer(x.dst.res), 0, VK_WHOLE_SIZE, 0), fill = true;
        if (fill) m.mem_barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        for (auto& x : m.pend)
            if (x.src.res) {
                VkBufferCopy r{0, x.off, x.size};
                m.CmdCopyBuffer(m.cb, VkBuffer(x.src.res), VkBuffer(x.dst.res), 1, &r);
                m.bury([&m, b = x.src]() mutable { m.kill(b); });
            }
        m.pend.clear();
        m.full_barrier();
    }
    m.CmdResetQueryPool(m.cb, m.qp, slot_ * kSlotQueries, kSlotQueries);
}

void VkHostGpu::unbind() {
    p_->interop_end();
    p_->list = nullptr;
    p_->cb = VK_NULL_HANDLE;
    p_->bound = nullptr;
}

void* VkHostGpu::list() const { return p_->vi ? static_cast<void*>(p_->list) : p_->cb; }

bool VkHostGpu::read_stamps(uint32_t slot, std::vector<uint64_t>& ts) {
    const size_t n = ts.size();
    if (!n || n > kSlotQueries) return false;
    slot %= kSlots;
    // not ready (or never written): nothing this time
    if (p_->GetQueryPoolResults(p_->dev, p_->qp, slot * kSlotQueries, uint32_t(n), n * 8, ts.data(), 8, VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
        return false;
    return ts.front() && ts.back() && ts.back() >= ts.front();
}

Buffer VkHostGpu::create(uint64_t size) {
    Buffer b = p_->make(size, false);
    // zeroed as a D3D12 committed resource: now when recording (before any use in this recording), else at the next bind
    if (p_->cb) {
        p_->mem_barrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        p_->CmdFillBuffer(p_->cb, VkBuffer(b.res), 0, VK_WHOLE_SIZE, 0);
        p_->full_barrier();
    } else p_->pend.push_back({Buffer{}, b, 0, 0});
    return b;
}

void VkHostGpu::destroy(Buffer& b) {
    if (!b.res) return;
    // never recorded: drop the pending work on it
    std::erase_if(p_->pend, [&](auto& x) { return x.dst.res == b.res && (p_->kill(x.src), true); });
    p_->bury([m = p_.get(), c = b]() mutable { m->kill(c); });
    b = Buffer{};
}

void VkHostGpu::upload(const Buffer& b, const void* src, uint64_t size, uint64_t off) {
    Buffer s = p_->make(size, true);
    void* map = nullptr;
    try {
        check(p_->MapMemory(p_->dev, VkDeviceMemory(s.mem), 0, VK_WHOLE_SIZE, 0, &map), "vkMapMemory");
    } catch (...) {
        p_->kill(s);
        throw;
    }
    memcpy(map, src, size_t(size));   // coherent, unmapped with the memory
    p_->pend.push_back({s, b, size, off});
}

void VkHostGpu::download(const Buffer&, void*, uint64_t, uint64_t) { throw std::runtime_error("download: not on the Vulkan host"); }

Kernel VkHostGpu::load(const std::filesystem::path& path, uint32_t subgroup) {
    Impl& m = *p_;
    std::ifstream f(path, std::ios::binary);
    if (!f) throw std::runtime_error("cannot open " + text(path));
    std::vector<char> code((std::istreambuf_iterator<char>(f)), {});
    VkShaderModuleCreateInfo smi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smi.codeSize = code.size();
    smi.pCode = reinterpret_cast<const uint32_t*>(code.data());
    VkShaderModule mod = VK_NULL_HANDLE;
    check(m.CreateShaderModule(m.dev, &smi, nullptr, &mod), "vkCreateShaderModule");
    VkPipelineShaderStageRequiredSubgroupSizeCreateInfo rss{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO};
    rss.requiredSubgroupSize = subgroup;
    VkComputePipelineCreateInfo cpi{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpi.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, subgroup ? &rss : nullptr};
    cpi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpi.stage.module = mod;
    cpi.stage.pName = "main";
    if (subgroup) cpi.stage.flags = VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT;
    cpi.layout = m.layout;
    // the first kernel tells the GPU generation: EF_AMDGPU_MACH of the driver's ELF (as D3dGpu::load)
    const bool probe = !mach_ && m.ir;
    if (probe) cpi.flags = VK_PIPELINE_CREATE_CAPTURE_INTERNAL_REPRESENTATIONS_BIT_KHR;
    VkPipeline pipe = VK_NULL_HANDLE;
    const VkResult r = m.CreateComputePipelines(m.dev, VK_NULL_HANDLE, 1, &cpi, nullptr, &pipe);
    m.DestroyShaderModule(m.dev, mod, nullptr);
    check(r, ("vkCreateComputePipelines " + text(path)).c_str());
    if (probe) {
        VkPipelineExecutableInfoKHR ei{VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INFO_KHR};
        ei.pipeline = pipe;
        uint32_t n = 0;
        if (m.ir(m.dev, &ei, &n, nullptr) == VK_SUCCESS && n) {
            std::vector<VkPipelineExecutableInternalRepresentationKHR> rs(n, {VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INTERNAL_REPRESENTATION_KHR});
            m.ir(m.dev, &ei, &n, rs.data());
            std::vector<std::vector<uint8_t>> data(n);
            for (uint32_t i = 0; i < n; ++i) data[i].resize(rs[i].dataSize), rs[i].pData = data[i].data();
            m.ir(m.dev, &ei, &n, rs.data());
            const uint8_t magic[] = {0x7f, 'E', 'L', 'F'};
            for (uint32_t i = 0; i < n && !mach_; ++i) {
                auto at = std::search(data[i].begin(), data[i].end(), magic, magic + 4);
                if (!strncmp(rs[i].name, "ELF", 3) && at != data[i].end() && data[i].end() - at > 0x34) mach_ = at[0x30];
            }
        }
    }
    if (!mach_ && (mach_ = mach_of_device(m.vi_fns, m.phys)) != 0) mach_named_ = true;
    ++misses_;
    Kernel k;
    k.pso = pipe;
    k.name = path.stem().string();
    return k;
}

void VkHostGpu::destroy(Kernel& k) {
    if (k.pso) p_->bury([m = p_.get(), pipe = VkPipeline(k.pso)] { m->DestroyPipeline(m->dev, pipe, nullptr); });
    k = Kernel{};
}

void VkHostGpu::dispatch(const Kernel& k, const void* push, uint32_t push_size, uint32_t gx, uint32_t gy, uint32_t gz) {
    Impl& m = *p_;
    if (!m.cb) throw std::runtime_error("VkHostGpu: recording outside bind()");
    if (push_size > m.push_max) throw std::runtime_error("push constants past the device's limit");
    if (m.dirty) barrier();   // every dispatch sees the previous ones (the chain is a strict sequence)
    if (m.bound != &k) m.CmdBindPipeline(m.cb, VK_PIPELINE_BIND_POINT_COMPUTE, VkPipeline(k.pso)), m.bound = &k;
    if (push_size) m.CmdPushConstants(m.cb, m.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, (push_size + 3) & ~3u, push);
    if (gx && gy && gz) m.CmdDispatch(m.cb, gx, gy, gz);
    m.dirty = true;
    if (prof_) stamp(k.name.c_str());
}

void VkHostGpu::barrier() {
    if (!p_->cb) return;
    p_->mem_barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                    VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    p_->dirty = false;
}

void VkHostGpu::stamp(const char* label) {
    if (p_->cb && nquery_ < kSlotQueries)
        p_->CmdWriteTimestamp(p_->cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, p_->qp, slot_ * kSlotQueries + nquery_++), lab_[slot_].push_back(label);
}

void VkHostGpu::copy_textures_to_buffers(const std::vector<TexCopy>& cs) {
    Impl& m = *p_;
    if (!m.cb) throw std::runtime_error("VkHostGpu: recording outside bind()");
    for (const TexCopy& c : cs) Impl::layout_ok(c.tex);
    auto images = [&](bool back) {   // one texture may be two inputs
        for (size_t i = 0; i < cs.size(); ++i)
            if (std::none_of(cs.begin(), cs.begin() + i, [&](const TexCopy& c) { return c.tex.res == cs[i].tex.res; }))
                m.image(cs[i].tex, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, back);
    };
    m.full_barrier();
    images(false);
    for (const TexCopy& c : cs) {
        const VkImageLayout lay = VkImageLayout(c.tex.state) == VK_IMAGE_LAYOUT_GENERAL ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        const VkBufferImageCopy r = Impl::region(c.tex, 0, c.pitch, c.w, c.h);
        m.CmdCopyImageToBuffer(m.cb, VkImage(c.tex.res), lay, VkBuffer(c.dst->res), 1, &r);
    }
    images(true);
    m.full_barrier();
    if (prof_) stamp("copy_t2b");
}

void VkHostGpu::copy_buffer_to_texture(const Buffer& src, uint32_t pitch, const Img& t, uint32_t w, uint32_t h) {
    Impl& m = *p_;
    if (!m.cb) throw std::runtime_error("VkHostGpu: recording outside bind()");
    Impl::layout_ok(t);
    m.full_barrier();
    m.image(t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, false);
    const VkImageLayout lay = VkImageLayout(t.state) == VK_IMAGE_LAYOUT_GENERAL ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    const VkBufferImageCopy r = Impl::region(t, 0, pitch, w, h);
    m.CmdCopyBufferToImage(m.cb, VkBuffer(src.res), VkImage(t.res), lay, 1, &r);
    m.image(t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, true);
    m.full_barrier();
    if (prof_) stamp("copy_b2t");
}

}  // namespace ofg
