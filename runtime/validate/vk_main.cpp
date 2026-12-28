// SPDX-License-Identifier: GPL-3.0-or-later
// ofg_rt_validate_vk: ofg_rt_validate with a Vulkan "game" (OfgCreateVk): its device made through OfgPrepareVkDevice /
// OfgFinishVkDevice, the kit's raw frames in VkImages, one command buffer per real frame on its graphics queue (frame
// inputs, then generate), the generated frames written as the D3D12 validator writes them, so the two compare file
// by file. Same arguments and OFG_VAL_* variables as validate/main.cpp (no --init, no --dump), and:
//   OFG_VAL_VK_DEPTH=d32 | d32s8   depth in a depth image (VK_FORMAT_D32_SFLOAT / _S8_UINT) instead of R32_SFLOAT
//   OFG_VAL_VK_LAYOUT=general      inputs in GENERAL instead of SHADER_READ_ONLY (depth: DEPTH_STENCIL_READ_ONLY)
//   OFG_VAL_FMT=bgr10a2            backbuffer, HUD-less and outputs in VK_FORMAT_A2R10G10B10 (HDR10 swapchains): the
//                                  kit's words with R and B swapped in and back out, so the files match OFG_VAL_FMT=rgb10a2
//   OFG_VAL_VK_APP / _ENGINE       the game's names in VkApplicationInfo: the driver's profile for it ("Red Dead Redemption 2", "sga")
//   OFG_VAL_VK_NOAPART=1           OfgVkDevice.own_instance 0: the kernels compiled on the game's device
//   OFG_VAL_VK_NOUSAGE=1           OfgVkImage.usage not given: the textures are copied
//   OFG_VAL_VK_SPLIT=1             the game's features in the extension structures instead of VkPhysicalDeviceVulkan1xFeatures
#include <vulkan/vulkan.h>

#include "openfg_api.h"
#include "seq.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

static void check(VkResult r, const char* w) {
    if (r != VK_SUCCESS) throw std::runtime_error(std::string(w) + " failed (" + std::to_string(int(r)) + ")");
}

struct Image {
    VkImage img = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkFormat fmt = VK_FORMAT_UNDEFINED;
    uint32_t w = 0, h = 0;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    OfgVkImage desc{};
    bool depth() const { return fmt == VK_FORMAT_D32_SFLOAT || fmt == VK_FORMAT_D32_SFLOAT_S8_UINT; }
    VkImageAspectFlags all() const {
        return fmt == VK_FORMAT_D32_SFLOAT_S8_UINT ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT
               : depth()                          ? VK_IMAGE_ASPECT_DEPTH_BIT
                                                  : VK_IMAGE_ASPECT_COLOR_BIT;
    }
};

struct Host {
    VkInstance inst = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    VkQueue q = VK_NULL_HANDLE;
    uint32_t qf = 0;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties memp{};
    VkQueryPool qp = VK_NULL_HANDLE;   // the whole command buffer of a frame()
    float ts_ns = 1.f;

