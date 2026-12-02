# armSAT roadmap

armSAT is a Sega Saturn emulator for ARM and x86 handhelds and desktops, built the way armPSX is:
Mednafen's accuracy as the reference, our own CPU core and scheduler, and modes that trade accuracy
for speed on low-end ARM devices.

## Approach

- **Reference:** Mednafen 1.32.1's Saturn module (`src/ss`, GPL-2.0-or-later). Its parts are ported to
  C with their notices kept, as armPSX does with Mednafen's PS1 module.
- **SH-2 (SH7095) x2:** a C port of Mednafen's SH7095 (instructions, cache, bus state controller,
  interrupt controller, DMA controller, divider, free-running and watchdog timers). Later, a
  recompiler for x86-64 and AArch64 that gives the same results as the interpreter in Exact mode.
- **Scheduler and bus:** armSAT's own, following Mednafen's timing model (event list, CPU timestamps,
  the memory map in `ss.cpp`).
- **SCU** (interrupts, DMA, DSP), **SMPC** (reset, INTBACK, RTC, pads), **VDP1**, **VDP2**, **SCSP**
  with its 68000, **CD block**: C ports of Mednafen's.
- **Discs:** armPSX's reader (`.cue/.bin`, `.chd`, `.m3u`), with `.ccd/.img`, `.iso` and `.zip` added here.
- **Modes**, as in armPSX: Exact (Mednafen's results), then Balanced and Fast, which relax timing and
  skip the SH-2 data cache (Fast). Fast is the one for handhelds. What each does is in the README.
- **Renderers:** software first (VDP1 into its framebuffers, VDP2 by line, as Mednafen does), then GL
  and Vulkan from armPSX/armN64 for higher resolutions.

## Milestones

1. Repo, build, `satrun` runner (headless: BIOS + disc, frames, screenshots, RAM dumps).
2. Both SH-2s, bus, SMPC, SCU and VDP2 enough for the BIOS to draw its screen with no disc.
3. VDP1, SCSP + 68000 (the BIOS start-up sound), CD block: the BIOS boots a disc. (Done.)
4. Libretro core; compare with Beetle Saturn (Mednafen) frame by frame over the library. (Core done:
   over the first minute of 14 discs, 12 give Beetle's pictures on all but 1 to 5 frames, the
   differences a few pixels; one differs on about 200 frames by a few dozen pixels in fades, and one
   translated disc shows black on alternate frames of one fade where Beetle shows the picture. Beetle's sound goes
   through a resampler, so it isn't compared sample for sample.)
5. Speed: recompiler, Fast/Balanced modes, renderer threads; measure on the RG353M, Pi 5 and RP5.
   Done so far, with the same results: the SH-2s' slice loop, the SCSP DSP's empty steps, the VDP2
   render thread, LTO (Pi 5: 96 -> 127 and 100 -> 134 fps on two discs); the SH-2s' wait loops
   skipped (the slave parked while it polls itself, the master's turns jumped to the next event; Pi 5:
   112 -> 138 and 120 -> 149 fps on the same two discs). The SH-2s are now about half the time. Next,
   in order:
   - Exact: a pre-decoded SH-2 (each instruction word's handler with its registers and immediate
     folded, chained per block, the interpreter's pipeline and bus timing kept), first in portable C,
     then emitted natively for AArch64 and x86-64. Results must stay the same (picture and sound
     hashes against the interpreter).
   - Balanced/Fast (done, the core's Mode option): DMA that isn't running doesn't tick, the sound CPU
     and chip catch up every 512 cycles, the slave SH-2 runs in turns behind the master (64 cycles
     in Balanced, 256 in Fast) on its own bus time, and Fast reads the work RAMs and BIOS without
     the data cache. Pi 5, three discs: Exact 135/173/148 fps, Balanced 165/206/182, Fast 175/217/194.
     On those discs Balanced gives Exact's pictures and Fast the same scenes a frame or two apart;
     sound and save states hold up in both. Over the first 20 seconds of all 125 discs, Balanced
     gives Exact's pictures on 116 and the same scenes on the other 9; Fast gives the same scenes on
     all, a fade or a frame apart, none broken.
   - Not done: VDP1 drawn on a thread. Its commands' timing comes out of the pixel loop (clipping,
     end codes, texture fetches), so a thread needs its own timing for each command and a copy of
     VRAM, for at most 6-8% of the time on the three discs. The sound chip (12-20%) is the bigger
     part now.

## Test kit

- BIOS: `sega_101.bin` (JP), `mpr-17933.bin` (US/EU) in `~/Emulation/bios`.
- Games: a library of Saturn discs (132, as CHDs), North American and Japanese.
- Reference core: Beetle Saturn from the ROCKNIX build tree (`beetle-saturn-lr-fcb42b6`).
