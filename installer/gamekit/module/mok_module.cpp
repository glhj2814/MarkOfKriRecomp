// Entry point of mok_game.dll and the few support routines a DLL without a C library needs.
#include "ps2_runtime.h"
#define private public // sizes and offsets only
#include "runtime/ps2_vu1.h"
#undef private
#include "ps2_vu1_blocks.h"

extern "C"
{
const MokGameHost *g_mokHost = nullptr;
int _fltused = 0;

// Volatile, so that the compiler cannot turn a loop back into a call to the function itself.
void *memcpy(void *d, const void *s, size_t n)
{
    void *r = d;
    __asm__ volatile("rep movsb" : "+D"(d), "+S"(s), "+c"(n) : : "memory");
    return r;
}
void *memset(void *d, int v, size_t n)
{
    void *r = d;
    __asm__ volatile("rep stosb" : "+D"(d), "+c"(n) : "a"(v) : "memory");
    return r;
}
void *memmove(void *d, const void *s, size_t n)
{
    auto *a = static_cast<volatile unsigned char *>(d);
    auto *b = static_cast<const volatile unsigned char *>(s);
    if (a < b)
        for (size_t i = 0; i < n; ++i)
            a[i] = b[i];
    else
        while (n--)
            a[n] = b[n];
    return d;
}
int memcmp(const void *x, const void *y, size_t n)
{
    auto *a = static_cast<const volatile unsigned char *>(x);
    auto *b = static_cast<const volatile unsigned char *>(y);
    for (size_t i = 0; i < n; ++i)
    {
        const unsigned char p = a[i], q = b[i];
        if (p != q)
            return p < q ? -1 : 1;
    }
    return 0;
}
}

// Called by functions with more than one page of locals: touch each page in order so that Windows can grow the stack.
// rax = size, and every register is kept.
__asm__(".text\n"
        ".globl __chkstk\n"
        "__chkstk:\n"
        "  pushq %rcx\n"
        "  pushq %rax\n"
        "  cmpq $0x1000, %rax\n"
        "  leaq 24(%rsp), %rcx\n"
        "  jb 2f\n"
        "1:\n"
        "  subq $0x1000, %rcx\n"
        "  testq %rcx, (%rcx)\n"
        "  subq $0x1000, %rax\n"
        "  cmpq $0x1000, %rax\n"
        "  ja 1b\n"
        "2:\n"
        "  subq %rax, %rcx\n"
        "  testq %rcx, (%rcx)\n"
        "  popq %rax\n"
        "  popq %rcx\n"
        "  retq\n");

// Written by mokbuild.py.
extern const MokGameEntry kMokGameEntries[];
extern const uint32_t kMokGameEntryCount;
extern const char kMokElfSha256[];
extern const char kMokKitId[];
extern const uint32_t kMokVuBlockCount;
extern const ps2vu1blocks::CompiledBlock *const kMokVuBlocks;
bool mokResolveForwards(MokGameFn (*find)(const char *));
int32_t mokRunVuBlock(VU1Interpreter *, uint32_t, uint8_t *, uint32_t, GS *, PS2Memory *, uint64_t, const uint8_t *, const MokVuHost *);

#pragma clang diagnostic ignored "-Winvalid-offsetof"
static const MokGameLayout kLayout = {
    sizeof(R5900Context), __builtin_offsetof(R5900Context, pc), __builtin_offsetof(R5900Context, vu0_vf),
    __builtin_offsetof(R5900Context, cop2_ccr), __builtin_offsetof(R5900Context, f), __builtin_offsetof(R5900Context, fcr31),
    sizeof(VU1Interpreter), sizeof(VU1State), __builtin_offsetof(VU1State, pc), __builtin_offsetof(VU1State, branchDelay)};

static MokGameModule s_module;

extern "C" __declspec(dllexport) const MokGameModule *mokGameModule(const MokGameHost *host)
{
    if (host == nullptr || host->size != sizeof(MokGameHost) || host->abi != kMokGameAbi ||
        memcmp(&host->layout, &kLayout, sizeof(kLayout)) != 0 || !mokResolveForwards(host->find))
        return nullptr;
    g_mokHost = host;
    s_module.size = sizeof(MokGameModule);
    s_module.abi = kMokGameAbi;
    s_module.elfSha256 = kMokElfSha256;
    s_module.kitId = kMokKitId;
    s_module.functions = kMokGameEntries;
    s_module.functionCount = kMokGameEntryCount;
    s_module.vuBlockCount = kMokVuBlockCount;
    s_module.vuBlocks = kMokVuBlocks;
    s_module.runVuBlock = kMokVuBlockCount != 0u ? &mokRunVuBlock : nullptr;
    return &s_module;
}
