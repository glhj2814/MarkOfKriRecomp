#include "runtime/ps2_vu1.h"
#include "runtime/gs/ps2_gif_arbiter.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/ps2_memory.h"

#include "ps2_vu1_detail.h"
#include "ps2_vu1_blocks.h"

#include <algorithm>
#include <smmintrin.h>
#include <cfenv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <ps2_log.h>

extern "C" {
uint64_t g_mokVuDetail[16] = {};

// MOK_VU_BLOCKSTAT=1 (temporary, recompiler groundwork): per (block pc, entry pipeline signature),
// how often it runs, how many pairs it issues, and whether its stall schedule ever differs.
#include <unordered_map>
#include <vector>
namespace
{
    struct MokBlockInfo
    {
        uint64_t runs = 0, pairs = 0, cycles = 0, schedHash = 0, conflicts = 0, xgkickEntries = 0;
        uint32_t pc = 0, length = 0;
    };
    struct MokBlockStats
    {
        bool enabled = std::getenv("MOK_VU_BLOCKSTAT") != nullptr;
        std::unordered_map<uint64_t, MokBlockInfo> blocks;
        uint64_t partial = 0, partialPairs = 0;
        void dump()
        {
            if (!enabled || blocks.empty())
                return;
            std::vector<const MokBlockInfo *> v;
            uint64_t totalPairs = 0, totalCycles = 0, conflictRuns = 0, conflictKeys = 0, xg = 0;
            std::unordered_map<uint32_t, uint32_t> sigsPerPc;
            for (auto &kv : blocks)
            {
                v.push_back(&kv.second);
                totalPairs += kv.second.pairs;
                totalCycles += kv.second.cycles;
                xg += kv.second.xgkickEntries;
                ++sigsPerPc[kv.second.pc];
                if (kv.second.conflicts) { ++conflictKeys; conflictRuns += kv.second.runs; }
            }
            std::sort(v.begin(), v.end(), [](auto *a, auto *b) { return a->cycles > b->cycles; });
            std::fprintf(stderr, "[blockstat] keys=%zu pcs=%zu pairs=%llu cycles=%llu partialRuns=%llu partialPairs=%llu conflictKeys=%llu conflictRuns=%llu xgkickEntryRuns=%llu\n",
                         blocks.size(), sigsPerPc.size(), (unsigned long long)totalPairs, (unsigned long long)totalCycles,
                         (unsigned long long)partial, (unsigned long long)partialPairs, (unsigned long long)conflictKeys,
                         (unsigned long long)conflictRuns, (unsigned long long)xg);
            uint64_t acc = 0; size_t k = 0;
            for (const MokBlockInfo *b : v)
            {
                acc += b->cycles; ++k;
                if (k <= 25 || k == 50 || k == 100 || k == 200 || k == v.size())
                    std::fprintf(stderr, "[blockstat] #%zu pc=0x%04x len=%u sigs@pc=%u runs=%llu cyc/run=%.1f cum=%.1f%% conflicts=%llu xg=%llu\n",
                                 k, b->pc, b->length, sigsPerPc[b->pc], (unsigned long long)b->runs,
                                 double(b->cycles) / double(b->runs), 100.0 * double(acc) / double(totalCycles),
                                 (unsigned long long)b->conflicts, (unsigned long long)b->xgkickEntries);
            }
        }
    } g_mokBlockStats;
}
extern "C" void mokVuBlockStatDump() { g_mokBlockStats.dump(); g_mokBlockStats.blocks.clear(); }
#ifdef MOK_VU_OPHIST
uint64_t g_mokVuOpHist[2][2048] = {};
#endif
}

// Per-cycle helpers are only called from this file; inlining them into run() removes a call
// per emulated cycle.
#if defined(_MSC_VER)
#define VU_FORCEINLINE __forceinline
#else
#define VU_FORCEINLINE inline __attribute__((always_inline))
#endif

namespace
{
    constexpr uint8_t laneForComponent(uint32_t component)
    {
        return static_cast<uint8_t>(1u << (3u - component));
    }

    // Helpers for the generated VU1 blocks (ps2_vu1_blocks_generated.inc); each mirrors the
    // interpreter code named in its comment exactly.
    VU_FORCEINLINE float vuBlkN(float value) // vuNormalizeOperand
    {
        uint32_t bits;
        std::memcpy(&bits, &value, sizeof(bits));
        const uint32_t exponent = bits & 0x7F800000u;
        if (exponent == 0u)
            bits &= 0x80000000u;
        else if (exponent == 0x7F800000u)
            bits = (bits & 0x80000000u) | 0x7F7FFFFFu;
        std::memcpy(&value, &bits, sizeof(value));
        return value;
    }

    VU_FORCEINLINE void vuBlkN4(const float *src, float *dst) // vuNormalizeOperand4
    {
        const __m128i bits = _mm_loadu_si128(reinterpret_cast<const __m128i *>(src));
        const __m128i expMask = _mm_set1_epi32(0x7F800000);
        const __m128i signMask = _mm_set1_epi32(static_cast<int>(0x80000000u));
        const __m128i exponent = _mm_and_si128(bits, expMask);
        const __m128i isZero = _mm_cmpeq_epi32(exponent, _mm_setzero_si128());
        const __m128i isMax = _mm_cmpeq_epi32(exponent, expMask);
        const __m128i sign = _mm_and_si128(bits, signMask);
        const __m128i keep = _mm_andnot_si128(_mm_or_si128(isZero, isMax), bits);
        const __m128i zeroed = _mm_and_si128(isZero, sign);
        const __m128i clamped = _mm_and_si128(isMax, _mm_or_si128(sign, _mm_set1_epi32(0x7F7FFFFF)));
        _mm_storeu_si128(reinterpret_cast<__m128i *>(dst), _mm_or_si128(keep, _mm_or_si128(zeroed, clamped)));
    }

    // Vector helpers for generated blocks: whole-register SSE operations, lane for lane the same
    // IEEE operations (and rounding mode) as the interpreter's scalar code.
    VU_FORCEINLINE __m128 vuBlkN4v(const float *src)
    {
        alignas(16) float tmp[4];
        vuBlkN4(src, tmp);
        return _mm_load_ps(tmp);
    }

    VU_FORCEINLINE __m128 vuBlkN4r(__m128 v) // vuNormalizeOperand4 on a register
    {
        const __m128i bits = _mm_castps_si128(v);
        const __m128i expMask = _mm_set1_epi32(0x7F800000);
        const __m128i signMask = _mm_set1_epi32(static_cast<int>(0x80000000u));
        const __m128i exponent = _mm_and_si128(bits, expMask);
        const __m128i isZero = _mm_cmpeq_epi32(exponent, _mm_setzero_si128());
        const __m128i isMax = _mm_cmpeq_epi32(exponent, expMask);
        const __m128i sign = _mm_and_si128(bits, signMask);
        const __m128i keep = _mm_andnot_si128(_mm_or_si128(isZero, isMax), bits);
        const __m128i zeroed = _mm_and_si128(isZero, sign);
        const __m128i clamped = _mm_and_si128(isMax, _mm_or_si128(sign, _mm_set1_epi32(0x7F7FFFFF)));
        return _mm_castsi128_ps(_mm_or_si128(keep, _mm_or_si128(zeroed, clamped)));
    }

    // The part of vuBlkN4r that arithmetic needs in run(): Inf/NaN patterns become +-FLT_MAX. Denormals stay, and
    // every arithmetic instruction reads them as +-0 (denormals-are-zero, set in run()).
    VU_FORCEINLINE __m128 vuBlkN4c(__m128 v)
    {
        const __m128i positive = _mm_min_epi32(_mm_castps_si128(v), _mm_set1_epi32(0x7F7FFFFF));
        return _mm_castsi128_ps(_mm_min_epu32(positive, _mm_set1_epi32(static_cast<int>(0xFF7FFFFFu))));
    }

    // dest mask (x = bit 3) -> lane mask.
    VU_FORCEINLINE __m128 vuBlkLaneMask(uint32_t dest)
    {
        return _mm_castsi128_ps(_mm_setr_epi32((dest & 8u) ? -1 : 0, (dest & 4u) ? -1 : 0, (dest & 2u) ? -1 : 0,
                                               (dest & 1u) ? -1 : 0));
    }

    VU_FORCEINLINE void vuBlkStoreDest(float *dst, __m128 value, uint32_t dest)
    {
        if (dest == 0xFu)
        {
            _mm_storeu_ps(dst, value);
            return;
        }
        const __m128 mask = vuBlkLaneMask(dest);
        _mm_storeu_ps(dst, _mm_or_ps(_mm_and_ps(mask, value), _mm_andnot_ps(mask, _mm_loadu_ps(dst))));
    }

    VU_FORCEINLINE float vuBlkBits(uint32_t bits)
    {
        float value;
        std::memcpy(&value, &bits, sizeof(value));
        return value;
    }

    // vuFloatToInt in ps2_vu1_upper.cpp.
    VU_FORCEINLINE int32_t vuBlkFloatToInt(float value, float scale)
    {
        const double scaled = static_cast<double>(value) * static_cast<double>(scale);
        if (scaled >= static_cast<double>(std::numeric_limits<int32_t>::max()))
            return std::numeric_limits<int32_t>::max();
        if (scaled <= static_cast<double>(std::numeric_limits<int32_t>::min()))
            return std::numeric_limits<int32_t>::min();
        return static_cast<int32_t>(scaled);
    }

    VU_FORCEINLINE float vuBlkIntBits(int32_t value)
    {
        float result;
        std::memcpy(&result, &value, sizeof(result));
        return result;
    }

    VU_FORCEINLINE int32_t vuBlkFloatAsInt(float value)
    {
        int32_t result;
        std::memcpy(&result, &value, sizeof(result));
        return result;
    }

    // CLIP in ps2_vu1_upper.cpp.
    VU_FORCEINLINE uint32_t vuBlkClipFlags(const float *vs, const float *vt)
    {
        uint32_t wBits = 0u;
        std::memcpy(&wBits, &vt[3], sizeof(wBits));
        const int32_t limit = (wBits & 0x7F800000u) != 0u ? static_cast<int32_t>(wBits & 0x7FFFFFFFu) : 0x007FFFFF;
        const auto exceeds = [limit](float value, uint32_t signMask) {
            uint32_t bits = 0u;
            std::memcpy(&bits, &value, sizeof(bits));
            bits ^= signMask;
            int32_t orderedBits = 0;
            std::memcpy(&orderedBits, &bits, sizeof(orderedBits));
            return orderedBits > limit;
        };
        uint32_t flags = 0u;
        if (exceeds(vs[0], 0x00000000u)) flags |= 0x01u;
        if (exceeds(vs[0], 0x80000000u)) flags |= 0x02u;
        if (exceeds(vs[1], 0x00000000u)) flags |= 0x04u;
        if (exceeds(vs[1], 0x80000000u)) flags |= 0x08u;
        if (exceeds(vs[2], 0x00000000u)) flags |= 0x10u;
        if (exceeds(vs[2], 0x80000000u)) flags |= 0x20u;
        return flags;
    }
}

void VU1Interpreter::addVfRead(InstructionUsage &usage, uint8_t reg, uint8_t lanes)
{
    if (lanes == 0u)
        return;
    for (uint32_t index = 0; index < usage.vfReadCount; ++index)
    {
        if (usage.vfRead[index].reg == reg)
        {
            usage.vfRead[index].lanes |= lanes;
            return;
        }
    }
    if (usage.vfReadCount < usage.vfRead.size())
        usage.vfRead[usage.vfReadCount++] = {reg, lanes};
}

void VU1Interpreter::addVfWrite(InstructionUsage &usage, uint8_t reg, uint8_t lanes)
{
    if (reg == 0u || lanes == 0u)
        return;
    if (usage.vfWrite.reg == 0u)
        usage.vfWrite = {reg, lanes};
    else if (usage.vfWrite.reg == reg)
        usage.vfWrite.lanes |= lanes;
}

uint8_t VU1Interpreter::vfReadLanes(const InstructionUsage &usage, uint8_t reg)
{
    for (uint32_t index = 0; index < usage.vfReadCount; ++index)
    {
        if (usage.vfRead[index].reg == reg)
            return usage.vfRead[index].lanes;
    }
    return 0u;
}

namespace
{
    // Clears the XGKICK state except its 64 KiB packet buffer: only bytes copied by the current
    // transfer are ever read, and zeroing the buffer on every kick cost ~13% of the EE thread.
    VU_FORCEINLINE void vuClearXgkick(uint32_t &sourceAddress, uint32_t &totalBytes, uint32_t &copiedBytes,
                                      uint32_t &currentTagEnd, uint32_t &cycleCredit, uint64_t &issueCycle,
                                      bool &active, bool &currentTagEop)
    {
        sourceAddress = totalBytes = copiedBytes = currentTagEnd = cycleCredit = 0u;
        issueCycle = 0u;
        active = currentTagEop = false;
    }
}
#define VU_CLEAR_XGKICK(x) vuClearXgkick((x).sourceAddress, (x).totalBytes, (x).copiedBytes, (x).currentTagEnd, \
                                         (x).cycleCredit, (x).issueCycle, (x).active, (x).currentTagEop)

VU1Interpreter::VU1Interpreter(Unit unit)
    : m_unit(unit)
{
    reset();
}

