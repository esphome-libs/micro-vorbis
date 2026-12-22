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

 function: basic codebook pack/unpack/code/decode operations
           (lowmem version: single-step unpack with compact binary tree)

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

#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <ogg/ogg.h>
#include "ivorbiscodec.h"
#include "codebook.h"
#include "codec_internal.h"
#include "misc.h"
#include "os.h"


/* oggpack_eop is not available in standard libogg; emulate it. Correct
   semantics: "did a read/adv run PAST the end of the packet" (an overrun),
   NOT "are there any bits left". In this folded bitwise.c an overrun is
   signalled by ptr==NULL (set by oggpack_read/oggpack_adv on overflow); a read
   that lands exactly on the end leaves ptr valid. The earlier emulation
   (oggpack_look(b,1)<0) instead reported "no bits left", which wrongly flags eop
   on exact bit exhaustion and discards a final, validly-decoded value; that
   dropped the last residue coefficient of any packet ending on an exact bit
   boundary, corrupting dense/loud blocks via the IMDCT. All callers (residue
   decode + the header-parse truncation checks) want overrun semantics. */
static inline int oggpack_eop(oggpack_buffer *b){
  return (b->ptr == NULL) ? -1 : 0;
}

/* Force the end-of-packet (overrun) sentinel, mirroring the state that
   bitwise.c's oggpack_read/oggpack_adv set on overflow. Used where the
   decoder must signal a corrupt packet but no read actually overran the
   buffer, so oggpack_eop would otherwise report "no overrun". */
static inline void oggpack_seteop(oggpack_buffer *b){
  b->ptr=NULL;
  b->endbyte=b->storage;
  b->endbit=1;
}

/**** pack/unpack helpers ******************************************/
int _ilog(unsigned int v){
  int ret=0;
  while(v){
    ret++;
    v>>=1;
  }
  return(ret);
}

static ogg_uint32_t decpack(long entry,long used_entry,long quantvals,
			    codebook *b,oggpack_buffer *opb,int maptype){
  ogg_uint32_t ret=0;
  int j;

  switch(b->dec_type){

  case 0:
    return (ogg_uint32_t)entry;

  case 1:
    if(maptype==1){
      /* vals are already read into temporary column vector here */
      for(j=0;j<b->dim;j++){
	ogg_uint32_t off=entry%quantvals;
	entry/=quantvals;
	ret|=((ogg_uint16_t *)(b->q_val))[off]<<(b->q_bits*j);
      }
    }else{
      for(j=0;j<b->dim;j++)
	/* oggpack_read returns -1L at EOP; cast to unsigned so the shift is
	   well-defined (shift-of-negative is UB) */
	ret|=(ogg_uint32_t)oggpack_read(opb,b->q_bits)<<(b->q_bits*j);
    }
    return ret;

  case 2:
    for(j=0;j<b->dim;j++){
      ogg_uint32_t off=entry%quantvals;
      entry/=quantvals;
      ret|=off<<(b->q_pack*j);
    }
    return ret;

  case 3:
    return (ogg_uint32_t)used_entry;

  }
  return 0; /* silence compiler */
}

/* 32 bit float (not IEEE; nonnormalized mantissa +
   biased exponent) : neeeeeee eeemmmmm mmmmmmmm mmmmmmmm
   Why not IEEE?  It's just not that important here. */

static ogg_int32_t _float32_unpack(long val,int *point){
  long   mant=val&0x1fffff;
  int    sign=val&0x80000000;

  *point=((val&0x7fe00000L)>>21)-788;

  if(mant){
    while(!(mant&0x40000000)){
      mant<<=1;
      *point-=1;
    }
    if(sign)mant= -mant;
  }else{
    /* value 0; decode_map_ctx_init ignores the point of a zero value */
    *point=-9999;
  }
  return mant;
}

/* choose the smallest supported node size that fits our decode table.
   Legal bytewidths are 1/1 1/2 2/2 2/4 4/4 */
static int _determine_node_bytes(long used, int leafwidth){

  /* special case small books to size 4 to avoid multiple special
     cases in repack */
  if(used<2)
    return 4;

  if(leafwidth==3)leafwidth=4;
  if(_ilog(3*used-6)+1 <= leafwidth*4)
    return leafwidth/2?leafwidth/2:1;
  return leafwidth;
}

/* convenience/clarity; leaves are specified as multiple of node word
   size (1 or 2) */
static int _determine_leaf_words(int nodeb, int leafwidth){
  if(leafwidth>nodeb)return 2;
  return 1;
}

/* given a list of word lengths, number of used entries, and byte
   width of a leaf, generate the decode table */
static int _make_words(char *l,long n,ogg_uint32_t *r,long rn,long quantvals,
		       codebook *b, oggpack_buffer *opb,int maptype){
  long i,j,count=0;
  long top=0;
  ogg_uint32_t marker[33];

  if(n<2){
    r[0]=0x80000000;
  }else{
    memset(marker,0,sizeof(marker));

    for(i=0;i<n;i++){
      long length=l[i];
      if(length){
	ogg_uint32_t entry=marker[length];
	long chase=0;
	if(count && !entry)return -1; /* overpopulated tree! */

	/* chase the tree as far as it's already populated, fill in past */
	for(j=0;j<length-1;j++){
	  int bit=(entry>>(length-j-1))&1;
	  /* bounds guard: a sparse/malformed lengthlist can grow the tree
	     past the slots allocated by the caller (rn). chase*2+1 is the
	     largest index touched below; reject corrupt books. */
	  if(chase*2+1>=rn)return -1;
	  if(chase>=top){
	    top++;
	    r[chase*2]=top;
	    r[chase*2+1]=0;
	  }else
	    if(!r[chase*2+bit])
	      r[chase*2+bit]=top;
	  chase=r[chase*2+bit];
	}
	{
	  int bit=(entry>>(length-j-1))&1;
	  if(chase*2+1>=rn)return -1;
	  if(chase>=top){
	    top++;
	    r[chase*2+1]=0;
	  }
	  r[chase*2+bit]= decpack(i,count++,quantvals,b,opb,maptype) |
	    0x80000000;
	}

	/* Look to see if the next shorter marker points to the node
	   above. if so, update it and repeat.  */
	for(j=length;j>0;j--){
	  if(marker[j]&1){
	    marker[j]=marker[j-1]<<1;
	    break;
	  }
	  marker[j]++;
	}

	/* prune the tree; the implicit invariant says all the longer
	   markers were dangling from our just-taken node.  Dangle them
	   from our *new* node. */
	for(j=length+1;j<33;j++)
	  if((marker[j]>>1) == entry){
	    entry=marker[j];
	    marker[j]=marker[j-1]<<1;
	  }else
	    break;
      }
    }

    /* reject an underpopulated tree.  Its unfilled child slots stay 0,
       so they point back at the root; decode_packed_entry_number can then
       loop on that cycle, use up the dec_maxlength bits without hitting a
       leaf, and return a bad entry with EOP unset (which decode_map_entry
       can't catch).  One used entry is the exception: a single codeword
       that needn't fill the tree.  master's sharedbook.c had this check;
       the lowmem rewrite dropped it. */
    if(count!=1){
      for(i=1;i<33;i++)
        if(marker[i]&(0xffffffffUL>>(32-i)))
          return -1; /* underpopulated tree! */
    }
  }

  return 0;
}

