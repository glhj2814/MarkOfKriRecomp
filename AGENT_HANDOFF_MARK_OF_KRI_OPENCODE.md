# AGENT HANDOFF --- THE MARK OF KRI NATIVE PC RECOMPILATION

**Updated:** December 3, 2026  
**Prepared for:** OpenCode  
**Repository:** `glhj2814/MarkOfKriRecomp`  
**Branch:** `main`  
**Project root:** `D:\Games\MarkOfKriRecomp`  
**Handoff cadence:** Rewrite this file every 5 prompts, overwriting the previous version.

------------------------------------------------------------------------

# 0. START HERE --- CURRENT STATUS AND IMMEDIATE NEXT ACTION

You are continuing an existing PS2-to-native-PC recompilation project.
The immediate task is diagnosing title/menu GS rendering corruption:
persistent vertical stripes and garbled menu text. A separate sound/CD-I/O
issue remains tracked but is not the current focus.

**Current verified state:**

-   V234 CLUT instrumentation was applied temporarily and built.
-   The V234 instrumented Release `ps2EntryRunner` was launched.
-   A 120-second capture completed and a screenshot was taken.
-   The original GS source was restored and its SHA256 verified.
-   The V234 capture artifacts have now been parsed.
-   All V234 `[CLUT_ENTRY]` / `[CLUT_GUARD]` / `[CLUT_LOAD]` records are
    parameter-consistent; no T8 CLUT load was skipped.
-   V213 texture dumps and V210 menu/framebuffer artifacts have been
    inspected.
-   The framebuffer itself contains the vertical stripes, not just the
    host window.
-   Stripe geometry is exactly 8 px black / 8 px clear, period 16,
    aligned to x = 8..15, 24..31, ..., over roughly y = 130..259.
-   That geometry strongly indicates a 16-byte (128-bit-word)
    stride/interleave issue in a menu overlay/upload/copy path, not
    necessarily a CLUT palette-content issue.
-   No new build, launch, capture, or source modification is authorized.

**Immediate next action:** Continue read-only analysis of the texture
transfer/copy path and correlate it with the V210 `[frame:upload]`,
`[gs:copy-prim]`, `[gs:copy-reg]`, and 7168/3584 draws. Do not rebuild,
relaunch, or recapture.

Do not terminate any runner without explicit permission. The V234
capture PID 45584 is no longer running.

------------------------------------------------------------------------

# 1. OPERATING RULES

## 1.1 Preserve existing work

-   Do not delete or regenerate the Ghidra project.
-   Do not discard the full generated-function table.
-   Do not overwrite the original ELF or ISO.
-   Do not replace the active build with the older incomplete build.
-   Do not reset the repository or discard user changes.
-   Do not assume a GitHub commit equals the local working tree.
-   Before editing any source file, inspect its current state and hash.

## 1.2 Evidence before modification

The user follows an evidence-first approach. Do not change a protected
subsystem because a behavior looks suspicious, an emulator differs, a
workaround looks better, or a code path looks theoretically incorrect.
A change requires new evidence showing the specific faulty behavior and
why the proposed modification addresses it.

For the current GS issue:

-   Diagnose first.
-   Correlate register state, CLUT decisions, VRAM reads, and indexed
    draws.
-   Propose the smallest targeted change only after the fault is
    demonstrated.
-   Obtain authorization before modifying protected GS behavior.

## 1.3 Do not overstate results

Clearly distinguish confirmed facts, strong indications, hypotheses,
unknowns, and tests not yet performed. Never claim a build passed when
only configuration succeeded, a runner launched when it did not, a
capture completed when it did not, or a root cause is fixed when only a
diagnostic succeeded.

## 1.4 PowerShell requirements

When supplying scripts to the user:

-   Target Windows PowerShell 5.1.
-   Provide complete replacement scripts, not incremental patches.
-   Save reports under `D:\Games\MarkOfKriRecomp\audits`.
-   Create the audit directory if needed.
-   Copy the complete report to the clipboard when practical.
-   Print clipboard status.
-   Report estimated and actual duration.
-   Include progress during long builds.
-   Keep the terminal open naturally.
-   Never use `Read-Host`, `Pause`, `exit`, `Stop-Process`, or forced
    window closure.
-   Avoid unnecessary broad scans.
-   Do not use PowerShell syntax unavailable in 5.1.

The user prefers a complete script in responses involving script
execution, except when explicitly asking for authorization or when the
task is a document/explanation.

## 1.5 Security

A previous combined script was blocked by Microsoft Defender AMSI.
Never disable Defender or AMSI, instruct the user to bypass security
controls, or obfuscate scripts to evade scanning. Prefer small,
transparent, local-only scripts. Separate GitHub upload from local
capture. If a script is blocked, ask for the detection name in Windows
Security -> Virus & threat protection -> Protection history.

## 1.6 Handoff maintenance

The user has instructed: "provide a handoff document every 5 prompts
rewrite over the old one." This file is that handoff. Every fifth prompt,
rewrite it in place with the latest status, evidence, blockers, and next
action. Do not create a second parallel handoff unless the user asks.

------------------------------------------------------------------------