void VU1Interpreter::resetScheduler()
{
    m_vfBucketCount.fill(0);
    m_viBucketCount.fill(0);
    m_accBucketValid.fill(0);
    m_flagBucketCount.fill(0);
    m_fdiv = {};
    m_efu = {};
    m_store = {};
    VU_CLEAR_XGKICK(m_xgkick);
    m_vfReady.fill(0);
    m_viReady.fill(0);
    m_accReady.fill(0);
    m_viLatestWrite.fill(0);
    m_nextWriteSequence = 0;
    m_efuResourceReady = 0;
    m_workingClip = m_state.clip;
    m_viBranchBackupValue = 0;
    m_viBranchBackupReg = 0;
    m_viBranchBackupValid = false;
    m_stopRequested = false;
    m_pendingHaltD = false;
    m_pendingHaltT = false;
}

void VU1Interpreter::reset()
{
    std::memset(&m_state, 0, sizeof(m_state));
    m_state.vf[0][3] = 1.0f;
    m_state.q = 1.0f;
    m_state.r = 0x3F800000u;
    m_cycle = 0;
    resetScheduler();
}

float VU1Interpreter::broadcast(const float *vf, uint8_t bc)
{
    return vuNormalizeOperand(vf[bc & 3u]);
}

float VU1Interpreter::normalizeOperand(float value) const
{
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t exponent = (bits >> 23) & 0xFFu;
    if (exponent == 0u)
    {
        bits &= 0x80000000u;
    }
    else if (exponent == 0xFFu)
    {
        bits = (bits & 0x80000000u) | 0x7F7FFFFFu;
    }
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

float VU1Interpreter::normalizeResult(float value, uint32_t &laneFlags) const
{
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t sign = bits & 0x80000000u;
    const uint32_t magnitude = bits & 0x7FFFFFFFu;
    const uint32_t exponent = (bits >> 23) & 0xFFu;

    laneFlags = sign != 0u ? 0x2u : 0u;
    if (magnitude == 0u)
    {
        laneFlags |= 0x1u;
    }
    else if (exponent == 0u)
    {
        laneFlags |= 0x5u;
        bits = sign;
    }
    else if (exponent == 0xFFu)
    {
        laneFlags |= 0x8u;
        bits = sign | 0x7F7FFFFFu;
    }

    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

uint32_t VU1Interpreter::microAddressMask() const
{
    return m_unit == Unit::VU1 ? 0x3FFFu : 0x0FFFu;
}

int32_t VU1Interpreter::readBranchVi(uint8_t reg) const
{
    if (reg == 0u)
        return 0;
    if (m_viBranchBackupValid &&
        m_viBranchBackupReg == reg)
    {
        return m_viBranchBackupValue;
    }
    return m_state.vi[reg];
}

void VU1Interpreter::recordViWriteForBranch(uint8_t reg, int32_t oldValue)
{
    if (reg == 0u)
        return;
    m_viBranchBackupValue = oldValue;
    m_viBranchBackupReg = reg;
    m_viBranchBackupValid = true;
}

void VU1Interpreter::applyDest(float *dst, const float *result, uint8_t dest)
{
    if (dest & 0x8u)
        dst[0] = result[0];
    if (dest & 0x4u)
        dst[1] = result[1];
    if (dest & 0x2u)
        dst[2] = result[2];
    if (dest & 0x1u)
        dst[3] = result[3];
}

void VU1Interpreter::applyDestAcc(const float *result, uint8_t dest)
{
    applyDest(m_tmpAcc, result, dest);
}

void VU1Interpreter::normalizeFmacResult(float *result, uint8_t dest,
                                         uint8_t laneFlags[4])
{
    for (uint32_t component = 0; component < 4u; ++component)
    {
        laneFlags[component] = 0u;
        if ((dest & laneForComponent(component)) == 0u)
            continue;

        // Fast path: a normal, finite, non-zero result carries only the sign flag. The exact
        // recomputation is needed only to tell zero, underflow and overflow apart.
        if (vuIsNormalFinite(result[component]))
        {
            laneFlags[component] = vuSignBit(result[component]) ? 0x2u : 0u;
            continue;
        }

        long double exactResult = 0.0L;
        if (calculateFmacExactResult(component, exactResult))
        {
            laneFlags[component] = normalizeFmacExactResult(result[component], exactResult);
            continue;
        }

        uint32_t flags = 0u;
        result[component] = normalizeResult(result[component], flags);
        laneFlags[component] = static_cast<uint8_t>(flags);
    }
}

bool VU1Interpreter::calculateFmacExactResult(uint32_t component,
                                               long double &result) const
{
    const uint32_t upper = m_currentUpperInstruction;
    const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
    const uint8_t special = op >= 0x3Cu
                                ? static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu))
                                : 0xFFu;
    const uint8_t fs = FS(upper);
    const uint8_t ft = FT(upper);

    const auto operand = [this](float value)
    {
        return static_cast<long double>(vuNormalizeOperand(value));
    };
    const auto vs = [&](uint32_t lane)
    {
        return operand(m_state.vf[fs][lane]);
    };
    const auto vt = [&](uint32_t lane)
    {
        return operand(m_state.vf[ft][lane]);
    };
    const auto acc = [&](uint32_t lane)
    {
        return operand(m_state.acc[lane]);
    };

    const long double q = operand(m_state.q);
    const long double i = operand(m_state.i);

    if (op < 0x3Cu)
    {
        if (op <= 0x03u)
            result = vs(component) + vt(op & 3u);
        else if (op <= 0x07u)
            result = vs(component) - vt(op & 3u);
        else if (op <= 0x0Bu)
            result = acc(component) + vs(component) * vt(op & 3u);
        else if (op <= 0x0Fu)
            result = acc(component) - vs(component) * vt(op & 3u);
        else if (op >= 0x18u && op <= 0x1Bu)
            result = vs(component) * vt(op & 3u);
        else
        {
            switch (op)
            {
            case 0x1Cu:
                result = vs(component) * q;
                break;
            case 0x1Eu:
                result = vs(component) * i;
                break;
            case 0x20u:
                result = vs(component) + q;
                break;
            case 0x21u:
                result = acc(component) + vs(component) * q;
                break;
            case 0x22u:
                result = vs(component) + i;
                break;
            case 0x23u:
                result = acc(component) + vs(component) * i;
                break;
            case 0x24u:
                result = vs(component) - q;
                break;
            case 0x25u:
                result = acc(component) - vs(component) * q;
                break;
            case 0x26u:
                result = vs(component) - i;
                break;
            case 0x27u:
                result = acc(component) - vs(component) * i;
                break;
            case 0x28u:
                result = vs(component) + vt(component);
                break;
            case 0x29u:
                result = acc(component) + vs(component) * vt(component);
                break;
            case 0x2Au:
                result = vs(component) * vt(component);
                break;
            case 0x2Cu:
                result = vs(component) - vt(component);
                break;
            case 0x2Du:
                result = acc(component) - vs(component) * vt(component);
                break;
            case 0x2Eu:
            {
                static constexpr uint8_t left[4] = {1u, 2u, 0u, 3u};
                static constexpr uint8_t right[4] = {2u, 0u, 1u, 3u};
                result = component == 3u
                             ? 0.0L
                             : acc(component) - vs(left[component]) * vt(right[component]);
                break;
            }
            default:
                return false;
            }
        }
        return true;
    }

    if (special <= 0x03u)
        result = vs(component) + vt(special & 3u);
    else if (special <= 0x07u)
        result = vs(component) - vt(special & 3u);
    else if (special <= 0x0Bu)
        result = acc(component) + vs(component) * vt(special & 3u);
    else if (special <= 0x0Fu)
        result = acc(component) - vs(component) * vt(special & 3u);
    else if (special >= 0x18u && special <= 0x1Bu)
        result = vs(component) * vt(special & 3u);
    else
    {
        switch (special)
        {
        case 0x1Cu:
            result = vs(component) * q;
            break;
        case 0x1Eu:
            result = vs(component) * i;
            break;
        case 0x20u:
            result = vs(component) + q;
            break;
        case 0x21u:
            result = acc(component) + vs(component) * q;
            break;
        case 0x22u:
            result = vs(component) + i;
            break;
        case 0x23u:
            result = acc(component) + vs(component) * i;
            break;
        case 0x24u:
            result = vs(component) - q;
            break;
        case 0x25u:
            result = acc(component) - vs(component) * q;
            break;
        case 0x26u:
            result = vs(component) - i;
            break;
        case 0x27u:
            result = acc(component) - vs(component) * i;
            break;
        case 0x28u:
            result = vs(component) + vt(component);
            break;
        case 0x29u:
            result = acc(component) + vs(component) * vt(component);
            break;
        case 0x2Au:
            result = vs(component) * vt(component);
            break;
        case 0x2Cu:
            result = vs(component) - vt(component);
            break;
        case 0x2Du:
            result = acc(component) - vs(component) * vt(component);
            break;
        case 0x2Eu:
        {
            static constexpr uint8_t left[4] = {1u, 2u, 0u, 3u};
            static constexpr uint8_t right[4] = {2u, 0u, 1u, 3u};
            result = component == 3u
                         ? 0.0L
                         : vs(left[component]) * vt(right[component]);
            break;
        }
        default:
            return false;
        }
    }
    return true;
}

uint8_t VU1Interpreter::normalizeFmacExactResult(float &value,
                                                  long double exactResult) const
{
    const bool negative = std::signbit(exactResult);
    const long double magnitude = std::fabs(exactResult);
    const long double maximum = static_cast<long double>(std::numeric_limits<float>::max());
    const long double minimum = static_cast<long double>(std::numeric_limits<float>::min());
    uint8_t flags = negative ? 0x2u : 0u;

    uint32_t bits = negative ? 0x80000000u : 0u;
    if (magnitude == 0.0L)
    {
        flags |= 0x1u;
        std::memcpy(&value, &bits, sizeof(value));
    }
    else if (magnitude > maximum)
    {
        flags |= 0x8u;
        bits |= 0x7F7FFFFFu;
        std::memcpy(&value, &bits, sizeof(value));
    }
    else if (magnitude < minimum)
    {
        flags |= 0x5u;
        std::memcpy(&value, &bits, sizeof(value));
    }

    return flags;
}

uint32_t VU1Interpreter::calculateFmacProductSticky(uint8_t dest) const
{
    uint32_t extraSticky = 0u;
    const uint32_t upper = m_currentUpperInstruction;
    const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
    const uint8_t special = op >= 0x3Cu ? static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu)) : 0xFFu;
    const bool productSum =
        (op >= 0x08u && op <= 0x0Fu) ||
        op == 0x21u || op == 0x23u || op == 0x25u || op == 0x27u ||
        op == 0x29u || op == 0x2Du || op == 0x2Eu ||
        (special >= 0x08u && special <= 0x0Fu) ||
        special == 0x21u || special == 0x23u || special == 0x25u ||
        special == 0x27u || special == 0x29u || special == 0x2Du;
    if (!productSum)
        return 0u;

    const uint8_t fs = FS(upper);
    const uint8_t ft = FT(upper);
    for (uint32_t component = 0; component < 4u; ++component)
    {
        if ((dest & laneForComponent(component)) == 0u)
            continue;
        static constexpr uint8_t crossLeft[4] = {1u, 2u, 0u, 3u};
        static constexpr uint8_t crossRight[4] = {2u, 0u, 1u, 3u};
        const uint8_t leftComponent = op == 0x2Eu ? crossLeft[component] : static_cast<uint8_t>(component);
        const float left = vuNormalizeOperand(m_state.vf[fs][leftComponent]);
        float right = 0.0f;
        if ((op >= 0x08u && op <= 0x0Fu) || (special >= 0x08u && special <= 0x0Fu))
        {
            right = vuNormalizeOperand(m_state.vf[ft][(op >= 0x08u && op <= 0x0Fu ? op : special) & 3u]);
        }
        else if (op == 0x21u || op == 0x25u || special == 0x21u || special == 0x25u)
        {
            right = vuNormalizeOperand(m_state.q);
        }
        else if (op == 0x23u || op == 0x27u || special == 0x23u || special == 0x27u)
        {
            right = vuNormalizeOperand(m_state.i);
        }
        else if (op == 0x2Eu)
        {
            right = vuNormalizeOperand(m_state.vf[ft][crossRight[component]]);
        }
        else
        {
            right = vuNormalizeOperand(m_state.vf[ft][component]);
        }

        float product = left * right;
        if (vuIsNormalFinite(product))
        {
            // Normal product: only the sign can reach the sticky flags.
            extraSticky |= vuSignBit(product) ? 0x2u : 0u;
            continue;
        }
        const long double exactProduct = static_cast<long double>(left) * static_cast<long double>(right);
        const uint8_t productFlags = normalizeFmacExactResult(product, exactProduct);
        // Product-sum instructions report Z/S/U/O from the add/subtract result
        // as current flags, while every product condition accumulates into the
        // corresponding sticky flag.
        extraSticky |= productFlags & 0xFu;
    }
    return extraSticky;
}

VU_FORCEINLINE void VU1Interpreter::queueFlagEntry(const FlagPipelineEntry &entry)
{
    const uint32_t bidx = static_cast<uint32_t>(entry.readyCycle) & kBucketMask;
    uint8_t &count = m_flagBucketCount[bidx];
    if (count < m_flagBuckets[bidx].size())
    {
        FlagPipelineEntry &dst = m_flagBuckets[bidx][count++];
        dst = entry;
        dst.valid = true;
    }
    else
    {
        reportReservedInstruction(true, 0xFFFFFFFFu);
    }
}

