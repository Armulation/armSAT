/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A small AArch64 instruction encoder for the SH-2 recompiler. W* are 32-bit, X* 64-bit. */
#ifndef A64EMIT_H
#define A64EMIT_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>

// Code is counted in instructions.
typedef uint32_t a64ins;

struct A64 {
	uint32_t* p;    // next instruction
	uint32_t* end;  // the buffer's end
	bool full;
};

enum { A64_EQ = 0, A64_NE, A64_HS, A64_LO, A64_MI, A64_PL, A64_VS, A64_VC, A64_HI, A64_LS, A64_GE, A64_LT, A64_GT, A64_LE, A64_AL };
enum { XZR = 31, WZR = 31, SP = 31 };

static inline void a64(struct A64* e, uint32_t ins)
{
	if (e->p >= e->end) {
		e->full = true;
		return;
	}
	*e->p++ = ins;
}

// ---- Moves and constants
static inline void a64_movz_w(struct A64* e, int rd, uint32_t imm16, int hw) { a64(e, 0x52800000 | (hw << 21) | ((imm16 & 0xFFFF) << 5) | rd); }
static inline void a64_movk_w(struct A64* e, int rd, uint32_t imm16, int hw) { a64(e, 0x72800000 | (hw << 21) | ((imm16 & 0xFFFF) << 5) | rd); }
static inline void a64_movz_x(struct A64* e, int rd, uint32_t imm16, int hw) { a64(e, 0xD2800000 | (hw << 21) | ((imm16 & 0xFFFF) << 5) | rd); }
static inline void a64_movk_x(struct A64* e, int rd, uint32_t imm16, int hw) { a64(e, 0xF2800000 | (hw << 21) | ((imm16 & 0xFFFF) << 5) | rd); }
static inline void a64_movn_w(struct A64* e, int rd, uint32_t imm16, int hw) { a64(e, 0x12800000 | (hw << 21) | ((imm16 & 0xFFFF) << 5) | rd); }

static inline void a64_mov_w_imm(struct A64* e, int rd, uint32_t v)
{
	if ((v & 0xFFFF0000) == 0xFFFF0000) {
		a64_movn_w(e, rd, ~v & 0xFFFF, 0);
		return;
	}
	a64_movz_w(e, rd, v & 0xFFFF, 0);
	if (v >> 16) {
		a64_movk_w(e, rd, v >> 16, 1);
	}
}

static inline void a64_mov_x_imm(struct A64* e, int rd, uint64_t v)
{
	a64_movz_x(e, rd, v & 0xFFFF, 0);
	for (int hw = 1; hw < 4; hw++) {
		if ((v >> (hw * 16)) & 0xFFFF) {
			a64_movk_x(e, rd, (v >> (hw * 16)) & 0xFFFF, hw);
		}
	}
}

// Always the same length, whatever v is.
static inline void a64_mov_w_imm32(struct A64* e, int rd, uint32_t v)
{
	a64_movz_w(e, rd, v & 0xFFFF, 0);
	a64_movk_w(e, rd, v >> 16, 1);
}

static inline void a64_mov_w(struct A64* e, int rd, int rm) { a64(e, 0x2A0003E0 | (rm << 16) | rd); }
static inline void a64_mov_x(struct A64* e, int rd, int rm) { a64(e, 0xAA0003E0 | (rm << 16) | rd); }
static inline void a64_cmp_x(struct A64* e, int rn, int rm) { a64(e, 0xEB00001F | (rm << 16) | (rn << 5)); }
static inline void a64_csel_x(struct A64* e, int rd, int rn, int rm, int cond) { a64(e, 0x9A800000 | (rm << 16) | (cond << 12) | (rn << 5) | rd); }
static inline void a64_add_x_lsl(struct A64* e, int rd, int rn, int rm, int sh) { a64(e, 0x8B000000 | (rm << 16) | (sh << 10) | (rn << 5) | rd); }

