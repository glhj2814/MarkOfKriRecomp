// Compile-only: src/pc_check/vk_min.h against the official Vulkan headers (CMake option MOK_VULKAN_HEADERS).
#include "../src/pc_check/vk_min.h"
#include <vulkan/vulkan_core.h>
#define SAME(a, b) static_assert(static_cast<unsigned long long>(a) == static_cast<unsigned long long>(b), #a)
using namespace vkmin;
SAME(kApplicationInfo, VK_STRUCTURE_TYPE_APPLICATION_INFO); SAME(kInstanceCreateInfo, VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO);
SAME(kDeviceQueueCreateInfo, VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO); SAME(kDeviceCreateInfo, VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO);
SAME(kVulkan11Properties, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES);
SAME(kVulkan12Features, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES); SAME(kVulkan13Features, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES);
SAME(kFeatures2, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2); SAME(kProperties2, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2);
SAME(kAccelerationFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR);
SAME(kRayQueryFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR);
SAME(sizeof(ApplicationInfo), sizeof(VkApplicationInfo)); SAME(offsetof(ApplicationInfo, api), offsetof(VkApplicationInfo, apiVersion));
SAME(sizeof(InstanceCreateInfo), sizeof(VkInstanceCreateInfo)); SAME(offsetof(InstanceCreateInfo, extCount), offsetof(VkInstanceCreateInfo, enabledExtensionCount));
SAME(offsetof(InstanceCreateInfo, exts), offsetof(VkInstanceCreateInfo, ppEnabledExtensionNames));
SAME(sizeof(QueueCreateInfo), sizeof(VkDeviceQueueCreateInfo)); SAME(offsetof(QueueCreateInfo, family), offsetof(VkDeviceQueueCreateInfo, queueFamilyIndex));
SAME(offsetof(QueueCreateInfo, priorities), offsetof(VkDeviceQueueCreateInfo, pQueuePriorities));
SAME(sizeof(DeviceCreateInfo), sizeof(VkDeviceCreateInfo)); SAME(offsetof(DeviceCreateInfo, queueInfos), offsetof(VkDeviceCreateInfo, pQueueCreateInfos));
SAME(offsetof(DeviceCreateInfo, extCount), offsetof(VkDeviceCreateInfo, enabledExtensionCount)); SAME(offsetof(DeviceCreateInfo, exts), offsetof(VkDeviceCreateInfo, ppEnabledExtensionNames));
SAME(sizeof(Extension), sizeof(VkExtensionProperties)); SAME(sizeof(QueueFamily), sizeof(VkQueueFamilyProperties));
SAME(offsetof(QueueFamily, timestampBits), offsetof(VkQueueFamilyProperties, timestampValidBits));
SAME(sizeof(Memory), sizeof(VkPhysicalDeviceMemoryProperties)); SAME(offsetof(Memory, heaps), offsetof(VkPhysicalDeviceMemoryProperties, memoryHeaps));
constexpr size_t P = offsetof(VkPhysicalDeviceProperties2, properties), F = offsetof(VkPhysicalDeviceFeatures2, features);
constexpr size_t L = P + offsetof(VkPhysicalDeviceProperties, limits);
SAME(kApi, P + offsetof(VkPhysicalDeviceProperties, apiVersion)); SAME(kDriver, P + offsetof(VkPhysicalDeviceProperties, driverVersion));
SAME(kVendor, P + offsetof(VkPhysicalDeviceProperties, vendorID)); SAME(kDevice, P + offsetof(VkPhysicalDeviceProperties, deviceID));
SAME(kType, P + offsetof(VkPhysicalDeviceProperties, deviceType)); SAME(kName, P + offsetof(VkPhysicalDeviceProperties, deviceName)); SAME(kLimits, L);
SAME(kStorageRange, L + offsetof(VkPhysicalDeviceLimits, maxStorageBufferRange)); SAME(kSharedMemory, L + offsetof(VkPhysicalDeviceLimits, maxComputeSharedMemorySize));
SAME(kInvocations, L + offsetof(VkPhysicalDeviceLimits, maxComputeWorkGroupInvocations)); SAME(kGroupSize, L + offsetof(VkPhysicalDeviceLimits, maxComputeWorkGroupSize));
SAME(kExtendedFormats, F + offsetof(VkPhysicalDeviceFeatures, shaderStorageImageExtendedFormats));
SAME(kReadWithoutFormat, F + offsetof(VkPhysicalDeviceFeatures, shaderStorageImageReadWithoutFormat));
SAME(kWriteWithoutFormat, F + offsetof(VkPhysicalDeviceFeatures, shaderStorageImageWriteWithoutFormat));
SAME(kFloat64, F + offsetof(VkPhysicalDeviceFeatures, shaderFloat64)); SAME(kInt64, F + offsetof(VkPhysicalDeviceFeatures, shaderInt64));
SAME(kTimeline, offsetof(VkPhysicalDeviceVulkan12Features, timelineSemaphore)); SAME(kBufferAddress, offsetof(VkPhysicalDeviceVulkan12Features, bufferDeviceAddress));
SAME(kSync2, offsetof(VkPhysicalDeviceVulkan13Features, synchronization2)); SAME(kDynamicRendering, offsetof(VkPhysicalDeviceVulkan13Features, dynamicRendering));
SAME(kLuid, offsetof(VkPhysicalDeviceVulkan11Properties, deviceLUID)); SAME(kLuidValid, offsetof(VkPhysicalDeviceVulkan11Properties, deviceLUIDValid));
SAME(kSubgroupOps, offsetof(VkPhysicalDeviceVulkan11Properties, subgroupSupportedOperations));
SAME(kSubgroups, VK_SUBGROUP_FEATURE_BASIC_BIT | VK_SUBGROUP_FEATURE_ARITHMETIC_BIT | VK_SUBGROUP_FEATURE_QUAD_BIT);
SAME(kFirstFlag, offsetof(VkPhysicalDeviceRayQueryFeaturesKHR, rayQuery)); SAME(kFirstFlag, offsetof(VkPhysicalDeviceAccelerationStructureFeaturesKHR, accelerationStructure));
static_assert(sizeof(Block) >= sizeof(VkPhysicalDeviceProperties2));
