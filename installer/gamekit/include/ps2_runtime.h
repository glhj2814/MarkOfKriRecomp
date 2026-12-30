// Stand-in for ps2xRuntime/include/ps2_runtime.h, seen only by the game code that the installer compiles on the
// player's PC. It has the same names, but no Windows or C++ library headers: every call goes through the table of
// function pointers that ps2EntryRunner.exe hands over (mok_game_module_abi.h).
#pragma once
#include <cstdint>
#include <cstring>
#include <cmath>
#include <algorithm>
#include <immintrin.h>

#include "runtime/ps2_memory.h"  // constants, taken from the real header by make_kit.py
#include "runtime/ps2_address.h" // the real header

class PS2Runtime;
#include "mok_ctx_extracted.h"   // PS2Exception, R5900Context, register helpers: from the real header
#include "mok_game_module_abi.h"

extern "C" const MokGameHost *g_mokHost;

__forceinline void ps2TraceGuestWrite(uint8_t *, uint32_t, uint32_t, uint64_t, uint64_t, const char *, const R5900Context *) {}

class PS2Runtime
{
public:
    using RecompiledFunction = void (*)(uint8_t *, R5900Context *, PS2Runtime *);
#include "mok_branch_kind_extracted.h"

    static __forceinline bool isSpecialAddress(uint32_t addr) { return Ps2IsSpecialAddress(addr); }

    __forceinline bool dispatchGuestBranch(uint8_t *rdram, R5900Context *ctx, uint32_t targetPc, uint32_t sourcePc,
                                           uint32_t fallthroughPc, GuestBranchKind kind, const char *debugName)
    {
        return g_mokHost->dispatchGuestBranch(this, rdram, ctx, targetPc, sourcePc, fallthroughPc,
                                              static_cast<int32_t>(kind), debugName);
    }
    __forceinline bool eeCheckpointDue(uint32_t cycles = 32u) { return g_mokHost->eeCheckpointDue(this, cycles); }

    __forceinline uint8_t Load8(uint8_t *m, R5900Context *c, uint32_t a) { return g_mokHost->load8(this, m, c, a); }
    __forceinline uint16_t Load16(uint8_t *m, R5900Context *c, uint32_t a) { return g_mokHost->load16(this, m, c, a); }
    __forceinline uint32_t Load32(uint8_t *m, R5900Context *c, uint32_t a) { return g_mokHost->load32(this, m, c, a); }
    __forceinline uint64_t Load64(uint8_t *m, R5900Context *c, uint32_t a) { return g_mokHost->load64(this, m, c, a); }
    __forceinline __m128i Load128(uint8_t *m, R5900Context *c, uint32_t a)
    {
        __m128i v;
        g_mokHost->load128(this, m, c, a, &v);
        return v;
    }
    __forceinline void Store8(uint8_t *m, R5900Context *c, uint32_t a, uint8_t v) { g_mokHost->store8(this, m, c, a, v); }
    __forceinline void Store16(uint8_t *m, R5900Context *c, uint32_t a, uint16_t v) { g_mokHost->store16(this, m, c, a, v); }
    __forceinline void Store32(uint8_t *m, R5900Context *c, uint32_t a, uint32_t v) { g_mokHost->store32(this, m, c, a, v); }
    __forceinline void Store64(uint8_t *m, R5900Context *c, uint32_t a, uint64_t v) { g_mokHost->store64(this, m, c, a, v); }
    __forceinline void Store128(uint8_t *m, R5900Context *c, uint32_t a, __m128i v) { g_mokHost->store128(this, m, c, a, &v); }

    __forceinline void SignalException(R5900Context *c, PS2Exception e) { g_mokHost->signalException(this, c, static_cast<int32_t>(e)); }
    __forceinline void clearLLBit(R5900Context *c) { g_mokHost->clearLLBit(this, c); }
    __forceinline void handleBreak(uint8_t *m, R5900Context *c) { g_mokHost->handleBreak(this, m, c); }
    __forceinline void handleTrap(uint8_t *m, R5900Context *c) { g_mokHost->handleTrap(this, m, c); }
    __forceinline void handleSyscall(uint8_t *m, R5900Context *c) { g_mokHost->handleSyscall(this, m, c); }
    __forceinline void handleSyscall(uint8_t *m, R5900Context *c, uint32_t id) { g_mokHost->handleSyscallId(this, m, c, id); }
    __forceinline void executeVU0Microprogram(uint8_t *m, R5900Context *c, uint32_t a) { g_mokHost->executeVU0(this, m, c, a); }
    __forceinline void vu0StartMicroProgram(uint8_t *m, R5900Context *c, uint32_t a) { g_mokHost->startVU0(this, m, c, a); }
};
