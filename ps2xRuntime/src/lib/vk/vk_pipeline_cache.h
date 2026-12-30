#pragma once
// VkPipelineCache persisted as vk_pipeline_cache.bin (beside the exe by default) with our own header:
// magic, format version, shader-blob hash, vendorID, deviceID, driverVersion, pipelineCacheUUID, data size and
// FNV-1a of the data. Any mismatch discards the file (the driver would reject a foreign blob anyway, but a
// stale blob for older shaders only wastes space).
#include "vk_context.h"

#include <string>

namespace mokvk
{
    struct PipelineCache
    {
        VkPipelineCache cache = VK_NULL_HANDLE;
        std::string path;
        bool hit = false;           // a valid file was loaded
        size_t loadedBytes = 0;

        bool create(Context &ctx, const char *dir, uint64_t shaderHash);
        bool save(Context &ctx);    // writes atomically (tmp + rename)
        void destroy(Context &ctx);

    private:
        uint64_t shaderHash_ = 0;
    };

    uint64_t fnv1a64(const void *data, size_t bytes, uint64_t h = 1469598103934665603ull);
}
