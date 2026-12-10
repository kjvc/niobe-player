#include "niobe_vulkan_engine.h"
#include "niobe_shaders_spv.h"

#include <android/log.h>
#include <algorithm>
#include <chrono>
#include <cstring>

#define TAG "NiobeVulkan"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

namespace niobe {

namespace {

int64_t nowNanos() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

bool isYcbcrStandardFormat(VkFormat f) {
    return f >= VK_FORMAT_G8B8G8R8_422_UNORM && f <= VK_FORMAT_G16_B16_R16_3PLANE_444_UNORM;
}

bool hasExtension(const std::vector<VkExtensionProperties>& exts, const char* name) {
    for (const auto& e : exts) {
        if (std::strcmp(e.extensionName, name) == 0) return true;
    }
    return false;
}

} // namespace

NiobeVulkanEngine::~NiobeVulkanEngine() {
    destroySurface();
    if (device_ != VK_NULL_HANDLE) {
        vkDeviceWaitIdle(device_);
        if (inFlightFence_) vkDestroyFence(device_, inFlightFence_, nullptr);
        if (imageAvailableSem_) vkDestroySemaphore(device_, imageAvailableSem_, nullptr);
        if (renderFinishedSem_) vkDestroySemaphore(device_, renderFinishedSem_, nullptr);
        if (cmdPool_) vkDestroyCommandPool(device_, cmdPool_, nullptr);
        vkDestroyDevice(device_, nullptr);
        device_ = VK_NULL_HANDLE;
    }
    if (instance_ != VK_NULL_HANDLE) {
        vkDestroyInstance(instance_, nullptr);
        instance_ = VK_NULL_HANDLE;
    }
}

bool NiobeVulkanEngine::createInstanceAndDevice() {
    if (device_ != VK_NULL_HANDLE) return true;

    VkApplicationInfo appInfo{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    appInfo.pApplicationName = "NiobePlayer";
    appInfo.applicationVersion = VK_MAKE_VERSION(0, 1, 0);
    appInfo.pEngineName = "NiobeZeroCopyEngine";
    appInfo.engineVersion = VK_MAKE_VERSION(0, 1, 0);
    appInfo.apiVersion = VK_API_VERSION_1_1;

    const char* instExts[] = {
        VK_KHR_SURFACE_EXTENSION_NAME,
        VK_KHR_ANDROID_SURFACE_EXTENSION_NAME
    };

    VkInstanceCreateInfo instInfo{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    instInfo.pApplicationInfo = &appInfo;
    instInfo.enabledExtensionCount = 2;
    instInfo.ppEnabledExtensionNames = instExts;

    if (vkCreateInstance(&instInfo, nullptr, &instance_) != VK_SUCCESS) {
        LOGE("vkCreateInstance failed");
        return false;
    }

    uint32_t gpuCount = 0;
    vkEnumeratePhysicalDevices(instance_, &gpuCount, nullptr);
    if (gpuCount == 0) {
        LOGE("No Vulkan GPU found");
        return false;
    }
    std::vector<VkPhysicalDevice> gpus(gpuCount);
    vkEnumeratePhysicalDevices(instance_, &gpuCount, gpus.data());
    physDev_ = gpus[0];

    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(physDev_, &props);
    telemetry_.gpuName = props.deviceName;
    telemetry_.apiVersionMajor = VK_API_VERSION_MAJOR(props.apiVersion);
    telemetry_.apiVersionMinor = VK_API_VERSION_MINOR(props.apiVersion);
    telemetry_.apiVersionPatch = VK_API_VERSION_PATCH(props.apiVersion);
    LOGI("GPU locked: %s (Vulkan %u.%u.%u)",
         props.deviceName,
         telemetry_.apiVersionMajor,
         telemetry_.apiVersionMinor,
         telemetry_.apiVersionPatch);

    // Find graphics queue family
    uint32_t qCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physDev_, &qCount, nullptr);
    std::vector<VkQueueFamilyProperties> qProps(qCount);
    vkGetPhysicalDeviceQueueFamilyProperties(physDev_, &qCount, qProps.data());
    graphicsQueueFamily_ = 0;
    for (uint32_t i = 0; i < qCount; ++i) {
        if (qProps[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
            graphicsQueueFamily_ = i;
            break;
        }
    }

    // Query supported device extensions
    uint32_t extCount = 0;
    vkEnumerateDeviceExtensionProperties(physDev_, nullptr, &extCount, nullptr);
    std::vector<VkExtensionProperties> availExts(extCount);
    vkEnumerateDeviceExtensionProperties(physDev_, nullptr, &extCount, availExts.data());

    std::vector<const char*> devExts;
    devExts.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    if (hasExtension(availExts, VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME)) {
        devExts.push_back(VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME);
    } else {
        LOGE("Missing VK_ANDROID_external_memory_android_hardware_buffer!");
        return false;
    }
    if (hasExtension(availExts, VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME)) {
        devExts.push_back(VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME);
    }
    if (hasExtension(availExts, VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME)) {
        devExts.push_back(VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME);
    }
    if (hasExtension(availExts, VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME)) {
        devExts.push_back(VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME);
    }
    if (hasExtension(availExts, VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME)) {
        devExts.push_back(VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME);
    }
    if (hasExtension(availExts, VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME)) {
        devExts.push_back(VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME);
    }
    if (hasExtension(availExts, VK_KHR_BIND_MEMORY_2_EXTENSION_NAME)) {
        devExts.push_back(VK_KHR_BIND_MEMORY_2_EXTENSION_NAME);
    }

    VkPhysicalDeviceSamplerYcbcrConversionFeatures ycbcrFeat{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES
    };
    ycbcrFeat.samplerYcbcrConversion = VK_TRUE;

    float qPriority = 1.0f;
    VkDeviceQueueCreateInfo qInfo{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qInfo.queueFamilyIndex = graphicsQueueFamily_;
    qInfo.queueCount = 1;
    qInfo.pQueuePriorities = &qPriority;

    VkDeviceCreateInfo devInfo{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    devInfo.pNext = &ycbcrFeat;
    devInfo.queueCreateInfoCount = 1;
    devInfo.pQueueCreateInfos = &qInfo;
    devInfo.enabledExtensionCount = static_cast<uint32_t>(devExts.size());
    devInfo.ppEnabledExtensionNames = devExts.data();

    if (vkCreateDevice(physDev_, &devInfo, nullptr, &device_) != VK_SUCCESS) {
        LOGE("vkCreateDevice failed");
        return false;
    }

    vkGetDeviceQueue(device_, graphicsQueueFamily_, 0, &graphicsQueue_);
    fpGetAhbProps_ = reinterpret_cast<PFN_vkGetAndroidHardwareBufferPropertiesANDROID>(
        vkGetDeviceProcAddr(device_, "vkGetAndroidHardwareBufferPropertiesANDROID"));
    if (!fpGetAhbProps_) {
        LOGE("vkGetAndroidHardwareBufferPropertiesANDROID symbol unavailable");
        return false;
    }

    VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolInfo.queueFamilyIndex = graphicsQueueFamily_;
    if (vkCreateCommandPool(device_, &poolInfo, nullptr, &cmdPool_) != VK_SUCCESS) {
        LOGE("vkCreateCommandPool failed");
        return false;
    }

    VkCommandBufferAllocateInfo allocInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    allocInfo.commandPool = cmdPool_;
    allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocInfo.commandBufferCount = 1;
    vkAllocateCommandBuffers(device_, &allocInfo, &cmdBuf_);

    VkSemaphoreCreateInfo semInfo{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    vkCreateSemaphore(device_, &semInfo, nullptr, &imageAvailableSem_);
    vkCreateSemaphore(device_, &semInfo, nullptr, &renderFinishedSem_);

    VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    vkCreateFence(device_, &fenceInfo, nullptr, &inFlightFence_);

    return true;
}

bool NiobeVulkanEngine::initSurface(ANativeWindow* window) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!createInstanceAndDevice()) return false;

    destroySwapchain();
    if (surface_ != VK_NULL_HANDLE) {
        vkDestroySurfaceKHR(instance_, surface_, nullptr);
        surface_ = VK_NULL_HANDLE;
    }
    if (window_ != nullptr) {
        ANativeWindow_release(window_);
        window_ = nullptr;
    }

    window_ = window;
    ANativeWindow_acquire(window_);

    VkAndroidSurfaceCreateInfoKHR surfInfo{VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR};
    surfInfo.window = window_;
    if (vkCreateAndroidSurfaceKHR(instance_, &surfInfo, nullptr, &surface_) != VK_SUCCESS) {
        LOGE("vkCreateAndroidSurfaceKHR failed");
        return false;
    }

    int w = ANativeWindow_getWidth(window_);
    int h = ANativeWindow_getHeight(window_);
    return createSwapchain(w, h);
}

void NiobeVulkanEngine::resizeSurface(int width, int height) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (surface_ == VK_NULL_HANDLE || device_ == VK_NULL_HANDLE) return;
    if (width <= 0 || height <= 0) return;
    if (static_cast<uint32_t>(width) == swapchainExtent_.width &&
        static_cast<uint32_t>(height) == swapchainExtent_.height) {
        return;
    }
    destroySwapchain();
    createSwapchain(width, height);
}

bool NiobeVulkanEngine::createSwapchain(int width, int height) {
    vkDeviceWaitIdle(device_);

    VkSurfaceCapabilitiesKHR caps{};
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physDev_, surface_, &caps) != VK_SUCCESS) {
        LOGE("vkGetPhysicalDeviceSurfaceCapabilitiesKHR failed");
        return false;
    }

    uint32_t fmtCount = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(physDev_, surface_, &fmtCount, nullptr);
    std::vector<VkSurfaceFormatKHR> formats(fmtCount);
    vkGetPhysicalDeviceSurfaceFormatsKHR(physDev_, surface_, &fmtCount, formats.data());

    VkSurfaceFormatKHR chosen = formats[0];
    for (const auto& f : formats) {
        if (f.format == VK_FORMAT_R8G8B8A8_UNORM &&
            f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
            chosen = f;
            break;
        }
    }
    swapchainFormat_ = chosen.format;

    if (caps.currentExtent.width != 0xFFFFFFFF) {
        swapchainExtent_ = caps.currentExtent;
    } else {
        swapchainExtent_.width = std::clamp(static_cast<uint32_t>(width),
                                            caps.minImageExtent.width, caps.maxImageExtent.width);
        swapchainExtent_.height = std::clamp(static_cast<uint32_t>(height),
                                             caps.minImageExtent.height, caps.maxImageExtent.height);
    }

    uint32_t imgCount = std::max(caps.minImageCount, 3u);
    if (caps.maxImageCount > 0 && imgCount > caps.maxImageCount) {
        imgCount = caps.maxImageCount;
    }

    VkCompositeAlphaFlagBitsKHR alphaMode = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    if (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) {
        alphaMode = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    }

    VkSurfaceTransformFlagBitsKHR preTransform =
        (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)
            ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR
            : caps.currentTransform;

    VkSwapchainCreateInfoKHR scInfo{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    scInfo.surface = surface_;
    scInfo.minImageCount = imgCount;
    scInfo.imageFormat = chosen.format;
    scInfo.imageColorSpace = chosen.colorSpace;
    scInfo.imageExtent = swapchainExtent_;
    scInfo.imageArrayLayers = 1;
    scInfo.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    scInfo.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    scInfo.preTransform = preTransform;
    scInfo.compositeAlpha = alphaMode;
    scInfo.presentMode = VK_PRESENT_MODE_FIFO_KHR; // Locked VSync pacing on 60/80/120Hz AMOLED
    scInfo.clipped = VK_TRUE;

    if (vkCreateSwapchainKHR(device_, &scInfo, nullptr, &swapchain_) != VK_SUCCESS) {
        LOGE("vkCreateSwapchainKHR failed");
        return false;
    }

    uint32_t realCount = 0;
    vkGetSwapchainImagesKHR(device_, swapchain_, &realCount, nullptr);
    swapchainImages_.resize(realCount);
    vkGetSwapchainImagesKHR(device_, swapchain_, &realCount, swapchainImages_.data());

    // Render pass
    VkAttachmentDescription colorAtt{};
    colorAtt.format = swapchainFormat_;
    colorAtt.samples = VK_SAMPLE_COUNT_1_BIT;
    colorAtt.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    colorAtt.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    colorAtt.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    colorAtt.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    colorAtt.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    colorAtt.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

    VkAttachmentReference colorRef{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};

    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &colorRef;

    VkSubpassDependency dep{};
    dep.srcSubpass = VK_SUBPASS_EXTERNAL;
    dep.dstSubpass = 0;
    dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

    VkRenderPassCreateInfo rpInfo{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rpInfo.attachmentCount = 1;
    rpInfo.pAttachments = &colorAtt;
    rpInfo.subpassCount = 1;
    rpInfo.pSubpasses = &subpass;
    rpInfo.dependencyCount = 1;
    rpInfo.pDependencies = &dep;
    if (vkCreateRenderPass(device_, &rpInfo, nullptr, &renderPass_) != VK_SUCCESS) {
        LOGE("vkCreateRenderPass failed");
        return false;
    }

    swapchainViews_.resize(realCount);
    framebuffers_.resize(realCount);
    for (uint32_t i = 0; i < realCount; ++i) {
        VkImageViewCreateInfo ivInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        ivInfo.image = swapchainImages_[i];
        ivInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivInfo.format = swapchainFormat_;
        ivInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCreateImageView(device_, &ivInfo, nullptr, &swapchainViews_[i]);

        VkFramebufferCreateInfo fbInfo{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fbInfo.renderPass = renderPass_;
        fbInfo.attachmentCount = 1;
        fbInfo.pAttachments = &swapchainViews_[i];
        fbInfo.width = swapchainExtent_.width;
        fbInfo.height = swapchainExtent_.height;
        fbInfo.layers = 1;
        vkCreateFramebuffer(device_, &fbInfo, nullptr, &framebuffers_[i]);
    }

    telemetry_.surfaceWidth = swapchainExtent_.width;
    telemetry_.surfaceHeight = swapchainExtent_.height;

    // Force pipeline rebuild against new renderPass if format was already active
    destroyPipelineAndYcbcr();
    LOGI("Swapchain ready: %ux%u (%u images)", swapchainExtent_.width, swapchainExtent_.height, realCount);
    return true;
}

void NiobeVulkanEngine::destroySwapchain() {
    if (device_ == VK_NULL_HANDLE) return;
    vkDeviceWaitIdle(device_);
    destroyPipelineAndYcbcr();
    for (auto fb : framebuffers_) vkDestroyFramebuffer(device_, fb, nullptr);
    framebuffers_.clear();
    for (auto iv : swapchainViews_) vkDestroyImageView(device_, iv, nullptr);
    swapchainViews_.clear();
    swapchainImages_.clear();
    if (renderPass_) {
        vkDestroyRenderPass(device_, renderPass_, nullptr);
        renderPass_ = VK_NULL_HANDLE;
    }
    if (swapchain_) {
        vkDestroySwapchainKHR(device_, swapchain_, nullptr);
        swapchain_ = VK_NULL_HANDLE;
    }
}

void NiobeVulkanEngine::destroySurface() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (device_ != VK_NULL_HANDLE) {
        vkDeviceWaitIdle(device_);
        for (int i = 0; i < kRingSlots; ++i) {
            releaseImportedFrame(frameRing_[i]);
        }
        activeSlot_ = -1;
    }
    destroySwapchain();
    if (surface_ != VK_NULL_HANDLE) {
        vkDestroySurfaceKHR(instance_, surface_, nullptr);
        surface_ = VK_NULL_HANDLE;
    }
    if (window_ != nullptr) {
        ANativeWindow_release(window_);
        window_ = nullptr;
    }
}

void NiobeVulkanEngine::destroyPipelineAndYcbcr() {
    if (device_ == VK_NULL_HANDLE) return;
    vkDeviceWaitIdle(device_);
    for (int i = 0; i < kRingSlots; ++i) {
        releaseImportedFrame(frameRing_[i]);
    }
    activeSlot_ = -1;

    if (graphicsPipeline_) vkDestroyPipeline(device_, graphicsPipeline_, nullptr);
    if (pipelineLayout_) vkDestroyPipelineLayout(device_, pipelineLayout_, nullptr);
    if (descPool_) vkDestroyDescriptorPool(device_, descPool_, nullptr);
    if (descSetLayout_) vkDestroyDescriptorSetLayout(device_, descSetLayout_, nullptr);
    if (videoSampler_) vkDestroySampler(device_, videoSampler_, nullptr);
    if (ycbcrConversion_) vkDestroySamplerYcbcrConversion(device_, ycbcrConversion_, nullptr);

    graphicsPipeline_ = VK_NULL_HANDLE;
    pipelineLayout_ = VK_NULL_HANDLE;
    descPool_ = VK_NULL_HANDLE;
    descSetLayout_ = VK_NULL_HANDLE;
    videoSampler_ = VK_NULL_HANDLE;
    ycbcrConversion_ = VK_NULL_HANDLE;
    pipelineReady_ = false;
    activeExternalFormat_ = 0;
    activeVkFormat_ = VK_FORMAT_UNDEFINED;
    activeUsesYcbcr_ = false;
}

void NiobeVulkanEngine::releaseImportedFrame(ImportedAhbFrame& frame) {
    if (device_ != VK_NULL_HANDLE) {
        if (frame.view) vkDestroyImageView(device_, frame.view, nullptr);
        if (frame.image) vkDestroyImage(device_, frame.image, nullptr);
        if (frame.memory) vkFreeMemory(device_, frame.memory, nullptr);
    }
    if (frame.ahb) {
        AHardwareBuffer_release(frame.ahb);
    }
    frame.ahb = nullptr;
    frame.image = VK_NULL_HANDLE;
    frame.memory = VK_NULL_HANDLE;
    frame.view = VK_NULL_HANDLE;
    frame.layoutReady = false;
}

uint32_t NiobeVulkanEngine::findMemoryType(uint32_t typeBits, VkMemoryPropertyFlags preferred) {
    VkPhysicalDeviceMemoryProperties memProps{};
    vkGetPhysicalDeviceMemoryProperties(physDev_, &memProps);
    // First pass: match preferred flags
    for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
        if ((typeBits & (1u << i)) &&
            (memProps.memoryTypes[i].propertyFlags & preferred) == preferred) {
            return i;
        }
    }
    // Fallback: any valid bit in typeBits
    for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
        if (typeBits & (1u << i)) return i;
    }
    return 0;
}

bool NiobeVulkanEngine::ensurePipelineForFormat(
    const VkAndroidHardwareBufferFormatPropertiesANDROID& fmtProps) {

    const bool isExternal = (fmtProps.format == VK_FORMAT_UNDEFINED);
    const bool needsYcbcr = isExternal || isYcbcrStandardFormat(fmtProps.format);

    if (pipelineReady_ &&
        activeExternalFormat_ == fmtProps.externalFormat &&
        activeVkFormat_ == fmtProps.format &&
        activeUsesYcbcr_ == needsYcbcr) {
        return true;
    }

    destroyPipelineAndYcbcr();

    VkSamplerYcbcrConversionInfo convInfo{VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO};
    if (needsYcbcr) {
        VkExternalFormatANDROID extFmt{VK_STRUCTURE_TYPE_EXTERNAL_FORMAT_ANDROID};
        extFmt.externalFormat = isExternal ? fmtProps.externalFormat : 0;

        VkSamplerYcbcrConversionCreateInfo yInfo{VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_CREATE_INFO};
        yInfo.pNext = isExternal ? &extFmt : nullptr;
        yInfo.format = fmtProps.format;
        yInfo.ycbcrModel = fmtProps.suggestedYcbcrModel;
        yInfo.ycbcrRange = fmtProps.suggestedYcbcrRange;
        yInfo.components = fmtProps.samplerYcbcrConversionComponents;
        yInfo.xChromaOffset = fmtProps.suggestedXChromaOffset;
        yInfo.yChromaOffset = fmtProps.suggestedYChromaOffset;
        yInfo.chromaFilter =
            (fmtProps.formatFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_YCBCR_CONVERSION_LINEAR_FILTER_BIT)
                ? VK_FILTER_LINEAR
                : VK_FILTER_NEAREST;
        yInfo.forceExplicitReconstruction = VK_FALSE;

        if (vkCreateSamplerYcbcrConversion(device_, &yInfo, nullptr, &ycbcrConversion_) != VK_SUCCESS) {
            LOGE("vkCreateSamplerYcbcrConversion failed (extFmt=0x%llx)",
                 static_cast<unsigned long long>(fmtProps.externalFormat));
            return false;
        }
        convInfo.conversion = ycbcrConversion_;
    }

    // Create Immutable Video Sampler
    VkFilter sampleFilter =
        (!needsYcbcr || (fmtProps.formatFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_YCBCR_CONVERSION_LINEAR_FILTER_BIT))
            ? VK_FILTER_LINEAR
            : VK_FILTER_NEAREST;

    VkSamplerCreateInfo sampInfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sampInfo.pNext = needsYcbcr ? &convInfo : nullptr;
    sampInfo.magFilter = sampleFilter;
    sampInfo.minFilter = sampleFilter;
    sampInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sampInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampInfo.anisotropyEnable = VK_FALSE;
    sampInfo.maxAnisotropy = 1.0f;
    sampInfo.unnormalizedCoordinates = VK_FALSE;
    if (vkCreateSampler(device_, &sampInfo, nullptr, &videoSampler_) != VK_SUCCESS) {
        LOGE("vkCreateSampler failed");
        return false;
    }

    // Descriptor Set Layout with immutable sampler (mandatory for YCbCr conversion!)
    VkDescriptorSetLayoutBinding binding{};
    binding.binding = 0;
    binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    binding.descriptorCount = 1;
    binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    binding.pImmutableSamplers = &videoSampler_;

    VkDescriptorSetLayoutCreateInfo dslInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dslInfo.bindingCount = 1;
    dslInfo.pBindings = &binding;
    if (vkCreateDescriptorSetLayout(device_, &dslInfo, nullptr, &descSetLayout_) != VK_SUCCESS) {
        LOGE("vkCreateDescriptorSetLayout failed");
        return false;
    }

    // Descriptor Pool & Pre-allocated Ring Descriptor Sets
    VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kRingSlots};
    VkDescriptorPoolCreateInfo dpInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpInfo.maxSets = kRingSlots;
    dpInfo.poolSizeCount = 1;
    dpInfo.pPoolSizes = &poolSize;
    vkCreateDescriptorPool(device_, &dpInfo, nullptr, &descPool_);

