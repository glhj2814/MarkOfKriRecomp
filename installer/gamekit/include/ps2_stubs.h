#pragma once
#include "ps2_runtime.h"
#include "ps2_call_list.h"
namespace ps2_stubs
{
#define MOK_DECLARE(name) void name(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
PS2_STUB_LIST(MOK_DECLARE)
#undef MOK_DECLARE
void TODO(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void TODO_NAMED(const char *name, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
}
