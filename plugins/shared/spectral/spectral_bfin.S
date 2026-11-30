/*
 * The shared spectral kernel's passes in Blackfin assembly: the same arithmetic as spectral.c's C reference
 * (spec_k_*_c), bit for bit; tests/host/spectral (make sim) checks it in the GNU simulator. spectral.h has the
 * formats, spectral.c the algorithm (in-place radix-2, natural in / bit-reversed out, block floating point).
 *
 * int  spec_k_scan_asm(const int16_t *d, int32_t words, int h);    min(h, sign bits of 2 * words halves)
 * int  spec_k_fwd_asm(const SpecRect *r, int sc, int h);           forward (Cooley-Tukey) butterflies
 * int  spec_k_inv_asm(const SpecRect *r, int sc, int h);           inverse (Gentleman-Sande) butterflies
 * int  spec_k_fwd4_asm(const SpecRect *r, int sc, int h);          forward fused cells (two stages)
 * int  spec_k_inv4_asm(const SpecRect *r, int sc, int h);          inverse fused cells (two stages)
 * void spec_k_fpost_asm(const SpecPairs *r, int sc);               real-FFT post-processing
 * int  spec_k_ipre_asm(const SpecPairs *r, int sc, int h);         real-IFFT pre-processing
 *
 * A slot (one complex value) is one 32-bit word: re in the low half, im in the high half, so the dual MACs, the quad
 * 16-bit add / subtract and EXPADJ (V) take a whole value at a time. A radix-2 butterfly is five packets (two MACs for
 * the twiddle product, one quad add / subtract with the optional (ASR) halving, two EXPADJ for the block exponent)
 * with the two loads, the twiddle load and the two stores in the parallel slots; a fused cell (four butterflies, two
 * stages) is sixteen (four EXPADJ instead of eight); the scale codes that need a vector shift (normalising left, or
 * the extra right shift) add two packets a butterfly / four a cell. A bin pair is six (post) or seven (pre) packets,
 * plus two for a shifting scale code.
 *
 * Rounding: the twiddle products are Q15 with the MAC's unbiased rounding (ASTAT.RND_MOD cleared on entry, restored
 * on exit), as the C's sp_mulr (ties to even); (ASR) and >>> are arithmetic (floor), as the C's >>. Every saturating
 * option matches the C's sp_sat16.
 *
 * Reads run one item ahead: in the stages through circular I0 (and I1) over the buffer (SpecRect base, bytes), so the
 * read after a row's last item wraps inside it; the twiddle table has a pad entry for the twiddle read ahead; the
 * pair passes' read-ahead stays inside the octave's slots. Stores go through P0 / I3 (radix-2), I1 (cells) and P0 / P1
 * (pairs). No packet stores a register its own ALU op writes, and no packet stores and loads one register (the
 * simulator's and the hardware's orders differ there: docs/plugin-performance.md). L registers are 0 again on return.
 *
 * Copyright (C) 2026 coldsoldr. GPL-3.0-or-later with the OP-1 firmware permission.
 */

/* SpecRect offsets (spectral.h) */
#define R_A     0
#define R_TW    4
#define R_BOFF  8
#define R_NI    12
#define R_AI    16
#define R_TI    20
#define R_NO    24
#define R_AO    28
#define R_TO    32
#define R_BASE  36
#define R_BYTES 40
/* SpecPairs offsets */
#define P_PA    0
#define P_PB    4
#define P_TW    8
#define P_N     12

#define ENTER                                                              \
	LINK 0;                                                            \
	[--SP] = (R7:4, P5:3);                                             \
	[--SP] = LC0;                                                      \
	[--SP] = LT0;                                                      \
	[--SP] = LB0;                                                      \
	[--SP] = LC1;                                                      \
	[--SP] = LT1;                                                      \
	[--SP] = LB1;                                                      \
	R3 = ASTAT;                                                        \
	[--SP] = R3;                                                       \
	BITCLR (R3, 8);                 /* RND_MOD 0: unbiased rounding */ \
	ASTAT = R3;