/* work is the caller's scratch for the unpacked tree, used_entries*2-2 words;
   it is unused (and may be NULL) when dec_nodeb==4, which builds the tree in
   place. */
static int _make_decode_table(vorbis_info *vi,codebook *s,char *lengthlist,
			      long quantvals,oggpack_buffer *opb,int maptype,
			      ogg_uint32_t *work){
  int i;

  if(s->dec_nodeb==4){
    s->dec_table=_vorbis_book_alloc(vi,(s->used_entries*2+1)*(long)sizeof(*work));
    /* +1 (rather than -2) is to accommodate 0 and 1 sized books,
       which are specialcased to nodeb==4 */
    if(!s->dec_table)return 1;
    if(_make_words(lengthlist,s->entries,
		   s->dec_table,s->used_entries*2+1,quantvals,s,opb,maptype))return 1;

    return 0;
  }

  if(_make_words(lengthlist,s->entries,work,s->used_entries*2-2,quantvals,s,opb,maptype))
    return 1;
  s->dec_table=_vorbis_book_alloc(vi,(s->used_entries*(s->dec_leafw+1)-2)*
				  (long)s->dec_nodeb);
  if(!s->dec_table)
    return 1;

  if(s->dec_leafw==1){
    switch(s->dec_nodeb){
    case 1:
      for(i=0;i<s->used_entries*2-2;i++)
	  ((unsigned char *)s->dec_table)[i]=
	    ((work[i] & 0x80000000UL) >> 24) | work[i];
      break;
    case 2:
      for(i=0;i<s->used_entries*2-2;i++)
	  ((ogg_uint16_t *)s->dec_table)[i]=
	    ((work[i] & 0x80000000UL) >> 16) | work[i];
      break;
    }

  }else{
    /* more complex; we have to do a two-pass repack that updates the
       node indexing. */
    long top=s->used_entries*3-2;
    if(s->dec_nodeb==1){
      unsigned char *out=(unsigned char *)s->dec_table;

      for(i=s->used_entries*2-4;i>=0;i-=2){
	if(work[i]&0x80000000UL){
	  if(work[i+1]&0x80000000UL){
	    top-=4;
	    out[top]=(work[i]>>8 & 0x7f)|0x80;
	    out[top+1]=(work[i+1]>>8 & 0x7f)|0x80;
	    out[top+2]=work[i] & 0xff;
	    out[top+3]=work[i+1] & 0xff;
	  }else{
	    top-=3;
	    out[top]=(work[i]>>8 & 0x7f)|0x80;
	    out[top+1]=work[work[i+1]*2];
	    out[top+2]=work[i] & 0xff;
	  }
	}else{
	  if(work[i+1]&0x80000000UL){
	    top-=3;
	    out[top]=work[work[i]*2];
	    out[top+1]=(work[i+1]>>8 & 0x7f)|0x80;
	    out[top+2]=work[i+1] & 0xff;
	  }else{
	    top-=2;
	    out[top]=work[work[i]*2];
	    out[top+1]=work[work[i+1]*2];
	  }
	}
	work[i]=top;
      }
    }else{
      ogg_uint16_t *out=(ogg_uint16_t *)s->dec_table;
      for(i=s->used_entries*2-4;i>=0;i-=2){
	if(work[i]&0x80000000UL){
	  if(work[i+1]&0x80000000UL){
	    top-=4;
	    out[top]=(work[i]>>16 & 0x7fff)|0x8000;
	    out[top+1]=(work[i+1]>>16 & 0x7fff)|0x8000;
	    out[top+2]=work[i] & 0xffff;
	    out[top+3]=work[i+1] & 0xffff;
	  }else{
	    top-=3;
	    out[top]=(work[i]>>16 & 0x7fff)|0x8000;
	    out[top+1]=work[work[i+1]*2];
	    out[top+2]=work[i] & 0xffff;
	  }
	}else{
	  if(work[i+1]&0x80000000UL){
	    top-=3;
	    out[top]=work[work[i]*2];
	    out[top+1]=(work[i+1]>>16 & 0x7fff)|0x8000;
	    out[top+2]=work[i+1] & 0xffff;
	  }else{
	    top-=2;
	    out[top]=work[work[i]*2];
	    out[top+1]=work[work[i+1]*2];
	  }
	}
	work[i]=top;
      }
    }
  }

  return 0;
}

/* most of the time, entries%dimensions == 0, but we need to be
   well defined.  We define that the possible vales at each
   scalar is values == entries/dim.  If entries%dim != 0, we'll
   have 'too few' values (values*dim<entries), which means that
   we'll have 'left over' entries; left over entries use zeroed
   values (and are wasted).  So don't generate codebooks like
   that */
/* there might be a straightforward one-line way to do the below
   that's portable and totally safe against roundoff, but I haven't
   thought of it.  Therefore, we opt on the side of caution */
static long _book_maptype1_quantvals(codebook *b){
  /* get us a starting hint, we'll polish it below */
  int bits=_ilog(b->entries);
  int vals;

  /* a corrupt book can carry a degenerate dimension or entry count; both
     would make the polishing loop below spin forever */
  if(b->dim<1 || b->entries<1)return 1;

  vals=b->entries>>((bits-1)*(b->dim-1)/b->dim);
  if(vals<1)vals=1;

  while(1){
    long acc=1;
    long acc1=1;
    int i;
    for(i=0;i<b->dim;i++){
      /* acc=vals^dim, acc1=(vals+1)^dim, but saturate at entries+1 so a
         large dim cannot overflow `long` (signed overflow is UB and would
         break the termination test below, hanging the decoder). The
         saturated value preserves the acc<=entries / acc1>entries tests, so
         the returned vals is identical to the unsaturated computation for
         any well-formed book. */
      acc  = (acc  > b->entries/vals)     ? b->entries+1 : acc*vals;
      acc1 = (acc1 > b->entries/(vals+1)) ? b->entries+1 : acc1*(vals+1);
      if(acc>b->entries && acc1>b->entries)break; /* both saturated; done */
    }
    if(acc<=b->entries && acc1>b->entries){
      return(vals);
    }else{
      if(acc>b->entries){
        if(vals<=1)return 1; /* cannot shrink further (entries>=1 => 1^dim<=entries) */
        vals--;
      }else{
        vals++;
      }
    }
  }
}

