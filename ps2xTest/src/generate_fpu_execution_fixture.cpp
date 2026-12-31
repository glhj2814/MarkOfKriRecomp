#include "ps2recomp/code_generator.h"
#include "ps2recomp/instructions.h"
#include "ps2recomp/types.h"

#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

using namespace ps2recomp;

int main(int argc, char** argv)
{
    if (argc != 2)
    {
        std::cerr << "Usage: generate_fpu_execution_fixture <output.cpp>\n";
        return 2;
    }

    const struct Op
    {
        const char* name;
        uint32_t function;
    } ops[] = {
        {"generated_fpu_adda", COP1_S_ADDA},
        {"generated_fpu_suba", COP1_S_SUBA},
        {"generated_fpu_mula", COP1_S_MULA},
        {"generated_fpu_madd", COP1_S_MADD},
        {"generated_fpu_msub", COP1_S_MSUB},
        {"generated_fpu_madda", COP1_S_MADDA},
        {"generated_fpu_msuba", COP1_S_MSUBA}
    };

    const struct Op scalarOps[] = {
        {"generated_fpu_add", COP1_S_ADD},
        {"generated_fpu_sub", COP1_S_SUB},
        {"generated_fpu_mul", COP1_S_MUL},
        {"generated_fpu_div", COP1_S_DIV},
        {"generated_fpu_sqrt", COP1_S_SQRT},
        {"generated_fpu_abs", COP1_S_ABS},
        {"generated_fpu_mov", COP1_S_MOV},
        {"generated_fpu_neg", COP1_S_NEG},
        {"generated_fpu_rsqrt", COP1_S_RSQRT},
        {"generated_fpu_max", COP1_S_MAX},
        {"generated_fpu_min", COP1_S_MIN},
        {"generated_fpu_cvt_w", COP1_S_CVT_W}
    };
    std::vector<Symbol> symbols;
    std::vector<Section> sections;
    CodeGenerator generator(symbols, sections);

    std::unordered_map<uint32_t, std::string> names;
    std::vector<Function> functions;
    std::vector<std::vector<Instruction>> instructionSets;

    constexpr uint32_t base = 0x00100000u;

    const struct TransferOp
    {
        const char* name;
        uint32_t rs;
        uint32_t rt;
        uint32_t rd;
        uint32_t function;
    } transferOps[] = {
        {"generated_fpu_mfc1", COP1_MF, 2, 1, 0},
        {"generated_fpu_mtc1", COP1_MT, 2, 1, 0},
        {"generated_fpu_cfc1", COP1_CF, 2, 31, 0},
        {"generated_fpu_ctc1", COP1_CT, 2, 31, 0}
    };

    for (size_t i = 0; i < std::size(transferOps); ++i)
    {
        // Keep COP1 transfer fixtures outside every existing fixture range.
        // Current compare fixtures occupy base + 0x180 through base + 0x270.
        const uint32_t address =
            base + 0x300u + static_cast<uint32_t>(i * 0x10u);

        Instruction inst{};
        inst.address = address;
        inst.opcode = OPCODE_COP1;
        inst.rs = transferOps[i].rs;
        inst.rt = transferOps[i].rt;
        inst.rd = transferOps[i].rd;
        inst.sa = 0;
        inst.function = transferOps[i].function;

        Function function{};
        function.name = transferOps[i].name;
        function.start = address;
        function.end = address + 4u;
        function.instructions.push_back(inst);

        names.emplace(address, transferOps[i].name);
        functions.push_back(function);
        instructionSets.push_back({inst});
    }
    for (size_t i = 0; i < std::size(ops); ++i)
    {
        const uint32_t address = base + static_cast<uint32_t>(i * 0x10u);

        Instruction inst{};
        inst.address = address;
        inst.opcode = OPCODE_COP1;
        inst.rs = COP1_S;
        inst.rt = 2;             // ft
        inst.rd = 1;             // fs
        inst.sa = 3;             // fd
        inst.function = ops[i].function;

        Function function{};
        function.name = ops[i].name;
        function.start = address;
        function.end = address + 4u;
        function.instructions.push_back(inst);

        names.emplace(address, ops[i].name);
        functions.push_back(function);
        instructionSets.push_back({inst});
    }

    constexpr uint32_t sequenceAddress = base + 0x70u;

    Instruction mula{};
    mula.address = sequenceAddress;
    mula.opcode = OPCODE_COP1;
    mula.rs = COP1_S;
    mula.rt = 2;
    mula.rd = 1;
    mula.sa = 3;
    mula.function = COP1_S_MULA;

    Instruction madda{};
    madda.address = sequenceAddress + 4u;
    madda.opcode = OPCODE_COP1;
    madda.rs = COP1_S;
    madda.rt = 2;
    madda.rd = 1;
    madda.sa = 3;
    madda.function = COP1_S_MADDA;

    Function sequence{};
    sequence.name = "generated_fpu_sequence_mula_madda";
    sequence.start = sequenceAddress;
    sequence.end = sequenceAddress + 8u;
    sequence.instructions.push_back(mula);
    sequence.instructions.push_back(madda);

    names.emplace(sequenceAddress, sequence.name);

    // VSUB.xyz vf8, vf7, vf4 and then CFC2 $5, vi17, as the game's collision test against moving models does.
    {
        constexpr uint32_t address = base + 0x500u;

        Instruction sub{};
        sub.address = address;
        sub.opcode = OPCODE_COP2;
        sub.rs = COP2_CO | 0xE;
        sub.rt = 4;
        sub.rd = 7;
        sub.sa = 8;
        sub.function = VU0_S1_VSUB;
        sub.vectorInfo.vectorField = 0xE;

        Instruction read{};
        read.address = address + 4u;
        read.opcode = OPCODE_COP2;
        read.rs = COP2_CFC2;
        read.rt = 5;
        read.rd = VU0_CR_MAC;

        Function function{};
        function.name = "generated_vu0_vsub_mac_flags";
        function.start = address;
        function.end = address + 8u;
        function.instructions.push_back(sub);
        function.instructions.push_back(read);

        names.emplace(address, function.name);
        functions.push_back(function);
        instructionSets.push_back({sub, read});
    }

    // CVT.S.W uses COP1.W, not COP1.S.
    {
        constexpr uint32_t address = base + 0x140u;

        Instruction inst{};
        inst.address = address;
        inst.opcode = OPCODE_COP1;
        inst.rs = COP1_W;
        inst.rt = 0;
        inst.rd = 1;
        inst.sa = 3;
        inst.function = COP1_W_CVT_S;

        Function function{};
        function.name = "generated_fpu_cvt_s_w";
        function.start = address;
        function.end = address + 4u;
        function.instructions.push_back(inst);

        names.emplace(address, function.name);
        functions.push_back(function);
        instructionSets.push_back({inst});
    }
    for (size_t i = 0; i < std::size(scalarOps); ++i)
    {
        const uint32_t address =
            base + 0x80u + static_cast<uint32_t>(i * 0x10u);

        Instruction inst{};
        inst.address = address;
        inst.opcode = OPCODE_COP1;
        inst.rs = COP1_S;
        inst.rt = 2;
        inst.rd = 1;
        inst.sa = 3;
        inst.function = scalarOps[i].function;

        Function function{};
        function.name = scalarOps[i].name;
        function.start = address;
        function.end = address + 4u;
        function.instructions.push_back(inst);

        names.emplace(address, scalarOps[i].name);
        functions.push_back(function);
        instructionSets.push_back({inst});
    }
    const Op compareOps[] = {
        {"generated_fpu_c_f",    COP1_S_C_F},
        {"generated_fpu_c_un",   COP1_S_C_UN},
        {"generated_fpu_c_eq",   COP1_S_C_EQ},
        {"generated_fpu_c_ueq",  COP1_S_C_UEQ},
        {"generated_fpu_c_olt",  COP1_S_C_OLT},
        {"generated_fpu_c_ult",  COP1_S_C_ULT},
        {"generated_fpu_c_ole",  COP1_S_C_OLE},
        {"generated_fpu_c_ule",  COP1_S_C_ULE},
        {"generated_fpu_c_sf",   COP1_S_C_SF},
        {"generated_fpu_c_ngle", COP1_S_C_NGLE},
        {"generated_fpu_c_seq",  COP1_S_C_SEQ},
        {"generated_fpu_c_ngl",  COP1_S_C_NGL},
        {"generated_fpu_c_lt",   COP1_S_C_LT},
        {"generated_fpu_c_nge",  COP1_S_C_NGE},
        {"generated_fpu_c_le",   COP1_S_C_LE},
        {"generated_fpu_c_ngt",  COP1_S_C_NGT},
    };

    for (size_t i = 0; i < std::size(compareOps); ++i)
    {
        const uint32_t address =
            base + 0x180u + static_cast<uint32_t>(i * 0x10u);

        Instruction inst{};
        inst.address = address;
        inst.opcode = OPCODE_COP1;
        inst.rs = COP1_S;
        inst.rt = 2;
        inst.rd = 1;
        inst.sa = 3;
        inst.function = compareOps[i].function;

        Function function{};
        function.name = compareOps[i].name;
        function.start = address;
        function.end = address + 4u;
        function.instructions.push_back(inst);

        names.emplace(address, compareOps[i].name);
        functions.push_back(function);
        instructionSets.push_back({inst});
    }
    const struct BranchOp
    {
        const char* name;
        uint32_t condition;
    } branchOps[] = {
        {"generated_fpu_bc1f", COP1_BC_BCF},
        {"generated_fpu_bc1t", COP1_BC_BCT},
        {"generated_fpu_bc1fl", COP1_BC_BCFL},
        {"generated_fpu_bc1tl", COP1_BC_BCTL}
    };

    for (size_t i = 0; i < sizeof(branchOps) / sizeof(branchOps[0]); ++i)
    {
        const uint32_t address =
            base + 0x400u + static_cast<uint32_t>(i * 0x10u);

        Instruction branch{};
        branch.address = address;
        branch.opcode = OPCODE_COP1;
        branch.rs = COP1_BC;
        branch.rt = branchOps[i].condition;
        branch.simmediate = 2;
        branch.isBranch = true;
        branch.hasDelaySlot = true;

        Instruction delay{};
        delay.address = address + 4u;
        delay.opcode = OPCODE_COP1;
        delay.rs = COP1_S;
        delay.rt = 2;
        delay.rd = 1;
        delay.sa = 3;
        delay.function = COP1_S_ADD;

        Function function{};
        function.name = branchOps[i].name;
        function.start = address;
        function.end = address + 8u;
        function.instructions.push_back(branch);
        function.instructions.push_back(delay);

        names.emplace(address, branchOps[i].name);
        functions.push_back(function);
        instructionSets.push_back({branch, delay});
    }
    // Reserved gap: base + 0x280 through base + 0x2B0.
    generator.setRenamedFunctions(names);
    generator.setEmitInstructionComments(false);

    std::ofstream out(argv[1], std::ios::binary | std::ios::trunc);
    if (!out)
        throw std::runtime_error("Could not create generated fixture source");

    out << "#include \"ps2_runtime.h\"\n";
    out << "#include \"ps2_runtime_macros.h\"\n";
    out << "#include <cstdint>\n\n";

    for (size_t i = 0; i < functions.size(); ++i)
    {
        const std::string emitted =
            generator.generateFunction(functions[i], instructionSets[i], false);

        if (emitted.find("runtime->") != std::string::npos ||
            emitted.find("runtime.") != std::string::npos)
        {
            throw std::runtime_error(
                std::string("Generated function unexpectedly accesses runtime: ") +
                functions[i].name);
        }

        out << emitted << "\n\n";
    }

    const std::string sequenceEmitted =
        generator.generateFunction(sequence, sequence.instructions, false);

    if (sequenceEmitted.find("runtime->") != std::string::npos ||
        sequenceEmitted.find("runtime.") != std::string::npos)
    {
        throw std::runtime_error(
            "Generated sequence unexpectedly accesses runtime");
    }

    out << sequenceEmitted << "\n\n";

    out.close();
    if (!out)
        throw std::runtime_error("Failed while writing generated fixture source");

    std::cout << "Generated " << functions.size()
              << " guest-instruction functions: " << argv[1] << "\n";
    return 0;
}




