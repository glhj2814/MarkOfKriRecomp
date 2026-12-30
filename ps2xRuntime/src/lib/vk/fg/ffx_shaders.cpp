// Hands the SDK its shaders: one permutation each, compiled beforehand (third_party/fidelityfx/mok_ffx_shaders.h).
#include "mok_ffx_shaders.h"

#include <FidelityFX/host/ffx_frameinterpolation.h>
#include <FidelityFX/host/ffx_opticalflow.h>
#include <ffx_shader_blobs.h>

#include <cstring>
#include <new>

namespace
{
    // In the order of FfxFrameInterpolationPass and FfxOpticalflowPass.
    const char *const kInterpolation[] = {
        "frameinterpolation_reconstruct_and_dilate_pass", "frameinterpolation_setup_pass", "frameinterpolation_reconstruct_previous_depth_pass",
        "frameinterpolation_game_motion_vector_field_pass", "frameinterpolation_optical_flow_vector_field_pass", "frameinterpolation_disocclusion_mask_pass",
        "frameinterpolation_pass", "frameinterpolation_compute_inpainting_pyramid_pass", "frameinterpolation_inpainting_pass",
        "frameinterpolation_compute_game_vector_field_inpainting_pyramid_pass", "frameinterpolation_debug_view_pass"};
    const char *const kFlow[] = {
        "opticalflow_prepare_luma_pass", "opticalflow_compute_luminance_pyramid_pass", "opticalflow_generate_scd_histogram_pass",
        "opticalflow_compute_scd_divergence_pass", "opticalflow_compute_optical_flow_advanced_pass_v5", "opticalflow_filter_optical_flow_pass_v5",
        "opticalflow_scale_optical_flow_advanced_pass_v5"};
    static_assert(sizeof(kInterpolation) / sizeof(kInterpolation[0]) == FFX_FRAMEINTERPOLATION_PASS_COUNT);
    static_assert(sizeof(kFlow) / sizeof(kFlow[0]) == FFX_OPTICALFLOW_PASS_COUNT);
}

FfxErrorCode ffxGetPermutationBlobByIndex(FfxEffect effect, FfxPass pass, FfxBindStage, uint32_t, FfxShaderBlob *out)
{
    const bool flow = effect == FFX_EFFECT_OPTICALFLOW;
    if ((!flow && effect != FFX_EFFECT_FRAMEINTERPOLATION) || pass >= uint32_t(flow ? FFX_OPTICALFLOW_PASS_COUNT : FFX_FRAMEINTERPOLATION_PASS_COUNT))
        return FFX_ERROR_INVALID_ENUM;
    const char *name = flow ? kFlow[pass] : kInterpolation[pass];
    for (const ffxblobs::Pass &p : ffxblobs::passes)
    {
        if (std::strcmp(p.name, name) != 0)
            continue;
        const auto names = [&](int i) { return const_cast<const char **>(p.b[i].names); };
        // Its counts are const members, so it is made in place.
        new (out) FfxShaderBlob{reinterpret_cast<const uint8_t *>(p.code), p.bytes,
                                p.b[0].count, p.b[1].count, p.b[2].count, p.b[3].count, p.b[4].count, p.b[5].count, p.b[6].count,
                                names(0), p.b[0].slots, p.b[0].counts, p.b[0].spaces,
                                names(1), p.b[1].slots, p.b[1].counts, p.b[1].spaces,
                                names(2), p.b[2].slots, p.b[2].counts, p.b[2].spaces,
                                names(3), p.b[3].slots, p.b[3].counts, p.b[3].spaces,
                                names(4), p.b[4].slots, p.b[4].counts, p.b[4].spaces,
                                names(5), p.b[5].slots, p.b[5].counts, p.b[5].spaces,
                                names(6), p.b[6].slots, p.b[6].counts, p.b[6].spaces};
        return FFX_OK;
    }
    return FFX_ERROR_INVALID_ARGUMENT;
}

FfxErrorCode ffxIsWave64(FfxEffect, uint32_t, bool &wave64)
{
    wave64 = false;
    return FFX_OK;
}
