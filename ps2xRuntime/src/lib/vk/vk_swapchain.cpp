#include "vk_swapchain.h"

#include <algorithm>
#include <windows.h>

namespace mokvk
{
    const char *presentModeName(VkPresentModeKHR m)
    {
        switch (m)
        {
        case VK_PRESENT_MODE_IMMEDIATE_KHR:
            return "IMMEDIATE";
        case VK_PRESENT_MODE_MAILBOX_KHR:
            return "MAILBOX";
        case VK_PRESENT_MODE_FIFO_KHR:
            return "FIFO";
        case VK_PRESENT_MODE_FIFO_RELAXED_KHR:
            return "FIFO_RELAXED";
        default:
            return "?";
        }
    }

    bool Swapchain::createSurface(Context &ctx, void *hwnd)
    {
        VkWin32SurfaceCreateInfoKHR sci{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
        sci.hinstance = GetModuleHandleW(nullptr);
        sci.hwnd = static_cast<HWND>(hwnd);
        MOKVK_CHECK(vkCreateWin32SurfaceKHR(ctx.instance, &sci, nullptr, &surface));
        VkBool32 ok = VK_FALSE;
        vkGetPhysicalDeviceSurfaceSupportKHR(ctx.physical, ctx.queueFamily, surface, &ok);
        if (!ok)
        {
            logf("the queue family cannot present to this window");
            return false;
        }
        return true;
    }

    void Swapchain::destroySwapchain(Context &ctx)
    {
        for (VkImageView v : views)
            vkDestroyImageView(ctx.device, v, nullptr);
        for (VkSemaphore s : renderDone)
            vkDestroySemaphore(ctx.device, s, nullptr);
        views.clear();
        renderDone.clear();
        images.clear();
        if (swapchain)
            vkDestroySwapchainKHR(ctx.device, swapchain, nullptr);
        swapchain = VK_NULL_HANDLE;
    }

    void Swapchain::destroy(Context &ctx)
    {
        destroySwapchain(ctx);
        if (surface)
            vkDestroySurfaceKHR(ctx.instance, surface, nullptr);
        surface = VK_NULL_HANDLE;
    }

    bool Swapchain::create(Context &ctx, uint32_t width, uint32_t height, bool vsync, bool wantHdr)
    {
        createFailed = true; // until the end, or a zero-size window
        VkSurfaceCapabilitiesKHR caps{};
        MOKVK_CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(ctx.physical, surface, &caps));
        VkExtent2D ext = caps.currentExtent;
        if (ext.width == 0xFFFFFFFFu)
        {
            ext.width = std::clamp(width, caps.minImageExtent.width, caps.maxImageExtent.width);
            ext.height = std::clamp(height, caps.minImageExtent.height, caps.maxImageExtent.height);
        }
        if (ext.width == 0 || ext.height == 0)
        {
            createFailed = false;
            return false;
        }

        uint32_t n = 0;
        vkGetPhysicalDeviceSurfaceFormatsKHR(ctx.physical, surface, &n, nullptr);
        std::vector<VkSurfaceFormatKHR> formats(n);
        vkGetPhysicalDeviceSurfaceFormatsKHR(ctx.physical, surface, &n, formats.data());
        VkSurfaceFormatKHR sdr{VK_FORMAT_UNDEFINED, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR}, scrgb = sdr;
        for (const VkSurfaceFormatKHR &f : formats)
        {
            if (f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR && (f.format == VK_FORMAT_B8G8R8A8_UNORM || f.format == VK_FORMAT_R8G8B8A8_UNORM) &&
                sdr.format != VK_FORMAT_B8G8R8A8_UNORM)
                sdr = f;
            if (f.colorSpace == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT && f.format == VK_FORMAT_R16G16B16A16_SFLOAT)
                scrgb = f;
        }
        if (sdr.format == VK_FORMAT_UNDEFINED && !formats.empty())
            sdr = formats[0];
        hdrSupported = scrgb.format != VK_FORMAT_UNDEFINED;
        const VkSurfaceFormatKHR pick = (wantHdr && hdrSupported) ? scrgb : sdr;
        if (wantHdr && !hdrSupported)
            logf("HDR requested but the surface lists no R16G16B16A16_SFLOAT + EXTENDED_SRGB_LINEAR (Windows HDR off?)");

        vkGetPhysicalDeviceSurfacePresentModesKHR(ctx.physical, surface, &n, nullptr);
        std::vector<VkPresentModeKHR> modes(n);
        vkGetPhysicalDeviceSurfacePresentModesKHR(ctx.physical, surface, &n, modes.data());
        VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
        if (!vsync)
        {
            if (std::find(modes.begin(), modes.end(), VK_PRESENT_MODE_MAILBOX_KHR) != modes.end())
                mode = VK_PRESENT_MODE_MAILBOX_KHR;
            else if (std::find(modes.begin(), modes.end(), VK_PRESENT_MODE_IMMEDIATE_KHR) != modes.end())
                mode = VK_PRESENT_MODE_IMMEDIATE_KHR;
        }

        uint32_t count = std::max(3u, caps.minImageCount); // composed by DWM in a child window: 3 avoids stalls
        if (caps.maxImageCount)
            count = std::min(count, caps.maxImageCount);

        VkSwapchainCreateInfoKHR ci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
        ci.surface = surface;
        ci.minImageCount = count;
        ci.imageFormat = pick.format;
        ci.imageColorSpace = pick.colorSpace;
        ci.imageExtent = ext;
        ci.imageArrayLayers = 1;
        ci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ci.preTransform = caps.currentTransform;
        ci.compositeAlpha = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
                                                                                                 : VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
        ci.presentMode = mode;
        ci.clipped = VK_TRUE;
        ci.oldSwapchain = swapchain;
        VkSwapchainKHR fresh = VK_NULL_HANDLE;
        const VkResult r = vkCreateSwapchainKHR(ctx.device, &ci, nullptr, &fresh);
        destroySwapchain(ctx); // retires the old one (its images are no longer in use: callers wait idle first)
        if (r != VK_SUCCESS)
        {
            logf("vkCreateSwapchainKHR failed: %s", resultName(r));
            return false;
        }
        swapchain = fresh;
        format = pick.format;
        colorSpace = pick.colorSpace;
        presentMode = mode;
        extent = ext;
        hdr = pick.colorSpace == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT;

        vkGetSwapchainImagesKHR(ctx.device, swapchain, &n, nullptr);
        images.resize(n);
        vkGetSwapchainImagesKHR(ctx.device, swapchain, &n, images.data());
        views.resize(n);
        renderDone.resize(n);
        for (uint32_t i = 0; i < n; ++i)
        {
            VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            vci.image = images[i];
            vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
            vci.format = format;
            vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            MOKVK_CHECK(vkCreateImageView(ctx.device, &vci, nullptr, &views[i]));
            VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
            MOKVK_CHECK(vkCreateSemaphore(ctx.device, &sci, nullptr, &renderDone[i]));
        }

        if (hdr && ctx.hdrMetadata)
        {
            // Rec.709 primaries, D65. Only a hint: the picture is absolute scRGB, already mapped to the peak setting.
            VkHdrMetadataEXT md{VK_STRUCTURE_TYPE_HDR_METADATA_EXT};
            md.displayPrimaryRed = {0.640f, 0.330f};
            md.displayPrimaryGreen = {0.300f, 0.600f};
            md.displayPrimaryBlue = {0.150f, 0.060f};
            md.whitePoint = {0.3127f, 0.3290f};
            md.maxLuminance = 1000.0f;
            md.minLuminance = 0.001f;
            md.maxContentLightLevel = 1000.0f;
            md.maxFrameAverageLightLevel = 200.0f;
            vkSetHdrMetadataEXT(ctx.device, 1, &swapchain, &md);
        }
        logf("swapchain %ux%u, %u images, %s, %s, %s", ext.width, ext.height, n,
             format == VK_FORMAT_R16G16B16A16_SFLOAT ? "R16G16B16A16_SFLOAT" : (format == VK_FORMAT_B8G8R8A8_UNORM ? "B8G8R8A8_UNORM" : "other"),
             hdr ? "scRGB (EXTENDED_SRGB_LINEAR)" : "SRGB_NONLINEAR", presentModeName(mode));
        createFailed = false;
        return true;
    }
}