# 2. PROJECT ENVIRONMENT

## 2.1 Repository

Local repository:

`D:\Games\MarkOfKriRecomp`

GitHub:

`https://github.com/glhj2814/MarkOfKriRecomp`

Owner/repository:

`glhj2814/MarkOfKriRecomp`

Branch:

`main`

GitHub CLI:

`C:\Program Files\GitHub CLI\gh.exe`

Authenticated user previously reported:

`glhj2814`

Do not assume network access or GitHub credentials are available.
Check before attempting an upload.

## 2.2 Active GS source file

Primary GS backend:

`D:\Games\MarkOfKriRecomp\external\PS2Recomp\ps2xRuntime\src\lib\gs\gs_cpu_backend.cpp`

Original source SHA256:

`700ED33C3CA8343143A30A1E9553E616E616698BE0726B1D3FBC048ED45EBC4C`

Original byte length:

`193780`

Line endings:

-   CRLF: 4,367
-   LF-only: 250
-   CR-only: 0

This file has mixed line endings. Do not normalize line endings or
assume all anchors use CRLF.

## 2.3 Active build

Build directory:

`D:\Games\MarkOfKriRecomp\external\PS2Recomp\out\build_full_table_20261129_103036`

Runner:

`D:\Games\MarkOfKriRecomp\external\PS2Recomp\out\build_full_table_20261129_103036\ps2xRuntime\Release\ps2EntryRunner.exe`

CMake:

`D:\Downloads\Microsoft Visual Studio\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe`

Build command:

`cmake --build <BuildDir> --config Release --target ps2EntryRunner -- /m`

Build only `ps2EntryRunner`. Never use `ALL_BUILD` for routine diagnostic
builds.

An older build exists at:

`D:\Games\MarkOfKriRecomp\external\PS2Recomp\out\build\x64-Release`

It was configured with `MARK_OF_KRI_FULL_GENERATED_TABLE=OFF`. The user
regards it as information-only, not the active build.

## 2.4 Runner currently on disk

Path:

`D:\Games\MarkOfKriRecomp\external\PS2Recomp\out\build_full_table_20261129_103036\ps2xRuntime\Release\ps2EntryRunner.exe`

Size:

`86,697,472` bytes

Timestamp:

`12/03/2026 13:42:36`

SHA256:

`81A99586812915EA780BE6A8CB71A1EA73373AA1B7DECD66F34112B147539766`

This is the V234 instrumented build. The original source is restored, but
the built binary still contains the V234 instrumentation.

## 2.5 Runtime inputs

Retail ELF:

`D:\Games\MarkOfKriRecomp\original\SCUS_971.40`

ISO:

`D:\Downloads\Mark of Kri, The (USA)\Mark of Kri, The (USA).iso`

Runner arguments:

1.  Quoted ELF path.
2.  Quoted ISO path.

Working directory: runner's parent directory.

Environment for the V234 capture:

-   `PS2X_GS_ASYNC=0`
-   `PS2X_GS_THREADS=1`
-   `PS2X_GS_STATS=1`

## 2.6 Hardware

-   Intel i9-12900K
-   32 GB DDR4-3600
-   NVIDIA RTX 3080
-   Display 2560x1440
-   Render output 640x448
-   Windows 11
-   Windows PowerShell 5.1
-   raylib 5.5 / GLFW / OpenGL 3.3 previously observed
-   miniaudio WASAPI / 44.1 kHz previously observed

------------------------------------------------------------------------

# 3. PROJECT COMPLETION AND LOCKED GATES

The project is not at the beginning of reverse engineering.

## 3.1 Ghidra

Project:

`D:\Games\MarkOfKriRecomp\ghidra\projects\MarkOfKri_R5900`

Ghidra installation:

`D:\Downloads\LED_Ghidra\ghidra\ghidra_12.2_PUBLIC`

Configuration:

-   `r5900:LE:32:default`
-   JDK 25 override
-   Emotion Engine Reloaded installed

Previously reported:

-   7,179 / 7,176 functions
-   672,481 instructions
-   100% decompiler successes
-   Gate status: CONDITIONAL GO

Preserve this database and its evidence.

## 3.2 Full generated-function table

Active build directory:

`out\build_full_table_20261129_103036`

Previously reported:

-   Function index: 7,226
-   Generated candidate functions: 7,226
-   Instruction slots: 676,741
-   Assignments: 89,397
-   Corrected stubs: 384

A previously successful runner:

-   Size: 86,672,896 bytes
-   SHA256:
    `50EE65E334E26ACA3C8B2D1D9BD43A2279823C225A930742B5288251F75A8617`

This hash is historical. Verify the current runner before assuming it is
the same binary.

## 3.3 Locked subsystem milestones

| Subsystem | Status |
|---|---|
| FPU/COP1 | Locked |
| GS | Locked |
| VU1 | Verified |
| VIF1 | Verified |
| DMA/Audio | Passed |
| Native regression | 559/559 |
| FPU execution | 28/28 |

GS remains locked because the title-screen rendering corruption has not
been resolved. Do not modify any protected subsystem without new
evidence.

------------------------------------------------------------------------

