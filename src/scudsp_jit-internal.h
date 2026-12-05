/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * What the SCU DSP recompiler's shared front end (scudsp_jit.c) and its backends
 * (scudsp_jit/<arch>/backend.c) share. */
#ifndef SCUDSP_JIT_INTERNAL_H
#define SCUDSP_JIT_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "scudsp.h"

#if defined(__aarch64__)
#define DSPJIT_A64 1
#elif defined(__x86_64__) && __has_include("../arqulators/emit/x64/emit.h")
#define DSPJIT_X64 1
#endif
#if defined(DSPJIT_A64) || defined(DSPJIT_X64)
#define DSPJIT_NATIVE 1
#else
#define DSPJIT_NATIVE 0
#endif

#if DSPJIT_NATIVE

#define DSP_OFF(f) ((uint32_t) offsetof(struct ScuDsp, f))

// The block for each program address, and the addresses that couldn't be compiled.
extern void* Block[256];
extern uint8_t NoComp[256];
// The DSP whose program is being compiled.
extern const struct ScuDsp* Prog;

// Whether an instruction is one a block runs as a delay slot.
bool simple(uint32_t instr);

// The backend's part: its code memory and stubs (false: none), the blocks' room started over, a block
// from address a0 (NULL: it can't be, or full() when the room ran out), and into a block.
bool backendDspInit(void);
void backendDspReset(void);
void* backendDspCompile(unsigned a0);
bool backendDspFull(void);
void backendDspEnter(struct ScuDsp* d, void* code);

#endif

#endif
