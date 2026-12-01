// SPDX-License-Identifier: GPL-3.0-or-later
// Copied from OpenFG gpu/src/vk.hpp (2026-11-13) for gpu_fg (FG Lite chain). Minimal Vulkan 1.3 compute context. Derived from OpenNR-Denoiser (OpenRR, ours)
// gpu/include/opennr_rr/vk.hpp + gpu/src/vk.cpp, commit 3d36ea5: one queue, buffers reached by device address,
// push-constant-only kernels. Here every buffer is host-mapped (device-local + host-visible when the GPU has it).
#pragma once
#include <vulkan/vulkan.h>
#include <cstdint>
#include <string>
#include <vector>

namespace ofg {

struct Buffer {
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkDeviceSize size = 0;
    VkDeviceAddress addr = 0;
    void* map = nullptr;
};

struct Kernel {
    VkShaderModule module = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
};

class Vk {
public:
    ~Vk();
    void init();   // throws std::runtime_error
    std::string name;
    bool coopmat = false;
    bool device_local_mapped = false;

    Buffer create(VkDeviceSize size);
    void destroy(Buffer& b);
    Kernel load(const std::string& spv, uint32_t subgroup = 0);   // subgroup: required size, 0 = any

    // recording: begin(), dispatch()/barrier()/stamp(), submit() waits and returns the stamps in ms from the first
    void begin();
    void dispatch(const Kernel& k, const void* push, uint32_t size, uint32_t gx, uint32_t gy = 1, uint32_t gz = 1);
    void barrier();
    void stamp();
    std::vector<double> submit();

private:
    VkInstance inst_ = VK_NULL_HANDLE;
    VkPhysicalDevice phys_ = VK_NULL_HANDLE;
    VkDevice dev_ = VK_NULL_HANDLE;
    VkQueue queue_ = VK_NULL_HANDLE;
    uint32_t qfam_ = 0;
    VkCommandPool pool_ = VK_NULL_HANDLE;
    VkCommandBuffer cmd_ = VK_NULL_HANDLE;
    VkFence fence_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkQueryPool qpool_ = VK_NULL_HANDLE;
    uint32_t nq_ = 0;
    double ts_ns_ = 1;
    VkPhysicalDeviceMemoryProperties memp_{};
    std::vector<Kernel> kernels_;
    bool isa_ = false;
};

}  // namespace ofg