    VkDescriptorSetLayout layouts[kRingSlots] = {descSetLayout_, descSetLayout_};
    VkDescriptorSet sets[kRingSlots]{};
    VkDescriptorSetAllocateInfo dsAlloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsAlloc.descriptorPool = descPool_;
    dsAlloc.descriptorSetCount = kRingSlots;
    dsAlloc.pSetLayouts = layouts;
    vkAllocateDescriptorSets(device_, &dsAlloc, sets);
    for (int i = 0; i < kRingSlots; ++i) {
        frameRing_[i].descSet = sets[i];
    }

    // Pipeline Layout with Push Constants
    VkPushConstantRange pcRange{};
    pcRange.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    pcRange.offset = 0;
    pcRange.size = sizeof(PushParams);

    VkPipelineLayoutCreateInfo plInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plInfo.setLayoutCount = 1;
    plInfo.pSetLayouts = &descSetLayout_;
    plInfo.pushConstantRangeCount = 1;
    plInfo.pPushConstantRanges = &pcRange;
    vkCreatePipelineLayout(device_, &plInfo, nullptr, &pipelineLayout_);

    // Shader Modules from Embedded SPIR-V
    VkShaderModule vertMod = VK_NULL_HANDLE;
    VkShaderModule fragMod = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo smVert{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smVert.codeSize = sizeof(kDisplayVertSpv);
    smVert.pCode = reinterpret_cast<const uint32_t*>(kDisplayVertSpv);
    vkCreateShaderModule(device_, &smVert, nullptr, &vertMod);

    VkShaderModuleCreateInfo smFrag{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smFrag.codeSize = sizeof(kDisplayFragSpv);
    smFrag.pCode = reinterpret_cast<const uint32_t*>(kDisplayFragSpv);
    vkCreateShaderModule(device_, &smFrag, nullptr, &fragMod);

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vertMod;
    stages[0].pName = "main";

    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fragMod;
    stages[1].pName = "main";

    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = 1;
    vp.scissorCount = 1;

    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_CLOCKWISE;
    rs.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    VkPipelineColorBlendAttachmentState cbAtt{};
    cbAtt.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                           VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = 1;
    cb.pAttachments = &cbAtt;

    VkDynamicState dynStates[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dyn{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dyn.dynamicStateCount = 2;
    dyn.pDynamicStates = dynStates;

    VkGraphicsPipelineCreateInfo gpInfo{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gpInfo.stageCount = 2;
    gpInfo.pStages = stages;
    gpInfo.pVertexInputState = &vi;
    gpInfo.pInputAssemblyState = &ia;
    gpInfo.pViewportState = &vp;
    gpInfo.pRasterizationState = &rs;
    gpInfo.pMultisampleState = &ms;
    gpInfo.pColorBlendState = &cb;
    gpInfo.pDynamicState = &dyn;
    gpInfo.layout = pipelineLayout_;
    gpInfo.renderPass = renderPass_;
    gpInfo.subpass = 0;

    VkResult res = vkCreateGraphicsPipelines(device_, VK_NULL_HANDLE, 1, &gpInfo, nullptr, &graphicsPipeline_);
    vkDestroyShaderModule(device_, vertMod, nullptr);
    vkDestroyShaderModule(device_, fragMod, nullptr);
    if (res != VK_SUCCESS) {
        LOGE("vkCreateGraphicsPipelines failed: %d", res);
        return false;
    }

    pipelineReady_ = true;
    activeExternalFormat_ = fmtProps.externalFormat;
    activeVkFormat_ = fmtProps.format;
    activeUsesYcbcr_ = needsYcbcr;
    telemetry_.externalFormatId = fmtProps.externalFormat;
    telemetry_.zeroCopyActive = true;

    LOGI("Zero-copy YCbCr pipeline built (vkFmt=%d extFmt=0x%llx ycbcr=%d)",
         fmtProps.format, static_cast<unsigned long long>(fmtProps.externalFormat), needsYcbcr ? 1 : 0);
    return true;
}

bool NiobeVulkanEngine::importAhbIntoSlot(AHardwareBuffer* ahb, ImportedAhbFrame& slot, bool& formatChanged) {
    formatChanged = false;
    AHardwareBuffer_Desc desc{};
    AHardwareBuffer_describe(ahb, &desc);

    VkAndroidHardwareBufferFormatPropertiesANDROID fmtProps{
        VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID
    };
    VkAndroidHardwareBufferPropertiesANDROID bufProps{
        VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID
    };
    bufProps.pNext = &fmtProps;

    if (fpGetAhbProps_(device_, ahb, &bufProps) != VK_SUCCESS) {
        LOGE("vkGetAndroidHardwareBufferPropertiesANDROID failed");
        return false;
    }

    if (!pipelineReady_ ||
        activeExternalFormat_ != fmtProps.externalFormat ||
        activeVkFormat_ != fmtProps.format) {
        formatChanged = true;
        if (!ensurePipelineForFormat(fmtProps)) return false;
    }

    // Release previous frame in this slot (GPU fence already waited before calling import)
    releaseImportedFrame(slot);

    const bool isExternal = (fmtProps.format == VK_FORMAT_UNDEFINED);
    VkExternalFormatANDROID extFmt{VK_STRUCTURE_TYPE_EXTERNAL_FORMAT_ANDROID};
    extFmt.externalFormat = fmtProps.externalFormat;

    VkExternalMemoryImageCreateInfo extImgInfo{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
    extImgInfo.pNext = isExternal ? &extFmt : nullptr;
    extImgInfo.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;

    VkImageCreateInfo imgInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    imgInfo.pNext = &extImgInfo;
    imgInfo.imageType = VK_IMAGE_TYPE_2D;
    imgInfo.format = fmtProps.format;
    imgInfo.extent = {desc.width, desc.height, 1};
    imgInfo.mipLevels = 1;
    imgInfo.arrayLayers = 1;
    imgInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imgInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imgInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    imgInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imgInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    if (vkCreateImage(device_, &imgInfo, nullptr, &slot.image) != VK_SUCCESS) {
        LOGE("vkCreateImage for AHB failed (%ux%u)", desc.width, desc.height);
        return false;
    }

    VkImportAndroidHardwareBufferInfoANDROID importInfo{
        VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID
    };
    importInfo.buffer = ahb;

    VkMemoryDedicatedAllocateInfo dedInfo{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    dedInfo.pNext = &importInfo;
    dedInfo.image = slot.image;

    VkMemoryAllocateInfo allocInfo{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocInfo.pNext = &dedInfo;
    allocInfo.allocationSize = bufProps.allocationSize;
    allocInfo.memoryTypeIndex = findMemoryType(bufProps.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);

    if (vkAllocateMemory(device_, &allocInfo, nullptr, &slot.memory) != VK_SUCCESS) {
        LOGE("vkAllocateMemory(AHB) failed");
        releaseImportedFrame(slot);
        return false;
    }

    if (vkBindImageMemory(device_, slot.image, slot.memory, 0) != VK_SUCCESS) {
        LOGE("vkBindImageMemory(AHB) failed");
        releaseImportedFrame(slot);
        return false;
    }

    VkSamplerYcbcrConversionInfo convInfo{VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO};
    convInfo.conversion = ycbcrConversion_;

    VkImageViewCreateInfo ivInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    ivInfo.pNext = activeUsesYcbcr_ ? &convInfo : nullptr;
    ivInfo.image = slot.image;
    ivInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ivInfo.format = fmtProps.format;
    ivInfo.components = {
        VK_COMPONENT_SWIZZLE_IDENTITY,
        VK_COMPONENT_SWIZZLE_IDENTITY,
        VK_COMPONENT_SWIZZLE_IDENTITY,
        VK_COMPONENT_SWIZZLE_IDENTITY
    };
    ivInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

    if (vkCreateImageView(device_, &ivInfo, nullptr, &slot.view) != VK_SUCCESS) {
        LOGE("vkCreateImageView(AHB) failed");
        releaseImportedFrame(slot);
        return false;
    }

    // Bind imported view to this slot's pre-allocated descriptor set
    VkDescriptorImageInfo diInfo{};
    diInfo.imageView = slot.view;
    diInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = slot.descSet;
    write.dstBinding = 0;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &diInfo;
    vkUpdateDescriptorSets(device_, 1, &write, 0, nullptr);

    AHardwareBuffer_acquire(ahb);
    slot.ahb = ahb;
    slot.width = desc.width;
    slot.height = desc.height;
    slot.externalFormat = fmtProps.externalFormat;
    slot.vkFormat = fmtProps.format;
    slot.layoutReady = false;
    return true;
}

bool NiobeVulkanEngine::renderAndPresentSlot(ImportedAhbFrame& slot) {
    if (swapchain_ == VK_NULL_HANDLE || !pipelineReady_ || slot.view == VK_NULL_HANDLE) return false;

    const int64_t tStart = nowNanos();

    vkWaitForFences(device_, 1, &inFlightFence_, VK_TRUE, UINT64_MAX);
    vkResetFences(device_, 1, &inFlightFence_);

    uint32_t imgIdx = 0;
    VkResult acq = vkAcquireNextImageKHR(
        device_, swapchain_, UINT64_MAX, imageAvailableSem_, VK_NULL_HANDLE, &imgIdx);
    if (acq == VK_ERROR_OUT_OF_DATE_KHR) {
        if (window_) {
            destroySwapchain();
            createSwapchain(ANativeWindow_getWidth(window_), ANativeWindow_getHeight(window_));
        }
        return false;
    }

    vkResetCommandBuffer(cmdBuf_, 0);
    VkCommandBufferBeginInfo beginInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmdBuf_, &beginInfo);

    // Transition freshly imported AHB image to SHADER_READ_ONLY_OPTIMAL once
    if (!slot.layoutReady) {
        VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = slot.image;
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        barrier.srcAccessMask = 0;
        barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;

        vkCmdPipelineBarrier(
            cmdBuf_,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
            0, 0, nullptr, 0, nullptr, 1, &barrier);
        slot.layoutReady = true;
    }

    VkClearValue clearVal{{{0.0f, 0.0f, 0.0f, 1.0f}}};
    VkRenderPassBeginInfo rpBegin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rpBegin.renderPass = renderPass_;
    rpBegin.framebuffer = framebuffers_[imgIdx];
    rpBegin.renderArea = {{0, 0}, swapchainExtent_};
    rpBegin.clearValueCount = 1;
    rpBegin.pClearValues = &clearVal;

    vkCmdBeginRenderPass(cmdBuf_, &rpBegin, VK_SUBPASS_CONTENTS_INLINE);

    VkViewport vp{0.0f, 0.0f,
                  static_cast<float>(swapchainExtent_.width),
                  static_cast<float>(swapchainExtent_.height),
                  0.0f, 1.0f};
    VkRect2D sc{{0, 0}, swapchainExtent_};
    vkCmdSetViewport(cmdBuf_, 0, 1, &vp);
    vkCmdSetScissor(cmdBuf_, 0, 1, &sc);

    vkCmdBindPipeline(cmdBuf_, VK_PIPELINE_BIND_POINT_GRAPHICS, graphicsPipeline_);
    vkCmdBindDescriptorSets(cmdBuf_, VK_PIPELINE_BIND_POINT_GRAPHICS,
                            pipelineLayout_, 0, 1, &slot.descSet, 0, nullptr);

    // Aspect-correct letterbox/pillarbox taking video rotation into account
    float vw = static_cast<float>(telemetry_.videoWidth > 0 ? telemetry_.videoWidth : slot.width);
    float vh = static_cast<float>(telemetry_.videoHeight > 0 ? telemetry_.videoHeight : slot.height);
    if (tuning_.rotationDeg == 90 || tuning_.rotationDeg == 270) {
        std::swap(vw, vh);
    }
    float videoAspect = vw / std::max(vh, 1.0f);
    float surfAspect = static_cast<float>(swapchainExtent_.width) /
                       std::max(static_cast<float>(swapchainExtent_.height), 1.0f);

    float scaleX = 1.0f;
    float scaleY = 1.0f;
    if (surfAspect > videoAspect) {
        scaleX = surfAspect / videoAspect; // Pillarbox
    } else {
        scaleY = videoAspect / surfAspect; // Letterbox
    }

    PushParams pc{};
    pc.texelSize[0] = 1.0f / std::max(static_cast<float>(slot.width), 1.0f);
    pc.texelSize[1] = 1.0f / std::max(static_cast<float>(slot.height), 1.0f);
    pc.scaleUv[0] = scaleX;
    pc.scaleUv[1] = scaleY;
    pc.casStrength = tuning_.casStrength;
    pc.vibrance = tuning_.vibrance;
    pc.saturation = tuning_.saturation;
    pc.contrast = tuning_.contrast;
    pc.blackFloor = tuning_.blackFloor;
    pc.splitX = tuning_.splitX;
    pc.rotationDeg = tuning_.rotationDeg;
    pc.splitEnabled = tuning_.splitEnabled;

    vkCmdPushConstants(cmdBuf_, pipelineLayout_, VK_SHADER_STAGE_FRAGMENT_BIT,
                       0, sizeof(PushParams), &pc);
    vkCmdDraw(cmdBuf_, 3, 1, 0, 0);

    vkCmdEndRenderPass(cmdBuf_);
    vkEndCommandBuffer(cmdBuf_);

    VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo submitInfo{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submitInfo.waitSemaphoreCount = 1;
    submitInfo.pWaitSemaphores = &imageAvailableSem_;
    submitInfo.pWaitDstStageMask = &waitStage;
    submitInfo.commandBufferCount = 1;
    submitInfo.pCommandBuffers = &cmdBuf_;
    submitInfo.signalSemaphoreCount = 1;
    submitInfo.pSignalSemaphores = &renderFinishedSem_;

    if (vkQueueSubmit(graphicsQueue_, 1, &submitInfo, inFlightFence_) != VK_SUCCESS) {
        LOGE("vkQueueSubmit failed");
        return false;
    }

    VkPresentInfoKHR presInfo{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    presInfo.waitSemaphoreCount = 1;
    presInfo.pWaitSemaphores = &renderFinishedSem_;
    presInfo.swapchainCount = 1;
    presInfo.pSwapchains = &swapchain_;
    presInfo.pImageIndices = &imgIdx;
    vkQueuePresentKHR(graphicsQueue_, &presInfo);

    // Measure GPU + submit completion time accurately
    const int64_t tEnd = nowNanos();
    telemetry_.lastFrameMs = static_cast<float>(tEnd - tStart) / 1e6f;
    telemetry_.renderedFrames++;
    fpsWindowFrames_++;
    if (fpsWindowStartNs_ == 0) fpsWindowStartNs_ = tEnd;
    const int64_t elapsedNs = tEnd - fpsWindowStartNs_;
    if (elapsedNs >= 500'000'000LL) {
        telemetry_.presentFps =
            static_cast<float>(fpsWindowFrames_) * 1e9f / static_cast<float>(elapsedNs);
        fpsWindowFrames_ = 0;
        fpsWindowStartNs_ = tEnd;
    }
    return true;
}

bool NiobeVulkanEngine::submitHardwareBufferAndPresent(
    AHardwareBuffer* ahb, int videoWidth, int videoHeight) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!ahb || swapchain_ == VK_NULL_HANDLE) return false;

    telemetry_.videoWidth = static_cast<uint32_t>(videoWidth);
    telemetry_.videoHeight = static_cast<uint32_t>(videoHeight);

    // Wait for prior GPU submission before overwriting next ring slot
    vkWaitForFences(device_, 1, &inFlightFence_, VK_TRUE, UINT64_MAX);

    int nextSlot = (activeSlot_ + 1) % kRingSlots;
    bool formatChanged = false;
    if (!importAhbIntoSlot(ahb, frameRing_[nextSlot], formatChanged)) {
        return false;
    }
    activeSlot_ = nextSlot;
    return renderAndPresentSlot(frameRing_[activeSlot_]);
}

bool NiobeVulkanEngine::rePresentCurrentFrame() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (activeSlot_ < 0 || swapchain_ == VK_NULL_HANDLE) return false;
    return renderAndPresentSlot(frameRing_[activeSlot_]);
}

void NiobeVulkanEngine::updateTuning(const RenderTuning& tuning) {
    std::lock_guard<std::mutex> lock(mutex_);
    tuning_ = tuning;
}

TelemetrySnapshot NiobeVulkanEngine::getTelemetry() {
    std::lock_guard<std::mutex> lock(mutex_);
    return telemetry_;
}

} // namespace niobe
