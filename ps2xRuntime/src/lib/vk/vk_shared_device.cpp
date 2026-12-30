#include "vk_shared_device.h"

#include "runtime/gs/gs_ray_tracing.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

namespace mokvk
{
    namespace
    {
        std::mutex g_mutex;
        std::weak_ptr<SharedDevice> g_shared;

        bool hasExt(const std::vector<VkExtensionProperties> &list, const char *name)
        {
            for (const VkExtensionProperties &e : list)
                if (std::strcmp(e.extensionName, name) == 0)
                    return true;
            return false;
        }

        VKAPI_ATTR VkBool32 VKAPI_CALL onMessage(VkDebugUtilsMessageSeverityFlagBitsEXT, VkDebugUtilsMessageTypeFlagsEXT, const VkDebugUtilsMessengerCallbackDataEXT *data, void *)
        {
            logf("validation: %s", data && data->pMessage ? data->pMessage : "?");
            return VK_FALSE;
        }

        // Null when the GPU can run the GS renderer, else what it lacks.
        const char *lacks(VkPhysicalDevice pd)
        {
            VkPhysicalDeviceProperties2 p{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
            vkGetPhysicalDeviceProperties2(pd, &p);
            if (p.properties.apiVersion < VK_API_VERSION_1_3)
                return "Vulkan 1.3";
            if (p.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU)
                return "a real GPU";
            VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
            VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &f13};
            VkPhysicalDeviceFeatures2 f{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f12};
            vkGetPhysicalDeviceFeatures2(pd, &f);
            if (!f.features.shaderFloat64 || !f.features.shaderInt64)
                return "double precision or 64-bit integers in shaders";
            if (!f13.synchronization2 || !f13.dynamicRendering || !f12.timelineSemaphore)
                return "synchronization2, dynamic rendering or timeline semaphores";
            const VkPhysicalDeviceLimits &l = p.properties.limits;
            if (l.maxComputeWorkGroupInvocations < 256u || l.maxComputeWorkGroupSize[0] < 16u || l.maxComputeWorkGroupSize[1] < 16u ||
                l.maxComputeSharedMemorySize < 10240u || l.maxStorageBufferRange < (64u << 20))
                return "large enough compute groups or buffers";
            uint32_t n = 0;
            vkEnumerateDeviceExtensionProperties(pd, nullptr, &n, nullptr);
            std::vector<VkExtensionProperties> exts(n);
            vkEnumerateDeviceExtensionProperties(pd, nullptr, &n, exts.data());
            if (!hasExt(exts, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME))
                return "VK_KHR_push_descriptor";
            return nullptr;
        }