    void init() {
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.pApplicationName = "ofg_rt_validate_vk";
        if (const char* a = getenv("OFG_VAL_VK_APP")) app.pApplicationName = a;
        if (const char* e = getenv("OFG_VAL_VK_ENGINE")) app.pEngineName = e;
        app.apiVersion = VK_API_VERSION_1_3;
        VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        ici.pApplicationInfo = &app;
        check(vkCreateInstance(&ici, nullptr, &inst), "vkCreateInstance");
        uint32_t n = 0;
        vkEnumeratePhysicalDevices(inst, &n, nullptr);
        std::vector<VkPhysicalDevice> devs(n);
        vkEnumeratePhysicalDevices(inst, &n, devs.data());
        for (auto d : devs) {
            VkPhysicalDeviceProperties p;
            vkGetPhysicalDeviceProperties(d, &p);
            if (p.vendorID == 0x1002 && p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) { phys = d, ts_ns = p.limits.timestampPeriod; break; }
        }
        if (!phys) throw std::runtime_error("no AMD Vulkan device");
        vkGetPhysicalDeviceMemoryProperties(phys, &memp);
        uint32_t nq = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(phys, &nq, nullptr);
        std::vector<VkQueueFamilyProperties> fam(nq);
        vkGetPhysicalDeviceQueueFamilyProperties(phys, &nq, fam.data());
        qf = UINT32_MAX;
        for (uint32_t i = 0; i < nq && qf == UINT32_MAX; ++i)
            if (fam[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) qf = i;

        // a game's device: one graphics queue, timeline semaphores, dynamic rendering, synchronization2
        float prio = 1.f;
        VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        qci.queueFamilyIndex = qf, qci.queueCount = 1, qci.pQueuePriorities = &prio;
        const bool split = getenv("OFG_VAL_VK_SPLIT") != nullptr;
        VkPhysicalDeviceVulkan13Features v13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
        VkPhysicalDeviceVulkan12Features v12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &v13};
        v13.dynamicRendering = v13.synchronization2 = VK_TRUE;
        v12.timelineSemaphore = VK_TRUE;
        VkPhysicalDeviceDynamicRenderingFeatures dr{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES};
        VkPhysicalDeviceTimelineSemaphoreFeatures ts{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES, &dr};
        dr.dynamicRendering = ts.timelineSemaphore = VK_TRUE;
        VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, split ? (void*)&ts : (void*)&v12};
        f2.features.samplerAnisotropy = VK_TRUE;
        const char* swap = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
        VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f2};
        dci.queueCreateInfoCount = 1, dci.pQueueCreateInfos = &qci;
        dci.enabledExtensionCount = 1, dci.ppEnabledExtensionNames = &swap;
        VkDeviceCreateInfo out{};
        void* setup = nullptr;
        if (OfgPrepareVkDevice(phys, VK_API_VERSION_1_3, &dci, &out, &setup) != OFG_OK)
            throw std::runtime_error(std::string("OfgPrepareVkDevice: ") + OfgGetLastError(nullptr));
        VkResult r = vkCreateDevice(phys, &out, nullptr, &dev);
        OfgFinishVkDevice(setup, r == VK_SUCCESS ? dev : nullptr);
        check(r, "vkCreateDevice with the runtime's additions");
        printf("game device: %s\n", OfgGetLastError(nullptr));
        // the game's structures are as it gave them again
        if (f2.features.shaderInt64 || f2.features.shaderFloat64 || (!split && (v12.bufferDeviceAddress || v13.subgroupSizeControl)))
            throw std::runtime_error("the game's feature structures were not put back");
        vkGetDeviceQueue(dev, qf, 0, &q);
        VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, pci.queueFamilyIndex = qf;
        check(vkCreateCommandPool(dev, &pci, nullptr, &pool), "vkCreateCommandPool");
        VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cai.commandPool = pool, cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, cai.commandBufferCount = 1;
        check(vkAllocateCommandBuffers(dev, &cai, &cb), "vkAllocateCommandBuffers");
        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        check(vkCreateFence(dev, &fci, nullptr, &fence), "vkCreateFence");
        VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        qi.queryType = VK_QUERY_TYPE_TIMESTAMP, qi.queryCount = 2;
        check(vkCreateQueryPool(dev, &qi, nullptr, &qp), "vkCreateQueryPool");
    }
    double list_ms() {
        uint64_t t[2] = {};
        vkGetQueryPoolResults(dev, qp, 0, 2, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
        return double(t[1] - t[0]) * ts_ns * 1e-6;
    }
    void begin() {
        vkResetCommandBuffer(cb, 0);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        check(vkBeginCommandBuffer(cb, &bi), "vkBeginCommandBuffer");
    }
    void submit() {
        check(vkEndCommandBuffer(cb), "vkEndCommandBuffer");
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1, si.pCommandBuffers = &cb;
        check(vkQueueSubmit(q, 1, &si, fence), "vkQueueSubmit");
        check(vkWaitForFences(dev, 1, &fence, VK_TRUE, 30ull * 1000 * 1000 * 1000), "vkWaitForFences");
        vkResetFences(dev, 1, &fence);
    }
    uint32_t mtype(uint32_t bits, VkMemoryPropertyFlags want) {
        for (uint32_t i = 0; i < memp.memoryTypeCount; ++i)
            if ((bits & (1u << i)) && (memp.memoryTypes[i].propertyFlags & want) == want) return i;
        throw std::runtime_error("no memory type");
    }
    Image image(uint32_t w, uint32_t h, VkFormat f) {
        Image im;
        im.fmt = f, im.w = w, im.h = h;
        VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ci.imageType = VK_IMAGE_TYPE_2D, ci.format = f, ci.extent = {w, h, 1}, ci.mipLevels = 1, ci.arrayLayers = 1;
        ci.samples = VK_SAMPLE_COUNT_1_BIT, ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        ci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                   (im.depth() ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_STORAGE_BIT);
        check(vkCreateImage(dev, &ci, nullptr, &im.img), "vkCreateImage");
        VkMemoryRequirements req;
        vkGetImageMemoryRequirements(dev, im.img, &req);
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = req.size, mai.memoryTypeIndex = mtype(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        check(vkAllocateMemory(dev, &mai, nullptr, &im.mem), "vkAllocateMemory");
        check(vkBindImageMemory(dev, im.img, im.mem, 0), "vkBindImageMemory");
        im.desc = {uint64_t(im.img), uint32_t(f), w, h, ci.usage};
        return im;
    }
    void transition(Image& im, VkImageLayout to) {
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        b.oldLayout = im.layout, b.newLayout = to;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = im.img, b.subresourceRange = {im.all(), 0, 1, 0, 1};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        im.layout = to;
    }
    struct Staging {
        VkBuffer b = VK_NULL_HANDLE;
        VkDeviceMemory m = VK_NULL_HANDLE;
        void* p = nullptr;
    };
    Staging staging(size_t size) {
        Staging s;
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = size, bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        check(vkCreateBuffer(dev, &bci, nullptr, &s.b), "vkCreateBuffer");
        VkMemoryRequirements req;
        vkGetBufferMemoryRequirements(dev, s.b, &req);
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = req.size;
        try {
            mai.memoryTypeIndex = mtype(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                                                VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        } catch (...) {
            mai.memoryTypeIndex = mtype(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        }
        check(vkAllocateMemory(dev, &mai, nullptr, &s.m), "vkAllocateMemory");
        check(vkBindBufferMemory(dev, s.b, s.m, 0), "vkBindBufferMemory");
        check(vkMapMemory(dev, s.m, 0, VK_WHOLE_SIZE, 0, &s.p), "vkMapMemory");
        return s;
    }
    void drop(Staging& s) {
        vkDestroyBuffer(dev, s.b, nullptr);
        vkFreeMemory(dev, s.m, nullptr);
    }
    VkBufferImageCopy region(const Image& im) {
        VkBufferImageCopy r{};
        r.imageSubresource = {im.depth() ? VkImageAspectFlags(VK_IMAGE_ASPECT_DEPTH_BIT) : VkImageAspectFlags(VK_IMAGE_ASPECT_COLOR_BIT), 0, 0, 1};
        r.imageExtent = {im.w, im.h, 1};
        return r;
    }
    // tight rows -> image, left in `layout` (bpp: bytes a texel of the copy; a shorter file would be read past its end)
    void upload(Image& im, const std::vector<char>& data, uint32_t bpp, VkImageLayout layout) {
        if (data.size() < size_t(im.w) * im.h * bpp) throw std::runtime_error("raw file smaller than its image");
        Staging s = staging(data.size());
        memcpy(s.p, data.data(), data.size());
        begin();
        transition(im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkBufferImageCopy r = region(im);
        vkCmdCopyBufferToImage(cb, s.b, im.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
        transition(im, layout);
        submit();
        drop(s);
    }
    std::vector<char> download(Image& im, uint32_t bpp) {
        const size_t n = size_t(im.w) * im.h * bpp;
        Staging s = staging(n);
        const VkImageLayout keep = im.layout;
        begin();
        transition(im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy r = region(im);
        vkCmdCopyImageToBuffer(cb, im.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s.b, 1, &r);
        transition(im, keep);
        submit();
        std::vector<char> out(n);
        memcpy(out.data(), s.p, n);
        drop(s);
        return out;
    }
};

static std::wstring w(const std::string& s) { return std::filesystem::path(std::u8string(s.begin(), s.end())).wstring(); }
static std::vector<char> rd(const std::string& p) {
    std::ifstream f(w(p), std::ios::binary);
    if (!f) throw std::runtime_error("cannot open " + p);
    return std::vector<char>((std::istreambuf_iterator<char>(f)), {});
}
static void logfn(int lvl, const char* m) { fprintf(stderr, "[ofg %d] %s\n", lvl, m); }

static int run(int argc, char** argv) {
    try {
        if (argc < 9) {
            fprintf(stderr, "usage: see validate/main.cpp\n");
            return 2;
        }
        Host h;
        h.init();
        std::string scene = argv[1], mdir = argv[2], odir = argv[3];
        std::wstring dll = w(argv[4]), sd = w(argv[5]), cd = w(argv[6]);
        int frames = atoi(argv[7]), mult = atoi(argv[8]);
        std::set<int> save;
        int loop = 0;
        for (int i = 9; i < argc; ++i) {
            if (!strcmp(argv[i], "--loop") && i + 1 < argc) loop = atoi(argv[++i]);
            else {
                std::stringstream ss(argv[i]);
                for (std::string t; std::getline(ss, t, ',');) save.insert(atoi(t.c_str()));
            }
        }
        uint32_t W = 1920, H = 1080, RW, RH;
        if (const char* sz = getenv("OFG_VAL_SIZE")) sscanf(sz, "%ux%u", &W, &H);
        RW = W, RH = H;
        if (const char* sz = getenv("OFG_VAL_RSIZE")) sscanf(sz, "%ux%u", &RW, &RH);
        // OFG_VAL_SRC=WxH: the raw files are this size, resampled (nearest) to the textures; MVs keep their units (mv_scale
        // follows): other sizes from one scene (test kits)
        uint32_t SW = 0, SH = 0;
        if (const char* sz = getenv("OFG_VAL_SRC")) sscanf(sz, "%ux%u", &SW, &SH);
        auto ld = [&](const std::string& p, uint32_t bpp, uint32_t w, uint32_t hh) {
            std::vector<char> v = rd(p);
            if (!SW || (SW == w && SH == hh)) return v;
            if (v.size() < size_t(SW) * SH * bpp) throw std::runtime_error("OFG_VAL_SRC: " + p + " too small");
            std::vector<char> o(size_t(w) * hh * bpp);
            for (uint32_t y = 0; y < hh; ++y)
                for (uint32_t x = 0; x < w; ++x)
                    memcpy(&o[(size_t(y) * w + x) * bpp], &v[(size_t(uint64_t(y) * SH / hh) * SW + uint64_t(x) * SW / w) * bpp], bpp);
            return o;
        };
        const int N = mult - 1;
        VkFormat cf = VK_FORMAT_R8G8B8A8_UNORM;
        uint32_t cb = 4;
        if (const char* f = getenv("OFG_VAL_FMT")) {
            if (!strcmp(f, "rgba16f")) cf = VK_FORMAT_R16G16B16A16_SFLOAT, cb = 8;
            else if (!strcmp(f, "rgb10a2")) cf = VK_FORMAT_A2B10G10R10_UNORM_PACK32;
            else if (!strcmp(f, "bgr10a2")) cf = VK_FORMAT_A2R10G10B10_UNORM_PACK32;
        }
        auto rb = [&](std::vector<char> v) {   // A2R10G10B10 <-> A2B10G10R10
            if (cf == VK_FORMAT_A2R10G10B10_UNORM_PACK32)
                for (size_t i = 0; i + 4 <= v.size(); i += 4) {
                    uint32_t w;
                    memcpy(&w, &v[i], 4);
                    w = (w & 0xC00FFC00u) | ((w & 1023u) << 20) | ((w >> 20) & 1023u);
                    memcpy(&v[i], &w, 4);
                }
            return v;
        };
        VkFormat df = VK_FORMAT_R32_SFLOAT;
        if (const char* d = getenv("OFG_VAL_VK_DEPTH")) df = !strcmp(d, "d32s8") ? VK_FORMAT_D32_SFLOAT_S8_UINT : VK_FORMAT_D32_SFLOAT;
        const bool general = getenv("OFG_VAL_VK_LAYOUT") && !strcmp(getenv("OFG_VAL_VK_LAYOUT"), "general");
        const VkImageLayout RT = general ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        const VkImageLayout DT = general ? VK_IMAGE_LAYOUT_GENERAL
                                 : df == VK_FORMAT_R32_SFLOAT ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                                                              : VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
        Image bb = h.image(W, H, cf), hl = h.image(W, H, cf), ui = h.image(W, H, VK_FORMAT_R8G8B8A8_UNORM), dp = h.image(RW, RH, df),
              mv = h.image(RW, RH, VK_FORMAT_R16G16_SFLOAT);
        // OFG_VAL_SEQ: the HUD-less at half size / in the other 32-bit format
        const bool seq = getenv("OFG_VAL_SEQ") != nullptr, ten = cf == VK_FORMAT_A2B10G10R10_UNORM_PACK32 || cf == VK_FORMAT_A2R10G10B10_UNORM_PACK32;
        Image hl2, hl3;
        if (seq) hl2 = h.image(W / 2, H / 2, cf), hl3 = h.image(W, H, ten ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_A2B10G10R10_UNORM_PACK32);
        std::vector<Image> outs;
        for (int k = 0; k < N; ++k) {
            outs.push_back(h.image(W, H, cf));
            h.begin(), h.transition(outs.back(), VK_IMAGE_LAYOUT_GENERAL), h.submit();
        }
        const uint32_t keep = getenv("OFG_VAL_KEEP") ? 1 : 0;
        OfgCreateInfo ci{sizeof ci, nullptr, W, H, uint32_t(cf), dll.c_str(), sd.c_str(), cd.c_str(), logfn,
                         getenv("OFG_VAL_PRESET") && *getenv("OFG_VAL_PRESET") == 'A' ? uint32_t(OFG_PRESET_A) : uint32_t(OFG_PRESET_C)};
        if (!getenv("OFG_VAL_NOPRE")) {   // the inputs as frame() gives them (OfgCreateInfo.inputs), as validate/main.cpp
            ci.inputs[0] = {uint32_t(df), RW, RH}, ci.inputs[1] = {VK_FORMAT_R16G16_SFLOAT, RW, RH};
            if (!getenv("OFG_VAL_NOHL")) ci.inputs[2] = {uint32_t(cf), W, H};
            if (!getenv("OFG_VAL_NOHL") && !getenv("OFG_VAL_NOUI")) ci.inputs[3] = {VK_FORMAT_R8G8B8A8_UNORM, W, H};
        }
        OfgVkDevice vd{sizeof vd, h.phys, h.dev, nullptr};
        vd.own_instance = getenv("OFG_VAL_VK_NOAPART") ? 0 : 1;
        vd.image_usage = getenv("OFG_VAL_VK_NOUSAGE") ? 0 : 1;
        ci.inputs_keep = keep;
        ci.inputs_late = getenv("OFG_VAL_LATE") ? atoi(getenv("OFG_VAL_LATE")) : 0;
        OfgContext* ctx = nullptr;
        auto t0 = std::chrono::steady_clock::now();
        if (OfgCreateVk(&ci, &vd, &ctx) != OFG_OK) throw std::runtime_error(std::string("OfgCreateVk: ") + OfgGetLastError(nullptr));
        printf("create %.0f ms\n", std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        auto T = [](const Image& im) { return OfgTexture{const_cast<OfgVkImage*>(&im.desc), uint32_t(im.layout)}; };
        double cpu_ms = 0;
        auto frame = [&](int f, bool load) {
            char n[32];
            snprintf(n, sizeof n, "%04d.raw", f);
            if (load) {
                h.upload(bb, rb(ld(scene + "/backbuffer/" + n, cb, W, H)), cb, RT);
                h.upload(hl, rb(ld(scene + "/hudless/" + n, cb, W, H)), cb, RT);
                if (seq) h.upload(hl2, seq_half(rb(rd(scene + "/hudless/" + n)), W, H, cb), cb, RT);
                if (seq && cb == 4) h.upload(hl3, seq_other(rd(scene + "/hudless/" + n), ten), 4, RT);
                h.upload(ui, ld(scene + "/ui/" + n, 4, W, H), 4, RT);
                h.upload(dp, ld(scene + "/depth/" + n, 4, RW, RH), 4, DT);
                h.upload(mv, ld(scene + "/motion_vectors/" + n, 4, RW, RH), 4, RT);
            }
            snprintf(n, sizeof n, "/M%04d.bin", f);
            std::vector<char> m = rd(mdir + n);
            OfgFrameInputs in{sizeof in};
            in.depth = T(dp), in.motion_vectors = T(mv), in.hudless = T(hl), in.ui = T(ui);
            if (getenv("OFG_VAL_NOUI")) in.ui = {};
            if (getenv("OFG_VAL_NOHL")) in.hudless = {}, in.ui = {};
            if (const Seq q = seq_at(f); seq) {
                if (q.hl != 1) in.hudless = q.hl == 2 ? T(hl2) : q.hl == 3 ? T(hl3) : OfgTexture{};
                if (!q.ui) in.ui = {};
            }
            in.mv_scale[0] = float(1.0 / RW), in.mv_scale[1] = float(1.0 / RH);
            memcpy(in.clip_to_prev_clip, m.data(), 64);
            if (m.size() >= 128) memcpy(in.prev_clip_to_clip, m.data() + 64, 64);
            in.depth_inverted = 1;
            in.reset = f == 0;
            in.keep = keep;
            in.late = ci.inputs_late;
            OfgGenerateDesc g{sizeof g};
            g.backbuffer = T(bb);
            for (int k = 0; k < N; ++k) g.outputs[k] = T(outs[k]);
            g.count = uint32_t(N);
            for (const char* p = getenv("OFG_VAL_SET"); p; p = strchr(p, ';') ? strchr(p, ';') + 1 : nullptr) {
                int at = -1;
                float cbl = 0.f;
                unsigned ur = 0;
                if (load && sscanf(p, "%d,%f,%u", &at, &cbl, &ur) == 3 && at == f) OfgSetOptions(ctx, cbl, ur);
            }
            h.begin();
            vkCmdResetQueryPool(h.cb, h.qp, 0, 2);
            vkCmdWriteTimestamp(h.cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, h.qp, 0);
            const auto t1 = std::chrono::steady_clock::now();
            if (OfgRecordFrameInputs(ctx, h.cb, uint32_t(f) % OFG_SLOTS, &in) != OFG_OK) throw std::runtime_error(std::string("inputs: ") + OfgGetLastError(ctx));
            uint32_t interp = 0;
            if (getenv("OFG_VAL_INDEXED")) {
                const int drop = getenv("OFG_VAL_DROP") ? atoi(getenv("OFG_VAL_DROP")) : -1;
                for (int k = 1; k <= N; ++k) {
                    if (f == drop && k == N && N > 1) break;
                    if (k > 1) h.begin();
                    uint32_t it = 0;
                    if (OfgRecordGenerateIndexed(ctx, h.cb, uint32_t(f) % OFG_SLOTS, &g.backbuffer, &g.outputs[k - 1], uint32_t(k), uint32_t(N), &it) != OFG_OK)
                        throw std::runtime_error(std::string("generate indexed: ") + OfgGetLastError(ctx));
                    h.submit();
                    interp |= it;
                }
                return interp;
            }
            if (OfgRecordGenerate(ctx, h.cb, uint32_t(f) % OFG_SLOTS, &g, &interp) != OFG_OK)
                throw std::runtime_error(std::string("generate: ") + OfgGetLastError(ctx));
            cpu_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t1).count();
            vkCmdWriteTimestamp(h.cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, h.qp, 1);
            h.submit();
            return interp;
        };
        for (int f = 0; f <= frames; ++f) {
            uint32_t interp = frame(f, true);
            if (save.count(f))
                for (int k = 0; k < N; ++k) {
                    auto px = rb(h.download(outs[k], cb));
                    char n[64];
                    snprintf(n, sizeof n, "/f%04d_g%d.rgba8", f, k + 1);
                    std::ofstream(w(odir + n), std::ios::binary).write(px.data(), std::streamsize(px.size()));
                }
            printf("f%d interpolated %u\n", f, interp);
        }
        if (loop) {
            OfgInfo inf{sizeof inf};
            double sr = 0, sg = 0, sl = 0, sc = 0;
            int n = 0;
            for (int i = 0; i < loop; ++i) {
                frame(frames, false);
                OfgGetInfo(ctx, &inf);
                if (i >= loop / 2) sr += inf.gpu_ms_real, sg += inf.gpu_ms_generated, sl += h.list_ms(), sc += cpu_ms, ++n;
            }
            printf("list ms (mean of the last %d): %.4f\nrecord ms: %.4f\n", n, sl / n, sc / n);
            printf("gpu ms (mean of the last %d): real %.3f, per generated %.3f (%s, Vulkan host)\n", n, sr / n, sg / n, inf.gpu_name);
        }
        {
            VkPhysicalDeviceMemoryBudgetPropertiesEXT mb{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
            VkPhysicalDeviceMemoryProperties2 mp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, &mb};
            vkGetPhysicalDeviceMemoryProperties2(h.phys, &mp);
            VkDeviceSize used = 0;
            for (uint32_t i = 0; i < mp.memoryProperties.memoryHeapCount; ++i)
                if (mp.memoryProperties.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) used += mb.heapUsage[i];
            printf("vram MB: %.1f\n", double(used) / 1e6);
        }
        OfgDestroyNow(ctx);
        vkDeviceWaitIdle(h.dev);
        for (Image* im : {&bb, &hl, &ui, &dp, &mv, &hl2, &hl3}) vkDestroyImage(h.dev, im->img, nullptr), vkFreeMemory(h.dev, im->mem, nullptr);
        for (auto& im : outs) vkDestroyImage(h.dev, im.img, nullptr), vkFreeMemory(h.dev, im.mem, nullptr);
        vkDestroyFence(h.dev, h.fence, nullptr);
        vkDestroyQueryPool(h.dev, h.qp, nullptr);
        vkDestroyCommandPool(h.dev, h.pool, nullptr);
        vkDestroyDevice(h.dev, nullptr);
        vkDestroyInstance(h.inst, nullptr);
    } catch (const std::exception& e) {
        fprintf(stderr, "error: %s\n", e.what());
        return 1;
    }
    return 0;
}

// the arguments in UTF-8, whatever the ANSI code page is
int wmain(int argc, wchar_t** argv) {
    std::vector<std::string> s;
    std::vector<char*> a;
    for (int i = 0; i < argc; ++i) {
        const auto u = std::filesystem::path(argv[i]).u8string();
        s.emplace_back(u.begin(), u.end());
    }
    for (auto& x : s) a.push_back(x.data());
    return run(argc, a.data());
}