/* microVorbis: each book is built in vi->book_scratch, laid out as the
   lengthlist, then (dec_type 1 of a maptype 1 book only) the quantized
   values, then the decode-tree work array. The buffer is heap memory rather
   than alloca: a crafted book can ask for megabytes (entries is a 24-bit
   field), far past any embedded stack (stack-clash; upstream libvorbis
   28965ede). Reusing one buffer across books replaces three allocations per
   book. */
#define BOOK_SCRATCH_ALIGN 8
static long _book_scratch_round(long bytes){
  return (bytes+BOOK_SCRATCH_ALIGN-1)&~(long)(BOOK_SCRATCH_ALIGN-1);
}

/* Make vi's codebook scratch hold at least `need` bytes, keeping its first
   `keep` bytes. The current buffer (a lent one included) is used while it is
   big enough; otherwise a heap buffer replaces it, sized straight to the hint
   from earlier streams when that is larger, falling back to `need` if the
   hint size can't be allocated. With nothing to keep, an owned buffer is
   freed before the replacement is allocated. A lent buffer is never freed.
   Returns 0, or -1 if the allocation fails. */
static int _book_scratch_reserve(vorbis_info *vi,long keep,long need){
  char *p=NULL;
  long size=need;
  if(need>vi->book_scratch_peak)vi->book_scratch_peak=need;
  if(vi->book_scratch_size>=need)return 0;
  if(keep<=0){
    /* nothing to keep: free an owned buffer before allocating its
       replacement, so the two are never held at once (a lent one is only
       let go) */
    if(vi->book_scratch && !vi->book_scratch_lent)_ogg_free(vi->book_scratch);
    vi->book_scratch=NULL;
    vi->book_scratch_size=0;
    vi->book_scratch_lent=0;
  }
  if(vi->book_scratch_hint>need){
    size=vi->book_scratch_hint;
    p=(char *)_vorbis_setup_malloc(vi,size,0);
  }
  if(!p){
    size=need;
    p=(char *)_vorbis_setup_malloc(vi,size,0);
    if(!p)return -1;
  }
  if(keep>0)memcpy(p,vi->book_scratch,keep);
  if(vi->book_scratch && !vi->book_scratch_lent)_ogg_free(vi->book_scratch);
  vi->book_scratch=p;
  vi->book_scratch_size=size;
  vi->book_scratch_lent=0;
  return 0;
}

/* Reserve room after the lengthlist for qv_bytes of quantized values and the
   book's decode-tree work array (none when dec_nodeb==4), then point
   *lengthlist, *qv and *work into the buffer, which may have moved. */
static int _book_scratch_layout(vorbis_info *vi,codebook *s,long qv_bytes,
				char **lengthlist,void **qv,ogg_uint32_t **work){
  long lbytes=s->entries?s->entries:1;
  long qv_off=_book_scratch_round(lbytes);
  long work_off=_book_scratch_round(qv_off+qv_bytes);
  long work_bytes=s->dec_nodeb==4?0:
    (s->used_entries*2-2)*(long)sizeof(**work);
  char *base;
  if(_book_scratch_reserve(vi,lbytes,work_off+work_bytes))return -1;
  base=(char *)vi->book_scratch;
  *lengthlist=base;
  if(qv)*qv=base+qv_off;
  *work=work_bytes?(ogg_uint32_t *)(base+work_off):NULL;
  return 0;
}

/* microVorbis: dec_table and q_val live in the vorbis_info's book heap and
   packed_first in its table heap, and are released with them, so clearing a book only resets the struct */
void vorbis_book_clear(codebook *b){
  memset(b,0,sizeof(*b));
}

