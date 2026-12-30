#pragma once

#include <cstdint>
#include <vector>

// Keeps the game's 2D overlay (text, button hints, HUD) at its original 4:3 shape when the
// picture is shown widescreen. The 3D world is widened by the camera; the overlay is drawn by
// its own VU1 microprograms, whose screen X coordinates are pulled toward the middle of the
// picture by (4:3) / (screen shape) so that, once the frame is stretched to the screen, they
// come out at their original proportions.
namespace mokhud
{
    // VU1 microprogram about to run (from VIF1 MSCAL). MSCNT keeps the last one.
    void noteVu1Program(uint32_t startPC);

    // GS drawing offset (XYOFFSET_1), from any path.
    void noteXyOffset(uint64_t value);

    // Rewrites a PATH1 packet into `out` when it belongs to an overlay program and the picture is
    // widescreen. Returns false (and leaves `out` alone) when the packet should go unchanged.
    bool transformPath1(const uint8_t *data, uint32_t sizeBytes, std::vector<uint8_t> &out);

    // Horizontal factor for overlay X (1 = unchanged). Set by the presenter.
    void setSqueeze(float factor);
}
