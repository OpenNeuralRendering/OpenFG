// SPDX-License-Identifier: GPL-3.0-or-later
// VkCompiler: device pick by LUID and the feature chain from gpu_fg/src/vk.cpp; pipeline_elf as OpenRR
// (OpenNR-Denoiser gpu/src/vk.cpp Device::pipeline_elf, ours, commit 3d36ea5).
#include "gpu.hpp"

#include <vulkan/vulkan.h>

#include <algorithm>
#include <cstring>
#include <fstream>
#include <filesystem>
#include <stdexcept>

namespace ofg {

struct VkCompiler::Impl {
    VkInstance inst = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE, vlayout = VK_NULL_HANDLE;
    VkDescriptorSetLayout vset = VK_NULL_HANDLE;
    PFN_vkGetPipelineExecutableInternalRepresentationsKHR ir = nullptr;
    PFN_vkCreatePipelineBinariesKHR bin_create = nullptr;   // init with binaries
    PFN_vkDestroyPipelineBinaryKHR bin_destroy = nullptr;
    PFN_vkGetPipelineBinaryDataKHR bin_data = nullptr;
    PFN_vkGetPipelineKeyKHR bin_key = nullptr;
};

static void check(VkResult r, const char* what) {
    if (r != VK_SUCCESS) throw std::runtime_error(std::string(what) + " failed (" + std::to_string(int(r)) + ")");
}

VkCompiler::VkCompiler() : p_(std::make_unique<Impl>()) {}

VkCompiler::~VkCompiler() {
    if (p_->dev) {
        vkDestroyPipelineLayout(p_->dev, p_->layout, nullptr);
        vkDestroyPipelineLayout(p_->dev, p_->vlayout, nullptr);
        vkDestroyDescriptorSetLayout(p_->dev, p_->vset, nullptr);
        vkDestroyDevice(p_->dev, nullptr);
    }
    if (p_->inst) vkDestroyInstance(p_->inst, nullptr);
}

bool VkCompiler::init(const uint8_t luid[8], std::string& err, bool binaries) {
    try {
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.pApplicationName = "openfg";
        app.apiVersion = VK_API_VERSION_1_3;
        VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        ici.pApplicationInfo = &app;
        check(vkCreateInstance(&ici, nullptr, &p_->inst), "vkCreateInstance");
        uint32_t n = 0;
        check(vkEnumeratePhysicalDevices(p_->inst, &n, nullptr), "vkEnumeratePhysicalDevices");
        std::vector<VkPhysicalDevice> devs(n);
        if (n) check(vkEnumeratePhysicalDevices(p_->inst, &n, devs.data()), "vkEnumeratePhysicalDevices");
        for (auto d : devs) {
            VkPhysicalDeviceIDProperties id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
            VkPhysicalDeviceDriverProperties drv{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES, &id};
            VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &drv};
            vkGetPhysicalDeviceProperties2(d, &p2);
            bool match = luid ? (id.deviceLUIDValid && !memcmp(id.deviceLUID, luid, VK_LUID_SIZE))
                              : (p2.properties.vendorID == 0x1002 && p2.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU);
            if (match && !p_->phys) {
                p_->phys = d;
                name = p2.properties.deviceName;
                driver_version = p2.properties.driverVersion;
                driver_info = drv.driverInfo;
            }
        }
        if (!p_->phys) throw std::runtime_error(luid ? "no Vulkan device with the adapter's LUID" : "no AMD Vulkan device");

        uint32_t ne = 0;
        vkEnumerateDeviceExtensionProperties(p_->phys, nullptr, &ne, nullptr);
        std::vector<VkExtensionProperties> exts(ne);
        vkEnumerateDeviceExtensionProperties(p_->phys, nullptr, &ne, exts.data());
        auto has = [&](const char* e) { return std::any_of(exts.begin(), exts.end(), [&](auto& x) { return !strcmp(x.extensionName, e); }); };
        if (!has(VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME)) throw std::runtime_error("no VK_KHR_pipeline_executable_properties");
        std::vector<const char*> want{VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME};
        VkPhysicalDeviceCooperativeMatrixFeaturesKHR cm{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR};
        VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR pe{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR};
        VkPhysicalDeviceVulkan13Features v13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &pe};
        VkPhysicalDeviceVulkan12Features v12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &v13};
        VkPhysicalDeviceVulkan11Features v11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &v12};
        VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &v11};
        if (has(VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME)) {
            want.push_back(VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME);
            pe.pNext = &cm;
        }
        VkPhysicalDeviceMaintenance5Features m5{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES};
        VkPhysicalDevicePipelineBinaryFeaturesKHR pb{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_BINARY_FEATURES_KHR, &m5};
        if (binaries) {
            if (!has(VK_KHR_MAINTENANCE_5_EXTENSION_NAME) || !has(VK_KHR_PIPELINE_BINARY_EXTENSION_NAME)) throw std::runtime_error("no VK_KHR_pipeline_binary");
            want.push_back(VK_KHR_MAINTENANCE_5_EXTENSION_NAME), want.push_back(VK_KHR_PIPELINE_BINARY_EXTENSION_NAME);
            m5.pNext = pe.pNext, pe.pNext = &pb;
        }
        vkGetPhysicalDeviceFeatures2(p_->phys, &f2);
        coopmat = cm.cooperativeMatrix;
        if (!coopmat) throw std::runtime_error("no cooperative matrices (the DL1Net needs them)");
        if (!v12.shaderBufferInt64Atomics || !f2.features.shaderFloat64 || !v12.bufferDeviceAddress || !v12.shaderFloat16 ||
            !v11.storageBuffer16BitAccess || !f2.features.shaderInt64 || !pe.pipelineExecutableInfo)
            throw std::runtime_error("the Vulkan device lacks int64 atomics / float64 / float16 / 16-bit storage / int64 / executable info");
        float prio = 1.f;
        VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        uint32_t nqf = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(p_->phys, &nqf, nullptr);
        std::vector<VkQueueFamilyProperties> qf(nqf);
        vkGetPhysicalDeviceQueueFamilyProperties(p_->phys, &nqf, qf.data());
        for (uint32_t i = 0; i < nqf; ++i)
            if (qf[i].queueFlags & VK_QUEUE_COMPUTE_BIT) { qci.queueFamilyIndex = i; break; }
        qci.queueCount = 1;
        qci.pQueuePriorities = &prio;
        VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f2};
        dci.queueCreateInfoCount = 1;
        dci.pQueueCreateInfos = &qci;
        dci.enabledExtensionCount = uint32_t(want.size());
        dci.ppEnabledExtensionNames = want.data();
        check(vkCreateDevice(p_->phys, &dci, nullptr, &p_->dev), "vkCreateDevice");
        VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, 256};
        VkPipelineLayoutCreateInfo lci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        lci.pushConstantRangeCount = 1;
        lci.pPushConstantRanges = &pcr;
        check(vkCreatePipelineLayout(p_->dev, &lci, nullptr, &p_->layout), "vkCreatePipelineLayout");
        // the *_v kernels (views.glsl): the game's textures read, then the ones stored into
        VkDescriptorSetLayoutBinding db[2] = {{0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, kViewIn, VK_SHADER_STAGE_COMPUTE_BIT},
                                              {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, kViewOut, VK_SHADER_STAGE_COMPUTE_BIT}};
        const VkDescriptorBindingFlags dflags[2] = {VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT, VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT};
        VkDescriptorSetLayoutBindingFlagsCreateInfo dfi{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO};
        dfi.bindingCount = 2;
        dfi.pBindingFlags = dflags;
        VkDescriptorSetLayoutCreateInfo ddi{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, binaries ? nullptr : &dfi};   // as VkHostGpu's
        ddi.bindingCount = 2;
        ddi.pBindings = db;
        check(vkCreateDescriptorSetLayout(p_->dev, &ddi, nullptr, &p_->vset), "vkCreateDescriptorSetLayout");
        lci.setLayoutCount = 1;
        lci.pSetLayouts = &p_->vset;
        check(vkCreatePipelineLayout(p_->dev, &lci, nullptr, &p_->vlayout), "vkCreatePipelineLayout");
        p_->ir = reinterpret_cast<PFN_vkGetPipelineExecutableInternalRepresentationsKHR>(
            vkGetDeviceProcAddr(p_->dev, "vkGetPipelineExecutableInternalRepresentationsKHR"));
        if (!p_->ir) throw std::runtime_error("no vkGetPipelineExecutableInternalRepresentationsKHR");
        if (binaries) {
            p_->bin_create = reinterpret_cast<PFN_vkCreatePipelineBinariesKHR>(vkGetDeviceProcAddr(p_->dev, "vkCreatePipelineBinariesKHR"));
            p_->bin_destroy = reinterpret_cast<PFN_vkDestroyPipelineBinaryKHR>(vkGetDeviceProcAddr(p_->dev, "vkDestroyPipelineBinaryKHR"));
            p_->bin_data = reinterpret_cast<PFN_vkGetPipelineBinaryDataKHR>(vkGetDeviceProcAddr(p_->dev, "vkGetPipelineBinaryDataKHR"));
            p_->bin_key = reinterpret_cast<PFN_vkGetPipelineKeyKHR>(vkGetDeviceProcAddr(p_->dev, "vkGetPipelineKeyKHR"));
            if (!p_->bin_create || !p_->bin_destroy || !p_->bin_data || !p_->bin_key) throw std::runtime_error("no VK_KHR_pipeline_binary functions");
        }
        return true;
    } catch (const std::exception& e) {
        err = e.what();
        return false;
    }
}

