/*
 * abyss's Blackfin kernels (abyss.cc has the C each one replaces, the definition of its bits: the host build runs the
 * C, and tests/host/abyss sim checks the two builds give the same output, bit for bit): the per-bin passes that read
 * or write in the spectrum's bit-reversed slot order (abyss_in_asm, abyss_synth_asm) and the tail update
 * (abyss_tail_asm). Each is called over a run of bins (a band, or up to 1024 slots); the pass code in abyss.cc keeps
 * the slicing. Simulator cycles a bin, N = 2048, the whole pass: input 22, tail 12, synthesis 9 (the C at -O2: 31, 18,
 * 25). Only plain packet combinations (a P-based load with an I-based load or NOP, an I-based store with NOP):
 * tools/asm_lint.py clean.
 *
 * void abyss_synth_asm(const int16_t *en, const uint16_t *rev, uint32_t *yl, uint32_t *yr,
 *                      const uint32_t *phl, const uint32_t *phr, int32_t stepl, int32_t stepr,
 *                      const uint32_t *ph, int32_t n);
 *   The synthesis pass (abyss.cc SynthRun): for i < n, v = en[rev[i]] (0 .. 16383), yl[i] = v x phl's word, yr[i] =
 *   v x phr's word, each half (v x the Q15 cos / sin) >> 15 floored (T); phl and phr step stepl / stepr bytes a slot
 *   through the 1024-word codebook ph (circular). n >= 1; rev[n] is read (the buffer has a pad).
 *
 * Registers: P0 = en, P1 -> rev, P2 the bin's address, I0 / I1 -> yl / yr, I2 / I3 circular over ph (M2 / M3 the
 * steps), R0 the next bin, R1 v twice, R3 / R5 the phases, then the slots.
 *
 * Copyright (C) 2026 coldsoldr. GPL-3.0-or-later with the OP-1 firmware permission.
 */

#define PROLOGUE                                                           \
	LINK 0;                                                            \
	[--SP] = (R7:4, P5:3);                                             \
	[--SP] = LC0;                                                      \
	[--SP] = LT0;                                                      \
	[--SP] = LB0;

#define EPILOGUE                                                           \
	LB0 = [SP++];                                                      \
	LT0 = [SP++];                                                      \
	LC0 = [SP++];                                                      \
	(R7:4, P5:3) = [SP++];                                             \
	UNLINK;                                                            \
	RTS;

	.section .text._abyss_synth_asm, "ax", @progbits
	.align 4
	.global _abyss_synth_asm
	.type _abyss_synth_asm, STT_FUNC
_abyss_synth_asm:
	PROLOGUE
	P0 = R0;                        /* en */
	P1 = R1;                        /* rev */
	I0 = R2;                        /* yl */
	R0 = [FP + 20];
	I1 = R0;                        /* yr */
	R0 = [FP + 40];
	B2 = R0;                        /* the codebook, circular */
	B3 = R0;
	R0 = 4096 (X);
	L2 = R0;
	L3 = R0;
	R0 = [FP + 24];
	I2 = R0;                        /* phl */
	R0 = [FP + 28];
	I3 = R0;                        /* phr */
	R0 = [FP + 32];
	M2 = R0;                        /* stepl, bytes */
	R0 = [FP + 36];
	M3 = R0;                        /* stepr, bytes */
	P5 = [FP + 44];                 /* n */
	R0 = W[P1++] (Z);               /* the first bin */
	LSETUP (.Ls_start, .Ls_end) LC0 = P5;
.Ls_start:
	P2 = R0;
	P2 = P0 + (P2 << 1);
	R0 = W[P1++] (Z);               /* the next slot's bin */
	MNOP || R1 = W[P2] (Z) || R3 = [I2 ++ M2];
	R1 = PACK(R1.L, R1.L) || R5 = [I3 ++ M3] || NOP;
	R3.L = R1.L * R3.L, R3.H = R1.H * R3.H (T);
	R5.L = R1.L * R5.L, R5.H = R1.H * R5.H (T) || [I0++] = R3 || NOP;
.Ls_end:
	[I1++] = R5;
	L2 = 0;
	L3 = 0;
	EPILOGUE
	.size _abyss_synth_asm, .-_abyss_synth_asm