#define LEAVE                                                              \
	R3 = [SP++];                                                       \
	ASTAT = R3;                                                        \
	LB1 = [SP++];                                                      \
	LT1 = [SP++];                                                      \
	LC1 = [SP++];                                                      \
	LB0 = [SP++];                                                      \
	LT0 = [SP++];                                                      \
	LC0 = [SP++];                                                      \
	(R7:4, P5:3) = [SP++];                                             \
	UNLINK;                                                            \
	RTS;

/* ---------------------------------------------------------------------------------------------------------------
 * The headroom scan: R6.L = EXPADJ over the words, one a cycle (the next word loads beside the EXPADJ).
 */
	.section .text.spec_k_scan_asm, "ax", @progbits
	.align 4
	.global _spec_k_scan_asm
	.type _spec_k_scan_asm, STT_FUNC
_spec_k_scan_asm:
	LINK 0;
	[--SP] = LC0;
	[--SP] = LT0;
	[--SP] = LB0;
	I0 = R0;
	CC = R1 <= 0;
	IF CC JUMP .Ls_done;
	R1 += -1;
	P0 = R1;
	R3 = [I0++];
	CC = R1 == 0;
	IF CC JUMP .Ls_last;
	LSETUP (.Ls_loop, .Ls_loop) LC0 = P0;
.Ls_loop:
	R2.L = EXPADJ (R3, R2.L) (V) || R3 = [I0++] || NOP;
.Ls_last:
	R2.L = EXPADJ (R3, R2.L) (V);
.Ls_done:
	R0 = R2.L (Z);
	LB0 = [SP++];
	LT0 = [SP++];
	LC0 = [SP++];
	UNLINK;
	RTS;
	.size _spec_k_scan_asm, .-_spec_k_scan_asm

/* ---------------------------------------------------------------------------------------------------------------
 * The stages. Registers in a row: I0 / I1 read a / b (circular over the buffer, step M0 = ai), I2 reads the twiddle
 * (M2 = ti), P0 / I3 write a / b (P4 = M3 = ai); R0 = a, R1 = b, R5 = w; R2 the product, R3 / R4 the outputs;
 * R6.L the running headroom, R7.L the vector shift of the shifting variants. P2 / P3: the row's a / twiddle start;
 * P5 -> the SpecRect; LC1 counts the rows, LC0 the butterflies.
 */
#define STAGE_SETUP                                                        \
	P5 = R0;                                                           \
	R6 = R2;                                                           \
	R7 = R1;                                                           \
	R0 = [P5 + R_BASE];                                                \
	B0 = R0;                                                           \
	B1 = R0;                                                           \
	R0 = [P5 + R_BYTES];                                               \
	L0 = R0;                                                           \
	L1 = R0;                                                           \
	R0 = [P5 + R_AI];                                                  \
	M0 = R0;                                                           \
	M3 = R0;                                                           \
	P4 = R0;                                                           \
	R0 = [P5 + R_TI];                                                  \
	M2 = R0;                                                           \
	P2 = [P5 + R_A];                                                   \
	P3 = [P5 + R_TW];

/* One row's start: the pointers, the first butterfly's loads, the inner loop's count (then the LSETUP). */
#define ROW_START                                                          \
	I0 = P2;                                                           \
	P0 = P2;                                                           \
	R0 = [P5 + R_BOFF];                                                \
	R1 = P2;                                                           \
	R0 = R0 + R1;                                                      \
	I1 = R0;                                                           \
	I3 = R0;                                                           \
	I2 = P3;                                                           \
	P1 = [P5 + R_NI];                                                  \
	MNOP || R0 = [I0 ++ M0] || R1 = [I1 ++ M0];                        \
	R5 = [I2 ++ M2];

#define ROW_END                                                            \
	P1 = [P5 + R_AO];                                                  \
	P2 = P2 + P1;                                                      \
	P1 = [P5 + R_TO];

