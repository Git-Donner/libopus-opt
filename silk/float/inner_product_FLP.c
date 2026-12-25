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
# define SILK_DOT_SVE256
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
#ifdef SILK_DOT_SVE256
    /* Match the two independent FP64 accumulators of the AVX2 dot product.
       At VL=256 each half of an FP32 load widens to four FP64 lanes. */
    if( svcntd() == 4 && dataSize >= 4 ) {
        const svbool_t all = svptrue_b64();
        svfloat64_t lo = svdup_n_f64( 0.0 );
        svfloat64_t hi = svdup_n_f64( 0.0 );
        svfloat64_t sum;

        /* FCVT widens even FP32 lanes. ZIP1/ZIP2 place samples 0..3
           and 4..7 into those lanes, respectively. */
        for( i = 0; i <= dataSize - 8; i += 8 ) {
            const svfloat32_t a = svld1_f32( svptrue_b32(), &data1[ i ] );
            const svfloat32_t b = svld1_f32( svptrue_b32(), &data2[ i ] );
            const svfloat64_t a_lo = svcvt_f64_f32_x( all, svzip1_f32( a, a ) );
            const svfloat64_t b_lo = svcvt_f64_f32_x( all, svzip1_f32( b, b ) );
            const svfloat64_t a_hi = svcvt_f64_f32_x( all, svzip2_f32( a, a ) );
            const svfloat64_t b_hi = svcvt_f64_f32_x( all, svzip2_f32( b, b ) );
            lo = svmla_f64_x( all, lo, a_lo, b_lo );
            hi = svmla_f64_x( all, hi, a_hi, b_hi );
        }
        if( i <= dataSize - 4 ) {
            const svbool_t four = svptrue_pat_b32( SV_VL4 );
            const svfloat32_t a = svld1_f32( four, &data1[ i ] );
            const svfloat32_t b = svld1_f32( four, &data2[ i ] );
            const svfloat64_t a_lo = svcvt_f64_f32_x( all, svzip1_f32( a, a ) );
            const svfloat64_t b_lo = svcvt_f64_f32_x( all, svzip1_f32( b, b ) );
            lo = svmla_f64_x( all, lo, a_lo, b_lo );
            i += 4;
        }

        /* AVX2 combines lanes (0+2) and (1+3) before the final add. */
        sum = svadd_f64_x( all, lo, hi );
        sum = svadd_f64_x( all, sum, svext_f64( sum, sum, 2 ) );
        result = svaddv_f64( svptrue_pat_b64( SV_VL2 ), sum );
    } else
#endif
    {
        /* 4x unrolled loop */
        for( i = 0; i < dataSize - 3; i += 4 ) {
            result += data1[ i + 0 ] * (double)data2[ i + 0 ] +
                      data1[ i + 1 ] * (double)data2[ i + 1 ] +
                      data1[ i + 2 ] * (double)data2[ i + 2 ] +
                      data1[ i + 3 ] * (double)data2[ i + 3 ];
        }
    }

    /* add any remaining products */
    for( ; i < dataSize; i++ ) {
        result += data1[ i ] * (double)data2[ i ];
    }

    return result;
}
