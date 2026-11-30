/*
 * abyss's Blackfin kernels (abyss.cc has the C each one replaces, the definition of its bits: the host build runs the
 * C, and tests/host/abyss sim checks the two builds give the same output, bit for bit): the per-bin passes that read
 * or write in the spectrum's bit-reversed slot order (abyss_in_run_asm, abyss_synth_asm), the tail update
 * (abyss_tail_run_asm), the shimmer, the windows (abyss_frame_asm, abyss_ola_asm), the input's mono sum and the output
 * mix. Each is called over a run of bins or samples; the pass code in abyss.cc keeps the slicing. Only plain packet
 * combinations (a P-based load with an I-based load or NOP, an I-based store with NOP): tools/asm_lint.py clean.
 *
 * void abyss_synth_asm(const int16_t *en, const uint16_t *rev, uint32_t *y, const uint32_t *ph0, int32_t step,
 *                      const uint32_t *ph, int32_t n);
 *   The synthesis pass (abyss.cc SynthRun, 0.3: one side): for i < n, v = en[rev[i]] (0 .. 16383), y[i] = v x the
 *   phase word, each half (v x the Q15 cos / sin) >> 15 floored (T); the phase walks from ph0 by `step` bytes a slot
 *   through the 1024-word codebook ph (circular). n >= 1; rev[n] and rev[n + 1] are read (the buffer has two pads).
 *
 * Registers: P0 = en, P1 -> rev, P2 the bin's address, I0 -> y, I2 circular over ph (M2 the step), R0 the next bin,
 * R1 v twice, R3 the phase, then the slot.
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
	I0 = R2;                        /* y */
	R0 = [FP + 28];
	B2 = R0;                        /* the codebook, circular */
	R0 = 4096 (X);
	L2 = R0;
	R0 = [FP + 20];
	I2 = R0;                        /* the first phase */
	R0 = [FP + 24];
	M2 = R0;                        /* the step, bytes */
	P5 = [FP + 32];                 /* n */
	R0 = W[P1++] (Z);               /* the first bin */
	P2 = R0;
	P2 = P0 + (P2 << 1);            /* its address */
	R0 = W[P1++] (Z);               /* the second bin */
	LSETUP (.Ls_start, .Ls_end) LC0 = P5;
.Ls_start:
	MNOP || R1 = W[P2] (Z) || R3 = [I2 ++ M2];
	P2 = R0;                        /* the next bin (its address is ready three packets on) */
	R1 = PACK(R1.L, R1.L) || R0 = W[P1++] (Z) || NOP;   /* the bin after next (rev is read two ahead) */
	R3.L = R1.L * R3.L, R3.H = R1.H * R3.H (T);
	P2 = P0 + (P2 << 1);
.Ls_end:
	[I0++] = R3;
	L2 = 0;
	EPILOGUE
	.size _abyss_synth_asm, .-_abyss_synth_asm

/*
 * void abyss_mix_asm(int32_t *l, int32_t *r, const int16_t *wl, const int16_t *wr, int32_t gains, int32_t n);
 *   The output mix (abyss.cc render, 0.3): for i < n, l[i] = sat32(4 x ((l[i] >> 16) x fo + wl[i] x fi)), the same
 *   for r; gains = fo | fi << 16 (Q14, each at most 16384). Both sides in the dual MAC: the dry high halves packed in
 *   R3, the wet in R2; A0 / A1 extracted x 2 saturated (ISS2), then once more x 2 saturated.
 * Registers: P0 / P1 -> l / r (read, then written), I0 / I1 -> wl / wr, R7 = gains.
 */
	.section .text._abyss_mix_asm, "ax", @progbits
	.align 4
	.global _abyss_mix_asm
	.type _abyss_mix_asm, STT_FUNC
_abyss_mix_asm:
	PROLOGUE
	P0 = R0;                        /* l */
	P1 = R1;                        /* r */
	I0 = R2;                        /* wl */
	R0 = [FP + 20];
	I1 = R0;                        /* wr */
	R7 = [FP + 24];                 /* fo | fi << 16 */
	P5 = [FP + 28];                 /* n */
	LSETUP (.Lm_start, .Lm_end) LC0 = P5;
.Lm_start:
	MNOP || R0 = [P0] || R2.L = W[I0++];
	MNOP || R1 = [P1] || R2.H = W[I1++];
	R3 = PACK(R1.H, R0.H);          /* the dry: l high in R3.L, r high in R3.H */
	A0 = R3.L * R7.L, A1 = R3.H * R7.L (IS);
	A0 += R2.L * R7.H, A1 += R2.H * R7.H (IS);
	R5 = A1, R4 = A0 (ISS2);
	R4 = R4 << 1 (S);
	R5 = R5 << 1 (S) || [P0++] = R4 || NOP;
