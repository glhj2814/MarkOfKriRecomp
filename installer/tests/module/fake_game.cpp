// Invented functions in the form of the recompiler's output; they stand in for the game code in test_module.py.
#include "ps2_runtime_macros.h"
#include "ps2_runtime.h"
#include "ps2_syscalls.h"
#include "ps2_stubs.h"

// Calls the runtime, which throws: the exception has to pass through this frame.
void fake_throw(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    SET_GPR_U32(ctx, 16, 0x1234u);
    ctx->pc = 0x100u;
    if (!runtime->dispatchGuestBranch(rdram, ctx, 0xdeadu, 0x10u, 0x14u, PS2Runtime::GuestBranchKind::DirectCall, "fake"))
        return;
    SET_GPR_U32(ctx, 16, 0u);
}

// More than 1 MB of locals, like fe_GetMovesInfo.
void fake_big_frame(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    volatile uint8_t local[1200 * 1024];
    for (uint32_t i = 0; i < sizeof(local); i += 4096)
        local[i] = static_cast<uint8_t>(i >> 12);
    uint32_t sum = 0;
    for (uint32_t i = 0; i < sizeof(local); i += 4096)
        sum += local[i];
    fake_throw(rdram, ctx, runtime);
    SET_GPR_U32(ctx, 2, sum);
}

void fake_math(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    const __m128i v = runtime->Load128(rdram, ctx, 0x40u);
    runtime->Store128(rdram, ctx, 0x80u, _mm_add_epi32(v, v));
    runtime->Store32(rdram, ctx, 0x100u, runtime->Load32(rdram, ctx, 0x40u) + 1u);
    ctx->f[1] = FPU_ADD_S(ctx->f[2], ctx->f[3]);
    ps2_syscalls::GetThreadId(rdram, ctx, runtime);
}
