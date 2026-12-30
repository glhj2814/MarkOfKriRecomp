#pragma once

// Frame rate unlock (Graphics page FRAME RATE row). The game times every frame by counting
// 60 Hz vblanks, and the port fires vblanks after a PS2's worth of EE cycles; a frame that needs
// more than one vblank of cycles runs at 30 fps. "60 FPS" counts the game's own instructions at a
// faster EE clock (like PCSX2's EE cycle rate), so frames fit in one vblank and the game runs at
// 60 fps at its normal speed. A governor backs the clock off whenever the host falls behind real
// time, so the game never runs slower than normal.

#include <cstdint>

namespace eeframerate
{
    // 30 (the PS2's own timing) or 60.
    void setTarget(int fps);
    int target();
    // EE clock in percent of a PS2 (100 = normal), as the governor has set it.
    uint32_t clockPercent();
}
