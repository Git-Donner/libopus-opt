/* Copyright (c) 2007-2008 CSIRO
   Copyright (c) 2007-2009 Xiph.Org Foundation
   Copyright (c) 2007-2016 Jean-Marc Valin */
/*
   Redistribution and use in source and binary forms, with or without
   modification, are permitted provided that the following conditions
   are met:

   - Redistributions of source code must retain the above copyright
   notice, this list of conditions and the following disclaimer.

   - Redistributions in binary form must reproduce the above copyright
   notice, this list of conditions and the following disclaimer in the
   documentation and/or other materials provided with the distribution.

   THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
   ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
   LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
   A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER
   OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
   EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
   PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
   PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
   LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
   NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
   SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
*/

/* Floating-point PVQ search using SVE throughout the vector operations.
   The current VL must be 256 bits. Eight-element I/O and projection preserve
   the original four logical accumulation streams and greedy tie policy.
   For N=8..24 the greedy search holds its working set in registers.
   Larger vectors use the same winner selection with a stack workspace.
   Build with scalable SVE vector length so the runtime VL guard remains. */
#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#ifndef FIXED_POINT
#include <arm_sve.h>
#include "stack_alloc.h"
#include "mathops.h"
#include "vq.h"

/* Keep the NEON/SSE (lane0+lane2)+(lane1+lane3) reduction order.
   Only the first four logical accumulators participate. A generic ADDV
   would not preserve this floating-point evaluation order. */
static OPUS_INLINE float pvq_sum4_f32(svfloat32_t v)
{
   svbool_t four = svwhilelt_b32_s32(0, 4);
   svuint32_t lanes = svindex_u32(0, 1);
   v = svadd_f32_x(four, v, svtbl_f32(v, sveor_n_u32_x(svptrue_b32(), lanes, 2)));
   v = svadd_f32_x(four, v, svtbl_f32(v, sveor_n_u32_x(svptrue_b32(), lanes, 1)));
   return svlastb_f32(svwhilelt_b32_s32(0, 1), v);
}

static OPUS_INLINE svfloat32_t pvq_rcp_sve(svfloat32_t x)
{
   svfloat32_t r = svrecpe_f32(x);
   return svmul_f32_x(svptrue_b32(), r, svrecps_f32(x, r));
}

/* GCC's normal -O3 contracts NEON vadd(vmul) into FMLA, whereas separate
   SVE ACLE intrinsics do not contract. Use explicit MLA to retain that
   normal-build behavior. For a non-contracted NEON reference (for example,
   -ffp-contract=off or an unoptimized debug build), define
   OPUS_PVQ_SVE_NO_FMA to request the same two rounding steps.
   This switch affects only projection accumulation, not ISA dispatch. */
static OPUS_INLINE svfloat32_t pvq_accumulate4(svfloat32_t acc,
                                             svfloat32_t x, svfloat32_t y)
{
   svbool_t four = svwhilelt_b32_s32(0, 4);
#ifdef OPUS_PVQ_SVE_NO_FMA
   return svadd_f32_m(four, acc, svmul_f32_x(four, x, y));
#else
   return svmla_f32_m(four, acc, x, y);
#endif
}

static OPUS_INLINE svfloat32_t pvq_rsqrt_sve(svfloat32_t x)
{
   svfloat32_t r = svrsqrte_f32(x);
   /* Identical per-lane operation order to pvq_rsqrt_f32 in the NEON path. */
   return svmul_f32_x(svptrue_b32(), r,
                      svrsqrts_f32(svmul_f32_x(svptrue_b32(), x, r), r));
}

/* Scores entering the integer comparison are non-negative and NaN-free.
   ZIP puts the FP32 bits in the high word and ~index in the low word of
   each 64-bit lane. Unsigned max therefore keeps the highest score, and
   the earliest index for an exact tie. ZIP1/ZIP2 pair j with j+4. */
static OPUS_INLINE svuint64_t pvq_pack4(svfloat32_t score, svuint32_t rank)
{
   svuint32_t bits = svreinterpret_u32_f32(score);
   svuint64_t lo = svreinterpret_u64_u32(svzip1_u32(rank, bits));
   svuint64_t hi = svreinterpret_u64_u32(svzip2_u32(rank, bits));
   return svmax_u64_x(svptrue_b64(), lo, hi);
}

/* Each of the four lanes now holds the first winner in its modulo-4
   group. Restore the indices before the final max, so tied groups choose
   the LARGEST of their first winners. Only the index is returned. */
static OPUS_INLINE int pvq_winner4(svuint64_t groups)
{
   svuint64_t keys = sveor_n_u64_x(svptrue_b64(), groups, 0xffffffffU);
   return (int)(opus_uint32)svmaxv_u64(svptrue_b64(), keys);
}