void VU1Interpreter::updateFmacFlags(const uint8_t laneFlags[4], uint8_t dest,
                                     uint32_t extraSticky)
{
    if (dest == 0u)
        return;

    uint32_t mac = 0u;
    uint32_t status = 0u;
    for (uint32_t component = 0; component < 4u; ++component)
    {
        const uint8_t lane = laneForComponent(component);
        if ((dest & lane) == 0u)
            continue;

        const uint32_t flags = laneFlags[component];
        if ((flags & 0x1u) != 0u)
            mac |= lane;
        if ((flags & 0x2u) != 0u)
            mac |= static_cast<uint32_t>(lane) << 4;
        if ((flags & 0x4u) != 0u)
            mac |= static_cast<uint32_t>(lane) << 8;
        if ((flags & 0x8u) != 0u)
            mac |= static_cast<uint32_t>(lane) << 12;
        status |= flags;
    }

    FlagPipelineEntry entry{};
    entry.valid = true;
    entry.issueCycle = m_cycle;
    entry.readyCycle = m_cycle + kFmacLatency;
    entry.mac = mac;
    entry.status = status;
    entry.extraSticky = extraSticky;
    entry.writesMac = true;
    entry.writesStatus = true;
    queueFlagEntry(entry);
}

namespace
{
    // Fast FMAC flags for the common case where every written lane is a normal finite value
    // below FLT_MAX: then only the sign flags can be set and the result needs no adjustment.
    // Returns false when any written lane needs the exact path (zero, denormal, Inf/NaN, FLT_MAX).
    VU_FORCEINLINE bool vuFastFmacFlags(const float *result, uint8_t dest, uint32_t &mac, uint32_t &status)
    {
        // dest bit 3 = x = component 0; movemask bit c = component c.
        static constexpr uint8_t kReverse4[16] = {0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15};
        const __m128i bits = _mm_loadu_si128(reinterpret_cast<const __m128i *>(result));
        const __m128i expMask = _mm_set1_epi32(0x7F800000);
        const __m128i exponent = _mm_and_si128(bits, expMask);
        const __m128i magnitude = _mm_and_si128(bits, _mm_set1_epi32(0x7FFFFFFF));
        const __m128i bad = _mm_or_si128(_mm_or_si128(_mm_cmpeq_epi32(exponent, _mm_setzero_si128()),
                                                      _mm_cmpeq_epi32(exponent, expMask)),
                                         _mm_cmpeq_epi32(magnitude, _mm_set1_epi32(0x7F7FFFFF)));
        const uint32_t componentMask = kReverse4[dest & 0xFu];
        if ((static_cast<uint32_t>(_mm_movemask_ps(_mm_castsi128_ps(bad))) & componentMask) != 0u)
            return false;
        const uint32_t negative = static_cast<uint32_t>(_mm_movemask_ps(_mm_castsi128_ps(bits))) & componentMask;
        mac = static_cast<uint32_t>(kReverse4[negative]) << 4;
        status = negative != 0u ? 0x2u : 0u;
        return true;
    }

    // vuFastFmacFlags on a register (generated blocks).
    VU_FORCEINLINE bool vuFastFmacFlagsV(__m128 result, uint8_t dest, uint32_t &mac, uint32_t &status)
    {
        static constexpr uint8_t kReverse4[16] = {0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15};
        const __m128i bits = _mm_castps_si128(result);
        const __m128i expMask = _mm_set1_epi32(0x7F800000);
        const __m128i exponent = _mm_and_si128(bits, expMask);
        const __m128i magnitude = _mm_and_si128(bits, _mm_set1_epi32(0x7FFFFFFF));
        const __m128i bad = _mm_or_si128(_mm_or_si128(_mm_cmpeq_epi32(exponent, _mm_setzero_si128()),
                                                      _mm_cmpeq_epi32(exponent, expMask)),
                                         _mm_cmpeq_epi32(magnitude, _mm_set1_epi32(0x7F7FFFFF)));
        const uint32_t componentMask = kReverse4[dest & 0xFu];
        if ((static_cast<uint32_t>(_mm_movemask_ps(_mm_castsi128_ps(bad))) & componentMask) != 0u)
            return false;
        const uint32_t negative = static_cast<uint32_t>(_mm_movemask_ps(result)) & componentMask;
        mac = static_cast<uint32_t>(kReverse4[negative]) << 4;
        status = negative != 0u ? 0x2u : 0u;
        return true;
    }

    VU_FORCEINLINE uint32_t vuBlkMask(__m128 lanes) { return static_cast<uint32_t>(_mm_movemask_ps(lanes)); }

    // MAC and status flags of an FMAC result, for lanes that are normal (their sign) or +-0 with an exact result
    // of zero (exactZero, one bit a lane: Z plus the sign, as in vuFmacFlagsZeroV). False when a dest lane is
    // anything else: denormal, Inf/NaN, FLT_MAX, or a zero that is not exact.
    VU_FORCEINLINE bool vuBlkFlags(__m128 result, uint32_t exactZero, uint8_t dest, uint32_t &mac, uint32_t &status)
    {
        static constexpr uint8_t kReverse4[16] = {0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15};
        const __m128i bits = _mm_castps_si128(result);
        const __m128i twice = _mm_add_epi32(bits, bits); // the sign is gone: 0x01000000..0xFEFFFFFD is normal
        const uint32_t lanes = kReverse4[dest & 0xFu];
        const uint32_t bad = vuBlkMask(_mm_castsi128_ps(_mm_cmpgt_epi32(_mm_add_epi32(twice, _mm_set1_epi32(0x7F000000)), _mm_set1_epi32(0x7DFFFFFD)))) & lanes;
        const uint32_t zero = vuBlkMask(_mm_castsi128_ps(_mm_cmpeq_epi32(twice, _mm_setzero_si128()))) & lanes;
        const uint32_t negative = vuBlkMask(result) & lanes;
        mac = static_cast<uint32_t>(kReverse4[zero]) | (static_cast<uint32_t>(kReverse4[negative]) << 4);
        status = (negative != 0u ? 0x2u : 0u) | (zero != 0u ? 0x1u : 0u);
        return ((bad & ~zero) | (zero & ~exactZero)) == 0u;
    }

    // dest lanes that are +-0.
    VU_FORCEINLINE uint32_t vuBlkZeroLanes(__m128 result, uint8_t dest)
    {
        static constexpr uint8_t kReverse4[16] = {0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15};
        return vuBlkMask(_mm_cmpeq_ps(result, _mm_setzero_ps())) & kReverse4[dest & 0xFu];
    }

    VU_FORCEINLINE __m128 vuBlkVf0() { return _mm_setr_ps(0.0f, 0.0f, 0.0f, 1.0f); }

    // dest lanes from value, the others from old.
    VU_FORCEINLINE __m128 vuBlkSelect(__m128 value, __m128 old, uint32_t dest)
    {
        const __m128 mask = vuBlkLaneMask(dest);
        return _mm_or_ps(_mm_and_ps(mask, value), _mm_andnot_ps(mask, old));
    }

    // vuBlkFloatToInt on four clamped lanes: scaling by a power of two is exact (or overflows, which saturates
    // as well), and cvttps gives 0x80000000 for anything out of range.
    VU_FORCEINLINE __m128 vuBlkFtoi4(__m128 value, float scale)
    {
        const __m128 scaled = _mm_mul_ps(value, _mm_set1_ps(scale));
        const __m128i tooBig = _mm_castps_si128(_mm_cmpge_ps(scaled, _mm_set1_ps(2147483648.0f)));
        return _mm_castsi128_ps(_mm_xor_si128(_mm_cvttps_epi32(scaled), tooBig));
    }

    // DIV in ps2_vu1_lower.cpp (queueQ clamps the quotient).
    VU_FORCEINLINE float vuBlkDiv(float num, float den, uint32_t &statusDi)
    {
        if (den != 0.0f)
            return num / den;
        statusDi = num == 0.0f ? 0x10u : 0x20u;
        return std::signbit(num) != std::signbit(den) ? -std::numeric_limits<float>::max() : std::numeric_limits<float>::max();
    }

    // The two halves of a float vector as doubles (exact).
    VU_FORCEINLINE __m128d vuBlkLo(__m128 v) { return _mm_cvtps_pd(v); }
    VU_FORCEINLINE __m128d vuBlkHi(__m128 v) { return _mm_cvtps_pd(_mm_movehl_ps(v, v)); }

    // vuFastFmacFlagsV that also accepts +-0 lanes whose exact result (exactLo/exactHi: lanes x,y and
    // z,w as doubles) is zero too. For those the exact path (normalizeFmacExactResult) reports Z plus
    // the sign and keeps +-0 with that sign, which is the float result's own sign: a float sum,
    // difference or product that is exactly zero gets the same IEEE sign as its exact value.
    // Underflows (float zero, exact non-zero), denormals, Inf/NaN and FLT_MAX still return false.
    VU_FORCEINLINE bool vuFmacFlagsZeroV(__m128 result, __m128d exactLo, __m128d exactHi, uint8_t dest,
                                         uint32_t &mac, uint32_t &status)
    {
        static constexpr uint8_t kReverse4[16] = {0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15};
        const __m128i bits = _mm_castps_si128(result);
        const __m128i expMask = _mm_set1_epi32(0x7F800000);
        const __m128i exponent = _mm_and_si128(bits, expMask);
        const __m128i magnitude = _mm_and_si128(bits, _mm_set1_epi32(0x7FFFFFFF));
        const __m128i zero = _mm_cmpeq_epi32(magnitude, _mm_setzero_si128());
        const uint32_t exactZero = static_cast<uint32_t>(_mm_movemask_pd(_mm_cmpeq_pd(exactLo, _mm_setzero_pd()))) |
                                   (static_cast<uint32_t>(_mm_movemask_pd(_mm_cmpeq_pd(exactHi, _mm_setzero_pd()))) << 2);
        const __m128i bad = _mm_or_si128(
            _mm_or_si128(_mm_andnot_si128(zero, _mm_cmpeq_epi32(exponent, _mm_setzero_si128())),
                         _mm_cmpeq_epi32(exponent, expMask)),
            _mm_cmpeq_epi32(magnitude, _mm_set1_epi32(0x7F7FFFFF)));
        const uint32_t componentMask = kReverse4[dest & 0xFu];
        const uint32_t zeroLanes = static_cast<uint32_t>(_mm_movemask_ps(_mm_castsi128_ps(zero))) & componentMask;
        if (((static_cast<uint32_t>(_mm_movemask_ps(_mm_castsi128_ps(bad))) & componentMask) != 0u) ||
            (zeroLanes & ~exactZero) != 0u)
            return false;
        const uint32_t negative = static_cast<uint32_t>(_mm_movemask_ps(result)) & componentMask;
        mac = static_cast<uint32_t>(kReverse4[zeroLanes]) | (static_cast<uint32_t>(kReverse4[negative]) << 4);
        status = (negative != 0u ? 0x2u : 0u) | (zeroLanes != 0u ? 0x1u : 0u);
        return true;
    }
}

void VU1Interpreter::applyFmacDest(float *dst, float *result, uint8_t dest)
{
    uint32_t mac = 0u, status = 0u;
    if (dest != 0u && vuFastFmacFlags(result, dest, mac, status))
    {
        FlagPipelineEntry entry{};
        entry.valid = true;
        entry.issueCycle = m_cycle;
        entry.readyCycle = m_cycle + kFmacLatency;
        entry.mac = mac;
        entry.status = status;
        entry.extraSticky = calculateFmacProductSticky(dest);
        entry.writesMac = true;
        entry.writesStatus = true;
        queueFlagEntry(entry);
        applyDest(dst, result, dest);
        return;
    }
    uint8_t laneFlags[4]{};
    normalizeFmacResult(result, dest, laneFlags);
    updateFmacFlags(laneFlags, dest, calculateFmacProductSticky(dest));
    applyDest(dst, result, dest);
}

void VU1Interpreter::applyFmacDestAcc(float *result, uint8_t dest)
{
    uint32_t mac = 0u, status = 0u;
    if (dest != 0u && vuFastFmacFlags(result, dest, mac, status))
    {
        FlagPipelineEntry entry{};
        entry.valid = true;
        entry.issueCycle = m_cycle;
        entry.readyCycle = m_cycle + kFmacLatency;
        entry.mac = mac;
        entry.status = status;
        entry.extraSticky = calculateFmacProductSticky(dest);
        entry.writesMac = true;
        entry.writesStatus = true;
        queueFlagEntry(entry);
        applyDestAcc(result, dest);
        return;
    }
    uint8_t laneFlags[4]{};
    normalizeFmacResult(result, dest, laneFlags);
    updateFmacFlags(laneFlags, dest, calculateFmacProductSticky(dest));
    applyDestAcc(result, dest);
}

void VU1Interpreter::queueFsset(uint16_t immediate)
{
    const uint64_t ready = m_cycle + kFmacLatency;
    const uint32_t bidx = static_cast<uint32_t>(ready) & kBucketMask;
    for (uint32_t i = 0; i < m_flagBucketCount[bidx]; ++i)
    {
        FlagPipelineEntry &entry = m_flagBuckets[bidx][i];
        if (entry.valid && entry.issueCycle == m_cycle)
            entry.writesStatus = false;
    }

    FlagPipelineEntry entry{};
    entry.valid = true;
    entry.issueCycle = m_cycle;
    entry.readyCycle = ready;
    entry.status = static_cast<uint32_t>(immediate) & 0xFC0u;
    entry.writesSticky = true;
    queueFlagEntry(entry);
}

