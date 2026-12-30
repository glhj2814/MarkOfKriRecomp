#pragma once
// Vulkan instance + device on the GPU picked by LUID (the GS renderer's D3D11 adapter), VMA allocator.
#include "vk_common.h"

#include <vk_mem_alloc.h>

#include <memory>

namespace mokvk
{
    struct SharedDevice;

    struct Context
    {
        // The GS renderer's device when it draws with Vulkan: instance and device are then its, and only the queue is ours.
        std::shared_ptr<SharedDevice> shared;
        VkInstance instance = VK_NULL_HANDLE;
        VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE;
        VkPhysicalDevice physical = VK_NULL_HANDLE;
        VkDevice device = VK_NULL_HANDLE;
        VkQueue queue = VK_NULL_HANDLE; // graphics + present
        uint32_t queueFamily = 0;
        VmaAllocator allocator = VK_NULL_HANDLE;
        VkPhysicalDeviceProperties props{};
        uint8_t deviceUUID[VK_UUID_SIZE] = {};
        uint64_t luid = 0;
        bool luidValid = false;
        bool validation = false;
        bool colorspaceExt = false;   // VK_EXT_swapchain_colorspace (scRGB / HDR10 colour spaces)
        bool hdrMetadata = false;     // VK_EXT_hdr_metadata
        bool externalMemoryWin32 = false;

        // wantLuid 0 = first discrete GPU (else first GPU).
        bool create(uint64_t wantLuid, bool wantValidation);
        void destroy();
        void waitIdle(); // for this context's work (the whole device only when it is ours alone)
    };
}
