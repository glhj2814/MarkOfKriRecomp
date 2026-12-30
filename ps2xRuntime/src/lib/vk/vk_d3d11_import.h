#pragma once
// Import of the GS renderer's D3D11 ring textures (DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_RESOURCE_MISC_SHARED,
// legacy handles from IDXGIResource::GetSharedHandle) as Vulkan images:
// VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_KMT_BIT, dedicated allocation, VK_FORMAT_R8G8B8A8_UNORM.
#include "vk_context.h"

#include "vk_presenter.h"

namespace mokvk
{
    struct ImportSupport
    {
        bool kmtImportable = false, kmtDedicatedOnly = false;
        bool ntImportable = false, ntDedicatedOnly = false; // D3D11_TEXTURE_BIT (NT handles) for the fallback
        VkResult kmtResult = VK_ERROR_FORMAT_NOT_SUPPORTED, ntResult = VK_ERROR_FORMAT_NOT_SUPPORTED;
    };

    ImportSupport probeD3D11Import(Context &ctx);

    struct ImportedImage
    {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        bool firstUse = true; // first acquire uses oldLayout UNDEFINED, later ones keep GENERAL contents
    };

    struct ImportedRing
    {
        uint32_t generation = 0, width = 0, height = 0, count = 0;
        bool valid = false;
        std::shared_ptr<void> vulkanOwner[2]; // the images are the GS renderer's own (see SharedRing), only the views are ours
        uint32_t producerFamily = VK_QUEUE_FAMILY_EXTERNAL; // for ownership transfers; VK_QUEUE_FAMILY_IGNORED with vulkanOwner
        ImportedImage slots[kMaxShareSlots];

        bool import(Context &ctx, const SharedRing &ring);
        void destroy(Context &ctx);
    };
}
