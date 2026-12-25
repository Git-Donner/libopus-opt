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

#include "SigProc_FIX.h"
#include "resampler_private.h"
#include "stack_alloc.h"

#if defined(__aarch64__) && defined(__ARM_NEON) && defined(OPUS_ARM_MAY_HAVE_NEON_INTR)
# define SILK_FIR_INTERPOL_NEON
# include <arm_neon.h>

/* The second half of a phase is the reversed first half of its complement. */
static OPUS_INLINE int16x8_t silk_fir_phase_neon( int phase )
{
    return vcombine_s16( vld1_s16( silk_resampler_frac_FIR_12[ phase ] ),
        vrev64_s16( vld1_s16( silk_resampler_frac_FIR_12[ 11 - phase ] ) ) );
}

/* One lane per output of the same phase. Keep the two sums independent
   until all eight signed 16x16 products have been accumulated in Q15. */
static OPUS_INLINE int16x4_t silk_fir_four_neon( const int16x4_t *x, int16x8_t c )
{
    int32x4_t a = vmull_laneq_s16( x[ 0 ], c, 0 );
    int32x4_t b = vmull_laneq_s16( x[ 1 ], c, 1 );
    a = vmlal_laneq_s16( a, x[ 2 ], c, 2 );
    b = vmlal_laneq_s16( b, x[ 3 ], c, 3 );
    a = vmlal_laneq_s16( a, x[ 4 ], c, 4 );
    b = vmlal_laneq_s16( b, x[ 5 ], c, 5 );
    a = vmlal_laneq_s16( a, x[ 6 ], c, 6 );
    b = vmlal_laneq_s16( b, x[ 7 ], c, 7 );
    return vqrshrn_n_s32( vaddq_s32( a, b ), 15 );
}

/* Each period consumes 'step' samples from the 2x buffer and produces
   'phases' outputs. Both are compile-time constants at the call sites.
   x[t][j] = buf[t + j*step] for four successive periods. */
static OPUS_INLINE opus_int16 *silk_fir_periodic_neon(
    opus_int16 *out, const opus_int16 *buf, int n, int step, int phases )
{
    const int phase = 12 * ( step % phases ) / phases;
    const int16x8_t c0 = silk_fir_phase_neon( 0 );
    const int16x8_t c1 = silk_fir_phase_neon( phase );
    const int16x8_t c2 = silk_fir_phase_neon( 12 - phase );
    for( ; n > 0; n -= 4 * step, buf += 4 * step ) {
        int16x4_t x[ 10 ];
        if( step == 2 ) {
            /* 16 -> 48 and 8 -> 24 kHz. Reuse the two interleaved streams
               for phases 0, 8 and 4, at offsets 0, 0 and 1. */
            const int16x4x2_t lo = vld2_s16( buf );
            const int16x4x2_t hi = vld2_s16( buf + 8 );
            x[ 0 ] = lo.val[ 0 ];
            x[ 1 ] = lo.val[ 1 ];
            x[ 2 ] = vext_s16( lo.val[ 0 ], hi.val[ 0 ], 1 );
            x[ 3 ] = vext_s16( lo.val[ 1 ], hi.val[ 1 ], 1 );
            x[ 4 ] = vext_s16( lo.val[ 0 ], hi.val[ 0 ], 2 );
            x[ 5 ] = vext_s16( lo.val[ 1 ], hi.val[ 1 ], 2 );
            x[ 6 ] = vext_s16( lo.val[ 0 ], hi.val[ 0 ], 3 );
            x[ 7 ] = vext_s16( lo.val[ 1 ], hi.val[ 1 ], 3 );
            x[ 8 ] = hi.val[ 0 ];
        } else if( step == 4 ) {
            const int16x4x4_t a = vld4_s16( buf );
            const int16x4x4_t b = vld4_s16( buf + 4 );
            const int16x4x4_t c = vld4_s16( buf + 8 );
            int j;
            for( j = 0; j < 4; j++ ) {
                x[ j ] = a.val[ j ];
                x[ 4 + j ] = b.val[ j ];
            }
            x[ 8 ] = c.val[ 0 ];
            x[ 9 ] = c.val[ 1 ];
        } else if( step == 3 ) {
            const int16x4x3_t a = vld3_s16( buf );
            const int16x4x3_t b = vld3_s16( buf + 3 );
            const int16x4x3_t c = vld3_s16( buf + 6 );
            int j;
            for( j = 0; j < 3; j++ ) {
                x[ j ] = a.val[ j ];
                x[ 3 + j ] = b.val[ j ];
                x[ 6 + j ] = c.val[ j ];
            }
        } else {
            int j;
            for( j = 0; j < 8; j++ ) x[ j ] = vld1_s16( buf + j );
        }
        if( phases == 3 ) {
            int16x4x3_t y;
            y.val[ 0 ] = silk_fir_four_neon( x, c0 );
            y.val[ 1 ] = silk_fir_four_neon( x + step / 3, c1 );
            y.val[ 2 ] = silk_fir_four_neon( x + 2 * step / 3, c2 );
            vst3_s16( out, y );
        } else {
            int16x4x2_t y;
            y.val[ 0 ] = silk_fir_four_neon( x, c0 );
            y.val[ 1 ] = silk_fir_four_neon( x + step / 2, c1 );
            vst2_s16( out, y );
        }
        out += 4 * phases;
    }
    return out;
}
#endif

