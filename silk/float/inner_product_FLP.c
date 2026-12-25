/***********************************************************************
Copyright (c) 2006-2011, Skype Limited. All rights reserved.
Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions
are met:
- Redistributions of source code must retain the above copyright notice,
this list of conditions and the following disclaimer.
- Redistributions in binary form must reproduce the above copyright
notice, this list of conditions and the following disclaimer in the
documentation and/or other materials provided with the distribution.
- Neither the name of Internet Society, IETF or IETF Trust, nor the
names of specific contributors, may be used to endorse or promote
products derived from this software without specific prior written
permission.
THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE
LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
POSSIBILITY OF SUCH DAMAGE.
***********************************************************************/

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "SigProc_FLP.h"

#if defined(__aarch64__) && defined(__ARM_FEATURE_SVE) && defined(OPUS_ARM_MAY_HAVE_NEON_INTR)
# include <arm_sve.h>
# define SILK_INNER_PRODUCT_SVE
#endif

/* inner product of two silk_float arrays, with result as double */
double silk_inner_product_FLP_c(
    const silk_float    *data1,
    const silk_float    *data2,
    opus_int            dataSize
)
{
    opus_int i;
    double   result;

    result = 0.0;
#ifdef SILK_INNER_PRODUCT_SVE
    {
        /* One FP64 lane per original group of four products. LD2
           separates elements 0,2 from 1,3 of each group. At VL=256
           we process four groups (16 samples) per iteration. */
        const opus_int pairs = dataSize > 0 ? 2 * ( dataSize / 4 ) : 0;
        opus_int j;

        for( j = 0; j < pairs; j += (opus_int)svcntw() ) {
            /* Two active FP32 pairs correspond to one active FP64 lane. */
            const svbool_t pg = svwhilelt_b32_s32( j, pairs );
            const svfloat32x2_t a = svld2_f32( pg, &data1[ 2 * j ] );
            const svfloat32_t a02 = svget2_f32( a, 0 );
            const svfloat32_t a13 = svget2_f32( a, 1 );
            const svfloat32x2_t b = svld2_f32( pg, &data2[ 2 * j ] );
            const svfloat32_t b02 = svget2_f32( b, 0 );
            const svfloat32_t b13 = svget2_f32( b, 1 );

            /* Widening FCVT reads even FP32 lanes. TRN2 moves the other
               two elements of each group into those positions. */
            const svfloat64_t a2 = svcvt_f64_f32_x( pg, svtrn2_f32( a02, a02 ) );
            const svfloat64_t a3 = svcvt_f64_f32_x( pg, svtrn2_f32( a13, a13 ) );
            const svfloat64_t a0 = svcvt_f64_f32_x( pg, a02 );
            const svfloat64_t a1 = svcvt_f64_f32_x( pg, a13 );
            const svfloat64_t b2 = svcvt_f64_f32_x( pg, svtrn2_f32( b02, b02 ) );
            const svfloat64_t b3 = svcvt_f64_f32_x( pg, svtrn2_f32( b13, b13 ) );
            const svfloat64_t b0 = svcvt_f64_f32_x( pg, b02 );
            const svfloat64_t b1 = svcvt_f64_f32_x( pg, b13 );
            svfloat64_t sum = svmul_f64_x( pg, a0, b0 );
            sum = svmla_f64_x( pg, sum, a1, b1 );
            sum = svmla_f64_x( pg, sum, a2, b2 );
            sum = svmla_f64_x( pg, sum, a3, b3 );

            /* Ordered reduction keeps the scalar order between groups. */
            result = svadda_f64( pg, result, sum );
        }
        i = 2 * pairs;
    }
#else
    /* 4x unrolled loop */
    for( i = 0; i < dataSize - 3; i += 4 ) {
        result += data1[ i + 0 ] * (double)data2[ i + 0 ] +
                  data1[ i + 1 ] * (double)data2[ i + 1 ] +
                  data1[ i + 2 ] * (double)data2[ i + 2 ] +
                  data1[ i + 3 ] * (double)data2[ i + 3 ];
    }
#endif

    /* add any remaining products */
    for( ; i < dataSize; i++ ) {
        result += data1[ i ] * (double)data2[ i ];
    }

    return result;
}
