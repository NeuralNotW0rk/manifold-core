#pragma once

#include <volk.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <vector>

struct SDL_Window;
struct FrameConstants;

// Minimal Vulkan 1.3 renderer: one fullscreen raymarch pass, dynamic rendering,
// no render passes or framebuffers.
class Renderer {
public:
    Renderer(SDL_Window* window, const std::filesystem::path& spirvPath);
    ~Renderer();
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    void onResize() { swapchainDirty_ = true; }
    void drawFrame(const FrameConstants& constants);

    float aspect() const;
    const char* deviceName() const { return deviceName_.data(); }

private:
    static constexpr uint32_t kFramesInFlight = 2;

    struct Frame {
        VkCommandPool pool = VK_NULL_HANDLE;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkSemaphore imageAcquired = VK_NULL_HANDLE;
        VkFence inFlight = VK_NULL_HANDLE;
    };

    void createInstance();
    void pickPhysicalDevice();
    void createDevice();
    void chooseSurfaceFormat();
    bool recreateSwapchain();
    void destroySwapchainResources();
    void createPipeline(const std::filesystem::path& spirvPath);
    void createFrames();
    void record(VkCommandBuffer cmd, uint32_t imageIndex, const FrameConstants& constants);

    SDL_Window* window_;

    VkInstance instance_ = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT messenger_ = VK_NULL_HANDLE;
    VkSurfaceKHR surface_ = VK_NULL_HANDLE;
    VkPhysicalDevice physicalDevice_ = VK_NULL_HANDLE;
    std::array<char, VK_MAX_PHYSICAL_DEVICE_NAME_SIZE> deviceName_{};
    uint32_t queueFamily_ = 0;
    VkDevice device_ = VK_NULL_HANDLE;
    VkQueue queue_ = VK_NULL_HANDLE;

    VkSurfaceFormatKHR surfaceFormat_{};
    VkPresentModeKHR presentMode_ = VK_PRESENT_MODE_FIFO_KHR;
    VkSwapchainKHR swapchain_ = VK_NULL_HANDLE;
    VkExtent2D extent_{};
    std::vector<VkImage> images_;
    std::vector<VkImageView> imageViews_;
    std::vector<VkSemaphore> renderFinished_; // per swapchain image, not per frame
    bool swapchainDirty_ = true;

    VkPipelineLayout pipelineLayout_ = VK_NULL_HANDLE;
    VkPipeline pipeline_ = VK_NULL_HANDLE;

    std::array<Frame, kFramesInFlight> frames_{};
    uint32_t frameIndex_ = 0;
};
