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

#include "main.h"

/* shell coder; pulse-subframe length is hardcoded */

static OPUS_INLINE void combine_pulses(
    opus_int         *out,   /* O    combined pulses vector [len] */
    const opus_int   *in,    /* I    input vector       [2 * len] */
    const opus_int   len     /* I    number of OUTPUT samples     */
)
{
    opus_int k;
    for( k = 0; k < len; k++ ) {
        out[ k ] = in[ 2 * k ] + in[ 2 * k + 1 ];
    }
}

static OPUS_INLINE void encode_split(
    ec_enc                      *psRangeEnc,    /* I/O  compressor data structure                   */
    const opus_int              p_child1,       /* I    pulse amplitude of first child subframe     */
    const opus_int              p,              /* I    pulse amplitude of current subframe         */
    const opus_uint8            *shell_table    /* I    table of shell cdfs                         */
)
{
    if( p > 0 ) {
        ec_enc_icdf( psRangeEnc, p_child1, &shell_table[ silk_shell_code_table_offsets[ p ] ], 8 );
    }
}

/* Shell encoder, operates on one shell code frame of 16 pulses */
void silk_shell_encoder(
    ec_enc                      *psRangeEnc,                    /* I/O  compressor data structure                   */
    const opus_int              *pulses0                        /* I    data: nonnegative pulse amplitudes          */
)
{
    opus_int pulses1[ 8 ], pulses2[ 4 ], pulses3[ 2 ], pulses4[ 1 ];

    /* this function operates on one shell code frame of 16 pulses */
    silk_assert( SHELL_CODEC_FRAME_LENGTH == 16 );

    /* tree representation per pulse-subframe */
    combine_pulses( pulses1, pulses0, 8 );
    combine_pulses( pulses2, pulses1, 4 );
    combine_pulses( pulses3, pulses2, 2 );
    combine_pulses( pulses4, pulses3, 1 );

    encode_split( psRangeEnc, pulses3[  0 ], pulses4[ 0 ], silk_shell_code_table3 );

    encode_split( psRangeEnc, pulses2[  0 ], pulses3[ 0 ], silk_shell_code_table2 );

    encode_split( psRangeEnc, pulses1[  0 ], pulses2[ 0 ], silk_shell_code_table1 );
    encode_split( psRangeEnc, pulses0[  0 ], pulses1[ 0 ], silk_shell_code_table0 );
    encode_split( psRangeEnc, pulses0[  2 ], pulses1[ 1 ], silk_shell_code_table0 );

    encode_split( psRangeEnc, pulses1[  2 ], pulses2[ 1 ], silk_shell_code_table1 );
    encode_split( psRangeEnc, pulses0[  4 ], pulses1[ 2 ], silk_shell_code_table0 );
    encode_split( psRangeEnc, pulses0[  6 ], pulses1[ 3 ], silk_shell_code_table0 );

    encode_split( psRangeEnc, pulses2[  2 ], pulses3[ 1 ], silk_shell_code_table2 );

    encode_split( psRangeEnc, pulses1[  4 ], pulses2[ 2 ], silk_shell_code_table1 );
    encode_split( psRangeEnc, pulses0[  8 ], pulses1[ 4 ], silk_shell_code_table0 );
    encode_split( psRangeEnc, pulses0[ 10 ], pulses1[ 5 ], silk_shell_code_table0 );

    encode_split( psRangeEnc, pulses1[  6 ], pulses2[ 3 ], silk_shell_code_table1 );
    encode_split( psRangeEnc, pulses0[ 12 ], pulses1[ 6 ], silk_shell_code_table0 );
    encode_split( psRangeEnc, pulses0[ 14 ], pulses1[ 7 ], silk_shell_code_table0 );
}


/* An empty subtree consumes no range symbols. A subtree with one pulse
   consumes one binary symbol per level, from the root to the occupied
   leaf. A decoded 1 places the pulse in the left half of that level. */
static OPUS_INLINE void decode_sparse( opus_int16 *out, ec_dec *dec, int p, int width )
{
    int pos = width - 1;
    silk_memset( out, 0, width * sizeof( *out ) );
    if( p == 0 ) return;
    /* For p == 1, silk_shell_code_table_offsets[ 1 ] is zero. */
    if( width == 16 ) pos -= 8 * ec_dec_icdf_binary( dec, silk_shell_code_table3[ 0 ] );
    if( width >= 8 )  pos -= 4 * ec_dec_icdf_binary( dec, silk_shell_code_table2[ 0 ] );
    pos -= 2 * ec_dec_icdf_binary( dec, silk_shell_code_table1[ 0 ] );
    pos -= ec_dec_icdf_binary( dec, silk_shell_code_table0[ 0 ] );
    out[ pos ] = 1;
}

static OPUS_INLINE void decode_pair( opus_int16 *out, ec_dec *dec, int p )
{
    int left = 0;
    if( p == 1 ) {
        left = ec_dec_icdf_binary( dec, silk_shell_code_table0[ 0 ] );
    } else if( p > 1 ) {
        left = ec_dec_icdf( dec, silk_shell_code_table0 + silk_shell_code_table_offsets[ p ], 8 );
    }
    out[ 0 ] = (opus_int16)left;
    out[ 1 ] = (opus_int16)( p - left );
}

static OPUS_INLINE void decode_four( opus_int16 *out, ec_dec *dec, int p )
{
    if( p <= 1 ) {
        decode_sparse( out, dec, p, 4 );
    } else {
        int left = ec_dec_icdf( dec, silk_shell_code_table1 + silk_shell_code_table_offsets[ p ], 8 );
        decode_pair( out,     dec, left );
        decode_pair( out + 2, dec, p - left );
    }
}

static OPUS_INLINE void decode_eight( opus_int16 *out, ec_dec *dec, int p )
{
    if( p <= 1 ) {
        decode_sparse( out, dec, p, 8 );
    } else {
        int left = ec_dec_icdf( dec, silk_shell_code_table2 + silk_shell_code_table_offsets[ p ], 8 );
        decode_four( out,     dec, left );
        decode_four( out + 4, dec, p - left );
    }
}

/* Shell decoder, operates on one shell code frame of 16 pulses */
void silk_shell_decoder(
    opus_int16                  *pulses0,                       /* O    data: nonnegative pulse amplitudes          */
    ec_dec                      *psRangeDec,                    /* I/O  Compressor data structure                   */
    const opus_int              pulses4                         /* I    number of pulses per pulse-subframe         */
)
{
    silk_assert( SHELL_CODEC_FRAME_LENGTH == 16 );
    if( pulses4 <= 1 ) {
        decode_sparse( pulses0, psRangeDec, pulses4, 16 );
    } else {
        /* Keep the depth-first order of the bitstream, left subtree first. */
        int left = ec_dec_icdf( psRangeDec, silk_shell_code_table3 + silk_shell_code_table_offsets[ pulses4 ], 8 );
        decode_eight( pulses0,     psRangeDec, left );
        decode_eight( pulses0 + 8, psRangeDec, pulses4 - left );
    }
}