// ---- Arithmetic and logic (W)
static inline void a64_add_w_imm(struct A64* e, int rd, int rn, uint32_t imm12) { a64(e, 0x11000000 | ((imm12 & 0xFFF) << 10) | (rn << 5) | rd); }
static inline void a64_adds_w_imm(struct A64* e, int rd, int rn, uint32_t imm12) { a64(e, 0x31000000 | ((imm12 & 0xFFF) << 10) | (rn << 5) | rd); }
static inline void a64_sub_w_imm(struct A64* e, int rd, int rn, uint32_t imm12) { a64(e, 0x51000000 | ((imm12 & 0xFFF) << 10) | (rn << 5) | rd); }
static inline void a64_add_x_imm(struct A64* e, int rd, int rn, uint32_t imm12) { a64(e, 0x91000000 | ((imm12 & 0xFFF) << 10) | (rn << 5) | rd); }
static inline void a64_sub_x_imm(struct A64* e, int rd, int rn, uint32_t imm12) { a64(e, 0xD1000000 | ((imm12 & 0xFFF) << 10) | (rn << 5) | rd); }
static inline void a64_cmp_w_imm(struct A64* e, int rn, uint32_t imm12) { a64(e, 0x7100001F | ((imm12 & 0xFFF) << 10) | (rn << 5)); }
static inline void a64_add_w(struct A64* e, int rd, int rn, int rm) { a64(e, 0x0B000000 | (rm << 16) | (rn << 5) | rd); }
static inline void a64_add_x(struct A64* e, int rd, int rn, int rm) { a64(e, 0x8B000000 | (rm << 16) | (rn << 5) | rd); }
static inline void a64_sub_w(struct A64* e, int rd, int rn, int rm) { a64(e, 0x4B000000 | (rm << 16) | (rn << 5) | rd); }
static inline void a64_cmp_w(struct A64* e, int rn, int rm) { a64(e, 0x6B00001F | (rm << 16) | (rn << 5)); }
static inline void a64_and_w(struct A64* e, int rd, int rn, int rm) { a64(e, 0x0A000000 | (rm << 16) | (rn << 5) | rd); }
static inline void a64_orr_w(struct A64* e, int rd, int rn, int rm) { a64(e, 0x2A000000 | (rm << 16) | (rn << 5) | rd); }
static inline void a64_eor_w(struct A64* e, int rd, int rn, int rm) { a64(e, 0x4A000000 | (rm << 16) | (rn << 5) | rd); }
static inline void a64_tst_w(struct A64* e, int rn, int rm) { a64(e, 0x6A00001F | (rm << 16) | (rn << 5)); }
static inline void a64_mvn_w(struct A64* e, int rd, int rm) { a64(e, 0x2A2003E0 | (rm << 16) | rd); }
static inline void a64_neg_w(struct A64* e, int rd, int rm) { a64(e, 0x4B0003E0 | (rm << 16) | rd); }
static inline void a64_mul_w(struct A64* e, int rd, int rn, int rm) { a64(e, 0x1B007C00 | (rm << 16) | (rn << 5) | rd); }
static inline void a64_smull(struct A64* e, int rd, int rn, int rm) { a64(e, 0x9B207C00 | (rm << 16) | (rn << 5) | rd); }
static inline void a64_umull(struct A64* e, int rd, int rn, int rm) { a64(e, 0x9BA07C00 | (rm << 16) | (rn << 5) | rd); }
static inline void a64_lsr_x_imm(struct A64* e, int rd, int rn, int s) { a64(e, 0xD340FC00 | (s << 16) | (rn << 5) | rd); }
static inline void a64_csel_w(struct A64* e, int rd, int rn, int rm, int cond) { a64(e, 0x1A800000 | (rm << 16) | (cond << 12) | (rn << 5) | rd); }
static inline void a64_cset_w(struct A64* e, int rd, int cond) { a64(e, 0x1A9F07E0 | ((cond ^ 1) << 12) | rd); }
// Bitfield moves
static inline void a64_ubfm_w(struct A64* e, int rd, int rn, int immr, int imms) { a64(e, 0x53000000 | (immr << 16) | (imms << 10) | (rn << 5) | rd); }
static inline void a64_sbfm_w(struct A64* e, int rd, int rn, int immr, int imms) { a64(e, 0x13000000 | (immr << 16) | (imms << 10) | (rn << 5) | rd); }
static inline void a64_bfm_w(struct A64* e, int rd, int rn, int immr, int imms) { a64(e, 0x33000000 | (immr << 16) | (imms << 10) | (rn << 5) | rd); }
static inline void a64_uxtb_w(struct A64* e, int rd, int rn) { a64_ubfm_w(e, rd, rn, 0, 7); }
static inline void a64_uxth_w(struct A64* e, int rd, int rn) { a64_ubfm_w(e, rd, rn, 0, 15); }
static inline void a64_sxtb_w(struct A64* e, int rd, int rn) { a64_sbfm_w(e, rd, rn, 0, 7); }
static inline void a64_sxth_w(struct A64* e, int rd, int rn) { a64_sbfm_w(e, rd, rn, 0, 15); }
static inline void a64_lsl_w_imm(struct A64* e, int rd, int rn, int s) { a64_ubfm_w(e, rd, rn, (32 - s) & 31, 31 - s); }
static inline void a64_lsr_w_imm(struct A64* e, int rd, int rn, int s) { a64_ubfm_w(e, rd, rn, s, 31); }
static inline void a64_asr_w_imm(struct A64* e, int rd, int rn, int s) { a64_sbfm_w(e, rd, rn, s, 31); }
static inline void a64_ror_w_imm(struct A64* e, int rd, int rn, int s) { a64(e, 0x13800000 | (rn << 16) | (s << 10) | (rn << 5) | rd); }
static inline void a64_lsl_x_imm(struct A64* e, int rd, int rn, int s) { a64(e, 0xD3400000 | (((64 - s) & 63) << 16) | ((63 - s) << 10) | (rn << 5) | rd); }
static inline void a64_sxtw(struct A64* e, int rd, int rn) { a64(e, 0x93407C00 | (rn << 5) | rd); }
// rd's low 32 bits from rn's, its high ones kept.
static inline void a64_bfxil32_x(struct A64* e, int rd, int rn) { a64(e, 0xB3407C00 | (rn << 5) | rd); }
static inline void a64_sub_x(struct A64* e, int rd, int rn, int rm) { a64(e, 0xCB000000 | (rm << 16) | (rn << 5) | rd); }
static inline void a64_orr_x_lsl(struct A64* e, int rd, int rn, int rm, int s) { a64(e, 0xAA000000 | (rm << 16) | (s << 10) | (rn << 5) | rd); }
static inline void a64_adds_w(struct A64* e, int rd, int rn, int rm) { a64(e, 0x2B000000 | (rm << 16) | (rn << 5) | rd); }
static inline void a64_subs_w(struct A64* e, int rd, int rn, int rm) { a64(e, 0x6B000000 | (rm << 16) | (rn << 5) | rd); }
static inline void a64_adds_x(struct A64* e, int rd, int rn, int rm) { a64(e, 0xAB000000 | (rm << 16) | (rn << 5) | rd); }
static inline void a64_subs_w_imm(struct A64* e, int rd, int rn, uint32_t imm12) { a64(e, 0x71000000 | ((imm12 & 0xFFF) << 10) | (rn << 5) | rd); }