.Lm_end:
	[P1++] = R5;
	EPILOGUE
	.size _abyss_mix_asm, .-_abyss_mix_asm

/*
 * void abyss_ola_asm(int16_t *ol, int16_t *orr, const int16_t *xl, const int16_t *xr, const int16_t *wv,
 *                    int32_t wstep, int32_t shl, int32_t n);
 *   The overlap-add over one stretch (abyss.cc Ola, 0.3): for i < n, w = the window at wv (stepping wstep bytes: 2 up
 *   the window, -2 down it), ol[i] = sat16(ol[i] + hi16(sat32(xl[i] x w << shl))), the same for orr from xr (shl
 *   negative: an arithmetic right shift). Both sides in the dual MAC: the frame samples packed in R0.
 * Registers: P0 / P1 -> ol / orr (read, then written), I0 / I1 -> xl / xr, P2 -> the window (P3 its step), R7 = shl,
 * P5 = 2 (the high half store post-increment).
 */
	.section .text._abyss_ola_asm, "ax", @progbits
	.align 4
	.global _abyss_ola_asm
	.type _abyss_ola_asm, STT_FUNC
_abyss_ola_asm:
	PROLOGUE
	P0 = R0;                        /* ol */
	P1 = R1;                        /* orr */
	I0 = R2;                        /* xl */
	R0 = [FP + 20];
	I1 = R0;                        /* xr */
	P2 = [FP + 24];                 /* the window */
	P3 = [FP + 28];                 /* its step, bytes */
	R7 = [FP + 32];                 /* shl */
	P4 = [FP + 36];                 /* n */
	P5 = 2;
	LSETUP (.Lo_start, .Lo_end) LC0 = P4;
.Lo_start:
	MNOP || R0.L = W[I0++] || R1.L = W[I1++];
	R2 = W[P2 ++ P3] (X);
	R0 = PACK(R1.L, R0.L);          /* xl low, xr high */
	R5 = R0.H * R2.L, R4 = R0.L * R2.L (IS);
	R4 = ASHIFT R4 BY R7.L (S) || R3.L = W[P0] || NOP;
	R5 = ASHIFT R5 BY R7.L (S) || R3.H = W[P1] || NOP;
	R6 = PACK(R5.H, R4.H);
	R3 = R3 +|+ R6 (S);
	W[P0++] = R3;
.Lo_end:
	W[P1 ++ P5] = R3.H;
	EPILOGUE
	.size _abyss_ola_asm, .-_abyss_ola_asm

/*
 * void abyss_frame_asm(int16_t *out, const int16_t *x, const int16_t *wv, int32_t wstep, int32_t n);
 *   The analysis window over one stretch (abyss.cc Frame, 0.3): for i < n, out[i] = (x[i] x w) >> 15 floored (T),
 *   w stepping wstep bytes (2 up the window, -2 down it).
 * Registers: I0 -> x, I1 -> out, P2 -> the window (P3 its step).
 */
	.section .text._abyss_frame_asm, "ax", @progbits
	.align 4
	.global _abyss_frame_asm
	.type _abyss_frame_asm, STT_FUNC
_abyss_frame_asm:
	PROLOGUE
	I1 = R0;                        /* out */
	I0 = R1;                        /* x */
	P2 = R2;                        /* the window */
	P3 = [FP + 20];                 /* its step, bytes */
	P5 = [FP + 24];                 /* n */
	LSETUP (.Lf_start, .Lf_end) LC0 = P5;
.Lf_start:
	MNOP || R1 = W[P2 ++ P3] (X) || R0.L = W[I0++];
	R0.L = R0.L * R1.L (T);
.Lf_end:
	W[I1++] = R0.L;
	EPILOGUE
	.size _abyss_frame_asm, .-_abyss_frame_asm