# 4. CURRENT BUG --- TITLE/MENU GS CORRUPTION

The active visual issue is corruption in title/menu rendering:
persistent vertical black stripes and garbled menu text.

## 4.1 Previously ruled against

The following tests did not eliminate the corruption:

-   Synchronous GS rendering.
-   One raster thread.
-   CRT1-only presentation.

The captured framebuffer itself contains corruption. This is not merely
host-window scaling or final presentation.

## 4.2 Display register observations

Previously recorded:

-   PMODE: `0x8067`
-   SMODE2: `0x1`
-   CT24 output
-   FBW: `8`
-   FBP alternates between `0` and `112`
-   Display Y origins differ by roughly 0--2 lines

Display paths and register state appeared valid.

## 4.3 Known texture assets

-   TBP `10240`: font/glyph atlas; dump decodes correctly.
-   TBP `12705`: emblem/dark logo; dump decodes correctly from a
    plausible grayscale palette.
-   TBP `13233`: blue Mark of Kri logo; dump decodes correctly.
-   TBP `12385`: "A SAN DIEGO STUDIO PRODUCTION" text; dump decodes
    correctly.
-   TBP `12129`, `12641`, `12897`: dumps were all-zero/transparent, but
    those dumps are one-shot at first sample and may have been taken
    before the texture was uploaded. Not conclusive.
-   TBP `3584`: CT24 test pattern/black in earlier views.
-   TBP `7168`: CT16 texture, black RGB with alpha 128 at sampled
    points; used by `[gs:copy-prim]` and full-screen draws.

## 4.4 Cache investigation

V213 compared raw/live sample values at 256 sample points for TBP `3584`
and `7168`. The sampled values matched. This weakens a simple stale-cache
explanation but does not eliminate all cache-coherency or ordering issues.

## 4.5 Indexed texture observations

V216 reported:

-   13,818 targeted draws out of 16,332 primitives.
-   Four recurring T8 indexed texture bases:
    -   `12129`
    -   `12385`
    -   `12641`
    -   `12897`
-   CLUT base pointers:
    -   `16326`
    -   `16330`
    -   `16334`
    -   `16338`
-   CPSM: CT32 (`0`)
-   CSM: 0
-   CSA: 0
-   Indexed sprite draws on FBP 0 and FBP 112.

The key missing evidence was direct runtime CLUT-load tracing.

## 4.6 Current hypothesis

V234 has now shown that all T8 CLUT loads execute with consistent
parameters, so a simple "CLUT load skipped" explanation is weak.
The current leading hypothesis is a 16-byte (128-bit-word)
stride/interleave mismatch in a menu overlay, texture upload, or
framebuffer copy path. The exact 8-px black / 8-px clear pattern,
period 16, is characteristic of a 16-byte word stride error at 16 bpp.

Alternative hypotheses still open:

-   A `7168` CT16 overlay is uploaded/copied with a stride mismatch.
-   A `3584` CT24 full-screen draw or related copy has a stride issue.
-   The `12705` T8 emblem draws are using a bad CLUT or UV state, but
    the clean `12705` texture dump and plausible palette weaken this.
-   The bars are an intentional effect; this has not been ruled out
    without a reference PS2/PCSX2 menu screenshot.

No speculative fix has been implemented.

------------------------------------------------------------------------

# 5. V234 CLUT TRACE RESULTS

## 5.1 Run directory

`D:\Games\MarkOfKriRecomp\audits\V234_CLUT_TRACE_20261203_134156`

Files:

-   `V234_STAGE1_STATUS.json`
-   `V234_SCREENSHOT_20261203_135452.jpg`
-   `V234_METRICS_20261203_135452.csv`
-   `V234_RUNNER_STDOUT_20261203_135452.txt`
-   `V234_RUNNER_STDERR_20261203_135452.txt`
-   `V234_CAPTURE_REPORT_20261203_135452.txt`
-   `V234_STAGE2A_ANALYSIS_20261203_140659.txt`
-   `gs_cpu_backend.cpp.original.bin`
-   `gs_cpu_backend.cpp.instrumented.bin`

## 5.2 Capture facts

-   Started: `2026-12-03 13:54:52`
-   Target duration: 120 seconds
-   Runner launched: True
-   PID: `45584`
-   Capture completed: True
-   Duration: 120.49 seconds
-   Screenshot captured: True at ~25 seconds
-   Metric samples: 24
-   Runner still running at end of capture: True
-   Process not terminated by the agent
-   PID 45584 is no longer running now

The screenshot shows the "A SAN DIEGO STUDIO PRODUCTION" intro, not the
menu.

## 5.3 Stderr counts

`V234_RUNNER_STDERR_20261203_135452.txt` size: `65,289,947` bytes.

-   `[CLUT_ENTRY]` = 4,865
-   `[CLUT_GUARD]` = 4,865
-   `[CLUT_LOAD]` = 2,632
-   `[CLUT_RAW]` = 0
-   `[gs:texsample]` = 0
-   No `snd_StreamSafeCdSync`, `snd_FlushSoundCommands`, `sceCdSync`, or
    error markers found.

## 5.4 CLUT event analysis

