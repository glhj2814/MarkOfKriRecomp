#include "vk_context.h"

#include "vk_presenter.h"
#include "vk_shared_device.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <vector>

namespace mokvk
{
    namespace
    {
        LogFn g_sink = nullptr;

        VKAPI_ATTR VkBool32 VKAPI_CALL debugCallback(VkDebugUtilsMessageSeverityFlagBitsEXT severity, VkDebugUtilsMessageTypeFlagsEXT,
                                                     const VkDebugUtilsMessengerCallbackDataEXT *data, void *)
        {
            if (severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT)
                logf("validation: %s", data && data->pMessage ? data->pMessage : "?");
            return VK_FALSE;
        }

        bool hasExt(const std::vector<VkExtensionProperties> &list, const char *name)
        {
            for (const VkExtensionProperties &e : list)
                if (std::strcmp(e.extensionName, name) == 0)
                    return true;
            return false;
        }

        bool createAllocator(Context &c)
        {
            VmaVulkanFunctions vf{};
            vf.vkGetInstanceProcAddr = vkGetInstanceProcAddr;
            vf.vkGetDeviceProcAddr = vkGetDeviceProcAddr;
            VmaAllocatorCreateInfo aci{};
            aci.vulkanApiVersion = VK_API_VERSION_1_3;
            aci.physicalDevice = c.physical;
            aci.device = c.device;
            aci.instance = c.instance;
            aci.pVulkanFunctions = &vf;
            MOKVK_CHECK(vmaCreateAllocator(&aci, &c.allocator));
            return true;
        }
    }

    void setLogSink(LogFn fn) { g_sink = fn; }

    void logf(const char *fmt, ...)
    {
        char buf[1024];
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(buf, sizeof(buf), fmt, ap);
        va_end(ap);
        if (g_sink)
            g_sink(buf);
        else
            std::fprintf(stderr, "[vk] %s\n", buf);
    }

    const char *resultName(VkResult r)
    {
        switch (r)
        {
#define C(x) \
    case x:  \
        return #x;
            C(VK_SUCCESS) C(VK_NOT_READY) C(VK_TIMEOUT) C(VK_INCOMPLETE) C(VK_SUBOPTIMAL_KHR) C(VK_ERROR_OUT_OF_HOST_MEMORY)
            C(VK_ERROR_OUT_OF_DEVICE_MEMORY) C(VK_ERROR_INITIALIZATION_FAILED) C(VK_ERROR_DEVICE_LOST) C(VK_ERROR_MEMORY_MAP_FAILED)
            C(VK_ERROR_LAYER_NOT_PRESENT) C(VK_ERROR_EXTENSION_NOT_PRESENT) C(VK_ERROR_FEATURE_NOT_PRESENT)
            C(VK_ERROR_INCOMPATIBLE_DRIVER) C(VK_ERROR_FORMAT_NOT_SUPPORTED) C(VK_ERROR_SURFACE_LOST_KHR)
            C(VK_ERROR_NATIVE_WINDOW_IN_USE_KHR) C(VK_ERROR_OUT_OF_DATE_KHR) C(VK_ERROR_INVALID_EXTERNAL_HANDLE)
            C(VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT)
#undef C
        default:
            return "VK_ERROR_?";
        }
    }

