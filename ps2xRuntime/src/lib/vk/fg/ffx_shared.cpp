// AMD FidelityFX SDK 1.1.4 (MIT, third_party/fidelityfx/LICENSE.txt): helpers shared by its effects, unchanged source.
#if defined(_MSC_VER)
#pragma warning(disable : 4005 4244 4267 4996)
#endif
#include "sdk/src/shared/ffx_object_management.cpp"
#include "sdk/src/shared/ffx_message.cpp"
#include "sdk/src/shared/ffx_breadcrumbs_list.cpp"

#include <FidelityFX/host/ffx_interface.h>

// The SDK's own swapchain is not part of this program: the presenter shows the pictures itself.
extern "C" FfxErrorCode ffxSetFrameGenerationConfigToSwapchainVK(FfxFrameGenerationConfig const *) { return FFX_ERROR_INVALID_ARGUMENT; }
