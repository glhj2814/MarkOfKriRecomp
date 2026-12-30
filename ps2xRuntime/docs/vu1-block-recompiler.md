# VU1 block recompiler

Goal: run Mark of Kri's VU1 microcode about 10x faster than the cycle-accurate interpreter
while producing bit-identical results (registers, VU memory, cycle counts, XGKICK output).

## Why it is feasible

Measured on the tavern capture (`MOK_VU_BLOCKSTAT=1` with the `MOK_VU_REPLAY` harness):

- 89 distinct basic blocks run; two inner loops (0x15f8 and 0x1680, 17 and 21 pairs) take 66%
  of all VU1 cycles, the top 4 blocks 81%, the top 25 96%.
- A block is keyed by its start pc and its *entry signature*: the pipeline state relative to
  the current cycle (pending VF/VI/ACC ready times, DIV/EFU results, flag pipeline entries,
  pending store, VI branch backup, XGKICK active). 91 keys cover 89 pcs.
- For a given key the stall schedule never changed (one key, 11 of ~50,000 runs, differed).

So the timing of a block is a static property of its key, exactly what a static recompiler
needs: each pair's issue cycle, every delayed write's landing cycle and every bucket commit can
be computed ahead of time, and only the data has to be computed at run time.

## Shape

- `ps2_vu1.h` must not change (all 7226 generated game files include it; a full rebuild takes
  hours), so the generated block bodies live in `ps2_vu1_blocks_generated.inc`, which
  `VU1Interpreter::run()` includes: as code inside a member function they reach the
  interpreter's private state and reuse its exact helpers (`applyFmacDest`, `applyDest`, flag
  and Q/P queues), so floating-point results and flags match bit for bit. The table the
  dispatcher searches is `ps2_vu1_blocks_table.cpp`.
- Generated bodies are `static __declspec(noinline)` member functions of a local struct `VuBlk`
  (one function per block). A single giant function trips MSVC's C4883 size limit and loses
  inlining, which made stage 2 slower than the interpreter.
- Recording: with `MOK_VU_BLOCKGEN=<file>` the interpreter writes, per key (pc, entry signature,
  instruction words: several microprograms share addresses), the block's words, per-pair stall
  counts and write-back facts, the pipelines committed on each cycle, why it cannot be compiled
  (`reason`), and the observed successor keys.
- Generation: `python tools/vu1_blockgen.py <trace>[,<trace>...] src/lib/vu [min_runs]` merges
  traces and emits one function per key plus the table `{pc, pairs, cycles, id, signature,
  words hash}`.
- Code per pair: upper FMAC ops as SSE (`__m128`) with the interpreter's operand clamp and the
  FMAC flag fast path inline (zero/denormal/overflow results take the interpreter's exact
  path); common lower ops specialised, the rest call `execLower`. MAC/status/clip and VI results
  that land inside the block are applied directly on their cycle; only results still in flight
  at the block exit go through the interpreter's pipelines and ready cycles.
- Dispatch: at a block entry with a compiled candidate for `pc`, `run()` computes the entry
  signature, looks up `(pc, signature)` whose instruction words still match VU1 code memory,
  checks the whole block fits in the cycle budget, and calls it. Compiled blocks chain to a
  recorded successor (checked by pc, XGKICK state, words validity and budget). A block ending
  in an E-bit pair and its delay slot returns -2 and the program ends as in the interpreter.
- XGKICK is compiled when no transfer is in flight at the kick (its stall is then 0); the
  transfer then progresses each cycle as in `advanceOneCycle`. Excluded: kicks that wait on a
  transfer, D/T-bit endings, stalls over 254 cycles, keys whose schedule ever varied.

## Verification

`MOK_VU_REPLAY=<capture> ps2x_tests` must report `mismatches=0` and the same `kick_hash` with
compiled blocks enabled. Every step of the recompiler is checked this way before it runs in the
game.

## Status

Stages 1-3 done and bit-exact on the tavern capture (replay `mismatches=0`,
`kick_hash=a41db8dc1b46f0c2`): 99.1% of VU1 cycles compiled, 4.35 ns per VU cycle against 23.5
interpreted. In game (2026-12-19) the tavern quest runs at 30 game fps. Still opt-in with
`PS2X_VU_BLOCKS=1` while level coverage is recorded; blocks only exist for code seen in a
recording, so new areas run interpreted until recorded.

Also found on the way: `startXgkick` zeroed the 64 KiB XGKICK packet buffer on every kick (~13%
of the EE thread in level 1).

## Stages

1. Infrastructure: friend access, registry, dispatch, recorder, generator emitting blocks that
   call the interpreter's own per-pair step with a static schedule (proves the plumbing).
2. Specialised code per opcode for the ops the hot loops use (integer ALU, LQ/SQ/LQI/ISW,
   FMAC add/mul/madd families, FTOI/ITOF, DIV/MULq, flag ops, branches); static VI/flag/Q timing.
3. Static commits (no per-cycle bucket scans), chaining, then widen opcode coverage.
