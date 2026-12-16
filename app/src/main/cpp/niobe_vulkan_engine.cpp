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
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
bool isYcbcrStandardFormat(VkFormat f) {
    return f >= VK_FORMAT_G8B8G8R8_422_UNORM && f <= VK_FORMAT_G16_B16_R16_3PLANE_444_UNORM;
}
bool hasExtension(const std::vector<VkExtensionProperties>& exts, const char* name) {
    for (const auto& e : exts) if (std::strcmp(e.extensionName, name) == 0) return true;
    return false;
}
VkShaderModule makeShaderModule(VkDevice dev, const uint8_t* spv, size_t sizeBytes) {
    VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    info.codeSize = sizeBytes;
    info.pCode = reinterpret_cast<const uint32_t*>(spv);
    VkShaderModule mod = VK_NULL_HANDLE;
    vkCreateShaderModule(dev, &info, nullptr, &mod);
    return mod;
}
} // namespace

NiobeVulkanEngine::~NiobeVulkanEngine() {
    destroySurface();
    if (device_ != VK_NULL_HANDLE) {
        vkDeviceWaitIdle(device_);
        if (linearSampler_) vkDestroySampler(device_, linearSampler_, nullptr);
        if (nearestSampler_) vkDestroySampler(device_, nearestSampler_, nullptr);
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
    appInfo.applicationVersion = VK_MAKE_VERSION(0, 3, 0);
    appInfo.pEngineName = "NiobeFlowEngineFP16";
    appInfo.engineVersion = VK_MAKE_VERSION(0, 3, 0);
    appInfo.apiVersion = VK_API_VERSION_1_1;
    const char* instExts[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_ANDROID_SURFACE_EXTENSION_NAME};
    VkInstanceCreateInfo instInfo{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    instInfo.pApplicationInfo = &appInfo;
    instInfo.enabledExtensionCount = 2;
    instInfo.ppEnabledExtensionNames = instExts;
    if (vkCreateInstance(&instInfo, nullptr, &instance_) != VK_SUCCESS) return false;
    uint32_t gpuCount = 0;
    vkEnumeratePhysicalDevices(instance_, &gpuCount, nullptr);
    if (gpuCount == 0) return false;
    std::vector<VkPhysicalDevice> gpus(gpuCount);
    vkEnumeratePhysicalDevices(instance_, &gpuCount, gpus.data());
    physDev_ = gpus[0];
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(physDev_, &props);
    telemetry_.gpuName = props.deviceName;
    telemetry_.apiVersionMajor = VK_API_VERSION_MAJOR(props.apiVersion);
    telemetry_.apiVersionMinor = VK_API_VERSION_MINOR(props.apiVersion);
    telemetry_.apiVersionPatch = VK_API_VERSION_PATCH(props.apiVersion);
    uint32_t qCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physDev_, &qCount, nullptr);
    std::vector<VkQueueFamilyProperties> qProps(qCount);
    vkGetPhysicalDeviceQueueFamilyProperties(physDev_, &qCount, qProps.data());
    graphicsQueueFamily_ = 0;
    for (uint32_t i = 0; i < qCount; ++i) {
        if ((qProps[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (qProps[i].queueFlags & VK_QUEUE_COMPUTE_BIT)) {
            graphicsQueueFamily_ = i;
            break;
        }
    }
    uint32_t extCount = 0;
    vkEnumerateDeviceExtensionProperties(physDev_, nullptr, &extCount, nullptr);
    std::vector<VkExtensionProperties> availExts(extCount);
    vkEnumerateDeviceExtensionProperties(physDev_, nullptr, &extCount, availExts.data());
    std::vector<const char*> devExts{VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    if (!hasExtension(availExts, VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME)) return false;
    devExts.push_back(VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME);
    for (const char* opt : {VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME, VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME,
                          VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME, VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME,
                          VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME, VK_KHR_BIND_MEMORY_2_EXTENSION_NAME}) {
        if (hasExtension(availExts, opt)) devExts.push_back(opt);
    }
    VkPhysicalDeviceSamplerYcbcrConversionFeatures ycbcrFeat{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES};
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
    if (vkCreateDevice(physDev_, &devInfo, nullptr, &device_) != VK_SUCCESS) return false;
    vkGetDeviceQueue(device_, graphicsQueueFamily_, 0, &graphicsQueue_);
    fpGetAhbProps_ = reinterpret_cast<PFN_vkGetAndroidHardwareBufferPropertiesANDROID>(
        vkGetDeviceProcAddr(device_, "vkGetAndroidHardwareBufferPropertiesANDROID"));
    if (!fpGetAhbProps_) return false;
    VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolInfo.queueFamilyIndex = graphicsQueueFamily_;
    if (vkCreateCommandPool(device_, &poolInfo, nullptr, &cmdPool_) != VK_SUCCESS) return false;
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
    auto makeClampSampler = [&](VkFilter filter) -> VkSampler {
        VkSamplerCreateInfo sInfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        sInfo.magFilter = filter; sInfo.minFilter = filter;
        sInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        sInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sInfo.maxAnisotropy = 1.0f;
        VkSampler out = VK_NULL_HANDLE;
        vkCreateSampler(device_, &sInfo, nullptr, &out);
        return out;
    };
    linearSampler_ = makeClampSampler(VK_FILTER_LINEAR);
    nearestSampler_ = makeClampSampler(VK_FILTER_NEAREST);
    return true;
}

bool NiobeVulkanEngine::initSurface(ANativeWindow* window) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!createInstanceAndDevice()) return false;
    destroySwapchain();
    if (surface_) { vkDestroySurfaceKHR(instance_, surface_, nullptr); surface_ = VK_NULL_HANDLE; }
    if (window_) { ANativeWindow_release(window_); window_ = nullptr; }
    window_ = window;
    ANativeWindow_acquire(window_);
    VkAndroidSurfaceCreateInfoKHR surfInfo{VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR};
    surfInfo.window = window_;
    if (vkCreateAndroidSurfaceKHR(instance_, &surfInfo, nullptr, &surface_) != VK_SUCCESS) return false;
    return createSwapchain(ANativeWindow_getWidth(window_), ANativeWindow_getHeight(window_));
}

void NiobeVulkanEngine::resizeSurface(int width, int height) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (surface_ == VK_NULL_HANDLE || device_ == VK_NULL_HANDLE || width <= 0 || height <= 0) return;
    if (static_cast<uint32_t>(width) == swapchainExtent_.width && static_cast<uint32_t>(height) == swapchainExtent_.height) return;
    destroySwapchain();
    createSwapchain(width, height);
}

bool NiobeVulkanEngine::createSwapchain(int width, int height) {
    vkDeviceWaitIdle(device_);
    VkSurfaceCapabilitiesKHR caps{};
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physDev_, surface_, &caps) != VK_SUCCESS) return false;
    uint32_t fmtCount = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(physDev_, surface_, &fmtCount, nullptr);
    std::vector<VkSurfaceFormatKHR> formats(fmtCount);
    vkGetPhysicalDeviceSurfaceFormatsKHR(physDev_, surface_, &fmtCount, formats.data());
    VkSurfaceFormatKHR chosen = formats[0];
    for (const auto& f : formats) {
        if (f.format == VK_FORMAT_R8G8B8A8_UNORM && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) { chosen = f; break; }
    }
    swapchainFormat_ = chosen.format;
    if (caps.currentExtent.width != 0xFFFFFFFF) {
        swapchainExtent_ = caps.currentExtent;
    } else {
        swapchainExtent_.width = std::clamp(static_cast<uint32_t>(width), caps.minImageExtent.width, caps.maxImageExtent.width);
        swapchainExtent_.height = std::clamp(static_cast<uint32_t>(height), caps.minImageExtent.height, caps.maxImageExtent.height);
    }
    uint32_t imgCount = std::max(caps.minImageCount, 3u);
    if (caps.maxImageCount > 0 && imgCount > caps.maxImageCount) imgCount = caps.maxImageCount;
    VkCompositeAlphaFlagBitsKHR alphaMode = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)
        ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR : VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    VkSurfaceTransformFlagBitsKHR preTransform = (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)
        ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR : caps.currentTransform;
    VkSwapchainCreateInfoKHR scInfo{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    scInfo.surface = surface_; scInfo.minImageCount = imgCount;
    scInfo.imageFormat = chosen.format; scInfo.imageColorSpace = chosen.colorSpace;
    scInfo.imageExtent = swapchainExtent_; scInfo.imageArrayLayers = 1;
    scInfo.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    scInfo.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    scInfo.preTransform = preTransform; scInfo.compositeAlpha = alphaMode;
    scInfo.presentMode = VK_PRESENT_MODE_FIFO_KHR; scInfo.clipped = VK_TRUE;
    if (vkCreateSwapchainKHR(device_, &scInfo, nullptr, &swapchain_) != VK_SUCCESS) return false;
    uint32_t realCount = 0;
    vkGetSwapchainImagesKHR(device_, swapchain_, &realCount, nullptr);
    swapchainImages_.resize(realCount);
    vkGetSwapchainImagesKHR(device_, swapchain_, &realCount, swapchainImages_.data());
    VkAttachmentDescription colorAtt{};
    colorAtt.format = swapchainFormat_; colorAtt.samples = VK_SAMPLE_COUNT_1_BIT;
    colorAtt.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; colorAtt.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    colorAtt.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; colorAtt.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    colorAtt.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED; colorAtt.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    VkAttachmentReference colorRef{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS; subpass.colorAttachmentCount = 1; subpass.pColorAttachments = &colorRef;
    VkSubpassDependency dep{};
    dep.srcSubpass = VK_SUBPASS_EXTERNAL; dep.dstSubpass = 0;
    dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT; dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    VkRenderPassCreateInfo rpInfo{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rpInfo.attachmentCount = 1; rpInfo.pAttachments = &colorAtt; rpInfo.subpassCount = 1; rpInfo.pSubpasses = &subpass;
    rpInfo.dependencyCount = 1; rpInfo.pDependencies = &dep;
    vkCreateRenderPass(device_, &rpInfo, nullptr, &renderPass_);
    swapchainViews_.resize(realCount); framebuffers_.resize(realCount);
    for (uint32_t i = 0; i < realCount; ++i) {
        VkImageViewCreateInfo ivInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        ivInfo.image = swapchainImages_[i]; ivInfo.viewType = VK_IMAGE_VIEW_TYPE_2D; ivInfo.format = swapchainFormat_;
        ivInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCreateImageView(device_, &ivInfo, nullptr, &swapchainViews_[i]);
        VkFramebufferCreateInfo fbInfo{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fbInfo.renderPass = renderPass_; fbInfo.attachmentCount = 1; fbInfo.pAttachments = &swapchainViews_[i];
        fbInfo.width = swapchainExtent_.width; fbInfo.height = swapchainExtent_.height; fbInfo.layers = 1;
        vkCreateFramebuffer(device_, &fbInfo, nullptr, &framebuffers_[i]);
    }
    telemetry_.surfaceWidth = swapchainExtent_.width; telemetry_.surfaceHeight = swapchainExtent_.height;
    destroyDisplayPipeline();
    return true;
}

void NiobeVulkanEngine::destroySwapchain() {
    if (device_ == VK_NULL_HANDLE) return;
    vkDeviceWaitIdle(device_);
    destroyDisplayPipeline();
    for (auto fb : framebuffers_) vkDestroyFramebuffer(device_, fb, nullptr);
    framebuffers_.clear();
    for (auto iv : swapchainViews_) vkDestroyImageView(device_, iv, nullptr);
    swapchainViews_.clear(); swapchainImages_.clear();
    if (renderPass_) { vkDestroyRenderPass(device_, renderPass_, nullptr); renderPass_ = VK_NULL_HANDLE; }
    if (swapchain_) { vkDestroySwapchainKHR(device_, swapchain_, nullptr); swapchain_ = VK_NULL_HANDLE; }
}

void NiobeVulkanEngine::destroySurface() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (device_ != VK_NULL_HANDLE) {
        vkDeviceWaitIdle(device_);
        destroyComputeResources();
        for (int i = 0; i < kRingSlots; ++i) releaseImportedFrame(frameRing_[i]);
        currSlot_ = -1; prevSlot_ = -1; hasValidFlow_ = false; telemetry_.flowValid = false;
    }
    destroySwapchain();
    if (surface_) { vkDestroySurfaceKHR(instance_, surface_, nullptr); surface_ = VK_NULL_HANDLE; }
    if (window_) { ANativeWindow_release(window_); window_ = nullptr; }
}

void NiobeVulkanEngine::destroyDisplayPipeline() {
    if (device_ == VK_NULL_HANDLE) return;
    vkDeviceWaitIdle(device_);
    for (int i = 0; i < kRingSlots; ++i) releaseImportedFrame(frameRing_[i]);
    currSlot_ = -1; prevSlot_ = -1; hasValidFlow_ = false; telemetry_.flowValid = false;
    if (displayPipeline_) vkDestroyPipeline(device_, displayPipeline_, nullptr);
    if (displayPipelineLayout_) vkDestroyPipelineLayout(device_, displayPipelineLayout_, nullptr);
    if (ahbDescPool_) vkDestroyDescriptorPool(device_, ahbDescPool_, nullptr);
    if (ahbDescSetLayout_) vkDestroyDescriptorSetLayout(device_, ahbDescSetLayout_, nullptr);
    if (videoYcbcrSampler_) vkDestroySampler(device_, videoYcbcrSampler_, nullptr);
    if (ycbcrConversion_) vkDestroySamplerYcbcrConversion(device_, ycbcrConversion_, nullptr);
    displayPipeline_ = VK_NULL_HANDLE; displayPipelineLayout_ = VK_NULL_HANDLE;
    ahbDescPool_ = VK_NULL_HANDLE; ahbDescSetLayout_ = VK_NULL_HANDLE;
    videoYcbcrSampler_ = VK_NULL_HANDLE; ycbcrConversion_ = VK_NULL_HANDLE;
    displayPipelineReady_ = false; activeExternalFormat_ = 0;
    activeVkFormat_ = VK_FORMAT_UNDEFINED; activeUsesYcbcr_ = false;
}

void NiobeVulkanEngine::releaseImportedFrame(ImportedAhbFrame& frame) {
    if (device_ != VK_NULL_HANDLE) {
        if (frame.view) vkDestroyImageView(device_, frame.view, nullptr);
        if (frame.image) vkDestroyImage(device_, frame.image, nullptr);
        if (frame.memory) vkFreeMemory(device_, frame.memory, nullptr);
    }
    if (frame.ahb) AHardwareBuffer_release(frame.ahb);
    frame.ahb = nullptr; frame.image = VK_NULL_HANDLE; frame.memory = VK_NULL_HANDLE;
    frame.view = VK_NULL_HANDLE; frame.layoutReady = false;
}

uint32_t NiobeVulkanEngine::findMemoryType(uint32_t typeBits, VkMemoryPropertyFlags preferred) {
    VkPhysicalDeviceMemoryProperties memProps{};
    vkGetPhysicalDeviceMemoryProperties(physDev_, &memProps);
    for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
        if ((typeBits & (1u << i)) && (memProps.memoryTypes[i].propertyFlags & preferred) == preferred) return i;
    }
    for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) if (typeBits & (1u << i)) return i;
    return 0;
}