int vorbis_book_unpack(oggpack_buffer *opb,codebook *s,vorbis_info *vi){
  char         *lengthlist=NULL;
  void         *qv=NULL;
  ogg_uint32_t *work=NULL;
  int           quantvals=0;
  long          i,j;
  int           maptype;

  memset(s,0,sizeof(*s));

  /* make sure alignment is correct */
  if(oggpack_read(opb,24)!=0x564342)goto _eofout;

  /* first the basic parameters */
  s->dim=oggpack_read(opb,16);
  s->entries=oggpack_read(opb,24);
  if(s->entries==-1)goto _eofout;

  /* no real encoder emits a zero-dimension book; rejecting it here also
     protects the n/dim divisions on the decode path (res012.c checks the
     groupbook's dim but not the stage books') */
  if(s->dim<1)goto _eofout;

  if(_ilog(s->dim)+_ilog(s->entries)>24)goto _eofout;

  /* codeword ordering.... length ordered or unordered? */
  switch((int)oggpack_read(opb,1)){
  case 0:{
    long unused;
    /* allocated but unused entries? */
    unused=oggpack_read(opb,1);
    if((s->entries*(unused?1:5)+7)>>3>opb->storage-oggpack_bytes(opb))
      goto _eofout;
    /* unordered */
    /* lengthlist goes in the codebook scratch. Reserve >=1 byte:
       entries==0 is a legal 24-bit book that the decode table builder
       accommodates (nodeb==4 special case), but heap_caps_malloc(0) returns
       NULL on ESP-IDF (glibc returns non-NULL), which would otherwise reject
       the book. The read loop below is empty when entries==0. */
    if(_book_scratch_reserve(vi,0,s->entries?s->entries:1))goto _eofout;
    lengthlist=(char *)vi->book_scratch;

    /* allocated but unused entries? */
    if(unused){
      /* yes, unused entries */

      for(i=0;i<s->entries;i++){
	if(oggpack_read(opb,1)){
	  long num=oggpack_read(opb,5);
	  if(num==-1)goto _eofout;
	  lengthlist[i]=num+1;
	  s->used_entries++;
	  if(num+1>s->dec_maxlength)s->dec_maxlength=num+1;
	}else
	  lengthlist[i]=0;
      }
    }else{
      /* all entries used; no tagging */
      s->used_entries=s->entries;
      for(i=0;i<s->entries;i++){
	long num=oggpack_read(opb,5);
	if(num==-1)goto _eofout;
	lengthlist[i]=num+1;
	if(num+1>s->dec_maxlength)s->dec_maxlength=num+1;
      }
    }

    break;
  }
  case 1:
    /* ordered */
    {
      long length=oggpack_read(opb,5)+1;
      if(length==0)goto _eofout;

      s->used_entries=s->entries;
      /* lengthlist in the codebook scratch, >=1 byte (see the unordered
         case above) */
      if(_book_scratch_reserve(vi,0,s->entries?s->entries:1))goto _eofout;
      lengthlist=(char *)vi->book_scratch;

      for(i=0;i<s->entries;){
	long num=oggpack_read(opb,_ilog(s->entries-i));
	if(num==-1)goto _eofout;
	if(length>32 || num>s->entries-i ||
	   (num>0 && (num-1)>>(length>>1)>>((length+1)>>1))>0){
	  goto _errout;
	}
	for(j=0;j<num;j++,i++)
	  lengthlist[i]=length;
	s->dec_maxlength=length;
	length++;
      }
    }
    break;
  default:
    /* EOF */
    goto _eofout;
  }


  /* Do we have a mapping to unpack? */

  if((maptype=oggpack_read(opb,4))>0){
    s->q_min=_float32_unpack(oggpack_read(opb,32),&s->q_minp);
    s->q_del=_float32_unpack(oggpack_read(opb,32),&s->q_delp);
    s->q_bits=oggpack_read(opb,4)+1;
    s->q_seq=oggpack_read(opb,1);

    s->q_del>>=s->q_bits;
    s->q_delp+=s->q_bits;
  }

  switch(maptype){
  case 0:

    /* no mapping; decode type 0 */

    /* how many bytes for the indexing? */
    /* this is the correct boundary here; we lose one bit to
       node/leaf mark */
    s->dec_nodeb=_determine_node_bytes(s->used_entries,_ilog(s->entries)/8+1);
    s->dec_leafw=_determine_leaf_words(s->dec_nodeb,_ilog(s->entries)/8+1);
    s->dec_type=0;

    if(_book_scratch_layout(vi,s,0,&lengthlist,NULL,&work))goto _eofout;
    if(_make_decode_table(vi,s,lengthlist,quantvals,opb,maptype,work)) goto _errout;
    break;

  case 1:

    /* mapping type 1; implicit values by lattice  position */
    quantvals=_book_maptype1_quantvals(s);

    /* dec_type choices here are 1,2; 3 doesn't make sense */
    {
      /* packed values */
      long total1=(s->q_bits*s->dim+8)/8; /* remember flag bit */
      /* vector of column offsets; remember flag bit */
      long total2=(_ilog(quantvals-1)*s->dim+8)/8+(s->q_bits+7)/8;


      if(total1<=4 && total1<=total2){
	/* use dec_type 1: vector of packed values */

	s->dec_type=1;
	s->dec_nodeb=_determine_node_bytes(s->used_entries,
					   (s->q_bits*s->dim+8)/8);
	s->dec_leafw=_determine_leaf_words(s->dec_nodeb,
					   (s->q_bits*s->dim+8)/8);

	/* need quantized values before; only used while building the table,
	   so they go in the codebook scratch. quantvals==entries when dim==1,
	   so a crafted book can ask for megabytes here (see the scratch notes
	   above vorbis_book_clear). decpack reads them through s->q_val. */
	if(_book_scratch_layout(vi,s,(long)sizeof(ogg_uint16_t)*quantvals,
				&lengthlist,&qv,&work))goto _eofout;
	s->q_val=qv;
	for(i=0;i<quantvals;i++)
	  ((ogg_uint16_t *)qv)[i]=oggpack_read(opb,s->q_bits);

	if(oggpack_eop(opb))goto _eofout;

	if(_make_decode_table(vi,s,lengthlist,quantvals,opb,maptype,work))goto _errout;

	/* dec_type 1 packs the values into the table itself; the scratch
	   values are not needed at decode time */
	s->q_val=0;

      }else{
	/* use dec_type 2: packed vector of column offsets */

	/* need quantized values before */
	if(s->q_bits<=8){
	  s->q_val=_vorbis_book_alloc(vi,quantvals);
	  if(!s->q_val)goto _eofout;
	  for(i=0;i<quantvals;i++)
	    ((unsigned char *)s->q_val)[i]=oggpack_read(opb,s->q_bits);
	}else{
	  s->q_val=_vorbis_book_alloc(vi,quantvals*2L);
	  if(!s->q_val)goto _eofout;
	  for(i=0;i<quantvals;i++)
	    ((ogg_uint16_t *)s->q_val)[i]=oggpack_read(opb,s->q_bits);
	}

	if(oggpack_eop(opb))goto _eofout;

	s->q_pack=_ilog(quantvals-1);
	s->dec_type=2;
	/* dec_type 2 packs s->dim column offsets of q_pack bits each into a
	   single 32-bit word (decpack case 2). A valid book always fits
	   (q_pack*dim<=32); a corrupt one can exceed it, giving an
	   out-of-range shift. Reject such books. */
	if((long)s->q_pack*s->dim>32)goto _errout;
	s->dec_nodeb=_determine_node_bytes(s->used_entries,
					   (_ilog(quantvals-1)*s->dim+8)/8);
	s->dec_leafw=_determine_leaf_words(s->dec_nodeb,
					   (_ilog(quantvals-1)*s->dim+8)/8);
	if(_book_scratch_layout(vi,s,0,&lengthlist,NULL,&work))goto _eofout;
	if(_make_decode_table(vi,s,lengthlist,quantvals,opb,maptype,work))goto _errout;

      }
    }
    break;
  case 2:

    /* mapping type 2; explicit array of values */
    quantvals=s->entries*s->dim;
    /* dec_type choices here are 1,3; 2 is not possible */

    if( (s->q_bits*s->dim+8)/8 <=4){ /* remember flag bit */
      /* use dec_type 1: vector of packed values */

      s->dec_type=1;
      s->dec_nodeb=_determine_node_bytes(s->used_entries,(s->q_bits*s->dim+8)/8);
      s->dec_leafw=_determine_leaf_words(s->dec_nodeb,(s->q_bits*s->dim+8)/8);
      if(_book_scratch_layout(vi,s,0,&lengthlist,NULL,&work))goto _eofout;
      if(_make_decode_table(vi,s,lengthlist,quantvals,opb,maptype,work))goto _errout;

    }else{
      /* use dec_type 3: scalar offset into packed value array */

      s->dec_type=3;
      s->dec_nodeb=_determine_node_bytes(s->used_entries,_ilog(s->used_entries-1)/8+1);
      s->dec_leafw=_determine_leaf_words(s->dec_nodeb,_ilog(s->used_entries-1)/8+1);
      if(_book_scratch_layout(vi,s,0,&lengthlist,NULL,&work))goto _eofout;
      if(_make_decode_table(vi,s,lengthlist,quantvals,opb,maptype,work))goto _errout;

      /* get the vals & pack them */
      s->q_pack=(s->q_bits+7)/8*s->dim;
      /* >=1 byte: used_entries==0 (a legal zero-entry book) makes this a
         size-0 request, NULL on ESP-IDF. The pack loop below is then empty. */
      s->q_val=_vorbis_book_alloc(vi,s->used_entries?
				  (long)s->q_pack*s->used_entries:1);
      if(!s->q_val)goto _eofout;

      if(s->q_bits<=8){
	for(i=0;i<s->used_entries*s->dim;i++)
	  ((unsigned char *)(s->q_val))[i]=oggpack_read(opb,s->q_bits);
      }else{
	for(i=0;i<s->used_entries*s->dim;i++)
	  ((ogg_uint16_t *)(s->q_val))[i]=oggpack_read(opb,s->q_bits);
      }
    }
    break;
  default:
    goto _errout;
  }

  if(oggpack_eop(opb))goto _eofout;

  return 0;
 _errout:
 _eofout:
  vorbis_book_clear(s);
  return -1;
}