void VU1Interpreter::queueClip(uint32_t clip)
{
    m_workingClip = ((m_workingClip << 6) | (clip & 0x3Fu)) & 0xFFFFFFu;
    FlagPipelineEntry entry{};
    entry.valid = true;
    entry.issueCycle = m_cycle;
    entry.readyCycle = m_cycle + kFmacLatency;
    entry.clip = m_workingClip;
    entry.writesClip = true;
    queueFlagEntry(entry);
}

void VU1Interpreter::queueFcset(uint32_t clip)
{
    m_workingClip = clip & 0xFFFFFFu;
    const uint64_t ready = m_cycle + kFmacLatency;
    const uint32_t bidx = static_cast<uint32_t>(ready) & kBucketMask;
    for (uint32_t i = 0; i < m_flagBucketCount[bidx]; ++i)
    {
        FlagPipelineEntry &entry = m_flagBuckets[bidx][i];
        if (entry.valid && entry.issueCycle == m_cycle)
            entry.writesClip = false;
    }

    FlagPipelineEntry entry{};
    entry.valid = true;
    entry.issueCycle = m_cycle;
    entry.readyCycle = ready;
    entry.clip = m_workingClip;
    entry.writesClip = true;
    queueFlagEntry(entry);
}

void VU1Interpreter::queueQ(float value, uint32_t latency, uint32_t statusDi)
{
    uint32_t ignoredFlags = 0u;
    value = normalizeResult(value, ignoredFlags);
    m_fdiv.valid = true;
    m_fdiv.readyCycle = m_cycle + latency;
    m_fdiv.value = value;
    m_fdiv.statusDi = statusDi & 0x30u;
}

void VU1Interpreter::queueP(float value, uint32_t latency)
{
    uint32_t ignoredFlags = 0u;
    value = normalizeResult(value, ignoredFlags);
    for (ScalarPipelineEntry &entry : m_efu)
    {
        if (!entry.valid)
        {
            entry.valid = true;
            entry.readyCycle = m_cycle + latency;
            entry.value = value;
            m_efuResourceReady = m_cycle + (latency > 0u ? latency - 1u : 0u);
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFF9u);
}

void VU1Interpreter::queueStore(uint32_t address, const uint32_t words[4], uint8_t laneMask)
{
    if (m_store.valid)
    {
        reportReservedInstruction(false, 0xFFFFFFFCu);
        return;
    }
    m_store.valid = true;
    m_store.readyCycle = m_cycle + 1u;
    m_store.address = address;
    m_store.laneMask = laneMask;
    for (uint32_t i = 0; i < 4u; ++i)
        m_store.words[i] = words[i];
}

VU_FORCEINLINE void VU1Interpreter::queueVfWrite(uint8_t reg, uint8_t laneMask,
                                  const float value[4], uint32_t latency)
{
    if (reg == 0u || laneMask == 0u)
        return;
    // VF reads interlock on m_vfReady (calculatePairReadyCycle), so no reader can observe the
    // register before the write lands: write the value now and keep only the ready cycle.
    const uint64_t ready = m_cycle + latency;
    float *dst = m_state.vf[reg];
    uint64_t *readyLane = &m_vfReady[static_cast<uint32_t>(reg) * 4u];
    if (laneMask & 0x8u) { dst[0] = value[0]; readyLane[0] = ready; }
    if (laneMask & 0x4u) { dst[1] = value[1]; readyLane[1] = ready; }
    if (laneMask & 0x2u) { dst[2] = value[2]; readyLane[2] = ready; }
    if (laneMask & 0x1u) { dst[3] = value[3]; readyLane[3] = ready; }
}

VU_FORCEINLINE void VU1Interpreter::queueViWrite(uint8_t reg, int32_t value, uint32_t latency)
{
    if (reg == 0u)
        return;
    const uint64_t ready = m_cycle + latency;
    const uint64_t sequence = ++m_nextWriteSequence;
    m_viReady[reg] = ready;
    m_viLatestWrite[reg] = sequence;
    const uint32_t bidx = static_cast<uint32_t>(ready) & kBucketMask;
    uint8_t &count = m_viBucketCount[bidx];
    if (count >= m_viBuckets[bidx].size())
    {
        reportReservedInstruction(false, 0xFFFFFFF6u);
        return;
    }
    ViWriteEvent &ev = m_viBuckets[bidx][count++];
    ev.readyCycle = ready;
    ev.sequence = sequence;
    ev.value = value;
    ev.reg = reg;
}

VU_FORCEINLINE void VU1Interpreter::queueAccWrite(uint8_t laneMask, const float value[4], uint32_t latency)
{
    if (laneMask == 0u)
        return;
    // ACC reads interlock on m_accReady, so the value can be written immediately.
    const uint64_t ready = m_cycle + latency;
    for (uint32_t component = 0; component < 4u; ++component)
    {
        if ((laneMask & laneForComponent(component)) != 0u)
        {
            m_state.acc[component] = value[component];
            m_accReady[component] = ready;
        }
    }
}

VU_FORCEINLINE void VU1Interpreter::commitVfBucket(uint32_t bucket)
{
    const uint8_t count = m_vfBucketCount[bucket];
    m_vfBucketCount[bucket] = 0;
    for (uint32_t i = 0; i < count; ++i)
    {
        const VfWriteEvent &ev = m_vfBuckets[bucket][i];
        const uint8_t reg = ev.reg;
        const uint64_t ready = ev.readyCycle;
        for (uint32_t component = 0; component < 4u; ++component)
        {
            if ((ev.laneMask & laneForComponent(component)) == 0u)
                continue;
            const uint32_t flat = static_cast<uint32_t>(reg) * 4u + component;
            if (m_vfReady[flat] == ready)
            {
                m_state.vf[reg][component] = ev.value[component];
                m_vfReady[flat] = 0;
            }
        }
    }
}

VU_FORCEINLINE void VU1Interpreter::commitViBucket(uint32_t bucket)
{
    const uint8_t count = m_viBucketCount[bucket];
    m_viBucketCount[bucket] = 0;
    for (uint32_t i = 0; i < count; ++i)
    {
        const ViWriteEvent &ev = m_viBuckets[bucket][i];
        if (m_viLatestWrite[ev.reg] == ev.sequence &&
            m_viReady[ev.reg] == ev.readyCycle)
        {
            m_state.vi[ev.reg] = static_cast<int16_t>(ev.value);
            m_viReady[ev.reg] = 0;
        }
    }
}

void VU1Interpreter::commitAccBucket(uint32_t bucket)
{
    if (m_accBucketValid[bucket] == 0u)
        return;
    m_accBucketValid[bucket] = 0;
    const AccWriteEvent &ev = m_accBuckets[bucket];
    for (uint32_t component = 0; component < 4u; ++component)
    {
        if ((ev.laneMask & laneForComponent(component)) != 0u && m_accReady[component] == ev.readyCycle)
        {
            m_state.acc[component] = ev.value[component];
            m_accReady[component] = 0;
        }
    }
}

VU_FORCEINLINE void VU1Interpreter::commitFlagBucket(uint32_t bucket)
{
    const uint8_t count = m_flagBucketCount[bucket];
    m_flagBucketCount[bucket] = 0;
    for (uint32_t i = 0; i < count; ++i)
    {
        const FlagPipelineEntry &entry = m_flagBuckets[bucket][i];
        if (!entry.valid)
            continue;
        if (entry.writesMac)
            m_state.mac = entry.mac;
        if (entry.writesStatus)
        {
            const uint32_t current = entry.status & 0xFu;
            m_state.status = (m_state.status & 0xFF0u) | current | ((current | entry.extraSticky) << 6);
        }
        if (entry.writesSticky)
            m_state.status = (m_state.status & 0x03Fu) | (entry.status & 0xFC0u);
        if (entry.writesClip)
            m_state.clip = entry.clip;
    }
}

VU_FORCEINLINE void VU1Interpreter::commitDuePipelines()
{
    const uint32_t bidx = static_cast<uint32_t>(m_cycle) & kBucketMask;
    if (m_flagBucketCount[bidx] != 0u)
        commitFlagBucket(bidx);

    if (m_fdiv.valid && m_fdiv.readyCycle <= m_cycle)
    {
        m_state.q = m_fdiv.value;
        const uint32_t currentDi = m_fdiv.statusDi & 0x30u;
        m_state.status = (m_state.status & 0xFCFu) | currentDi | (currentDi << 6);
        m_fdiv = {};
    }

    for (ScalarPipelineEntry &entry : m_efu)
    {
        if (entry.valid && entry.readyCycle <= m_cycle)
        {
            m_state.p = entry.value;
            entry = {};
        }
    }

    if (m_store.valid && m_store.readyCycle <= m_cycle)
    {
        if (m_activeVuData && m_store.address + 16u <= m_activeVuDataSize)
        {
            uint32_t oldWords[4]{};
            std::memcpy(oldWords, m_activeVuData + m_store.address, sizeof(oldWords));
            for (uint32_t component = 0; component < 4u; ++component)
            {
                if ((m_store.laneMask & laneForComponent(component)) != 0u)
                    oldWords[component] = m_store.words[component];
            }
            std::memcpy(m_activeVuData + m_store.address, oldWords, sizeof(oldWords));
        }
        m_store = {};
    }

    if (m_vfBucketCount[bidx] != 0u)
        commitVfBucket(bidx);
    if (m_viBucketCount[bidx] != 0u)
        commitViBucket(bidx);
    if (m_accBucketValid[bidx] != 0u)
        commitAccBucket(bidx);
}

void VU1Interpreter::progressXgkick()
{
    if (!m_xgkick.active || !m_activeVuData || m_activeVuDataSize == 0u)
        return;

    ++m_xgkick.cycleCredit;
    while (m_xgkick.active && m_xgkick.cycleCredit >= 2u)
    {
        m_xgkick.cycleCredit -= 2u;
        if (m_xgkick.copiedBytes > XgkickPipeline::kBufferSize - 16u)
        {
            reportReservedInstruction(false, 0xFFFFFFFBu);
            m_xgkick.active = false;
            return;
        }

        const uint32_t qwordOffset = m_xgkick.copiedBytes;
        uint32_t source = m_xgkick.sourceAddress + qwordOffset;
        if (source >= m_activeVuDataSize) // seldom, and a division is slow
            source %= m_activeVuDataSize;
        const uint32_t first = m_activeVuDataSize - source;
        if (first >= 16u)
        {
            std::memcpy(m_xgkick.packet.data() + qwordOffset, m_activeVuData + source, 16u);
        }
        else
        {
            std::memcpy(m_xgkick.packet.data() + qwordOffset, m_activeVuData + source, first);
            std::memcpy(m_xgkick.packet.data() + qwordOffset + first, m_activeVuData, 16u - first);
        }
        m_xgkick.copiedBytes += 16u;

        if (m_xgkick.currentTagEnd == 0u)
        {
            uint64_t tagLo = 0;
            std::memcpy(&tagLo, m_xgkick.packet.data() + qwordOffset, sizeof(tagLo));
            const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
            const uint32_t format = static_cast<uint32_t>((tagLo >> 58) & 0x3u);
            uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
            if (nreg == 0u)
                nreg = 16u;

            uint64_t tagBytes = 16u;
            if (format == 0u)
                tagBytes += static_cast<uint64_t>(nloop) * nreg * 16u;
            else if (format == 1u)
                tagBytes += ((static_cast<uint64_t>(nloop) * nreg + 1u) & ~1ull) * 8u;
            else if (format == 2u || format == 3u)
                tagBytes += static_cast<uint64_t>(nloop) * 16u;
            else
            {
                reportReservedInstruction(false, 0xFFFFFFF8u);
                m_xgkick.active = false;
                return;
            }

            if (tagBytes > XgkickPipeline::kBufferSize - qwordOffset)
            {
                reportReservedInstruction(false, 0xFFFFFFFBu);
                m_xgkick.active = false;
                return;
            }
            m_xgkick.currentTagEnd = qwordOffset + static_cast<uint32_t>(tagBytes);
            m_xgkick.currentTagEop = ((tagLo >> 15) & 1u) != 0u;
            if (m_xgkick.currentTagEop)
                m_xgkick.totalBytes = m_xgkick.currentTagEnd;
        }

        if (m_xgkick.copiedBytes >= m_xgkick.currentTagEnd)
        {
            if (m_xgkick.currentTagEop)
                finishXgkick();
            else
            {
                m_xgkick.currentTagEnd = 0u;
                m_xgkick.currentTagEop = false;
            }
        }
    }
}

void VU1Interpreter::finishXgkick()
{
    if (!m_xgkick.active)
        return;

    if (m_activeMemory)
        m_activeMemory->submitGifPacket(GifPathId::Path1, m_xgkick.packet.data(), m_xgkick.totalBytes);
    else if (m_activeGs)
        m_activeGs->processGIFPacket(m_xgkick.packet.data(), m_xgkick.totalBytes);
    m_xgkick.active = false;
}

void VU1Interpreter::startXgkick(uint32_t qwordAddress)
{
    if (m_unit != Unit::VU1 || !m_activeVuData || m_activeVuDataSize < 16u)
        return;

    const uint32_t sourceAddress = (qwordAddress * 16u) % m_activeVuDataSize;
    VU_CLEAR_XGKICK(m_xgkick);
    m_xgkick.active = true;
    m_xgkick.sourceAddress = sourceAddress;
    m_xgkick.cycleCredit = 1u;
    m_xgkick.issueCycle = m_cycle;
}

VU_FORCEINLINE void VU1Interpreter::advanceOneCycle()
{
    ++m_cycle;
    m_state.cycles = m_cycle;
    commitDuePipelines();
    if (m_xgkick.active)
        progressXgkick();
}

void VU1Interpreter::advanceTo(uint64_t targetCycle)
{
    while (m_cycle < targetCycle)
        advanceOneCycle();
}

bool VU1Interpreter::pipelinesPending() const
{
    if (m_fdiv.valid || m_xgkick.active || m_store.valid)
        return true;
    for (const ScalarPipelineEntry &entry : m_efu)
        if (entry.valid)
            return true;
    for (uint32_t i = 0; i < kBucketCount; ++i)
    {
        if (m_vfBucketCount[i] != 0u || m_viBucketCount[i] != 0u ||
            m_accBucketValid[i] != 0u || m_flagBucketCount[i] != 0u)
            return true;
    }
    return false;
}

void VU1Interpreter::flushPipelines()
{
    for (;;)
    {
        if (!m_xgkick.active)
        {
            while (pipelinesPending())
                advanceOneCycle();
            return;
        }
        // A program usually ends with its last XGKICK still copying out (2 cycles a qword, hundreds of
        // cycles). Once nothing else is in flight, commitDuePipelines() has nothing left to do on those
        // cycles, so step only the transfer instead of rescanning every pipeline bucket per cycle.
        bool other = m_fdiv.valid || m_store.valid;
        for (const ScalarPipelineEntry &entry : m_efu)
            other = other || entry.valid;
        for (uint32_t i = 0; i < kBucketCount && !other; ++i)
            other = m_vfBucketCount[i] != 0u || m_viBucketCount[i] != 0u || m_accBucketValid[i] != 0u ||
                    m_flagBucketCount[i] != 0u;
        if (other || !m_activeVuData || m_activeVuDataSize == 0u)
        {
            advanceOneCycle();
            continue;
        }
        while (m_xgkick.active)
        {
            // All but the last quadword of the current tag in one go (2 cycles each, less the credit already
            // earned): VU memory cannot change here, and only the last one can end the tag.
            if (m_xgkick.currentTagEnd > m_xgkick.copiedBytes + 16u && m_xgkick.cycleCredit < 2u)
            {
                const uint32_t bytes = m_xgkick.currentTagEnd - m_xgkick.copiedBytes - 16u;
                uint32_t done = 0u;
                while (done < bytes)
                {
                    const uint32_t source = (m_xgkick.sourceAddress + m_xgkick.copiedBytes + done) % m_activeVuDataSize;
                    const uint32_t chunk = std::min(bytes - done, m_activeVuDataSize - source);
                    std::memcpy(m_xgkick.packet.data() + m_xgkick.copiedBytes + done, m_activeVuData + source, chunk);
                    done += chunk;
                }
                m_cycle += bytes / 8u - m_xgkick.cycleCredit;
                m_xgkick.cycleCredit = 0u;
                m_xgkick.copiedBytes += bytes;
            }
            ++m_cycle;
            m_state.cycles = m_cycle;
            progressXgkick();
        }
        return;
    }
}

VU_FORCEINLINE uint64_t VU1Interpreter::calculatePairReadyCycle(const DecodedInstructionPair &decoded) const
{
    uint64_t ready = m_cycle;
    const uint32_t vfCount = decoded.vfDepCount;
    for (uint32_t i = 0; i < vfCount; ++i)
    {
        const uint64_t r = m_vfReady[decoded.vfDeps[i]];
        if (r > ready)
            ready = r;
    }
    const uint32_t viCount = decoded.viDepCount;
    for (uint32_t i = 0; i < viCount; ++i)
    {
        const uint64_t r = m_viReady[decoded.viDeps[i]];
        if (r > ready)
            ready = r;
    }
    const uint8_t accMask = decoded.accDepMask;
    if (accMask != 0u)
    {
        if ((accMask & 0x8u) != 0u && m_accReady[0] > ready)
            ready = m_accReady[0];
        if ((accMask & 0x4u) != 0u && m_accReady[1] > ready)
            ready = m_accReady[1];
        if ((accMask & 0x2u) != 0u && m_accReady[2] > ready)
            ready = m_accReady[2];
        if ((accMask & 0x1u) != 0u && m_accReady[3] > ready)
            ready = m_accReady[3];
    }
    const uint8_t rf = decoded.readyFlags;
    if ((rf & ReadyNeedFdiv) != 0u && m_fdiv.valid && m_fdiv.readyCycle > ready)
        ready = m_fdiv.readyCycle;
    if ((rf & ReadyNeedEfuResource) != 0u && m_efuResourceReady > ready)
        ready = m_efuResourceReady;
    if ((rf & ReadyWaitP) != 0u)
    {
        for (const ScalarPipelineEntry &entry : m_efu)
            if (entry.valid && entry.readyCycle > ready)
                ready = entry.readyCycle;
    }
    if ((rf & ReadyLowerXgkick) != 0u && m_xgkick.active && m_cycle + 1u > ready)
        ready = m_cycle + 1u;
    return ready;
}

void VU1Interpreter::finishDecodedPair(DecodedInstructionPair &decoded) const
{
    decoded.suppressedLowerVf = 0;
    decoded.vfDepCount = 0;
    decoded.viDepCount = 0;
    decoded.accDepMask = 0;
    decoded.readyFlags = 0;
    decoded.lowerViWriteReg = 0;
    decoded.lowerViWriteLatency = 0;
    decoded.lowerDelaysBranchRead = false;

    const InstructionUsage *usages[2] = {&decoded.upperUsage, &decoded.lowerUsage};
    for (const InstructionUsage *usage : usages)
    {
        for (uint32_t index = 0; index < usage->vfReadCount; ++index)
        {
            const VfAccess &access = usage->vfRead[index];
            const uint8_t base = static_cast<uint8_t>(access.reg * 4u);
            for (uint32_t component = 0; component < 4u; ++component)
            {
                if ((access.lanes & laneForComponent(component)) != 0u &&
                    decoded.vfDepCount < sizeof(decoded.vfDeps))
                {
                    decoded.vfDeps[decoded.vfDepCount++] = static_cast<uint8_t>(base + component);
                }
            }
        }
        for (uint32_t reg = 1; reg < 16u; ++reg)
        {
            if ((usage->viRead & (1u << reg)) != 0u && decoded.viDepCount < sizeof(decoded.viDeps))
                decoded.viDeps[decoded.viDepCount++] = static_cast<uint8_t>(reg);
        }
    }
    decoded.accDepMask = static_cast<uint8_t>(decoded.upperUsage.accRead | decoded.lowerUsage.accRead);

    if (decoded.lowerUsage.pipeline == PipelineFdiv)
        decoded.readyFlags |= ReadyNeedFdiv;
    if (decoded.lowerUsage.pipeline == PipelineEfu)
        decoded.readyFlags |= ReadyNeedEfuResource;
    if (decoded.lowerUsage.waitP)
        decoded.readyFlags |= ReadyWaitP;
    if (decoded.lowerUsage.pipeline == PipelineXgkick)
        decoded.readyFlags |= ReadyLowerXgkick;

    if (decoded.lowerUsage.viWrite != 0u)
    {
        uint32_t reg = 1u;
        while (reg < 16u && (decoded.lowerUsage.viWrite & (1u << reg)) == 0u)
            ++reg;
        decoded.lowerViWriteReg = static_cast<uint8_t>(reg);
        decoded.lowerViWriteLatency = decoded.lowerUsage.viLatency != 0u
                                          ? decoded.lowerUsage.viLatency
                                          : decoded.lowerUsage.latency;
    }
    decoded.lowerDelaysBranchRead = decoded.lowerUsage.delaysNextBranchRead;

    const uint8_t upperWriteReg = decoded.upperUsage.vfWrite.reg;
    if (upperWriteReg != 0u && decoded.lowerUsage.vfWrite.reg == upperWriteReg)
        decoded.suppressedLowerVf = upperWriteReg;
}

VU1Interpreter::InstructionUsage VU1Interpreter::decodeUpperUsage(uint32_t upper) const
{
    InstructionUsage usage;
    usage.pipeline = PipelineFmac;
    usage.latency = kFmacLatency;

    const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
    const uint8_t dest = DEST(upper);
    const uint8_t fs = FS(upper);
    const uint8_t ft = FT(upper);
    const uint8_t fd = FD(upper);

    if (op <= 0x2Fu)
    {
        addVfRead(usage, fs, dest);
        addVfWrite(usage, fd, dest);
        if (op <= 0x1Bu)
            addVfRead(usage, ft, laneForComponent(op & 3u));
        else if (op >= 0x28u)
            addVfRead(usage, ft, op == 0x2Eu ? 0xEu : dest);
        if (op == 0x08u || op == 0x09u || op == 0x0Au || op == 0x0Bu ||
            op == 0x0Cu || op == 0x0Du || op == 0x0Eu || op == 0x0Fu ||
            op == 0x21u || op == 0x23u || op == 0x25u || op == 0x27u ||
            op == 0x29u || op == 0x2Du || op == 0x2Eu)
        {
            usage.accRead = dest;
        }
        return usage;
    }

    if (op >= 0x3Cu)
    {
        const uint8_t special = static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu));
        const bool writesAcc =
            special <= 0x0Fu ||
            (special >= 0x18u && special <= 0x1Cu) ||
            special == 0x1Eu ||
            (special >= 0x20u && special <= 0x2Au) ||
            (special >= 0x2Cu && special <= 0x2Eu);
        if (writesAcc)
        {
            addVfRead(usage, fs, dest);
            if (special <= 0x1Bu)
                addVfRead(usage, ft, laneForComponent(special & 3u));
            else if ((special >= 0x28u && special <= 0x2Eu))
                addVfRead(usage, ft, special == 0x2Eu ? 0xEu : dest);
            usage.accWrite = dest;
            if ((special >= 0x08u && special <= 0x0Fu) ||
                special == 0x21u || special == 0x23u || special == 0x25u ||
                special == 0x27u || special == 0x29u || special == 0x2Du)
            {
                usage.accRead = dest;
            }
        }
        else if (special >= 0x10u && special <= 0x17u)
        {
            addVfRead(usage, fs, dest);
            addVfWrite(usage, ft, dest);
        }
        else if (special == 0x1Du)
        {
            addVfRead(usage, fs, dest);
            addVfWrite(usage, ft, dest);
        }
        else if (special == 0x1Fu)
        {
            addVfRead(usage, fs, 0xEu);
            addVfRead(usage, ft, 0x1u);
            usage.writesClip = true;
        }
        else if (special != 0x2Fu && special != 0x30u)
        {
            usage.reserved = true;
        }
        return usage;
    }

    usage.reserved = true;
    return usage;
}