Generated report:

`D:\Games\MarkOfKriRecomp\audits\V234_CLUT_EVENT_ANALYSIS_20261203_160000.txt`

Findings:

-   Entry PSM distribution:
    -   CT24: 1
    -   CT16: 2,232
    -   T8: 2,632
-   `CLD=1` for 4,864 of 4,865 entries.
-   Every entry reports `CPSM=CT32`, `CSM=0`, `CSA=0`.
-   All 2,632 T8 indexed entries loaded; zero skipped.
-   All loads report `PSM=T8`, `CPSM=CT32`, `CSM=0`, `CSA=0`,
    `CBW/COU/COV=0`.
-   CLUT bases `16326`, `16330`, `16334`, `16338` each loaded 658 times.
-   Mapping:
    -   `12129` -> `16326`
    -   `12385` -> `16330`
    -   `12641` -> `16334`
    -   `12897` -> `16338`
-   300 CT16 entries each at `tbp0=12129` and `12641` are rejected by
    the indexed-PSM guard. This is expected for non-indexed formats, but
    note that those textures also appear as T8 at the same bases.

The V234 evidence does not show a load-skip or CLD error for the indexed
T8 textures. It does not yet prove the palette bytes are correct at the
draw site, because `[CLUT_RAW]` was not emitted and draw-side CLUT lookup
was not traced.

## 5.5 Relevant CLUT code facts

`GSCpuBackend::LoadClutNow` begins around source line 1921.
`GSCpuBackend::LoadClutUnlocked` begins around source line 1980.
The indexed-format guard is around line 1937.
The raw palette read is around line 2015:

`const uint32_t raw = ReadTextureVramUnlocked(tex0.cpsm, tex0.cbp, sourceWidth, sourceX, sourceY);`

`LoadClutNow` includes mutex acquisition, wait for in-flight work,
pending-write-page checks, optional pending-batch flush, indexed-format
validation, TEX0.CLD switch handling, CLUT CBP tracking, CPSM/VRAM-read
handling, `LoadClutUnlocked`, and pending CLUT read tracking.

CLD behavior in the current source:

| CLD | Behavior |
|---|---|
| 0 | Return without loading |
| 1 | Proceed to load |
| 2 | Update `m_clutCbp[0]` and load |
| 3 | Update `m_clutCbp[1]` and load |
| 4 | Skip if `m_clutCbp[0]` already equals TEX0.CBP; otherwise update and load |
| 5 | Skip if `m_clutCbp[1]` already equals TEX0.CBP; otherwise update and load |
| 6 | Return without loading |
| 7 | Return without loading |

`LoadClutUnlocked` loop is around lines 1996--2026.
For CSM=0 it uses `swizzleClutIndexCSM1(entry)` with `sourceWidth=1`;
destination = entry for T8 + CT32; it writes the low word to
`m_clut[destination]` and the high word to `m_clut[destination + 256]`.

`swizzleClutIndexCSM1` at lines 509--514 swaps address bits 3 and 4:

`(index & ~0x18u) | ((index & 0x08u) << 1u) | ((index & 0x10u) >> 1u)`

`LookupCLUT` at line 2998 reads only the `m_clut` cache. For CT32 it reads
`m_clut[clutIndex] | m_clut[clutIndex + 256] << 16`. It applies a
`csaMask`. For CSM=0/T8 it computes:

`block = min((sourceIndex & 0xF0u) + clutBase, 240u);`
`clutIndex = block + (sourceIndex & 0x0Fu);`

`m_clut` is written only in `LoadClutUnlocked` (lines 2019, 2023, 2024).
There are no other writes. Therefore palettes uploaded via GIF transfers
bypass this cache. That remains a possible gap, but it is not yet tied to
the 8/8 stripe geometry.

------------------------------------------------------------------------

# 6. V213 CAPTURE AND TEXTURE DUMPS

## 6.1 Capture directory

`D:\Downloads\MarkOfKri_Audits\V213_GS_CAPTURE_20261203_053707`

Contents include:

-   `GS_STDERR_20261203_053707.log` (191,107 bytes)
-   `GS_STDOUT_20261203_053707.log` (8,382,435 bytes)
-   `GS_SCREENSHOT_20261203_053707.png` (460,503 bytes)
-   `GS_TEXTURE_*.ppm` / `*.pgm` dumps
-   `PRESENTATION_*` dumps
-   `V213_REPORT_20261203_053707.txt`

## 6.2 V213 runner and setup

-   Runner SHA256:
    `A1BA40E077EA50F0E160FE9AE1ED6BFAA7AE029F9864A1F7977D1170B39D3379`
-   Runner size: `86,695,936` bytes
-   Source changes: NONE
-   Build: NONE
-   One runner launch
-   90-second capture, screenshot target 85 seconds
-   Env included:
    -   `PS2X_TRACE_GS_DRAW_STATES=1`
    -   `PS2X_TRACE_GS_TEXEL_SAMPLES=1`
    -   `PS2X_TRACE_GS_TRANSFERS=1`
    -   `PS2X_DUMP_GS_TEXTURE_PREFIX`
    -   `PS2X_DUMP_PRESENTATION_PREFIX`