static inline ogg_uint32_t decode_packed_entry_number(codebook *book,
						      oggpack_buffer *b){
  ogg_uint32_t chase=0;
  int  read=book->dec_maxlength;
  long lok = oggpack_look(b,read),i;

  while(lok<0 && read>1)
    lok = oggpack_look(b, --read);

  if(lok<0){
    oggpack_adv(b,1); /* force eop */
    return -1;
  }

  /* chase the tree with the bits we got */
  if(book->dec_nodeb==1){
    if(book->dec_leafw==1){

      /* 8/8 */
      unsigned char *t=(unsigned char *)book->dec_table;
      for(i=0;i<read;i++){
	chase=t[chase*2+((lok>>i)&1)];
	if(chase&0x80UL)break;
      }
      chase&=0x7fUL;

    }else{

      /* 8/16 */
      unsigned char *t=(unsigned char *)book->dec_table;
      for(i=0;i<read;i++){
	int bit=(lok>>i)&1;
	int next=t[chase+bit];
	if(next&0x80){
	  chase= (next<<8) | t[chase+bit+1+(!bit || t[chase]&0x80)];
	  break;
	}
	chase=next;
      }
      chase&=0x7fffUL;
    }

  }else{
    if(book->dec_nodeb==2){
      if(book->dec_leafw==1){

	/* 16/16 */
	for(i=0;i<read;i++){
	  chase=((ogg_uint16_t *)(book->dec_table))[chase*2+((lok>>i)&1)];
	  if(chase&0x8000UL)break;
	}
	chase&=0x7fffUL;

      }else{

	/* 16/32 */
	ogg_uint16_t *t=(ogg_uint16_t *)book->dec_table;
	for(i=0;i<read;i++){
	  int bit=(lok>>i)&1;
	  int next=t[chase+bit];
	  if(next&0x8000){
	    chase= ((ogg_uint32_t)next<<16) | t[chase+bit+1+(!bit || t[chase]&0x8000)];
	    break;
	  }
	  chase=next;
	}
	chase&=0x7fffffffUL;
      }

    }else{

      for(i=0;i<read;i++){
	chase=((ogg_uint32_t *)(book->dec_table))[chase*2+((lok>>i)&1)];
	if(chase&0x80000000UL)break;
      }
      chase&=0x7fffffffUL;

    }
  }

  if(i<read){
    oggpack_adv(b,i+1);
    return chase;
  }
  /* The walk consumed all dec_maxlength bits without reaching a leaf. A
     valid stream never gets here: a book's tree is fully populated, and the
     lone exception (a one-used-entry book, exempted from the underpopulated
     reject in _make_words) only ever sees its single codeword. So this is
     corrupt input. The original oggpack_adv(b,read+1) was meant to overrun
     and set EOP, but the overflow check is byte-granular -- slack in the
     final partial byte leaves EOP unset, letting the 0xffffffff sentinel
     reach decode_map_apply (bounded garbage for dec_type 1, an out-of-range
     q_val index for dec_type 2). Force EOP so every caller's eop check
     rejects the vector. */
  oggpack_seteop(b);
  return(-1);
}

/* returns the [original, not compacted] entry number or -1 on eof *********/
long vorbis_book_decode(codebook *book, oggpack_buffer *b){
  if(book->dec_type)return -1;
  return decode_packed_entry_number(book,b);
}

/* Pre-computed, loop-invariant context for the decode_map hot path.
 * Populated once per caller invocation; consumed for each vector. */
typedef struct {
  int         dec_type;
  int         dim;
  int         mask1;       /* (1 << q_bits) - 1 */
  int         q_bits;
  int         mask2;       /* (1 << q_pack) - 1 */
  int         q_pack;
  int         q_bits_le8;  /* s->q_bits <= 8 */
  void       *q_val;
  ogg_int32_t add;         /* pre-shifted q_min */
  ogg_int32_t q_del;
  int         shiftM;      /* point - s->q_delp */
  int         q_seq;
} decode_map_ctx;

/* returns 0 on OK or -1 if a shift amount is out of range (corrupt book) */
static inline int decode_map_ctx_init(decode_map_ctx *ctx,
                                      const codebook *s, int point){
  int add_shift = point - s->q_minp;
  int shiftM    = point - s->q_delp;
  /* A zero q_min or q_del (zero mantissa, point -9999) is 0 at any scale:
     use a shift of 0 for it instead of checking or performing its shift */
  if(s->q_min == 0) add_shift = 0;
  if(s->q_del == 0) shiftM = 0;
  /* guard against undefined shifts (>=32 or <=-32) from corrupt codebooks */
  if(add_shift>=32 || add_shift<=-32)return(-1);
  if(shiftM>=32    || shiftM<=-32)   return(-1);
  ctx->dec_type   = s->dec_type;
  ctx->dim        = (int)s->dim;
  ctx->q_bits     = s->q_bits;
  ctx->mask1      = (1 << s->q_bits) - 1;
  /* mask2 is only consumed for dec_type 2 (q_pack=_ilog(quantvals-1), <=24).
     For dec_type 3, q_pack=(q_bits+7)/8*dim can be >=32, making (1<<q_pack)
     undefined; it is unused there, so leave mask2 at 0. */
  ctx->mask2      = (s->dec_type == 2) ? ((1 << s->q_pack) - 1) : 0;
  ctx->q_pack     = s->q_pack;
  ctx->q_bits_le8 = (s->q_bits <= 8);
  ctx->q_val      = s->q_val;
  ctx->shiftM     = shiftM;
  ctx->q_del      = s->q_del;
  ctx->add        = (add_shift > 0) ?
                      (s->q_min >> add_shift) :
                      (ogg_int32_t)((ogg_uint32_t)s->q_min << -add_shift);
  ctx->q_seq      = s->q_seq;
  return(0);
}

/* Read one codeword. Returns 0 and its entry, or -1 at the end of the packet. */
static inline int decode_map_entry(const decode_map_ctx *ctx,codebook *s,
                                   oggpack_buffer *b,ogg_uint32_t *entry){
  *entry=decode_packed_entry_number(s, b);
  if(oggpack_eop(b))return(-1);
  if(ctx->dec_type==0)return(-1); /* no values */
  /* entry is a scalar index into the packed value array (q_pack bytes per
     used entry) for type 3, not packed bits as in types 1/2.
     decode_packed_entry_number forces EOP on a tree-walk fall-through, so the
     0xffffffff sentinel is already caught by the oggpack_eop check above; this
     bound is kept as a defensive net that stops any out-of-range index from
     reading q_val past its end. */
  if(ctx->dec_type==3 && *entry>=(ogg_uint32_t)s->used_entries)return(-1);
  return 0;
}

