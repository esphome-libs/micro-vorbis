/********************************************************************
 *                                                                  *
 * THIS FILE IS PART OF THE OggVorbis 'TREMOR' CODEC SOURCE CODE.   *
 *                                                                  *
 * USE, DISTRIBUTION AND REPRODUCTION OF THIS LIBRARY SOURCE IS     *
 * GOVERNED BY A BSD-STYLE SOURCE LICENSE INCLUDED WITH THIS SOURCE *
 * IN 'COPYING'. PLEASE READ THESE TERMS BEFORE DISTRIBUTING.       *
 *                                                                  *
 * THE OggVorbis 'TREMOR' SOURCE CODE IS (C) COPYRIGHT 1994-2002    *
 * BY THE Xiph.Org FOUNDATION http://www.xiph.org/                  *
 *                                                                  *
 ********************************************************************

 function: normalized modified discrete cosine transform
           power of two length transform only [64 <= n ]
 last mod: $Id$

 Original algorithm adapted long ago from _The use of multirate filter
 banks for coding of high quality digital audio_, by T. Sporer,
 K. Brandenburg and B. Edler, collection of the European Signal
 Processing Conference (EUSIPCO), Amsterdam, June 1992, Vol.1, pp
 211-214

 The below code implements an algorithm that no longer looks much like
 that presented in the paper, but the basic structure remains if you
 dig deep enough to see it.

 This module DOES NOT INCLUDE code to generate/apply the window
 function.  Everybody has their own weird favorite including me... I
 happen to like the properties of y=sin(.5PI*sin^2(x)), but others may
 vehemently disagree.

 ********************************************************************/

/********************************************************************
 *                                                                  *
 * MODIFIED 2026 BY KEVIN AHRENDT FOR microVorbis.                  *
 *                                                                  *
 * MODIFICATIONS ARE LICENSED UNDER THE SAME BSD-3-CLAUSE TERMS     *
 * AS THE ORIGINAL; SEE 'COPYING'. SEE 'src/tremor/CHANGES.md'      *
 * FOR DETAILS OF THE CHANGES.                                      *
 *                                                                  *
 ********************************************************************/

#include "ivorbiscodec.h"
#include "codebook.h"
#include "misc.h"
#include "mdct.h"
#include "mdct_lookup.h"

/* 6-bit reversal, used by mdct_bitreverse below */
static const unsigned char bitrev6[64]={
   0,32,16,48, 8,40,24,56, 4,36,20,52,12,44,28,60,
   2,34,18,50,10,42,26,58, 6,38,22,54,14,46,30,62,
   1,33,17,49, 9,41,25,57, 5,37,21,53,13,45,29,61,
   3,35,19,51,11,43,27,59, 7,39,23,55,15,47,31,63
};

/* ====================================================================
 * Lowmem half-block backward MDCT. Operates on n/2 values in place and
 * defers the final deinterleave/expansion + windowing/overlap-add to
 * mdct_unroll_lap(), which runs at PCM readout time against a half-block
 * work buffer and a quarter-block mdctright tail (see ivorbiscodec.h).
 * ==================================================================== */

/* Unbiased cross products for presymmetry and the generic butterfly.
   XPROD31/XNPROD31 floor every product, so the sum output of each pair
   is low by 1 LSB on average (the difference output's two errors
   cancel). Those biased outputs feed the transform's DC path, where the
   bias of every input adds up: on a dense spectrum it puts a fixed
   offset of about n/1365 16-bit LSB (6 LSB at n=8192) on the two samples
   at the middle of each long-long overlap. Here the sum is computed as
   floor(a*t) - floor(b*-v), a floor plus a ceiling, whose errors cancel
   on average and which is still exact for zero products. The data
   operands are doubled before MULT32 instead of doubling its result, so
   each product keeps one more bit; that needs |a|,|b| < 2^30 (64x full
   scale), which a valid stream stays far below. Costs one negate per
   twiddle pair. */
