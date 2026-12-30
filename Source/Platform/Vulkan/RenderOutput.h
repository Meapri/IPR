//
//  Created by ktiays on 2026/11/11.
//  Copyright (c) 2026 ktiays. All rights reserved.
//

#pragma once

#include "Diagnostics/Diagnostics.h"
#include "Vulkan/DescriptorArena.h"
#include "Vulkan/Device.h"
#include "Vulkan/Image.h"
#include "Vulkan/ShaderModule.h"
#include <vulkan/vulkan.h>
#include <cstdint>
#include <functional>
#include <memory>
#include <unordered_map>
#include <vector>

#if defined(__ANDROID__)
struct ANativeWindow;
#elif defined(VK_USE_PLATFORM_WAYLAND_KHR)
struct wl_display;
struct wl_surface;
#endif

namespace ipr::vulkan {

/// Abstract destination for `LayerRenderer` frames: either an offscreen `Image` or the swapchain of
/// an Android window or a Wayland surface.
class RenderOutput {
public:
    enum class Change : uint8_t {
        /// The output can present, or its size changed: the next frame redraws everything.
        Updated,
        /// The output lost its window and draws nothing until it is attached again.
        Detached,
    };

    virtual ~RenderOutput() = default;

    /// False while no window is attached: frames are not built, and redraws stay pending.
    virtual bool isAttached() const { return true; }
    /// Observes attachment and size changes; the renderer this output is set on installs it.
    void setChangeHandler(std::function<void(Change)> handler) { changeHandler_ = std::move(handler); }

    /// Logical pixel dimensions seen by Core's `FrameBuilder` (`windowExtent`).
    virtual VkExtent2D pixelSize() const = 0;
    virtual VkFormat format() const = 0;

    /// Acquires the physical target image for the next frame; null leaves redraws pending.
    virtual std::shared_ptr<Image> acquireDrawable() = 0;

    virtual bool presentsToSwapchain() const { return false; }
    virtual bool needsPreRotation() const { return false; }
    virtual bool needsSwapchainRecreation() const { return false; }
    virtual VkSurfaceTransformFlagBitsKHR surfaceTransform() const {
        return VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    }

    /// Rotates `logicalSource` into `physicalSwapchain` and transitions `physicalSwapchain` to `PRESENT_SRC_KHR`.
    virtual bool encodePreRotation(
        VkCommandBuffer commandBuffer,
        DescriptorArena &descriptors,
        Image &logicalSource,
        Image &physicalSwapchain
    ) {
        (void)commandBuffer;
        (void)descriptors;
        (void)logicalSource;
        (void)physicalSwapchain;
        return false;
    }

    virtual Device::SubmissionOptions submissionOptions() const { return {}; }
    virtual void cancelAcquire() {}
    virtual bool present() = 0;

protected:
    void notifyChange(Change change) {
        if (const auto handler = changeHandler_) {
            handler(change);
        }
    }

private:
    std::function<void(Change)> changeHandler_;
};

/// Fixed-size offscreen `Image` output for GPU tests and captures.
class OffscreenOutput final : public RenderOutput {
public:
    OffscreenOutput(
        Device &device,
        uint32_t width,
        uint32_t height,
        VkFormat format = VK_FORMAT_UNDEFINED
    );

    VkExtent2D pixelSize() const override { return {width_, height_}; }
    VkFormat format() const override { return format_; }
    std::shared_ptr<Image> acquireDrawable() override { return image_; }
    bool present() override { return image_ != nullptr; }

    const std::shared_ptr<Image> &image() const { return image_; }

private:
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    VkFormat format_ = VK_FORMAT_UNDEFINED;
    std::shared_ptr<Image> image_;
};

#if defined(__ANDROID__) || defined(VK_USE_PLATFORM_WAYLAND_KHR)
/// Swapchain output of an Android `ANativeWindow` (with display pre-rotation) or a Wayland `wl_surface`,
/// with presentation-fence or successor-reacquisition swapchain retirement.
class WindowOutput final : public RenderOutput {
public:
    explicit WindowOutput(Device &device);
    ~WindowOutput() override;

    WindowOutput(const WindowOutput &) = delete;
    WindowOutput &operator=(const WindowOutput &) = delete;

    #if defined(__ANDROID__)
    bool attachWindow(ANativeWindow *window);
    void detachWindow();
    #else
    /// Presents to `surface`, borrowed until `detachWayland()`, in buffers of `width` x `height` pixels:
    /// the logical size times the output scale. The surface needs its role and, for xdg-shell and
    /// layer-shell, an acknowledged first configure, because the first frame attaches a buffer.
    /// Pixels are premultiplied and transparent where the layer tree draws nothing, and the compositor
    /// blends them over what lies below when `compositeAlpha()` is `PRE_MULTIPLIED`. Attaching the
    /// surface already attached only resizes. Returns false, detached, on failure.
    bool attachWayland(wl_display *display, wl_surface *surface, int32_t width, int32_t height);
    /// Sets the buffer size in pixels. The swapchain is replaced when the next frame is drawn.
    void resizeWayland(int32_t width, int32_t height);
    /// Destroys the swapchain and the `VkSurfaceKHR` before returning, and has the renderer free the
    /// images and buffers it can rebuild, so a hidden surface holds no swapchain or render targets.
    /// Call it before destroying the `wl_surface`; the host unmaps the surface itself.
    void detachWayland();

