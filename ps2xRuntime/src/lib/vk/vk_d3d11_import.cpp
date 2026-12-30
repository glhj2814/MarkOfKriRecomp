#include "vk_d3d11_import.h"

namespace mokvk
{
    namespace
    {
        constexpr VkImageUsageFlags kUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;

        VkResult probeOne(Context &ctx, VkExternalMemoryHandleTypeFlagBits type, bool &importable, bool &dedicatedOnly)
        {
            VkPhysicalDeviceExternalImageFormatInfo ext{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO};
            ext.handleType = type;
            VkPhysicalDeviceImageFormatInfo2 info{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, &ext};
            info.format = VK_FORMAT_R8G8B8A8_UNORM;
            info.type = VK_IMAGE_TYPE_2D;
            info.tiling = VK_IMAGE_TILING_OPTIMAL;
            info.usage = kUsage;
            VkExternalImageFormatProperties extProps{VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
            VkImageFormatProperties2 props{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, &extProps};
            const VkResult r = vkGetPhysicalDeviceImageFormatProperties2(ctx.physical, &info, &props);
            const VkExternalMemoryFeatureFlags f = extProps.externalMemoryProperties.externalMemoryFeatures;
            importable = r == VK_SUCCESS && (f & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT);
            dedicatedOnly = r == VK_SUCCESS && (f & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT);
            return r;
        }

        bool createView(Context &ctx, ImportedImage &s)
        {
            VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            vci.image = s.image;
            vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
            vci.format = VK_FORMAT_R8G8B8A8_UNORM;
            vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            MOKVK_CHECK(vkCreateImageView(ctx.device, &vci, nullptr, &s.view));
            return true;
        }
    }

    ImportSupport probeD3D11Import(Context &ctx)
    {
        ImportSupport s;
        if (!ctx.externalMemoryWin32)
        {
            logf("D3D11 import: VK_KHR_external_memory_win32 missing");
            return s;
        }
        s.kmtResult = probeOne(ctx, VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_KMT_BIT, s.kmtImportable, s.kmtDedicatedOnly);
        s.ntResult = probeOne(ctx, VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT, s.ntImportable, s.ntDedicatedOnly);
        logf("D3D11 import probe (R8G8B8A8_UNORM, SAMPLED|TRANSFER_SRC): KMT %s (%s%s), NT %s (%s%s)", s.kmtImportable ? "importable" : "NO",
             resultName(s.kmtResult), s.kmtDedicatedOnly ? ", dedicated-only" : "", s.ntImportable ? "importable" : "NO", resultName(s.ntResult),
             s.ntDedicatedOnly ? ", dedicated-only" : "");
        return s;
    }

    void ImportedRing::destroy(Context &ctx)
    {
        for (ImportedImage &s : slots)
        {
            if (s.view)
                vkDestroyImageView(ctx.device, s.view, nullptr);
            if (s.image && !vulkanOwner[0])
                vkDestroyImage(ctx.device, s.image, nullptr);
            if (s.memory)
                vkFreeMemory(ctx.device, s.memory, nullptr);
            s = ImportedImage{};
        }
        for (std::shared_ptr<void> &o : vulkanOwner)
            o.reset();
        producerFamily = VK_QUEUE_FAMILY_EXTERNAL;
        valid = false;
        count = 0;
    }

    bool ImportedRing::import(Context &ctx, const SharedRing &ring)
    {
        destroy(ctx);
        const double t0 = nowMs();
        if (ring.count == 0 || ring.count > kMaxShareSlots || ring.width == 0 || ring.height == 0)
            return false;
        for (uint32_t i = 0; i < 2u; ++i)
            vulkanOwner[i] = ring.vulkanOwner[i];
        if (vulkanOwner[0])
            producerFamily = VK_QUEUE_FAMILY_IGNORED;
        for (uint32_t i = 0; i < ring.count; ++i)
        {
            ImportedImage &s = slots[i];
            if (vulkanOwner[0])
            {
                s.image = reinterpret_cast<VkImage>(ring.handles[i]);
                if (!createView(ctx, s))
                    return false;
                continue;
            }
            VkExternalMemoryImageCreateInfo emi{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
            emi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_KMT_BIT;
            VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &emi};
            ici.imageType = VK_IMAGE_TYPE_2D;
            ici.format = VK_FORMAT_R8G8B8A8_UNORM;
            ici.extent = {ring.width, ring.height, 1};
            ici.mipLevels = 1;
            ici.arrayLayers = 1;
            ici.samples = VK_SAMPLE_COUNT_1_BIT;
            ici.tiling = VK_IMAGE_TILING_OPTIMAL;
            ici.usage = kUsage;
            ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            MOKVK_CHECK(vkCreateImage(ctx.device, &ici, nullptr, &s.image));

            VkMemoryWin32HandlePropertiesKHR hp{VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR};
            MOKVK_CHECK(vkGetMemoryWin32HandlePropertiesKHR(ctx.device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_KMT_BIT, ring.handles[i], &hp));
            VkMemoryRequirements req{};
            vkGetImageMemoryRequirements(ctx.device, s.image, &req);
            const uint32_t bits = req.memoryTypeBits & hp.memoryTypeBits;
            uint32_t type = UINT32_MAX;
            for (uint32_t t = 0; t < 32; ++t)
                if (bits & (1u << t))
                {
                    type = t;
                    break;
                }
            if (type == UINT32_MAX)
            {
                logf("D3D11 import: no common memory type (image 0x%x, handle 0x%x)", req.memoryTypeBits, hp.memoryTypeBits);
                destroy(ctx);
                return false;
            }
            VkMemoryDedicatedAllocateInfo ded{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
            ded.image = s.image;
            VkImportMemoryWin32HandleInfoKHR imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR, &ded};
            imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_KMT_BIT;
            imp.handle = ring.handles[i];
            VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imp};
            mai.allocationSize = req.size; // ignored for D3D11 texture handles, must still be valid
            mai.memoryTypeIndex = type;
            VkResult r = vkAllocateMemory(ctx.device, &mai, nullptr, &s.memory);
            if (r != VK_SUCCESS)
            {
                logf("D3D11 import: vkAllocateMemory(KMT handle %p) failed: %s", ring.handles[i], resultName(r));
                destroy(ctx);
                return false;
            }
            MOKVK_CHECK(vkBindImageMemory(ctx.device, s.image, s.memory, 0));
            if (!createView(ctx, s))
                return false;
        }
        generation = ring.generation;
        width = ring.width;
        height = ring.height;
        count = ring.count;
        valid = true;
        logf("%s ring gen %u: %u x %ux%u (%.2f ms)", vulkanOwner[0] ? "the GS renderer's own Vulkan" : "imported D3D11", generation, count, width, height, nowMs() - t0);
        return true;
    }
}