STIN void XPROD31_U(ogg_int32_t a, ogg_int32_t b,
                    ogg_int32_t t, ogg_int32_t v,
                    ogg_int32_t *x, ogg_int32_t *y){
  ogg_int32_t a2=(ogg_int32_t)((ogg_uint32_t)a<<1);
  ogg_int32_t b2=(ogg_int32_t)((ogg_uint32_t)b<<1);
  *x = MULT32(a2,t) - MULT32(b2,-v);
  *y = MULT32(b2,t) - MULT32(a2,v);
}

STIN void XNPROD31_U(ogg_int32_t a, ogg_int32_t b,
                     ogg_int32_t t, ogg_int32_t v,
                     ogg_int32_t *x, ogg_int32_t *y){
  ogg_int32_t a2=(ogg_int32_t)((ogg_uint32_t)a<<1);
  ogg_int32_t b2=(ogg_int32_t)((ogg_uint32_t)b<<1);
  *x = MULT32(a2,t) - MULT32(b2,v);
  *y = MULT32(b2,t) - MULT32(a2,-v);
}

STIN void presymmetry(DATA_TYPE *in,int n2,int step){
  DATA_TYPE *aX;
  DATA_TYPE *bX;
  const LOOKUP_T *T;
  int n4=n2>>1;
  int k;

  aX            = in+n2-3;
  T             = sincos_lookup0;

  /* Each pass covers n4 values, four at a time. Counted for the same reason as
     in mdct_butterfly_generic. */
  k=n4>>2;
  do{
    REG_TYPE  r0= aX[0];
    REG_TYPE  r2= aX[2];
    XPROD31_U( r0, r2, T[0], T[1], &aX[0], &aX[2] ); T+=step;
    aX-=4;
  }while(--k);
  k=n4>>2;
  do{
    REG_TYPE  r0= aX[0];
    REG_TYPE  r2= aX[2];
    XPROD31_U( r0, r2, T[1], T[0], &aX[0], &aX[2] ); T-=step;
    aX-=4;
  }while(--k);

  aX            = in+n2-4;
  bX            = in;
  T             = sincos_lookup0;
  k=n4>>2;
  do{
    REG_TYPE  ri0= aX[0];
    REG_TYPE  ri2= aX[2];
    REG_TYPE  ro0= bX[0];
    REG_TYPE  ro2= bX[2];

    XNPROD31_U( ro2, ro0, T[1], T[0], &aX[0], &aX[2] ); T+=step;
    XNPROD31_U( ri2, ri0, T[0], T[1], &bX[0], &bX[2] );

    aX-=4;
    bX+=4;
  }while(--k);

}

/* 8 point butterfly (in place) */
STIN void mdct_butterfly_8(DATA_TYPE *x){

  REG_TYPE r0   = x[0] + x[1];
  REG_TYPE r1   = x[0] - x[1];
  REG_TYPE r2   = x[2] + x[3];
  REG_TYPE r3   = x[2] - x[3];
  REG_TYPE r4   = x[4] + x[5];
  REG_TYPE r5   = x[4] - x[5];
  REG_TYPE r6   = x[6] + x[7];
  REG_TYPE r7   = x[6] - x[7];

	   x[0] = r5   + r3;
	   x[1] = r7   - r1;
	   x[2] = r5   - r3;
	   x[3] = r7   + r1;
           x[4] = r4   - r0;
	   x[5] = r6   - r2;
           x[6] = r4   + r0;
	   x[7] = r6   + r2;
	   MB();
}