/*
 * void abyss_shim_asm(const int16_t *src, int16_t *out, int32_t groups, int32_t interval);
 *   The shimmer pass over whole groups (abyss.cc ShimRun, 0.3), x0 the source value carried from group to group:
 *   interval 0 (oct, k / 2): a group is 2 bins: x0, x0 + (x1 - x0) / 2 (floored), stored as one word (out 4-byte
 *     aligned);
 *   interval 2 (oct + 5th, k / 3): 3 bins: x0, x0 + (d x 10923 >> 15), x0 + (d x 21845 >> 15), d = x1 - x0;
 *   interval 1 (5th, 2 k / 3): 3 bins from x0, x1, x2: x0, x0 + ((x1 - x0) x 21845 >> 15), x1 + ((x2 - x1) x
 *     10923 >> 15); x2 is the next group's x0.
 *   The products in the dual MAC (T: floored), the sums in the vector ALU. src points at the group's x0; groups >= 1.
 * Registers: I0 -> src, I1 -> out, R0.L = x0, R7 = the two weights.
 */
	.section .text._abyss_shim_asm, "ax", @progbits
	.align 4
	.global _abyss_shim_asm
	.type _abyss_shim_asm, STT_FUNC
_abyss_shim_asm:
	PROLOGUE
	I0 = R0;                        /* src */
	I1 = R1;                        /* out */
	P5 = R2;                        /* groups */
	R6 = [FP + 20];                 /* interval */
	R0.L = W[I0++];                 /* x0 */
	CC = R6 == 0;
	IF CC JUMP .Lsh_oct;
	CC = R6 == 1;
	IF CC JUMP .Lsh_fifth;
	R7.L = 10923;                   /* oct + 5th: 1/3, 2/3 */
	R7.H = 21845;
	LSETUP (.Lsh3_start, .Lsh3_end) LC0 = P5;
.Lsh3_start:
	R1.L = W[I0++];                 /* x1 */
	R2.L = R1.L - R0.L (NS);
	R2.H = R1.L - R0.L (NS);        /* d, d */
	R3.H = R2.H * R7.H, R3.L = R2.L * R7.L (T);
	R4 = PACK(R0.L, R0.L);
	R3 = R3 +|+ R4;
	W[I1++] = R0.L;
	W[I1++] = R3.L;
	W[I1++] = R3.H;
.Lsh3_end:
	R0 = R1;
	JUMP .Lsh_done;
.Lsh_fifth:
	R7.L = 21845;                   /* 5th: 2/3 from x0, 1/3 from x1 */
	R7.H = 10923;
	LSETUP (.Lsh5_start, .Lsh5_end) LC0 = P5;
.Lsh5_start:
	R1.L = W[I0++];                 /* x1 */
	R2.L = W[I0++];                 /* x2 */
	R3.L = R1.L - R0.L (NS);
	R3.H = R2.L - R1.L (NS);
	R3.H = R3.H * R7.H, R3.L = R3.L * R7.L (T);
	R4 = PACK(R1.L, R0.L);
	R3 = R3 +|+ R4;
	W[I1++] = R0.L;
	W[I1++] = R3.L;
	W[I1++] = R3.H;
.Lsh5_end:
	R0 = R2;
	JUMP .Lsh_done;
.Lsh_oct:
	LSETUP (.Lsh2_start, .Lsh2_end) LC0 = P5;
.Lsh2_start:
	R1.L = W[I0++];                 /* x1 */
	R2.L = R1.L - R0.L (NS);
	R2.L = R2.L >>> 1;
	R2.L = R2.L + R0.L (NS);        /* x0 + (x1 - x0) / 2 */
	R3 = PACK(R2.L, R0.L);
	[I1++] = R3;
.Lsh2_end:
	R0 = R1;
.Lsh_done:
	EPILOGUE
	.size _abyss_shim_asm, .-_abyss_shim_asm

/*
 * void abyss_mono_asm(const int32_t *l, const int32_t *r, int16_t *out, int32_t n);
 *   The input's mono sum (abyss.cc render, 0.3): for i < n, out[i] = ((l[i] >> 16) + (r[i] >> 16)) >> 1, two
 *   samples a pass: the high halves packed, one vector add with (ASR) (each half's sum halved, floored, no overflow),
 *   one word stored. n even, out 4-byte aligned.
 * Registers: I0 / I1 -> l / r, I2 -> out.
 */
	.section .text._abyss_mono_asm, "ax", @progbits
	.align 4
	.global _abyss_mono_asm
	.type _abyss_mono_asm, STT_FUNC
_abyss_mono_asm:
	PROLOGUE
	I0 = R0;                        /* l */
	I1 = R1;                        /* r */
	I2 = R2;                        /* out */
	R0 = [FP + 20];
	P5 = R0;
	P5 = P5 >> 1;                   /* pairs */
	LSETUP (.Lmo_start, .Lmo_end) LC0 = P5;
