// fg_engine — FrameGen core (Vulkan 1.1 compute + optional Android present).
#include "fg_engine.h"

#ifdef __ANDROID__
#ifndef VK_USE_PLATFORM_ANDROID_KHR
#define VK_USE_PLATFORM_ANDROID_KHR 1
#endif
#endif
#include <vulkan/vulkan.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <new>
#include <vector>

#ifdef __ANDROID__
#include <android/hardware_buffer.h>
#include <android/log.h>
#include <unistd.h>
#define FG_LOG(...) __android_log_print(ANDROID_LOG_INFO, "fg_engine", __VA_ARGS__)
#else
#define FG_LOG(...) ((void)0)
#endif

#include "fg_shader_copy_comp.h"
#include "fg_shader_luma_comp.h"
#include "fg_shader_flow_comp.h"
#include "fg_shader_warp_comp.h"
#include "fg_shader_present_vert.h"
#include "fg_shader_present_frag.h"

namespace {

constexpr int FG_BLOCK = 16;
constexpr int FG_SEARCH_RADIUS = 12;
constexpr int FG_SEARCH_STEP = 3;

struct FgImage {
    VkImage  image  = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    uint32_t w = 0, h = 0;
    VkFormat format = VK_FORMAT_UNDEFINED;
};

struct FgBuffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize size = 0;
};

struct FgCompPipe {
    VkDescriptorSetLayout dsl0 = VK_NULL_HANDLE; // unused, shared
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
};

struct FgPushCopy {
    float m[4];
    float offset[2];
    float srcSize[2];
    float dstSize[2];
};
struct FgPushFlow {
    int32_t frameSize[2];
    int32_t gridSize[2];
    int32_t block, radius, searchStep, reserved;
};
struct FgPushWarp {
    float frameSize[2];
    float t;
    float sharpen;
    int32_t block, r0, r1, r2;
};

inline uint32_t ceil_div(uint32_t a, uint32_t b) { return (a + b - 1) / b; }

} // namespace

struct FgEngine {
    // ---- Vulkan core
    VkInstance       instance = VK_NULL_HANDLE;
    VkPhysicalDevice phys     = VK_NULL_HANDLE;
    VkDevice         device   = VK_NULL_HANDLE;
    VkQueue          queue    = VK_NULL_HANDLE;
    uint32_t         queueFamily = 0;
    VkPhysicalDeviceMemoryProperties memProps{};
    VkCommandPool    cmdPool = VK_NULL_HANDLE;
    VkCommandBuffer  cmd = VK_NULL_HANDLE;
    VkFence          fence = VK_NULL_HANDLE;
    VkDescriptorPool descPool = VK_NULL_HANDLE;
    VkSampler        samplerLinear = VK_NULL_HANDLE;
    VkSampler        samplerNearest = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl0 = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl1 = VK_NULL_HANDLE;
    FgCompPipe pipeCopy, pipeLuma, pipeFlow, pipeWarp;

    // ---- Frame resources (sized to ingest/offline frame)
    uint32_t frameW = 0, frameH = 0;
    FgImage  ring[2];
    FgImage  interp;
    FgImage  luma[2];
    FgImage  flow;
    FgImage  dummyStorage; // 1x1 RGBA8, fills unused storage binding
    int      curIdx = 0;   // index of newest frame in ring
    bool     ringPrimed = false;
    bool     flowValid = false;
    uint32_t flowW = 0, flowH = 0;

    // ---- Configuration & telemetry (guarded by mutex)
    mutable std::mutex mtx;
    FgEngineConfig cfg{};
    FgThermalLevel thermal = FG_THERMAL_NONE;
    FgMetrics metrics{};
    FgEngineState state = FG_STATE_IDLE;
    int32_t lastVk = VK_SUCCESS;
    int64_t lastTimestampNs = 0;
    bool    hasPrevTimestamp = false;
    float   emaFrameMs = 0.0f;
    uint32_t consecutiveBlack = 0;
    uint32_t thermalSkipCounter = 0;

    // ---- Android present
#ifdef __ANDROID__
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    std::vector<VkImage> scImages;
    std::vector<VkImageView> scViews;
    VkFormat scFormat = VK_FORMAT_UNDEFINED;
    uint32_t outW = 0, outH = 0;
    VkRenderPass renderPass = VK_NULL_HANDLE;
    VkPipelineLayout presentLayout = VK_NULL_HANDLE;
    VkPipeline presentPipe = VK_NULL_HANDLE;
    VkFramebuffer scFbs[8] = {};
    uint32_t scCount = 0;
    bool swapDirty = false;
    VkSemaphore semAcquire = VK_NULL_HANDLE, semRender = VK_NULL_HANDLE;
    bool surfaceLost = false;
    // AHB import function pointer
    PFN_vkGetAndroidHardwareBufferPropertiesANDROID pfnGetAhbProps = nullptr;
    // upload staging buffer (CPU fallback)
    FgBuffer staging;
    size_t stagingCapacity = 0;
    FgImage presentSrc; // last presented image (owned RGBA8) for simple present path
#endif

    // ---- Offline buffers
    FgBuffer uploadBuf, readbackBuf;
    size_t uploadCapacity = 0, readbackCapacity = 0;

    ~FgEngine() { destroy_all(); }

    void destroy_all();
    void set_vk(VkResult r);
    FgStatus fail(FgStatus s) { return s; }
};

namespace {

FgStatus find_mem_type(FgEngine* e, uint32_t bits, VkMemoryPropertyFlags want, uint32_t* out) {
    for (uint32_t i = 0; i < e->memProps.memoryTypeCount; ++i) {
        if ((bits & (1u << i)) && (e->memProps.memoryTypes[i].propertyFlags & want) == want) {
            *out = i;
            return FG_OK;
        }
    }
    return FG_ERR_OUT_OF_MEMORY;
}

FgStatus create_image_dev(FgEngine* e, uint32_t w, uint32_t h, VkFormat fmt,
                          VkImageUsageFlags usage, VkImageAspectFlags aspect, FgImage* out) {
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = fmt;
    ci.extent = {w, h, 1};
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = usage;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImage img = VK_NULL_HANDLE;
    VkResult r = vkCreateImage(e->device, &ci, nullptr, &img);
    if (r != VK_SUCCESS) { e->set_vk(r); return FG_ERR_OUT_OF_MEMORY; }
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(e->device, img, &req);
    uint32_t idx = 0;
    FgStatus st = find_mem_type(e, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &idx);
    if (st != FG_OK) st = find_mem_type(e, req.memoryTypeBits, 0, &idx);
    if (st != FG_OK) { vkDestroyImage(e->device, img, nullptr); return st; }
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = idx;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    r = vkAllocateMemory(e->device, &ai, nullptr, &mem);
    if (r != VK_SUCCESS) { vkDestroyImage(e->device, img, nullptr); e->set_vk(r); return FG_ERR_OUT_OF_MEMORY; }
    vkBindImageMemory(e->device, img, mem, 0);
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = img;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = fmt;
    vi.subresourceRange = {aspect, 0, 1, 0, 1};
    VkImageView view = VK_NULL_HANDLE;
    r = vkCreateImageView(e->device, &vi, nullptr, &view);
    if (r != VK_SUCCESS) { vkFreeMemory(e->device, mem, nullptr); vkDestroyImage(e->device, img, nullptr); e->set_vk(r); return FG_ERR_INTERNAL; }
    out->image = img; out->memory = mem; out->view = view; out->w = w; out->h = h; out->format = fmt;
    return FG_OK;
}

void destroy_image_dev(FgEngine* e, FgImage& im) {
    if (im.view) vkDestroyImageView(e->device, im.view, nullptr);
    if (im.image) vkDestroyImage(e->device, im.image, nullptr);
    if (im.memory) vkFreeMemory(e->device, im.memory, nullptr);
    im = FgImage{};
}

FgStatus create_buffer_dev(FgEngine* e, VkDeviceSize size, VkBufferUsageFlags usage,
                           VkMemoryPropertyFlags props, FgBuffer* out) {
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = size;
    bi.usage = usage;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkBuffer buf = VK_NULL_HANDLE;
    VkResult r = vkCreateBuffer(e->device, &bi, nullptr, &buf);
    if (r != VK_SUCCESS) { e->set_vk(r); return FG_ERR_OUT_OF_MEMORY; }
    VkMemoryRequirements req{};
    vkGetBufferMemoryRequirements(e->device, buf, &req);
    uint32_t idx = 0;
    FgStatus st = find_mem_type(e, req.memoryTypeBits, props, &idx);
    if (st != FG_OK) { vkDestroyBuffer(e->device, buf, nullptr); return st; }
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = idx;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    r = vkAllocateMemory(e->device, &ai, nullptr, &mem);
    if (r != VK_SUCCESS) { vkDestroyBuffer(e->device, buf, nullptr); e->set_vk(r); return FG_ERR_OUT_OF_MEMORY; }
    vkBindBufferMemory(e->device, buf, mem, 0);
    out->buffer = buf; out->memory = mem; out->size = size;
    return FG_OK;
}

void destroy_buffer_dev(FgEngine* e, FgBuffer& b) {
    if (b.buffer) vkDestroyBuffer(e->device, b.buffer, nullptr);
    if (b.memory) vkFreeMemory(e->device, b.memory, nullptr);
    b = FgBuffer{};
}

VkDescriptorSet alloc_set(FgEngine* e, VkDescriptorSetLayout dsl) {
    VkDescriptorSetLayout layouts[1] = {dsl};
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = e->descPool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = layouts;
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(e->device, &ai, &set) != VK_SUCCESS) return VK_NULL_HANDLE;
    return set;
}

