#include "MiniTest.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"

#include <cstdint>
#include <cstring>
#include <limits>
#include <string>

using GeneratedFpuFunction =
    void (*)(uint8_t*, R5900Context*, PS2Runtime*);

void generated_fpu_adda(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_suba(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_mula(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_madd(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_msub(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_madda(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_msuba(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_add(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_sub(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_mul(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_div(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_sqrt(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_abs(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_mov(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_neg(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_rsqrt(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_max(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_min(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_cvt_w(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_cvt_s_w(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_sequence_mula_madda(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_c_f(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_c_un(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_c_eq(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_c_ueq(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_c_olt(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_c_ult(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_c_ole(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_c_ule(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_c_sf(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_c_ngle(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_c_seq(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_c_ngl(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_c_lt(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_c_nge(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_c_le(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_c_ngt(uint8_t*, R5900Context*, PS2Runtime*);
void generated_vu0_vsub_mac_flags(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_mfc1(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_mtc1(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_cfc1(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_ctc1(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_bc1f(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_bc1t(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_bc1fl(uint8_t*, R5900Context*, PS2Runtime*);
void generated_fpu_bc1tl(uint8_t*, R5900Context*, PS2Runtime*);

static R5900Context makeGeneratedFpuContext()
{
    R5900Context ctx{};
    ctx.f[1] = 2.0f;
    ctx.f[2] = 3.0f;
    ctx.f[3] = 0.0f;
    ctx.f_acc = 5.0f;
    return ctx;
}

void register_generated_fpu_execution_tests()
{
    MiniTest::Case("GeneratedFPUExecution", [](TestCase& tc)
    {

    // COP1 transfer execution coverage.
    tc.Run("generated COP1 transfers", [](TestCase& t) {
        R5900Context ctx{};
        R5900Context* ctxPtr = &ctx;
        PS2Runtime runtime{};

        // MFC1: FPR raw IEEE-754 bits -> GPR low 32 bits.
        std::memset(&ctx, 0, sizeof(ctx));
        uint32_t mfc1Bits = 0x3FC12345u;
        std::memcpy(&ctx.f[1], &mfc1Bits, sizeof(mfc1Bits));
        generated_fpu_mfc1(nullptr, &ctx, &runtime);
        t.Equals(
            GPR_U32(ctxPtr, 2),
            0x3FC12345u,
            "MFC1 preserves FPR bit pattern"
        );

        // MTC1: GPR low 32 bits -> FPR raw IEEE-754 bits.
        std::memset(&ctx, 0, sizeof(ctx));
        SET_GPR_U32(ctxPtr, 2, 0xBF912345u);
        generated_fpu_mtc1(nullptr, &ctx, &runtime);

        uint32_t mtc1Bits = 0;
        std::memcpy(&mtc1Bits, &ctx.f[1], sizeof(mtc1Bits));

        t.Equals(
            mtc1Bits,
            0xBF912345u,
            "MTC1 preserves GPR bit pattern"
        );

        // CFC1: FCR31 -> GPR low 32 bits.
        std::memset(&ctx, 0, sizeof(ctx));
        ctx.fcr31 = 0x0183FFFFu;
        generated_fpu_cfc1(nullptr, &ctx, &runtime);
        t.Equals(
            GPR_U32(ctxPtr, 2),
            0x0183FFFFu,
            "CFC1 reads FCR31"
        );

        // CTC1: GPR low 32 bits -> writable FCR31 bits only.
        std::memset(&ctx, 0, sizeof(ctx));
        SET_GPR_U32(ctxPtr, 2, 0xFFFFFFFFu);
        generated_fpu_ctc1(nullptr, &ctx, &runtime);
        t.Equals(
            ctx.fcr31,
            0x0183FFFFu,
            "CTC1 applies FCR31 mask"
        );
    });
    // COP1 branch execution coverage, including likely-branch annulment.
    tc.Run("generated COP1 branch delay slots and condition outcomes", [](TestCase& t) {
        struct BranchCase
        {
            GeneratedFpuFunction function;
            const char* name;
            uint32_t address;
            bool initialCondition;
            bool expectedTaken;
            bool expectedDelaySlot;
        };

        const BranchCase cases[] = {
            { generated_fpu_bc1f,  "BC1F false",  0x100400u, false, true,  true  },
            { generated_fpu_bc1f,  "BC1F true",   0x100400u, true,  false, true  },
            { generated_fpu_bc1t,  "BC1T true",   0x100410u, true,  true,  true  },
            { generated_fpu_bc1t,  "BC1T false",  0x100410u, false, false, true  },
            { generated_fpu_bc1fl, "BC1FL false", 0x100420u, false, true,  true  },
            { generated_fpu_bc1fl, "BC1FL true",  0x100420u, true,  false, false },
            { generated_fpu_bc1tl, "BC1TL true",  0x100430u, true,  true,  true  },
            { generated_fpu_bc1tl, "BC1TL false", 0x100430u, false, false, false }
        };

        constexpr uint32_t conditionBit = 0x800000u;

        for (const auto& test : cases)
        {
            R5900Context ctx{};

            ctx.f[1] = 2.0f;
            ctx.f[2] = 3.0f;
            ctx.f[3] = -99.0f;
            ctx.fcr31 = test.initialCondition ? conditionBit : 0u;

            test.function(nullptr, &ctx, nullptr);

            const uint32_t expectedPc =
                test.address + (test.expectedTaken ? 12u : 8u);

            t.Equals(ctx.pc, expectedPc,
                std::string(test.name) + " final PC");

            t.Equals(ctx.f[3],
                test.expectedDelaySlot ? 5.0f : -99.0f,
                std::string(test.name) + " delay-slot execution");

            t.Equals(ctx.in_delay_slot, false,
                std::string(test.name) + " clears delay-slot state");

            t.Equals(ctx.branch_pc,
                test.expectedDelaySlot ? test.address : 0u,
                std::string(test.name) + " branch PC tracking");
        }
    });
    // COP1.S comparison execution coverage.
    tc.Run("generated COP1.S comparisons", [](TestCase& t) {
        R5900Context ctx{};
        PS2Runtime runtime{};

        auto run = [&](GeneratedFpuFunction fn, float fs, float ft, bool initialCondition) {
            std::memset(&ctx, 0, sizeof(ctx));
            ctx.f[1] = fs;
            ctx.f[2] = ft;
            ctx.fcr31 = initialCondition ? 0x800000u : 0u;
            fn(nullptr, &ctx, &runtime);
            return (ctx.fcr31 & 0x800000u) != 0;
        };

        const float qnan = std::numeric_limits<float>::quiet_NaN();

        t.IsFalse(run(generated_fpu_c_f, 1.0f, 2.0f, false), "C.F false");
        t.IsFalse(run(generated_fpu_c_f, 1.0f, 2.0f, true), "C.F clears condition");
        t.IsFalse(run(generated_fpu_c_un, 1.0f, 2.0f, false), "C.UN ordered");
        t.IsTrue(run(generated_fpu_c_un, qnan, 2.0f, false), "C.UN unordered");
        t.IsTrue(run(generated_fpu_c_eq, 2.0f, 2.0f, false), "C.EQ equal");
        t.IsFalse(run(generated_fpu_c_eq, 1.0f, 2.0f, true), "C.EQ unequal");
        t.IsTrue(run(generated_fpu_c_ueq, qnan, 2.0f, false), "C.UEQ unordered");
        t.IsFalse(run(generated_fpu_c_ueq, 1.0f, 2.0f, true), "C.UEQ unequal");
        t.IsTrue(run(generated_fpu_c_olt, 1.0f, 2.0f, false), "C.OLT less");
        t.IsFalse(run(generated_fpu_c_olt, 2.0f, 1.0f, true), "C.OLT greater");
        t.IsTrue(run(generated_fpu_c_ult, qnan, 2.0f, false), "C.ULT unordered");
        t.IsFalse(run(generated_fpu_c_ult, 2.0f, 1.0f, true), "C.ULT greater");
        t.IsTrue(run(generated_fpu_c_ole, 1.0f, 2.0f, false), "C.OLE less");
        t.IsFalse(run(generated_fpu_c_ole, 2.0f, 1.0f, true), "C.OLE greater");
        t.IsTrue(run(generated_fpu_c_ule, qnan, 2.0f, false), "C.ULE unordered");
        t.IsFalse(run(generated_fpu_c_ule, 2.0f, 1.0f, true), "C.ULE greater");
        t.IsFalse(run(generated_fpu_c_sf, 1.0f, 2.0f, false), "C.SF false");
        t.IsFalse(run(generated_fpu_c_sf, 1.0f, 2.0f, true), "C.SF clears condition");
        t.IsTrue(run(generated_fpu_c_ngle, qnan, 2.0f, false), "C.NGLE unordered");
        t.IsFalse(run(generated_fpu_c_ngle, 1.0f, 2.0f, true), "C.NGLE ordered");
        t.IsTrue(run(generated_fpu_c_seq, 2.0f, 2.0f, false), "C.SEQ equal");
        t.IsFalse(run(generated_fpu_c_seq, 1.0f, 2.0f, true), "C.SEQ unequal");
        t.IsTrue(run(generated_fpu_c_ngl, qnan, 2.0f, false), "C.NGL unordered");
        t.IsFalse(run(generated_fpu_c_ngl, 1.0f, 2.0f, true), "C.NGL unequal");
        t.IsTrue(run(generated_fpu_c_lt, 1.0f, 2.0f, false), "C.LT less");
        t.IsFalse(run(generated_fpu_c_lt, 2.0f, 1.0f, true), "C.LT greater");
        t.IsTrue(run(generated_fpu_c_nge, qnan, 2.0f, false), "C.NGE unordered");
        t.IsFalse(run(generated_fpu_c_nge, 2.0f, 1.0f, true), "C.NGE greater");
        t.IsTrue(run(generated_fpu_c_le, 1.0f, 2.0f, false), "C.LE less");
        t.IsFalse(run(generated_fpu_c_le, 2.0f, 1.0f, true), "C.LE greater");
        t.IsTrue(run(generated_fpu_c_ngt, qnan, 2.0f, false), "C.NGT unordered");
        t.IsFalse(run(generated_fpu_c_ngt, 2.0f, 1.0f, true), "C.NGT greater");
    });
    {
        tc.Run("generated ADDA.S updates live accumulator", [](TestCase& t) {
            auto ctx = makeGeneratedFpuContext();
            ctx.f_acc = 9.0f;
            generated_fpu_adda(nullptr, &ctx, nullptr);
            t.Equals(ctx.f_acc, 5.0f, "ADDA.S overwrites prior accumulator");
            t.Equals(ctx.pc, 0x100004u, "ADDA.S final PC");
        });

        tc.Run("generated SUBA.S updates live accumulator", [](TestCase& t) {
            auto ctx = makeGeneratedFpuContext();
            generated_fpu_suba(nullptr, &ctx, nullptr);
            t.Equals(ctx.f_acc, -1.0f, "SUBA.S accumulator");
            t.Equals(ctx.pc, 0x100014u, "SUBA.S final PC");
        });

        tc.Run("generated MULA.S updates live accumulator", [](TestCase& t) {
            auto ctx = makeGeneratedFpuContext();
            generated_fpu_mula(nullptr, &ctx, nullptr);
            t.Equals(ctx.f_acc, 6.0f, "MULA.S accumulator");
            t.Equals(ctx.pc, 0x100024u, "MULA.S final PC");
        });

        tc.Run("generated MADD.S writes destination FPR", [](TestCase& t) {
            auto ctx = makeGeneratedFpuContext();
            generated_fpu_madd(nullptr, &ctx, nullptr);
            t.Equals(ctx.f[3], 11.0f, "MADD.S destination");
            t.Equals(ctx.pc, 0x100034u, "MADD.S final PC");
        });

        tc.Run("generated MSUB.S writes destination FPR", [](TestCase& t) {
            auto ctx = makeGeneratedFpuContext();
            generated_fpu_msub(nullptr, &ctx, nullptr);
            t.Equals(ctx.f[3], -1.0f, "MSUB.S destination");
            t.Equals(ctx.pc, 0x100044u, "MSUB.S final PC");
        });

        tc.Run("generated MADDA.S updates live accumulator", [](TestCase& t) {
            auto ctx = makeGeneratedFpuContext();
            generated_fpu_madda(nullptr, &ctx, nullptr);
            t.Equals(ctx.f_acc, 11.0f, "MADDA.S accumulator");
            t.Equals(ctx.pc, 0x100054u, "MADDA.S final PC");
        });

        tc.Run("generated MSUBA.S updates live accumulator", [](TestCase& t) {
            auto ctx = makeGeneratedFpuContext();
            generated_fpu_msuba(nullptr, &ctx, nullptr);
            t.Equals(ctx.f_acc, -1.0f, "MSUBA.S accumulator");
            t.Equals(ctx.pc, 0x100064u, "MSUBA.S final PC");
        });

        tc.Run("generated ADD.S writes destination FPR", [](TestCase& t) {
            auto ctx = makeGeneratedFpuContext();
            generated_fpu_add(nullptr, &ctx, nullptr);
            t.Equals(ctx.f[3], 5.0f, "ADD.S destination");
            t.Equals(ctx.pc, 0x100084u, "ADD.S final PC");
        });
        tc.Run("generated SUB.S writes destination FPR", [](TestCase& t) {
            auto ctx = makeGeneratedFpuContext();
            generated_fpu_sub(nullptr, &ctx, nullptr);
            t.Equals(ctx.f[3], -1.0f, "SUB.S destination");
            t.Equals(ctx.pc, 0x100094u, "SUB.S final PC");
        });
        tc.Run("generated MUL.S writes destination FPR", [](TestCase& t) {
            auto ctx = makeGeneratedFpuContext();
            generated_fpu_mul(nullptr, &ctx, nullptr);
            t.Equals(ctx.f[3], 6.0f, "MUL.S destination");
            t.Equals(ctx.pc, 0x1000A4u, "MUL.S final PC");
        });
        tc.Run("generated DIV.S writes destination FPR", [](TestCase& t) {
            auto ctx = makeGeneratedFpuContext();
            generated_fpu_div(nullptr, &ctx, nullptr);
            t.Equals(ctx.f[3], 0.6666667f, "DIV.S destination");
            t.Equals(ctx.pc, 0x1000B4u, "DIV.S final PC");
        });
        tc.Run("generated SQRT.S reads ft", [](TestCase& t) {
            auto ctx = makeGeneratedFpuContext();
            generated_fpu_sqrt(nullptr, &ctx, nullptr);
            t.Equals(ctx.f[3], 1.7320508f, "SQRT.S destination");
            t.Equals(ctx.pc, 0x1000C4u, "SQRT.S final PC");
        });
        tc.Run("generated ABS.S writes destination FPR", [](TestCase& t) {
            auto ctx = makeGeneratedFpuContext();
            ctx.f[1] = -2.0f;
            generated_fpu_abs(nullptr, &ctx, nullptr);
            t.Equals(ctx.f[3], 2.0f, "ABS.S destination");
            t.Equals(ctx.pc, 0x1000D4u, "ABS.S final PC");
        });
        tc.Run("generated MOV.S writes destination FPR", [](TestCase& t) {
            auto ctx = makeGeneratedFpuContext();
            generated_fpu_mov(nullptr, &ctx, nullptr);
            t.Equals(ctx.f[3], 2.0f, "MOV.S destination");
            t.Equals(ctx.pc, 0x1000E4u, "MOV.S final PC");
        });
        tc.Run("generated NEG.S writes destination FPR", [](TestCase& t) {
            auto ctx = makeGeneratedFpuContext();
            generated_fpu_neg(nullptr, &ctx, nullptr);
            t.Equals(ctx.f[3], -2.0f, "NEG.S destination");
            t.Equals(ctx.pc, 0x1000F4u, "NEG.S final PC");
        });
        tc.Run("generated RSQRT.S writes destination FPR", [](TestCase& t) {
            auto ctx = makeGeneratedFpuContext();
            generated_fpu_rsqrt(nullptr, &ctx, nullptr);
            t.Equals(ctx.f[3], 1.1547005f, "RSQRT.S destination");
            t.Equals(ctx.pc, 0x100104u, "RSQRT.S final PC");
        });
        tc.Run("generated MAX.S writes destination FPR", [](TestCase& t) {
            auto ctx = makeGeneratedFpuContext();
            generated_fpu_max(nullptr, &ctx, nullptr);
            t.Equals(ctx.f[3], 3.0f, "MAX.S destination");
            t.Equals(ctx.pc, 0x100114u, "MAX.S final PC");
        });
        tc.Run("generated MIN.S writes destination FPR", [](TestCase& t) {
            auto ctx = makeGeneratedFpuContext();
            generated_fpu_min(nullptr, &ctx, nullptr);
            t.Equals(ctx.f[3], 2.0f, "MIN.S destination");
            t.Equals(ctx.pc, 0x100124u, "MIN.S final PC");
        });
        tc.Run("generated MAX.S and MIN.S preserve current NaN operand-order behavior", [](TestCase& t) {
            auto floatFromBits = [](uint32_t bits) {
                float value;
                std::memcpy(&value, &bits, sizeof(value));
                return value;
            };
            auto bitsOf = [](float value) {
                uint32_t bits;
                std::memcpy(&bits, &value, sizeof(bits));
                return bits;
            };

            struct Case {
                GeneratedFpuFunction function;
                const char* name;
                uint32_t fs;
                uint32_t ft;
                uint32_t expected;
            };

            const Case cases[] = {
                { generated_fpu_max, "MAX.S NaN fs", 0x7FC00000u, 0x3F800000u, 0x7FC00000u },
                { generated_fpu_max, "MAX.S NaN ft", 0x3F800000u, 0x7FC00000u, 0x3F800000u },
                { generated_fpu_min, "MIN.S NaN fs", 0x7FC00000u, 0x3F800000u, 0x7FC00000u },
                { generated_fpu_min, "MIN.S NaN ft", 0x3F800000u, 0x7FC00000u, 0x3F800000u }
            };

            for (const auto& test : cases) {
                auto ctx = makeGeneratedFpuContext();
                ctx.f[1] = floatFromBits(test.fs);
                ctx.f[2] = floatFromBits(test.ft);
                test.function(nullptr, &ctx, nullptr);
                t.Equals(bitsOf(ctx.f[3]), test.expected, test.name);
            }
        });

        tc.Run("generated MAX.S and MIN.S preserve first-operand signed zero", [](TestCase& t) {
            auto bitsOf = [](float value) {
                uint32_t bits;
                std::memcpy(&bits, &value, sizeof(bits));
                return bits;
            };

            struct Case {
                GeneratedFpuFunction function;
                const char* name;
                uint32_t fs;
                uint32_t ft;
                uint32_t expected;
            };

            const Case cases[] = {
                { generated_fpu_max, "MAX.S +0 fs, -0 ft", 0x00000000u, 0x80000000u, 0x00000000u },
                { generated_fpu_max, "MAX.S -0 fs, +0 ft", 0x80000000u, 0x00000000u, 0x80000000u },
                { generated_fpu_min, "MIN.S +0 fs, -0 ft", 0x00000000u, 0x80000000u, 0x00000000u },
                { generated_fpu_min, "MIN.S -0 fs, +0 ft", 0x80000000u, 0x00000000u, 0x80000000u }
            };

            for (const auto& test : cases) {
                auto ctx = makeGeneratedFpuContext();
                std::memcpy(&ctx.f[1], &test.fs, sizeof(test.fs));
                std::memcpy(&ctx.f[2], &test.ft, sizeof(test.ft));
                test.function(nullptr, &ctx, nullptr);
                t.Equals(bitsOf(ctx.f[3]), test.expected, test.name);
            }
        });
        tc.Run("generated CVT.S.W converts signed word to single", [](TestCase& t) {
            struct Case {
                int32_t input;
                float expected;
            };

            const Case cases[] = {
                { 0, 0.0f },
                { 1, 1.0f },
                { -1, -1.0f },
                { 123456789, 123456792.0f },
                { -123456789, -123456792.0f },
                { 16777217, 16777216.0f },
                { -16777217, -16777216.0f },
                { std::numeric_limits<int32_t>::max(), 2147483648.0f },
                { std::numeric_limits<int32_t>::min(), -2147483648.0f }
            };

            for (const auto& test : cases) {
                auto ctx = makeGeneratedFpuContext();
                std::memcpy(&ctx.f[1], &test.input, sizeof(test.input));
                ctx.f[3] = -999.0f;

                generated_fpu_cvt_s_w(nullptr, &ctx, nullptr);

                t.Equals(ctx.f[3], test.expected,
                    "CVT.S.W destination conversion");

                int32_t sourceAfter = 0;
                std::memcpy(&sourceAfter, &ctx.f[1], sizeof(sourceAfter));
                t.Equals(sourceAfter, test.input,
                    "CVT.S.W source FPR preservation");

                t.Equals(ctx.pc, 0x100144u, "CVT.S.W final PC");
            }
        });
        tc.Run("generated CVT.W.S truncates toward zero independent of FCR31 rounding mode", [](TestCase& t) {
            const float inputs[] = { 3.75f, -3.75f, 2.5f, -2.5f };
            const int32_t expected[] = { 3, -3, 2, -2 };

            for (uint32_t mode = 0; mode < 4; ++mode) {
                for (size_t i = 0; i < 4; ++i) {
                    auto ctx = makeGeneratedFpuContext();
                    ctx.f[1] = inputs[i];
                    ctx.fcr31 = mode;
                    generated_fpu_cvt_w(nullptr, &ctx, nullptr);

                    int32_t actual = 0;
                    std::memcpy(&actual, &ctx.f[3], sizeof(actual));
                    t.Equals(actual, expected[i],
                        "CVT.W.S truncation result for FCR31 mode " + std::to_string(mode));
                }
            }
        });

        tc.Run("generated CVT.W.S saturates out-of-range EE values by source sign", [](TestCase& t) {
            struct EdgeCase {
                uint32_t inputBits;
                int32_t expected;
                const char* label;
            };

            const EdgeCase cases[] = {
                { 0x4F000000u, INT32_MAX, "positive 2^31 overflow" },
                { 0x4EFFFFFFu, 2147483520, "largest positive in-range float" },
                { 0xCF000000u, INT32_MIN, "negative -2^31 boundary" },
                { 0xCF000001u, INT32_MIN, "negative overflow" },
                { 0x7F800000u, INT32_MAX, "positive EE exponent-255 value (2^128)" },
                { 0xFF800000u, INT32_MIN, "negative EE exponent-255 value (-2^128)" },
                { 0x7FC00000u, INT32_MAX, "positive EE exponent-255 value with mantissa" },
                { 0xFFC00000u, INT32_MIN, "negative EE exponent-255 value with mantissa" }
            };

            for (uint32_t mode = 0; mode < 4; ++mode) {
                for (const auto& edge : cases) {
                    float input = 0.0f;
                    std::memcpy(&input, &edge.inputBits, sizeof(input));

                    auto ctx = makeGeneratedFpuContext();
                    ctx.f[1] = input;
                    ctx.fcr31 = mode;
                    generated_fpu_cvt_w(nullptr, &ctx, nullptr);

                    int32_t actual = 0;
                    std::memcpy(&actual, &ctx.f[3], sizeof(actual));

                    t.Equals(actual, edge.expected,
                        std::string(edge.label) + " (FCR31 mode " +
                        std::to_string(mode) + ")");
                }
            }
        });
        tc.Run("generated COP1.S comparisons update FCR31 condition bit", [](TestCase& t) {
            struct CompareCase
            {
                const char* name;
                GeneratedFpuFunction fn;
                bool orderedTrue;
                bool unorderedTrue;
            };

            const CompareCase cases[] = {
                {"C.F",    generated_fpu_c_f,    false, false},
                {"C.UN",   generated_fpu_c_un,   false, true},
                {"C.EQ",   generated_fpu_c_eq,   false, false},
                {"C.UEQ",  generated_fpu_c_ueq,  false, true},
                {"C.OLT",  generated_fpu_c_olt,  true,  false},
                {"C.ULT",  generated_fpu_c_ult,  true,  true},
                {"C.OLE",  generated_fpu_c_ole,  true,  false},
                {"C.ULE",  generated_fpu_c_ule,  true,  true},
                {"C.SF",   generated_fpu_c_sf,   false, false},
                {"C.NGLE", generated_fpu_c_ngle, false, true},
                {"C.SEQ",  generated_fpu_c_seq,  false, false},
                {"C.NGL",  generated_fpu_c_ngl,  false, true},
                {"C.LT",   generated_fpu_c_lt,   true,  false},
                {"C.NGE",  generated_fpu_c_nge,  true,  true},
                {"C.LE",   generated_fpu_c_le,   true,  false},
                {"C.NGT",  generated_fpu_c_ngt,  true,  true},
            };

            constexpr uint32_t conditionBit = 0x800000u;
            const float qnan = std::numeric_limits<float>::quiet_NaN();

            for (const auto& c : cases)
            {
                // Ordered finite case.
                {
                    auto ctx = makeGeneratedFpuContext();
                    ctx.f[1] = 1.0f;
                    ctx.f[2] = 2.0f;
                    ctx.fcr31 = 0;

                    c.fn(nullptr, &ctx, nullptr);

                    t.Equals(
                        c.orderedTrue ? conditionBit : 0u,
                        ctx.fcr31 & conditionBit,
                        c.name);
                }

                // FALSE must clear a previously-set condition bit.
                {
                    auto ctx = makeGeneratedFpuContext();
                    ctx.f[1] = 2.0f;
                    ctx.f[2] = 1.0f;
                    ctx.fcr31 = conditionBit;

                    c.fn(nullptr, &ctx, nullptr);

                    t.Equals(
                        0u,
                        ctx.fcr31 & conditionBit,
                        c.name);
                }

                // qNaN in fs.
                {
                    auto ctx = makeGeneratedFpuContext();
                    ctx.f[1] = qnan;
                    ctx.f[2] = 1.0f;
                    ctx.fcr31 = 0;

                    c.fn(nullptr, &ctx, nullptr);

                    t.Equals(
                        c.unorderedTrue ? conditionBit : 0u,
                        ctx.fcr31 & conditionBit,
                        c.name);
                }

                // qNaN in ft.
                {
                    auto ctx = makeGeneratedFpuContext();
                    ctx.f[1] = 1.0f;
                    ctx.f[2] = qnan;
                    ctx.fcr31 = 0;

                    c.fn(nullptr, &ctx, nullptr);

                    t.Equals(
                        c.unorderedTrue ? conditionBit : 0u,
                        ctx.fcr31 & conditionBit,
                        c.name);
                }

                // +0 == -0 for equality predicates.
                {
                    auto ctx = makeGeneratedFpuContext();
                    ctx.f[1] = 0.0f;
                    ctx.f[2] = -0.0f;
                    ctx.fcr31 = 0;

                    c.fn(nullptr, &ctx, nullptr);

                    const bool expected =
                        std::strcmp(c.name, "C.EQ") == 0 ||
                        std::strcmp(c.name, "C.UEQ") == 0 ||
                        std::strcmp(c.name, "C.SEQ") == 0 ||
                        std::strcmp(c.name, "C.NGL") == 0 ||
                        std::strcmp(c.name, "C.OLE") == 0 ||
                        std::strcmp(c.name, "C.ULE") == 0 ||
                        std::strcmp(c.name, "C.LE") == 0 ||
                        std::strcmp(c.name, "C.NGT") == 0;

                    t.Equals(
                        expected ? conditionBit : 0u,
                        ctx.fcr31 & conditionBit,
                        c.name);
                }
            }
        });
        tc.Run("generated VSUB sets the MAC flags that the collision test reads", [](TestCase& t) {
            const auto flags = [](float x, float y, float z, float w) {
                auto ctx = makeGeneratedFpuContext();
                ctx.vu0_vf[7] = _mm_set_ps(w, z, y, x);
                ctx.vu0_vf[4] = _mm_set_ps(1.0f, 1.0f, 1.0f, 1.0f);
                ctx.vu0_mac_flags = 0xFFFFu; // left over from something else
                generated_vu0_vsub_mac_flags(nullptr, &ctx, nullptr);
                return getRegU32(&ctx, 5);
            };
            t.Equals(flags(2.0f, 2.0f, 2.0f, 0.0f), 0x00u, "nothing below zero; w is not part of it");
            t.Equals(flags(0.0f, 2.0f, 2.0f, 2.0f), 0x80u, "x below zero");
            t.Equals(flags(2.0f, 0.0f, 2.0f, 2.0f), 0x40u, "y below zero");
            t.Equals(flags(2.0f, 2.0f, 0.0f, 2.0f), 0x20u, "z below zero");
            t.Equals(flags(1.0f, 0.0f, 1.0f, 1.0f), 0x4Au, "x and z zero, y below zero");
        });
        tc.Run("generated MULA.S then MADDA.S consumes live accumulator", [](TestCase& t) {
            auto ctx = makeGeneratedFpuContext();
            ctx.f_acc = 99.0f;
            generated_fpu_sequence_mula_madda(nullptr, &ctx, nullptr);
            t.Equals(ctx.f_acc, 12.0f, "MADDA.S consumes MULA.S accumulator");
            t.Equals(ctx.pc, 0x100078u, "two-instruction sequence final PC");
        });
    }
    });
}