static OPUS_INLINE opus_int16 *silk_resampler_private_IIR_FIR_INTERPOL(
    opus_int16  *out,
    opus_int16  *buf,
    opus_int32  max_index_Q16,
    opus_int32  index_increment_Q16
)
{
    opus_int32 index_Q16, res_Q15;
    opus_int16 *buf_ptr;
    opus_int32 table_index;

#ifdef SILK_FIR_INTERPOL_NEON
    /* The Q16 increment is rounded up. In at most 320 input positions
       (10 ms at 16 kHz, doubled), even 960 outputs drift by less than
       960/65536 of a sample, below one 1/12 phase. The phase and input
       indices therefore match the scalar loop exactly. Use that loop for
       all other increments and for blocks with incomplete groups. */
    const int n = max_index_Q16 >> 16;
    if( n <= 320 ) {
        switch( index_increment_Q16 ) {
        case 43691: /* 2/3 */
            if( n % 8 == 0 ) return silk_fir_periodic_neon( out, buf, n, 2, 3 );
            break;
        case 87382: /* 4/3 */
            if( n % 16 == 0 ) return silk_fir_periodic_neon( out, buf, n, 4, 3 );
            break;
        case 32768: /* 1/2 */
            if( n % 4 == 0 ) return silk_fir_periodic_neon( out, buf, n, 1, 2 );
            break;
        case 21846: /* 1/3 */
            if( n % 4 == 0 ) return silk_fir_periodic_neon( out, buf, n, 1, 3 );
            break;
        case 98304: /* 3/2 */
            if( n % 12 == 0 ) return silk_fir_periodic_neon( out, buf, n, 3, 2 );
            break;
        }
    }
#endif

    /* Interpolate upsampled signal and store in output array */
    for( index_Q16 = 0; index_Q16 < max_index_Q16; index_Q16 += index_increment_Q16 ) {
        table_index = silk_SMULWB( index_Q16 & 0xFFFF, 12 );
        buf_ptr = &buf[ index_Q16 >> 16 ];

        res_Q15 = silk_SMULBB(          buf_ptr[ 0 ], silk_resampler_frac_FIR_12[      table_index ][ 0 ] );
        res_Q15 = silk_SMLABB( res_Q15, buf_ptr[ 1 ], silk_resampler_frac_FIR_12[      table_index ][ 1 ] );
        res_Q15 = silk_SMLABB( res_Q15, buf_ptr[ 2 ], silk_resampler_frac_FIR_12[      table_index ][ 2 ] );
        res_Q15 = silk_SMLABB( res_Q15, buf_ptr[ 3 ], silk_resampler_frac_FIR_12[      table_index ][ 3 ] );
        res_Q15 = silk_SMLABB( res_Q15, buf_ptr[ 4 ], silk_resampler_frac_FIR_12[ 11 - table_index ][ 3 ] );
        res_Q15 = silk_SMLABB( res_Q15, buf_ptr[ 5 ], silk_resampler_frac_FIR_12[ 11 - table_index ][ 2 ] );
        res_Q15 = silk_SMLABB( res_Q15, buf_ptr[ 6 ], silk_resampler_frac_FIR_12[ 11 - table_index ][ 1 ] );
        res_Q15 = silk_SMLABB( res_Q15, buf_ptr[ 7 ], silk_resampler_frac_FIR_12[ 11 - table_index ][ 0 ] );
        *out++ = (opus_int16)silk_SAT16( silk_RSHIFT_ROUND( res_Q15, 15 ) );
    }
    return out;
}
/* Upsample using a combination of allpass-based 2x upsampling and FIR interpolation */
void silk_resampler_private_IIR_FIR(
    void                            *SS,            /* I/O  Resampler state             */
    opus_int16                      out[],          /* O    Output signal               */
    const opus_int16                in[],           /* I    Input signal                */
    opus_int32                      inLen           /* I    Number of input samples     */
)
{
    silk_resampler_state_struct *S = (silk_resampler_state_struct *)SS;
    opus_int32 nSamplesIn;
    opus_int32 max_index_Q16, index_increment_Q16;
    VARDECL( opus_int16, buf );
    SAVE_STACK;

    ALLOC( buf, 2 * S->batchSize + RESAMPLER_ORDER_FIR_12, opus_int16 );

    /* Copy buffered samples to start of buffer */
    silk_memcpy( buf, S->sFIR.i16, RESAMPLER_ORDER_FIR_12 * sizeof( opus_int16 ) );

    /* Iterate over blocks of frameSizeIn input samples */
    index_increment_Q16 = S->invRatio_Q16;
    while( 1 ) {
        nSamplesIn = silk_min( inLen, S->batchSize );

        /* Upsample 2x */
        silk_resampler_private_up2_HQ( S->sIIR, &buf[ RESAMPLER_ORDER_FIR_12 ], in, nSamplesIn );

        max_index_Q16 = silk_LSHIFT32( nSamplesIn, 16 + 1 );         /* + 1 because 2x upsampling */
        out = silk_resampler_private_IIR_FIR_INTERPOL( out, buf, max_index_Q16, index_increment_Q16 );
        in += nSamplesIn;
        inLen -= nSamplesIn;

        if( inLen > 0 ) {
            /* More iterations to do; copy last part of filtered signal to beginning of buffer */
            silk_memcpy( buf, &buf[ nSamplesIn << 1 ], RESAMPLER_ORDER_FIR_12 * sizeof( opus_int16 ) );
        } else {
            break;
        }
    }

    /* Copy last part of filtered signal to the state for the next call */
    silk_memcpy( S->sFIR.i16, &buf[ nSamplesIn << 1 ], RESAMPLER_ORDER_FIR_12 * sizeof( opus_int16 ) );
    RESTORE_STACK;
}
