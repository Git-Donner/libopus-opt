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

#if defined(__aarch64__) && defined(__ARM_NEON) && defined(OPUS_ARM_MAY_HAVE_NEON_INTR)
# include <arm_neon.h>
# define SILK_DOT_NEON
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
#ifdef SILK_DOT_NEON
    i = 0;
    if( dataSize >= 4 ) {
        /* Split each AVX2-style four-double accumulator into two NEON
           registers. FCVTL and FCVTL2 widen both halves without shuffles. */
        float64x2_t s01 = vdupq_n_f64( 0.0 ), s23 = s01, s45 = s01, s67 = s01;
        const silk_float *end8 = data1 + ( dataSize & ~7 );

        while( data1 != end8 ) {
            const float32x4_t a0 = vld1q_f32( data1 );
            const float32x4_t b0 = vld1q_f32( data2 );
            const float32x4_t a4 = vld1q_f32( data1 + 4 );
            const float32x4_t b4 = vld1q_f32( data2 + 4 );
            s01 = vfmaq_f64( s01, vcvt_f64_f32( vget_low_f32( a0 ) ), vcvt_f64_f32( vget_low_f32( b0 ) ) );
            s23 = vfmaq_f64( s23, vcvt_high_f64_f32( a0 ), vcvt_high_f64_f32( b0 ) );
            s45 = vfmaq_f64( s45, vcvt_f64_f32( vget_low_f32( a4 ) ), vcvt_f64_f32( vget_low_f32( b4 ) ) );
            s67 = vfmaq_f64( s67, vcvt_high_f64_f32( a4 ), vcvt_high_f64_f32( b4 ) );
            data1 += 8;
            data2 += 8;
        }

        /* The pointers now address the last zero to seven samples. */
        dataSize &= 7;
        if( dataSize >= 4 ) {
            const float32x4_t a0 = vld1q_f32( data1 );
            const float32x4_t b0 = vld1q_f32( data2 );
            s01 = vfmaq_f64( s01, vcvt_f64_f32( vget_low_f32( a0 ) ), vcvt_f64_f32( vget_low_f32( b0 ) ) );
            s23 = vfmaq_f64( s23, vcvt_high_f64_f32( a0 ), vcvt_high_f64_f32( b0 ) );
            i = 4;
        }
        /* Match the AVX2 reduction order before the scalar tail. */
        s01 = vaddq_f64( s01, s45 );
        s23 = vaddq_f64( s23, s67 );
        result = vaddvq_f64( vaddq_f64( s01, s23 ) );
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