static OPUS_INLINE void pvq_store_signed(svbool_t active, int *iy,
      const float *input, svint32_t pulses)
{
   /* Reuse the unchanged input. -0.0f must keep a nonnegative sign. */
   svbool_t negative = svcmplt_n_f32(active, svld1_f32(active, input), 0.f);
   svst1_s32(active, iy, svneg_s32_m(pulses, negative, pulses));
}

/* Accumulate in the same four logical streams as the NEON projection. */
static OPUS_INLINE svfloat32_t pvq_sum_block(svfloat32_t sums, svfloat32_t x)
{
   svbool_t four = svwhilelt_b32_s32(0, 4);
   sums = svadd_f32_m(four, sums, x);
   return svadd_f32_m(four, sums, svext_f32(x, x, 4));
}

/* Project eight magnitudes and preserve the four-lane accumulation order.
   Short searches only need the doubled counts, so iy may be NULL. */
static OPUS_INLINE svfloat32_t pvq_project_block(svfloat32_t x, svfloat32_t rcp,
      svint32_t *count, svfloat32_t *xy, svfloat32_t *yy,
      svbool_t active, int *iy)
{
   svbool_t all = svptrue_b32();
   svint32_t q = svcvt_s32_f32_z(active, svmul_f32_x(all, x, rcp));
   svfloat32_t y = svcvt_f32_s32_x(all, q);
   svfloat32_t upper = svext_f32(y, y, 4);
   if (iy != NULL) svst1_s32(active, iy, q);
   *count = svadd_s32_x(all, *count, q);
   *xy = pvq_accumulate4(*xy, x, y);
   *xy = pvq_accumulate4(*xy, svext_f32(x, x, 4), upper);
   *yy = pvq_accumulate4(*yy, y, y);
   *yy = pvq_accumulate4(*yy, upper, upper);
   return svadd_f32_x(all, y, y);
}

/* Keep the uncommon defensive paths out of the three short kernels. */
#if defined(__GNUC__)
__attribute__((noinline))
#endif
static float pvq_general(const float *_X, int *iy, int K, int N)
{
   int i, j, pulsesLeft;
   float xy, yy;
   svfloat32_t sums;
   svbool_t all;
   VARDECL(celt_norm, y);
   VARDECL(celt_norm, X);
   SAVE_STACK;
   all = svptrue_b32();
   ALLOC(y, N, celt_norm);
   ALLOC(X, N, celt_norm);

   sums = svdup_n_f32(0);
   for (j=0;j<N;j+=8)
   {
      svbool_t active = svwhilelt_b32_s32(j, N);
      svfloat32_t x8 = svabs_f32_x(all, svld1_f32(active, _X+j));
      svst1_f32(active, X+j, x8);
      if (K > (N>>1))
      {
         sums = pvq_sum_block(sums, x8);
      }
      else
      {
         svst1_f32(active, y+j, svdup_n_f32(0));
         svst1_s32(active, iy+j, svdup_n_s32(0));
      }
   }
   xy = yy = 0;
   pulsesLeft = K;

   if (K > (N>>1))
   {
      float sum = pvq_sum4_f32(sums);
      svfloat32_t rcp8, xy4, yy4;
      svint32_t pulses_sum = svdup_n_s32(0);
      if (!(sum > EPSILON && sum < 64))
      {
         for (j=0;j<N;j+=8)
         {
            svbool_t active = svwhilelt_b32_s32(j, N);
            svfloat32_t unit = svsel_f32(
                  svcmpeq_n_s32(active, svindex_s32(j, 1), 0),
                  svdup_n_f32(1), svdup_n_f32(0));
            svst1_f32(active, X+j, unit);
         }
         sum = 1.f;
      }
      rcp8 = svmul_f32_x(all, svdup_n_f32((float)(K+.8)),
                        pvq_rcp_sve(svdup_n_f32(sum)));
      xy4 = yy4 = svdup_n_f32(0);
      for (j=0;j<N;j+=8)
      {
         svbool_t active = svwhilelt_b32_s32(j, N);
         svfloat32_t x8 = svld1_f32(active, X+j);
         svfloat32_t y8 = pvq_project_block(x8, rcp8, &pulses_sum,
                                            &xy4, &yy4, active, iy+j);
         svst1_f32(active, y+j, y8);
      }
      pulsesLeft -= (opus_int32)svaddv_s32(all, pulses_sum);
      xy = pvq_sum4_f32(xy4);
      yy = pvq_sum4_f32(yy4);
      /* Defend the pulse budget even for unusually large K or rounding at
         a projection boundary. Normal CELT inputs should not enter here. */
      if (pulsesLeft < 0)
      {
         for (j=0;j<N;j+=8)
         {
            svbool_t active = svwhilelt_b32_s32(j, N);
            svst1_s32(active, iy+j, svdup_n_s32(0));
            svst1_f32(active, y+j, svdup_n_f32(0));
         }
         xy = yy = 0;
         pulsesLeft = K;
      }
   }
   celt_sig_assert(pulsesLeft >= 0);
   if (pulsesLeft > N+3)
   {
      float tmp = (float)pulsesLeft;
      yy += tmp*tmp;
      yy += tmp*y[0];
      iy[0] += pulsesLeft;
      pulsesLeft = 0;
   }

   for (i=0;i<pulsesLeft;i++)
   {
      svfloat32_t best = svdup_n_f32(0);
      svuint32_t rank = svdup_n_u32(0xffffffffU);
      svuint32_t count = svindex_u32(0xffffffffU, -1);
      svfloat32_t xy8, yy8;
      yy += 1;
      xy8 = svdup_n_f32(xy);
      yy8 = svdup_n_f32(yy);
      for (j=0;j<N;j+=8)
      {
         svbool_t active = svwhilelt_b32_s32(j, N);
         /* LD1W zeroes inactive lanes, so even in a partial block the
            unused denominators equal yy (at least one). */
         svfloat32_t num = svadd_f32_x(all, svld1_f32(active, X+j), xy8);
         svfloat32_t den = svadd_f32_x(all, svld1_f32(active, y+j), yy8);
         svfloat32_t score = svmul_f32_x(all, num, pvq_rsqrt_sve(den));
         svbool_t better = svcmpgt_f32(active, score, best);
         rank = svsel_u32(better, count, rank);
         best = svsel_f32(better, score, best);
         count = svsub_n_u32_x(all, count, 8);
      }
      j = pvq_winner4(pvq_pack4(best, rank));
      celt_assert(j < N);
      xy += X[j];
      yy += y[j];
      y[j] += 2;
      iy[j]++;
   }

   for (j=0;j<N;j+=8)
   {
      svbool_t active = svwhilelt_b32_s32(j, N);
      pvq_store_signed(active, iy+j, _X+j, svld1_s32(active, iy+j));
   }
   RESTORE_STACK;
   return yy;
}

