// Placeholder used when tools/vu1_blockgen.py has not generated blocks for a game (the generated files
// translate a game's VU1 microcode, so they are built locally and never committed). VU1 then runs on the
// interpreter alone.
const auto runCompiledBlock = [&](uint32_t) -> int32_t { return -1; };
