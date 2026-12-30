// Plays the part of ps2EntryRunner.exe: MSVC, with the real ps2_runtime.h.  host_test.exe <mok_game.dll>
#include "ps2_runtime.h"
#include "mok_game_module_abi.h"
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <memory>
#include <vector>
#include <windows.h> // last: it has macros with the names of PS2Exception

static int g_failed = 0;
static void check(bool ok, const char *what)
{
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    g_failed += !ok;
}
struct Transfer
{
    uint32_t target;
};
static bool g_throw = true;
static uint32_t g_kind = 99u;

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc != 2)
        return 2;
    MokGameHost host{};
    host.size = sizeof(host);
    host.abi = kMokGameAbi;
    host.layout = {sizeof(R5900Context), offsetof(R5900Context, pc), offsetof(R5900Context, vu0_vf), offsetof(R5900Context, cop2_ccr),
                   offsetof(R5900Context, f), offsetof(R5900Context, fcr31), sizeof(VU1Interpreter), sizeof(VU1State),
                   offsetof(VU1State, pc), offsetof(VU1State, branchDelay)};
    host.find = [](const char *name) -> MokGameFn {
        if (std::strcmp(name, "syscalls/GetThreadId") != 0)
            return nullptr;
        return [](uint8_t *, R5900Context *ctx, PS2Runtime *) { setReturnS32(ctx, 77); };
    };
    host.dispatchGuestBranch = [](PS2Runtime *, uint8_t *, R5900Context *, uint32_t target, uint32_t, uint32_t, int32_t kind, const char *) -> bool {
        g_kind = static_cast<uint32_t>(kind);
        if (g_throw)
            throw Transfer{target};
        return true;
    };
    host.load32 = [](PS2Runtime *, uint8_t *m, R5900Context *, uint32_t a) { uint32_t v; std::memcpy(&v, m + a, 4); return v; };
    host.store32 = [](PS2Runtime *, uint8_t *m, R5900Context *, uint32_t a, uint32_t v) { std::memcpy(m + a, &v, 4); };
    host.load128 = [](PS2Runtime *, uint8_t *m, R5900Context *, uint32_t a, void *v) { std::memcpy(v, m + a, 16); };
    host.store128 = [](PS2Runtime *, uint8_t *m, R5900Context *, uint32_t a, const void *v) { std::memcpy(m + a, v, 16); };

    const HMODULE dll = LoadLibraryA(argv[1]);
    check(dll != nullptr, "the DLL loads");
    if (!dll)
        return 1;
    const auto entry = reinterpret_cast<MokGameModuleEntry>(reinterpret_cast<void *>(GetProcAddress(dll, MOK_GAME_MODULE_ENTRY)));
    check(entry != nullptr, "the entry point is exported");
    if (!entry)
        return 1;
    check(entry(nullptr) == nullptr, "no host: refused");
    host.layout.contextPc += 4;
    check(entry(&host) == nullptr, "another layout: refused");
    host.layout.contextPc -= 4;
    host.abi++;
    check(entry(&host) == nullptr, "another ABI: refused");
    host.abi--;
    const MokGameModule *module = entry(&host);
    check(module != nullptr, "MSVC and clang agree on the layout");
    if (!module)
        return 1;
    check(module->functionCount == 3u && std::string(module->kitId) == "test", "module header");
    const auto function = [&](uint32_t address) {
        for (uint32_t i = 0; i < module->functionCount; ++i)
            if (module->functions[i].address == address)
                return module->functions[i].function;
        std::exit(3);
    };
    std::vector<uint8_t> memory(4096);
    auto ctx = std::make_unique<R5900Context>();
    for (int round = 0; round < 2; ++round)
    {
        const uint32_t address = round ? 0x104u : 0x100u;
        uint32_t caught = 0;
        try
        {
            function(address)(memory.data(), ctx.get(), nullptr);
        }
        catch (const Transfer &t)
        {
            caught = t.target;
        }
        check(caught == 0xdeadu && getRegU32(ctx.get(), 16) == 0x1234u && ctx->pc == 0x100u,
              round ? "an exception passes a frame over 1 MB" : "an exception passes game code");
    }
    check(g_kind == static_cast<uint32_t>(PS2Runtime::GuestBranchKind::DirectCall), "branch kind");
    g_throw = false;
    function(0x104u)(memory.data(), ctx.get(), nullptr);
    uint32_t sum = 0;
    for (uint32_t i = 0; i < 300u; ++i)
        sum += i & 0xFFu;
    check(getRegU32(ctx.get(), 2) == sum && getRegU32(ctx.get(), 16) == 0u, "a frame over 1 MB works");
    const uint32_t words[4] = {1, 2, 3, 0x80000000u};
    std::memcpy(memory.data() + 0x40, words, 16);
    ctx->f[2] = 1.5f, ctx->f[3] = 2.25f;
    function(0x108u)(memory.data(), ctx.get(), nullptr);
    uint32_t out[4], one;
    std::memcpy(out, memory.data() + 0x80, 16);
    std::memcpy(&one, memory.data() + 0x100, 4);
    check(out[0] == 2 && out[1] == 4 && out[2] == 6 && out[3] == 0 && one == 2, "128-bit and 32-bit memory calls");
    check(ctx->f[1] == 3.75f, "float register");
    check(getRegU32(ctx.get(), 2) == 77u, "system call");
    std::printf("%d failed\n", g_failed);
    return g_failed != 0;
}
