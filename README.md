# arqSAT

A Sega Saturn emulator for ARM and x86 handhelds and desktops, in progress. It follows Mednafen's
Saturn emulation for accuracy, ported to C, with Balanced and Fast modes that loosen its timing for
speed, as arqPSX has. See `docs/ROADMAP.md`.

## What comes from where

- The SH-2s (SH7095), SCU (with its DSP), SMPC, VDP1, VDP2, SCSP with its 68000, CD block and
  cartridge slot are C ports of Mednafen 1.32.1's Saturn module (GPL-2.0-or-later), with its notices
  kept. Mednafen's per-disc table (region, cartridge, workarounds) is kept by product code, without
  titles (`src/gamedb.inc`, made by `tools/gen_gamedb.py`).
- Discs are read with Arqulators' disc and archive code (from the `arqulators` submodule; `disc.h`,
  `archive.h`, shared with arqPSX): `.cue/.bin`, `.ccd/.img`, `.iso`, `.mds`, `.ecm`, `.chd` and `.m3u`,
  also in a `.zip` or `.7z`, read in place or unpacked into RAM or storage as the Archives option says.
  CHD support uses libchdr (BSD-3-Clause), in `arqulators/deps/libchdr`.

## Building

    cmake -B build -DCMAKE_BUILD_TYPE=Release
    cmake --build build

This builds the libretro core, `arq_sat_libretro.so` (with `libretro/arq_sat_libretro.info`), and
`satrun`, a command-line runner:

    ./build/satrun mpr-17933.bin 600 [game.chd]

The core wants the BIOS for the disc's region in the frontend's system folder: `sega_101.bin`
(Japan) or `mpr-17933.bin` (North America and Europe). The console's backup memory is the frontend's
save file; a backup memory cartridge is kept as `<game>.bcr` in the save folder. Discs that came with
a ROM cartridge need its dump (`mpr-18811-mx.ic1` or `mpr-19367-mx.ic1`) in the system folder.

## Modes

The core's Mode option (it takes effect on the next start; `SATRUN_MODE` for `satrun`):

- **Exact:** Mednafen's results with its instruction-cache emulation, which Mednafen turns on only
  for a list of games, on for every game: instruction fetches go through the SH-2s' cache, and the
  slave catches up with the master before each bus access (on a coroutine). The interpreter only.
- **Balanced:** instruction fetches go through the SH-2s' cache as in Exact, DMA that isn't running
  doesn't tick, the sound CPU and chip catch up every 512 cycles instead of 128, and the slave SH-2
  runs in turns of 64 cycles behind the master, on its own bus time. About a fifth faster than Exact on a Raspberry Pi 5.
- **Fast:** Balanced with turns of 256 cycles, and without the SH-2s' data cache for the work RAMs
  and the BIOS (reads come straight from memory). About a quarter to a third faster than Exact on a
  Raspberry Pi 5.
- **Fastest:** Fast without the timing the other modes share. With the recompiler, an instruction
  takes one cycle whatever it would wait on, the work RAM is read and written in line, and an SH-2's
  turn ends only where a block of code does. The VDP1 takes an estimate of its drawing's time, and
  with the software renderer its drawing runs on a thread of its own (`ARQ_SAT_VDP1THREAD=0` keeps it
  on the emulation's thread, with the same results). It trades accuracy for speed: its results are not checked against the
  other modes, and it is still being built.

In Fast and Fastest the sound CPU and chip run on a thread of their own, with the same results as on
the emulation's thread (`ARQ_SAT_SOUNDTHREAD=0` keeps them there).

On AArch64 and x86-64 the SH-2s and the SCU DSP's programs are recompiled in every mode (`ARQ_SAT_JIT=0` and
`ARQ_SAT_DSPJIT=0` leave them to the interpreter). The DSP's recompiler has the interpreter's results.
Both are written for AArch64; on x86-64, `src/x64a64.h` emits x86 code for the same operations.

## License

GNU General Public License, version 2 or (at your option) any later version.
