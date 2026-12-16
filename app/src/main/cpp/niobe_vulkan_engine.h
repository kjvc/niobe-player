#pragma once
#define VK_USE_PLATFORM_ANDROID_KHR 1
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_android.h>
#include <android/native_window.h>
#include <android/hardware_buffer.h>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace niobe {

struct RenderTuning {
    int32_t targetFps = 120;
    int32_t sharpMode = 1;
    float casStrength = 0.28f;
    float vibrance = 0.20f;
    float saturation = 1.06f;
    float contrast = 1.04f;
    float blackFloor = -0.01f;
    float splitX = 0.50f;
    int32_t rotationDeg = 0;
    int32_t splitEnabled = 0;
    int32_t scaleMode = 0; // 0 = Fit, 1 = Fill (Crop), 2 = Stretch
    float zoom = 1.0f;
};

struct DisplayPushParams {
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

struct PyramidPushParams { int32_t dstW; int32_t dstH; int32_t isInitialFromColor; };
struct CutPushParams { int32_t w; int32_t h; };
struct FlowPushParams { int32_t w; int32_t h; int32_t hasCoarseGuess; int32_t flowScale; float maxStepPx; };
struct SynthPushParams {
    int32_t outW; int32_t outH;
    float flowGridW; float flowGridH;
    float timestep; float sceneCutThresh;
    float casBase; float casTemporalBoost;
    int32_t interpEnabled; int32_t sharpMode;
};

struct TelemetrySnapshot {
    std::string gpuName = "Initializing...";
    uint32_t apiVersionMajor = 1, apiVersionMinor = 1, apiVersionPatch = 0;
    uint64_t externalFormatId = 0;
    uint32_t videoWidth = 0, videoHeight = 0, surfaceWidth = 0, surfaceHeight = 0;
    int32_t activeTargetFps = 120;
    float lastFrameMs = 0.0f, lastFlowMs = 0.0f, presentFps = 0.0f;
    float sceneCutScore = 0.0f;
    uint64_t renderedFrames = 0;
    uint64_t sceneCutCount = 0;
    bool zeroCopyActive = false, flowValid = false;
};

struct ImportedAhbFrame {
    AHardwareBuffer* ahb = nullptr;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkDescriptorSet ahbDescSet = VK_NULL_HANDLE;
    VkDescriptorSet pyrInitDescSet = VK_NULL_HANDLE;
    uint32_t width = 0, height = 0;
    uint64_t externalFormat = 0;
    VkFormat vkFormat = VK_FORMAT_UNDEFINED;
    bool layoutReady = false;
};

struct PyramidLevel {
    int32_t w = 0, h = 0;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView storageView = VK_NULL_HANDLE;
    VkImageView sampleView = VK_NULL_HANDLE;
    VkDescriptorSet downDescSet = VK_NULL_HANDLE;
};

struct FlowField {
    int32_t w = 0, h = 0;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView storageView = VK_NULL_HANDLE;
    VkImageView sampleView = VK_NULL_HANDLE;
    VkDescriptorSet descSet = VK_NULL_HANDLE;
};

class NiobeVulkanEngine {
public:
    NiobeVulkanEngine() = default;
    ~NiobeVulkanEngine();
    bool initSurface(ANativeWindow* window);
    void resizeSurface(int width, int height);
    void destroySurface();
    bool pushDecodedFrame(AHardwareBuffer* ahb, int videoWidth, int videoHeight);
    bool renderInterpolatedStep(float timestep);
    bool rePresentCurrentFrame();
    void updateTuning(const RenderTuning& tuning);
    TelemetrySnapshot getTelemetry();
private:
    static constexpr int kPyrLevels = 3;
    static constexpr int kRingSlots = 2;
    static constexpr float kSceneCutThreshold = 0.18f;