// A 32-bit logical immediate's N:immr:imms (bits 22-10 of the instruction), or -1 if v has none.
static inline int32_t a64_logimm32(uint32_t v)
{
	if (v == 0 || v == 0xFFFFFFFF) {
		return -1;
	}
	for (unsigned size = 2; size <= 32; size <<= 1) {
		const uint32_t mask = size == 32 ? 0xFFFFFFFF : (1u << size) - 1;
		const uint32_t elt = v & mask;
		bool rep = true;
		for (unsigned i = size; i < 32; i += size) {
			rep &= ((v >> i) & mask) == elt;
		}
		if (!rep) {
			continue;
		}
		for (unsigned r = 0; r < size; r++) {
			// elt rotated left by r: a run of ones from bit 0.
			const uint32_t rot = ((elt << r) | (r ? elt >> (size - r) : 0)) & mask;
			if (rot & (rot + 1)) {
				continue;
			}
			const unsigned ones = (unsigned) __builtin_popcount(rot);
			const uint32_t imms = ((~(size * 2 - 1) & 0x3F) | (ones - 1)) & 0x3F;
			return (int32_t) ((r << 6) | imms);
		}
		return -1;
	}
	return -1;
}

static inline void a64_and_w_imm(struct A64* e, int rd, int rn, uint32_t v) { a64(e, 0x12000000 | ((uint32_t) a64_logimm32(v) << 10) | (rn << 5) | rd); }
static inline void a64_eor_w_imm(struct A64* e, int rd, int rn, uint32_t v) { a64(e, 0x52000000 | ((uint32_t) a64_logimm32(v) << 10) | (rn << 5) | rd); }
// Insert bit 0 of rn into bit 0 of rd (SR's T bit).
static inline void a64_bfi0_w(struct A64* e, int rd, int rn) { a64_bfm_w(e, rd, rn, 0, 0); }

