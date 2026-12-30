// Used with -DMOK_GAME_MODULE=ON: filled in by mokLoadGameModule before the game starts.
#include "../ps2_vu1_blocks.h"
#include "../../mok_game_module_abi.h"

MokRunVuBlock g_mokRunVuBlock = nullptr;

namespace ps2vu1blocks
{
    const CompiledBlock *kGeneratedBlocks = nullptr;
    size_t kGeneratedBlockCount = 0;
}
