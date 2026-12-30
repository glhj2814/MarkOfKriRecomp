#pragma once

// GPU rasterizer for the GS on Vulkan compute: the same drawing as GSGpuRaster (Direct3D 11), from the same shader source,
// on the Vulkan device the presenter uses. Needs GSGpuRaster's members to be virtual.

#include "runtime/gs/gs_gpu_raster.h"

namespace gsvk
{
    // Which renderer CreateGsRaster makes: PS2X_GS_RASTER=vulkan|d3d11 wins, else what setPreferred was last told
    // (the game: Vulkan when the window is Vulkan's). Default Direct3D 11.
    void setPreferred(bool vulkan);
    bool preferred();

    // Whether what this thread creates next is the renderer of the extra pictures (mok_high_fps.cpp), with its own queues.
    void setSecondary(bool secondary);

    // Null when this build or this machine cannot run it (the reason is in the log).
    std::unique_ptr<GSGpuRaster> Create(uint8_t *vram);

    // The GS thread has nothing to do: draws and submits what is queued if the GPU has nothing left either. While the GPU is
    // busy it could not start on it anyway, and drawing it now would only split it into more dispatches; then false: call
    // again soon. Direct3D 11: always drawn.
    bool DrawIfGpuIdle(GSGpuRaster &raster);

    // Straight after a primitive was queued on the GPU: queues those that follow it with the same drawing state (sameState),
    // up to the first that has another. Returns how many it dealt with; the rest goes the usual way. Vulkan only, else 0.
    size_t QueueSame(GSGpuRaster &raster, const GSPreparedPrim *prims, size_t count);

    // The next primitive given to Queue() is this one (null: made on the spot). Only matters with several bodies.
    void From(GSGpuRaster &raster, const GSPreparedPrim *prim);

    // The preferred renderer; Direct3D 11 when Vulkan was asked for but is not available.
    std::unique_ptr<GSGpuRaster> CreateGsRaster(uint8_t *vram);
}