bool NiobeVulkanEngine::createStorageImage2D(
    int32_t w, int32_t h, VkFormat fmt, VkImageUsageFlags usage,
    VkImage& outImg, VkDeviceMemory& outMem,
    VkImageView& outStorageView, VkImageView& outSampleView) {
    VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    info.imageType = VK_IMAGE_TYPE_2D; info.format = fmt;
    info.extent = {static_cast<uint32_t>(w), static_cast<uint32_t>(h), 1};
    info.mipLevels = 1; info.arrayLayers = 1; info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL; info.usage = usage;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE; info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(device_, &info, nullptr, &outImg) != VK_SUCCESS) return false;
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(device_, outImg, &req);
    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    alloc.allocationSize = req.size;
    alloc.memoryTypeIndex = findMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (vkAllocateMemory(device_, &alloc, nullptr, &outMem) != VK_SUCCESS) {
        vkDestroyImage(device_, outImg, nullptr); outImg = VK_NULL_HANDLE; return false;
    }
    vkBindImageMemory(device_, outImg, outMem, 0);
    VkImageViewCreateInfo iv{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    iv.image = outImg; iv.viewType = VK_IMAGE_VIEW_TYPE_2D; iv.format = fmt;
    iv.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCreateImageView(device_, &iv, nullptr, &outStorageView);
    vkCreateImageView(device_, &iv, nullptr, &outSampleView);
    return true;
}