/* 16 point butterfly (in place, 4 register) */
STIN void mdct_butterfly_16(DATA_TYPE *x){

  REG_TYPE r0, r1, r2, r3;

	   r0 = x[ 8] - x[ 9]; x[ 8] += x[ 9];
	   r1 = x[10] - x[11]; x[10] += x[11];
	   r2 = x[ 1] - x[ 0]; x[ 9]  = x[ 1] + x[0];
	   r3 = x[ 3] - x[ 2]; x[11]  = x[ 3] + x[2];
	   x[ 0] = MULT31((r0 - r1) , cPI2_8);
	   x[ 1] = MULT31((r2 + r3) , cPI2_8);
	   x[ 2] = MULT31((r0 + r1) , cPI2_8);
	   x[ 3] = MULT31((r3 - r2) , cPI2_8);
	   MB();

	   r2 = x[12] - x[13]; x[12] += x[13];
	   r3 = x[14] - x[15]; x[14] += x[15];
	   r0 = x[ 4] - x[ 5]; x[13]  = x[ 5] + x[ 4];
	   r1 = x[ 7] - x[ 6]; x[15]  = x[ 7] + x[ 6];
	   x[ 4] = r2; x[ 5] = r1;
	   x[ 6] = r3; x[ 7] = r0;
	   MB();

	   mdct_butterfly_8(x);
	   mdct_butterfly_8(x+8);
}

/* 32 point butterfly (in place, 4 register) */
STIN void mdct_butterfly_32(DATA_TYPE *x){

  REG_TYPE r0, r1, r2, r3;

	   r0 = x[16] - x[17]; x[16] += x[17];
	   r1 = x[18] - x[19]; x[18] += x[19];
	   r2 = x[ 1] - x[ 0]; x[17]  = x[ 1] + x[ 0];
	   r3 = x[ 3] - x[ 2]; x[19]  = x[ 3] + x[ 2];
	   XNPROD31( r0, r1, cPI3_8, cPI1_8, &x[ 0], &x[ 2] );
	   XPROD31 ( r2, r3, cPI1_8, cPI3_8, &x[ 1], &x[ 3] );
	   MB();

	   r0 = x[20] - x[21]; x[20] += x[21];
	   r1 = x[22] - x[23]; x[22] += x[23];
	   r2 = x[ 5] - x[ 4]; x[21]  = x[ 5] + x[ 4];
	   r3 = x[ 7] - x[ 6]; x[23]  = x[ 7] + x[ 6];
	   x[ 4] = MULT31((r0 - r1) , cPI2_8);
	   x[ 5] = MULT31((r3 + r2) , cPI2_8);
	   x[ 6] = MULT31((r0 + r1) , cPI2_8);
	   x[ 7] = MULT31((r3 - r2) , cPI2_8);
	   MB();

	   r0 = x[24] - x[25]; x[24] += x[25];
	   r1 = x[26] - x[27]; x[26] += x[27];
	   r2 = x[ 9] - x[ 8]; x[25]  = x[ 9] + x[ 8];
	   r3 = x[11] - x[10]; x[27]  = x[11] + x[10];
	   XNPROD31( r0, r1, cPI1_8, cPI3_8, &x[ 8], &x[10] );
	   XPROD31 ( r2, r3, cPI3_8, cPI1_8, &x[ 9], &x[11] );
	   MB();

	   r0 = x[28] - x[29]; x[28] += x[29];
	   r1 = x[30] - x[31]; x[30] += x[31];
	   r2 = x[12] - x[13]; x[29]  = x[13] + x[12];
	   r3 = x[15] - x[14]; x[31]  = x[15] + x[14];
	   x[12] = r0; x[13] = r3;
	   x[14] = r1; x[15] = r2;
	   MB();

	   mdct_butterfly_16(x);
	   mdct_butterfly_16(x+16);
}