## 6.3 Primitive grouping

V213 recorded 16,332 primitive records. T8 groups:

| Texture | CBP | Count |
|---|---:|---:|
| 10240 | 16196 | 1,934 |
| 12129 | 16326 | 900 |
| 12385 | 16330 | 900 |
| 12641 | 16334 | 900 |
| 12705 | 16362 | 4,694 |
| 12897 | 16338 | 900 |
| 13233 | 16366 | 1,913 |

Additional CT16 groups:

-   `12129`: 300
-   `12641`: 300

## 6.4 Texel sample grouping

880 `[gs:texsample]` records:

-   `3584` / PSM `0x1`: 112
-   `7168` / PSM `0x2`: 256
-   `12705` / PSM `0x13`: 256
-   `10240` / PSM `0x13`: 256

Notes:

-   `10240` samples all land on one texel `(128,65)` and are zero; not
    representative of the whole atlas.
-   `12705` maps indices `0xE8..0xFF` to a plausible grayscale/alpha
    gradient, supporting a valid palette.
-   `12129`, `12641`, `12897`, and `13233` are not covered by texsample
    logs.

## 6.5 Converted texture views

Output directory:

`D:\Games\MarkOfKriRecomp\audits\V213_TEXTURE_VIEW_20261203_161500`

Key converted files:

-   `TEX_12385_rgba_on_checker.png` --- "A SAN DIEGO STUDIO
    PRODUCTION" text, correct.
-   `TEX_12705_rgba_on_checker.png` --- dark logo, correct.
-   `TEX_13233_rgba_on_checker.png` --- blue "Mark of Kri" logo, correct.
-   `TEX_10240_rgba_on_checker.png` --- font/glyph atlas, correct.
-   `TEX_12129_rgba_on_checker.png` --- fully transparent.
-   `TEX_12641_rgba_on_checker.png` --- fully transparent.
-   `TEX_12897_rgba_on_checker.png` --- fully transparent.
-   `V213_GAMEWINDOW_CROP2.png` --- game window with menu corruption.
-   `V210_TITLE_3584.png`, `V210_TITLE_7168.png` --- title-frame texture
    views.

The all-zero dumps for `12129`, `12641`, and `12897` are one-shot at
first sample. Because those textures are not in the texsample logs, the
zero dumps may reflect timing rather than actual texture content. Treat
them as inconclusive.

------------------------------------------------------------------------

# 7. V210 MENU / FRAMEBUFFER EVIDENCE

## 7.1 Evidence directory

`D:\Games\MarkOfKriRecomp\audits\V210_GS_EVIDENCE_20261203_030927`

## 7.2 Screenshots

In `artifacts`:

-   `guest_frame_after_enter.png`
-   `guest_frame_after_select.png`
-   `guest_frame_after_x.png`
-   `key_down_cross.png`

The menu screenshots show persistent vertical black bars plus garbled
text. `key_down_cross.png` shows gameplay rendering working (dark but
intact). This indicates the corruption is specific to the title/menu or
2D overlay path, not a general inability to render the game.

## 7.3 Framebuffer dumps

In:

`C:\Users\iotab\.copilot\session-state\d4ab1965-8450-4cab-be38-1811a63cceb0\files`

Files:

-   `title_frame_output_fbp112_tick1800.png` (512x446)
-   `title_frame_source1_fbp112_tick1800.png`
-   `title_frame_source2_fbp112_tick1800.png`
-   `display_register_check2_output_fbp112_tick1800.png`
-   `runner_texture_dump2_stdout.log` (762,716 bytes)
-   `title_texture_12705_preview.png`
-   `title_texture_13233_preview.png`
-   `title_texture_10240_preview.png`
-   `title_texture_3584_preview.png`
-   `title_texture_7168_preview.png`

`title_frame_output`, `title_frame_source1`, `title_frame_source2`, and
`display_register_check2_output` all show identical bars. The bars are
baked into the framebuffer, not introduced by desktop capture.

## 7.4 Stripe geometry

Measured from the title-frame framebuffer:

-   Exactly 8 px black / 8 px clear, period 16.
-   Aligned x = 8..15, 24..31, 40..47, ... across the 512-px width.
-   Appears over roughly y = 130..259.
-   At y = 120 the pattern is absent.
-   At y = 260 the pattern changes to N8/B8 and then a solid black tail.

This is strongly consistent with a 16-byte (128-bit-word) stride or
interleave mismatch at 16 bpp: one 8-px group per 16-byte word.

## 7.5 Title-frame primitives

From `runner_texture_dump2_stdout.log`:

-   Total `[gs:prim]` records in the title frame: 964.
-   `10240` T8 CBP `16196`: 27 draws.
-   `12705` T8 CBP `16362`: 873 draws.
-   `3584` CT24: 26 draws.
-   `7168` CT16: 38 draws.
-   No `13233` draws in this frame.

`12705` draws are many small quads with UVs around `(244,61)`. The
`3584`/`7168` draws cover full-screen/band regions and are the main
candidates for the stripe overlay.

## 7.6 Upload and copy logs

