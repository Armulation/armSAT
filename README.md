# armSAT

A Sega Saturn emulator for ARM and x86 handhelds and desktops, in progress. It follows Mednafen's
Saturn emulation for accuracy, ported to C, with faster modes for low-end ARM devices planned the way
armPSX has them. See `docs/ROADMAP.md`.

## What comes from where

- The SH-2s (SH7095), SCU (with its DSP), SMPC, VDP1, VDP2, SCSP with its 68000, CD block and
  cartridge slot are C ports of Mednafen 1.32.1's Saturn module (GPL-2.0-or-later), with its notices
  kept. Mednafen's per-disc table (region, cartridge, workarounds) is kept by product code, without
  titles (`src/gamedb.inc`, made by `tools/gen_gamedb.py`).
- The disc reader (`.cue/.bin`, `.chd`, `.m3u`) comes from armPSX; CHD support uses libchdr
  (BSD-3-Clause) in `deps/libchdr`.

## Building

    cmake -B build -DCMAKE_BUILD_TYPE=Release
    cmake --build build

This builds the libretro core, `armsat_libretro.so` (with `libretro/armsat_libretro.info`), and
`satrun`, a command-line runner:

    ./build/satrun mpr-17933.bin 600 [game.chd]

The core wants the BIOS for the disc's region in the frontend's system folder: `sega_101.bin`
(Japan) or `mpr-17933.bin` (North America and Europe). The console's backup memory is the frontend's
save file; a backup memory cartridge is kept as `<game>.bcr` in the save folder. Discs that came with
a ROM cartridge need its dump (`mpr-18811-mx.ic1` or `mpr-19367-mx.ic1`) in the system folder.

## License

GNU General Public License, version 2 or (at your option) any later version.
