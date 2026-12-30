#pragma once
// Swapchain on the child HWND: SDR B8G8R8A8_UNORM/SRGB_NONLINEAR or HDR scRGB R16G16B16A16_SFLOAT +
// EXTENDED_SRGB_LINEAR; FIFO (vsync) vs MAILBOX/IMMEDIATE; recreate on resize/out-of-date.
#include "vk_context.h"

#include <vector>

namespace mokvk
{
    struct Swapchain
    {
        VkSurfaceKHR surface = VK_NULL_HANDLE;
        VkSwapchainKHR swapchain = VK_NULL_HANDLE;
        VkFormat format = VK_FORMAT_UNDEFINED;
        VkColorSpaceKHR colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
        VkPresentModeKHR presentMode = VK_PRESENT_MODE_FIFO_KHR;
        VkExtent2D extent{};
        bool hdr = false;
        bool createFailed = false; // the last create() failed with an error (not just a zero-size window)
        bool hdrSupported = false; // the surface lists scRGB FP16 (Windows HDR on, or driver allows it)
        std::vector<VkImage> images;
        std::vector<VkImageView> views;
        std::vector<VkSemaphore> renderDone; // one per image (signalled by the frame's submit, waited by present)

        bool createSurface(Context &ctx, void *hwnd);
        // Creates or recreates; returns false if the window has zero size (not an error: try again later).
        bool create(Context &ctx, uint32_t width, uint32_t height, bool vsync, bool wantHdr);
        void destroySwapchain(Context &ctx);
        void destroy(Context &ctx);
    };

    const char *presentModeName(VkPresentModeKHR m);
}
