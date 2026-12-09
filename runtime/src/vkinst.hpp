// SPDX-License-Identifier: GPL-3.0-or-later
// The instance-level Vulkan functions of the Vulkan host. A host that is a Vulkan layer gives its chain's
// vkGetInstanceProcAddr (OfgVkDevice.get_instance_proc_addr): the physical device a layer sees is the next layer's,
// which the loader's exported functions do not take. Other hosts get the loader's exports.
#pragma once
#include <vulkan/vulkan.h>

namespace ofg {

#define OFG_VK_INST_FN(X)                                                                                            \
    X(GetPhysicalDeviceProperties) X(GetPhysicalDeviceProperties2) X(GetPhysicalDeviceFeatures2)                     \
    X(GetPhysicalDeviceMemoryProperties) X(GetPhysicalDeviceQueueFamilyProperties) X(EnumerateDeviceExtensionProperties) \
    X(GetDeviceProcAddr)

struct VkInst {
#define OFG_VK_INST_DECL(n) PFN_vk##n n = nullptr;
    OFG_VK_INST_FN(OFG_VK_INST_DECL)
#undef OFG_VK_INST_DECL
    bool ok() const {
#define OFG_VK_INST_OK(n) &&n
        return true OFG_VK_INST_FN(OFG_VK_INST_OK);
#undef OFG_VK_INST_OK
    }
};

// gipa null: the loader's exports (none in a build without the loader, OFG_NO_VK_LOADER: then !ok())
inline VkInst vk_inst(void* gipa, void* instance) {
    VkInst v;
    if (gipa) {
        auto get = reinterpret_cast<PFN_vkGetInstanceProcAddr>(gipa);
#define OFG_VK_INST_GET(n) v.n = reinterpret_cast<PFN_vk##n>(get(static_cast<VkInstance>(instance), "vk" #n));
        OFG_VK_INST_FN(OFG_VK_INST_GET)
#undef OFG_VK_INST_GET
    }
#ifndef OFG_NO_VK_LOADER
    else {
#define OFG_VK_INST_LOADER(n) v.n = &vk##n;
        OFG_VK_INST_FN(OFG_VK_INST_LOADER)
#undef OFG_VK_INST_LOADER
    }
#endif
    return v;
}

}  // namespace ofg