/* The vorbis_book_decodev* functions below dequantize a vector in pieces of up
   to this many values, on the stack. book->dim is a 16-bit field bounded only
   by _ilog(dim)+_ilog(entries)<=24 at unpack, so a crafted codebook can claim
   dim up to 65535, far too much for a small task's stack, and a heap buffer
   could fail to allocate in the middle of a packet. Real encoders emit small
   dims (libvorbis residue/floor book templates: dim<=8), so their vectors are
   always one piece. */
#define DECODE_VEC_PIECE 32

/* Dequantize values k to k+c-1 of entry's vector into v. *last carries the
   running sum of a sequence_p book between pieces; it starts at 0. */
static inline void decode_map_apply(const decode_map_ctx *ctx,
                                    ogg_uint32_t entry,int k,int c,
                                    ogg_int32_t *v,ogg_int32_t *last){
  int i;

  /* unpack entry into raw values */
  switch(ctx->dec_type){
  case 1:{
    /* all values fit in one word, so there is only one piece and k is 0 */
    ogg_uint32_t e = entry;
    int mask = ctx->mask1, bits = ctx->q_bits;
    for(i=0;i<c;i++){
      v[i]=e&mask;
      e>>=bits;
    }
    break;
  }
  case 2:{
    /* q_pack*dim<=32, so a second piece exists only when q_pack is 0 */
    ogg_uint32_t e = entry;
    int mask = ctx->mask2, pack = ctx->q_pack;
    if(ctx->q_bits_le8){
      const unsigned char *qv = (const unsigned char *)ctx->q_val;
      for(i=0;i<c;i++){ v[i]=qv[e&mask]; e>>=pack; }
    }else{
      const ogg_uint16_t *qv = (const ogg_uint16_t *)ctx->q_val;
      for(i=0;i<c;i++){ v[i]=qv[e&mask]; e>>=pack; }
    }
    break;
  }
  default:{ /* 3; decode_map_entry rejects 0 */
    if(ctx->q_bits_le8){
      const unsigned char *ptr =
        (const unsigned char *)ctx->q_val + (long)entry * ctx->q_pack + k;
      for(i=0;i<c;i++) v[i]=ptr[i];
    }else{
      const ogg_uint16_t *ptr =
        (const ogg_uint16_t *)((char *)ctx->q_val + (long)entry * ctx->q_pack) + k;
      for(i=0;i<c;i++) v[i]=ptr[i];
    }
    break;
  }
  }

  /* dequantize */
  {
    ogg_int32_t add = ctx->add, del = ctx->q_del;
    int shiftM = ctx->shiftM;
    if(shiftM>0)
      for(i=0;i<c;i++)
	v[i]= add + ((v[i] * del) >> shiftM);
    else
      for(i=0;i<c;i++)
	v[i]= add + (ogg_int32_t)((ogg_uint32_t)(v[i] * del) << -shiftM);

    if(ctx->q_seq){
      ogg_int32_t sum = *last;
      for(i=0;i<c;i++){
	sum+=v[i];
	v[i]=sum;
      }
      *last=sum;
    }
  }
}

/* ---- packed-value residue path ------------------------------------------
   Residue books of real streams hold their values packed in the leaf
   (dec_type 1), and dequantizing one is a multiply and an add. For those
   books _add_packed replaces the per-vector oggpack_look/oggpack_adv calls
   and the copy through a vector buffer with one loop. It handles only
   codewords that lie well inside the packet; the general loop decodes the
   rest, including every end-of-packet and corrupt-codeword case.

   Each such book has a first-level table indexed by the next
   PACKED_FIRST_BITS bits of the packet. If a codeword fits in them, its entry
   is PACKED_LEAF | length<<PACKED_VALUE_BITS | leaf; otherwise it is the tree
   node those bits lead to. */
#define PACKED_FIRST_BITS 6
#define PACKED_FIRST_SIZE (1<<PACKED_FIRST_BITS)
#define PACKED_VALUE_BITS 28 /* leaves 3 bits for a length of 1 to 6 */
#define PACKED_LEAF 0x80000000UL

static int _packed_walk(const codebook *book,ogg_uint32_t bits,int i,int read,
			ogg_uint32_t chase,ogg_uint32_t *leaf);

/* Precompute the scale and the first-level table if the book qualifies. A
   book left without a table still decodes, through the general loop, so a
   failed allocation is not an error. */
void vorbis_book_init_packed(codebook *s,vorbis_info *vi){
  decode_map_ctx ctx;
  ogg_uint32_t *first;
  int i;
  if(s->packed_first)return;
  /* a tree with one used entry is not fully populated, so its walk can only
     be trusted for the one codeword */
  if(s->dec_type!=1 || s->q_seq || s->used_entries<2)return;
  /* wider leaves would run into the length field */
  if(s->q_bits*s->dim>PACKED_VALUE_BITS)return;
  if(decode_map_ctx_init(&ctx,s,RESIDUE_POINT))return;
  if(ctx.shiftM>0){
    /* v*del>>shift equals v*(del>>shift) only if no set bit is shifted out */
    if((ogg_uint32_t)s->q_del&((1UL<<ctx.shiftM)-1))return;
    s->packed_del=(ogg_uint32_t)(s->q_del>>ctx.shiftM);
  }else
    s->packed_del=(ogg_uint32_t)s->q_del<<-ctx.shiftM;
  s->packed_add=(ogg_uint32_t)ctx.add;

  first=(ogg_uint32_t *)_vorbis_table_alloc(vi,PACKED_FIRST_SIZE*(long)sizeof(*first));
  if(!first)return;
  for(i=0;i<PACKED_FIRST_SIZE;i++){
    ogg_uint32_t e;
    int len=_packed_walk(s,i,0,PACKED_FIRST_BITS,0,&e);
    first[i]=len?PACKED_LEAF|(ogg_uint32_t)len<<PACKED_VALUE_BITS|e:e;
  }
  s->packed_first=first;
}

/* A position in the packet as one bit offset from a word-aligned base. A
   read at pos<end returns 32 valid bits and touches nothing past the packet.
   On ESP targets the base is b->ptr rounded down, so near the start of an
   unaligned packet the first word can include up to three bytes before it.
   That is harmless, and the same as in bitwise.c: an aligned load stays in a
   word that also holds packet bytes, and the shift drops the others. */
typedef struct {
  const unsigned char *base;
  long pos;
  long end;
} packed_reader;

static inline __attribute__((always_inline))
void _packed_open(packed_reader *r,const oggpack_buffer *b){
#if defined(__XTENSA__) || defined(__riscv)
  long skew=(long)((uintptr_t)b->ptr&3);
#else
  long skew=0; /* _packed_look reads bytes, so any address will do */
#endif
  r->base=b->ptr-skew;
  r->pos=skew*8+b->endbit;
  /* b->ptr is NULL once a read has overrun the packet */
  r->end=b->ptr?(((b->storage-b->endbyte+skew)>>2)-1)*32:0;
}