Examples from the V210 stdout:

-   `[frame:upload] idx=0 tick=12 displayFbp=0 sourceFbp=0 size=640x448 preferred=0`
-   `[frame:upload] idx=3 tick=15 sourceFbp=112 size=512x448`
-   `[gs:copy-prim]` uses `tbp0=7168 psm=0x2`, `fbp=112` or `fbp=0`,
    framebuffer `psm=0x1`, `test=0x30000`, `alpha=0x44`.
-   `[gs:copy-reg]` includes:
    -   `reg=0x4d value=0x1080070`
    -   `reg=0x19 value=0x720800007000`
    -   `reg=0x41 value=0x1bf000001ff0000`
    -   `reg=0x48 value=0x50000`

The `[frame:upload]` path reads a source framebuffer and uploads a
presentation frame. The `[gs:copy-prim]` use of `7168` CT16 is a
separate copy path. Both need inspection for 16-byte stride handling.

------------------------------------------------------------------------

# 8. NEXT DIAGNOSTIC PLAN (READ-ONLY FIRST)

## 8.1 Primary next step

Inspect the texture transfer/copy implementation for a 16-byte stride or
interleave mismatch. Candidate source areas:

-   `D:\Games\MarkOfKriRecomp\external\PS2Recomp\ps2xRuntime\src\lib\gs\gs_cpu_backend.cpp`
    -   `WriteVramNow`
    -   texture upload/write functions
    -   `LoadImage` / `Transfer` / `ReadTexture` paths
    -   presentation/upload helpers
    -   any function that converts between PS2 VRAM layout and host
        buffers
-   `D:\Games\MarkOfKriRecomp\external\PS2Recomp\ps2xRuntime\src\lib\gs\ps2_gif_arbiter.cpp`
    -   GIF packet handling
    -   image transfer handling
    -   any stride/interleave conversion
-   `D:\Games\MarkOfKriRecomp\external\PS2Recomp\ps2xRuntime\src\lib\gs\ps2_gs_memory.cpp`
    -   `ReadTexture`, `ReadCT32`, page tables
-   `D:\Games\MarkOfKriRecomp\external\PS2Recomp\ps2xRuntime\include\runtime\gs\ps2_gs_memory.h`
    -   `PixelStorageTraits`, `PageId`, `Address`, `Read`

Look specifically for:

-   Assumptions that a 512-px-wide 16 bpp surface is contiguous.
-   A loop that skips or duplicates every other 16-byte word.
-   Page/block addressing that treats `FBW`/`TBW` as bytes instead of
    units.
-   Swizzle/interleave logic using 128-bit words but iterating in
    8-pixel or 16-pixel units.
-   Copy primitives for `7168`/`3584` that use a source or destination
    stride inconsistent with the framebuffer width.

## 8.2 Secondary correlation

Correlate the source code with the V210 artifacts:

-   Identify which draw or copy produces the y = 128..256 band.
-   Check whether `7168` CT16 is an overlay whose alpha mask is uploaded
    with a stride error.
-   Check whether `3584` CT24 is a full-screen test pattern or overlay.
-   Inspect the `[frame:upload]` source/destination addresses and
    strides for the menu frame.
-   If a texture dump has an alpha PGM, convert and inspect it; the
    RGB-only preview of `7168` cannot reveal alpha stripes.

## 8.3 If read-only analysis is inconclusive

Do not build or relaunch without authorization. Options:

1.  Ask the user for one bounded diagnostic build/capture specifically
    targeting the transfer/copy path.
2.  Ask the user for a reference PS2/PCSX2 menu screenshot to determine
    whether the bars are intentional.
3.  Update this handoff with the new evidence and next steps.

## 8.4 Do not do yet

-   Do not modify `gs_cpu_backend.cpp` or any locked subsystem.
-   Do not rebuild.
-   Do not launch another runner.
-   Do not terminate any existing runner.
-   Do not assume the CLUT is correct merely because V234 loads were
    parameter-consistent; draw-side palette content is still unproven.
-   Do not assume the bars are a bug until a reference screenshot is
    checked.

------------------------------------------------------------------------

# 9. V234 INSTRUMENTATION HISTORY

## 9.1 Earlier sequence

-   V224: exact source anchor audit.
-   V229: source anchor forensics.
-   V230: instrumentation/build failed due literal `$1`/`$2` insertion.
-   V231: failure extraction confirmed the problem.
-   V232: MatchEvaluator replacement behavior preflight succeeded.
-   V233: read-only source context extraction.
-   V234: corrected instrumentation and successful build.

Reports:

-   `D:\Games\MarkOfKriRecomp\audits\V224_CLUT_TRACE_20261203_071036\V224_REPORT_20261203_071036.txt`
-   `D:\Games\MarkOfKriRecomp\audits\V229_ANCHOR_FORENSICS_20261203_072412\V229_REPORT_20261203_072412.txt`
-   `D:\Games\MarkOfKriRecomp\audits\V230_CLUT_TRACE_20261203_072745\V231_BUILD_FAILURE_EXTRACTION\V231_REPORT.txt`
-   `D:\Games\MarkOfKriRecomp\audits\V232_REGEX_PREFLIGHT_20261203_083559\V232_REPORT_20261203_083559.txt`
-   `D:\Games\MarkOfKriRecomp\audits\V233_CLUT_CONTEXT_20261203_083719`

