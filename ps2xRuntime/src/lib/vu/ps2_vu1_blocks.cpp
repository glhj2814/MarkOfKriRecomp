#include "ps2_vu1_blocks.h"


#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace ps2vu1blocks
{
    bool enabled()
    {
        // On by default (bit-exact against the interpreter on the replay oracle, ~5x faster);
        // PS2X_VU_BLOCKS=0 runs everything interpreted.
        static const bool on = []() {
            const char *v = std::getenv("PS2X_VU_BLOCKS");
            return v == nullptr || v[0] != '0';
        }();
        return on;
    }

    uint64_t hashWords(const uint8_t *code, uint32_t pc, uint32_t pairs)
    {
        uint64_t h = 1469598103934665603ull;
        for (uint32_t i = 0; i < pairs * 8u; ++i)
            h = (h ^ code[pc + i]) * 1099511628211ull;
        return h;
    }
}

namespace
{
    struct Registry
    {
        struct Candidate
        {
            const ps2vu1blocks::CompiledBlock *block;
        };
        // Indexed by pair (pc >> 3); usually one candidate per pc.
        std::vector<std::vector<Candidate>> byPair;

        Registry() : byPair(0x4000u / 8u)
        {
            for (size_t i = 0; i < ps2vu1blocks::kGeneratedBlockCount; ++i)
            {
                const ps2vu1blocks::CompiledBlock &b = ps2vu1blocks::kGeneratedBlocks[i];
                if ((b.pc >> 3) < byPair.size())
                    byPair[b.pc >> 3].push_back(Candidate{&b});
            }
        }
    };

    Registry &registry()
    {
        static Registry r;
        return r;
    }
}

const uint8_t *ps2vu1blocks::validTable(const uint8_t *code, uint32_t codeSize, uint64_t codeGeneration)
{
    static std::vector<uint8_t> valid;
    static uint64_t validGeneration = ~0ull;
    static const uint8_t *validCode = nullptr;
    static uint32_t validCodeSize = 0;
    if (valid.size() != kGeneratedBlockCount || validGeneration != codeGeneration || validCode != code ||
        validCodeSize != codeSize)
    {
        // The game uploads the same few programs over and over, many times a frame: keep their tables.
        struct Known
        {
            std::vector<uint8_t> code, valid;
            uint64_t used = 0u;
        };
        static std::vector<Known> known;
        static uint64_t useCount = 0u;
        validGeneration = codeGeneration;
        validCode = code;
        validCodeSize = codeSize;
        for (Known &k : known)
        {
            if (k.code.size() == codeSize && std::memcmp(k.code.data(), code, codeSize) == 0)
            {
                k.used = ++useCount;
                valid = k.valid;
                return valid.data();
            }
        }
        valid.assign(kGeneratedBlockCount, 0u);
        for (size_t i = 0; i < kGeneratedBlockCount; ++i)
        {
            const CompiledBlock &b = kGeneratedBlocks[i];
            valid[b.id] = b.pc + b.pairs * 8u <= codeSize && hashWords(code, b.pc, b.pairs) == b.wordsHash ? 1u : 0u;
        }
        if (known.size() < 32u)
            known.emplace_back();
        else
            std::swap(*std::min_element(known.begin(), known.end(), [](const Known &a, const Known &b) { return a.used < b.used; }), known.back());
        known.back() = Known{std::vector<uint8_t>(code, code + codeSize), valid, ++useCount};
    }
    return valid.data();
}

bool ps2vu1blocks::hasCandidate(uint32_t pc)
{
    if (kGeneratedBlockCount == 0u || (pc & 7u) != 0u)
        return false;
    Registry &r = registry();
    return (pc >> 3) < r.byPair.size() && !r.byPair[pc >> 3].empty();
}

const ps2vu1blocks::CompiledBlock *ps2vu1blocks::find(uint32_t pc, uint64_t signature, const uint8_t *code,
                                                         uint32_t codeSize, uint64_t codeGeneration)
{
    if (kGeneratedBlockCount == 0u || (pc & 7u) != 0u)
        return nullptr;
    Registry &r = registry();
    if ((pc >> 3) >= r.byPair.size())
        return nullptr;
    std::vector<Registry::Candidate> &list = r.byPair[pc >> 3];
    const uint8_t *valid = validTable(code, codeSize, codeGeneration);
    for (Registry::Candidate &c : list)
    {
        if (c.block->signature != signature)
            continue;
        if (valid[c.block->id] != 0u)
            return c.block;
    }
    return nullptr;
}

// ---------------------------------------------------------------------------------------------
// MOK_VU_BLOCKGEN=<file>: record hot blocks for tools/vu1_blockgen.py.
// ---------------------------------------------------------------------------------------------
namespace
{
    struct RecordedBlock
    {
        uint32_t pc = 0, pairs = 0, cycles = 0;
        uint64_t signature = 0, runs = 0;
        bool varies = false, unclean = false, xg = false;
        uint32_t reason = 0;
        uint64_t wordsHash = 0;
        std::vector<uint8_t> stalls, info, masks;
        std::unordered_map<uint64_t, uint32_t> succ; // successor key -> xg at its entry
        std::vector<uint8_t> words;
    };