static inline __attribute__((always_inline))
void _packed_close(const packed_reader *r,oggpack_buffer *b,long pos){
  unsigned char *p=(unsigned char *)r->base+(pos>>3);
  b->endbyte+=p-b->ptr;
  b->ptr=p;
  b->endbit=(int)(pos&7);
}

static inline __attribute__((always_inline))
ogg_uint32_t _packed_look(const unsigned char *base,long pos){
  const unsigned char *p=base+((pos>>5)<<2);
#if defined(__XTENSA__) || defined(__riscv)
  ogg_uint32_t w0=((const ogg_uint32_t *)p)[0];
  ogg_uint32_t w1=((const ogg_uint32_t *)p)[1];
#else
  ogg_uint32_t w0=p[0]|(ogg_uint32_t)p[1]<<8|(ogg_uint32_t)p[2]<<16|(ogg_uint32_t)p[3]<<24;
  ogg_uint32_t w1=p[4]|(ogg_uint32_t)p[5]<<8|(ogg_uint32_t)p[6]<<16|(ogg_uint32_t)p[7]<<24;
#endif
#ifdef __XTENSA__
  ogg_uint32_t r;
  __asm__("ssr %3\n\t" /* uses the low five bits of pos */
          "src %0, %2, %1\n\t"
          : "=r"(r)
          : "r"(w0), "r"(w1), "r"(pos));
  return r;
#else
  return (w0>>(pos&31))|((w1<<1)<<(31-(pos&31)));
#endif
}

/* Walk the decode tree through `bits`, a codeword's first `read` bits,
   starting at node `chase` with i of them already used (0 and 0 for the
   root). Returns the codeword's length and stores its leaf in *leaf, or
   returns 0 and stores the node reached. Same node formats as
   decode_packed_entry_number. */
static __attribute__((noinline))
int _packed_walk(const codebook *book,ogg_uint32_t bits,int i,int read,
		 ogg_uint32_t chase,ogg_uint32_t *leaf){
  bits>>=i;
  if(book->dec_nodeb==4){
    const ogg_uint32_t *t=(const ogg_uint32_t *)book->dec_table;
    for(;i<read;i++,bits>>=1){
      chase=t[chase*2+(bits&1)];
      if(chase&0x80000000UL){*leaf=chase&0x7fffffffUL;return i+1;}
    }
  }else if(book->dec_leafw==1){
    if(book->dec_nodeb==1){
      const unsigned char *t=(const unsigned char *)book->dec_table;
      for(;i<read;i++,bits>>=1){
	chase=t[chase*2+(bits&1)];
	if(chase&0x80UL){*leaf=chase&0x7fUL;return i+1;}
      }
    }else{
      const ogg_uint16_t *t=(const ogg_uint16_t *)book->dec_table;
      for(;i<read;i++,bits>>=1){
	chase=t[chase*2+(bits&1)];
	if(chase&0x8000UL){*leaf=chase&0x7fffUL;return i+1;}
      }
    }
  }else{
    /* two-word leaves: the second word follows the node, after the other
       branch's when that is a leaf too */
    if(book->dec_nodeb==1){
      const unsigned char *t=(const unsigned char *)book->dec_table;
      for(;i<read;i++,bits>>=1){
	int bit=bits&1;
	ogg_uint32_t next=t[chase+bit];
	if(next&0x80UL){
	  *leaf=(next&0x7fUL)<<8|t[chase+bit+1+(!bit || t[chase]&0x80)];
	  return i+1;
	}
	chase=next;
      }
    }else{
      const ogg_uint16_t *t=(const ogg_uint16_t *)book->dec_table;
      for(;i<read;i++,bits>>=1){
	int bit=bits&1;
	ogg_uint32_t next=t[chase+bit];
	if(next&0x8000UL){
	  *leaf=(next&0x7fffUL)<<16|t[chase+bit+1+(!bit || t[chase]&0x8000)];
	  return i+1;
	}
	chase=next;
      }
    }
  }
  *leaf=chase;
  return 0;
}

/* Decode up to `vectors` whole vectors and add their values to the output in
   order. planes is 1 (a0), 2 (alternating a0 and a1; even dim only) or 0
   (round robin over a[0..ch-1] from index i0). pair is set when each vector
   is just two values. Returns the number of values added, always whole
   vectors: it stops early near the end of the packet or at a codeword
   without a leaf, and b is then at the first undecoded codeword. */
static inline __attribute__((always_inline))
long _add_packed(const codebook *book,ogg_int32_t *a0,ogg_int32_t *a1,
		 ogg_int32_t **a,long i0,int ch,oggpack_buffer *b,long vectors,
		 const int planes,const int pair){
  const ogg_uint32_t add=book->packed_add;
  const ogg_uint32_t del=book->packed_del;
  const ogg_uint32_t mask=(1UL<<book->q_bits)-1;
  const ogg_uint32_t *first=book->packed_first;
  const int bits=book->q_bits;
  const int dim=(int)book->dim;
  long left=vectors;
  int c=0;
  packed_reader r;
  const unsigned char *base;
  long pos,end;

  _packed_open(&r,b);
  base=r.base;pos=r.pos;end=r.end;
  if(!left || pos>=end)return 0;

#define ADD_VALUE(x,q) (x)=(ogg_int32_t)((ogg_uint32_t)(x)+add+(q)*del)
  do{
    ogg_uint32_t next=_packed_look(base,pos);
    ogg_uint32_t e=first[next&(PACKED_FIRST_SIZE-1)];
    if(e&PACKED_LEAF){
      /* the masks below drop the flag and length */
      pos+=(e>>PACKED_VALUE_BITS)&7;
    }else{
      ogg_uint32_t leaf;
      int len=_packed_walk(book,next,PACKED_FIRST_BITS,book->dec_maxlength,e,&leaf);
      if(!len)break;
      e=leaf;
      pos+=len;
    }

    if(pair && planes==2){
      ADD_VALUE(*a0,e&mask);a0++;
      ADD_VALUE(*a1,(e>>bits)&mask);a1++;
    }else if(pair && planes==1){
      ADD_VALUE(a0[0],e&mask);
      ADD_VALUE(a0[1],(e>>bits)&mask);
      a0+=2;
    }else{
      int k=planes==2?dim>>1:dim;
      do{
	if(planes){
	  ADD_VALUE(*a0,e&mask);a0++;e>>=bits;
	  if(planes==2){ADD_VALUE(*a1,e&mask);a1++;e>>=bits;}
	}else{
	  ADD_VALUE(a[c][i0],e&mask);e>>=bits;
	  if(++c==ch){c=0;i0++;}
	}
      }while(--k);
    }
    left--;
  }while(left && pos<end);
#undef ADD_VALUE

  _packed_close(&r,b,pos);
  return (vectors-left)*dim;
}