## 9.2 V234 Stage 1

-   Original source hash before instrumentation:
    `700ED33C3CA8343143A30A1E9553E616E616698BE0726B1D3FBC048ED45EBC4C`
-   Temporary instrumented source hash:
    `A12FB40612B6752BD648574F0B508A10C1164810627208E6D72586BC292FC43C`
-   Original source verified and backed up.
-   Four instrumentation anchors each matched once.
-   Logger inserted after mutex lock.
-   Literal `$1`/`$2` scan passed.
-   Release `ps2EntryRunner` build exit code 0.
-   Build duration: 64.47 seconds.
-   Source restored to original hash.
-   Manifest: `V234_STAGE1_STATUS.json`
-   Stage 1 succeeded.

## 9.3 V234 Stage 2A

-   Capture started: `2026-12-03 13:54:52`
-   Target duration: 120 seconds
-   Stage 1 manifest: PASS
-   Original source SHA256 verified: PASS
-   Existing runner check: PASS
-   Runner launched: True
-   PID: `45584`
-   Capture completed: True
-   Runner still running at end: True
-   Runner exited early: False
-   Screenshot captured: True
-   Metric samples: 24
-   Duration: 120.49 seconds
-   Failure: None

## 9.4 Failed follow-up attempts

-   V217 failed because `cmake.exe` was not recognized in that context.
-   V225/V228 failed on scoped replacement anchors.
-   V237B failed with:
    `ERROR: Anchor 'LoadClutNow lock anchor' expected exactly once in its function; found 0.`
    Build False, source restored True, runtime capture skipped.
-   V237A source anchor report:
    `D:\Games\MarkOfKriRecomp\audits\V237A_SOURCE_ANCHORS_20261203_151937.txt`
-   V237B report:
    `D:\Games\MarkOfKriRecomp\audits\V237B_PSMT8_CLUT_RUNTIME_20261203_152928\V237B_REPORT.txt`

If a future CLUT runtime trace is needed, fix the anchor against the
current exact source context first.

------------------------------------------------------------------------

# 10. SOUND / CD-I/O CONTEXT (SEPARATE ISSUE)

The current task is narrowly scoped to the GS/menu corruption. Do not add
unrelated sound work to the immediate analysis unless requested.

Previously observed:

-   989snd version 2.8.3.
-   Repeated `snd_StreamSafeCdSync` <-> `snd_FlushSoundCommands` loop.
-   Helper VA `0x36c520` appeared to wrap `sceCdSync`.
-   `sysCDFile::Read` at VA `0x003583F8` was under investigation.
-   Target table VA `0x0042D0E0`.
-   Required GP `0x0042F0E0`.
-   Entry `a0` target `0x00435570`.
-   V125 reported runtime initial `a0=0`.
-   `ps2_runtime.cpp` `run()` sets `r4=0` around line 2595.
-   V126 found only that A0 write site.
-   `snd_StreamSafeCdSync` appears in V95 reports at lines 150, 158, and
    474; also in `ps2EntryRunner.vcxproj` at line 38438.

ISO facts:

-   `D:\Downloads\Mark of Kri, The (USA)\Mark of Kri, The (USA).iso`
-   Size: `2,697,428,992` bytes
-   `SYSTEM.CNF`: `BOOT2 cdrom0:\SCUS_971.40;1`
-   Version: `1.01`
-   Region: NTSC
-   Earlier ISO9660 audit: 555 entries; SYSTEM.CNF extent 1,317,095.
-   Runtime modules observed: SIO2MAN, MTAPMAN, PADMAN, MCMAN, MCSERV,
    LIBSD, 989SND.

Keep sound/CD-I/O separate from the GS investigation unless evidence
establishes a connection.

------------------------------------------------------------------------

# 11. HEAP / ASYNC CALLBACK CONTEXT

Prior split-heap work:

-   Split Heap V3.
-   Mark mode trigger base: `0x01E5D150`
-   Heap A: `0x01E5D150` to `0x01F31000`
-   Heap B: `0x01F31000` to `0x01F62000`
-   Async floor: `0x01F62000`
-   Best-fit behavior only in Mark mode.

V95 logs:

-   SetupHeap raw: `0x1e5d14c`
-   Aligned: `0x1e5d150`
-   Size: `0x192eb4`

Previously observed stall:

-   PC `0x38AA88`
-   RA `0x38B5B8`
-   GP `0x439B70`
-   DMA/GIF/GS/VIF activity all zero

Do not reopen this investigation unless new evidence requires it.

------------------------------------------------------------------------

# 12. BUILD AND RUNNER SAFETY

The user authorized:

-   Temporary V234 instrumentation.
-   A Release build.
-   One capture.

Those operations are complete. This does not authorize:

-   Another runtime capture.
-   Additional source modifications.
-   A new GS behavior change.
-   Runner termination.
-   A broad rebuild.
-   Replacing the current binary.
-   Changing protected subsystem code.

