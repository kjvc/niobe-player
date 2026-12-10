#pragma once

#define VK_USE_PLATFORM_ANDROID_KHR 1
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_android.h>
#include <android/native_window.h>
#include <android/hardware_buffer.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace niobe {

struct RenderTuning {
    float casStrength = 0.25f;
    float vibrance = 0.18f;
    float saturation = 1.05f;
    float contrast = 1.04f;
    float blackFloor = -0.01f;
    float splitX = 0.50f;
    int32_t rotationDeg = 0;
    int32_t splitEnabled = 0;
};

struct PushParams {
    float texelSize[2];
    float scaleUv[2];
    float casStrength;
    float vibrance;
    float saturation;
    float contrast;
    float blackFloor;
    float splitX;
    int32_t rotationDeg;
    int32_t splitEnabled;
};

struct TelemetrySnapshot {
    std::string gpuName = "Initializing...";
    uint32_t apiVersionMajor = 1;
    uint32_t apiVersionMinor = 1;
    uint32_t apiVersionPatch = 0;
    uint64_t externalFormatId = 0;
    uint32_t videoWidth = 0;
    uint32_t videoHeight = 0;
    uint32_t surfaceWidth = 0;
    uint32_t surfaceHeight = 0;
    float lastFrameMs = 0.0f;
    float presentFps = 0.0f;
    uint64_t renderedFrames = 0;
    bool zeroCopyActive = false;
};

struct ImportedAhbFrame {
    AHardwareBuffer* ahb = nullptr;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkDescriptorSet descSet = VK_NULL_HANDLE;
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t externalFormat = 0;
    VkFormat vkFormat = VK_FORMAT_UNDEFINED;
    bool layoutReady = false;
};

class NiobeVulkanEngine {
public:
    NiobeVulkanEngine() = default;
    ~NiobeVulkanEngine();

    bool initSurface(ANativeWindow* window);
    void resizeSurface(int width, int height);
    void destroySurface();

    // Imports decoded AHardwareBuffer (zero-copy) and presents with CAS + OLED grade
    bool submitHardwareBufferAndPresent(AHardwareBuffer* ahb, int videoWidth, int videoHeight);

    // Re-presents current video frame at display refresh (60/80/120Hz) for live slider updates / pause
    bool rePresentCurrentFrame();

    void updateTuning(const RenderTuning& tuning);
    TelemetrySnapshot getTelemetry();

private:
    bool createInstanceAndDevice();
    bool createSwapchain(int width, int height);
    void destroySwapchain();
    bool ensurePipelineForFormat(const VkAndroidHardwareBufferFormatPropertiesANDROID& fmtProps);
    void destroyPipelineAndYcbcr();
    void releaseImportedFrame(ImportedAhbFrame& frame);
    bool importAhbIntoSlot(AHardwareBuffer* ahb, ImportedAhbFrame& slot, bool& formatChanged);
    bool renderAndPresentSlot(ImportedAhbFrame& slot);
    uint32_t findMemoryType(uint32_t typeBits, VkMemoryPropertyFlags preferred);

    std::mutex mutex_;

    ANativeWindow* window_ = nullptr;
    VkInstance instance_ = VK_NULL_HANDLE;
    VkPhysicalDevice physDev_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    VkQueue graphicsQueue_ = VK_NULL_HANDLE;
    uint32_t graphicsQueueFamily_ = 0;

    PFN_vkGetAndroidHardwareBufferPropertiesANDROID fpGetAhbProps_ = nullptr;

    VkSurfaceKHR surface_ = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain_ = VK_NULL_HANDLE;
    VkFormat swapchainFormat_ = VK_FORMAT_R8G8B8A8_UNORM;
    VkExtent2D swapchainExtent_{0, 0};
    std::vector<VkImage> swapchainImages_;
    std::vector<VkImageView> swapchainViews_;
    std::vector<VkFramebuffer> framebuffers_;
    VkRenderPass renderPass_ = VK_NULL_HANDLE;

    VkCommandPool cmdPool_ = VK_NULL_HANDLE;
    VkCommandBuffer cmdBuf_ = VK_NULL_HANDLE;
    VkSemaphore imageAvailableSem_ = VK_NULL_HANDLE;
    VkSemaphore renderFinishedSem_ = VK_NULL_HANDLE;
    VkFence inFlightFence_ = VK_NULL_HANDLE;

    // Format-dependent YCbCr + Pipeline state (rebuilt only when stream format changes)
    bool pipelineReady_ = false;
    uint64_t activeExternalFormat_ = 0;
    VkFormat activeVkFormat_ = VK_FORMAT_UNDEFINED;
    bool activeUsesYcbcr_ = false;
    VkSamplerYcbcrConversion ycbcrConversion_ = VK_NULL_HANDLE;
    VkSampler videoSampler_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout descSetLayout_ = VK_NULL_HANDLE;
    VkDescriptorPool descPool_ = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout_ = VK_NULL_HANDLE;
    VkPipeline graphicsPipeline_ = VK_NULL_HANDLE;

    // Dual-slot AHB retention (curr + prev) — Phase 1 zero-copy + Phase 2 Optical Flow anchor
    static constexpr int kRingSlots = 2;
    ImportedAhbFrame frameRing_[kRingSlots];
    int activeSlot_ = -1;

    RenderTuning tuning_{};
    TelemetrySnapshot telemetry_{};
    int64_t fpsWindowStartNs_ = 0;
    uint64_t fpsWindowFrames_ = 0;
};

} // namespace niobe
