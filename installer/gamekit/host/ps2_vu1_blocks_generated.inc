// Used with -DMOK_GAME_MODULE=ON: the compiled VU1 blocks live in mok_game.dll. Included inside VU1Interpreter::run(),
// so this local class may use the interpreter's private functions.
struct MokVuCallbacks
{
    static void progress(VU1Interpreter *v) { v->progressXgkick(); }
    static void lower(VU1Interpreter *v, uint32_t instr, uint8_t *data, uint32_t size, GS *g, PS2Memory *m, uint32_t upper)
    {
        v->execLower(instr, data, size, *g, m, upper);
    }
    static void reserved(VU1Interpreter *v, bool upper, uint32_t instr) { v->reportReservedInstruction(upper, instr); }
};
static const MokVuHost mokVuHost = {&MokVuCallbacks::progress, &MokVuCallbacks::lower, &MokVuCallbacks::reserved};
const auto runCompiledBlock = [&](uint32_t id) -> int32_t {
    return g_mokRunVuBlock(this, id, vuData, dataSize, &gs, memory, budgetEnd, blockValid, &mokVuHost);
};
