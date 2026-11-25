# armSAT

A Sega Saturn emulator for ARM and x86 handhelds and desktops, in progress. It follows Mednafen's
Saturn emulation for accuracy, ported to C, with faster modes for low-end ARM devices planned the way
armPSX has them. See `docs/ROADMAP.md`.

## What comes from where

- The SH-2s (SH7095), SCU (with its DSP), SMPC, VDP1, VDP2, SCSP and CD block are C ports of
  Mednafen 1.32.1's Saturn module (GPL-2.0-or-later), with its notices kept.
- The disc reader (`.cue/.bin`, `.chd`, `.m3u`) comes from armPSX; CHD support uses libchdr
  (BSD-3-Clause) in `deps/libchdr`.

## Building

    cmake -B build -DCMAKE_BUILD_TYPE=Release
    cmake --build build

This builds `satrun`, a command-line runner:

    ./build/satrun mpr-17933.bin 600 [game.chd]

## License

GNU General Public License, version 2 or (at your option) any later version.