/* N/stage point generic N stage butterfly (in place, 2 register) */
STIN void mdct_butterfly_generic(DATA_TYPE *x,int points,int step){

  const LOOKUP_T *T  = sincos_lookup0;
  DATA_TYPE *x1  = x + points - 4;
  DATA_TYPE *x2  = x + (points>>1) - 4;
  REG_TYPE   r0, r1, r2, r3;
  int        k;

  /* Each half walks T across the 1024-entry table, so it runs 1024/step
     times (step is a power of two from 4 to 256). Counting iterations
     instead of comparing T against the table end lets GCC emit an Xtensa
     zero-overhead loop and frees a register, which keeps the extra live
     value of XPROD31_U from spilling elsewhere in mdct_backward. */
  k = 1024/step;
  do{
    r0 = x1[0] - x1[1]; x1[0] += x1[1];
    r1 = x1[3] - x1[2]; x1[2] += x1[3];
    r2 = x2[1] - x2[0]; x1[1]  = x2[1] + x2[0];
    r3 = x2[3] - x2[2]; x1[3]  = x2[3] + x2[2];
    XPROD31_U( r1, r0, T[0], T[1], &x2[0], &x2[2] );
    XPROD31_U( r2, r3, T[0], T[1], &x2[1], &x2[3] ); T+=step;
    x1-=4;
    x2-=4;
  }while(--k);
  k = 1024/step;
  do{
    r0 = x1[0] - x1[1]; x1[0] += x1[1];
    r1 = x1[2] - x1[3]; x1[2] += x1[3];
    r2 = x2[0] - x2[1]; x1[1]  = x2[1] + x2[0];
    r3 = x2[3] - x2[2]; x1[3]  = x2[3] + x2[2];
    XNPROD31_U( r0, r1, T[0], T[1], &x2[0], &x2[2] );
    XNPROD31_U( r3, r2, T[0], T[1], &x2[1], &x2[3] ); T-=step;
    x1-=4;
    x2-=4;
  }while(--k);
}

STIN void mdct_butterflies(DATA_TYPE *x,int points,int shift){

  int stages=8-shift;
  int i,j;

  for(i=0;--stages>0;i++){
    for(j=0;j<(1<<i);j++)
      mdct_butterfly_generic(x+(points>>i)*j,points>>i,4<<(i+shift));
  }

  for(j=0;j<points;j+=32)
    mdct_butterfly_32(x+j);
}

/* permutation-only bit-reversal; does not fold in a cross-product
   reconstruction step (the master-shaped pipeline's variant that did was
   removed with mdct_backward_full) */
STIN void mdct_bitreverse(DATA_TYPE *x,int n,int shift){
  int          left  = n>>2;
  int          hi    = 0;
  DATA_TYPE   *w     = x+(n>>1);

  /* Pair i swaps with pair rev12(i)>>(shift+1), and x advances two values per
     pair, so rev12(i)>>shift is its offset in x. The low six bits of i reverse
     into the high half of rev12(i), so its low half is fixed for 64 pairs. */
  do{
    DATA_TYPE *xh    = x+(bitrev6[hi++]>>shift);
    const unsigned char *lo = bitrev6;
    int        k     = left<64?left:64;
    left-=k;

    do{
      DATA_TYPE *xx  = xh+((*lo++<<6)>>shift);
      w-=2;
      if(w>xx){
	REG_TYPE r0=xx[0], r1=xx[1];
	REG_TYPE r2=w[0],  r3=w[1];
	xx[0]=r2;
	xx[1]=r3;
	w[0]=r0;
	w[1]=r1;
      }
    }while(--k);
  }while(left);
}

STIN void mdct_step7(DATA_TYPE *x,int n,int step){
  DATA_TYPE   *w0    = x;
  DATA_TYPE   *w1    = x+(n>>1);
  const LOOKUP_T *T = (step>=4)?(sincos_lookup0+(step>>1)):sincos_lookup1;
  const LOOKUP_T *Ttop  = T+1024;
  REG_TYPE     r0, r1, r2, r3;

  do{
	      w1    -= 2;

              r0     = w0[0]  + w1[0];
              r1     = w1[1]  - w0[1];
	      r2     = MULT32(r0, T[1]) + MULT32(r1, T[0]);
	      r3     = MULT32(r1, T[1]) - MULT32(r0, T[0]);
	      T+=step;

	      r0     = (w0[1] + w1[1])>>1;
              r1     = (w0[0] - w1[0])>>1;
	      w0[0]  = r0     + r2;
	      w0[1]  = r1     + r3;
	      w1[0]  = r0     - r2;
	      w1[1]  = r3     - r1;

	      w0    += 2;
  }while(T<Ttop);
  do{
	      w1    -= 2;

              r0     = w0[0]  + w1[0];
              r1     = w1[1]  - w0[1];
	      T-=step;
	      r2     = MULT32(r0, T[0]) + MULT32(r1, T[1]);
	      r3     = MULT32(r1, T[0]) - MULT32(r0, T[1]);

	      r0     = (w0[1] + w1[1])>>1;
              r1     = (w0[0] - w1[0])>>1;
	      w0[0]  = r0     + r2;
	      w0[1]  = r1     + r3;
	      w1[0]  = r0     - r2;
	      w1[1]  = r3     - r1;

	      w0    += 2;
  }while(w0<w1);
}