Before any further build:

1.  Explain why it is needed.
2.  Identify what it will modify.
3.  Request authorization if it exceeds the existing scope.
4.  Preserve and verify source state.

Before any runner launch:

1.  Check whether a runner is already active.
2.  Do not launch another instance over it.
3.  Obtain authorization for additional captures.

## 12.1 Current binary caveat

The runner on disk is the V234 instrumented build. The source is
restored, but the binary still contains the V234 logging. Do not assume
the on-disk binary matches the restored source. If a clean binary is
required, a rebuild is needed, and that requires authorization.

------------------------------------------------------------------------

# 13. HISTORICAL FAILURE MODES TO AVOID

1.  Mixed line endings caused exact CRLF source anchors to fail.
2.  PowerShell MatchEvaluator replacement inserted literal `$1` and `$2`
    into C++.
3.  Build process exit-code handling returned a blank result.
4.  GitHub uploader treated expected 404 lookups as fatal.
5.  GitHub upload JSON payload was malformed and returned HTTP 400.
6.  Markdown fences/headings were accidentally pasted into PowerShell.
7.  A combined capture/upload script was blocked by AMSI.

Required precautions:

-   Verify source byte length and hash before editing.
-   Verify every exact anchor is unique.
-   Use explicit capture-group handling.
-   Verify temporary source content before building.
-   Verify actual process exit code.
-   Restore the original file in a `finally`-style cleanup path.
-   Verify the original hash after restoration.
-   Separate upload from capture.
-   Keep scripts straightforward and transparent.
-   Never infer success from a missing error message.

------------------------------------------------------------------------

# 14. EXPECTED AGENT WORKFLOW

For each diagnostic task:

1.  Read the current files and reports.
2.  Identify the exact question.
3.  Establish the smallest relevant evidence set.
4.  Avoid changing source during read-only analysis.
5.  Report facts with exact paths, addresses, hashes, and values.
6.  Separate conclusions from hypotheses.
7.  Identify what remains unknown.
8.  Recommend the smallest next step.
9.  Request authorization before protected modifications.

When editing code after authorization:

-   Preserve original source.
-   Use a reversible change.
-   Keep a byte-exact backup.
-   Avoid formatting unrelated code.
-   Verify the final diff.
-   Verify build target and exit code.
-   Restore temporary instrumentation if that is the agreed procedure.
-   Report the exact resulting hash.

Do not commit or push without user authorization.

------------------------------------------------------------------------

# 15. LONG-TERM OBJECTIVE

Once the core recompilation and GS behavior are stable, the project aims
to support:

-   High frame rates.
-   Higher internal resolution.
-   Ultrawide and 4K.
-   FOV controls.
-   Windowed and borderless display.
-   Anisotropic filtering.
-   Anti-aliasing.
-   Upscaling.
-   VSync.
-   HDR.
-   Potential ray tracing.
-   Xbox controller support.
-   Keyboard and mouse.

These enhancements must not undermine original game behavior or the
locked subsystem gates.

------------------------------------------------------------------------

# 16. TOOLING NOTES

-   `rg` is unavailable in PATH. Use the Grep tool or PowerShell
    `Select-String`.
-   Python 3.12:
    `C:\Users\iotab\AppData\Local\Programs\Python\Python312\python.exe`
-   PIL 13.0.0 is available.
-   GS PSM constants:
    -   CT32 = 0
    -   CT24 = 1
    -   CT16 = 2
    -   T8 = 0x13 (19)
    -   T4 = 0x14 (20)
    -   T8H = 0x1B
    -   T4HL = 0x24
    -   T4HH = 0x2C
-   CBP units are 256-byte blocks.
-   `16326 * 256 = 0x3FC000`, near the top of 4 MB VRAM.
-   CLUTs are 4 blocks (1024 bytes) apart.

Generated analysis helpers:

-   `C:\Users\iotab\AppData\Local\Temp\opencode\v213_texture_view.py`
-   `C:\Users\iotab\AppData\Local\Temp\opencode\v234_clut_analyze.ps1`

------------------------------------------------------------------------

# 17. CURRENT FINAL STATUS

-   V234 INSTRUMENTATION BUILD: PASS
-   ORIGINAL SOURCE RESTORATION: PASS
-   V234 STAGE 2A RUNTIME CAPTURE: PASS
-   CLUT EVENT INTERPRETATION: COMPLETE FOR LOAD PARAMETERS
-   CLUT CONTENT AT DRAW SITE: NOT PROVEN
-   TITLE/MENU CORRUPTION: NOT SOLVED
-   LEADING HYPOTHESIS: 16-BYTE STRIDE/INTERLEAVE IN A MENU
    OVERLAY/UPLOAD/COPY PATH
-   ADDITIONAL CAPTURE AUTHORIZATION: NOT GRANTED
-   GS SOURCE MODIFICATION AUTHORIZATION: NOT GRANTED
-   SOUND/CD-I/O ISSUE: SEPARATE, UNRESOLVED
-   HANDOFF DOCUMENT: UPDATED (REWRITE EVERY 5 PROMPTS)

**End of handoff.**