// ---- Loads and stores, unsigned scaled offsets
static inline void a64_ldr_w(struct A64* e, int rt, int rn, uint32_t off) { a64(e, 0xB9400000 | ((off >> 2) << 10) | (rn << 5) | rt); }
static inline void a64_str_w(struct A64* e, int rt, int rn, uint32_t off) { a64(e, 0xB9000000 | ((off >> 2) << 10) | (rn << 5) | rt); }
static inline void a64_ldr_x(struct A64* e, int rt, int rn, uint32_t off) { a64(e, 0xF9400000 | ((off >> 3) << 10) | (rn << 5) | rt); }
static inline void a64_str_x(struct A64* e, int rt, int rn, uint32_t off) { a64(e, 0xF9000000 | ((off >> 3) << 10) | (rn << 5) | rt); }
static inline void a64_ldrh_w(struct A64* e, int rt, int rn, uint32_t off) { a64(e, 0x79400000 | ((off >> 1) << 10) | (rn << 5) | rt); }
static inline void a64_strh_w(struct A64* e, int rt, int rn, uint32_t off) { a64(e, 0x79000000 | ((off >> 1) << 10) | (rn << 5) | rt); }
static inline void a64_ldrb_w(struct A64* e, int rt, int rn, uint32_t off) { a64(e, 0x39400000 | (off << 10) | (rn << 5) | rt); }
static inline void a64_strb_w(struct A64* e, int rt, int rn, uint32_t off) { a64(e, 0x39000000 | (off << 10) | (rn << 5) | rt); }
// Register offsets
static inline void a64_ldrb_w_reg(struct A64* e, int rt, int rn, int rm) { a64(e, 0x38606800 | (rm << 16) | (rn << 5) | rt); }
static inline void a64_ldrh_w_reg(struct A64* e, int rt, int rn, int rm) { a64(e, 0x78606800 | (rm << 16) | (rn << 5) | rt); }
static inline void a64_ldr_w_reg(struct A64* e, int rt, int rn, int rm) { a64(e, 0xB8606800 | (rm << 16) | (rn << 5) | rt); }
static inline void a64_str_w_reg(struct A64* e, int rt, int rn, int rm) { a64(e, 0xB8206800 | (rm << 16) | (rn << 5) | rt); }
static inline void a64_strh_w_reg(struct A64* e, int rt, int rn, int rm) { a64(e, 0x78206800 | (rm << 16) | (rn << 5) | rt); }
static inline void a64_strb_w_reg(struct A64* e, int rt, int rn, int rm) { a64(e, 0x38206800 | (rm << 16) | (rn << 5) | rt); }
static inline void a64_ldr_w_reg_lsl2(struct A64* e, int rt, int rn, int rm) { a64(e, 0xB8607800 | (rm << 16) | (rn << 5) | rt); }
static inline void a64_str_w_reg_lsl2(struct A64* e, int rt, int rn, int rm) { a64(e, 0xB8207800 | (rm << 16) | (rn << 5) | rt); }
static inline void a64_ldr_x_reg_lsl3(struct A64* e, int rt, int rn, int rm) { a64(e, 0xF8607800 | (rm << 16) | (rn << 5) | rt); }
// Pairs
static inline void a64_stp_x_pre(struct A64* e, int rt, int rt2, int rn, int off) { a64(e, 0xA9800000 | (((off / 8) & 0x7F) << 15) | (rt2 << 10) | (rn << 5) | rt); }
static inline void a64_ldp_x_post(struct A64* e, int rt, int rt2, int rn, int off) { a64(e, 0xA8C00000 | (((off / 8) & 0x7F) << 15) | (rt2 << 10) | (rn << 5) | rt); }
static inline void a64_ldp_w(struct A64* e, int rt, int rt2, int rn, int off) { a64(e, 0x29400000 | (((off / 4) & 0x7F) << 15) | (rt2 << 10) | (rn << 5) | rt); }
static inline void a64_stp_x(struct A64* e, int rt, int rt2, int rn, int off) { a64(e, 0xA9000000 | (((off / 8) & 0x7F) << 15) | (rt2 << 10) | (rn << 5) | rt); }
static inline void a64_ldp_x(struct A64* e, int rt, int rt2, int rn, int off) { a64(e, 0xA9400000 | (((off / 8) & 0x7F) << 15) | (rt2 << 10) | (rn << 5) | rt); }