VU1Interpreter::InstructionUsage VU1Interpreter::decodeLowerUsage(uint32_t lower) const
{
    InstructionUsage usage;
    if (lower == 0u || lower == 0x8000033Cu)
        return usage;

    const uint8_t opHi = static_cast<uint8_t>((lower >> 25) & 0x7Fu);
    const uint8_t vfT = FT(lower);
    const uint8_t vfS = FS(lower);
    const uint8_t viT = VIT(lower);
    const uint8_t viS = VIS(lower);
    const uint8_t viD = VID(lower);
    const uint8_t dest = DEST(lower);
    auto readVi = [&](uint8_t reg)
    {
        if (reg != 0u)
            usage.viRead |= static_cast<uint16_t>(1u << reg);
    };
    auto writeVi = [&](uint8_t reg)
    {
        if (reg != 0u)
            usage.viWrite |= static_cast<uint16_t>(1u << reg);
    };

    switch (opHi)
    {
    case 0x00:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        addVfWrite(usage, vfT, dest);
        return usage;
    case 0x01:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viT);
        addVfRead(usage, vfS, dest);
        return usage;
    case 0x04:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x05:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viS);
        readVi(viT);
        return usage;
    case 0x08:
    case 0x09:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x10:
    case 0x12:
    case 0x13:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.readsClip = true;
        writeVi(1u);
        return usage;
    case 0x11:
        usage.pipeline = PipelineFmac;
        usage.latency = kFmacLatency;
        usage.writesClip = true;
        return usage;
    case 0x14:
    case 0x16:
    case 0x17:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        writeVi(viT);
        return usage;
    case 0x15:
        usage.pipeline = PipelineFmac;
        usage.latency = kFmacLatency;
        return usage;
    case 0x18:
    case 0x1A:
    case 0x1B:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x1C:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.readsClip = true;
        writeVi(viT);
        return usage;
    case 0x20:
        usage.pipeline = PipelineBranch;
        return usage;
    case 0x21:
        usage.pipeline = PipelineBranch;
        usage.latency = 1u;
        writeVi(viT);
        return usage;
    case 0x24:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        return usage;
    case 0x25:
        usage.pipeline = PipelineBranch;
        usage.latency = 1u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x28:
    case 0x29:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        readVi(viT);
        return usage;
    case 0x2C:
    case 0x2D:
    case 0x2E:
    case 0x2F:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        return usage;
    case 0x40:
        break;
    default:
        usage.reserved = true;
        return usage;
    }

    const uint8_t direct = static_cast<uint8_t>(lower & 0x3Fu);
    if (direct == 0x30u || direct == 0x31u || direct == 0x34u || direct == 0x35u)
    {
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        readVi(viT);
        writeVi(viD);
        return usage;
    }
    if (direct == 0x32u)
    {
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viT);
        return usage;
    }
    if (direct < 0x3Cu)
    {
        usage.reserved = true;
        return usage;
    }

    const uint8_t special = static_cast<uint8_t>((lower & 3u) | ((lower >> 4) & 0x7Cu));
    switch (special)
    {
    case 0x30:
    case 0x31:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfRead(usage, vfS, special == 0x31u ? 0xFu : dest);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x34:
    case 0x36:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        usage.viLatency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viS);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x35:
    case 0x37:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viT);
        writeVi(viT);
        addVfRead(usage, vfS, dest);
        break;
    case 0x38:
        usage.pipeline = PipelineFdiv;
        usage.latency = 7u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x39:
        usage.pipeline = PipelineFdiv;
        usage.latency = 7u;
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x3A:
        usage.pipeline = PipelineFdiv;
        usage.latency = 13u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x3B:
        usage.pipeline = PipelineFdiv;
        usage.waitQ = true;
        break;
    case 0x3C:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        writeVi(viT);
        break;
    case 0x3D:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        readVi(viS);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x3E:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        writeVi(viT);
        break;
    case 0x3F:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viS);
        readVi(viT);
        break;
    case 0x40:
    case 0x41:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfWrite(usage, vfT, dest);
        break;
    case 0x42:
    case 0x43:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        break;
    case 0x64:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfWrite(usage, vfT, dest);
        break;
    case 0x68:
    case 0x69:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        writeVi(viT);
        break;
    case 0x6C:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineXgkick;
        usage.latency = 2u;
        readVi(viS);
        break;
    case 0x70:
    case 0x71:
    case 0x72:
    case 0x73:
    case 0x74:
    case 0x75:
    case 0x76:
    case 0x77:
    case 0x78:
    case 0x79:
    case 0x7A:
    case 0x7C:
    case 0x7D:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineEfu;
        switch (special)
        {
        case 0x70:
            usage.latency = 11u;
            break;
        case 0x71:
        case 0x72:
        case 0x77:
            usage.latency = 18u;
            break;
        case 0x73:
            usage.latency = 24u;
            break;
        case 0x74:
        case 0x75:
        case 0x7C:
            usage.latency = 54u;
            break;
        case 0x76:
        case 0x78:
        case 0x7A:
            usage.latency = 12u;
            break;
        case 0x79:
            usage.latency = 29u;
            break;
        case 0x7D:
            usage.latency = 44u;
            break;
        default:
            break;
        }
        if (special >= 0x70u && special <= 0x73u)
            addVfRead(usage, vfS, 0xEu);
        else if (special == 0x74u)
            addVfRead(usage, vfS, 0xCu);
        else if (special == 0x75u)
            addVfRead(usage, vfS, 0xAu);
        else if (special == 0x76u)
            addVfRead(usage, vfS, 0xFu);
        else
            addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        break;
    case 0x7B:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineEfu;
        usage.waitP = true;
        break;
    default:
        usage.reserved = true;
        break;
    }
    return usage;
}