/* Out of line, so that each loop gets registers of its own */
static __attribute__((noinline))
long _add_packed_1(const codebook *book,ogg_int32_t *a,oggpack_buffer *b,long vectors){
  return _add_packed(book,a,NULL,NULL,0,0,b,vectors,1,0);
}
static __attribute__((noinline))
long _add_packed_1_pair(const codebook *book,ogg_int32_t *a,oggpack_buffer *b,long vectors){
  return _add_packed(book,a,NULL,NULL,0,0,b,vectors,1,1);
}
static __attribute__((noinline))
long _add_packed_2(const codebook *book,ogg_int32_t *a0,ogg_int32_t *a1,oggpack_buffer *b,long vectors){
  return _add_packed(book,a0,a1,NULL,0,0,b,vectors,2,0);
}
static __attribute__((noinline))
long _add_packed_2_pair(const codebook *book,ogg_int32_t *a0,ogg_int32_t *a1,oggpack_buffer *b,long vectors){
  return _add_packed(book,a0,a1,NULL,0,0,b,vectors,2,1);
}
static __attribute__((noinline))
long _add_packed_n(const codebook *book,ogg_int32_t **a,long offset,int ch,oggpack_buffer *b,long vectors){
  return _add_packed(book,NULL,NULL,a,offset,ch,b,vectors,0,0);
}

/* returns 0 on OK or -1 on eof *************************************/
/* decode vector / dim granularity guarding is done in the upper layer */
long vorbis_book_decodevs_add(codebook *book,ogg_int32_t *a,
			      oggpack_buffer *b,int n,int point){
  long ret=0;
  if(book->used_entries>0){
    int step=n/book->dim;
    ogg_int32_t v[DECODE_VEC_PIECE];
    decode_map_ctx ctx;
    if(decode_map_ctx_init(&ctx, book, point))return -1;
    int i,j,o;

    for (j=0;j<step;j++){
      ogg_uint32_t entry;
      ogg_int32_t last=0;
      int k;
      if(decode_map_entry(&ctx,book,b,&entry)){ret=-1;break;}
      for(k=0;k<ctx.dim;k+=DECODE_VEC_PIECE){
	int c=ctx.dim-k<DECODE_VEC_PIECE?ctx.dim-k:DECODE_VEC_PIECE;
	decode_map_apply(&ctx,entry,k,c,v,&last);
	for(i=0,o=j+k*step;i<c;i++,o+=step)
	  a[o]+=v[i];
      }
    }
  }
  return ret;
}

/* decode vector / dim granularity guarding is done in the upper layer */
long vorbis_book_decodev_add(codebook *book,ogg_int32_t *a,
			     oggpack_buffer *b,int n,int point){
  long ret=0;
  int done=0; /* values already added by the packed path */

  if(book->packed_first && point==RESIDUE_POINT){
    done=(int)(book->dim==2?_add_packed_1_pair(book,a,b,n>>1)
			   :_add_packed_1(book,a,b,n/book->dim));
    if(done==n)return 0;
  }

  if(book->used_entries>0){
    ogg_int32_t v[DECODE_VEC_PIECE];
    decode_map_ctx ctx;
    if(decode_map_ctx_init(&ctx, book, point))return -1;
    int i,j;

    for(i=done;i<n;){
      ogg_uint32_t entry;
      ogg_int32_t last=0;
      int k;
      if(decode_map_entry(&ctx,book,b,&entry)){ret=-1;break;}
      for(k=0;k<ctx.dim && i<n;k+=DECODE_VEC_PIECE){
	int c=ctx.dim-k<DECODE_VEC_PIECE?ctx.dim-k:DECODE_VEC_PIECE;
	decode_map_apply(&ctx,entry,k,c,v,&last);
	for(j=0;i<n && j<c;j++)
	  a[i++]+=v[j];
      }
    }
  }
  return ret;
}

/* unlike the others, we guard against n not being an integer number
 * of <dim> internally rather than in the upper layer (called only by
 * floor0) */
long vorbis_book_decodev_set(codebook *book,ogg_int32_t *a,
			     oggpack_buffer *b,int n,int point){
  long ret=0;
  if(book->used_entries>0){
    ogg_int32_t v[DECODE_VEC_PIECE];
    decode_map_ctx ctx;
    if(decode_map_ctx_init(&ctx, book, point))return -1;
    int i,j;

    for(i=0;i<n;){
      ogg_uint32_t entry;
      ogg_int32_t last=0;
      int k;
      if(decode_map_entry(&ctx,book,b,&entry)){ret=-1;break;}
      for(k=0;k<ctx.dim && i<n;k+=DECODE_VEC_PIECE){
	int c=ctx.dim-k<DECODE_VEC_PIECE?ctx.dim-k:DECODE_VEC_PIECE;
	decode_map_apply(&ctx,entry,k,c,v,&last);
	for(j=0;i<n && j<c;j++)
	  a[i++]=v[j];
      }
    }
  }else{
    int i;

    for(i=0;i<n;){
      a[i++]=0;
    }
  }

  return ret;
}

/* decode vector / dim granularity guarding is done in the upper layer */
long vorbis_book_decodevv_add(codebook *book,ogg_int32_t **a,
			      long offset,int ch,
			      oggpack_buffer *b,int n,int point){
  long ret=0;
  long done=0; /* values already added by the packed path */

  if(book->packed_first && point==RESIDUE_POINT){
    if(ch==2 && book->dim==2)
      done=_add_packed_2_pair(book,a[0]+offset,a[1]+offset,b,n);
    else if(ch==2 && !(book->dim&1))
      done=_add_packed_2(book,a[0]+offset,a[1]+offset,b,n/(book->dim>>1));
    else
      done=_add_packed_n(book,a,offset,ch,b,(long)n*ch/book->dim);
    if(done==(long)n*ch)return 0;
  }

  if(book->used_entries>0){

    ogg_int32_t v[DECODE_VEC_PIECE];
    decode_map_ctx ctx;
    if(decode_map_ctx_init(&ctx, book, point))return -1;
    long i,j;
    int chptr=(int)(done%ch);
    long m=offset+n;

    for(i=offset+done/ch;i<m;){
      ogg_uint32_t entry;
      ogg_int32_t last=0;
      int k;
      if(decode_map_entry(&ctx,book,b,&entry)){ret=-1;break;}
      for(k=0;k<ctx.dim && i<m;k+=DECODE_VEC_PIECE){
	int c=ctx.dim-k<DECODE_VEC_PIECE?ctx.dim-k:DECODE_VEC_PIECE;
	decode_map_apply(&ctx,entry,k,c,v,&last);
	for(j=0;i<m && j<c;j++){
	  a[chptr++][i]+=v[j];
	  if(chptr==ch){
	    chptr=0;
	    i++;
	  }
	}
      }
    }
  }

  return ret;
}