STIN void mdct_step8(DATA_TYPE *x, int n, int step){
  const LOOKUP_T *T;
  const LOOKUP_T *V;
  DATA_TYPE *iX =x+(n>>1);
  step>>=2;

  switch(step) {
  default:
    T=(step>=4)?(sincos_lookup0+(step>>1)):sincos_lookup1;
    do{
      REG_TYPE     r0  =  x[0];
      REG_TYPE     r1  = -x[1];
                   XPROD31( r0, r1, T[0], T[1], x, x+1); T+=step;
                   x  +=2;
    }while(x<iX);
    break;

  case 1:
    {
      /* linear interpolation between table values: offset=0.5, step=1 */
      REG_TYPE    t0,t1,v0,v1,r0,r1;
      T         = sincos_lookup0;
      V         = sincos_lookup1;
      t0        = (*T++)>>1;
      t1        = (*T++)>>1;
      do{
	    r0  =  x[0];
	    r1  = -x[1];
	    t0 += (v0 = (*V++)>>1);
	    t1 += (v1 = (*V++)>>1);
	    XPROD31( r0, r1, t0, t1, x, x+1 );

	    r0  =  x[2];
	    r1  = -x[3];
	    v0 += (t0 = (*T++)>>1);
	    v1 += (t1 = (*T++)>>1);
	    XPROD31( r0, r1, v0, v1, x+2, x+3 );

	    x += 4;
      }while(x<iX);
      break;
    }

  case 0:
    {
      /* linear interpolation between table values: offset=0.25, step=0.5 */
      REG_TYPE    t0,t1,v0,v1,q0,q1,r0,r1;
      T         = sincos_lookup0;
      V         = sincos_lookup1;
      t0        = *T++;
      t1        = *T++;
      do{


	v0  = *V++;
	v1  = *V++;
	t0 +=  (q0 = (v0-t0)>>2);
	t1 +=  (q1 = (v1-t1)>>2);
	r0  =  x[0];
	r1  = -x[1];
	XPROD31( r0, r1, t0, t1, x, x+1 );
	t0  = v0-q0;
	t1  = v1-q1;
	r0  =  x[2];
	r1  = -x[3];
	XPROD31( r0, r1, t0, t1, x+2, x+3 );

	t0  = *T++;
	t1  = *T++;
	v0 += (q0 = (t0-v0)>>2);
	v1 += (q1 = (t1-v1)>>2);
	r0  =  x[4];
	r1  = -x[5];
	XPROD31( r0, r1, v0, v1, x+4, x+5 );
	v0  = t0-q0;
	v1  = t1-q1;
	r0  =  x[6];
	r1  = -x[7];
	/* upstream lowmem reads x+5,x+6 here, colliding with the pair
	   above and corrupting n=8192 blocks; fixed to x+6,x+7 */
	XPROD31( r0, r1, v0, v1, x+6, x+7 );

	x+=8;
      }while(x<iX);
      break;
    }
  }
}

/* partial; doesn't perform last-step deinterleave/unrolling.  That
   can be done more efficiently during pcm output */