    struct Recorder
    {
        const char *path = std::getenv("MOK_VU_BLOCKGEN");
        std::mutex m;
        std::unordered_map<uint64_t, RecordedBlock> blocks;
        uint64_t sinceDump = 0;
    };

    Recorder &recorder()
    {
        static Recorder r;
        return r;
    }
}

bool ps2vu1blocks::recording()
{
    static const bool on = recorder().path != nullptr && recorder().path[0] != '\0';
    return on;
}

uint64_t ps2vu1blocks::recordBlock(const uint8_t *code, uint32_t codeSize, uint32_t pc, uint64_t signature,
                                    const uint8_t *stalls, uint32_t pairs, uint32_t cycles, uint32_t reason,
                                    const uint8_t *pairInfo, const uint8_t *masks, uint32_t maskCount, bool xgkickAtEntry)
{
    Recorder &r = recorder();
    bool dumpNow = false;
    const bool wordsInRange = pairs <= 256u && pc + pairs * 8u <= codeSize;
    const uint64_t wordsHash = wordsInRange ? hashWords(code, pc, pairs) : 0u;
    const uint64_t key = ((uint64_t(pc) << 48) ^ signature) * 0x9E3779B97F4A7C15ull ^ wordsHash;
    if (!wordsInRange || maskCount > 1024u)
        reason |= kReasonArrays;
    {
        std::lock_guard<std::mutex> lock(r.m);
        RecordedBlock &b = r.blocks[key];
        // Unclean runs keep their words (to show what blocked them) but no schedule.
        const bool keep = (reason & 0xFFu) == 0u;
        b.reason |= reason;
        if (b.runs == 0)
        {
            b.wordsHash = wordsHash;
            if (wordsInRange)
                b.words.assign(code + pc, code + pc + pairs * 8u);
        }
        const auto same = [&](const std::vector<uint8_t> &v, const uint8_t *p, size_t n) {
            return v.size() == n && (n == 0 || std::memcmp(v.data(), p, n) == 0);
        };
        if (b.runs == 0)
        {
            b.pc = pc;
            b.pairs = pairs;
            b.cycles = cycles;
            b.signature = signature;
            b.xg = xgkickAtEntry;
            if (keep)
            {
                b.stalls.assign(stalls, stalls + pairs);
                b.info.assign(pairInfo, pairInfo + pairs * 8u);
                b.masks.assign(masks, masks + maskCount);
            }
        }
        else if (!keep || b.unclean)
        {
        }
        else if (b.pairs != pairs || b.cycles != cycles || b.xg != xgkickAtEntry || !same(b.stalls, stalls, pairs) ||
                 !same(b.words, code + pc, pairs * 8u) || !same(b.info, pairInfo, pairs * 8u) ||
                 !same(b.masks, masks, maskCount))
        {
            b.varies = true;
        }
        if (!keep)
            b.unclean = true;
        ++b.runs;
        dumpNow = ++r.sinceDump >= (1u << 20);
    }
    if (dumpNow)
        dumpRecording();
    return key;
}

void ps2vu1blocks::recordEdge(uint64_t fromKey, uint64_t toKey, bool toXgkick)
{
    if (!recording())
        return;
    Recorder &r = recorder();
    std::lock_guard<std::mutex> lock(r.m);
    auto it = r.blocks.find(fromKey);
    if (it == r.blocks.end())
        return;
    it->second.succ[toKey] = toXgkick ? 1u : 0u;
}

void ps2vu1blocks::dumpRecording()
{
    if (!recording())
        return;
    Recorder &r = recorder();
    std::lock_guard<std::mutex> lock(r.m);
    r.sinceDump = 0;
    FILE *f = std::fopen(r.path, "w");
    if (!f)
        return;
    for (const auto &kv : r.blocks)
    {
        const RecordedBlock &b = kv.second;
        std::fprintf(f, "block pc=%04x sig=%016llx pairs=%u cycles=%u runs=%llu varies=%d unclean=%d stalls=", b.pc,
                     (unsigned long long)b.signature, b.pairs, b.cycles, (unsigned long long)b.runs, b.varies ? 1 : 0,
                     b.unclean ? 1 : 0);
        for (size_t i = 0; i < b.stalls.size(); ++i)
            std::fprintf(f, "%s%u", i ? "," : "", b.stalls[i]);
        std::fprintf(f, " words=");
        for (uint8_t byte : b.words)
            std::fprintf(f, "%02x", byte);
        std::fprintf(f, " info=");
        for (uint8_t byte : b.info)
            std::fprintf(f, "%02x", byte);
        std::fprintf(f, " masks=");
        for (uint8_t byte : b.masks)
            std::fprintf(f, "%02x", byte);
        std::fprintf(f, " xg=%d reason=%x wh=%016llx key=%016llx succ=", b.xg ? 1 : 0, b.reason,
                     (unsigned long long)b.wordsHash, (unsigned long long)kv.first);
        bool first = true;
        for (const auto &e : b.succ)
        {
            std::fprintf(f, "%s%016llx:%u", first ? "" : ";", (unsigned long long)e.first, e.second);
            first = false;
        }
        std::fprintf(f, "\n");
    }
    std::fclose(f);
}

extern "C" void mokVuBlockGenDump() { ps2vu1blocks::dumpRecording(); }
