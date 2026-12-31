# Crash reports

When the game or the launcher crashes, hangs or loses the graphics card, it writes a folder the player can find and send.
Nothing is uploaded by itself.

## What the player sees and sends

- Reports are in `crash_reports\<date>_<time>\` in the game's data folder (beside `pc_settings.ini`). The newest 10 are kept.
  If that folder cannot be written: `%LOCALAPPDATA%\MarkOfKri\crash_reports`.
- After a crash the launcher comes back with a message: **Report on GitHub**, **Open folder**, **Copy summary**, **Close**. The same folder
  is behind **Crash reports** on the Advanced tab. A report not shown yet is shown the next time the launcher starts.
- **Report on GitHub** first shows the text: the summary without folders, user name and computer name. **Open GitHub** then opens
  the form for a new issue in the browser with that text in the link. The player posts it, or not. No file goes with it.
- Ask players for `report.txt`, and `crash.dmp` when it is there. `report.txt` is useful alone.

| File | Content |
|---|---|
| `report.txt` | summary (cause, version, build id, renderer, level, settings, PC), call chain of the thread that stopped and of the others, registers, PC details, `pc_settings.ini`, loaded files with build ids, the last 400 lines of output |
| `crash.dmp` | small minidump: threads, module list, stacks (at most 512 KB of each). No heap, no full memory. Opens in Visual Studio or WinDbg |
| `seen` | empty; the launcher has told the player |

Reported: access violations and other Windows exceptions, stack overflow, heap corruption, uncaught C++ exceptions, `terminate`,
`abort`, pure virtual calls, invalid C library parameters, out of memory, a lost graphics device (Vulkan, Direct3D 11), and
hangs. An end that nothing inside the program can see (fast-fail, missing .dll, a processor without AVX2, the Task Manager)
gets a short report from the launcher, made of the exit code and the log. That one has no call chain.

### Hangs

A hang is reported once per run and never ends the game: no pass of the window thread for 10 seconds, or no new game picture and
no disc read for 20. Not counted: before the first picture, sleep, a suspended process, a debugger, a window being dragged,
minimized or showing a message box, a locked PC, shaders being compiled. `MOK_HANG_SECONDS=<n>` changes the 10 (the 20 is twice
that); 0 turns it off.

### Privacy

In `report.txt` the home folder becomes `%USERPROFILE%`, and the Windows user name, computer name, network addresses, e-mail
addresses and values after words like `token=` are replaced. In `crash.dmp` user and computer name are blanked where they are
found, but it holds pieces of stack memory: treat it as private and do not post it in public. It can contain a few bytes of
whatever the game was working on. Do not put players' reports in the repository.

## Reading a report

Players have no `.pdb`, so a call is written as `ps2EntryRunner.exe+0x1234`. Names come from our own `.pdb`:

    python tools/crash/symbolize.py <report folder> --pdb <file or folder with .pdb files>

`MOK_SYMBOLS` (folders separated by `;`) replaces `--pdb`. The script only uses a `.pdb` whose build id is the one in the report,
so the whole archive can be given; without a match it says so. `game function 0x......` in a line is the PS2 address of the
recompiled function, also without a `.pdb`. When game code is a separate `mok_game.dll`, that file has no `.pdb` and its lines are
read by offset and PS2 address.

## For every release: keep the symbols

Before publishing, copy these files, **from the same build as the published ones**, to a private archive, for example
`C:\MarkOfKriSymbols\<version>\`:

- `ps2EntryRunner.exe` and `ps2EntryRunner.pdb`
- `mok_game.dll` when there is one
- `MarkOfKriLauncher.exe` and `MarkOfKriLauncher.pdb`

They can never be made again: another build gets another build id. **Do not publish the `.pdb` files**, put them in the installer or
in the repository: they hold every function name and the folders of the build PC. The exe contains the path of its `.pdb`.

## Forcing a crash

Environment variable `MOK_CRASH_TEST=<kind>[,<seconds>]` for the game, `MOK_LAUNCHER_CRASH_TEST` for the launcher:

`access`, `jump`, `illegal`, `stack`, `throw`, `terminate`, `abort`, `purecall`, `parameter`, `memory`, `heap`, `heaplock`
(crash while the heap is locked), `caught` (an exception that ends the program in an orderly way), `gpu`, `hang`, `fastfail`
(on purpose without a report of its own).

`MarkOfKriLauncher.exe --snapshot <file.bmp> --crash-report` draws the message without a window. `--selftest` and `--uitest`
let a stand-in for the game crash and check the reports.

## In the code

`mok_crash_report.h/.cpp` does everything and depends on nothing else. The master is in `launcher/src`; the game has a copy in
`ps2xRuntime/src/lib/Kernel`, put there by `audits/crash_logger/apply_crash.py` together with the hooks. Change the master, run the
script again. It replaces the old `crash_log.txt`.

- The report is written by a thread made at the start, without the heap and without locks, because the crashed thread may hold
  them or have no stack left. The minidump and the names come after the text is safely on disk.
- Output goes through a pipe to where it went before and into a 256 KB ring in memory. Call `mokcrash::flushOutput()` before `_Exit`.
- Long work without pictures: put a `mokcrash::Busy` around it.
- Another system: the `#else` part of the .cpp has empty functions with the same interface. A Linux version fills those in
  (signal handlers on `sigaltstack`, a forked or prepared writer, `backtrace`, build id from the ELF note).
