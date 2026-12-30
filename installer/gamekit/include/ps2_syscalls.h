#pragma once
#include "ps2_runtime.h"
#include "ps2_call_list.h"
// Defined in mok_forwards.cpp, which mokbuild.py writes for the names the game uses.
namespace ps2_syscalls
{
#define MOK_DECLARE(name) void name(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
PS2_SYSCALL_LIST(MOK_DECLARE)
#undef MOK_DECLARE
void iDeleteSema(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void EnableIntcHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void DisableIntcHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void EnableDmacHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void DisableDmacHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
}