static OPUS_INLINE svuint64_t pvq_score_block(svbool_t active, int offset,
      svfloat32_t num, svfloat32_t den)
{
   svfloat32_t score = svmul_f32_x(svptrue_b32(), num, pvq_rsqrt_sve(den));
   /* The old loop started at zero and only accepted a strict improvement.
      Drop NaNs, zero the tail, and keep all 32 bits of every valid score. */
   score = svmaxnm_n_f32_z(active, score, 0.f);
   return pvq_pack4(score, svindex_u32(~(opus_uint32)offset, -1));
}

static OPUS_INLINE void pvq_finish_block(svbool_t active, int *iy,
      const float *input, svfloat32_t doubled)
{
   svfloat32_t y = svmul_n_f32_x(svptrue_b32(), doubled, .5f);
   pvq_store_signed(active, iy, input, svcvt_s32_f32_x(svptrue_b32(), y));
}

/* The three calls below supply a constant block count. Inline the loop
   so there is no block-count test per pulse and no spill through a VLA.
   y is exactly twice the unsigned pulse count. Recover iy just once at
   the end, avoiding a second set of loop-carried counters. */
#if defined(__GNUC__)
__attribute__((always_inline))
#endif
static OPUS_INLINE float pvq_short(const float *input, int *iy, int K, int N,
      int blocks)
{
   svbool_t all = svptrue_b32();
   svbool_t second = svwhilelt_b32_s32(8, N);
   svbool_t third = svwhilelt_b32_s32(16, N);
   svfloat32_t zero = svdup_n_f32(0.f);
   svfloat32_t x0 = svabs_f32_x(all, svld1_f32(all, input));
   svfloat32_t x1 = zero, x2 = zero;
   svfloat32_t y0 = zero, y1 = zero, y2 = zero;
   svfloat32_t xy = zero, yy = zero;
   int i, left = K;

   if (blocks > 1) x1 = svabs_f32_x(all, svld1_f32(second, input+8));
   if (blocks > 2) x2 = svabs_f32_x(all, svld1_f32(third, input+16));

   if (K > (N>>1))
   {
      svfloat32_t sums = pvq_sum_block(zero, x0);
      svfloat32_t rcp, xy4 = zero, yy4 = zero;
      svint32_t count = svdup_n_s32(0);
      float sum;
      if (blocks > 1) sums = pvq_sum_block(sums, x1);
      if (blocks > 2) sums = pvq_sum_block(sums, x2);
      sum = pvq_sum4_f32(sums);
      if (!(sum > EPSILON && sum < 64))
         return pvq_general(input, iy, K, N);
      rcp = svmul_n_f32_x(all, pvq_rcp_sve(svdup_n_f32(sum)), (float)(K+.8));
      y0 = pvq_project_block(x0, rcp, &count, &xy4, &yy4, all, NULL);
      if (blocks > 1)
         y1 = pvq_project_block(x1, rcp, &count, &xy4, &yy4, all, NULL);
      if (blocks > 2)
         y2 = pvq_project_block(x2, rcp, &count, &xy4, &yy4, all, NULL);
      left -= (opus_int32)svaddv_s32(all, count);
      if (left < 0 || left > N+3)
         return pvq_general(input, iy, K, N);
      xy = svdup_n_f32(pvq_sum4_f32(xy4));
      yy = svdup_n_f32(pvq_sum4_f32(yy4));
   }

   for (i=0;i<left;i++)
   {
      svfloat32_t base = svadd_n_f32_x(all, yy, 1.f);
      svfloat32_t num0 = svadd_f32_x(all, x0, xy);
      svfloat32_t den0 = svadd_f32_x(all, y0, base);
      svfloat32_t num1 = svadd_f32_x(all, x1, xy);
      svfloat32_t den1 = svadd_f32_x(all, y1, base);
      svfloat32_t num2 = svadd_f32_x(all, x2, xy);
      svfloat32_t den2 = svadd_f32_x(all, y2, base);
      svuint64_t groups = pvq_score_block(all, 0, num0, den0);
      svbool_t pick;
      svuint32_t lane;
      int j;
      if (blocks > 1)
         groups = svmax_u64_x(svptrue_b64(), groups,
                              pvq_score_block(second, 8, num1, den1));
      if (blocks > 2)
         groups = svmax_u64_x(svptrue_b64(), groups,
                              pvq_score_block(third, 16, num2, den2));
      /* The initial zero score belongs to index zero in all four groups. */
      j = pvq_winner4(svmax_n_u64_x(svptrue_b64(), groups, 0xffffffffU));
      celt_assert(j < N);
      pick = svcmpeq_n_s32(all, svindex_s32(0, 1), j);
      y0 = svadd_n_f32_m(pick, y0, 2.f);
      if (blocks > 1)
      {
         svbool_t pick1 = svcmpeq_n_s32(all, svindex_s32(8, 1), j);
         y1 = svadd_n_f32_m(pick1, y1, 2.f);
         num0 = svsel_f32(pick1, num1, num0);
         den0 = svsel_f32(pick1, den1, den0);
      }
      if (blocks > 2)
      {
         svbool_t pick2 = svcmpeq_n_s32(all, svindex_s32(16, 1), j);
         y2 = svadd_n_f32_m(pick2, y2, 2.f);
         num0 = svsel_f32(pick2, num2, num0);
         den0 = svsel_f32(pick2, den2, den0);
      }
      /* Broadcast the winning numerator and denominator for the next pulse. */
      lane = svdup_n_u32((opus_uint32)j);
      if (blocks > 1)
         lane = svand_n_u32_x(all, lane, 7);
      xy = svtbl_f32(num0, lane);
      yy = svtbl_f32(den0, lane);
   }
   pvq_finish_block(all, iy, input, y0);
   if (blocks > 1) pvq_finish_block(second, iy+8, input+8, y1);
   if (blocks > 2) pvq_finish_block(third, iy+16, input+16, y2);
   return svlastb_f32(all, yy);
}

opus_val16 op_pvq_search_sve256(celt_norm *_X, int *iy, int K, int N, int arch)
{
   /* VL is per-thread. Compile with -msve-vector-bits=scalable so the
      compiler cannot remove this check. */
   if (svcntw() != 8 || N < 8)
      return op_pvq_search_neon(_X, iy, K, N, arch);
   celt_assert(K >= 0);
   /* All legal CELT K are far below 2^23. Keep the integer counters in
      the general implementation if the doubled count could exceed 2^24. */
   if (K <= (1<<23))
   {
      if (N == 8) return pvq_short(_X, iy, K, N, 1);
      if (N <= 16) return pvq_short(_X, iy, K, N, 2);
      if (N <= 24) return pvq_short(_X, iy, K, N, 3);
   }
   return pvq_general(_X, iy, K, N);
}
#endif /* !FIXED_POINT */