.Lmo_start:
	MNOP || R0 = [I0++] || R1 = [I1++];      /* l[i], r[i] */
	MNOP || R2 = [I0++] || R3 = [I1++];      /* l[i + 1], r[i + 1] */
	R4 = PACK(R2.H, R0.H);                   /* the l highs */
	R5 = PACK(R3.H, R1.H);                   /* the r highs */
	R6 = R4 +|+ R5, R7 = R4 -|- R5 (ASR);     /* the halved sums (R7: the halved differences, unused) */
.Lmo_end:
	[I2++] = R6;
	EPILOGUE
	.size _abyss_mono_asm, .-_abyss_mono_asm

/*
 * 0.3: the input and tail passes over every band of a slice in one call (abyss.cc InRun / TailRun), the band loop in
 * the kernel (a call cost about 75 cycles, and the C band loop as much again: 20 bands a hop). Both take a struct of
 * arguments (abyss.cc RunArgs: the byte offsets below), walk the bands from args->b while k < args->kend and write
 * back k and b (the tail also its band maxima).
 *   0 a      (input: rev; tail: the old tail eo)       4 x      (input: the spectrum; tail: the shimmer source)
 *   8 en     (the new tail)                           12 k      16 kend    20 edge (uint16, edge[b + 1] = band b's end)
 *  24 bc     (BandCoef, 16 bytes: g1 at 0, g2 at 2, c at 4)    28 bmax_out (uint16, the tail's band maxima)
 *  32 b      36 bmax (the tail's running max of band b)  40 mb (the tail's max of the closed bands)
 *  44 rnd    48 shift (input: rni, shi; tail: rnt, sht)
 * The input's inner loop: |re| / 2 and |im| / 2 (saturated, then halved), mx and mn the larger and the smaller, en =
 * (mx x c + mn x c38 + rni) >> shi, |X| / 2 as mx + 3/8 mn (0 .. +6.8 %), c38 = 3 c >> 3; the slots run two ahead
 * (rev[kend] and rev[kend + 1] are read: the buffer has two pads). The tail's: v = ((eo x g1 + sh x g2 + rnt) >> sht)
 * + en, at most 16383, the band's running max (eo, sh <= 16383, g1 + g2 <= 32767, rnt <= 2^30: exact in A0).
 */
	.section .text._abyss_in_run_asm, "ax", @progbits
	.align 4
	.global _abyss_in_run_asm
	.type _abyss_in_run_asm, STT_FUNC
_abyss_in_run_asm:
	PROLOGUE
	P4 = R0;                        /* args */
	R0 = [P4 + 12];
	M1 = R0;                        /* k */
	R0 = [P4 + 16];
	M2 = R0;                        /* kend */
	R0 = [P4 + 32];
	M0 = R0;                        /* b */
	P0 = [P4 + 4];                  /* the spectrum */
	P1 = [P4 + 20];                 /* edge */
	P3 = [P4 + 24];                 /* bc */
	R6 = [P4 + 44];                 /* rni */
	R5 = [P4 + 48];
	R5 = -R5;                       /* the right shift, as ASHIFT's negative count */
.Lir_top:
	R0 = M1;                        /* k */
	R1 = M2;                        /* kend */
	CC = R0 < R1;
	IF !CC JUMP .Lir_done;
	R2 = M0;                        /* b */
	P5 = R2;
	P5 = P1 + (P5 << 1);
	R7 = W[P5 + 2] (Z);             /* edge[b + 1] */
	CC = R0 < R7;
	IF CC JUMP .Lir_run;
	R2 += 1;                        /* past band b's end: the next band */
	M0 = R2;
	JUMP .Lir_top;
.Lir_run:
	R7 = MIN(R7, R1);               /* the run's end */
	M1 = R7;
	R4 = R7 - R0;                   /* n */
	R2 <<= 4;
	R3 = P3;
	R2 = R2 + R3;
	R2 += 4;
	P5 = R2;                        /* the address of bc[b].c */
	R1 = R0 << 1;                   /* 2 k */
	R2 = [P4 + 0];
	R2 = R2 + R1;
	I1 = R2;                        /* rev + k */
	R2 = [P4 + 8];
	R2 = R2 + R1;
	I0 = R2;                        /* en + k */
	R7 = W[P5] (Z);                 /* c (positive) */
	P5 = R4;                        /* n */
	R1 = R7 << 1;
	R1 = R1 + R7;
	R1 >>= 3;                       /* c38 = 3 c >> 3 */
	R7 = PACK(R1.L, R7.L);          /* c | c38 << 16 */
	R0 = 0;
	R0.L = W[I1++];                 /* the first slot */
	P2 = R0;
	P2 = P0 + (P2 << 2);
	R0.L = W[I1++];                 /* the second slot */
	LSETUP (.Lir_start, .Lir_end) LC0 = P5;
