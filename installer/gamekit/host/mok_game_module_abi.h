// Interface between ps2EntryRunner.exe and mok_game.dll.
//
// The installer's ps2EntryRunner.exe has no game code in it. The game code is compiled on the player's own PC, from
// their own disc, into mok_game.dll (installer/DESIGN.md). Both sides include this file. Only plain types cross the
// border, so the two may come from different compilers. Change kMokGameAbi whenever anything here changes.
#pragma once
#include <cstdint>

class PS2Runtime;
class VU1Interpreter;
class GS;
class PS2Memory;
struct R5900Context;

constexpr uint32_t kMokGameAbi = 1u;

using MokGameFn = void (*)(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);

// Sizes and offsets both compilers must agree on.
struct MokGameLayout
{
    uint32_t context, contextPc, contextVf, contextCcr, contextF, contextFcr31;
    uint32_t vu1, vu1State, vu1StatePc, vu1StateBranchDelay;
};

struct MokGameHost
{
    uint32_t size;
    uint32_t abi;
    MokGameLayout layout;
    // "syscalls/<name>" or "stubs/<name>"; nullptr when the runtime has no such function.
    MokGameFn (*find)(const char *name);
    void (*todoNamed)(const char *name, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);

    bool (*dispatchGuestBranch)(PS2Runtime *, uint8_t *, R5900Context *, uint32_t targetPc, uint32_t sourcePc,
                                uint32_t fallthroughPc, int32_t kind, const char *debugName);
    bool (*eeCheckpointDue)(PS2Runtime *, uint32_t cycles);
    uint8_t (*load8)(PS2Runtime *, uint8_t *, R5900Context *, uint32_t);
    uint16_t (*load16)(PS2Runtime *, uint8_t *, R5900Context *, uint32_t);
    uint32_t (*load32)(PS2Runtime *, uint8_t *, R5900Context *, uint32_t);
    uint64_t (*load64)(PS2Runtime *, uint8_t *, R5900Context *, uint32_t);
    void (*load128)(PS2Runtime *, uint8_t *, R5900Context *, uint32_t, void *value);
    void (*store8)(PS2Runtime *, uint8_t *, R5900Context *, uint32_t, uint8_t);
    void (*store16)(PS2Runtime *, uint8_t *, R5900Context *, uint32_t, uint16_t);
    void (*store32)(PS2Runtime *, uint8_t *, R5900Context *, uint32_t, uint32_t);
    void (*store64)(PS2Runtime *, uint8_t *, R5900Context *, uint32_t, uint64_t);
    void (*store128)(PS2Runtime *, uint8_t *, R5900Context *, uint32_t, const void *value);
    void (*signalException)(PS2Runtime *, R5900Context *, int32_t exception);
    void (*clearLLBit)(PS2Runtime *, R5900Context *);
    void (*handleBreak)(PS2Runtime *, uint8_t *, R5900Context *);
    void (*handleTrap)(PS2Runtime *, uint8_t *, R5900Context *);
    void (*handleSyscall)(PS2Runtime *, uint8_t *, R5900Context *);
    void (*handleSyscallId)(PS2Runtime *, uint8_t *, R5900Context *, uint32_t id);
    void (*executeVU0)(PS2Runtime *, uint8_t *, R5900Context *, uint32_t address);
    void (*startVU0)(PS2Runtime *, uint8_t *, R5900Context *, uint32_t address);
};

// VU1Interpreter's private parts the compiled VU1 blocks call back into; filled in by VU1Interpreter::run().
struct MokVuHost
{
    void (*progressXgkick)(VU1Interpreter *);
    void (*execLower)(VU1Interpreter *, uint32_t instr, uint8_t *vuData, uint32_t dataSize, GS *, PS2Memory *, uint32_t upper);
    void (*reportReserved)(VU1Interpreter *, bool upper, uint32_t instr);
};
using MokRunVuBlock = int32_t (*)(VU1Interpreter *, uint32_t id, uint8_t *vuData, uint32_t dataSize, GS *, PS2Memory *,
                                  uint64_t budgetEnd, const uint8_t *valid, const MokVuHost *);

struct MokGameEntry
{
    uint32_t address;
    MokGameFn function;
};

struct MokGameModule
{
    uint32_t size;
    uint32_t abi;
    const char *elfSha256; // the executable this was made from
    const char *kitId;     // the installer payload that made it
    const MokGameEntry *functions;
    uint32_t functionCount;
    uint32_t vuBlockCount;
    const void *vuBlocks; // ps2vu1blocks::CompiledBlock[vuBlockCount]
    MokRunVuBlock runVuBlock;
};

// Exported by mok_game.dll under this name. nullptr: this exe and this DLL do not fit together.
using MokGameModuleEntry = const MokGameModule *(*)(const MokGameHost *);
#define MOK_GAME_MODULE_ENTRY "mokGameModule"