    /// `VK_PRESENT_MODE_FIFO_KHR` by default. Frames are only ever produced by `renderIfNeeded()`; the
    /// mode decides what one waits for when the compositor still holds every image. A mode the
    /// surface does not support falls back to FIFO. Takes effect with the next frame.
    void setPresentMode(VkPresentModeKHR mode);
    /// The mode of the current swapchain.
    VkPresentModeKHR presentMode() const { return presentMode_; }
    /// How long a frame waits for a swapchain image. A compositor stops releasing the images of a
    /// surface nobody sees, so the wait is bounded (100 ms by default); a frame that times out is not
    /// drawn and its redraw stays pending.
    void setAcquireTimeout(uint64_t nanoseconds) { acquireTimeoutNS_ = nanoseconds; }
    #endif
    void resize(int32_t width, int32_t height);
    bool refreshSize(bool forceRecreate = false);
    #if defined(__ANDROID__)
    bool hasWindow() const { return window_ != nullptr; }
    #else
    bool hasWindow() const { return waylandSurface_ != nullptr; }
    #endif
    bool isAttached() const override { return surface_ != VK_NULL_HANDLE; }
    /// How the window system blends the current swapchain's images.
    VkCompositeAlphaFlagBitsKHR compositeAlpha() const { return compositeAlpha_; }
    size_t swapchainImageCount() const { return swapchainImages_.size(); }
    /// Images handed to the window system over this output's lifetime.
    uint64_t presentedFrameCount() const { return presentedFrames_; }

    VkExtent2D pixelSize() const override { return windowExtent_; }
    VkFormat format() const override { return surfaceFormat_.format; }
    std::shared_ptr<Image> acquireDrawable() override;
    bool presentsToSwapchain() const override { return true; }
    bool needsPreRotation() const override {
        return surfaceTransform_ != VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    }
    bool needsSwapchainRecreation() const override { return needsSwapchainRecreation_; }
    VkSurfaceTransformFlagBitsKHR surfaceTransform() const override { return surfaceTransform_; }
    bool encodePreRotation(
        VkCommandBuffer commandBuffer,
        DescriptorArena &descriptors,
        Image &logicalSource,
        Image &physicalSwapchain
    ) override;
    Device::SubmissionOptions submissionOptions() const override;
    void cancelAcquire() override;
    bool present() override;

private:
    struct RetiredSwapchain {
        VkSwapchainKHR swapchain = VK_NULL_HANDLE;
        std::vector<VkImageView> views;
        std::vector<VkSemaphore> renderFinishedSemaphores;
        std::vector<VkFence> presentFences;
    };

    struct RotatePipeline {
        VkRenderPass renderPass = VK_NULL_HANDLE;
        VkPipeline pipeline = VK_NULL_HANDLE;
    };

    VkExtent2D nativeWindowSize() const;
    bool finishAttachment();
    void detachSurface();
    bool recreateSwapchain();
    void destroySwapchainImmediate();
    void collectRetiredSwapchains(bool waitAll);
    bool ensureRotateResources();
    const RotatePipeline *rotatePipelineForFormat(VkFormat format);

    Device &device_;
    #if defined(__ANDROID__)
    ANativeWindow *window_ = nullptr;
    #else
    wl_display *waylandDisplay_ = nullptr;
    wl_surface *waylandSurface_ = nullptr;
    #endif
    VkPresentModeKHR requestedPresentMode_ = VK_PRESENT_MODE_FIFO_KHR;
    VkPresentModeKHR presentMode_ = VK_PRESENT_MODE_FIFO_KHR;
    VkCompositeAlphaFlagBitsKHR compositeAlpha_ = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    uint64_t acquireTimeoutNS_ = UINT64_MAX;
    uint64_t presentedFrames_ = 0;
    VkSurfaceKHR surface_ = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain_ = VK_NULL_HANDLE;
    VkSurfaceFormatKHR surfaceFormat_{VK_FORMAT_UNDEFINED, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR};
    VkSurfaceTransformFlagBitsKHR surfaceTransform_ = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    VkExtent2D physicalExtent_{0, 0};
    VkExtent2D windowExtent_{0, 0};
    int32_t requestedWidth_ = 0;
    int32_t requestedHeight_ = 0;
    bool needsSwapchainRecreation_ = false;

    std::vector<VkImage> swapchainHandles_;
    std::vector<VkImageView> swapchainViews_;
    std::vector<std::shared_ptr<Image>> swapchainImages_;
    std::vector<VkSemaphore> renderFinishedSemaphores_;
    std::vector<VkFence> presentFences_;
    std::vector<bool> presentFenceArmed_;
    std::vector<VkSemaphore> acquireSemaphores_;
    size_t acquireSlot_ = 0;
    uint32_t acquiredIndex_ = 0;
    VkSemaphore activeAcquireSemaphore_ = VK_NULL_HANDLE;
    bool hasAcquiredImage_ = false;
    int32_t firstPresentedIndex_ = -1;
    bool currentGenerationClearedOld_ = false;
    std::vector<RetiredSwapchain> retiredSwapchains_;

    ShaderModule rotateVert_;
    ShaderModule rotateFrag_;
    VkDescriptorSetLayout rotateSetLayout_ = VK_NULL_HANDLE;
    VkPipelineLayout rotatePipelineLayout_ = VK_NULL_HANDLE;
    std::unordered_map<uint32_t, RotatePipeline> rotatePipelines_;
    bool initializedRotate_ = false;
    bool loggedFenceMode_ = false;
    DiagnosticGate gate_;
};
#endif

} // namespace ipr::vulkan