VU1Interpreter::DecodedInstructionPair VU1Interpreter::decodeInstructionPair(const uint8_t *vuCode, uint32_t pc) const
{
    DecodedInstructionPair decoded;
    std::memcpy(&decoded.lower, vuCode + pc, sizeof(decoded.lower));
    std::memcpy(&decoded.upper, vuCode + pc + sizeof(decoded.lower), sizeof(decoded.upper));
    decoded.iBit = (decoded.upper & 0x80000000u) != 0u;
    decoded.eBit = (decoded.upper & 0x40000000u) != 0u;
    decoded.mBit = (decoded.upper & 0x20000000u) != 0u;
    decoded.dBit = (decoded.upper & 0x10000000u) != 0u;
    decoded.tBit = (decoded.upper & 0x08000000u) != 0u;
    decoded.upperUsage = decodeUpperUsage(decoded.upper);
    if (!decoded.iBit)
        decoded.lowerUsage = decodeLowerUsage(decoded.lower);
    finishDecodedPair(decoded);
    return decoded;
}

void VU1Interpreter::rebuildDecodedCodeCache(const uint8_t *vuCode, uint32_t codeSize,
                                             const PS2Memory *memory, uint64_t generation)
{
    const uint32_t pairCount = std::min<uint32_t>(codeSize / 8u, kMaxDecodedPairs);
    for (uint32_t i = 0; i < pairCount; ++i)
        m_decodedCodeCache[i] = decodeInstructionPair(vuCode, i * 8u);

    m_cachedVuCode = vuCode;
    m_cachedMemory = memory;
    m_cachedCodeSize = codeSize;
    m_cachedCodeGeneration = generation;
    m_decodedCodeCacheValid = true;
}

void VU1Interpreter::reportReservedInstruction(bool upper, uint32_t instruction)
{
    RUNTIME_ERROR(
        "[VU" << (m_unit == Unit::VU1 ? "1" : "0")
              << " reserved " << (upper ? "upper" : "lower")
              << "] cycle=" << m_cycle
              << " pc=0x" << std::hex << m_state.pc
              << " instruction=0x" << instruction
              << std::dec << '\n');
    m_stopRequested = true;
}

void VU1Interpreter::execute(uint8_t *vuCode, uint32_t codeSize,
                             uint8_t *vuData, uint32_t dataSize,
                             GS &gs, PS2Memory *memory,
                             uint32_t startPC, uint32_t top, uint32_t itop,
                             uint32_t maxCycles)
{
    resetScheduler();
    m_state.pc = startPC & microAddressMask();
    m_state.ebit = false;
    m_state.haltAfterDelaySlot = false;
    m_state.stoppedByD = false;
    m_state.stoppedByT = false;
    m_state.top = top;
    m_state.itop = itop;
    m_state.branchPending = false;
    m_state.branchTarget = 0;
    m_state.branchDelay = 0;
    m_state.vf[0][0] = 0.0f;
    m_state.vf[0][1] = 0.0f;
    m_state.vf[0][2] = 0.0f;
    m_state.vf[0][3] = 1.0f;
    run(vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);
}

void VU1Interpreter::resume(uint8_t *vuCode, uint32_t codeSize,
                            uint8_t *vuData, uint32_t dataSize,
                            GS &gs, PS2Memory *memory,
                            uint32_t top, uint32_t itop, uint32_t maxCycles)
{
    m_state.top = top;
    m_state.itop = itop;
    m_state.stoppedByD = false;
    m_state.stoppedByT = false;
    run(vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);
}