    bool Context::create(uint64_t wantLuid, bool wantValidation)
    {
        const double t0 = nowMs();
        if (std::shared_ptr<SharedDevice> s = currentSharedDevice())
        {
            // A second device would replace the functions volk loaded for this one, so it is this one or none.
            if (!s->canPresent || (wantLuid && s->luid != wantLuid))
            {
                logf("the GS renderer's Vulkan device cannot show pictures");
                return false;
            }
            shared = s;
            instance = s->instance;
            physical = s->physical;
            device = s->device;
            queue = s->graphicsQueue;
            queueFamily = s->graphicsFamily;
            props = s->props;
            std::memcpy(deviceUUID, s->deviceUUID, VK_UUID_SIZE);
            luid = s->luid;
            luidValid = true;
            validation = s->validation;
            colorspaceExt = s->colorspaceExt;
            hdrMetadata = s->hdrMetadata;
            externalMemoryWin32 = s->externalMemoryWin32;
            if (!createAllocator(*this))
                return false;
            logf("presenting on the GS renderer's device (%.1f ms)", nowMs() - t0);
            return true;
        }
        if (volkInitialize() != VK_SUCCESS)
        {
            logf("vulkan-1.dll not found (no Vulkan driver)");
            return false;
        }
        const uint32_t loaderVersion = volkGetInstanceVersion();
        if (loaderVersion < VK_API_VERSION_1_3)
        {
            logf("Vulkan loader is %u.%u, 1.3 is needed", VK_API_VERSION_MAJOR(loaderVersion), VK_API_VERSION_MINOR(loaderVersion));
            return false;
        }

        uint32_t n = 0;
        vkEnumerateInstanceExtensionProperties(nullptr, &n, nullptr);
        std::vector<VkExtensionProperties> iexts(n);
        vkEnumerateInstanceExtensionProperties(nullptr, &n, iexts.data());
        vkEnumerateInstanceLayerProperties(&n, nullptr);
        std::vector<VkLayerProperties> layers(n);
        vkEnumerateInstanceLayerProperties(&n, layers.data());

        std::vector<const char *> exts = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME};
        colorspaceExt = hasExt(iexts, VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME);
        if (colorspaceExt)
            exts.push_back(VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME);
        std::vector<const char *> lays;
        if (wantValidation)
        {
            bool found = false;
            for (const VkLayerProperties &l : layers)
                found |= std::strcmp(l.layerName, "VK_LAYER_KHRONOS_validation") == 0;
            if (found && hasExt(iexts, VK_EXT_DEBUG_UTILS_EXTENSION_NAME))
            {
                lays.push_back("VK_LAYER_KHRONOS_validation");
                exts.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
                validation = true;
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
        ici.enabledLayerCount = static_cast<uint32_t>(lays.size());
        ici.ppEnabledLayerNames = lays.data();
        MOKVK_CHECK(vkCreateInstance(&ici, nullptr, &instance));
        volkLoadInstanceOnly(instance);
        if (validation)
        {
            VkDebugUtilsMessengerCreateInfoEXT mci{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
            mci.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
            mci.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                              VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
            mci.pfnUserCallback = debugCallback;
            vkCreateDebugUtilsMessengerEXT(instance, &mci, nullptr, &messenger);
        }

        // ---- physical device by LUID ----
        vkEnumeratePhysicalDevices(instance, &n, nullptr);
        std::vector<VkPhysicalDevice> gpus(n);
        vkEnumeratePhysicalDevices(instance, &n, gpus.data());
        VkPhysicalDevice byLuid = VK_NULL_HANDLE, discrete = VK_NULL_HANDLE, any = VK_NULL_HANDLE;
        for (VkPhysicalDevice pd : gpus)
        {
            VkPhysicalDeviceIDProperties idp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
            VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &idp};
            vkGetPhysicalDeviceProperties2(pd, &p2);
            uint64_t l = 0;
            std::memcpy(&l, idp.deviceLUID, sizeof(l));
            logf("GPU: %s (api %u.%u.%u, LUID %s%016llx)", p2.properties.deviceName, VK_API_VERSION_MAJOR(p2.properties.apiVersion),
                 VK_API_VERSION_MINOR(p2.properties.apiVersion), VK_API_VERSION_PATCH(p2.properties.apiVersion),
                 idp.deviceLUIDValid ? "" : "invalid ", static_cast<unsigned long long>(l));
            if (p2.properties.apiVersion < VK_API_VERSION_1_3)
                continue;
            if (!any)
                any = pd;
            if (!discrete && p2.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU)
                discrete = pd;
            if (wantLuid && idp.deviceLUIDValid && l == wantLuid)
                byLuid = pd;
        }
        if (wantLuid && !byLuid)
        {
            logf("no Vulkan 1.3 device has LUID %016llx (the GS renderer's GPU)", static_cast<unsigned long long>(wantLuid));
            return false;
        }
        physical = byLuid ? byLuid : (discrete ? discrete : any);
        if (!physical)
        {
            logf("no Vulkan 1.3 GPU");
            return false;
        }
        {
            VkPhysicalDeviceIDProperties idp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
            VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &idp};
            vkGetPhysicalDeviceProperties2(physical, &p2);
            props = p2.properties;
            std::memcpy(deviceUUID, idp.deviceUUID, VK_UUID_SIZE);
            std::memcpy(&luid, idp.deviceLUID, sizeof(luid));
            luidValid = idp.deviceLUIDValid == VK_TRUE;
        }

        // ---- queue: graphics (present support is checked against the surface later; on Windows desktop GPUs the
        // graphics family always presents) ----
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &n, nullptr);
        std::vector<VkQueueFamilyProperties> qf(n);
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &n, qf.data());
        bool found = false;
        for (uint32_t i = 0; i < n && !found; ++i)
            if ((qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && vkGetPhysicalDeviceWin32PresentationSupportKHR(physical, i))
            {
                queueFamily = i;
                found = true;
            }
        if (!found)
        {
            logf("no graphics queue that can present");
            return false;
        }

        vkEnumerateDeviceExtensionProperties(physical, nullptr, &n, nullptr);
        std::vector<VkExtensionProperties> dexts(n);
        vkEnumerateDeviceExtensionProperties(physical, nullptr, &n, dexts.data());
        std::vector<const char *> dev = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
        externalMemoryWin32 = hasExt(dexts, VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME);
        if (externalMemoryWin32)
            dev.push_back(VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME);
        hdrMetadata = hasExt(dexts, VK_EXT_HDR_METADATA_EXTENSION_NAME);
        if (hdrMetadata)
            dev.push_back(VK_EXT_HDR_METADATA_EXTENSION_NAME);

        VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
        VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &f13};
        VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f12};
        vkGetPhysicalDeviceFeatures2(physical, &f2);
        if (!f13.dynamicRendering || !f13.synchronization2)
        {
            logf("dynamicRendering/synchronization2 not supported");
            return false;
        }
        VkPhysicalDeviceVulkan13Features e13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
        e13.dynamicRendering = VK_TRUE;
        e13.synchronization2 = VK_TRUE;
        VkPhysicalDeviceVulkan12Features e12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &e13};
        e12.timelineSemaphore = f12.timelineSemaphore;

        const float prio = 1.0f;
        VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        qci.queueFamilyIndex = queueFamily;
        qci.queueCount = 1;
        qci.pQueuePriorities = &prio;
        VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &e12};
        dci.queueCreateInfoCount = 1;
        dci.pQueueCreateInfos = &qci;
        dci.enabledExtensionCount = static_cast<uint32_t>(dev.size());
        dci.ppEnabledExtensionNames = dev.data();
        MOKVK_CHECK(vkCreateDevice(physical, &dci, nullptr, &device));
        volkLoadDevice(device);
        vkGetDeviceQueue(device, queueFamily, 0, &queue);

        if (!createAllocator(*this))
            return false;

        logf("device: %s, driver 0x%08x, LUID %016llx%s, ext-mem-win32 %d, colorspace %d, hdr-metadata %d, validation %d (%.1f ms)",
             props.deviceName, props.driverVersion, static_cast<unsigned long long>(luid), byLuid ? " (matched)" : "",
             externalMemoryWin32, colorspaceExt, hdrMetadata, validation, nowMs() - t0);
        return true;
    }

    void Context::waitIdle()
    {
        if (shared)
            vkQueueWaitIdle(queue);
        else if (device)
            vkDeviceWaitIdle(device);
    }

    void Context::destroy()
    {
        waitIdle();
        if (allocator)
            vmaDestroyAllocator(allocator);
        allocator = VK_NULL_HANDLE;
        if (shared)
        {
            device = VK_NULL_HANDLE;
            instance = VK_NULL_HANDLE;
            queue = VK_NULL_HANDLE;
            shared.reset(); // the GS renderer still has it, or this ends it
            return;
        }
        if (device)
            vkDestroyDevice(device, nullptr);
        device = VK_NULL_HANDLE;
        if (messenger)
            vkDestroyDebugUtilsMessengerEXT(instance, messenger, nullptr);
        messenger = VK_NULL_HANDLE;
        if (instance)
            vkDestroyInstance(instance, nullptr);
        instance = VK_NULL_HANDLE;
    }
}