/*
 * void abyss_in_asm(const uint16_t *rev, const uint32_t *x, int16_t *en, int32_t n, int32_t c, int32_t rni,
 *                   int32_t shi);
 *   The input pass over one band's bins (abyss.cc InRun): for i < n, the spectrum's word at slot rev[i], |re| and
 *   |im| (saturated), m = max(mx, mx - mx / 8 + mn / 2) / 2, en[i] = (m x c + rni) >> shi. n >= 1; rev[n] and
 *   rev[n + 1] are read (the slots run two ahead).
 * Registers: I1 -> rev (halfwords into R0.L; R0.H stays 0), P0 = x, P2 the slot's address, I0 -> en, R7 = c,
 * R6 = rni, R5 = -shi.
 */
	.section .text._abyss_in_asm, "ax", @progbits
	.align 4
	.global _abyss_in_asm
	.type _abyss_in_asm, STT_FUNC
_abyss_in_asm:
	PROLOGUE
	I1 = R0;                        /* rev */
	P0 = R1;                        /* x */
	I0 = R2;                        /* en */
	P5 = [FP + 20];                 /* n */
	R7 = [FP + 24];                 /* c */
	R6 = [FP + 28];                 /* rni */
	R5 = [FP + 32];
	R5 = -R5;                       /* the right shift, as ASHIFT's negative count */
	R0 = 0;
	R0.L = W[I1++];                 /* the first slot */
	P2 = R0;
	P2 = P0 + (P2 << 2);            /* its word's address */
	R0.L = W[I1++];                 /* the second slot */
	LSETUP (.Li_start, .Li_end) LC0 = P5;
.Li_start:
	A0 = R6 || R1 = [P2] || NOP;    /* the rounding; this bin's word */
	P2 = R0;                        /* the next bin's slot (its address is ready four packets on) */
	R1 = ABS R1 (V);
	R2 = R1 >> 16;                  /* |im| */
	R1 = R1.L (Z);                  /* |re| */
	R3 = MAX(R1, R2);               /* mx */
	P2 = P0 + (P2 << 2);
	R1 = MIN(R1, R2) || R0.L = W[I1++] || NOP;   /* mn; the slot after next (rev is read two ahead) */
	R2 = R3 >>> 3;
	R2 = R3 - R2;
	R1 >>>= 1;
	R2 = R2 + R1;                   /* mx - mx / 8 + mn / 2 */
	R2 = MAX(R2, R3);
	R2 >>>= 1;                      /* |X| / 2 */
	R2 = (A0 += R2.L * R7.L) (IS);
	R2 = ASHIFT R2 BY R5.L;
.Li_end:
	W[I0++] = R2.L;
	EPILOGUE
	.size _abyss_in_asm, .-_abyss_in_asm

/*
 * int32_t abyss_tail_asm(const int16_t *eo, const int16_t *sh, int16_t *en, int32_t n, int32_t g12, int32_t rnt,
 *                        int32_t sht, int32_t bmax);
 *   The tail pass over one band's bins (abyss.cc TailRun): for i < n, v = ((eo[i] x g1 + sh[i] x g2 + rnt) >> sht)
 *   + en[i], at most 16383, into en[i]; returns max(bmax, every v). g12 = g1 | g2 << 16 (g2 = 0 without shimmer).
 *   The sum is under 2^31 (eo, sh <= 16383, g1 + g2 <= 32767, rnt <= 2^30): exact in A0. n >= 1.
 * Registers: I0 -> eo, I1 -> sh, P1 -> en (the input terms), I3 -> en (the results), R7 = g12, R6 = rnt,
 * R5 = -sht, R4 = 16383, R3 = the running max.
 */
	.section .text._abyss_tail_asm, "ax", @progbits
	.align 4
	.global _abyss_tail_asm
	.type _abyss_tail_asm, STT_FUNC
_abyss_tail_asm:
	PROLOGUE
	I0 = R0;                        /* eo */
	I1 = R1;                        /* sh */
	P1 = R2;                        /* en, read */
	I3 = R2;                        /* en, written */
	P5 = [FP + 20];                 /* n */
	R7 = [FP + 24];                 /* g1 | g2 << 16 */
	R6 = [FP + 28];                 /* rnt */
	R5 = [FP + 32];
	R5 = -R5;                       /* the right shift, as ASHIFT's negative count */
	R3 = [FP + 36];                 /* bmax */
	R4 = 16383 (X);
	LSETUP (.Lt_start, .Lt_end) LC0 = P5;
.Lt_start:
	A0 = R6 || R0.L = W[I0++] || R1.L = W[I1++];
	A0 += R0.L * R7.L (IS) || R2 = W[P1++] (X) || NOP;
	R0 = (A0 += R1.L * R7.H) (IS);
	R0 = ASHIFT R0 BY R5.L;
	R0 = R0 + R2;
	R0 = MIN(R0, R4);
.Lt_end:
	R3 = MAX(R3, R0) || W[I3++] = R0.L || NOP;
	R0 = R3;
	EPILOGUE
	.size _abyss_tail_asm, .-_abyss_tail_asm