    bool createInstanceAndDevice();
    bool createSwapchain(int width, int height);
    void destroySwapchain();
    bool ensureDisplayPipelineForFormat(const VkAndroidHardwareBufferFormatPropertiesANDROID& fmtProps);
    bool ensureComputePipelinesAndResources(int videoW, int videoH);
    void destroyDisplayPipeline();
    void destroyComputeResources();
    void releaseImportedFrame(ImportedAhbFrame& frame);
    bool importAhbIntoSlot(AHardwareBuffer* ahb, ImportedAhbFrame& slot);
    bool createStorageImage2D(int32_t w, int32_t h, VkFormat fmt, VkImageUsageFlags usage,
                              VkImage& outImg, VkDeviceMemory& outMem,
                              VkImageView& outStorageView, VkImageView& outSampleView);
    void destroyStorageImage2D(VkImage& img, VkDeviceMemory& mem,
                               VkImageView& storageView, VkImageView& sampleView);
    bool dispatchSynthesisAndPresent(float timestep, int interpEnabled);
    uint32_t findMemoryType(uint32_t typeBits, VkMemoryPropertyFlags preferred);
    void transitionImageLayout(VkCommandBuffer cmd, VkImage img,
                               VkImageLayout oldLayout, VkImageLayout newLayout,
                               VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage,
                               VkAccessFlags srcAccess, VkAccessFlags dstAccess);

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
    VkSampler linearSampler_ = VK_NULL_HANDLE;
    VkSampler nearestSampler_ = VK_NULL_HANDLE;

    bool displayPipelineReady_ = false;
    uint64_t activeExternalFormat_ = 0;
    VkFormat activeVkFormat_ = VK_FORMAT_UNDEFINED;
    bool activeUsesYcbcr_ = false;
    VkSamplerYcbcrConversion ycbcrConversion_ = VK_NULL_HANDLE;
    VkSampler videoYcbcrSampler_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout ahbDescSetLayout_ = VK_NULL_HANDLE;
    VkDescriptorPool ahbDescPool_ = VK_NULL_HANDLE;
    VkPipelineLayout displayPipelineLayout_ = VK_NULL_HANDLE;
    VkPipeline displayPipeline_ = VK_NULL_HANDLE;

    bool computeReady_ = false;
    int32_t flowBaseW_ = 0, flowBaseH_ = 0, synthW_ = 0, synthH_ = 0;
    bool hasValidFlow_ = false;

    VkDescriptorPool computeDescPool_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout pyrDescLayout_ = VK_NULL_HANDLE;
    VkPipelineLayout pyrPipelineLayout_ = VK_NULL_HANDLE;
    VkPipeline pyrPipeline_ = VK_NULL_HANDLE;

    VkDescriptorSetLayout cutDescLayout_ = VK_NULL_HANDLE;
    VkPipelineLayout cutPipelineLayout_ = VK_NULL_HANDLE;
    VkPipeline cutPipeline_ = VK_NULL_HANDLE;
    VkDescriptorSet cutDescSet_ = VK_NULL_HANDLE;
    VkBuffer sceneCutBuf_ = VK_NULL_HANDLE;
    VkDeviceMemory sceneCutMem_ = VK_NULL_HANDLE;
    uint32_t* sceneCutMapped_ = nullptr;

    VkDescriptorSetLayout flowDescLayout_ = VK_NULL_HANDLE;
    VkPipelineLayout flowPipelineLayout_ = VK_NULL_HANDLE;
    VkPipeline flowPipeline_ = VK_NULL_HANDLE;

    VkDescriptorSetLayout synthDescLayout_ = VK_NULL_HANDLE;
    VkPipelineLayout synthPipelineLayout_ = VK_NULL_HANDLE;
    VkPipeline synthPipeline_ = VK_NULL_HANDLE;
    VkDescriptorSet synthDescSet_ = VK_NULL_HANDLE;

    PyramidLevel pyr0_[kPyrLevels];
    PyramidLevel pyr1_[kPyrLevels];
    FlowField flowFwd_[kPyrLevels];
    FlowField flowBwd_[kPyrLevels];

    VkImage synthOutImage_ = VK_NULL_HANDLE;
    VkDeviceMemory synthOutMemory_ = VK_NULL_HANDLE;
    VkImageView synthOutStorageView_ = VK_NULL_HANDLE;
    VkImageView synthOutSampleView_ = VK_NULL_HANDLE;
    VkDescriptorSet synthDisplayDescSet_ = VK_NULL_HANDLE;

    ImportedAhbFrame frameRing_[kRingSlots];
    int currSlot_ = -1, prevSlot_ = -1;
    RenderTuning tuning_{};
    TelemetrySnapshot telemetry_{};
    int64_t fpsWindowStartNs_ = 0;
    uint64_t fpsWindowFrames_ = 0;
};
} // namespace niobe