#define STAGE_LEAVE                                                        \
	L0 = 0;                                                            \
	L1 = 0;                                                            \
	R0 = R6.L (Z);                                                     \
	LEAVE

/* The forward butterfly (t = w b; a slot <- a - t, b slot <- a + t), with the quad's option OPT ((S) or (ASR)) and
 * SHIFT 1 to shift a and b by R7.L first. */
#define FWD_ROWS(tag, OPT, SHIFT)                                          \
	P1 = [P5 + R_NO];                                                  \
	LSETUP (tag##_os, tag##_oe) LC1 = P1;                              \
tag##_os:                                                                  \
	ROW_START                                                          \
	LSETUP (tag##_is, tag##_ie) LC0 = P1;                              \
tag##_is:                                                                  \
	FWD_PRE_##SHIFT                                                    \
	A1 = R1.H * R5.L, A0 = R1.L * R5.L || NOP || NOP;                  \
	R2.H = (A1 += R1.L * R5.H), R2.L = (A0 -= R1.H * R5.H) || NOP || NOP; \
	FWD_PRE2_##SHIFT                                                   \
	R3 = R0 +|+ R2, R4 = R0 -|- R2 OPT || R5 = [I2 ++ M2] || R1 = [I1 ++ M0]; \
	R6.L = EXPADJ (R3, R6.L) (V) || [I3 ++ M3] = R3 || R0 = [I0 ++ M0]; \
tag##_ie:                                                                  \
	R6.L = EXPADJ (R4, R6.L) (V) || [P0 ++ P4] = R4 || NOP;            \
	ROW_END                                                            \
tag##_oe:                                                                  \
	P3 = P3 + P1;

#define FWD_PRE_0
#define FWD_PRE2_0
#define FWD_PRE_1 R1 = ASHIFT R1 BY R7.L (V);
#define FWD_PRE2_1 R0 = ASHIFT R0 BY R7.L (V);

	.section .text.spec_k_fwd_asm, "ax", @progbits
	.align 4
	.global _spec_k_fwd_asm
	.type _spec_k_fwd_asm, STT_FUNC
_spec_k_fwd_asm:
	ENTER
	STAGE_SETUP
	CC = R7 == 0;
	IF CC JUMP .Lf_plain;
	R0 = -1;
	CC = R7 == R0;
	IF CC JUMP .Lf_asr;
	CC = R7 < R0;
	IF CC JUMP .Lf_pre_asr;
	FWD_ROWS(.Lf_pl, (S), 1)        /* sc > 0: a, b << sc, then plain */
	STAGE_LEAVE
.Lf_pre_asr:                            /* sc == -2: a, b >> 1, then (ASR) */
	R7 = -1;
	FWD_ROWS(.Lf_pa, (ASR), 1)
	STAGE_LEAVE
.Lf_plain:
	FWD_ROWS(.Lf_p, (S), 0)
	STAGE_LEAVE
.Lf_asr:
	FWD_ROWS(.Lf_a, (ASR), 0)
	STAGE_LEAVE
	.size _spec_k_fwd_asm, .-_spec_k_fwd_asm

/* The inverse butterfly (s = b + a, u = b - a, with OPT; a slot <- s, b slot <- conj(w) u), PRE 1 to shift a and b
 * by R7.L first, POST 1 to shift s and u right once more. */
#define INV_ROWS(tag, OPT, PRE, POST)                                      \
	P1 = [P5 + R_NO];                                                  \
	LSETUP (tag##_os, tag##_oe) LC1 = P1;                              \
tag##_os:                                                                  \
	ROW_START                                                          \
	LSETUP (tag##_is, tag##_ie) LC0 = P1;                              \
tag##_is:                                                                  \
	INV_PRE_##PRE                                                      \
	R3 = R1 +|+ R0, R4 = R1 -|- R0 OPT || NOP || NOP;                  \
	INV_POST_##POST                                                    \
	A1 = R4.H * R5.L, A0 = R4.L * R5.L || R1 = [I1 ++ M0] || R0 = [I0 ++ M0]; \
	R2.H = (A1 -= R4.L * R5.H), R2.L = (A0 += R4.H * R5.H) || NOP || NOP; \
	R6.L = EXPADJ (R3, R6.L) (V) || [P0 ++ P4] = R3 || R5 = [I2 ++ M2]; \
tag##_ie:                                                                  \
	R6.L = EXPADJ (R2, R6.L) (V) || [I3 ++ M3] = R2 || NOP;            \
	ROW_END                                                            \
tag##_oe:                                                                  \
	P3 = P3 + P1;

#define INV_PRE_0
#define INV_PRE_1                                                          \
	R0 = ASHIFT R0 BY R7.L (V);                                        \
	R1 = ASHIFT R1 BY R7.L (V);
#define INV_POST_0
#define INV_POST_1                                                         \
	R3 = R3 >>> 1 (V);                                                 \
	R4 = R4 >>> 1 (V);

	.section .text.spec_k_inv_asm, "ax", @progbits
	.align 4
	.global _spec_k_inv_asm
	.type _spec_k_inv_asm, STT_FUNC
_spec_k_inv_asm:
	ENTER
	STAGE_SETUP
	CC = R7 == 0;
	IF CC JUMP .Li_plain;
	R0 = -1;
	CC = R7 == R0;
	IF CC JUMP .Li_asr;
	CC = R7 < R0;
	IF CC JUMP .Li_asr2;
	INV_ROWS(.Li_pl, (S), 1, 0)     /* sc > 0: a, b << sc, then plain */
	STAGE_LEAVE
.Li_asr2:                               /* sc == -2: (ASR), then >>> 1 */
	INV_ROWS(.Li_a2, (ASR), 0, 1)
	STAGE_LEAVE
.Li_plain:
	INV_ROWS(.Li_p, (S), 0, 0)
	STAGE_LEAVE
.Li_asr:
	INV_ROWS(.Li_a, (ASR), 0, 0)
	STAGE_LEAVE
	.size _spec_k_inv_asm, .-_spec_k_inv_asm

/* ---------------------------------------------------------------------------------------------------------------
 * The fused stages: a cell is four slots x0 .. x3 (q = boff bytes apart) through two stages, in R0 .. R3, sixteen
 * packets for four butterflies (one EXPADJ per output instead of per stage). I0 reads the slots in order (M0 = q
 * three times, then M1 = ai - 3q to the next cell; circular over the buffer, one cell ahead), I1 writes them in the
 * same order, I2 reads z_g (M2 = ti), I3 the pair z_2g, z_2g+1 ([I3++], then M3 = 2 ti - 4). R5 / R4 the twiddles,
 * R6.L the vector shift of the shifting variants, R7.L the running headroom. P2 / P3 / P4: the row's slot, z_g and
 * pair starts; P5 -> the SpecRect.
 */
#define R_TW2   44

#define CELL_SETUP                                                         \
	P5 = R0;                                                           \
	R7 = R2;                                                           \
	R6 = R1;                                                           \
	R0 = [P5 + R_BASE];                                                \
	B0 = R0;                                                           \
	R0 = [P5 + R_BYTES];                                               \
	L0 = R0;                                                           \
	R3 = [P5 + R_BOFF];                                                \
	M0 = R3;                                                           \
	R0 = [P5 + R_AI];                                                  \
	R0 = R0 - R3;                                                      \
	R0 = R0 - R3;                                                      \
	R0 = R0 - R3;                                                      \
	M1 = R0;                                                           \
	R0 = [P5 + R_TI];                                                  \
	M2 = R0;                                                           \
	R0 = R0 + R0;                                                      \
	R0 += -4;                                                          \
	M3 = R0;                                                           \
	P2 = [P5 + R_A];                                                   \
	P3 = [P5 + R_TW];                                                  \
	P4 = [P5 + R_TW2];

#define CELL_ROW_END                                                       \
	P1 = [P5 + R_AO];                                                  \
	P2 = P2 + P1;                                                      \
	P1 = [P5 + R_TO];                                                  \
	P3 = P3 + P1;

#define CELL_LEAVE                                                         \
	L0 = 0;                                                            \
	R0 = R7.L (Z);                                                     \
	LEAVE

#define CELL_STORE                                                         \
	R7.L = EXPADJ (R0, R7.L) (V) || [I1 ++ M0] = R0 || NOP;            \
	R7.L = EXPADJ (R1, R7.L) (V) || [I1 ++ M0] = R1 || R0 = [I0 ++ M0]; \
	R7.L = EXPADJ (R2, R7.L) (V) || [I1 ++ M0] = R2 || R1 = [I0 ++ M0];

/* forward: stage s ((x0, x2), (x1, x3) with z_g; quad option OPT, SHIFT 1 to shift the inputs by R6.L first), then
 * stage s + 1 ((x0, x1) with z_2g, (x2, x3) with z_2g+1; (ASR)). The a slot gets a - t, the b slot a + t. */
#define FWD4_ROWS(tag, OPT, SHIFT)                                         \
	P1 = [P5 + R_NO];                                                  \
	LSETUP (tag##_os, tag##_oe) LC1 = P1;                              \
tag##_os:                                                                  \
	I0 = P2;                                                           \
	I1 = P2;                                                           \
	I2 = P3;                                                           \
	I3 = P4;                                                           \
	P1 = [P5 + R_NI];                                                  \
	MNOP || R0 = [I0 ++ M0] || R5 = [I2 ++ M2];                        \
	R1 = [I0 ++ M0];                                                   \
	R2 = [I0 ++ M0];                                                   \
	LSETUP (tag##_is, tag##_ie) LC0 = P1;                              \
tag##_is:                                                                  \
	CSH_##SHIFT(R2)                                                    \
	A1 = R2.H * R5.L, A0 = R2.L * R5.L || R3 = [I0 ++ M1] || NOP;      \
	R2.H = (A1 += R2.L * R5.H), R2.L = (A0 -= R2.H * R5.H);            \
	CSH_##SHIFT(R0)                                                    \
	R2 = R0 +|+ R2, R0 = R0 -|- R2 OPT;                                \
	CSH_##SHIFT(R3)                                                    \
	A1 = R3.H * R5.L, A0 = R3.L * R5.L;                                \
	R3.H = (A1 += R3.L * R5.H), R3.L = (A0 -= R3.H * R5.H);            \
	CSH_##SHIFT(R1)                                                    \
	R3 = R1 +|+ R3, R1 = R1 -|- R3 OPT || R5 = [I3++] || NOP;          \
	A1 = R1.H * R5.L, A0 = R1.L * R5.L || R4 = [I3 ++ M3] || NOP;      \
	R1.H = (A1 += R1.L * R5.H), R1.L = (A0 -= R1.H * R5.H);            \
	R1 = R0 +|+ R1, R0 = R0 -|- R1 (ASR);                              \
	A1 = R3.H * R4.L, A0 = R3.L * R4.L || R5 = [I2 ++ M2] || NOP;      \
	R3.H = (A1 += R3.L * R4.H), R3.L = (A0 -= R3.H * R4.H);            \
	R3 = R2 +|+ R3, R2 = R2 -|- R3 (ASR);                              \
	CELL_STORE                                                         \
tag##_ie:                                                                  \
	R7.L = EXPADJ (R3, R7.L) (V) || [I1 ++ M1] = R3 || R2 = [I0 ++ M0]; \
	CELL_ROW_END                                                       \
tag##_oe:                                                                  \
	P4 = P4 + (P1 << 1);

#define CSH_0(R)
#define CSH_1(R) R = ASHIFT R BY R6.L (V);

	.section .text.spec_k_fwd4_asm, "ax", @progbits
	.align 4
	.global _spec_k_fwd4_asm
	.type _spec_k_fwd4_asm, STT_FUNC
_spec_k_fwd4_asm:
	ENTER
	CELL_SETUP
	CC = R6 == 0;
	IF CC JUMP .Lf4_plain;
	R0 = -1;
	CC = R6 == R0;
	IF CC JUMP .Lf4_asr;
	CC = R6 < R0;
	IF CC JUMP .Lf4_pre_asr;
	FWD4_ROWS(.Lf4_pl, (S), 1)      /* sc > 0: inputs << sc, then plain */
	CELL_LEAVE
.Lf4_pre_asr:                           /* sc == -2: inputs >> 1, then (ASR) */
	R6 = -1;
	FWD4_ROWS(.Lf4_pa, (ASR), 1)
	CELL_LEAVE
.Lf4_plain:
	FWD4_ROWS(.Lf4_p, (S), 0)
	CELL_LEAVE
.Lf4_asr:
	FWD4_ROWS(.Lf4_a, (ASR), 0)
	CELL_LEAVE
	.size _spec_k_fwd4_asm, .-_spec_k_fwd4_asm

/* inverse: stage s + 1 ((x0, x1) with z_2g, (x2, x3) with z_2g+1; OPT, PRE 1 to shift the inputs by R6.L first, POST
 * 1 to halve s and u once more), then stage s ((x0, x2), (x1, x3) with z_g; (ASR)). a <- b + a, b <- conj(w) (b - a). */
#define INV4_ROWS(tag, OPT, PRE, POST)                                     \
	P1 = [P5 + R_NO];                                                  \
	LSETUP (tag##_os, tag##_oe) LC1 = P1;                              \
tag##_os:                                                                  \
	I0 = P2;                                                           \
	I1 = P2;                                                           \
	I2 = P3;                                                           \
	I3 = P4;                                                           \
	P1 = [P5 + R_NI];                                                  \
	MNOP || R0 = [I0 ++ M0] || R5 = [I3++];                            \
	R1 = [I0 ++ M0];                                                   \
	R2 = [I0 ++ M0];                                                   \
	LSETUP (tag##_is, tag##_ie) LC0 = P1;                              \
tag##_is:                                                                  \
	CSH_##PRE(R0)                                                      \
	CSH_##PRE(R1)                                                      \
	R0 = R1 +|+ R0, R1 = R1 -|- R0 OPT || R3 = [I0 ++ M1] || NOP;      \
	CPOST_##POST(R0)                                                   \
	CPOST_##POST(R1)                                                   \
	A1 = R1.H * R5.L, A0 = R1.L * R5.L || R4 = [I3 ++ M3] || NOP;      \
	R1.H = (A1 -= R1.L * R5.H), R1.L = (A0 += R1.H * R5.H);            \
	CSH_##PRE(R2)                                                      \
	CSH_##PRE(R3)                                                      \
	R2 = R3 +|+ R2, R3 = R3 -|- R2 OPT || R5 = [I2 ++ M2] || NOP;      \
	CPOST_##POST(R2)                                                   \
	CPOST_##POST(R3)                                                   \
	A1 = R3.H * R4.L, A0 = R3.L * R4.L;                                \
	R3.H = (A1 -= R3.L * R4.H), R3.L = (A0 += R3.H * R4.H);            \
	R0 = R2 +|+ R0, R2 = R2 -|- R0 (ASR);                              \
	A1 = R2.H * R5.L, A0 = R2.L * R5.L;                                \
	R2.H = (A1 -= R2.L * R5.H), R2.L = (A0 += R2.H * R5.H);            \
	R1 = R3 +|+ R1, R3 = R3 -|- R1 (ASR);                              \
	A1 = R3.H * R5.L, A0 = R3.L * R5.L;                                \
	R3.H = (A1 -= R3.L * R5.H), R3.L = (A0 += R3.H * R5.H);            \
	R7.L = EXPADJ (R0, R7.L) (V) || [I1 ++ M0] = R0 || R5 = [I3++];    \
	R7.L = EXPADJ (R1, R7.L) (V) || [I1 ++ M0] = R1 || R0 = [I0 ++ M0]; \
	R7.L = EXPADJ (R2, R7.L) (V) || [I1 ++ M0] = R2 || R1 = [I0 ++ M0]; \
tag##_ie:                                                                  \
	R7.L = EXPADJ (R3, R7.L) (V) || [I1 ++ M1] = R3 || R2 = [I0 ++ M0]; \
	CELL_ROW_END                                                       \
tag##_oe:                                                                  \
	P4 = P4 + (P1 << 1);

#define CPOST_0(R)
#define CPOST_1(R) R = R >>> 1 (V);

	.section .text.spec_k_inv4_asm, "ax", @progbits
	.align 4
	.global _spec_k_inv4_asm
	.type _spec_k_inv4_asm, STT_FUNC
_spec_k_inv4_asm:
	ENTER
	CELL_SETUP
	CC = R6 == 0;
	IF CC JUMP .Li4_plain;
	R0 = -1;
	CC = R6 == R0;
	IF CC JUMP .Li4_asr;
	CC = R6 < R0;
	IF CC JUMP .Li4_asr2;
	INV4_ROWS(.Li4_pl, (S), 1, 0)   /* sc > 0: inputs << sc, then plain */
	CELL_LEAVE
.Li4_asr2:                              /* sc == -2: (ASR), then >>> 1 */
	INV4_ROWS(.Li4_a2, (ASR), 0, 1)
	CELL_LEAVE
.Li4_plain:
	INV4_ROWS(.Li4_p, (S), 0, 0)
	CELL_LEAVE
.Li4_asr:
	INV4_ROWS(.Li4_a, (ASR), 0, 0)
	CELL_LEAVE
	.size _spec_k_inv4_asm, .-_spec_k_inv4_asm

/* ---------------------------------------------------------------------------------------------------------------
 * The bin pairs. I0 reads pa (ascending), I1 reads pb (descending), I2 the twiddle; P0 / P1 write pa / pb. R0 = A,
 * R1 = B, R5 = w; R3 = E, R4 = D (O); R2 = the product; R7.L the vector shift (R7.H = 0: the zero for the conjugate
 * in ipre), R6.L the headroom (ipre) or 0 (fpost: the zero). P2 counts.
 * The shift variants: PRE 1 shifts A and B by R7.L (sc > 0), POST 1 shifts E and D by R7.L (sc < 0).
 */
#define PAIRS_SETUP                                                        \
	P5 = R0;                                                           \
	R7 = R1;                                                           \
	R7.H = 0;                                                          \
	P0 = [P5 + P_PA];                                                  \
	P1 = [P5 + P_PB];                                                  \
	I0 = P0;                                                           \
	I1 = P1;                                                           \
	R0 = [P5 + P_TW];                                                  \
	I2 = R0;                                                           \
	P2 = [P5 + P_N];                                                   \
	MNOP || R0 = [I0++] || R1 = [I1--];                                \
	R5 = [I2++];

#define PAIRS_PRE_0
#define PAIRS_PRE_1                                                        \
	R0 = ASHIFT R0 BY R7.L (V);                                        \
	R1 = ASHIFT R1 BY R7.L (V);
#define PAIRS_POST_0
#define PAIRS_POST_1                                                       \
	R3 = ASHIFT R3 BY R7.L (V);                                        \
	R4 = ASHIFT R4 BY R7.L (V);

/* forward: P = w D (hi re, lo im); X[k] = E +|- P, conj X[M-k] = E -|+ P */
#define FPOST_LOOP(tag, PRE, POST)                                         \
	LSETUP (tag##_s, tag##_e) LC0 = P2;                                \
tag##_s:                                                                   \
	PAIRS_PRE_##PRE                                                    \
	R4 = R0 +|- R1, R3 = R0 -|+ R1 (ASR) || NOP || NOP;                \
	PAIRS_POST_##POST                                                  \
	A1 = R4.L * R5.L, A0 = R4.H * R5.L || R0 = [I0++] || R1 = [I1--];  \
	R2.H = (A1 -= R4.H * R5.H), R2.L = (A0 += R4.L * R5.H) || NOP || NOP; \
	R4 = R3 +|- R2, R3 = R3 -|+ R2 (S) || R5 = [I2++] || NOP;          \
	R3.H = R6.L - R3.H (S) || [P0++] = R4 || NOP;                      \
tag##_e:                                                                   \
	[P1--] = R3;

	.section .text.spec_k_fpost_asm, "ax", @progbits
	.align 4
	.global _spec_k_fpost_asm
	.type _spec_k_fpost_asm, STT_FUNC
_spec_k_fpost_asm:
	ENTER
	R6 = 0;
	CC = R1 == 0;
	IF CC JUMP .Lp_plain_s;
	CC = R1 < 0;
	IF CC JUMP .Lp_post_s;
	PAIRS_SETUP
	FPOST_LOOP(.Lp_pre, 1, 0)
	LEAVE
.Lp_post_s:
	PAIRS_SETUP
	FPOST_LOOP(.Lp_po, 0, 1)
	LEAVE
.Lp_plain_s:
	PAIRS_SETUP
	FPOST_LOOP(.Lp_pl, 0, 0)
	LEAVE
	.size _spec_k_fpost_asm, .-_spec_k_fpost_asm

/* inverse: P = (wi + i wr) O (hi im, lo re); Z[k] = E -|- P, conj Z[M-k] = E +|+ P */
#define IPRE_LOOP(tag, PRE, POST)                                          \
	LSETUP (tag##_s, tag##_e) LC0 = P2;                                \
tag##_s:                                                                   \
	PAIRS_PRE_##PRE                                                    \
	R4 = R0 +|- R1, R3 = R0 -|+ R1 (ASR) || NOP || NOP;                \
	PAIRS_POST_##POST                                                  \
	A1 = R4.H * R5.H, A0 = R4.L * R5.H || R0 = [I0++] || R1 = [I1--];  \
	R2.H = (A1 += R4.L * R5.L), R2.L = (A0 -= R4.H * R5.L) || NOP || NOP; \
	R4 = R3 +|+ R2, R3 = R3 -|- R2 (S) || R5 = [I2++] || NOP;          \
	R4.H = R7.H - R4.H (S);                                            \
	R6.L = EXPADJ (R3, R6.L) (V) || [P0++] = R3 || NOP;                \
tag##_e:                                                                   \
	R6.L = EXPADJ (R4, R6.L) (V) || [P1--] = R4 || NOP;

	.section .text.spec_k_ipre_asm, "ax", @progbits
	.align 4
	.global _spec_k_ipre_asm
	.type _spec_k_ipre_asm, STT_FUNC
_spec_k_ipre_asm:
	ENTER
	R6 = R2;
	CC = R1 == 0;
	IF CC JUMP .Lq_plain_s;
	CC = R1 < 0;
	IF CC JUMP .Lq_post_s;
	PAIRS_SETUP
	IPRE_LOOP(.Lq_pre, 1, 0)
	R0 = R6.L (Z);
	LEAVE
.Lq_post_s:
	PAIRS_SETUP
	IPRE_LOOP(.Lq_po, 0, 1)
	R0 = R6.L (Z);
	LEAVE
.Lq_plain_s:
	PAIRS_SETUP
	IPRE_LOOP(.Lq_pl, 0, 0)
	R0 = R6.L (Z);
	LEAVE
	.size _spec_k_ipre_asm, .-_spec_k_ipre_asm
