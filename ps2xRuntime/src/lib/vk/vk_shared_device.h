#pragma once
// One Vulkan instance and device for the whole process, used by the GS renderer (gs_vk_raster.cpp) and, when it exists,
// by the presenter (Context::create adopts it), so that the pictures go from one to the other without a second API or device.
//
// Threads: the graphics queue is the presenter's (window thread) and nobody else's. The two compute queues are the GS
// renderers': the game's own (GS thread) and the second one that draws extra pictures (mok_high_fps.cpp, its worker), so
// every use of them holds computeMutex. Nobody may call vkDeviceWaitIdle on this device (it touches every queue): wait for your own queue.
#include "vk_common.h"

#include <memory>
#include <mutex>

namespace mokvk
{
    struct SharedDevice
    {
        VkInstance instance = VK_NULL_HANDLE;
        VkPhysicalDevice physical = VK_NULL_HANDLE;
        VkDevice device = VK_NULL_HANDLE;
        VkPhysicalDeviceProperties props{};
        VkPhysicalDeviceMemoryProperties memory{};
        uint8_t deviceUUID[VK_UUID_SIZE] = {};
        uint64_t luid = 0;
        uint64_t localBytes = 0; // largest device-local heap

        VkQueue graphicsQueue = VK_NULL_HANDLE;
        uint32_t graphicsFamily = 0;
        bool canPresent = false;
        // Native pass, high-resolution pass; two different queues, neither the graphics queue. Then the same two for the
        // renderer of the extra pictures, with a lower priority; secondQueue says which ones it uses: 2 and 3, or 0 and 1
        // (the game's, under the same mutexes) where the GPU has no more.
        VkQueue computeQueue[4] = {};
        std::mutex computeMutex[4];
        uint32_t computeFamily[4] = {};
        uint32_t secondQueue[2] = {0u, 1u};
        bool asyncCompute = false; // the compute queues are of a family without graphics

        bool colorspaceExt = false, hdrMetadata = false, externalMemoryWin32 = false, validation = false;
        bool rayQuery = false; // switched on: the ray tracing option was on and the device can (gs_vk_rt.inl)
        bool frameGeneration = false; // the shader features fg/vk_frame_gen.cpp needs are switched on
        VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE;

        ~SharedDevice();
    };

    // The existing device, or a new one on the GPU with the most memory. Null (with a line in the log) when this machine lacks
    // something the GS renderer needs. The device lives as long as somebody holds the pointer.
    std::shared_ptr<SharedDevice> acquireSharedDevice(bool wantValidation);
    // The device if there is one; never makes one.
    std::shared_ptr<SharedDevice> currentSharedDevice();
}
