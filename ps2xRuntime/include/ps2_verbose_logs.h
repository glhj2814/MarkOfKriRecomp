#ifndef PS2_VERBOSE_LOGS_H
#define PS2_VERBOSE_LOGS_H

// Runtime gate for PS2_IF_AGRESSIVE_LOGS in runtime (non-generated) sources.
//
// The build enables AGRESSIVE_LOGS by default, which made per-event trace blocks (one flushed
// std::endl line per SIF DMA descriptor, MPEG packet, ...) run on every call. During movies that
// was 70-95% of the EE thread when stderr is a pipe or file. Include this header first in a
// runtime .cpp to keep those blocks compiled in but skipped unless PS2X_VERBOSE_LOGS=1.
// It lives outside ps2_log.h so the generated sources, which include ps2_log.h, do not rebuild.

#include "ps2_log.h"

#include <cstdlib>

namespace ps2_log
{
inline bool verbose_logs_enabled()
{
    static const bool enabled = []()
    {
        const char *value = std::getenv("PS2X_VERBOSE_LOGS");
        return value != nullptr && value[0] != '\0' && value[0] != '0';
    }();
    return enabled;
}
}

#undef PS2_IF_AGRESSIVE_LOGS
#if AGRESSIVE_LOGS
#define PS2_IF_AGRESSIVE_LOGS(code)              \
    do                                           \
    {                                            \
        if (ps2_log::verbose_logs_enabled())     \
        {                                        \
            code;                                \
        }                                        \
    } while (0)
#else
#define PS2_IF_AGRESSIVE_LOGS(code) ((void)0)
#endif

#endif
