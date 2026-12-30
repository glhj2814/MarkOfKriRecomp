#pragma once
// Game-side ISharedFrameSource over gshires (include/runtime/gs/gs_hires.h). Built only in the game target
// (needs the runtime include path); the sandbox has its own D3D11 source.
#include "vk_presenter.h"

namespace mokvk
{
    ISharedFrameSource &gshiresSource();
}