        uint64_t localHeap(const VkPhysicalDeviceMemoryProperties &m)
        {
            uint64_t best = 0;
            for (uint32_t i = 0; i < m.memoryHeapCount; ++i)
                if ((m.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && m.memoryHeaps[i].size > best)
                    best = m.memoryHeaps[i].size;
            return best;
        }

        bool build(SharedDevice &d, bool wantValidation)
        {
            const double t0 = nowMs();
            if (volkInitialize() != VK_SUCCESS || volkGetInstanceVersion() < VK_API_VERSION_1_3)
            {
                logf("no Vulkan 1.3 loader");
                return false;
            }
            uint32_t n = 0;
            vkEnumerateInstanceExtensionProperties(nullptr, &n, nullptr);
            std::vector<VkExtensionProperties> iexts(n);
            vkEnumerateInstanceExtensionProperties(nullptr, &n, iexts.data());
            std::vector<const char *> exts, layers;
            const bool surface = hasExt(iexts, VK_KHR_SURFACE_EXTENSION_NAME) && hasExt(iexts, VK_KHR_WIN32_SURFACE_EXTENSION_NAME);
            if (surface)
            {
                exts.push_back(VK_KHR_SURFACE_EXTENSION_NAME);
                exts.push_back(VK_KHR_WIN32_SURFACE_EXTENSION_NAME);
                d.colorspaceExt = hasExt(iexts, VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME);
                if (d.colorspaceExt)
                    exts.push_back(VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME);
            }
            if (wantValidation)
            {
                vkEnumerateInstanceLayerProperties(&n, nullptr);
                std::vector<VkLayerProperties> have(n);
                vkEnumerateInstanceLayerProperties(&n, have.data());
                for (const VkLayerProperties &l : have)
                    d.validation = d.validation || std::strcmp(l.layerName, "VK_LAYER_KHRONOS_validation") == 0;
                d.validation = d.validation && hasExt(iexts, VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
                if (d.validation)
                {
                    layers.push_back("VK_LAYER_KHRONOS_validation");
                    exts.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
                }
                else
                    logf("validation requested but VK_LAYER_KHRONOS_validation is not installed (LunarG SDK)");
            }
            VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
            app.pApplicationName = "Mark of Kri";
            app.pEngineName = "ps2xRuntime";
            app.apiVersion = VK_API_VERSION_1_3;
            VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
            ici.pApplicationInfo = &app;
            ici.enabledExtensionCount = static_cast<uint32_t>(exts.size());
            ici.ppEnabledExtensionNames = exts.data();
            ici.enabledLayerCount = static_cast<uint32_t>(layers.size());
            ici.ppEnabledLayerNames = layers.data();
            MOKVK_CHECK(vkCreateInstance(&ici, nullptr, &d.instance));
            volkLoadInstanceOnly(d.instance);
            if (d.validation)
            {
                VkDebugUtilsMessengerCreateInfoEXT mci{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
                mci.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
                mci.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT;
                mci.pfnUserCallback = onMessage;
                vkCreateDebugUtilsMessengerEXT(d.instance, &mci, nullptr, &d.messenger);
            }

            // The GPU with the most memory of its own, as the Direct3D renderer picks it.
            vkEnumeratePhysicalDevices(d.instance, &n, nullptr);
            std::vector<VkPhysicalDevice> gpus(n);
            vkEnumeratePhysicalDevices(d.instance, &n, gpus.data());
            bool bestDiscrete = false;
            for (VkPhysicalDevice pd : gpus)
            {
                VkPhysicalDeviceProperties props{};
                vkGetPhysicalDeviceProperties(pd, &props);
                if (const char *what = lacks(pd))
                {
                    logf("%s cannot run the GS renderer: it lacks %s", props.deviceName, what);
                    continue;
                }
                VkPhysicalDeviceMemoryProperties mem{};
                vkGetPhysicalDeviceMemoryProperties(pd, &mem);
                const bool isDiscrete = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU; // integrated ones report shared memory
                if (d.physical && (bestDiscrete > isDiscrete || (bestDiscrete == isDiscrete && localHeap(mem) <= d.localBytes)))
                    continue;
                d.physical = pd;
                d.props = props;
                d.memory = mem;
                d.localBytes = localHeap(mem);
                bestDiscrete = isDiscrete;
            }
            if (!d.physical)
                return false;
            VkPhysicalDeviceIDProperties idp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
            VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &idp};
            vkGetPhysicalDeviceProperties2(d.physical, &p2);
            std::memcpy(d.deviceUUID, idp.deviceUUID, VK_UUID_SIZE);
            if (idp.deviceLUIDValid)
                std::memcpy(&d.luid, idp.deviceLUID, sizeof(d.luid));

            // Queues. The native pass, whose results the GS thread waits for, gets one of the graphics family, and the long
            // high-resolution pass a compute-only one: two compute-only queues take turns, and read-backs then wait 3 times longer.
            // A GPU with a single graphics queue, which is the window's, runs both on compute-only ones (AMD's are said to be so).
            // To compare: PS2X_GS_VK_QUEUES=async (both compute-only) or graphics (both in the graphics family); single: as on
            // a GPU with one graphics queue and two compute-only ones.
            vkGetPhysicalDeviceQueueFamilyProperties(d.physical, &n, nullptr);
            std::vector<VkQueueFamilyProperties> qf(n);
            vkGetPhysicalDeviceQueueFamilyProperties(d.physical, &n, qf.data());
            uint32_t gfx = UINT32_MAX, comp = UINT32_MAX;
            for (uint32_t i = 0; i < n; ++i)
            {
                if ((qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (qf[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && gfx == UINT32_MAX)
                    gfx = i;
                if (!(qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (qf[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && qf[i].timestampValidBits != 0u && comp == UINT32_MAX)
                    comp = i;
            }
            if (gfx == UINT32_MAX)
            {
                logf("no graphics and compute queue");
                return false;
            }
            const char *wantQueues = std::getenv("PS2X_GS_VK_QUEUES");
            if (wantQueues && std::strcmp(wantQueues, "graphics") == 0)
                comp = UINT32_MAX;
            if (wantQueues && std::strcmp(wantQueues, "single") == 0)
            {
                qf[gfx].queueCount = 1u;
                if (comp != UINT32_MAX)
                    qf[comp].queueCount = std::min(qf[comp].queueCount, 2u);
            }
            const bool split = qf[gfx].queueCount > 1u && !(wantQueues && std::strcmp(wantQueues, "async") == 0);
            uint32_t family[2], index[2];
            const uint32_t compCount = comp == UINT32_MAX ? 0u : split ? 1u : qf[comp].queueCount;
            uint32_t gfxUsed = 1u;
            for (uint32_t i = 0; i < 2u; ++i)
            {
                // The high-resolution pass gets a compute-only queue first; the native pass takes what is left.
                const uint32_t which = 1u - i;
                if (i < compCount)
                    family[which] = comp, index[which] = i;
                else if (gfxUsed < qf[gfx].queueCount)
                    family[which] = gfx, index[which] = gfxUsed++;
                else
                {
                    logf("%s has too few queues for the GS renderer", d.props.deviceName);
                    return false;
                }
            }
            d.asyncCompute = compCount >= 1u;

            // The second renderer's queues: of the same family as the game's where there are more, else of the other one.
            // PS2X_HFPS_QUEUES=shared: the game's own, to compare.
            uint32_t compUsed = compCount < 2u ? compCount : 2u;
            const uint32_t gameGfx = gfxUsed, gameComp = compUsed;
            const char *hfpsQueues = std::getenv("PS2X_HFPS_QUEUES");
            uint32_t secondFamily[2] = {}, secondIndex[2] = {};
            bool ownQueues = !(hfpsQueues && std::strcmp(hfpsQueues, "shared") == 0);
            for (uint32_t i = 0; ownQueues && i < 2u; ++i)
            {
                const auto take = [&](uint32_t from, uint32_t &used) {
                    if (from == UINT32_MAX || used >= qf[from].queueCount)
                        return false;
                    secondFamily[i] = from;
                    secondIndex[i] = used++;
                    return true;
                };
                ownQueues = family[i] == gfx ? take(gfx, gfxUsed) || take(comp, compUsed) : take(comp, compUsed) || take(gfx, gfxUsed);
            }
            if (!ownQueues)
                gfxUsed = gameGfx, compUsed = gameComp;

            vkEnumerateDeviceExtensionProperties(d.physical, nullptr, &n, nullptr);
            std::vector<VkExtensionProperties> dexts(n);
            vkEnumerateDeviceExtensionProperties(d.physical, nullptr, &n, dexts.data());
            std::vector<const char *> dev = {VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME};
            d.canPresent = surface && hasExt(dexts, VK_KHR_SWAPCHAIN_EXTENSION_NAME) && vkGetPhysicalDeviceWin32PresentationSupportKHR(d.physical, gfx);
            if (d.canPresent)
                dev.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
            d.externalMemoryWin32 = hasExt(dexts, VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME);
            if (d.externalMemoryWin32)
                dev.push_back(VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME);
            d.hdrMetadata = d.canPresent && hasExt(dexts, VK_EXT_HDR_METADATA_EXTENSION_NAME);
            if (d.hdrMetadata)
                dev.push_back(VK_EXT_HDR_METADATA_EXTENSION_NAME);

            VkPhysicalDeviceVulkan13Features e13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
            e13.dynamicRendering = VK_TRUE;
            e13.synchronization2 = VK_TRUE;
            VkPhysicalDeviceVulkan12Features e12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &e13};
            e12.timelineSemaphore = VK_TRUE;
            VkPhysicalDeviceFeatures2 e{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &e12};
            e.features.shaderFloat64 = VK_TRUE;
            e.features.shaderInt64 = VK_TRUE;
            // For FSR frame generation (fg/); the renderers do without.
            VkPhysicalDeviceVulkan11Properties p11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES};
            VkPhysicalDeviceProperties2 fgProps{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &p11};
            vkGetPhysicalDeviceProperties2(d.physical, &fgProps);
            constexpr VkSubgroupFeatureFlags groups = VK_SUBGROUP_FEATURE_BASIC_BIT | VK_SUBGROUP_FEATURE_ARITHMETIC_BIT | VK_SUBGROUP_FEATURE_QUAD_BIT;
            VkPhysicalDeviceFeatures have{};
            vkGetPhysicalDeviceFeatures(d.physical, &have);
            d.frameGeneration = have.shaderStorageImageExtendedFormats && have.shaderStorageImageReadWithoutFormat && have.shaderStorageImageWriteWithoutFormat &&
                                (p11.subgroupSupportedOperations & groups) == groups;
            e.features.shaderStorageImageExtendedFormats = e.features.shaderStorageImageReadWithoutFormat = e.features.shaderStorageImageWriteWithoutFormat =
                d.frameGeneration ? VK_TRUE : VK_FALSE;

            VkPhysicalDeviceRayQueryFeaturesKHR rayQuery{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
            VkPhysicalDeviceAccelerationStructureFeaturesKHR rayScene{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR, &rayQuery};
            // PS2X_RT_NO_DEVICE: as on a GPU without ray queries, for testing.
            bool canTrace = false;
            if (!std::getenv("PS2X_RT_NO_DEVICE") && hasExt(dexts, VK_KHR_RAY_QUERY_EXTENSION_NAME) && hasExt(dexts, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) &&
                hasExt(dexts, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME))
            {
                VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &rayScene};
                VkPhysicalDeviceFeatures2 f{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f12};
                vkGetPhysicalDeviceFeatures2(d.physical, &f);
                canTrace = rayQuery.rayQuery && rayScene.accelerationStructure && f12.bufferDeviceAddress;
            }
            d.rayQuery = canTrace && gsrt::prepare();
            gsrt::g_support.store(d.rayQuery ? gsrt::kReady : canTrace ? gsrt::kNextStart : gsrt::kNone);
            if (d.rayQuery)
            {
                for (const char *name : {VK_KHR_RAY_QUERY_EXTENSION_NAME, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME})
                    dev.push_back(name);
                rayScene = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR, &rayQuery}; // only what is used
                rayScene.accelerationStructure = VK_TRUE;
                e12.bufferDeviceAddress = VK_TRUE;
                e13.pNext = &rayScene;
            }

            std::vector<uint32_t> counts(qf.size(), 0u);
            counts[gfx] = gfxUsed;
            if (comp != UINT32_MAX)
                counts[comp] = compUsed;
            // The game's queues come first in each family.
            float prioGfx[8], prioComp[8];
            for (uint32_t i = 0; i < 8u; ++i)
                prioGfx[i] = i < gameGfx ? 1.0f : 0.0f, prioComp[i] = i < gameComp ? 1.0f : 0.0f;
            std::vector<VkDeviceQueueCreateInfo> qcis;
            for (uint32_t i = 0; i < counts.size(); ++i)
                if (counts[i] != 0u)
                {
                    VkDeviceQueueCreateInfo q{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
                    q.queueFamilyIndex = i;
                    q.queueCount = counts[i];
                    q.pQueuePriorities = i == gfx ? prioGfx : prioComp;
                    qcis.push_back(q);
                }
            VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &e};
            dci.queueCreateInfoCount = static_cast<uint32_t>(qcis.size());
            dci.pQueueCreateInfos = qcis.data();
            dci.enabledExtensionCount = static_cast<uint32_t>(dev.size());
            dci.ppEnabledExtensionNames = dev.data();
            MOKVK_CHECK(vkCreateDevice(d.physical, &dci, nullptr, &d.device));
            volkLoadDevice(d.device);
            d.graphicsFamily = gfx;
            vkGetDeviceQueue(d.device, gfx, 0, &d.graphicsQueue);
            for (uint32_t i = 0; i < 2u; ++i)
            {
                d.computeFamily[i] = family[i];
                vkGetDeviceQueue(d.device, family[i], index[i], &d.computeQueue[i]);
                if (ownQueues)
                {
                    d.secondQueue[i] = 2u + i;
                    d.computeFamily[2u + i] = secondFamily[i];
                    vkGetDeviceQueue(d.device, secondFamily[i], secondIndex[i], &d.computeQueue[2u + i]);
                }
            }
            if (ownQueues)
                logf("queues for the extra pictures: %u.%u (native) %u.%u (high resolution)", secondFamily[0], secondIndex[0], secondFamily[1], secondIndex[1]);
            else
                logf("the extra pictures share the game's GS queues");
            logf("shared device: %s, driver 0x%08x, graphics family %u, GS queues %u.%u (native) %u.%u (high resolution)%s, validation %d (%.1f ms)", d.props.deviceName,
                 d.props.driverVersion, gfx, family[0], index[0], family[1], index[1], d.asyncCompute ? ", async compute" : "", d.validation, nowMs() - t0);
            return true;
        }
    }

    SharedDevice::~SharedDevice()
    {
        if (device)
        {
            vkDeviceWaitIdle(device); // the last user is gone: nobody submits any more
            vkDestroyDevice(device, nullptr);
        }
        if (messenger)
            vkDestroyDebugUtilsMessengerEXT(instance, messenger, nullptr);
        if (instance)
            vkDestroyInstance(instance, nullptr);
    }

    std::shared_ptr<SharedDevice> acquireSharedDevice(bool wantValidation)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (std::shared_ptr<SharedDevice> d = g_shared.lock())
            return d;
        auto d = std::make_shared<SharedDevice>();
        if (!build(*d, wantValidation))
            return nullptr;
        g_shared = d;
        return d;
    }

    std::shared_ptr<SharedDevice> currentSharedDevice()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        return g_shared.lock();
    }
}