void VU1Interpreter::run(uint8_t *vuCode, uint32_t codeSize,
                         uint8_t *vuData, uint32_t dataSize,
                         GS &gs, PS2Memory *memory, uint32_t maxCycles)
{
    m_activeVuData = vuData;
    m_activeVuDataSize = dataSize;
    m_activeGs = &gs;
    m_activeMemory = memory;

    // The VU has no denormals: read them as zero and flush them to zero (DAZ, FTZ), as the operand and result rules say.
    // 0x6000: round toward zero. All of this is SSE arithmetic; fesetround() costs more than a short program.
    const unsigned int previousCsr = _mm_getcsr();
    _mm_setcsr(previousCsr | 0x8040u | 0x6000u);
    const uint64_t budgetEnd = m_cycle + maxCycles;
    bool programEnded = false;

    const DecodedInstructionPair *decodedCache = nullptr;
    uint32_t decodedPairCount = 0;
    const bool trackedCode =
        memory != nullptr &&
        ((m_unit == Unit::VU1 && vuCode == memory->getVU1Code()) ||
         (m_unit == Unit::VU0 && vuCode == memory->getVU0Code()));
    // Only one thread runs VU1 at a time (the EE thread, or the worker while the EE waits for it).
    struct Known
    {
        std::vector<uint8_t> code;
        std::vector<DecodedInstructionPair> pairs;
        uint64_t used = 0u;
    };
    static std::vector<Known> known;
    static uint64_t knownUses = 0u;
    static const VU1Interpreter *knownFor = nullptr; // whose current program knownPairs is
    static const DecodedInstructionPair *knownPairs = nullptr;
    if (trackedCode)
    {
        const uint64_t generation = m_unit == Unit::VU1 ? memory->getVU1CodeGeneration() : memory->getVU0CodeGeneration();
        if (!m_decodedCodeCacheValid ||
            m_cachedVuCode != vuCode ||
            m_cachedMemory != memory ||
            m_cachedCodeSize != codeSize ||
            m_cachedCodeGeneration != generation)
        {
            if (m_unit != Unit::VU1)
                rebuildDecodedCodeCache(vuCode, codeSize, memory, generation);
            else
                knownFor = nullptr;
        }
        decodedCache = m_decodedCodeCache.data();
        if (m_unit == Unit::VU1)
        {
            // The game uploads the same few programs over and over, many times a frame: keep them decoded.
            if (knownFor != this)
            {
                Known *found = nullptr;
                for (Known &k : known)
                    if (k.code.size() == codeSize && std::memcmp(k.code.data(), vuCode, codeSize) == 0)
                        found = &k;
                if (found == nullptr)
                {
                    if (known.size() < 32u)
                        found = &known.emplace_back();
                    else
                        found = &*std::min_element(known.begin(), known.end(), [](const Known &a, const Known &b) { return a.used < b.used; });
                    found->code.assign(vuCode, vuCode + codeSize);
                    const uint32_t pairCount = std::min<uint32_t>(codeSize / 8u, kMaxDecodedPairs);
                    found->pairs.resize(pairCount);
                    for (uint32_t i = 0; i < pairCount; ++i)
                        found->pairs[i] = decodeInstructionPair(vuCode, i * 8u);
                }
                found->used = ++knownUses;
                knownPairs = found->pairs.data();
                knownFor = this;
                m_cachedVuCode = vuCode;
                m_cachedMemory = memory;
                m_cachedCodeSize = codeSize;
                m_cachedCodeGeneration = generation;
                m_decodedCodeCacheValid = true;
            }
            decodedCache = knownPairs;
        }
        decodedPairCount = std::min<uint32_t>(codeSize / 8u, kMaxDecodedPairs);
    }

    m_state.vf[0][0] = 0.0f;
    m_state.vf[0][1] = 0.0f;
    m_state.vf[0][2] = 0.0f;
    m_state.vf[0][3] = 1.0f;
    m_state.vi[0] = 0;

    // MOK_VU_PROF counters: [0] pairs issued, [1] stall cycles waiting on operands, [2] cycles
    // spent draining pipelines at program end, [3] cycles with an XGKICK transfer in flight,
    // [4] run() calls, [5] total cycles.
    // VF/ACC results are written into m_state at issue (readers interlock on the ready cycles).
    // Keep the last few writes so that, if the cycle budget stops the program while some are
    // still in flight, they can be hidden again and handed to the writeback buckets.
    struct WriteLogEntry
    {
        uint64_t ready;
        float oldValue[4];
        float newValue[4];
        uint8_t reg; // kAccLogReg = ACC
        uint8_t lanes;
    };
    static constexpr uint8_t kAccLogReg = 0xFFu;
    static constexpr uint32_t kWriteLogSize = 32u;
    WriteLogEntry writeLog[kWriteLogSize];
    uint32_t writeLogHead = 0u;
    const auto logWrite = [&](uint8_t reg, uint8_t lanes, const float *oldValue, const float *newValue, uint32_t latency)
    {
        WriteLogEntry &e = writeLog[writeLogHead++ & (kWriteLogSize - 1u)];
        e.ready = m_cycle + latency;
        e.reg = reg;
        e.lanes = lanes;
        std::memcpy(e.oldValue, oldValue, sizeof(e.oldValue));
        std::memcpy(e.newValue, newValue, sizeof(e.newValue));
    };
    // ---- VU1 block recompiler (docs/vu1-block-recompiler.md) ----
    // Entry signature: the pipeline state relative to the current cycle. A block's timing is a
    // static property of (pc, signature), which is what lets compiled blocks skip scheduling.
    const auto blockSignature = [&]() -> uint64_t
    {
        const uint64_t now = m_cycle;
        uint64_t h = 1469598103934665603ull;
        auto mix = [&](uint64_t x) { h = (h ^ x) * 1099511628211ull; };
        auto rel = [&](uint64_t ready) -> uint64_t { return ready > now ? ready - now : 0u; };
        // Few registers are still in flight: look at eight at a time (now - ready is negative for those).
        static_assert(std::tuple_size_v<decltype(m_vfReady)> % 8u == 0u);
        const __m128i nowV = _mm_set1_epi64x(static_cast<long long>(now));
        for (uint32_t base = 0; base < m_vfReady.size(); base += 8u)
        {
            const __m128i *p = reinterpret_cast<const __m128i *>(m_vfReady.data() + base);
            const __m128i a = _mm_or_si128(_mm_sub_epi64(nowV, _mm_loadu_si128(p)), _mm_sub_epi64(nowV, _mm_loadu_si128(p + 1)));
            const __m128i b = _mm_or_si128(_mm_sub_epi64(nowV, _mm_loadu_si128(p + 2)), _mm_sub_epi64(nowV, _mm_loadu_si128(p + 3)));
            if (_mm_movemask_pd(_mm_castsi128_pd(_mm_or_si128(a, b))) == 0)
                continue;
            for (uint32_t i = base; i < base + 8u; ++i)
                if (m_vfReady[i] > now)
                    mix((uint64_t(i) << 8) | rel(m_vfReady[i]));
        }
        for (uint32_t i = 0; i < m_viReady.size(); ++i)
            if (m_viReady[i] > now)
                mix(0x10000u | (uint64_t(i) << 8) | rel(m_viReady[i]));
        for (uint32_t i = 0; i < m_accReady.size(); ++i)
            if (m_accReady[i] > now)
                mix(0x20000u | (uint64_t(i) << 8) | rel(m_accReady[i]));
        if (m_fdiv.valid)
            mix(0x30000u | rel(m_fdiv.readyCycle));
        for (uint32_t i = 0; i < 2u; ++i)
            if (m_efu[i].valid)
                mix(0x40000u | (uint64_t(i) << 8) | rel(m_efu[i].readyCycle));
        mix(0x50000u | rel(m_efuResourceReady));
        for (uint32_t b = 0; b < kBucketCount; ++b)
        {
            for (uint32_t e = 0; e < m_flagBucketCount[b]; ++e)
                mix(0x60000u | rel(m_flagBuckets[b][e].readyCycle));
            for (uint32_t e = 0; e < m_vfBucketCount[b]; ++e)
                mix(0xA0000u | rel(m_vfBuckets[b][e].readyCycle));
            for (uint32_t e = 0; e < m_viBucketCount[b]; ++e)
                mix(0xB0000u | (uint64_t(m_viBuckets[b][e].reg) << 8) | rel(m_viBuckets[b][e].readyCycle));
            if (m_accBucketValid[b])
                mix(0xC0000u | rel(m_accBuckets[b].readyCycle));
        }
        if (m_store.valid)
            mix(0x70000u | rel(m_store.readyCycle));
        if (m_viBranchBackupValid)
            mix(0x80000u | m_viBranchBackupReg);
        if (m_xgkick.active)
            mix(0x90000u);
        if (m_state.branchPending)
            mix(0xD0000u | m_state.branchDelay);
        if (m_state.ebit || m_state.haltAfterDelaySlot)
            mix(0xE0000u);
        return h;
    };
    // Generated blocks chain straight to a recorded successor block (whose entry signature is
    // static) when it is valid for this code and fits the budget.
    const uint8_t *blockValid = nullptr;
    // runCompiledBlock(id): the generated block bodies.
#include "ps2_vu1_blocks_generated.inc"

    // Block boundaries: MOK_VU_BLOCKSTAT statistics, MOK_VU_BLOCKGEN recording and compiled
    // block dispatch all start at the pair after a branch delay slot (or the program start).
    const bool blockRecord = ps2vu1blocks::recording() && trackedCode && m_unit == Unit::VU1;
    const bool blockDispatch = ps2vu1blocks::enabled() && ps2vu1blocks::kGeneratedBlockCount != 0u && trackedCode;
    const bool blockStat = g_mokBlockStats.enabled || blockRecord || blockDispatch;
    const uint64_t blockCodeGeneration = trackedCode ? (m_unit == Unit::VU1 ? memory->getVU1CodeGeneration() : memory->getVU0CodeGeneration()) : 0u;
    uint8_t blockStalls[256];
    // Recording only: per pair the decoded write-back facts, per cycle the pipelines that commit.
    uint8_t blockPairInfo[256 * 8];
    uint8_t blockMasks[1024];
    uint32_t blockMaskCount = 0;
    // What commitDuePipelines() will do on the next cycle (bit order matches blockAdvance).
    const auto blockDueMask = [&]() -> uint8_t
    {
        const uint64_t c = m_cycle + 1u;
        const uint32_t b = static_cast<uint32_t>(c) & kBucketMask;
        uint8_t mask = 0u;
        if (m_flagBucketCount[b] != 0u)
            mask |= 0x01u;
        if (m_fdiv.valid && m_fdiv.readyCycle <= c)
            mask |= 0x02u;
        for (const ScalarPipelineEntry &entry : m_efu)
            if (entry.valid && entry.readyCycle <= c)
                mask |= 0x04u;
        if (m_store.valid && m_store.readyCycle <= c)
            mask |= 0x08u;
        if (m_vfBucketCount[b] != 0u)
            mask |= 0x10u;
        if (m_viBucketCount[b] != 0u)
            mask |= 0x20u;
        if (m_accBucketValid[b] != 0u)
            mask |= 0x40u;
        return mask;
    };
    const auto blockRecordAdvance = [&]()
    {
        if (blockMaskCount < sizeof(blockMasks))
            blockMasks[blockMaskCount] = blockDueMask();
        ++blockMaskCount;
    };
    uint32_t blockReason = 0; // ps2vu1blocks::kReason* / kHas*
    uint64_t blockSig = 0;
    bool blockPrevValid = false; // last closed block, for successor edges (recording)
    uint64_t blockPrevKey = 0;
    bool blockEdgeValid = false; // the block before the open one
    uint64_t blockEdgeFrom = 0;
    bool blockOpen = false;
    uint64_t blockKey = 0, blockSched = 0, blockStartCycle = 0;
    uint32_t blockPairs = 0, blockPc = 0;
    bool blockXg = false;
    const auto closeBlock = [&](bool complete)
    {
        if (!blockOpen)
            return;
        blockOpen = false;
        if (!complete)
        {
            blockPrevValid = false;
            ++g_mokBlockStats.partial;
            g_mokBlockStats.partialPairs += blockPairs;
            return;
        }
        if (blockRecord)
        {
            const bool arraysOk = blockPairs <= 255u && blockMaskCount <= sizeof(blockMasks) &&
                                  blockMaskCount == m_cycle - blockStartCycle;
            const uint64_t key = ps2vu1blocks::recordBlock(
                vuCode, codeSize, blockPc, blockSig, blockStalls, blockPairs, static_cast<uint32_t>(m_cycle - blockStartCycle),
                blockReason | (arraysOk ? 0u : uint32_t(ps2vu1blocks::kReasonArrays)), blockPairInfo, blockMasks,
                blockMaskCount, blockXg);
            if (blockEdgeValid)
                ps2vu1blocks::recordEdge(blockEdgeFrom, key, blockXg);
            blockPrevValid = true;
            blockPrevKey = key;
        }
        if (!g_mokBlockStats.enabled)
            return;
        MokBlockInfo &info = g_mokBlockStats.blocks[blockKey];
        if (info.runs == 0)
        {
            info.pc = blockPc;
            info.length = blockPairs;
            info.schedHash = blockSched;
        }
        else if (info.schedHash != blockSched || info.length != blockPairs)
            ++info.conflicts;
        ++info.runs;
        info.pairs += blockPairs;
        info.cycles += m_cycle - blockStartCycle;
        if (blockXg) ++info.xgkickEntries;
    };
    uint64_t statPairs = 0u, statStall = 0u, statXgkick = 0u;
    const uint64_t statStartCycle = m_cycle;
    DecodedInstructionPair unalignedDecoded{};
    while (m_cycle < budgetEnd && !m_stopRequested)
    {
        const uint32_t pc = m_state.pc;
        if (pc + 8u > codeSize)
            break;

        const DecodedInstructionPair *decodedPtr = nullptr;
        if ((pc & 7u) == 0u && trackedCode && (pc >> 3) < decodedPairCount)
        {
            decodedPtr = &decodedCache[pc >> 3];
        }
        else
        {
            unalignedDecoded = decodeInstructionPair(vuCode, pc);
            decodedPtr = &unalignedDecoded;
        }
        const DecodedInstructionPair &decoded = *decodedPtr;
        if (decoded.upperUsage.reserved || decoded.lowerUsage.reserved)
        {
            reportReservedInstruction(decoded.upperUsage.reserved, decoded.upperUsage.reserved ? decoded.upper : decoded.lower);
            break;
        }

        // A second XGKICK in one block (or a kick in a block entered with a transfer still copying out)
        // stalls for however long that packet takes, which makes the block's schedule dynamic (never
        // compiled). Start a new block at it instead: the transfer wait below then happens between
        // blocks and both halves stay static.
        if (blockStat && blockOpen && m_unit == Unit::VU1 && !decoded.iBit &&
            decoded.lowerUsage.pipeline == PipelineXgkick &&
            ((blockReason & ps2vu1blocks::kHasXgkick) != 0u || blockXg) && !m_state.branchPending)
            closeBlock(true);
        if (blockStat && m_unit == Unit::VU1 && m_xgkick.active && !decoded.iBit &&
            decoded.lowerUsage.pipeline == PipelineXgkick)
        {
            // An XGKICK waits for the transfer in flight for as long as that packet takes. Do the
            // wait here, between blocks, so block schedules stay static: the same cycles the
            // pair's stall loop would advance (ready = max(other deps, first idle cycle)).
            if (blockOpen)
                closeBlock(true);
            const uint64_t waitStart = m_cycle;
            bool onlyKick = false; // nothing else is in flight: then only the transfer moves (flushPipelines)
            while (m_xgkick.active && m_cycle < budgetEnd)
            {
                if (!onlyKick)
                {
                    onlyKick = !m_fdiv.valid && !m_store.valid;
                    for (const ScalarPipelineEntry &entry : m_efu)
                        onlyKick = onlyKick && !entry.valid;
                    for (uint32_t i = 0; i < kBucketCount && onlyKick; ++i)
                        onlyKick = m_vfBucketCount[i] == 0u && m_viBucketCount[i] == 0u && m_accBucketValid[i] == 0u &&
                                   m_flagBucketCount[i] == 0u;
                }
                if (onlyKick && m_xgkick.currentTagEnd > m_xgkick.copiedBytes + 16u && m_xgkick.cycleCredit < 2u)
                {
                    // All but the last quadword of the current tag in one go, as in flushPipelines().
                    const uint32_t bytes = m_xgkick.currentTagEnd - m_xgkick.copiedBytes - 16u;
                    const uint64_t cycles = bytes / 8u - m_xgkick.cycleCredit;
                    if (m_cycle + cycles < budgetEnd)
                    {
                        for (uint32_t done = 0u; done < bytes;)
                        {
                            const uint32_t source = (m_xgkick.sourceAddress + m_xgkick.copiedBytes + done) % m_activeVuDataSize;
                            const uint32_t chunk = std::min(bytes - done, m_activeVuDataSize - source);
                            std::memcpy(m_xgkick.packet.data() + m_xgkick.copiedBytes + done, m_activeVuData + source, chunk);
                            done += chunk;
                        }
                        m_cycle += cycles;
                        m_xgkick.cycleCredit = 0u;
                        m_xgkick.copiedBytes += bytes;
                    }
                }
                advanceOneCycle();
            }
            statStall += m_cycle - waitStart;
            if (m_cycle != waitStart)
                blockPrevValid = false; // the next block's entry state depends on the packet
            if (m_cycle >= budgetEnd)
                break;
        }
        if (blockDispatch && !blockOpen && m_unit == Unit::VU1 && !m_state.branchPending && !m_state.ebit &&
            !m_state.haltAfterDelaySlot && ps2vu1blocks::hasCandidate(pc))
        {
            const ps2vu1blocks::CompiledBlock *compiled =
                ps2vu1blocks::find(pc, blockSignature(), vuCode, codeSize, blockCodeGeneration);
            if (compiled && m_cycle + compiled->cycles + 8u <= budgetEnd)
            {
                if (blockValid == nullptr)
                    blockValid = ps2vu1blocks::validTable(vuCode, codeSize, blockCodeGeneration);
                const uint64_t compiledStart = m_cycle;
                const int32_t compiledExit = runCompiledBlock(compiled->id);
                g_mokVuDetail[6] += m_cycle - compiledStart; // cycles run by compiled blocks
                g_mokVuDetail[7] += 1u;                      // entries from the interpreter
                statPairs += compiled->pairs;
                blockPrevValid = false;
                if (compiledExit == -2)
                {
                    // The block ran an E-bit pair and its delay slot: the program has ended.
                    programEnded = true;
                    break;
                }
                continue;
            }
        }
        if (blockStat && !blockOpen)
        {
            blockOpen = true;
            blockPc = pc;
            blockSig = (g_mokBlockStats.enabled || blockRecord) ? blockSignature() : 0u;
            blockKey = (uint64_t(pc) << 48) ^ blockSig;
            blockReason = (m_state.ebit || m_state.haltAfterDelaySlot) ? uint32_t(ps2vu1blocks::kReasonEndState) : 0u;
            blockSched = 1469598103934665603ull;
            blockPairs = 0;
            blockStartCycle = m_cycle;
            blockMaskCount = 0;
            blockEdgeValid = blockRecord && blockPrevValid;
            blockEdgeFrom = blockPrevKey;
            blockPrevValid = false;
            blockXg = m_xgkick.active;
        }
        uint64_t readyCycle = calculatePairReadyCycle(decoded);
        if (blockStat)
        {
            const uint64_t stallCycles = readyCycle > m_cycle ? readyCycle - m_cycle : 0u;
            blockSched = (blockSched ^ stallCycles) * 1099511628211ull;
            if (blockPairs < 256u)
                blockStalls[blockPairs] = static_cast<uint8_t>(std::min<uint64_t>(stallCycles, 255u));
            if (stallCycles > 254u)
                blockReason |= ps2vu1blocks::kReasonLongStall;
            if (decoded.dBit || decoded.tBit || m_state.haltAfterDelaySlot)
                blockReason |= ps2vu1blocks::kReasonHaltBit;
            if ((pc & 7u) != 0u)
                blockReason |= ps2vu1blocks::kReasonUnaligned;
            if (decoded.eBit)
                blockReason |= ps2vu1blocks::kHasEbit;
            if (decoded.lowerUsage.pipeline == PipelineXgkick && !decoded.iBit)
            {
                // A kick's stall waits for the transfer in flight: static only when none is.
                if (blockXg || (blockReason & ps2vu1blocks::kHasXgkick) != 0u || stallCycles != 0u)
                    blockReason |= ps2vu1blocks::kReasonXgkick;
                blockReason |= ps2vu1blocks::kHasXgkick;
            }
            ++blockPairs;
        }
        if (readyCycle > m_cycle)
            statStall += std::min(readyCycle, budgetEnd) - m_cycle;
        while (readyCycle > m_cycle)
        {
            if (readyCycle >= budgetEnd)
            {
                advanceTo(budgetEnd);
                break;
            }
            if (blockRecord && blockOpen)
            {
                while (m_cycle < readyCycle)
                {
                    blockRecordAdvance();
                    advanceOneCycle();
                }
            }
            else
                advanceTo(readyCycle);
            readyCycle = calculatePairReadyCycle(decoded);
        }
        if (m_cycle >= budgetEnd)
            break;

#ifdef MOK_VU_OPHIST
        {
            extern uint64_t g_mokVuOpHist[2][2048];
            const uint32_t up = decoded.upper;
            const uint32_t upOp = (up & 0x3Cu) == 0x3Cu ? 0x40u | ((up & 3u) | ((up >> 4) & 0x7Cu)) : (up & 0x3Fu);
            ++g_mokVuOpHist[0][upOp];
            const uint32_t lo = decoded.lower;
            uint32_t loOp = decoded.iBit ? 0x7FFu : (lo >> 25);
            if (!decoded.iBit && loOp == 0x40u)
                loOp = 0x100u | ((lo & 0x3Cu) == 0x3Cu ? 0x40u | ((lo & 3u) | ((lo >> 4) & 0x7Cu)) : (lo & 0x3Fu));
            ++g_mokVuOpHist[1][loOp];
        }
#endif
        // MOK_VU0_ITRACE=<n>: per-instruction trace of the first n VU0 micro instructions (state
        // as the pair issues: cycle, VI regs, MAC/status/clip, VF12/VF13/VF31).
        if (m_unit == Unit::VU0)
        {
            static long s_itraceLeft = []() { const char *v = std::getenv("MOK_VU0_ITRACE"); return v ? std::atol(v) : 0L; }();
            if (s_itraceLeft > 0)
            {
                --s_itraceLeft;
                const float *a = m_state.vf[12];
                const float *b = m_state.vf[13];
                const float *c = m_state.vf[31];
                std::fprintf(stderr, "[vu0i] %04x c=%llu vi=%x,%x,%x,%x,%x,%x,%x,%x,%x,%x,%x mac=%04x st=%03x clip=%06x | vf12 %g %g %g %g | vf13 %g %g %g | vf31 %g %g %g %g\n",
                             pc, static_cast<unsigned long long>(m_cycle),
                             m_state.vi[1] & 0xFFFF, m_state.vi[2] & 0xFFFF, m_state.vi[3] & 0xFFFF, m_state.vi[4] & 0xFFFF,
                             m_state.vi[5] & 0xFFFF, m_state.vi[6] & 0xFFFF, m_state.vi[7] & 0xFFFF, m_state.vi[8] & 0xFFFF,
                             m_state.vi[9] & 0xFFFF, m_state.vi[11] & 0xFFFF, m_state.vi[15] & 0xFFFF,
                             m_state.mac & 0xFFFF, m_state.status & 0xFFF, m_state.clip & 0xFFFFFF,
                             a[0], a[1], a[2], a[3], b[0], b[1], b[2], c[0], c[1], c[2], c[3]);
            }
        }
        // A branch in the delay slot of a taken branch ("evil branch"). The VU hardware (and PCSX2)
        // runs the FIRST branch's target as the second branch's delay slot, then jumps to the second
        // target; a BAL/JALR there links to first target + 8. Mark of Kri's envYCollide cylinder
        // microprogram relies on this to skip strip-bridging triangles (IBNE skip-flag with a BAL
        // to the edge test in its delay slot): treating it as an ordinary branch made the bogus
        // bridge triangle count as a wall hit, which blocked Rau in the training yard.
        bool evilBranchTaken = false;
        uint32_t evilFirstTarget = 0u;
        uint8_t writtenVi = 0u;
        int32_t oldVi = 0;
        if (decoded.iBit)
        {
            execUpper(decoded.upper);
            float immediate = 0.0f;
            std::memcpy(&immediate, &decoded.lower, sizeof(immediate));
            m_state.i = vuNormalizeOperand(immediate);
        }
        else
        {
            if (decoded.lowerViWriteReg != 0u)
            {
                writtenVi = decoded.lowerViWriteReg;
                oldVi = m_state.vi[writtenVi];
            }
            const bool inTakenDelaySlot = m_state.branchPending && m_state.branchDelay == 0u;
            const uint32_t firstTarget = m_state.branchTarget;
            execUpper(decoded.upper);
            execLower(decoded.lower, vuData, dataSize, gs, memory, decoded.upper);
            if (inTakenDelaySlot && m_state.branchPending && m_state.branchDelay == 1u)
            {
                evilBranchTaken = true;
                evilFirstTarget = firstTarget & microAddressMask();
                const uint32_t loOp = decoded.lower >> 25;
                const uint8_t linkReg = static_cast<uint8_t>((decoded.lower >> 16) & 0x1Fu) & 0xFu;
                if ((loOp == 0x21u || loOp == 0x25u) && linkReg != 0u)
                    m_state.vi[linkReg] = static_cast<int32_t>((evilFirstTarget + 8u) / 8u);
            }
        }

        m_viBranchBackupValid = false;

        const VfAccess upperWrite = decoded.upperUsage.vfWrite;
        if (upperWrite.reg != 0u && upperWrite.lanes != 0u)
        {
            logWrite(upperWrite.reg, upperWrite.lanes, m_state.vf[upperWrite.reg], m_tmpVf[0], kFmacLatency);
            queueVfWrite(upperWrite.reg, upperWrite.lanes, m_tmpVf[0], kFmacLatency);
        }
        if (!decoded.iBit)
        {
            const VfAccess lowerWrite = decoded.lowerUsage.vfWrite;
            if (lowerWrite.reg != 0u && lowerWrite.lanes != 0u && decoded.suppressedLowerVf != lowerWrite.reg)
            {
                logWrite(lowerWrite.reg, lowerWrite.lanes, m_state.vf[lowerWrite.reg], m_tmpVf[1], kFmacLatency);
                queueVfWrite(lowerWrite.reg, lowerWrite.lanes, m_tmpVf[1], kFmacLatency);
            }
        }
        if (decoded.upperUsage.accWrite != 0u)
        {
            logWrite(kAccLogReg, decoded.upperUsage.accWrite, m_state.acc, m_tmpAcc, kAccForwardLatency);
            queueAccWrite(decoded.upperUsage.accWrite, m_tmpAcc, kAccForwardLatency);
        }

        if (writtenVi != 0u)
        {
            const int32_t newVi = m_state.vi[writtenVi];
            m_state.vi[writtenVi] = oldVi;
            queueViWrite(writtenVi, newVi, decoded.lowerViWriteLatency);
            if (decoded.lowerDelaysBranchRead)
                recordViWriteForBranch(writtenVi, oldVi);
        }

        uint32_t nextPc = m_state.pc + 8u;
        if (nextPc >= codeSize)
            nextPc = 0u;
        if (evilBranchTaken)
            nextPc = evilFirstTarget; // first branch's target is the second branch's delay slot
        m_state.pc = nextPc;

        bool blockEnds = false;
        if (m_state.branchPending)
        {
            if (m_state.branchDelay == 0u)
            {
                m_state.pc = m_state.branchTarget & microAddressMask();
                m_state.branchPending = false;
                blockEnds = true;
            }
            else
            {
                --m_state.branchDelay;
            }
        }
        // Not-taken branches set no branchPending: end the block after their delay slot too.
        if (blockStat && blockPairs >= 2u && decodedCache && ((pc - 8u) >> 3) < decodedPairCount && (pc & 7u) == 0u && pc >= 8u &&
            decodedCache[(pc - 8u) >> 3].lowerUsage.pipeline == PipelineBranch && !decodedCache[(pc - 8u) >> 3].iBit)
            blockEnds = true;

        const bool dHalt = decoded.dBit && m_state.dBitEnabled;
        const bool tHalt = decoded.tBit && m_state.tBitEnabled;
        const bool haltBit = dHalt || tHalt;
        const bool haltBranch = haltBit && decoded.lowerUsage.pipeline == PipelineBranch;

        if (m_state.haltAfterDelaySlot)
        {
            m_state.stoppedByD = m_pendingHaltD;
            m_state.stoppedByT = m_pendingHaltT;
            programEnded = true;
        }
        else if (m_state.ebit)
            programEnded = true;
        else if (haltBit && !haltBranch)
        {
            m_state.stoppedByD = dHalt;
            m_state.stoppedByT = tHalt;
            programEnded = true;
        }
        else if (decoded.eBit)
            m_state.ebit = true;
        else if (haltBranch)
        {
            m_state.haltAfterDelaySlot = true;
            m_pendingHaltD = dHalt;
            m_pendingHaltT = tHalt;
        }

        ++statPairs;
        if (m_xgkick.active)
            ++statXgkick;
        if (blockRecord && blockOpen)
        {
            if (blockPairs >= 1u && blockPairs <= 256u)
            {
                uint8_t *info = &blockPairInfo[(blockPairs - 1u) * 8u];
                const VfAccess lw = decoded.iBit ? VfAccess{} : decoded.lowerUsage.vfWrite;
                const bool lowerVf = !decoded.iBit && lw.reg != 0u && lw.lanes != 0u && decoded.suppressedLowerVf != lw.reg;
                info[0] = static_cast<uint8_t>((decoded.iBit ? 1u : 0u) | (decoded.lowerDelaysBranchRead ? 2u : 0u));
                info[1] = decoded.upperUsage.vfWrite.reg;
                info[2] = decoded.upperUsage.vfWrite.lanes;
                info[3] = lowerVf ? lw.reg : 0u;
                info[4] = lowerVf ? lw.lanes : 0u;
                info[5] = decoded.upperUsage.accWrite;
                info[6] = decoded.iBit ? 0u : decoded.lowerViWriteReg;
                info[7] = decoded.lowerViWriteLatency;
            }
            blockRecordAdvance();
        }
        advanceOneCycle();
        if (blockStat && (blockEnds || programEnded))
            closeBlock(true);
        if (programEnded)
            break;
    }
    if (blockStat)
        closeBlock(false);

    const uint64_t statBeforeFlush = m_cycle;
    if (programEnded)
    {
        flushPipelines();
        // VF/ACC writes land immediately; the program still ends only once they would have.
        uint64_t lastWrite = m_cycle;
        for (uint64_t r : m_vfReady)
            lastWrite = r > lastWrite ? r : lastWrite;
        for (uint64_t r : m_accReady)
            lastWrite = r > lastWrite ? r : lastWrite;
        if (lastWrite > m_cycle)
        {
            advanceTo(lastWrite);
            flushPipelines();
        }
        m_state.ebit = false;
        m_state.haltAfterDelaySlot = false;
        m_pendingHaltD = false;
        m_pendingHaltT = false;
    }
    else
    {
        // Stopped by the cycle budget: results not yet due go back behind the writeback buckets.
        const uint32_t count = std::min(writeLogHead, kWriteLogSize);
        uint32_t first = writeLogHead - count;
        while (first < writeLogHead && writeLog[first & (kWriteLogSize - 1u)].ready <= m_cycle)
            ++first;
        for (uint32_t n = writeLogHead; n-- > first;)
        {
            const WriteLogEntry &e = writeLog[n & (kWriteLogSize - 1u)];
            if (e.ready <= m_cycle)
                continue;
            float *dst = e.reg == kAccLogReg ? m_state.acc : m_state.vf[e.reg];
            for (uint32_t component = 0; component < 4u; ++component)
                if ((e.lanes & laneForComponent(component)) != 0u)
                    dst[component] = e.oldValue[component];
        }
        for (uint32_t n = first; n < writeLogHead; ++n)
        {
            const WriteLogEntry &e = writeLog[n & (kWriteLogSize - 1u)];
            if (e.ready <= m_cycle)
                continue;
            const uint32_t bidx = static_cast<uint32_t>(e.ready) & kBucketMask;
            if (e.reg == kAccLogReg)
            {
                AccWriteEvent &ev = m_accBuckets[bidx];
                ev.readyCycle = e.ready;
                ev.laneMask = e.lanes;
                std::memcpy(ev.value, e.newValue, sizeof(ev.value));
                m_accBucketValid[bidx] = 1u;
            }
            else if (m_vfBucketCount[bidx] < m_vfBuckets[bidx].size())
            {
                VfWriteEvent &ev = m_vfBuckets[bidx][m_vfBucketCount[bidx]++];
                ev.readyCycle = e.ready;
                ev.reg = e.reg;
                ev.laneMask = e.lanes;
                std::memcpy(ev.value, e.newValue, sizeof(ev.value));
            }
        }
    }
    m_state.cycles = m_cycle;
    g_mokVuDetail[0] += statPairs;
    g_mokVuDetail[1] += statStall;
    g_mokVuDetail[2] += m_cycle - statBeforeFlush;
    g_mokVuDetail[3] += statXgkick;
    g_mokVuDetail[4] += 1u;
    g_mokVuDetail[5] += m_cycle - statStartCycle;
    _mm_setcsr(previousCsr);
}