void NiobeVulkanEngine::destroyStorageImage2D(
    VkImage& img, VkDeviceMemory& mem, VkImageView& storageView, VkImageView& sampleView) {
    if (device_ == VK_NULL_HANDLE) return;
    if (storageView) vkDestroyImageView(device_, storageView, nullptr);
    if (sampleView) vkDestroyImageView(device_, sampleView, nullptr);
    if (img) vkDestroyImage(device_, img, nullptr);
    if (mem) vkFreeMemory(device_, mem, nullptr);
    storageView = VK_NULL_HANDLE; sampleView = VK_NULL_HANDLE; img = VK_NULL_HANDLE; mem = VK_NULL_HANDLE;
}

void NiobeVulkanEngine::destroyComputeResources() {
    if (device_ == VK_NULL_HANDLE) return;
    vkDeviceWaitIdle(device_);
    for (int i = 0; i < kPyrLevels; ++i) {
        destroyStorageImage2D(pyr0_[i].image, pyr0_[i].memory, pyr0_[i].storageView, pyr0_[i].sampleView);
        destroyStorageImage2D(pyr1_[i].image, pyr1_[i].memory, pyr1_[i].storageView, pyr1_[i].sampleView);
        destroyStorageImage2D(flowFwd_[i].image, flowFwd_[i].memory, flowFwd_[i].storageView, flowFwd_[i].sampleView);
        destroyStorageImage2D(flowBwd_[i].image, flowBwd_[i].memory, flowBwd_[i].storageView, flowBwd_[i].sampleView);
    }
    destroyStorageImage2D(synthOutImage_, synthOutMemory_, synthOutStorageView_, synthOutSampleView_);

    if (sceneCutMapped_) { vkUnmapMemory(device_, sceneCutMem_); sceneCutMapped_ = nullptr; }
    if (sceneCutBuf_) vkDestroyBuffer(device_, sceneCutBuf_, nullptr);
    if (sceneCutMem_) vkFreeMemory(device_, sceneCutMem_, nullptr);
    sceneCutBuf_ = VK_NULL_HANDLE; sceneCutMem_ = VK_NULL_HANDLE;

    if (cutPipeline_) vkDestroyPipeline(device_, cutPipeline_, nullptr);
    if (cutPipelineLayout_) vkDestroyPipelineLayout(device_, cutPipelineLayout_, nullptr);
    if (cutDescLayout_) vkDestroyDescriptorSetLayout(device_, cutDescLayout_, nullptr);

    if (synthPipeline_) vkDestroyPipeline(device_, synthPipeline_, nullptr);
    if (synthPipelineLayout_) vkDestroyPipelineLayout(device_, synthPipelineLayout_, nullptr);
    if (synthDescLayout_) vkDestroyDescriptorSetLayout(device_, synthDescLayout_, nullptr);

    if (flowPipeline_) vkDestroyPipeline(device_, flowPipeline_, nullptr);
    if (flowPipelineLayout_) vkDestroyPipelineLayout(device_, flowPipelineLayout_, nullptr);
    if (flowDescLayout_) vkDestroyDescriptorSetLayout(device_, flowDescLayout_, nullptr);

    if (pyrPipeline_) vkDestroyPipeline(device_, pyrPipeline_, nullptr);
    if (pyrPipelineLayout_) vkDestroyPipelineLayout(device_, pyrPipelineLayout_, nullptr);
    if (pyrDescLayout_) vkDestroyDescriptorSetLayout(device_, pyrDescLayout_, nullptr);

    if (computeDescPool_) vkDestroyDescriptorPool(device_, computeDescPool_, nullptr);

    cutPipeline_ = VK_NULL_HANDLE; cutPipelineLayout_ = VK_NULL_HANDLE; cutDescLayout_ = VK_NULL_HANDLE;
    synthPipeline_ = VK_NULL_HANDLE; synthPipelineLayout_ = VK_NULL_HANDLE; synthDescLayout_ = VK_NULL_HANDLE;
    flowPipeline_ = VK_NULL_HANDLE; flowPipelineLayout_ = VK_NULL_HANDLE; flowDescLayout_ = VK_NULL_HANDLE;
    pyrPipeline_ = VK_NULL_HANDLE; pyrPipelineLayout_ = VK_NULL_HANDLE; pyrDescLayout_ = VK_NULL_HANDLE;
    computeDescPool_ = VK_NULL_HANDLE; computeReady_ = false; hasValidFlow_ = false; telemetry_.flowValid = false;
}