void mdct_backward(int n, DATA_TYPE *in){
  int shift;
  int step;

  for (shift=4;!(n&(1<<shift));shift++);
  shift=13-shift;
  step=2<<shift;

  presymmetry(in,n>>1,step);
  mdct_butterflies(in,n>>1,shift);
  mdct_bitreverse(in,n,shift);
  mdct_step7(in,n,step);
  mdct_step8(in,n,step);
}

void mdct_shift_right(int n, DATA_TYPE *in, DATA_TYPE *right){
  int i;
  n>>=2;
  in+=1;

  for(i=0;i<n;i++)
    right[i]=in[i<<1];
}

/* Round an s7.24 sample to nearest and clip it to 16 bits. The bias is added
   as unsigned so that a near-INT32_MAX sample from a malformed stream wraps
   instead of overflowing. Plain compares, not Xtensa `clamps`: inline asm in
   the loops below would keep GCC from using zero-overhead loops. */
STIN ogg_int16_t pcm16(ogg_int32_t x){
  x=(ogg_int32_t)((ogg_uint32_t)x+(1<<8))>>9;
  if(x>32767)x=32767;
  if(x<-32768)x=-32768;
  return (ogg_int16_t)x;
}

/* reconstruction + window + overlap-add, rounded to 16-bit PCM */
void mdct_unroll_lap(int n0,int n1,
		     int lW,int W,
		     DATA_TYPE *in,
		     DATA_TYPE *right,
		     const LOOKUP_T *w0,
		     const LOOKUP_T *w1,
		     ogg_int16_t *out,
		     int step,
		     int start, /* samples, this frame */
		     int end    /* samples, this frame */){

  DATA_TYPE *l=in+(W&&lW ? n1>>1 : n0>>1);
  DATA_TYPE *r=right+(lW ? n1>>2 : n0>>2);
  const LOOKUP_T *wR=(W && lW ? w1+(n1>>1) : w0+(n0>>1));
  const LOOKUP_T *wL=(W && lW ? w1         : w0        );

  int preLap=(lW && !W ? (n1>>2)-(n0>>2) : 0 );
  int halfLap=(lW && W ? (n1>>2) : (n0>>2) );
  int postLap=(!lW && W ? (n1>>2)-(n0>>2) : 0 );
  int n,off,k;

  /* preceding direct-copy lapping from previous frame, if any */
  if(preLap){
    n      = (end<preLap?end:preLap);
    off    = (start<preLap?start:preLap);
    r     -= off;
    start -= off;
    end   -= n;
    for(k=n-off;k>0;k--){
      *out = pcm16(*--r);
      out+=step;
    }
  }

  /* cross-lap; two halves due to wrap-around */
  n      = (end<halfLap?end:halfLap);
  off    = (start<halfLap?start:halfLap);
  r     -= off;
  l     -= off*2;
  start -= off;
  wR    -= off;
  wL    += off;
  end   -= n;
  for(k=n-off;k>0;k--){
    l-=2;
    *out = pcm16(MULT31(*--r,*--wR) + MULT31(*l,*wL++));
    out+=step;
  }

  n      = (end<halfLap?end:halfLap);
  off    = (start<halfLap?start:halfLap);
  r     += off;
  l     += off*2;
  start -= off;
  end   -= n;
  wR    -= off;
  wL    += off;
  for(k=n-off;k>0;k--){
    /* MULT31 truncates, so -MULT31(l,w) != MULT31(-l,w); negate the
       sample before the multiply to match the master pipeline's rounding */
    *out = pcm16(MULT31(*r++,*--wR) + MULT31(-*l,*wL++));
    out+=step;
    l+=2;
  }

  /* trailing direct-copy region of this frame's own block, if any: the
     long block extends past the short previous block's overlap, so these
     samples have no lap partner and take no window */
  if(postLap){
    n      = (end<postLap?end:postLap);
    off    = (start<postLap?start:postLap);
    l     += off*2;
    for(k=n-off;k>0;k--){
      *out = pcm16(-*l);
      out+=step;
      l+=2;
    }
  }
}