void update_ds0(FgEngine* e, VkDescriptorSet set, VkImageView s0, VkImageView s1,
                VkImageView s2, VkImageView storage, VkSampler sampler) {
    VkDescriptorImageInfo img0{sampler, s0, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo img1{sampler, s1, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo img2{sampler, s2, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo sto{VK_NULL_HANDLE, storage, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w[4]{};
    for (int i = 0; i < 4; ++i) {
        w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[i].dstSet = set;
        w[i].dstBinding = (uint32_t)i;
        w[i].descriptorCount = 1;
    }
    w[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w[0].pImageInfo = &img0;
    w[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w[1].pImageInfo = &img1;
    w[2].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w[2].pImageInfo = &img2;
    w[3].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;          w[3].pImageInfo = &sto;
    vkUpdateDescriptorSets(e->device, 4, w, 0, nullptr);
}

void update_ds1(FgEngine* e, VkDescriptorSet set, VkImageView storage) {
    VkDescriptorImageInfo sto{VK_NULL_HANDLE, storage, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = set;
    w.dstBinding = 0;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    w.pImageInfo = &sto;
    vkUpdateDescriptorSets(e->device, 1, &w, 0, nullptr);
}

void barrier_all(VkCommandBuffer cb, VkPipelineStageFlags srcSt, VkAccessFlags srcAcc,
                 VkPipelineStageFlags dstSt, VkAccessFlags dstAcc) {
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = srcAcc;
    mb.dstAccessMask = dstAcc;
    vkCmdPipelineBarrier(cb, srcSt, dstSt, 0, 1, &mb, 0, nullptr, 0, nullptr);
}

FgStatus cmd_begin(FgEngine* e) {
    vkResetDescriptorPool(e->device, e->descPool, 0);
    VkResult r = vkResetCommandPool(e->device, e->cmdPool, 0);
    if (r != VK_SUCCESS) { e->set_vk(r); return FG_ERR_INTERNAL; }
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    r = vkBeginCommandBuffer(e->cmd, &bi);
    if (r != VK_SUCCESS) { e->set_vk(r); return FG_ERR_INTERNAL; }
    return FG_OK;
}

FgStatus cmd_submit_wait(FgEngine* e) {
    VkResult r = vkEndCommandBuffer(e->cmd);
    if (r != VK_SUCCESS) { e->set_vk(r); return FG_ERR_INTERNAL; }
    vkResetFences(e->device, 1, &e->fence);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &e->cmd;
    r = vkQueueSubmit(e->queue, 1, &si, e->fence);
    if (r != VK_SUCCESS) { e->set_vk(r); return r == VK_ERROR_DEVICE_LOST ? FG_ERR_DEVICE_LOST : FG_ERR_INTERNAL; }
    r = vkWaitForFences(e->device, 1, &e->fence, VK_TRUE, 2000000000ULL);
    if (r != VK_SUCCESS) { e->set_vk(r); return r == VK_ERROR_DEVICE_LOST ? FG_ERR_DEVICE_LOST : FG_ERR_INTERNAL; }
    e->set_vk(VK_SUCCESS);
    return FG_OK;
}

FgStatus make_compute_pipeline(FgEngine* e, const uint32_t* code, unsigned codeSize, FgCompPipe* out) {
    VkShaderModuleCreateInfo sm{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    sm.codeSize = codeSize;
    sm.pCode = code;
    VkShaderModule mod = VK_NULL_HANDLE;
    VkResult r = vkCreateShaderModule(e->device, &sm, nullptr, &mod);
    if (r != VK_SUCCESS) { e->set_vk(r); return FG_ERR_INTERNAL; }
    VkDescriptorSetLayout sets[2] = {e->dsl0, e->dsl1};
    VkPushConstantRange pcr{};
    pcr.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    pcr.offset = 0;
    pcr.size = 128;
    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 2;
    pli.pSetLayouts = sets;
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &pcr;
    r = vkCreatePipelineLayout(e->device, &pli, nullptr, &out->layout);
    if (r != VK_SUCCESS) { vkDestroyShaderModule(e->device, mod, nullptr); e->set_vk(r); return FG_ERR_INTERNAL; }
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = mod;
    ci.stage.pName = "main";
    ci.layout = out->layout;
    r = vkCreateComputePipelines(e->device, VK_NULL_HANDLE, 1, &ci, nullptr, &out->pipe);
    vkDestroyShaderModule(e->device, mod, nullptr);
    if (r != VK_SUCCESS) { e->set_vk(r); return FG_ERR_INTERNAL; }
    return FG_OK;
}

FgStatus init_vulkan_core(FgEngine* e) {
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "FrameGen";
    app.applicationVersion = 1;
    app.pEngineName = "fg_engine";
    app.engineVersion = 1;
    app.apiVersion = VK_API_VERSION_1_1;

    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
#ifdef __ANDROID__
    const char* instExts[2] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_ANDROID_SURFACE_EXTENSION_NAME};
    ici.enabledExtensionCount = 2;
    ici.ppEnabledExtensionNames = instExts;
#endif
    VkResult r = vkCreateInstance(&ici, nullptr, &e->instance);
    if (r != VK_SUCCESS) { e->set_vk(r); return FG_ERR_NO_VULKAN; }

    uint32_t n = 0;
    if (vkEnumeratePhysicalDevices(e->instance, &n, nullptr) != VK_SUCCESS || n == 0) return FG_ERR_NO_VULKAN;
    std::vector<VkPhysicalDevice> devs(n);
    vkEnumeratePhysicalDevices(e->instance, &n, devs.data());
    e->phys = devs[0];
    for (auto d : devs) {
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(d, &props);
        if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) { e->phys = d; break; }
    }
    uint32_t qcount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(e->phys, &qcount, nullptr);
    std::vector<VkQueueFamilyProperties> qs(qcount);
    vkGetPhysicalDeviceQueueFamilyProperties(e->phys, &qcount, qs.data());
    bool found = false;
    for (uint32_t i = 0; i < qcount; ++i) {
        if ((qs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (qs[i].queueFlags & VK_QUEUE_COMPUTE_BIT)) {
            e->queueFamily = i; found = true; break;
        }
    }
    if (!found) {
        for (uint32_t i = 0; i < qcount; ++i) {
            if (qs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) { e->queueFamily = i; found = true; break; }
        }
    }
    if (!found) return FG_ERR_NO_VULKAN;
    return FG_OK;
}

FgStatus init_device(FgEngine* e) {
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = e->queueFamily;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;

    std::vector<const char*> exts;
#ifdef __ANDROID__
    uint32_t ec = 0;
    vkEnumerateDeviceExtensionProperties(e->phys, nullptr, &ec, nullptr);
    std::vector<VkExtensionProperties> avail(ec);
    vkEnumerateDeviceExtensionProperties(e->phys, nullptr, &ec, avail.data());
    bool hasSwap = false, hasAhb = false;
    for (auto& a : avail) {
        if (strcmp(a.extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME) == 0) hasSwap = true;
#ifdef VK_ANDROID_external_memory_android_hardware_buffer
        if (strcmp(a.extensionName, VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME) == 0) hasAhb = true;
#endif
    }
    if (hasSwap) exts.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
#ifdef VK_ANDROID_external_memory_android_hardware_buffer
    if (hasAhb) exts.push_back(VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME);
#endif
#endif
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = (uint32_t)exts.size();
    dci.ppEnabledExtensionNames = exts.empty() ? nullptr : exts.data();
    VkResult r = vkCreateDevice(e->phys, &dci, nullptr, &e->device);
    if (r != VK_SUCCESS) { e->set_vk(r); return FG_ERR_NO_VULKAN; }
    vkGetDeviceQueue(e->device, e->queueFamily, 0, &e->queue);
    vkGetPhysicalDeviceMemoryProperties(e->phys, &e->memProps);
#ifdef __ANDROID__
    e->pfnGetAhbProps = (PFN_vkGetAndroidHardwareBufferPropertiesANDROID)
        vkGetDeviceProcAddr(e->device, "vkGetAndroidHardwareBufferPropertiesANDROID");
#endif
    return FG_OK;
}

FgStatus init_pools(FgEngine* e) {
    VkCommandPoolCreateInfo cpi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpi.queueFamilyIndex = e->queueFamily;
    if (vkCreateCommandPool(e->device, &cpi, nullptr, &e->cmdPool) != VK_SUCCESS) return FG_ERR_INTERNAL;
    VkCommandBufferAllocateInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbi.commandPool = e->cmdPool;
    cbi.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbi.commandBufferCount = 1;
    if (vkAllocateCommandBuffers(e->device, &cbi, &e->cmd) != VK_SUCCESS) return FG_ERR_INTERNAL;
    VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vkCreateFence(e->device, &fi, nullptr, &e->fence) != VK_SUCCESS) return FG_ERR_INTERNAL;

    VkDescriptorPoolSize sizes[2] = {
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 256},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 256},
    };
    VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpi.maxSets = 128;
    dpi.poolSizeCount = 2;
    dpi.pPoolSizes = sizes;
    if (vkCreateDescriptorPool(e->device, &dpi, nullptr, &e->descPool) != VK_SUCCESS) return FG_ERR_INTERNAL;

    for (int i = 0; i < 2; ++i) {
        VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        si.magFilter = si.minFilter = i == 0 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        VkSampler s = VK_NULL_HANDLE;
        if (vkCreateSampler(e->device, &si, nullptr, &s) != VK_SUCCESS) return FG_ERR_INTERNAL;
        (i == 0 ? e->samplerLinear : e->samplerNearest) = s;
    }
    return FG_OK;
}

FgStatus init_descriptors_and_pipelines(FgEngine* e) {
    VkDescriptorSetLayoutBinding b0[4]{};
    for (int i = 0; i < 4; ++i) {
        b0[i].binding = (uint32_t)i;
        b0[i].descriptorCount = 1;
        b0[i].descriptorType = i < 3 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        b0[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    }
    VkDescriptorSetLayoutCreateInfo l0{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    l0.bindingCount = 4;
    l0.pBindings = b0;
    if (vkCreateDescriptorSetLayout(e->device, &l0, nullptr, &e->dsl0) != VK_SUCCESS) return FG_ERR_INTERNAL;

    VkDescriptorSetLayoutBinding b1{};
    b1.binding = 0;
    b1.descriptorCount = 1;
    b1.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    b1.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    VkDescriptorSetLayoutCreateInfo l1{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    l1.bindingCount = 1;
    l1.pBindings = &b1;
    if (vkCreateDescriptorSetLayout(e->device, &l1, nullptr, &e->dsl1) != VK_SUCCESS) return FG_ERR_INTERNAL;

    FgStatus st;
    if ((st = make_compute_pipeline(e, fg_shader_copy_comp, fg_shader_copy_comp_size, &e->pipeCopy)) != FG_OK) return st;
    if ((st = make_compute_pipeline(e, fg_shader_luma_comp, fg_shader_luma_comp_size, &e->pipeLuma)) != FG_OK) return st;
    if ((st = make_compute_pipeline(e, fg_shader_flow_comp, fg_shader_flow_comp_size, &e->pipeFlow)) != FG_OK) return st;
    if ((st = make_compute_pipeline(e, fg_shader_warp_comp, fg_shader_warp_comp_size, &e->pipeWarp)) != FG_OK) return st;
    return FG_OK;
}

FgStatus init_all_layouts(FgEngine* e);

FgStatus ensure_frame_resources(FgEngine* e, uint32_t w, uint32_t h) {
    if (w == 0 || h == 0 || w > 8192 || h > 8192) return FG_ERR_INVALID_ARG;
    if (e->frameW == w && e->frameH == h && e->ring[0].image) return FG_OK;

    for (int i = 0; i < 2; ++i) { destroy_image_dev(e, e->ring[i]); destroy_image_dev(e, e->luma[i]); }
    destroy_image_dev(e, e->interp);
    destroy_image_dev(e, e->flow);
    destroy_image_dev(e, e->dummyStorage);
    e->frameW = e->frameH = 0;
    e->ringPrimed = false;
    e->flowValid = false;

    const VkImageUsageFlags rgbaUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
                                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    FgStatus st;
    for (int i = 0; i < 2; ++i) {
        if ((st = create_image_dev(e, w, h, VK_FORMAT_R8G8B8A8_UNORM, rgbaUsage, VK_IMAGE_ASPECT_COLOR_BIT, &e->ring[i])) != FG_OK) return st;
        if ((st = create_image_dev(e, w, h, VK_FORMAT_R32_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_ASPECT_COLOR_BIT, &e->luma[i])) != FG_OK) return st;
    }
    if ((st = create_image_dev(e, w, h, VK_FORMAT_R8G8B8A8_UNORM, rgbaUsage, VK_IMAGE_ASPECT_COLOR_BIT, &e->interp)) != FG_OK) return st;
    e->flowW = ceil_div(w, FG_BLOCK);
    e->flowH = ceil_div(h, FG_BLOCK);
    if ((st = create_image_dev(e, e->flowW, e->flowH, VK_FORMAT_R32G32_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_ASPECT_COLOR_BIT, &e->flow)) != FG_OK) return st;
    if ((st = create_image_dev(e, 1, 1, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_ASPECT_COLOR_BIT, &e->dummyStorage)) != FG_OK) return st;
    e->frameW = w;
    e->frameH = h;
    return init_all_layouts(e);
}

void dispatch_cs(FgEngine* e, VkCommandBuffer cb, FgCompPipe& p, VkDescriptorSet s0,
                 VkDescriptorSet s1, const void* push, uint32_t pushSize, uint32_t gx, uint32_t gy) {
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p.pipe);
    VkDescriptorSet sets[2] = {s0, s1};
    uint32_t count = s1 ? 2u : 1u;
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p.layout, 0, count, sets, 0, nullptr);
    if (pushSize) vkCmdPushConstants(cb, p.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, pushSize, push);
    vkCmdDispatch(cb, gx, gy, 1);
}

void compute_luma(FgEngine* e, VkCommandBuffer cb, FgImage& src, FgImage& dstLuma) {
    VkDescriptorSet s0 = alloc_set(e, e->dsl0);
    update_ds0(e, s0, src.view, e->dummyStorage.view, e->dummyStorage.view, dstLuma.view, e->samplerNearest);
    dispatch_cs(e, cb, e->pipeLuma, s0, VK_NULL_HANDLE, nullptr, 0, ceil_div(src.w, 16), ceil_div(src.h, 16));
}

void compute_flow(FgEngine* e, VkCommandBuffer cb) {
    int prev = e->curIdx ^ 1, cur = e->curIdx;
    VkDescriptorSet s0 = alloc_set(e, e->dsl0);
    update_ds0(e, s0, e->luma[prev].view, e->luma[cur].view, e->flow.view, e->flow.view, e->samplerNearest);
    FgPushFlow pc{};
    pc.frameSize[0] = (int32_t)e->frameW; pc.frameSize[1] = (int32_t)e->frameH;
    pc.gridSize[0] = (int32_t)e->flowW; pc.gridSize[1] = (int32_t)e->flowH;
    pc.block = FG_BLOCK; pc.radius = FG_SEARCH_RADIUS; pc.searchStep = FG_SEARCH_STEP;
    dispatch_cs(e, cb, e->pipeFlow, s0, VK_NULL_HANDLE, &pc, sizeof(pc), ceil_div(e->flowW, 8), ceil_div(e->flowH, 8));
}

void compute_warp(FgEngine* e, VkCommandBuffer cb, float t, float sharpen, int block, FgImage& dst) {
    int prev = e->curIdx ^ 1, cur = e->curIdx;
    VkDescriptorSet s0 = alloc_set(e, e->dsl0);
    update_ds0(e, s0, e->ring[prev].view, e->ring[cur].view, e->flow.view, e->dummyStorage.view, e->samplerLinear);
    VkDescriptorSet s1 = alloc_set(e, e->dsl1);
    update_ds1(e, s1, dst.view);
    FgPushWarp pc{};
    pc.frameSize[0] = (float)e->frameW; pc.frameSize[1] = (float)e->frameH;
    pc.t = t; pc.sharpen = sharpen; pc.block = block;
    dispatch_cs(e, cb, e->pipeWarp, s0, s1, &pc, sizeof(pc), ceil_div(e->frameW, 8), ceil_div(e->frameH, 8));
}

void transition_image(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to,
                      VkAccessFlags srcAcc, VkAccessFlags dstAcc,
                      VkPipelineStageFlags srcSt, VkPipelineStageFlags dstSt) {
    VkImageMemoryBarrier ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    ib.oldLayout = from; ib.newLayout = to;
    ib.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ib.image = img;
    ib.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    ib.srcAccessMask = srcAcc; ib.dstAccessMask = dstAcc;
    vkCmdPipelineBarrier(cb, srcSt, dstSt, 0, 0, nullptr, 0, nullptr, 1, &ib);
}

FgStatus ensure_host_buffer(FgEngine* e, FgBuffer& b, size_t& cap, VkDeviceSize need,
                            VkBufferUsageFlags usage, VkMemoryPropertyFlags props) {
    if (b.buffer && cap >= need) return FG_OK;
    if (b.buffer) { vkDestroyBuffer(e->device, b.buffer, nullptr); vkFreeMemory(e->device, b.memory, nullptr); b = FgBuffer{}; }
    size_t sz = std::max<size_t>(need, 1024);
    FgStatus st = create_buffer_dev(e, sz, usage, props, &b);
    if (st == FG_OK) cap = sz;
    return st;
}

FgStatus upload_image(FgEngine* e, VkCommandBuffer cb, FgImage& dst, const uint8_t* data, size_t stride,
                      VkDeviceSize bufOffset = 0) {
    VkDeviceSize bytes = (VkDeviceSize)stride * dst.h;
    FgStatus st = ensure_host_buffer(e, e->uploadBuf, e->uploadCapacity, bufOffset + bytes,
                                     VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (st != FG_OK) return st;
    void* mapped = nullptr;
    if (vkMapMemory(e->device, e->uploadBuf.memory, bufOffset, bytes, 0, &mapped) != VK_SUCCESS) return FG_ERR_OUT_OF_MEMORY;
    for (uint32_t y = 0; y < dst.h; ++y) memcpy((uint8_t*)mapped + (size_t)y * stride, data + (size_t)y * stride, stride);
    vkUnmapMemory(e->device, e->uploadBuf.memory);
    transition_image(cb, dst.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                     0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy reg{};
    reg.bufferOffset = bufOffset;
    reg.bufferRowLength = (uint32_t)(stride / 4);
    reg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    reg.imageExtent = {dst.w, dst.h, 1};
    vkCmdCopyBufferToImage(cb, e->uploadBuf.buffer, dst.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
    transition_image(cb, dst.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                     VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                     VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    return FG_OK;
}

FgStatus readback_image(FgEngine* e, VkCommandBuffer cb, FgImage& src, uint8_t* out, size_t stride) {
    VkDeviceSize bytes = (VkDeviceSize)stride * src.h;
    FgStatus st = ensure_host_buffer(e, e->readbackBuf, e->readbackCapacity, bytes,
                                     VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (st != FG_OK) return st;
    transition_image(cb, src.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                     VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy reg{};
    reg.bufferRowLength = (uint32_t)(stride / 4);
    reg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    reg.imageExtent = {src.w, src.h, 1};
    vkCmdCopyImageToBuffer(cb, src.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, e->readbackBuf.buffer, 1, &reg);
    barrier_all(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
    // Return the image to GENERAL without losing contents (undo transfer layout).
    transition_image(cb, src.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                     VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_HOST_READ_BIT,
                     VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT);
    return FG_OK;
}

FgStatus init_all_layouts(FgEngine* e) {
    FgStatus st = cmd_begin(e);
    if (st != FG_OK) return st;
    VkImage imgs[7] = {e->ring[0].image, e->ring[1].image, e->luma[0].image, e->luma[1].image,
                       e->interp.image, e->flow.image, e->dummyStorage.image};
    for (VkImage im : imgs) {
        transition_image(e->cmd, im, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                         0, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                         VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    }
    return cmd_submit_wait(e);
}

FgStatus offline_interp_impl(FgEngine* e, const uint8_t* prev, size_t prevStride,
                             const uint8_t* curr, size_t currStride, uint32_t w, uint32_t h,
                             float t, uint8_t* out, size_t outStride, float* outGpuMs) {
    if (!prev || !curr || !out || w == 0 || h == 0 || w > 8192 || h > 8192) return FG_ERR_INVALID_ARG;
    if (prevStride < (size_t)w * 4 || currStride < (size_t)w * 4 || outStride < (size_t)w * 4) return FG_ERR_INVALID_ARG;
    FgStatus st = ensure_frame_resources(e, w, h);
    if (st != FG_OK) return st;

    FgMode mode;
    float sharpen;
    { std::lock_guard<std::mutex> lk(e->mtx); mode = e->cfg.mode; sharpen = e->cfg.sharpness; }
    t = std::max(0.0f, std::min(1.0f, t));

    auto t0 = std::chrono::steady_clock::now();
    if ((st = cmd_begin(e)) != FG_OK) return st;
    {
        // Both uploads are recorded before submit, so they must live at distinct
        // staging offsets in the same persistently-mapped upload buffer.
        VkDeviceSize prevBytes = (VkDeviceSize)prevStride * h;
        VkDeviceSize currOff = (prevBytes + 511) & ~(VkDeviceSize)511;
        VkDeviceSize currBytes = (VkDeviceSize)currStride * h;
        if ((st = ensure_host_buffer(e, e->uploadBuf, e->uploadCapacity, currOff + currBytes,
                                     VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) != FG_OK) return st;
        if ((st = upload_image(e, e->cmd, e->ring[0], prev, prevStride, 0)) != FG_OK) return st;
        if ((st = upload_image(e, e->cmd, e->ring[1], curr, currStride, currOff)) != FG_OK) return st;
    }
    e->curIdx = 1;
    e->ringPrimed = true;
    e->flowValid = false;

    compute_luma(e, e->cmd, e->ring[0], e->luma[0]);
    compute_luma(e, e->cmd, e->ring[1], e->luma[1]);
    barrier_all(e->cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    compute_flow(e, e->cmd);
    barrier_all(e->cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    int block = (mode == FG_MODE_BLEND_2X) ? 0 : FG_BLOCK;
    if (block == 0) sharpen = 0.0f;
    compute_warp(e, e->cmd, t, sharpen, block, e->interp);
    if ((st = readback_image(e, e->cmd, e->interp, out, outStride)) != FG_OK) return st;
    if ((st = cmd_submit_wait(e)) != FG_OK) return st;

    void* mapped = nullptr;
    VkDeviceSize bytes = (VkDeviceSize)outStride * h;
    if (vkMapMemory(e->device, e->readbackBuf.memory, 0, bytes, 0, &mapped) != VK_SUCCESS) return FG_ERR_OUT_OF_MEMORY;
    for (uint32_t y = 0; y < h; ++y) memcpy(out + (size_t)y * outStride, (const uint8_t*)mapped + (size_t)y * outStride, (size_t)w * 4);
    vkUnmapMemory(e->device, e->readbackBuf.memory);

    {
        auto t1 = std::chrono::steady_clock::now();
        float total_ms = std::chrono::duration<float, std::milli>(t1 - t0).count();
        if (outGpuMs) *outGpuMs = total_ms;
        // Offline path accumulates into metrics (cleared via fg_engine_reset_metrics);
        // the live render_tick path overwrites these per-frame fields instead.
        // Per-pass flow/warp split is unavailable here (single submit), so flow/warp
        // stay 0 and bench tools fall back to total/frames.
        e->metrics.total_fg_gpu_ms += total_ms;
        e->metrics.frames_ingested += 2;
        e->metrics.frames_presented_interp++;
        e->metrics.last_vulkan_result = e->lastVk;
        e->metrics.state = FG_STATE_ACTIVE;
    }
    return FG_OK;
}

#ifdef __ANDROID__

struct FgAhbImport {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
};

FgStatus import_ahb(FgEngine* e, AHardwareBuffer* buf, uint32_t* w, uint32_t* h, FgAhbImport* out) {
#ifdef VK_ANDROID_external_memory_android_hardware_buffer
    if (!e->pfnGetAhbProps) return FG_ERR_UNSUPPORTED_FORMAT;
    VkAndroidHardwareBufferFormatPropertiesANDROID fp{VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID};
    VkAndroidHardwareBufferPropertiesANDROID props{VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID};
    props.pNext = &fp;
    e->pfnGetAhbProps(e->device, buf, &props);
    if (fp.format == VK_FORMAT_UNDEFINED) return FG_ERR_UNSUPPORTED_FORMAT;
    if (fp.format != VK_FORMAT_R8G8B8A8_UNORM && fp.format != VK_FORMAT_R8G8B8A8_SRGB) return FG_ERR_UNSUPPORTED_FORMAT;

    AHardwareBuffer_Desc desc{};
    AHardwareBuffer_describe(buf, &desc);
    VkExternalMemoryImageCreateInfo emi{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
    emi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.pNext = &emi;
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = fp.format;
    ci.extent = {desc.width, desc.height, 1};
    ci.mipLevels = 1; ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImage img = VK_NULL_HANDLE;
    VkResult r = vkCreateImage(e->device, &ci, nullptr, &img);
    if (r != VK_SUCCESS) { e->set_vk(r); return FG_ERR_UNSUPPORTED_FORMAT; }
    uint32_t typeIdx = 0;
    FgStatus st = find_mem_type(e, props.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &typeIdx);
    if (st != FG_OK) st = find_mem_type(e, props.memoryTypeBits, 0, &typeIdx);
    if (st != FG_OK) { vkDestroyImage(e->device, img, nullptr); return st; }
    VkMemoryDedicatedAllocateInfo ded{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    ded.image = img;
    VkImportAndroidHardwareBufferInfoANDROID imp{VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID};
    imp.pNext = &ded;
    imp.buffer = buf;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.pNext = &imp;
    ai.allocationSize = props.allocationSize;
    ai.memoryTypeIndex = typeIdx;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    r = vkAllocateMemory(e->device, &ai, nullptr, &mem);
    if (r != VK_SUCCESS) { vkDestroyImage(e->device, img, nullptr); e->set_vk(r); return FG_ERR_UNSUPPORTED_FORMAT; }
    vkBindImageMemory(e->device, img, mem, 0);
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = img; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = fp.format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageView view = VK_NULL_HANDLE;
    r = vkCreateImageView(e->device, &vi, nullptr, &view);
    if (r != VK_SUCCESS) { vkFreeMemory(e->device, mem, nullptr); vkDestroyImage(e->device, img, nullptr); e->set_vk(r); return FG_ERR_INTERNAL; }
    *w = desc.width; *h = desc.height;
    out->image = img; out->memory = mem; out->view = view;
    return FG_OK;
#else
    return FG_ERR_UNSUPPORTED_FORMAT;
#endif
}

bool ahb_cpu_copy(AHardwareBuffer* buf, uint32_t w, uint32_t h, uint32_t strideBytes, std::vector<uint8_t>& out) {
    void* data = nullptr;
    if (AHardwareBuffer_lock(buf, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, nullptr, &data) != 0 || !data) return false;
    out.resize((size_t)w * 4 * h);
    for (uint32_t y = 0; y < h; ++y) {
        memcpy(out.data() + (size_t)y * w * 4, (const uint8_t*)data + (size_t)y * strideBytes, (size_t)w * 4);
    }
    AHardwareBuffer_unlock(buf, nullptr);
    return true;
}

FgStatus ingest_ahb_impl(FgEngine* e, AHardwareBuffer* buf, const FgFrameMeta* meta, int acquireFd, int* releaseFd) {
    if (releaseFd) *releaseFd = -1;
    if (!buf) { if (acquireFd >= 0) ::close(acquireFd); return FG_ERR_INVALID_ARG; }
    AHardwareBuffer_Desc desc{};
    AHardwareBuffer_describe(buf, &desc);
    // v0.1: buffers are display-oriented (rotation handled upstream).
    uint32_t w = desc.width, h = desc.height;
    FgStatus st = ensure_frame_resources(e, w, h);
    if (st != FG_OK) { if (acquireFd >= 0) ::close(acquireFd); return st; }

    int newIdx = e->ringPrimed ? (e->curIdx ^ 1) : 0;
    bool ok = false;
    FgAhbImport imp;
    uint32_t aw = 0, ah = 0;
    if (import_ahb(e, buf, &aw, &ah, &imp) == FG_OK && aw == w && ah == h) {
        if (cmd_begin(e) == FG_OK) {
            transition_image(e->cmd, imp.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                             0, VK_ACCESS_SHADER_READ_BIT,
                             VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
            VkDescriptorSet s0 = alloc_set(e, e->dsl0);
            update_ds0(e, s0, imp.view, e->dummyStorage.view, e->dummyStorage.view, e->dummyStorage.view, e->samplerLinear);
            VkDescriptorSet s1 = alloc_set(e, e->dsl1);
            update_ds1(e, s1, e->ring[newIdx].view);
            FgPushCopy pc{};
            pc.m[0] = (float)w / (float)w; pc.m[1] = 0; pc.m[2] = 0; pc.m[3] = (float)h / (float)h;
            pc.srcSize[0] = (float)w; pc.srcSize[1] = (float)h;
            pc.dstSize[0] = (float)w; pc.dstSize[1] = (float)h;
            dispatch_cs(e, e->cmd, e->pipeCopy, s0, s1, &pc, sizeof(pc), ceil_div(w, 8), ceil_div(h, 8));
            barrier_all(e->cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
            ok = (cmd_submit_wait(e) == FG_OK);
        }
        vkDestroyImageView(e->device, imp.view, nullptr);
        vkDestroyImage(e->device, imp.image, nullptr);
        vkFreeMemory(e->device, imp.memory, nullptr);
    }
    if (!ok) {
        std::vector<uint8_t> tmp;
        if (ahb_cpu_copy(buf, w, h, desc.stride * 4, tmp)) {
            if (cmd_begin(e) == FG_OK) {
                if (upload_image(e, e->cmd, e->ring[newIdx], tmp.data(), (size_t)w * 4) == FG_OK)
                    ok = (cmd_submit_wait(e) == FG_OK);
            }
        }
    }
    if (acquireFd >= 0) ::close(acquireFd);
    if (ok) {
        e->curIdx = newIdx;
        e->ringPrimed = true;
        e->flowValid = false;
        std::lock_guard<std::mutex> lk(e->mtx);
        e->metrics.frames_ingested++;
        int64_t ts = meta ? meta->timestamp_ns : 0;
        if (ts > 0 && e->lastTimestampNs > 0 && ts > e->lastTimestampNs) {
            float ms = (float)(ts - e->lastTimestampNs) / 1e6f;
            e->emaFrameMs = e->emaFrameMs <= 0 ? ms : e->emaFrameMs * 0.9f + ms * 0.1f;
            e->metrics.ema_input_frame_ms = e->emaFrameMs;
        }
        e->lastTimestampNs = ts;
        if (e->state == FG_STATE_IDLE) e->state = FG_STATE_ACTIVE;
        return FG_OK;
    }
    return FG_ERR_UNSUPPORTED_FORMAT;
}

void destroy_present(FgEngine* e) {
    if (e->device == VK_NULL_HANDLE) return;
    vkDeviceWaitIdle(e->device);
    for (uint32_t i = 0; i < e->scCount; ++i) if (e->scFbs[i]) vkDestroyFramebuffer(e->device, e->scFbs[i], nullptr);
    for (uint32_t i = 0; i < e->scCount; ++i) e->scFbs[i] = VK_NULL_HANDLE;
    for (auto v : e->scViews) if (v) vkDestroyImageView(e->device, v, nullptr);
    e->scViews.clear();
    e->scImages.clear();
    e->scCount = 0;
    if (e->presentPipe) { vkDestroyPipeline(e->device, e->presentPipe, nullptr); e->presentPipe = VK_NULL_HANDLE; }
    if (e->presentLayout) { vkDestroyPipelineLayout(e->device, e->presentLayout, nullptr); e->presentLayout = VK_NULL_HANDLE; }
    if (e->renderPass) { vkDestroyRenderPass(e->device, e->renderPass, nullptr); e->renderPass = VK_NULL_HANDLE; }
    if (e->swapchain) { vkDestroySwapchainKHR(e->device, e->swapchain, nullptr); e->swapchain = VK_NULL_HANDLE; }
    if (e->surface) { vkDestroySurfaceKHR(e->instance, e->surface, nullptr); e->surface = VK_NULL_HANDLE; }
}

FgStatus create_present(FgEngine* e, ANativeWindow* window, uint32_t w, uint32_t h) {
    destroy_present(e);
    if (!window || w == 0 || h == 0) return FG_OK;
    VkAndroidSurfaceCreateInfoKHR sci{VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR};
    sci.window = window;
    VkResult r = vkCreateAndroidSurfaceKHR(e->instance, &sci, nullptr, &e->surface);
    if (r != VK_SUCCESS) { e->set_vk(r); return FG_ERR_SURFACE_LOST; }

    VkSurfaceCapabilitiesKHR caps{};
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(e->phys, e->surface, &caps);
    uint32_t fc = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(e->phys, e->surface, &fc, nullptr);
    if (fc == 0) return FG_ERR_SURFACE_LOST;
    std::vector<VkSurfaceFormatKHR> fmts(fc);
    vkGetPhysicalDeviceSurfaceFormatsKHR(e->phys, e->surface, &fc, fmts.data());
    VkSurfaceFormatKHR pick = fmts[0];
    for (auto& f : fmts) {
        if (f.format == VK_FORMAT_R8G8B8A8_UNORM || f.format == VK_FORMAT_B8G8R8A8_UNORM) { pick = f; break; }
    }
    for (auto& f : fmts) {
        if (f.format == VK_FORMAT_R8G8B8A8_UNORM) { pick = f; break; }
    }
    e->scFormat = pick.format;
    VkExtent2D ext{w, h};
    if (caps.currentExtent.width != 0xFFFFFFFFu && caps.currentExtent.width > 0) ext = caps.currentExtent;
    ext.width = std::max(caps.minImageExtent.width, std::min(caps.maxImageExtent.width, ext.width));
    ext.height = std::max(caps.minImageExtent.height, std::min(caps.maxImageExtent.height, ext.height));
    VkSwapchainCreateInfoKHR swci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    swci.surface = e->surface;
    swci.minImageCount = std::min(caps.maxImageCount ? caps.maxImageCount : (caps.minImageCount + 1), caps.minImageCount + 1);
    swci.imageFormat = pick.format;
    swci.imageColorSpace = pick.colorSpace;
    swci.imageExtent = ext;
    swci.imageArrayLayers = 1;
    swci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    swci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    swci.preTransform = caps.currentTransform;
    swci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    swci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    swci.clipped = VK_TRUE;
    r = vkCreateSwapchainKHR(e->device, &swci, nullptr, &e->swapchain);
    if (r != VK_SUCCESS) { e->set_vk(r); return FG_ERR_SURFACE_LOST; }
    uint32_t cnt = 0;
    vkGetSwapchainImagesKHR(e->device, e->swapchain, &cnt, nullptr);
    cnt = std::min(cnt, 8u);
    e->scImages.resize(cnt);
    vkGetSwapchainImagesKHR(e->device, e->swapchain, &cnt, e->scImages.data());
    e->scCount = cnt;
    e->scViews.resize(cnt, VK_NULL_HANDLE);
    for (uint32_t i = 0; i < cnt; ++i) {
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = e->scImages[i];
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = pick.format;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCreateImageView(e->device, &vi, nullptr, &e->scViews[i]);
    }
    e->outW = ext.width; e->outH = ext.height;
    VkAttachmentDescription att{};
    att.format = pick.format;
    att.samples = VK_SAMPLE_COUNT_1_BIT;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    att.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    VkAttachmentReference colorRef{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &colorRef;
    VkSubpassDependency dep{};
    dep.srcSubpass = VK_SUBPASS_EXTERNAL;
    dep.dstSubpass = 0;
    dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    VkRenderPassCreateInfo rpci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rpci.attachmentCount = 1; rpci.pAttachments = &att;
    rpci.subpassCount = 1; rpci.pSubpasses = &sub;
    rpci.dependencyCount = 1; rpci.pDependencies = &dep;
    if (vkCreateRenderPass(e->device, &rpci, nullptr, &e->renderPass) != VK_SUCCESS) return FG_ERR_INTERNAL;
    for (uint32_t i = 0; i < cnt; ++i) {
        VkFramebufferCreateInfo fb{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fb.renderPass = e->renderPass;
        fb.attachmentCount = 1;
        fb.pAttachments = &e->scViews[i];
        fb.width = ext.width; fb.height = ext.height; fb.layers = 1;
        vkCreateFramebuffer(e->device, &fb, nullptr, &e->scFbs[i]);
    }
    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &e->dsl0;
    if (vkCreatePipelineLayout(e->device, &pli, nullptr, &e->presentLayout) != VK_SUCCESS) return FG_ERR_INTERNAL;

    VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo smv{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smv.codeSize = fg_shader_present_vert_size; smv.pCode = fg_shader_present_vert;
    if (vkCreateShaderModule(e->device, &smv, nullptr, &vs) != VK_SUCCESS) return FG_ERR_INTERNAL;
    VkShaderModuleCreateInfo smf{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smf.codeSize = fg_shader_present_frag_size; smf.pCode = fg_shader_present_frag;
    if (vkCreateShaderModule(e->device, &smf, nullptr, &fs) != VK_SUCCESS) { vkDestroyShaderModule(e->device, vs, nullptr); return FG_ERR_INTERNAL; }

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT; stages[0].module = vs; stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; stages[1].module = fs; stages[1].pName = "main";
    VkBool32 swapRB = (pick.format == VK_FORMAT_B8G8R8A8_UNORM || pick.format == VK_FORMAT_B8G8R8A8_SRGB) ? VK_TRUE : VK_FALSE;
    VkSpecializationMapEntry specEntry{0, 0, sizeof(VkBool32)};
    VkSpecializationInfo specInfo{1, &specEntry, sizeof(VkBool32), &swapRB};
    stages[1].pSpecializationInfo = &specInfo;
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkViewport vp{0.0f, 0.0f, (float)ext.width, (float)ext.height, 0.0f, 1.0f};
    VkRect2D sc{{0, 0}, ext};
    VkPipelineViewportStateCreateInfo vps{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vps.viewportCount = 1; vps.pViewports = &vp; vps.scissorCount = 1; vps.pScissors = &sc;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE; rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState cba{};
    cba.colorWriteMask = 0xF;
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = 1; cb.pAttachments = &cba;
    VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gp.stageCount = 2; gp.pStages = stages;
    gp.pVertexInputState = &vi; gp.pInputAssemblyState = &ia;
    gp.pViewportState = &vps; gp.pRasterizationState = &rs;
    gp.pMultisampleState = &ms; gp.pColorBlendState = &cb;
    gp.layout = e->presentLayout; gp.renderPass = e->renderPass; gp.subpass = 0;
    VkResult pr = vkCreateGraphicsPipelines(e->device, VK_NULL_HANDLE, 1, &gp, nullptr, &e->presentPipe);
    vkDestroyShaderModule(e->device, vs, nullptr);
    vkDestroyShaderModule(e->device, fs, nullptr);
    if (pr != VK_SUCCESS) { e->set_vk(pr); return FG_ERR_INTERNAL; }
    if (!e->semAcquire) {
        VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        vkCreateSemaphore(e->device, &si, nullptr, &e->semAcquire);
        vkCreateSemaphore(e->device, &si, nullptr, &e->semRender);
    }
    return FG_OK;
}

FgStatus present_view(FgEngine* e, VkImageView srcView) {
    if (!e->swapchain) return FG_SKIPPED_NO_SURFACE;
    uint32_t idx = 0;
    VkResult r = vkAcquireNextImageKHR(e->device, e->swapchain, UINT64_MAX, e->semAcquire, VK_NULL_HANDLE, &idx);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) return FG_ERR_SURFACE_LOST;
    if (r != VK_SUCCESS) { e->set_vk(r); return FG_ERR_SURFACE_LOST; }
    FgStatus st = cmd_begin(e);
    if (st != FG_OK) return st;
    VkClearValue clear{};
    clear.color.float32[3] = 1.0f;
    VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rbi.renderPass = e->renderPass;
    rbi.framebuffer = e->scFbs[idx];
    rbi.renderArea = {{0, 0}, {e->outW, e->outH}};
    rbi.clearValueCount = 1;
    rbi.pClearValues = &clear;
    vkCmdBeginRenderPass(e->cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(e->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, e->presentPipe);
    VkDescriptorSet s0 = alloc_set(e, e->dsl0);
    update_ds0(e, s0, srcView, e->dummyStorage.view, e->dummyStorage.view, e->dummyStorage.view, e->samplerLinear);
    vkCmdBindDescriptorSets(e->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, e->presentLayout, 0, 1, &s0, 0, nullptr);
    vkCmdDraw(e->cmd, 3, 1, 0, 0);
    vkCmdEndRenderPass(e->cmd);
    vkEndCommandBuffer(e->cmd);

    VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &e->semAcquire;
    si.pWaitDstStageMask = &waitStage;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &e->cmd;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &e->semRender;
    r = vkQueueSubmit(e->queue, 1, &si, VK_NULL_HANDLE);
    if (r != VK_SUCCESS) { e->set_vk(r); return FG_ERR_INTERNAL; }
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &e->semRender;
    pi.swapchainCount = 1;
    pi.pSwapchains = &e->swapchain;
    pi.pImageIndices = &idx;
    r = vkQueuePresentKHR(e->queue, &pi);
    vkQueueWaitIdle(e->queue);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) return FG_ERR_SURFACE_LOST;
    if (r != VK_SUCCESS) { e->set_vk(r); return FG_ERR_INTERNAL; }
    return FG_OK;
}

FgStatus tick_impl(FgEngine* e, float interp_t, uint8_t is_interp) {
    if (!e->swapchain) return FG_SKIPPED_NO_SURFACE;
    if (!e->ringPrimed || !e->ring[0].image) return FG_SKIPPED_NO_SURFACE;
    FgEngineConfig cfg;
    FgThermalLevel th;
    {
        std::lock_guard<std::mutex> lk(e->mtx);
        cfg = e->cfg;
        th = e->thermal;
    }
    bool thermalBypass = cfg.enable_auto_bypass && th >= FG_THERMAL_SEVERE;
    if (thermalBypass) th = FG_THERMAL_MODERATE;
    bool passthrough = cfg.mode == FG_MODE_PASSTHROUGH || !is_interp || th >= FG_THERMAL_CRITICAL;
    int prev = e->curIdx ^ 1;

    if (passthrough) {
        FgStatus st = present_view(e, e->ring[e->curIdx].view);
        std::lock_guard<std::mutex> lk(e->mtx);
        if (st == FG_OK) { e->metrics.frames_presented_real++; e->state = FG_STATE_BYPASSED; }
        else e->metrics.frames_bypassed++;
        e->metrics.last_vulkan_result = e->lastVk;
        return st;
    }

    if (cfg.mode == FG_MODE_FLOW_2X && !e->flowValid) {
        auto t0 = std::chrono::steady_clock::now();
        FgStatus st = cmd_begin(e);
        if (st != FG_OK) return st;
        compute_luma(e, e->cmd, e->ring[prev], e->luma[prev]);
        compute_luma(e, e->cmd, e->ring[e->curIdx], e->luma[e->curIdx]);
        barrier_all(e->cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
        compute_flow(e, e->cmd);
        barrier_all(e->cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
        st = cmd_submit_wait(e);
        if (st != FG_OK) return st;
        e->flowValid = true;
        auto t1 = std::chrono::steady_clock::now();
        std::lock_guard<std::mutex> lk(e->mtx);
        e->metrics.flow_gpu_ms = std::chrono::duration<float, std::milli>(t1 - t0).count();
    }
    float t = std::max(0.0f, std::min(1.0f, interp_t));
    int block = cfg.mode == FG_MODE_BLEND_2X ? 0 : FG_BLOCK;
    auto w0 = std::chrono::steady_clock::now();
    FgStatus st = cmd_begin(e);
    if (st != FG_OK) return st;
    float warpSharpen = block == 0 ? 0.0f : cfg.sharpness;
    compute_warp(e, e->cmd, t, warpSharpen, block, e->interp);
    barrier_all(e->cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    st = cmd_submit_wait(e);
    if (st != FG_OK) return st;
    auto w1 = std::chrono::steady_clock::now();
    st = present_view(e, e->interp.view);
    {
        std::lock_guard<std::mutex> lk(e->mtx);
        e->metrics.warp_gpu_ms = std::chrono::duration<float, std::milli>(w1 - w0).count();
        e->metrics.total_fg_gpu_ms = e->metrics.flow_gpu_ms + e->metrics.warp_gpu_ms;
        e->metrics.effective_flow_scale = cfg.mode == FG_MODE_FLOW_2X ? 1.0f : 0.0f;
        if (st == FG_OK) { e->metrics.frames_presented_interp++; e->state = FG_STATE_ACTIVE; }
        e->metrics.last_vulkan_result = e->lastVk;
    }
    return st;
}

#endif // __ANDROID__

} // namespace

void FgEngine::set_vk(VkResult r) { lastVk = r; }

void FgEngine::destroy_all() {
    if (device == VK_NULL_HANDLE) {
        if (instance) vkDestroyInstance(instance, nullptr);
        instance = VK_NULL_HANDLE;
        return;
    }
    vkDeviceWaitIdle(device);
#ifdef __ANDROID__
    destroy_present(this);
    if (staging.buffer) destroy_buffer_dev(this, staging);
    if (semAcquire) { vkDestroySemaphore(device, semAcquire, nullptr); semAcquire = VK_NULL_HANDLE; }
    if (semRender) { vkDestroySemaphore(device, semRender, nullptr); semRender = VK_NULL_HANDLE; }
#endif
    for (int i = 0; i < 2; ++i) { destroy_image_dev(this, ring[i]); destroy_image_dev(this, luma[i]); }
    destroy_image_dev(this, interp);
    destroy_image_dev(this, flow);
    destroy_image_dev(this, dummyStorage);
    if (uploadBuf.buffer) destroy_buffer_dev(this, uploadBuf);
    if (readbackBuf.buffer) destroy_buffer_dev(this, readbackBuf);
    auto killChain = [&](FgCompPipe& p) {
        if (p.pipe) vkDestroyPipeline(device, p.pipe, nullptr);
        if (p.layout) vkDestroyPipelineLayout(device, p.layout, nullptr);
        p = FgCompPipe{};
    };
    killChain(pipeCopy); killChain(pipeLuma); killChain(pipeFlow); killChain(pipeWarp);
    if (descPool) vkDestroyDescriptorPool(device, descPool, nullptr);
    if (dsl0) vkDestroyDescriptorSetLayout(device, dsl0, nullptr);
    if (dsl1) vkDestroyDescriptorSetLayout(device, dsl1, nullptr);
    if (samplerLinear) vkDestroySampler(device, samplerLinear, nullptr);
    if (samplerNearest) vkDestroySampler(device, samplerNearest, nullptr);
    if (fence) vkDestroyFence(device, fence, nullptr);
    if (cmdPool) vkDestroyCommandPool(device, cmdPool, nullptr);
    vkDestroyDevice(device, nullptr);
    device = VK_NULL_HANDLE;
    vkDestroyInstance(instance, nullptr);
    instance = VK_NULL_HANDLE;
}

FG_API FgStatus fg_engine_create(const FgEngineCreateInfo* info, FgEngine** out_engine) {
    if (!info || !out_engine || info->api_version != FG_ENGINE_API_VERSION) return FG_ERR_INVALID_ARG;
    *out_engine = nullptr;
    FgEngine* e = new (std::nothrow) FgEngine();
    if (!e) return FG_ERR_OUT_OF_MEMORY;
    FgEngineConfig def{};
    fg_engine_default_config(&def);
    e->cfg = def;
    FgStatus st = init_vulkan_core(e);
    if (st == FG_OK) st = init_device(e);
    if (st == FG_OK) st = init_pools(e);
    if (st == FG_OK) st = init_descriptors_and_pipelines(e);
    if (st != FG_OK) {
        e->destroy_all();
        delete e;
        return st;
    }
    e->metrics.state = FG_STATE_IDLE;
    *out_engine = e;
    return FG_OK;
}

FG_API void fg_engine_destroy(FgEngine* engine) {
    if (!engine) return;
    delete engine;
}

FG_API void fg_engine_default_config(FgEngineConfig* c) {
    if (!c) return;
    memset(c, 0, sizeof(*c));
    c->mode = FG_MODE_FLOW_2X;
    c->flow_scale = 0.5f;
    c->sharpness = 0.0f;
    c->scene_cut_threshold = 0.35f;
    c->static_confidence_bias = 0.5f;
    c->black_frame_luma_threshold = 0.01f;
    c->target_output_hz = 60;
    c->protected_rect_count = 0;
    c->enable_auto_bypass = 1;
}

FG_API FgStatus fg_engine_set_config(FgEngine* e, const FgEngineConfig* in) {
    if (!e || !in) return FG_ERR_INVALID_ARG;
    FgEngineConfig c = *in;
    if (c.mode != FG_MODE_PASSTHROUGH && c.mode != FG_MODE_BLEND_2X && c.mode != FG_MODE_FLOW_2X) c.mode = FG_MODE_FLOW_2X;
    c.flow_scale = std::max(0.25f, std::min(1.0f, c.flow_scale));
    c.sharpness = std::max(0.0f, std::min(1.0f, c.sharpness));
    c.scene_cut_threshold = std::max(0.05f, std::min(1.0f, c.scene_cut_threshold));
    c.static_confidence_bias = std::max(0.0f, std::min(1.0f, c.static_confidence_bias));
    c.black_frame_luma_threshold = std::max(0.0f, std::min(0.1f, c.black_frame_luma_threshold));
    if (c.protected_rect_count > FG_MAX_PROTECTED_RECTS) c.protected_rect_count = FG_MAX_PROTECTED_RECTS;
    std::lock_guard<std::mutex> lk(e->mtx);
    e->cfg = c;
    return FG_OK;
}

FG_API FgStatus fg_engine_set_thermal_level(FgEngine* e, FgThermalLevel level) {
    if (!e) return FG_ERR_INVALID_ARG;
    if (level < FG_THERMAL_NONE || level > FG_THERMAL_CRITICAL) return FG_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> lk(e->mtx);
    e->thermal = level;
    return FG_OK;
}

FG_API FgStatus fg_engine_get_metrics(const FgEngine* e, FgMetrics* out) {
    if (!e || !out) return FG_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> lk(e->mtx);
    *out = e->metrics;
    out->state = e->state;
    out->last_vulkan_result = e->lastVk;
    return FG_OK;
}

FG_API void fg_engine_reset_metrics(FgEngine* e) {
    if (!e) return;
    std::lock_guard<std::mutex> lk(e->mtx);
    FgMetrics m{};
    m.state = e->state;
    e->metrics = m;
}

FG_API FgStatus fg_engine_render_tick(FgEngine* e, int64_t vsync_time_ns, float interp_t, uint8_t is_interp_frame) {
    (void)vsync_time_ns;
    if (!e) return FG_ERR_INVALID_ARG;
#ifdef __ANDROID__
    return tick_impl(e, interp_t, is_interp_frame);
#else
    (void)interp_t; (void)is_interp_frame;
    return FG_ERR_NOT_INITIALIZED;
#endif
}

FG_API FgStatus fg_engine_offline_interp_rgba8(FgEngine* e, const uint8_t* prev_rgba8, size_t prev_stride_bytes,
                                               const uint8_t* curr_rgba8, size_t curr_stride_bytes,
                                               uint32_t width, uint32_t height, float interp_t,
                                               uint8_t* out_rgba8, size_t out_stride_bytes) {
    if (!e) return FG_ERR_INVALID_ARG;
    return offline_interp_impl(e, prev_rgba8, prev_stride_bytes, curr_rgba8, curr_stride_bytes,
                               width, height, interp_t, out_rgba8, out_stride_bytes, nullptr);
}

FG_API const char* fg_status_to_string(FgStatus s) {
    switch (s) {
        case FG_OK: return "OK";
        case FG_SKIPPED_NO_SURFACE: return "SKIPPED_NO_SURFACE";
        case FG_SKIPPED_BYPASSED: return "SKIPPED_BYPASSED";
        case FG_SKIPPED_BLACK_FRAME: return "SKIPPED_BLACK_FRAME";
        case FG_ERR_INVALID_ARG: return "ERR_INVALID_ARG";
        case FG_ERR_NOT_INITIALIZED: return "ERR_NOT_INITIALIZED";
        case FG_ERR_NO_VULKAN: return "ERR_NO_VULKAN";
        case FG_ERR_UNSUPPORTED_FORMAT: return "ERR_UNSUPPORTED_FORMAT";
        case FG_ERR_OUT_OF_MEMORY: return "ERR_OUT_OF_MEMORY";
        case FG_ERR_SURFACE_LOST: return "ERR_SURFACE_LOST";
        case FG_ERR_DEVICE_LOST: return "ERR_DEVICE_LOST";
        case FG_ERR_INTERNAL: return "ERR_INTERNAL";
    }
    return "UNKNOWN";
}

#ifdef __ANDROID__
FG_API FgStatus fg_engine_set_output_window(FgEngine* e, ANativeWindow* window, uint32_t width, uint32_t height) {
    if (!e) return FG_ERR_INVALID_ARG;
    FgStatus st = create_present(e, window, width, height);
    if (st == FG_OK && e->surface) e->swapDirty = false;
    return st;
}

FG_API FgStatus fg_engine_ingest_ahb(FgEngine* e, AHardwareBuffer* buffer, const FgFrameMeta* meta,
                                     int acquire_fence_fd, int* out_release_fence_fd) {
    if (out_release_fence_fd) *out_release_fence_fd = -1;
    if (!e || !buffer) {
        if (acquire_fence_fd >= 0) ::close(acquire_fence_fd);
        return FG_ERR_INVALID_ARG;
    }
    return ingest_ahb_impl(e, buffer, meta, acquire_fence_fd, out_release_fence_fd);
}
#endif // __ANDROID__

//@@END@@
