// Compiled VU1 blocks outside VU1Interpreter::run(): the class with its private parts open, and the helpers of
// ps2_vu1_core.cpp that the blocks use (copied by make_kit.py, so they cannot drift from the interpreter).
#pragma once
#include <cstdint>
#include <cstring>
#include <cmath>
#include <limits>
#include <algorithm>
#include <immintrin.h>
#define private public
#include "runtime/ps2_vu1.h"
#undef private
#include "ps2_vu1_detail.h"
#include "ps2_vu1_blocks.h"
#include "mok_game_module_abi.h"

#define VU_FORCEINLINE inline __attribute__((always_inline))

struct MokVuCtx
{
    uint8_t *vuData;
    uint32_t dataSize;
    GS *gs;
    PS2Memory *memory;
    uint64_t budgetEnd;
    const uint8_t *valid;
};
using MokVuFn = int32_t (*)(VU1Interpreter &, const MokVuCtx &);

extern const MokVuHost *g_mokVu;
inline void VU1Interpreter::progressXgkick() { g_mokVu->progressXgkick(this); }
inline void VU1Interpreter::execLower(uint32_t instr, uint8_t *vuData, uint32_t dataSize, GS &gs, PS2Memory *memory, uint32_t upper)
{
    g_mokVu->execLower(this, instr, vuData, dataSize, &gs, memory, upper);
}
inline void VU1Interpreter::reportReservedInstruction(bool upper, uint32_t instr) { g_mokVu->reportReserved(this, upper, instr); }

#include "mok_vu_extracted.h"
