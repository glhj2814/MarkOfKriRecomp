// Loads the game code (mok_game.dll) that the installer compiled on this PC. Only in builds with -DMOK_GAME_MODULE=ON.
#include "mok_game_module.h"
#include "mok_game_module_abi.h"
#include "ps2_runtime.h"
#include "ps2_stubs.h"
#include "ps2_syscalls.h"
#include "vu/ps2_vu1_blocks.h"

#include <cstddef>
#include <cstring>
#include <string_view>
#include <unordered_map>

// Last: windows.h has macros with the names of PS2Exception.
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#define NOGDI
#define NOUSER
#include <windows.h>
#endif

extern MokRunVuBlock g_mokRunVuBlock; // vu/module/ps2_vu1_blocks_table.cpp

namespace
{
    using RT = PS2Runtime;
    using Ctx = R5900Context;

    MokGameFn findFunction(const char *name)
    {
        static const std::unordered_map<std::string_view, MokGameFn> s_functions = {
#define MOK_ENTRY(n) {"syscalls/" #n, &ps2_syscalls::n},
            PS2_SYSCALL_LIST(MOK_ENTRY)
#undef MOK_ENTRY
            {"syscalls/iDeleteSema", &ps2_syscalls::iDeleteSema},
            {"syscalls/EnableIntcHandler", &ps2_syscalls::EnableIntcHandler},
            {"syscalls/DisableIntcHandler", &ps2_syscalls::DisableIntcHandler},
            {"syscalls/EnableDmacHandler", &ps2_syscalls::EnableDmacHandler},
            {"syscalls/DisableDmacHandler", &ps2_syscalls::DisableDmacHandler},
#define MOK_ENTRY(n) {"stubs/" #n, &ps2_stubs::n},
            PS2_STUB_LIST(MOK_ENTRY)
#undef MOK_ENTRY
            {"stubs/TODO", &ps2_stubs::TODO},
        };
        const auto it = s_functions.find(name);
        return it == s_functions.end() ? nullptr : it->second;
    }

    const MokGameHost kHost = {
        sizeof(MokGameHost),
        kMokGameAbi,
        {static_cast<uint32_t>(sizeof(Ctx)), static_cast<uint32_t>(offsetof(Ctx, pc)), static_cast<uint32_t>(offsetof(Ctx, vu0_vf)),
         static_cast<uint32_t>(offsetof(Ctx, cop2_ccr)), static_cast<uint32_t>(offsetof(Ctx, f)), static_cast<uint32_t>(offsetof(Ctx, fcr31)),
         static_cast<uint32_t>(sizeof(VU1Interpreter)), static_cast<uint32_t>(sizeof(VU1State)),
         static_cast<uint32_t>(offsetof(VU1State, pc)), static_cast<uint32_t>(offsetof(VU1State, branchDelay))},
        &findFunction,
        &ps2_stubs::TODO_NAMED,
        [](RT *r, uint8_t *m, Ctx *c, uint32_t target, uint32_t source, uint32_t next, int32_t kind, const char *name)
        { return r->dispatchGuestBranch(m, c, target, source, next, static_cast<RT::GuestBranchKind>(kind), name); },
        [](RT *r, uint32_t cycles) { return r->eeCheckpointDue(cycles); },
        [](RT *r, uint8_t *m, Ctx *c, uint32_t a) { return r->Load8(m, c, a); },
        [](RT *r, uint8_t *m, Ctx *c, uint32_t a) { return r->Load16(m, c, a); },
        [](RT *r, uint8_t *m, Ctx *c, uint32_t a) { return r->Load32(m, c, a); },
        [](RT *r, uint8_t *m, Ctx *c, uint32_t a) { return r->Load64(m, c, a); },
        [](RT *r, uint8_t *m, Ctx *c, uint32_t a, void *v) { _mm_storeu_si128(static_cast<__m128i *>(v), r->Load128(m, c, a)); },
        [](RT *r, uint8_t *m, Ctx *c, uint32_t a, uint8_t v) { r->Store8(m, c, a, v); },
        [](RT *r, uint8_t *m, Ctx *c, uint32_t a, uint16_t v) { r->Store16(m, c, a, v); },
        [](RT *r, uint8_t *m, Ctx *c, uint32_t a, uint32_t v) { r->Store32(m, c, a, v); },
        [](RT *r, uint8_t *m, Ctx *c, uint32_t a, uint64_t v) { r->Store64(m, c, a, v); },
        [](RT *r, uint8_t *m, Ctx *c, uint32_t a, const void *v) { r->Store128(m, c, a, _mm_loadu_si128(static_cast<const __m128i *>(v))); },
        [](RT *r, Ctx *c, int32_t e) { r->SignalException(c, static_cast<PS2Exception>(e)); },
        [](RT *r, Ctx *c) { r->clearLLBit(c); },
        [](RT *r, uint8_t *m, Ctx *c) { r->handleBreak(m, c); },
        [](RT *r, uint8_t *m, Ctx *c) { r->handleTrap(m, c); },
        [](RT *r, uint8_t *m, Ctx *c) { r->handleSyscall(m, c); },
        [](RT *r, uint8_t *m, Ctx *c, uint32_t id) { r->handleSyscall(m, c, id); },
        [](RT *r, uint8_t *m, Ctx *c, uint32_t a) { r->executeVU0Microprogram(m, c, a); },
        [](RT *r, uint8_t *m, Ctx *c, uint32_t a) { r->vu0StartMicroProgram(m, c, a); },
    };
}

bool mokLoadGameModule(PS2Runtime &runtime, std::string &message)
{
#if defined(_WIN32)
    std::wstring path(32768, L'\0');
    path.resize(GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size())));
    path.resize(path.find_last_of(L'\\') + 1);
    path += L"mok_game.dll";
    const char *again = "Start \"Build or repair the game\" from the Start menu.";
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES)
    {
        message = std::string("The game has not been built on this PC yet (mok_game.dll is missing). ") + again;
        return false;
    }
    const HMODULE dll = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (dll == nullptr)
    {
        message = "mok_game.dll could not be loaded (Windows error " + std::to_string(GetLastError()) + "). " + again;
        return false;
    }
    const auto entry = reinterpret_cast<MokGameModuleEntry>(reinterpret_cast<void *>(GetProcAddress(dll, MOK_GAME_MODULE_ENTRY)));
    const MokGameModule *module = entry ? entry(&kHost) : nullptr;
    if (module == nullptr || module->size != sizeof(MokGameModule) || module->abi != kMokGameAbi)
    {
        message = std::string("mok_game.dll was built for another version of the port. ") + again;
        return false;
    }
    for (uint32_t i = 0; i < module->functionCount; ++i)
        runtime.registerFunction(module->functions[i].address, module->functions[i].function);
    ps2vu1blocks::kGeneratedBlocks = static_cast<const ps2vu1blocks::CompiledBlock *>(module->vuBlocks);
    ps2vu1blocks::kGeneratedBlockCount = module->runVuBlock ? module->vuBlockCount : 0u;
    g_mokRunVuBlock = module->runVuBlock;
    message = "Game code: " + std::to_string(module->functionCount) + " entries, " + std::to_string(module->vuBlockCount) + " VU1 blocks";
    return true;
#else
    (void)runtime;
    message = "The game module is only supported on Windows";
    return false;
#endif
}
