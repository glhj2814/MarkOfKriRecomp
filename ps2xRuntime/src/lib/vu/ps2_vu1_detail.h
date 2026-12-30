#ifndef PS2_VU1_DETAIL_H
#define PS2_VU1_DETAIL_H

#include <cstdint>
#include <cstring>
#include <emmintrin.h>

// PS2 VU operand clamp: denormals read as signed zero, Inf/NaN as signed max. Inline here (the
// member normalizeOperand() lives in another translation unit and could not be inlined; the call
// alone was ~15% of the EE thread during 3D scenes).
static inline float vuNormalizeOperand(float value)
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

// True when a float is finite, non-zero, normal and below the largest finite magnitude: its VU
// MAC flags are just the sign, and no exact recomputation is needed to tell zero, underflow and
// overflow apart. The VU rounds toward zero, so an overflow lands exactly on FLT_MAX (excluded
// here) and an underflow can never round up into the normal range.
static inline bool vuIsNormalFinite(float value)
{
    uint32_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t exponent = bits & 0x7F800000u;
    return exponent != 0u && exponent != 0x7F800000u && (bits & 0x7FFFFFFFu) != 0x7F7FFFFFu;
}

static inline bool vuSignBit(float value)
{
    uint32_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    return (bits & 0x80000000u) != 0u;
}

// vuNormalizeOperand on four lanes at once (SSE2), bit-identical to the scalar version.
static inline void vuNormalizeOperand4(const float *src, float *dst)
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

// Upper-unit NOP (special group 0x3C..0x3F with selector 0x2F/0x30): no operands, no results.
static inline bool vuUpperIsNop(uint32_t instr)
{
    if ((instr & 0x3Cu) != 0x3Cu)
        return false;
    const uint8_t specialOp = static_cast<uint8_t>((instr & 0x3u) | ((instr >> 4) & 0x7Cu));
    return specialOp == 0x2Fu || specialOp == 0x30u;
}

// Instruction field extraction helpers
static inline uint8_t DEST(uint32_t i) { return (uint8_t)((i >> 21) & 0xF); }
static inline uint8_t FT(uint32_t i) { return (uint8_t)((i >> 16) & 0x1F); }
static inline uint8_t FS(uint32_t i) { return (uint8_t)((i >> 11) & 0x1F); }
static inline uint8_t FD(uint32_t i) { return (uint8_t)((i >> 6) & 0x1F); }
static inline uint8_t BC(uint32_t i) { return (uint8_t)(i & 0x3); }

// Lower instruction field helpers
static inline uint8_t LIT(uint32_t i) { return (uint8_t)((i >> 16) & 0x1F); }
static inline uint8_t LIS(uint32_t i) { return (uint8_t)((i >> 11) & 0x1F); }
static inline uint8_t LID(uint32_t i) { return (uint8_t)((i >> 6) & 0x1F); }
static inline uint8_t VIT(uint32_t i) { return (uint8_t)((i >> 16) & 0xF); }
static inline uint8_t VIS(uint32_t i) { return (uint8_t)((i >> 11) & 0xF); }
static inline uint8_t VID(uint32_t i) { return (uint8_t)((i >> 6) & 0xF); }
static inline int16_t IMM11(uint32_t i) { return (int16_t)(int32_t)((int32_t)(i << 21) >> 21); }
static inline int16_t IMM15(uint32_t i)
{
    uint32_t lo11 = i & 0x7FF;
    uint32_t hi4 = (i >> 21) & 0xF;
    uint32_t raw = (hi4 << 11) | lo11;
    return (int16_t)(int32_t)((int32_t)(raw << 17) >> 17);
}

#endif
