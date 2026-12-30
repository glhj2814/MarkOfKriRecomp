#pragma once
// Shared internals of the Vulkan presenter (volk-loaded Vulkan, logging, timing).
#include <volk.h>

#include <chrono>
#include <cstdint>

namespace mokvk
{
    void logf(const char *fmt, ...);
    const char *resultName(VkResult r);

    inline double nowMs()
    {
        using namespace std::chrono;
        return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
    }
}

#define MOKVK_CHECK(expr)                                                                                     \
    do                                                                                                       \
    {                                                                                                        \
        VkResult mokvk_r_ = (expr);                                                                          \
        if (mokvk_r_ != VK_SUCCESS)                                                                          \
        {                                                                                                    \
            ::mokvk::logf("%s failed: %s (%s:%d)", #expr, ::mokvk::resultName(mokvk_r_), __FILE__, __LINE__); \
            return false;                                                                                    \
        }                                                                                                    \
    } while (0)