// ---- Branches. Forward branches are emitted with offset 0 and patched with a64_patch().
static inline uint32_t* a64_bcond(struct A64* e, int cond) { uint32_t* at = e->p; a64(e, 0x54000000 | cond); return at; }
static inline uint32_t* a64_b(struct A64* e) { uint32_t* at = e->p; a64(e, 0x14000000); return at; }
static inline uint32_t* a64_adr(struct A64* e, int rd) { uint32_t* at = e->p; a64(e, 0x10000000 | rd); return at; }
static inline uint32_t* a64_bl(struct A64* e) { uint32_t* at = e->p; a64(e, 0x94000000); return at; }
static inline uint32_t* a64_cbz_w(struct A64* e, int rt) { uint32_t* at = e->p; a64(e, 0x34000000 | rt); return at; }
static inline uint32_t* a64_cbz_x(struct A64* e, int rt) { uint32_t* at = e->p; a64(e, 0xB4000000 | rt); return at; }
static inline uint32_t* a64_cbnz_x(struct A64* e, int rt) { uint32_t* at = e->p; a64(e, 0xB5000000 | rt); return at; }
static inline uint32_t* a64_cbnz_w(struct A64* e, int rt) { uint32_t* at = e->p; a64(e, 0x35000000 | rt); return at; }
static inline uint32_t* a64_tbz(struct A64* e, int rt, int bit) { uint32_t* at = e->p; a64(e, 0x36000000 | ((bit & 0x1F) << 19) | rt); return at; }
static inline uint32_t* a64_tbnz(struct A64* e, int rt, int bit) { uint32_t* at = e->p; a64(e, 0x37000000 | ((bit & 0x1F) << 19) | rt); return at; }
static inline void a64_blr(struct A64* e, int rn) { a64(e, 0xD63F0000 | (rn << 5)); }
// A call of a C function (its address in rn).
static inline void a64_call_c(struct A64* e, int rn) { a64_blr(e, rn); }
// A place a branch can be written into later (a64_link), a NOP until then.
static inline uint32_t* a64_link_site(struct A64* e) { uint32_t* at = e->p; a64(e, 0xD503201F); return at; }
// Whether the last instruction is BR rn.
static inline bool a64_ends_br(const struct A64* e, int rn) { return e->p[-1] == (0xD61F0000 | ((uint32_t) rn << 5)); }
static inline void a64_ret(struct A64* e) { a64(e, 0xD65F03C0); }
static inline void a64_br(struct A64* e, int rn) { a64(e, 0xD61F0000 | (rn << 5)); }
static inline void a64_ldr_x_ofs(struct A64* e, int rt, int rn, uint32_t off) { a64(e, 0xF9400000 | ((off >> 3) << 10) | (rn << 5) | rt); }

// Points the branch at `at` to `target`.
static inline void a64_patch(uint32_t* at, const uint32_t* target)
{
	if (!at) {
		return;
	}
	const int32_t off = (int32_t) (target - at);
	uint32_t ins = *at;
	if ((ins & 0x7C000000) == 0x14000000) {
		ins = (ins & 0xFC000000) | (off & 0x3FFFFFF);
	} else if ((ins & 0xFF000010) == 0x54000000 || (ins & 0x7E000000) == 0x34000000) {
		ins = (ins & 0xFF00001F) | ((off & 0x7FFFF) << 5);
	} else if ((ins & 0x7E000000) == 0x36000000) {
		ins = (ins & 0xFFF8001F) | ((off & 0x3FFF) << 5);
	} else if ((ins & 0x9F000000) == 0x10000000) {
		const int32_t b = off * 4;
		ins = (ins & 0x9F00001F) | ((b & 3) << 29) | (((b >> 2) & 0x7FFFF) << 5);
	}
	*at = ins;
}

// Executable memory for size bytes of code (NULL if there's none).
static inline a64ins* a64_code_alloc(size_t size)
{
	void* p = mmap(NULL, size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	return p == MAP_FAILED ? NULL : (a64ins*) p;
}

// A branch to target written at a link site.
static inline void a64_link(uint32_t* at, const void* target)
{
	*at = 0x14000000 | (uint32_t) (((const uint32_t*) target - at) & 0x03FFFFFF);
	__builtin___clear_cache((char*) at, (char*) (at + 1));
}

#endif