bool NiobeVulkanEngine::ensureDisplayPipelineForFormat(
    const VkAndroidHardwareBufferFormatPropertiesANDROID& fmtProps) {
    const bool isExternal = (fmtProps.format == VK_FORMAT_UNDEFINED);
    const bool needsYcbcr = isExternal || isYcbcrStandardFormat(fmtProps.format);
    if (displayPipelineReady_ && activeExternalFormat_ == fmtProps.externalFormat &&
        activeVkFormat_ == fmtProps.format && activeUsesYcbcr_ == needsYcbcr) return true;
    destroyDisplayPipeline();
    VkSamplerYcbcrConversionInfo convInfo{VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO};
    if (needsYcbcr) {
        VkExternalFormatANDROID extFmt{VK_STRUCTURE_TYPE_EXTERNAL_FORMAT_ANDROID};
        extFmt.externalFormat = isExternal ? fmtProps.externalFormat : 0;
        VkSamplerYcbcrConversionCreateInfo yInfo{VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_CREATE_INFO};
        yInfo.pNext = isExternal ? &extFmt : nullptr;
        yInfo.format = fmtProps.format; yInfo.ycbcrModel = fmtProps.suggestedYcbcrModel;
        yInfo.ycbcrRange = fmtProps.suggestedYcbcrRange;
        yInfo.components = fmtProps.samplerYcbcrConversionComponents;
        yInfo.xChromaOffset = fmtProps.suggestedXChromaOffset; yInfo.yChromaOffset = fmtProps.suggestedYChromaOffset;
        yInfo.chromaFilter = (fmtProps.formatFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_YCBCR_CONVERSION_LINEAR_FILTER_BIT)
            ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        if (vkCreateSamplerYcbcrConversion(device_, &yInfo, nullptr, &ycbcrConversion_) != VK_SUCCESS) return false;
        convInfo.conversion = ycbcrConversion_;
    }
    VkFilter sampleFilter = (!needsYcbcr || (fmtProps.formatFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_YCBCR_CONVERSION_LINEAR_FILTER_BIT))
        ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    VkSamplerCreateInfo sampInfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sampInfo.pNext = needsYcbcr ? &convInfo : nullptr;
    sampInfo.magFilter = sampleFilter; sampInfo.minFilter = sampleFilter;
    sampInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sampInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampInfo.maxAnisotropy = 1.0f;
    vkCreateSampler(device_, &sampInfo, nullptr, &videoYcbcrSampler_);
    VkDescriptorSetLayoutBinding b0{};
    b0.binding = 0; b0.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; b0.descriptorCount = 1;
    b0.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT; b0.pImmutableSamplers = &videoYcbcrSampler_;
    VkDescriptorSetLayoutCreateInfo dslInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dslInfo.bindingCount = 1; dslInfo.pBindings = &b0;
    vkCreateDescriptorSetLayout(device_, &dslInfo, nullptr, &ahbDescSetLayout_);
    VkDescriptorPoolSize poolSizes[1]{{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 3}};
    VkDescriptorPoolCreateInfo dpInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpInfo.maxSets = 3; dpInfo.poolSizeCount = 1; dpInfo.pPoolSizes = poolSizes;
    vkCreateDescriptorPool(device_, &dpInfo, nullptr, &ahbDescPool_);
    VkDescriptorSetLayout layouts[3] = {ahbDescSetLayout_, ahbDescSetLayout_, ahbDescSetLayout_};
    VkDescriptorSet sets[3]{};
    VkDescriptorSetAllocateInfo dsAlloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsAlloc.descriptorPool = ahbDescPool_; dsAlloc.descriptorSetCount = 3; dsAlloc.pSetLayouts = layouts;
    vkAllocateDescriptorSets(device_, &dsAlloc, sets);
    frameRing_[0].ahbDescSet = sets[0]; frameRing_[1].ahbDescSet = sets[1]; synthDisplayDescSet_ = sets[2];
    VkPushConstantRange pcRange{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(DisplayPushParams)};
    VkPipelineLayoutCreateInfo plInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plInfo.setLayoutCount = 1; plInfo.pSetLayouts = &ahbDescSetLayout_; plInfo.pushConstantRangeCount = 1; plInfo.pPushConstantRanges = &pcRange;
    vkCreatePipelineLayout(device_, &plInfo, nullptr, &displayPipelineLayout_);
    VkShaderModule vMod = makeShaderModule(device_, kDisplayVertSpv, sizeof(kDisplayVertSpv));
    VkShaderModule fMod = makeShaderModule(device_, kDisplayFragSpv, sizeof(kDisplayFragSpv));
    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vMod, "main", nullptr};
    stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fMod, "main", nullptr};
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = 1; vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE; rs.frontFace = VK_FRONT_FACE_CLOCKWISE; rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState cbAtt{}; cbAtt.colorWriteMask = 0xF;
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = 1; cb.pAttachments = &cbAtt;
    VkDynamicState dynStates[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dyn{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dyn.dynamicStateCount = 2; dyn.pDynamicStates = dynStates;
    VkGraphicsPipelineCreateInfo gpInfo{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gpInfo.stageCount = 2; gpInfo.pStages = stages; gpInfo.pVertexInputState = &vi; gpInfo.pInputAssemblyState = &ia;
    gpInfo.pViewportState = &vp; gpInfo.pRasterizationState = &rs; gpInfo.pMultisampleState = &ms;
    gpInfo.pColorBlendState = &cb; gpInfo.pDynamicState = &dyn; gpInfo.layout = displayPipelineLayout_; gpInfo.renderPass = renderPass_;
    VkResult res = vkCreateGraphicsPipelines(device_, VK_NULL_HANDLE, 1, &gpInfo, nullptr, &displayPipeline_);
    vkDestroyShaderModule(device_, vMod, nullptr); vkDestroyShaderModule(device_, fMod, nullptr);
    if (res != VK_SUCCESS) return false;
    displayPipelineReady_ = true; activeExternalFormat_ = fmtProps.externalFormat;
    activeVkFormat_ = fmtProps.format; activeUsesYcbcr_ = needsYcbcr;
    telemetry_.externalFormatId = fmtProps.externalFormat; telemetry_.zeroCopyActive = true;
    return true;
}

bool NiobeVulkanEngine::ensureComputePipelinesAndResources(int videoW, int videoH) {
    int32_t baseW = std::min(videoW, 960);
    int32_t baseH = std::max(8, (((baseW * videoH) / std::max(videoW, 1)) / 8) * 8);
    baseW = std::max(8, (baseW / 8) * 8);
    int32_t outW = videoW, outH = videoH;
    if (outW > 2560) { outW = 2560; outH = std::max(2, ((outW * videoH) / std::max(videoW, 1)) & ~1); }
    if (computeReady_ && flowBaseW_ == baseW && flowBaseH_ == baseH && synthW_ == outW && synthH_ == outH) return true;
    destroyComputeResources();
    flowBaseW_ = baseW; flowBaseH_ = baseH; synthW_ = outW; synthH_ = outH;

    // 1. Scene-cut SSBO (8 bytes: uint sumDiff, uint pixelCount), host-coherent for zero-stall HUD reads
    VkBufferCreateInfo bufInfo{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bufInfo.size = 8;
    bufInfo.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bufInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(device_, &bufInfo, nullptr, &sceneCutBuf_) != VK_SUCCESS) return false;
    VkMemoryRequirements bufReq{};
    vkGetBufferMemoryRequirements(device_, sceneCutBuf_, &bufReq);
    VkMemoryAllocateInfo bufAlloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    bufAlloc.allocationSize = bufReq.size;
    bufAlloc.memoryTypeIndex = findMemoryType(
        bufReq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (vkAllocateMemory(device_, &bufAlloc, nullptr, &sceneCutMem_) != VK_SUCCESS) return false;
    vkBindBufferMemory(device_, sceneCutBuf_, sceneCutMem_, 0);
    vkMapMemory(device_, sceneCutMem_, 0, 8, 0, reinterpret_cast<void**>(&sceneCutMapped_));
    if (sceneCutMapped_) { sceneCutMapped_[0] = 0; sceneCutMapped_[1] = 1; }

    // 2. Pyramid pipeline
    VkDescriptorSetLayoutBinding pyrB[2]{
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}
    };
    VkDescriptorSetLayoutCreateInfo pyrDsl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    pyrDsl.bindingCount = 2; pyrDsl.pBindings = pyrB;
    vkCreateDescriptorSetLayout(device_, &pyrDsl, nullptr, &pyrDescLayout_);
    VkPushConstantRange pyrPc{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(PyramidPushParams)};
    VkPipelineLayoutCreateInfo pyrPl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pyrPl.setLayoutCount = 1; pyrPl.pSetLayouts = &pyrDescLayout_; pyrPl.pushConstantRangeCount = 1; pyrPl.pPushConstantRanges = &pyrPc;
    vkCreatePipelineLayout(device_, &pyrPl, nullptr, &pyrPipelineLayout_);
    VkShaderModule pyrMod = makeShaderModule(device_, kLumaPyramidCompSpv, sizeof(kLumaPyramidCompSpv));
    VkComputePipelineCreateInfo pyrCp{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    pyrCp.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, pyrMod, "main", nullptr};
    pyrCp.layout = pyrPipelineLayout_;
    vkCreateComputePipelines(device_, VK_NULL_HANDLE, 1, &pyrCp, nullptr, &pyrPipeline_);
    vkDestroyShaderModule(device_, pyrMod, nullptr);

    // 3. Scene-Cut pipeline
    VkDescriptorSetLayoutBinding cutB[3]{
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}
    };
    VkDescriptorSetLayoutCreateInfo cutDsl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    cutDsl.bindingCount = 3; cutDsl.pBindings = cutB;
    vkCreateDescriptorSetLayout(device_, &cutDsl, nullptr, &cutDescLayout_);
    VkPushConstantRange cutPc{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(CutPushParams)};
    VkPipelineLayoutCreateInfo cutPl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    cutPl.setLayoutCount = 1; cutPl.pSetLayouts = &cutDescLayout_; cutPl.pushConstantRangeCount = 1; cutPl.pPushConstantRanges = &cutPc;
    vkCreatePipelineLayout(device_, &cutPl, nullptr, &cutPipelineLayout_);
    VkShaderModule cutMod = makeShaderModule(device_, kSceneCutCompSpv, sizeof(kSceneCutCompSpv));
    VkComputePipelineCreateInfo cutCp{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cutCp.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, cutMod, "main", nullptr};
    cutCp.layout = cutPipelineLayout_;
    vkCreateComputePipelines(device_, VK_NULL_HANDLE, 1, &cutCp, nullptr, &cutPipeline_);
    vkDestroyShaderModule(device_, cutMod, nullptr);

    // 4. Optical Flow pipeline
    VkDescriptorSetLayoutBinding flowB[4]{
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}
    };
    VkDescriptorSetLayoutCreateInfo flowDsl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    flowDsl.bindingCount = 4; flowDsl.pBindings = flowB;
    vkCreateDescriptorSetLayout(device_, &flowDsl, nullptr, &flowDescLayout_);
    VkPushConstantRange flowPc{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(FlowPushParams)};
    VkPipelineLayoutCreateInfo flowPl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    flowPl.setLayoutCount = 1; flowPl.pSetLayouts = &flowDescLayout_; flowPl.pushConstantRangeCount = 1; flowPl.pPushConstantRanges = &flowPc;
    vkCreatePipelineLayout(device_, &flowPl, nullptr, &flowPipelineLayout_);
    VkShaderModule flowMod = makeShaderModule(device_, kOpticalFlowCompSpv, sizeof(kOpticalFlowCompSpv));
    VkComputePipelineCreateInfo flowCp{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    flowCp.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, flowMod, "main", nullptr};
    flowCp.layout = flowPipelineLayout_;
    vkCreateComputePipelines(device_, VK_NULL_HANDLE, 1, &flowCp, nullptr, &flowPipeline_);
    vkDestroyShaderModule(device_, flowMod, nullptr);

    // 5. Synthesis pipeline (now 6 bindings including SceneCutBuf SSBO at binding 5)
    VkDescriptorSetLayoutBinding synthB[6]{
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {5, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}
    };
    VkDescriptorSetLayoutCreateInfo synthDsl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    synthDsl.bindingCount = 6; synthDsl.pBindings = synthB;
    vkCreateDescriptorSetLayout(device_, &synthDsl, nullptr, &synthDescLayout_);
    VkPushConstantRange synthPc{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(SynthPushParams)};
    VkPipelineLayoutCreateInfo synthPl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    synthPl.setLayoutCount = 1; synthPl.pSetLayouts = &synthDescLayout_; synthPl.pushConstantRangeCount = 1; synthPl.pPushConstantRanges = &synthPc;
    vkCreatePipelineLayout(device_, &synthPl, nullptr, &synthPipelineLayout_);
    VkShaderModule synthMod = makeShaderModule(device_, kSynthesizeCompSpv, sizeof(kSynthesizeCompSpv));
    VkComputePipelineCreateInfo synthCp{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    synthCp.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, synthMod, "main", nullptr};
    synthCp.layout = synthPipelineLayout_;
    vkCreateComputePipelines(device_, VK_NULL_HANDLE, 1, &synthCp, nullptr, &synthPipeline_);
    vkDestroyShaderModule(device_, synthMod, nullptr);

    // 6. Allocate compute descriptor sets
    VkDescriptorPoolSize cSizes[3]{
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 52},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 24},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4}
    };
    VkDescriptorPoolCreateInfo cPoolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    cPoolInfo.maxSets = 16; cPoolInfo.poolSizeCount = 3; cPoolInfo.pPoolSizes = cSizes;
    vkCreateDescriptorPool(device_, &cPoolInfo, nullptr, &computeDescPool_);

    VkDescriptorSetLayout ahbInitLayouts[2] = {ahbDescSetLayout_, ahbDescSetLayout_};
    VkDescriptorSet ahbInitSets[2]{};
    VkDescriptorSetAllocateInfo aAlloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    aAlloc.descriptorPool = computeDescPool_; aAlloc.descriptorSetCount = 2; aAlloc.pSetLayouts = ahbInitLayouts;
    vkAllocateDescriptorSets(device_, &aAlloc, ahbInitSets);
    frameRing_[0].pyrInitDescSet = ahbInitSets[0]; frameRing_[1].pyrInitDescSet = ahbInitSets[1];

    VkDescriptorSetLayout pyrDownLayouts[4] = {pyrDescLayout_, pyrDescLayout_, pyrDescLayout_, pyrDescLayout_};
    VkDescriptorSet pyrDownSets[4]{};
    VkDescriptorSetAllocateInfo pAlloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    pAlloc.descriptorPool = computeDescPool_; pAlloc.descriptorSetCount = 4; pAlloc.pSetLayouts = pyrDownLayouts;
    vkAllocateDescriptorSets(device_, &pAlloc, pyrDownSets);

    VkDescriptorSetAllocateInfo cAlloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    cAlloc.descriptorPool = computeDescPool_; cAlloc.descriptorSetCount = 1; cAlloc.pSetLayouts = &cutDescLayout_;
    vkAllocateDescriptorSets(device_, &cAlloc, &cutDescSet_);

    VkDescriptorSetLayout flowLayouts[6] = {flowDescLayout_, flowDescLayout_, flowDescLayout_, flowDescLayout_, flowDescLayout_, flowDescLayout_};
    VkDescriptorSet flowSets[6]{};
    VkDescriptorSetAllocateInfo fAlloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    fAlloc.descriptorPool = computeDescPool_; fAlloc.descriptorSetCount = 6; fAlloc.pSetLayouts = flowLayouts;
    vkAllocateDescriptorSets(device_, &fAlloc, flowSets);

    VkDescriptorSetAllocateInfo sAlloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    sAlloc.descriptorPool = computeDescPool_; sAlloc.descriptorSetCount = 1; sAlloc.pSetLayouts = &synthDescLayout_;
    vkAllocateDescriptorSets(device_, &sAlloc, &synthDescSet_);

    int32_t lw = flowBaseW_, lh = flowBaseH_, downIdx = 0, flowIdx = 0;
    for (int l = 0; l < kPyrLevels; ++l) {
        pyr0_[l].w = pyr1_[l].w = lw; pyr0_[l].h = pyr1_[l].h = lh;
        flowFwd_[l].w = flowBwd_[l].w = lw; flowFwd_[l].h = flowBwd_[l].h = lh;
        createStorageImage2D(lw, lh, VK_FORMAT_R8_UNORM, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                             pyr0_[l].image, pyr0_[l].memory, pyr0_[l].storageView, pyr0_[l].sampleView);
        createStorageImage2D(lw, lh, VK_FORMAT_R8_UNORM, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                             pyr1_[l].image, pyr1_[l].memory, pyr1_[l].storageView, pyr1_[l].sampleView);
        createStorageImage2D(lw, lh, VK_FORMAT_R16G16_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                             flowFwd_[l].image, flowFwd_[l].memory, flowFwd_[l].storageView, flowFwd_[l].sampleView);
        createStorageImage2D(lw, lh, VK_FORMAT_R16G16_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                             flowBwd_[l].image, flowBwd_[l].memory, flowBwd_[l].storageView, flowBwd_[l].sampleView);
        if (l == 0) {
            for (int slot = 0; slot < 2; ++slot) {
                VkDescriptorImageInfo sInfo{VK_NULL_HANDLE, (slot == 0) ? pyr0_[0].storageView : pyr1_[0].storageView, VK_IMAGE_LAYOUT_GENERAL};
                VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, frameRing_[slot].pyrInitDescSet, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &sInfo, nullptr, nullptr};
                vkUpdateDescriptorSets(device_, 1, &w, 0, nullptr);
            }
        } else {
            PyramidLevel* pArr[2] = {pyr0_, pyr1_};
            for (int side = 0; side < 2; ++side) {
                VkDescriptorSet ds = pyrDownSets[downIdx++];
                pArr[side][l].downDescSet = ds;
                VkDescriptorImageInfo srcInfo{linearSampler_, pArr[side][l - 1].sampleView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                VkDescriptorImageInfo dstInfo{VK_NULL_HANDLE, pArr[side][l].storageView, VK_IMAGE_LAYOUT_GENERAL};
                VkWriteDescriptorSet writes[2]{
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &srcInfo, nullptr, nullptr},
                    {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &dstInfo, nullptr, nullptr}
                };
                vkUpdateDescriptorSets(device_, 2, writes, 0, nullptr);
            }
        }
        VkImageView coarseFwdView = (l + 1 < kPyrLevels) ? flowFwd_[l + 1].sampleView : flowFwd_[l].sampleView;
        VkImageView coarseBwdView = (l + 1 < kPyrLevels) ? flowBwd_[l + 1].sampleView : flowBwd_[l].sampleView;
        flowFwd_[l].descSet = flowSets[flowIdx++];
        {
            VkDescriptorImageInfo infos[4]{
                {linearSampler_, pyr0_[l].sampleView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                {linearSampler_, pyr1_[l].sampleView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                {linearSampler_, coarseFwdView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                {VK_NULL_HANDLE, flowFwd_[l].storageView, VK_IMAGE_LAYOUT_GENERAL}
            };
            VkWriteDescriptorSet w[4]{
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, flowFwd_[l].descSet, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &infos[0], nullptr, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, flowFwd_[l].descSet, 1, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &infos[1], nullptr, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, flowFwd_[l].descSet, 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &infos[2], nullptr, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, flowFwd_[l].descSet, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &infos[3], nullptr, nullptr}
            };
            vkUpdateDescriptorSets(device_, 4, w, 0, nullptr);
        }
        flowBwd_[l].descSet = flowSets[flowIdx++];
        {
            VkDescriptorImageInfo infos[4]{
                {linearSampler_, pyr1_[l].sampleView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                {linearSampler_, pyr0_[l].sampleView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                {linearSampler_, coarseBwdView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                {VK_NULL_HANDLE, flowBwd_[l].storageView, VK_IMAGE_LAYOUT_GENERAL}
            };
            VkWriteDescriptorSet w[4]{
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, flowBwd_[l].descSet, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &infos[0], nullptr, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, flowBwd_[l].descSet, 1, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &infos[1], nullptr, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, flowBwd_[l].descSet, 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &infos[2], nullptr, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, flowBwd_[l].descSet, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &infos[3], nullptr, nullptr}
            };
            vkUpdateDescriptorSets(device_, 4, w, 0, nullptr);
        }
        lw = std::max(4, lw / 2); lh = std::max(4, lh / 2);
    }

    // Bind coarsest pyramid level (kPyrLevels - 1) & SSBO to scene-cut descriptor set
    {
        const int coarse = kPyrLevels - 1;
        VkDescriptorImageInfo cImg0{nearestSampler_, pyr0_[coarse].sampleView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkDescriptorImageInfo cImg1{nearestSampler_, pyr1_[coarse].sampleView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkDescriptorBufferInfo cBuf{sceneCutBuf_, 0, 8};
        VkWriteDescriptorSet cw[3]{
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, cutDescSet_, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &cImg0, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, cutDescSet_, 1, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &cImg1, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, cutDescSet_, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &cBuf, nullptr}
        };
        vkUpdateDescriptorSets(device_, 3, cw, 0, nullptr);
    }

    createStorageImage2D(synthW_, synthH_, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                         synthOutImage_, synthOutMemory_, synthOutStorageView_, synthOutSampleView_);
    VkDescriptorImageInfo dispSynthInfo{linearSampler_, synthOutSampleView_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet dispWrite{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, synthDisplayDescSet_, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &dispSynthInfo, nullptr, nullptr};
    vkUpdateDescriptorSets(device_, 1, &dispWrite, 0, nullptr);

    computeReady_ = true;
    LOGI("Phase 3 FP16 Flow + SceneCut ready: flowBase=%dx%d synth=%dx%d", flowBaseW_, flowBaseH_, synthW_, synthH_);
    return true;
}

bool NiobeVulkanEngine::importAhbIntoSlot(AHardwareBuffer* ahb, ImportedAhbFrame& slot) {
    AHardwareBuffer_Desc desc{};
    AHardwareBuffer_describe(ahb, &desc);
    VkAndroidHardwareBufferFormatPropertiesANDROID fmtProps{VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID};
    VkAndroidHardwareBufferPropertiesANDROID bufProps{VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID};
    bufProps.pNext = &fmtProps;
    if (fpGetAhbProps_(device_, ahb, &bufProps) != VK_SUCCESS) return false;
    if (!ensureDisplayPipelineForFormat(fmtProps)) return false;
    if (!ensureComputePipelinesAndResources(static_cast<int>(desc.width), static_cast<int>(desc.height))) return false;
    releaseImportedFrame(slot);
    const bool isExternal = (fmtProps.format == VK_FORMAT_UNDEFINED);
    VkExternalFormatANDROID extFmt{VK_STRUCTURE_TYPE_EXTERNAL_FORMAT_ANDROID};
    extFmt.externalFormat = isExternal ? fmtProps.externalFormat : 0;
    VkExternalMemoryImageCreateInfo extImgInfo{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
    extImgInfo.pNext = isExternal ? &extFmt : nullptr;
    extImgInfo.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;
    VkImageCreateInfo imgInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    imgInfo.pNext = &extImgInfo; imgInfo.imageType = VK_IMAGE_TYPE_2D; imgInfo.format = fmtProps.format;
    imgInfo.extent = {desc.width, desc.height, 1}; imgInfo.mipLevels = 1; imgInfo.arrayLayers = 1;
    imgInfo.samples = VK_SAMPLE_COUNT_1_BIT; imgInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imgInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT; imgInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE; imgInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(device_, &imgInfo, nullptr, &slot.image) != VK_SUCCESS) return false;
    VkImportAndroidHardwareBufferInfoANDROID importInfo{VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID};
    importInfo.buffer = ahb;
    VkMemoryDedicatedAllocateInfo dedInfo{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    dedInfo.pNext = &importInfo; dedInfo.image = slot.image;
    VkMemoryAllocateInfo allocInfo{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocInfo.pNext = &dedInfo; allocInfo.allocationSize = bufProps.allocationSize;
    allocInfo.memoryTypeIndex = findMemoryType(bufProps.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (vkAllocateMemory(device_, &allocInfo, nullptr, &slot.memory) != VK_SUCCESS) { releaseImportedFrame(slot); return false; }
    vkBindImageMemory(device_, slot.image, slot.memory, 0);
    VkSamplerYcbcrConversionInfo convInfo{VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO};
    convInfo.conversion = ycbcrConversion_;
    VkImageViewCreateInfo ivInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    ivInfo.pNext = activeUsesYcbcr_ ? &convInfo : nullptr;
    ivInfo.image = slot.image; ivInfo.viewType = VK_IMAGE_VIEW_TYPE_2D; ivInfo.format = fmtProps.format;
    ivInfo.components = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
    ivInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCreateImageView(device_, &ivInfo, nullptr, &slot.view);
    VkDescriptorImageInfo diInfo{videoYcbcrSampler_, slot.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet writes[2]{
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, slot.ahbDescSet, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diInfo, nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, slot.pyrInitDescSet, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diInfo, nullptr, nullptr}
    };
    vkUpdateDescriptorSets(device_, 2, writes, 0, nullptr);
    AHardwareBuffer_acquire(ahb);
    slot.ahb = ahb; slot.width = desc.width; slot.height = desc.height;
    slot.externalFormat = fmtProps.externalFormat; slot.vkFormat = fmtProps.format; slot.layoutReady = false;
    return true;
}

void NiobeVulkanEngine::transitionImageLayout(
    VkCommandBuffer cmd, VkImage img, VkImageLayout oldLayout, VkImageLayout newLayout,
    VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage,
    VkAccessFlags srcAccess, VkAccessFlags dstAccess) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.oldLayout = oldLayout; b.newLayout = newLayout;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img; b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    b.srcAccessMask = srcAccess; b.dstAccessMask = dstAccess;
    vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &b);
}

bool NiobeVulkanEngine::pushDecodedFrame(AHardwareBuffer* ahb, int videoWidth, int videoHeight) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!ahb || swapchain_ == VK_NULL_HANDLE) return false;
    telemetry_.videoWidth = static_cast<uint32_t>(videoWidth);
    telemetry_.videoHeight = static_cast<uint32_t>(videoHeight);
    telemetry_.activeTargetFps = tuning_.targetFps;
    vkWaitForFences(device_, 1, &inFlightFence_, VK_TRUE, UINT64_MAX);
    int slotToUse = 0;
    if (currSlot_ < 0) { slotToUse = 0; prevSlot_ = -1; currSlot_ = 0; }
    else if (prevSlot_ < 0) { slotToUse = 1; prevSlot_ = 0; currSlot_ = 1; }
    else { slotToUse = prevSlot_; prevSlot_ = currSlot_; currSlot_ = slotToUse; }
    if (!importAhbIntoSlot(ahb, frameRing_[slotToUse])) return false;

    if (prevSlot_ >= 0 && prevSlot_ != currSlot_ && tuning_.targetFps > 0 && computeReady_) {
        const int64_t fStart = nowNanos();
        vkResetFences(device_, 1, &inFlightFence_);
        vkResetCommandBuffer(cmdBuf_, 0);
        VkCommandBufferBeginInfo bInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(cmdBuf_, &bInfo);

        ImportedAhbFrame& f0 = frameRing_[prevSlot_];
        ImportedAhbFrame& f1 = frameRing_[currSlot_];
        if (!f0.layoutReady) { transitionImageLayout(cmdBuf_, f0.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, VK_ACCESS_SHADER_READ_BIT); f0.layoutReady = true; }
        if (!f1.layoutReady) { transitionImageLayout(cmdBuf_, f1.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, VK_ACCESS_SHADER_READ_BIT); f1.layoutReady = true; }

        for (int l = 0; l < kPyrLevels; ++l) {
            transitionImageLayout(cmdBuf_, pyr0_[l].image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, VK_ACCESS_SHADER_WRITE_BIT);
            transitionImageLayout(cmdBuf_, pyr1_[l].image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, VK_ACCESS_SHADER_WRITE_BIT);
            transitionImageLayout(cmdBuf_, flowFwd_[l].image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, VK_ACCESS_SHADER_WRITE_BIT);
            transitionImageLayout(cmdBuf_, flowBwd_[l].image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, VK_ACCESS_SHADER_WRITE_BIT);
        }

        // 1. Build 3-level luma pyramids
        vkCmdBindPipeline(cmdBuf_, VK_PIPELINE_BIND_POINT_COMPUTE, pyrPipeline_);
        PyramidPushParams p0{pyr0_[0].w, pyr0_[0].h, 1};
        vkCmdBindDescriptorSets(cmdBuf_, VK_PIPELINE_BIND_POINT_COMPUTE, pyrPipelineLayout_, 0, 1, &f0.pyrInitDescSet, 0, nullptr);
        vkCmdPushConstants(cmdBuf_, pyrPipelineLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(PyramidPushParams), &p0);
        vkCmdDispatch(cmdBuf_, (pyr0_[0].w + 15) / 16, (pyr0_[0].h + 15) / 16, 1);
        vkCmdBindDescriptorSets(cmdBuf_, VK_PIPELINE_BIND_POINT_COMPUTE, pyrPipelineLayout_, 0, 1, &f1.pyrInitDescSet, 0, nullptr);
        vkCmdPushConstants(cmdBuf_, pyrPipelineLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(PyramidPushParams), &p0);
        vkCmdDispatch(cmdBuf_, (pyr1_[0].w + 15) / 16, (pyr1_[0].h + 15) / 16, 1);

        for (int l = 1; l < kPyrLevels; ++l) {
            transitionImageLayout(cmdBuf_, pyr0_[l - 1].image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
            transitionImageLayout(cmdBuf_, pyr1_[l - 1].image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
            PyramidPushParams pDown{pyr0_[l].w, pyr0_[l].h, 0};
            vkCmdBindDescriptorSets(cmdBuf_, VK_PIPELINE_BIND_POINT_COMPUTE, pyrPipelineLayout_, 0, 1, &pyr0_[l].downDescSet, 0, nullptr);
            vkCmdPushConstants(cmdBuf_, pyrPipelineLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(PyramidPushParams), &pDown);
            vkCmdDispatch(cmdBuf_, (pyr0_[l].w + 15) / 16, (pyr0_[l].h + 15) / 16, 1);
            vkCmdBindDescriptorSets(cmdBuf_, VK_PIPELINE_BIND_POINT_COMPUTE, pyrPipelineLayout_, 0, 1, &pyr1_[l].downDescSet, 0, nullptr);
            vkCmdPushConstants(cmdBuf_, pyrPipelineLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(PyramidPushParams), &pDown);
            vkCmdDispatch(cmdBuf_, (pyr1_[l].w + 15) / 16, (pyr1_[l].h + 15) / 16, 1);
        }

        for (int l = 0; l < kPyrLevels; ++l) {
            transitionImageLayout(cmdBuf_, pyr0_[l].image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
            transitionImageLayout(cmdBuf_, pyr1_[l].image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        }

        // 2. GPU Scene-Cut Detector on coarsest luma level (zero CPU readback stall)
        vkCmdFillBuffer(cmdBuf_, sceneCutBuf_, 0, 8, 0);
        VkBufferMemoryBarrier fillBar{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        fillBar.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        fillBar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        fillBar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        fillBar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        fillBar.buffer = sceneCutBuf_; fillBar.offset = 0; fillBar.size = 8;
        vkCmdPipelineBarrier(cmdBuf_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0, 0, nullptr, 1, &fillBar, 0, nullptr);

        const int coarse = kPyrLevels - 1;
        CutPushParams cutPc{pyr0_[coarse].w, pyr0_[coarse].h};
        vkCmdBindPipeline(cmdBuf_, VK_PIPELINE_BIND_POINT_COMPUTE, cutPipeline_);
        vkCmdBindDescriptorSets(cmdBuf_, VK_PIPELINE_BIND_POINT_COMPUTE, cutPipelineLayout_, 0, 1, &cutDescSet_, 0, nullptr);
        vkCmdPushConstants(cmdBuf_, cutPipelineLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(CutPushParams), &cutPc);
        vkCmdDispatch(cmdBuf_, (cutPc.w + 15) / 16, (cutPc.h + 15) / 16, 1);

        VkBufferMemoryBarrier cutBar{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        cutBar.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        cutBar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        cutBar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        cutBar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        cutBar.buffer = sceneCutBuf_; cutBar.offset = 0; cutBar.size = 8;
        vkCmdPipelineBarrier(cmdBuf_, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0, 0, nullptr, 1, &cutBar, 0, nullptr);

        // 3. Bidirectional Coarse-to-Fine Optical Flow (both passes use flowScale = 1 since pyr0/pyr1 are swapped for bwd)
        vkCmdBindPipeline(cmdBuf_, VK_PIPELINE_BIND_POINT_COMPUTE, flowPipeline_);
        for (int l = kPyrLevels - 1; l >= 0; --l) {
            int hasGuess = (l < kPyrLevels - 1) ? 1 : 0;
            float maxStep = (l == kPyrLevels - 1) ? 4.0f : 2.2f;

            FlowPushParams fFwd{flowFwd_[l].w, flowFwd_[l].h, hasGuess, 1, maxStep};
            vkCmdBindDescriptorSets(cmdBuf_, VK_PIPELINE_BIND_POINT_COMPUTE, flowPipelineLayout_, 0, 1, &flowFwd_[l].descSet, 0, nullptr);
            vkCmdPushConstants(cmdBuf_, flowPipelineLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(FlowPushParams), &fFwd);
            vkCmdDispatch(cmdBuf_, (flowFwd_[l].w + 15) / 16, (flowFwd_[l].h + 15) / 16, 1);

            FlowPushParams fBwd{flowBwd_[l].w, flowBwd_[l].h, hasGuess, 1, maxStep};
            vkCmdBindDescriptorSets(cmdBuf_, VK_PIPELINE_BIND_POINT_COMPUTE, flowPipelineLayout_, 0, 1, &flowBwd_[l].descSet, 0, nullptr);
            vkCmdPushConstants(cmdBuf_, flowPipelineLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(FlowPushParams), &fBwd);
            vkCmdDispatch(cmdBuf_, (flowBwd_[l].w + 15) / 16, (flowBwd_[l].h + 15) / 16, 1);

            transitionImageLayout(cmdBuf_, flowFwd_[l].image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
            transitionImageLayout(cmdBuf_, flowBwd_[l].image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        }

        vkEndCommandBuffer(cmdBuf_);
        VkSubmitInfo sInfo{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        sInfo.commandBufferCount = 1; sInfo.pCommandBuffers = &cmdBuf_;
        vkQueueSubmit(graphicsQueue_, 1, &sInfo, inFlightFence_);
        vkWaitForFences(device_, 1, &inFlightFence_, VK_TRUE, UINT64_MAX);

        telemetry_.lastFlowMs = static_cast<float>(nowNanos() - fStart) / 1e6f;
        if (sceneCutMapped_ && sceneCutMapped_[1] > 0) {
            float score = static_cast<float>(sceneCutMapped_[0]) / (static_cast<float>(sceneCutMapped_[1]) * 255.0f);
            telemetry_.sceneCutScore = score;
            if (score >= kSceneCutThreshold) telemetry_.sceneCutCount++;
        }
        hasValidFlow_ = true; telemetry_.flowValid = true;
    } else if (tuning_.targetFps <= 0) {
        hasValidFlow_ = false;
        telemetry_.flowValid = false;
    }

    // Presentation is driven solely by NiobeMediaPipeline's 1.00x master clock pacer
    return true;
}

bool NiobeVulkanEngine::renderInterpolatedStep(float timestep) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (currSlot_ < 0 || swapchain_ == VK_NULL_HANDLE) return false;
    return dispatchSynthesisAndPresent(timestep, (tuning_.targetFps > 0 && hasValidFlow_) ? 1 : 0);
}

bool NiobeVulkanEngine::rePresentCurrentFrame() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (currSlot_ < 0 || swapchain_ == VK_NULL_HANDLE) return false;
    return dispatchSynthesisAndPresent(1.0f, (tuning_.targetFps > 0 && hasValidFlow_) ? 1 : 0);
}

bool NiobeVulkanEngine::dispatchSynthesisAndPresent(float timestep, int interpEnabled) {
    if (!displayPipelineReady_ || !computeReady_ || currSlot_ < 0) return false;
    vkWaitForFences(device_, 1, &inFlightFence_, VK_TRUE, UINT64_MAX);
    vkResetFences(device_, 1, &inFlightFence_);
    uint32_t imgIdx = 0;
    VkResult acq = vkAcquireNextImageKHR(device_, swapchain_, UINT64_MAX, imageAvailableSem_, VK_NULL_HANDLE, &imgIdx);
    if (acq == VK_ERROR_OUT_OF_DATE_KHR) {
        if (window_) { destroySwapchain(); createSwapchain(ANativeWindow_getWidth(window_), ANativeWindow_getHeight(window_)); }
        return false;
    }
    const int64_t tStart = nowNanos();
    ImportedAhbFrame& f1 = frameRing_[currSlot_];
    ImportedAhbFrame& f0 = (prevSlot_ >= 0 && prevSlot_ != currSlot_) ? frameRing_[prevSlot_] : f1;
    vkResetCommandBuffer(cmdBuf_, 0);
    VkCommandBufferBeginInfo beginInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmdBuf_, &beginInfo);
    if (!f0.layoutReady) { transitionImageLayout(cmdBuf_, f0.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, VK_ACCESS_SHADER_READ_BIT); f0.layoutReady = true; }
    if (!f1.layoutReady) { transitionImageLayout(cmdBuf_, f1.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, VK_ACCESS_SHADER_READ_BIT); f1.layoutReady = true; }

    VkDescriptorImageInfo sInfos[5]{
        {videoYcbcrSampler_, f0.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        {videoYcbcrSampler_, f1.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        {linearSampler_, flowFwd_[0].sampleView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        {linearSampler_, flowBwd_[0].sampleView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        {VK_NULL_HANDLE, synthOutStorageView_, VK_IMAGE_LAYOUT_GENERAL}
    };
    VkDescriptorBufferInfo cutBufInfo{sceneCutBuf_, 0, 8};
    VkWriteDescriptorSet sWrites[6]{
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, synthDescSet_, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &sInfos[0], nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, synthDescSet_, 1, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &sInfos[1], nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, synthDescSet_, 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &sInfos[2], nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, synthDescSet_, 3, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &sInfos[3], nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, synthDescSet_, 4, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &sInfos[4], nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, synthDescSet_, 5, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &cutBufInfo, nullptr}
    };
    vkUpdateDescriptorSets(device_, 6, sWrites, 0, nullptr);

    transitionImageLayout(cmdBuf_, synthOutImage_, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, VK_ACCESS_SHADER_WRITE_BIT);
    vkCmdBindPipeline(cmdBuf_, VK_PIPELINE_BIND_POINT_COMPUTE, synthPipeline_);
    vkCmdBindDescriptorSets(cmdBuf_, VK_PIPELINE_BIND_POINT_COMPUTE, synthPipelineLayout_, 0, 1, &synthDescSet_, 0, nullptr);

    SynthPushParams sp{};
    sp.outW = synthW_; sp.outH = synthH_;
    sp.flowGridW = static_cast<float>(flowBaseW_); sp.flowGridH = static_cast<float>(flowBaseH_);
    sp.timestep = timestep; sp.sceneCutThresh = kSceneCutThreshold;
    sp.casBase = (tuning_.sharpMode == 2) ? tuning_.casStrength : 0.0f;
    sp.casTemporalBoost = (tuning_.sharpMode == 0) ? 0.0f : std::max(0.24f, tuning_.casStrength * 0.75f);
    sp.interpEnabled = interpEnabled; sp.sharpMode = tuning_.sharpMode;
    vkCmdPushConstants(cmdBuf_, synthPipelineLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(SynthPushParams), &sp);
    vkCmdDispatch(cmdBuf_, (synthW_ + 15) / 16, (synthH_ + 15) / 16, 1);

    transitionImageLayout(cmdBuf_, synthOutImage_, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);

    VkClearValue clearVal{{{0.0f, 0.0f, 0.0f, 1.0f}}};
    VkRenderPassBeginInfo rpBegin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rpBegin.renderPass = renderPass_; rpBegin.framebuffer = framebuffers_[imgIdx];
    rpBegin.renderArea = {{0, 0}, swapchainExtent_}; rpBegin.clearValueCount = 1; rpBegin.pClearValues = &clearVal;
    vkCmdBeginRenderPass(cmdBuf_, &rpBegin, VK_SUBPASS_CONTENTS_INLINE);
    VkViewport vp{0.0f, 0.0f, static_cast<float>(swapchainExtent_.width), static_cast<float>(swapchainExtent_.height), 0.0f, 1.0f};
    VkRect2D sc{{0, 0}, swapchainExtent_};
    vkCmdSetViewport(cmdBuf_, 0, 1, &vp); vkCmdSetScissor(cmdBuf_, 0, 1, &sc);
    vkCmdBindPipeline(cmdBuf_, VK_PIPELINE_BIND_POINT_GRAPHICS, displayPipeline_);
    vkCmdBindDescriptorSets(cmdBuf_, VK_PIPELINE_BIND_POINT_GRAPHICS, displayPipelineLayout_, 0, 1, &synthDisplayDescSet_, 0, nullptr);

    float vw = static_cast<float>(telemetry_.videoWidth > 0 ? telemetry_.videoWidth : synthW_);
    float vh = static_cast<float>(telemetry_.videoHeight > 0 ? telemetry_.videoHeight : synthH_);
    if (tuning_.rotationDeg == 90 || tuning_.rotationDeg == 270) std::swap(vw, vh);
    float videoAspect = vw / std::max(vh, 1.0f);
    float surfAspect = static_cast<float>(swapchainExtent_.width) / std::max(static_cast<float>(swapchainExtent_.height), 1.0f);
    float scaleX = 1.0f, scaleY = 1.0f;
    if (tuning_.scaleMode == 2) {
        // Stretch: edge-to-edge full panel fill, zero black bars, zero crop
        scaleX = 1.0f;
        scaleY = 1.0f;
    } else if (tuning_.scaleMode == 1) {
        // Fill (Crop): fills entire display while preserving aspect ratio
        if (surfAspect > videoAspect) scaleY = videoAspect / surfAspect;
        else scaleX = surfAspect / videoAspect;
    } else {
        // Fit (Original): preserves aspect ratio with letterbox/pillarbox
        if (surfAspect > videoAspect) scaleX = surfAspect / videoAspect;
        else scaleY = videoAspect / surfAspect;
    }
    const float zoomFactor = std::clamp(tuning_.zoom, 0.5f, 3.0f);
    scaleX /= zoomFactor;
    scaleY /= zoomFactor;

    DisplayPushParams dpc{};
    dpc.texelSize[0] = 1.0f / std::max(static_cast<float>(synthW_), 1.0f);
    dpc.texelSize[1] = 1.0f / std::max(static_cast<float>(synthH_), 1.0f);
    dpc.scaleUv[0] = scaleX; dpc.scaleUv[1] = scaleY;
    dpc.casStrength = tuning_.casStrength; dpc.vibrance = tuning_.vibrance; dpc.saturation = tuning_.saturation;
    dpc.contrast = tuning_.contrast; dpc.blackFloor = tuning_.blackFloor; dpc.splitX = tuning_.splitX;
    dpc.rotationDeg = tuning_.rotationDeg; dpc.splitEnabled = tuning_.splitEnabled;
    vkCmdPushConstants(cmdBuf_, displayPipelineLayout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(DisplayPushParams), &dpc);
    vkCmdDraw(cmdBuf_, 3, 1, 0, 0);
    vkCmdEndRenderPass(cmdBuf_);
    vkEndCommandBuffer(cmdBuf_);

    VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo submitInfo{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submitInfo.waitSemaphoreCount = 1; submitInfo.pWaitSemaphores = &imageAvailableSem_;
    submitInfo.pWaitDstStageMask = &waitStage; submitInfo.commandBufferCount = 1; submitInfo.pCommandBuffers = &cmdBuf_;
    submitInfo.signalSemaphoreCount = 1; submitInfo.pSignalSemaphores = &renderFinishedSem_;
    if (vkQueueSubmit(graphicsQueue_, 1, &submitInfo, inFlightFence_) != VK_SUCCESS) return false;
    VkPresentInfoKHR presInfo{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    presInfo.waitSemaphoreCount = 1; presInfo.pWaitSemaphores = &renderFinishedSem_;
    presInfo.swapchainCount = 1; presInfo.pSwapchains = &swapchain_; presInfo.pImageIndices = &imgIdx;
    vkQueuePresentKHR(graphicsQueue_, &presInfo);

    const int64_t tEnd = nowNanos();
    telemetry_.lastFrameMs = static_cast<float>(tEnd - tStart) / 1e6f;
    telemetry_.renderedFrames++; fpsWindowFrames_++;
    if (fpsWindowStartNs_ == 0) fpsWindowStartNs_ = tEnd;
    const int64_t elapsedNs = tEnd - fpsWindowStartNs_;
    if (elapsedNs >= 500'000'000LL) {
        telemetry_.presentFps = static_cast<float>(fpsWindowFrames_) * 1e9f / static_cast<float>(elapsedNs);
        fpsWindowFrames_ = 0; fpsWindowStartNs_ = tEnd;
    }
    return true;
}

void NiobeVulkanEngine::updateTuning(const RenderTuning& tuning) {
    std::lock_guard<std::mutex> lock(mutex_);
    tuning_ = tuning;
    telemetry_.activeTargetFps = tuning.targetFps;
}

TelemetrySnapshot NiobeVulkanEngine::getTelemetry() {
    std::lock_guard<std::mutex> lock(mutex_);
    return telemetry_;
}
} // namespace niobe
