#include "vk_pipeline_cache.h"

#include <cstdio>
#include <cstring>
#include <vector>
#include <windows.h>

namespace mokvk
{
    namespace
    {
        constexpr uint32_t kMagic = 0x43564B4Du; // "MKVC"
        constexpr uint32_t kVersion = 1u;

#pragma pack(push, 1)
        struct FileHeader
        {
            uint32_t magic, version;
            uint64_t shaderHash;
            uint32_t vendorID, deviceID, driverVersion, reserved;
            uint8_t uuid[VK_UUID_SIZE];
            uint64_t dataSize, dataHash;
        };
#pragma pack(pop)

        std::string exeDir()
        {
            wchar_t w[MAX_PATH] = {};
            DWORD n = GetModuleFileNameW(nullptr, w, MAX_PATH);
            std::wstring s(w, n);
            const size_t slash = s.find_last_of(L"\\/");
            s = slash == std::wstring::npos ? L"." : s.substr(0, slash);
            int bytes = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
            std::string out(static_cast<size_t>(bytes), '\0');
            WideCharToMultiByte(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), bytes, nullptr, nullptr);
            return out;
        }

        std::wstring widen(const std::string &s)
        {
            int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
            std::wstring w(static_cast<size_t>(n), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), w.data(), n);
            return w;
        }
    }

    uint64_t fnv1a64(const void *data, size_t bytes, uint64_t h)
    {
        const uint8_t *p = static_cast<const uint8_t *>(data);
        for (size_t i = 0; i < bytes; ++i)
            h = (h ^ p[i]) * 1099511628211ull;
        return h;
    }

    bool PipelineCache::create(Context &ctx, const char *dir, uint64_t shaderHash)
    {
        shaderHash_ = shaderHash;
        path = (dir && *dir ? std::string(dir) : exeDir()) + "\\vk_pipeline_cache.bin";
        std::vector<uint8_t> blob;
        const char *why = nullptr;
        if (FILE *f = _wfopen(widen(path).c_str(), L"rb"))
        {
            FileHeader h{};
            if (std::fread(&h, sizeof(h), 1, f) != 1)
                why = "short header";
            else if (h.magic != kMagic || h.version != kVersion)
                why = "bad magic/version";
            else if (h.shaderHash != shaderHash)
                why = "shaders changed";
            else if (h.vendorID != ctx.props.vendorID || h.deviceID != ctx.props.deviceID || h.driverVersion != ctx.props.driverVersion ||
                     std::memcmp(h.uuid, ctx.props.pipelineCacheUUID, VK_UUID_SIZE) != 0)
                why = "different GPU or driver";
            else if (h.dataSize > (64u << 20))
                why = "too large";
            else
            {
                blob.resize(static_cast<size_t>(h.dataSize));
                if (!blob.empty() && std::fread(blob.data(), 1, blob.size(), f) != blob.size())
                    why = "short data";
                else if (fnv1a64(blob.data(), blob.size()) != h.dataHash)
                    why = "checksum mismatch";
            }
            std::fclose(f);
            if (why)
            {
                logf("pipeline cache %s discarded (%s)", path.c_str(), why);
                blob.clear();
            }
        }
        VkPipelineCacheCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
        ci.initialDataSize = blob.size();
        ci.pInitialData = blob.empty() ? nullptr : blob.data();
        VkResult r = vkCreatePipelineCache(ctx.device, &ci, nullptr, &cache);
        if (r != VK_SUCCESS && !blob.empty())
        {
            logf("driver rejected the pipeline cache (%s); starting empty", resultName(r));
            blob.clear();
            ci.initialDataSize = 0;
            ci.pInitialData = nullptr;
            r = vkCreatePipelineCache(ctx.device, &ci, nullptr, &cache);
        }
        MOKVK_CHECK(r);
        hit = !blob.empty();
        loadedBytes = blob.size();
        logf("pipeline cache %s: %s (%zu bytes)", path.c_str(), hit ? "loaded" : "empty", loadedBytes);
        return true;
    }

    bool PipelineCache::save(Context &ctx)
    {
        if (!cache)
            return false;
        size_t size = 0;
        MOKVK_CHECK(vkGetPipelineCacheData(ctx.device, cache, &size, nullptr));
        std::vector<uint8_t> data(size);
        MOKVK_CHECK(vkGetPipelineCacheData(ctx.device, cache, &size, data.data()));
        data.resize(size);
        FileHeader h{};
        h.magic = kMagic;
        h.version = kVersion;
        h.shaderHash = shaderHash_;
        h.vendorID = ctx.props.vendorID;
        h.deviceID = ctx.props.deviceID;
        h.driverVersion = ctx.props.driverVersion;
        std::memcpy(h.uuid, ctx.props.pipelineCacheUUID, VK_UUID_SIZE);
        h.dataSize = data.size();
        h.dataHash = fnv1a64(data.data(), data.size());
        const std::wstring tmp = widen(path + ".tmp");
        FILE *f = _wfopen(tmp.c_str(), L"wb");
        if (!f)
        {
            logf("cannot write %s.tmp", path.c_str());
            return false;
        }
        bool ok = std::fwrite(&h, sizeof(h), 1, f) == 1 && (data.empty() || std::fwrite(data.data(), 1, data.size(), f) == data.size());
        ok = (std::fclose(f) == 0) && ok;
        if (ok)
            ok = MoveFileExW(tmp.c_str(), widen(path).c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
        logf("pipeline cache saved to %s: %s (%zu bytes)", path.c_str(), ok ? "ok" : "FAILED", data.size());
        return ok;
    }

    void PipelineCache::destroy(Context &ctx)
    {
        if (cache)
            vkDestroyPipelineCache(ctx.device, cache, nullptr);
        cache = VK_NULL_HANDLE;
    }
}