.Lir_start:
	A0 = R6 || R1 = [P2] || NOP;
	P2 = R0;
	R1 = ABS R1 (V);
	R1 = R1 >>> 1 (V);
	R2 = PACK(R1.L, R1.H);
	R3 = MAX(R1, R2) (V);
	P2 = P0 + (P2 << 2);
	R1 = MIN(R1, R2) (V) || R0.L = W[I1++] || NOP;
	A0 += R3.L * R7.L (IS);
	R2 = (A0 += R1.L * R7.H) (IS);
	R2 = ASHIFT R2 BY R5.L;
.Lir_end:
	W[I0++] = R2.L;
	JUMP .Lir_top;
.Lir_done:
	R0 = M1;
	[P4 + 12] = R0;
	R0 = M0;
	[P4 + 32] = R0;
	EPILOGUE
	.size _abyss_in_run_asm, .-_abyss_in_run_asm

	.section .text._abyss_tail_run_asm, "ax", @progbits
	.align 4
	.global _abyss_tail_run_asm
	.type _abyss_tail_run_asm, STT_FUNC
_abyss_tail_run_asm:
	PROLOGUE
	P4 = R0;                        /* args */
	R1 = [P4 + 12];
	M1 = R1;                        /* k */
	R1 <<= 1;
	R0 = [P4 + 0];
	R0 = R0 + R1;
	I0 = R0;                        /* eo + k */
	R0 = [P4 + 4];
	R0 = R0 + R1;
	I1 = R0;                        /* sh + k */
	R0 = [P4 + 8];
	R0 = R0 + R1;
	I3 = R0;                        /* en + k, written */
	P1 = R0;                        /* en + k, read (the input terms) */
	R0 = [P4 + 16];
	M2 = R0;                        /* kend */
	R0 = [P4 + 32];
	M0 = R0;                        /* b */
	R0 = [P4 + 40];
	M3 = R0;                        /* mb */
	P0 = [P4 + 20];                 /* edge */
	P2 = [P4 + 24];                 /* bc */
	P3 = [P4 + 28];                 /* bmax_out */
	R6 = [P4 + 44];                 /* rnt */
	R5 = [P4 + 48];
	R5 = -R5;
	R4 = 16383 (X);
	R3 = [P4 + 36];                 /* bmax */
.Ltr_top:
	R0 = M1;                        /* k */
	R1 = M2;                        /* kend */
	CC = R0 < R1;
	IF !CC JUMP .Ltr_done;
	R2 = M0;                        /* b */
	P5 = R2;
	P5 = P0 + (P5 << 1);
	R7 = W[P5 + 2] (Z);             /* edge[b + 1] */
	CC = R0 < R7;
	IF CC JUMP .Ltr_run;
	P5 = R2;                        /* past band b's end: close it */
	P5 = P3 + (P5 << 1);
	W[P5] = R3;                     /* bmax_out[b] = bmax */
	R7 = M3;
	R7 = MAX(R7, R3);
	M3 = R7;                        /* mb */
	R3 = 0;
	R2 += 1;
	M0 = R2;
	JUMP .Ltr_top;
.Ltr_run:
	R7 = MIN(R7, R1);
	M1 = R7;                        /* k after the run */
	R1 = R7 - R0;
	P5 = R1;                        /* n */
	R2 <<= 4;
	R0 = P2;
	R2 = R2 + R0;
	I2 = R2;
	R7 = [I2];                      /* g1 | g2 << 16 (bc[b]) */
	LSETUP (.Ltr_start, .Ltr_end) LC0 = P5;
.Ltr_start:
	A0 = R6 || R0.L = W[I0++] || R1.L = W[I1++];
	A0 += R0.L * R7.L (IS) || R2 = W[P1++] (X) || NOP;
	R0 = (A0 += R1.L * R7.H) (IS);
	R0 = ASHIFT R0 BY R5.L;
	R0 = R0 + R2;
	R0 = MIN(R0, R4);
.Ltr_end:
	R3 = MAX(R3, R0) || W[I3++] = R0.L || NOP;
	JUMP .Ltr_top;
.Ltr_done:
	R0 = M1;
	[P4 + 12] = R0;
	R0 = M0;
	[P4 + 32] = R0;
	[P4 + 36] = R3;
	R0 = M3;
	[P4 + 40] = R0;
	EPILOGUE
	.size _abyss_tail_run_asm, .-_abyss_tail_run_asm