void* VkCompiler::pipeline(const std::filesystem::path& path, uint32_t subgroup, uint32_t flags, const void* next) {
    std::ifstream f(path, std::ios::binary);
    if (!f) throw std::runtime_error("cannot open " + text(path));
    std::vector<char> code((std::istreambuf_iterator<char>(f)), {});
    VkShaderModule mod = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo sci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    sci.codeSize = code.size();
    sci.pCode = reinterpret_cast<const uint32_t*>(code.data());
    check(vkCreateShaderModule(p_->dev, &sci, nullptr, &mod), "vkCreateShaderModule");
    VkComputePipelineCreateInfo cpi{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpi.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    cpi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpi.stage.module = mod;
    cpi.stage.pName = "main";
    VkPipelineShaderStageRequiredSubgroupSizeCreateInfo rss{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO};
    rss.requiredSubgroupSize = subgroup;
    if (subgroup) {
        cpi.stage.pNext = &rss;
        cpi.stage.flags = VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT;
    }
    cpi.layout = path.stem().string().ends_with("_v") ? p_->vlayout : p_->layout;
    cpi.flags = flags, cpi.pNext = next;
    VkPipeline pipe = VK_NULL_HANDLE;
    const VkResult r = vkCreateComputePipelines(p_->dev, VK_NULL_HANDLE, 1, &cpi, nullptr, &pipe);
    vkDestroyShaderModule(p_->dev, mod, nullptr);
    check(r, ("vkCreateComputePipelines " + text(path)).c_str());
    return pipe;
}

std::vector<uint8_t> VkCompiler::pipeline_key() {
    VkPipelineBinaryKeyKHR k{VK_STRUCTURE_TYPE_PIPELINE_BINARY_KEY_KHR};
    check(p_->bin_key(p_->dev, nullptr, &k), "vkGetPipelineKeyKHR");
    return {k.key, k.key + std::min<uint32_t>(k.keySize, sizeof k.key)};
}

std::vector<PipeBin> VkCompiler::pipeline_binaries(const std::filesystem::path& path, uint32_t subgroup) {
    VkPipelineCreateFlags2CreateInfoKHR fl{VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR};
    fl.flags = VK_PIPELINE_CREATE_2_CAPTURE_DATA_BIT_KHR;
    const auto pipe = static_cast<VkPipeline>(pipeline(path, subgroup, 0, &fl));
    VkPipelineBinaryCreateInfoKHR bi{VK_STRUCTURE_TYPE_PIPELINE_BINARY_CREATE_INFO_KHR};
    bi.pipeline = pipe;
    VkPipelineBinaryHandlesInfoKHR h{VK_STRUCTURE_TYPE_PIPELINE_BINARY_HANDLES_INFO_KHR};
    std::vector<VkPipelineBinaryKHR> bins;
    VkResult r = p_->bin_create(p_->dev, &bi, nullptr, &h);
    if (r == VK_SUCCESS && h.pipelineBinaryCount) {
        bins.resize(h.pipelineBinaryCount);
        h.pPipelineBinaries = bins.data();
        r = p_->bin_create(p_->dev, &bi, nullptr, &h);
    }
    std::vector<PipeBin> out;
    for (auto b : bins) {
        VkPipelineBinaryDataInfoKHR di{VK_STRUCTURE_TYPE_PIPELINE_BINARY_DATA_INFO_KHR};
        di.pipelineBinary = b;
        VkPipelineBinaryKeyKHR k{VK_STRUCTURE_TYPE_PIPELINE_BINARY_KEY_KHR};
        size_t n = 0;
        if (r == VK_SUCCESS) r = p_->bin_data(p_->dev, &di, &k, &n, nullptr);
        std::vector<uint8_t> d(n);
        if (r == VK_SUCCESS) r = p_->bin_data(p_->dev, &di, &k, &n, d.data());
        out.push_back({{k.key, k.key + std::min<uint32_t>(k.keySize, sizeof k.key)}, std::move(d)});
        if (b) p_->bin_destroy(p_->dev, b, nullptr);
    }
    vkDestroyPipeline(p_->dev, pipe, nullptr);
    check(r, "vkCreatePipelineBinariesKHR");
    if (out.empty()) throw std::runtime_error("the driver gave no pipeline binary");
    return out;
}

std::vector<uint8_t> VkCompiler::pipeline_elf(const std::filesystem::path& path, uint32_t subgroup) {
    const auto pipe = static_cast<VkPipeline>(pipeline(path, subgroup, VK_PIPELINE_CREATE_CAPTURE_INTERNAL_REPRESENTATIONS_BIT_KHR |
                                                                           (getenv("OFG_STATS") ? VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR : 0)));
    std::vector<uint8_t> elf;
    {
        VkPipelineExecutableInfoKHR ei{VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INFO_KHR};
        ei.pipeline = pipe;
        uint32_t n = 0;
        if (p_->ir(p_->dev, &ei, &n, nullptr) == VK_SUCCESS && n) {
            std::vector<VkPipelineExecutableInternalRepresentationKHR> rs(n, {VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INTERNAL_REPRESENTATION_KHR});
            p_->ir(p_->dev, &ei, &n, rs.data());
            std::vector<std::vector<uint8_t>> data(n);
            for (uint32_t i = 0; i < n; ++i) data[i].resize(rs[i].dataSize), rs[i].pData = data[i].data();
            p_->ir(p_->dev, &ei, &n, rs.data());
            if (const char* sd = getenv("OFG_STATS"); sd && *sd) {   // dev only: statistics + text representations
                std::string stem = path.stem().string();
                std::ofstream o(std::string(sd) + "/" + stem + ".txt");
                auto st = reinterpret_cast<PFN_vkGetPipelineExecutableStatisticsKHR>(vkGetDeviceProcAddr(p_->dev, "vkGetPipelineExecutableStatisticsKHR"));
                uint32_t ns = 0;
                if (st && st(p_->dev, &ei, &ns, nullptr) == VK_SUCCESS && ns) {
                    std::vector<VkPipelineExecutableStatisticKHR> sv(ns, {VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_STATISTIC_KHR});
                    st(p_->dev, &ei, &ns, sv.data());
                    for (auto& x : sv) {
                        o << x.name << " = ";
                        if (x.format == VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_UINT64_KHR) o << x.value.u64;
                        else if (x.format == VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_INT64_KHR) o << x.value.i64;
                        else if (x.format == VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_FLOAT64_KHR) o << x.value.f64;
                        else o << x.value.b32;
                        o << "\n";
                    }
                }
                for (uint32_t i = 0; i < n; ++i)
                    if (rs[i].isText) o << "==== " << rs[i].name << "\n" << reinterpret_cast<const char*>(data[i].data()) << "\n";
            }
            const uint8_t magic[] = {0x7f, 'E', 'L', 'F'};
            for (uint32_t i = 0; i < n && elf.empty(); ++i) {
                auto at = std::search(data[i].begin(), data[i].end(), magic, magic + 4);
                if (!strncmp(rs[i].name, "ELF", 3) && at != data[i].end()) elf.assign(at, data[i].end());
            }
        }
    }
    vkDestroyPipeline(p_->dev, pipe, nullptr);
    return elf;
}

}  // namespace ofg
