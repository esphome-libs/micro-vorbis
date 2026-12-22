/********************************************************************
 *                                                                  *
 * THIS FILE IS PART OF THE OggVorbis 'TREMOR' CODEC SOURCE CODE.   *
 *                                                                  *
 * USE, DISTRIBUTION AND REPRODUCTION OF THIS LIBRARY SOURCE IS     *
 * GOVERNED BY A BSD-STYLE SOURCE LICENSE INCLUDED WITH THIS SOURCE *
 * IN 'COPYING'. PLEASE READ THESE TERMS BEFORE DISTRIBUTING.       *
 *                                                                  *
 * THE OggVorbis 'TREMOR' SOURCE CODE IS (C) COPYRIGHT 1994-2003    *
 * BY THE Xiph.Org FOUNDATION http://www.xiph.org/                  *
 *                                                                  *
 ********************************************************************

 function: maintain the info structure, info <-> header packets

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

/* general handling of the header and the vorbis_info structure (and
   substructures) */

#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <ogg/ogg.h>
#include "ivorbiscodec.h"
#include "codec_internal.h"
#include "codebook.h"
#include "registry.h"
#include "window.h"
#include "misc.h"

/* helpers */
static void _v_readstring(oggpack_buffer *o,char *buf,int bytes){
  while(bytes--){
    *buf++=oggpack_read(o,8);
  }
}

/* The microVorbis fork drops the public vorbis_comment API entirely. The
   decoder never exposes comment data (the OggVorbisDecoder wrapper streams the
   real comment packet past without buffering and feeds a synthetic empty one),
   so the comment struct, its init/clear, and the tag-lookup API
   (vorbis_comment_query / _query_count and their tagcompare / _v_toupper
   helpers) were all removed. The only state the decoder needs is a single
   "comment header seen" bit, tracked by vi->comment_header_seen so the
   header-sequence check in vorbis_synthesis_headerin still enforces ordering.
   See _vorbis_unpack_comment below, which validates and skips the packet. */

/* microVorbis: setup heaps ************************************************/

/* An allocation bumps the heap's chunk when it fits. When it does not (or
   there is no chunk yet, as on a decoder's first stream) it gets its own heap
   block, exactly its size, linked on the extra list. Nothing is freed on its
   own. Between streams, vorbis_info_clear_retain empties the heap: if every
   allocation fit the chunk, the chunk is kept as is; otherwise the chunk and
   the extra blocks are freed, and the next stream's first allocation
   allocates one chunk the size of everything that stream used. So the first
   stream costs what individual allocations would, and a later stream whose
   setup fits the kept chunk allocates nothing. How much fits depends on the
   setup header's codebooks and structs, not on channels or block size. */
typedef struct vorbis_heap_extra{
  struct vorbis_heap_extra *next;
} vorbis_heap_extra;

#define HEAP_ALIGN 8
#define HEAP_ROUND(n) (((n)+HEAP_ALIGN-1)&~(long)(HEAP_ALIGN-1))
#define HEAP_EXTRA_HDR HEAP_ROUND((long)sizeof(vorbis_heap_extra))
/* Largest single block, and the most a heap may hand out per stream: with its
   header, it must fit a 32-bit long (ESP32). Capping the per-stream total keeps
   `used` from overflowing (a crafted header can declare gigabytes of codebook
   tables) and keeps `want`, the merged chunk's size, a valid block size. */
#define HEAP_MAX_BYTES (0x7fffffffL-HEAP_EXTRA_HDR-HEAP_ALIGN)

static void _heap_free(vorbis_info_heap *h);

void *_vorbis_setup_malloc(vorbis_info *vi,long bytes,int book){
  void *p=book?_ogg_codebook_malloc(bytes):_ogg_malloc(bytes);
  /* `used` is 0 until this stream builds its tables, so what the heap still
     holds then is the last stream's and idle */
  if(!p && vi->table_heap.chunk && !vi->table_heap.used){
    _heap_free(&vi->table_heap);
    p=book?_ogg_codebook_malloc(bytes):_ogg_malloc(bytes);
  }
  return p;
}

static void *_heap_block(vorbis_info *vi,vorbis_info_heap *h,long bytes){
  if(h==&vi->table_heap)return _ogg_codebook_malloc(bytes);
  return _vorbis_setup_malloc(vi,bytes,h==&vi->book_heap);
}

/* h is one of vi's heaps */
static void *_heap_alloc(vorbis_info *vi,vorbis_info_heap *h,long bytes){
  vorbis_heap_extra *e;

  if(bytes<0 || bytes>HEAP_MAX_BYTES)return NULL;
  bytes=HEAP_ROUND(bytes?bytes:1);
  if(bytes>HEAP_MAX_BYTES-h->used)return NULL;

  if(!h->chunk && h->want>0){
    /* the last stream overflowed: replace its blocks with one chunk */
    h->chunk=_heap_block(vi,h,h->want);
    h->chunk_size=h->chunk?h->want:0;
    h->chunk_used=0;
    h->want=0;
  }

  if(h->chunk && h->chunk_size-h->chunk_used>=bytes){
    void *p=(char *)h->chunk+h->chunk_used;
    h->chunk_used+=bytes;
    h->used+=bytes;
    return p;
  }

  e=(vorbis_heap_extra *)_heap_block(vi,h,HEAP_EXTRA_HDR+bytes);
  if(!e)return NULL;
  e->next=(vorbis_heap_extra *)h->extra;
  h->extra=e;
  h->used+=bytes;
  return (char *)e+HEAP_EXTRA_HDR;
}

static void *_heap_calloc(vorbis_info *vi,vorbis_info_heap *h,long count,long size){
  void *p;
  if(count<0 || size<0)return NULL;
  if(size && count>HEAP_MAX_BYTES/size)return NULL;
  p=_heap_alloc(vi,h,count*size);
  if(p)memset(p,0,count*size);
  return p;
}

static void _heap_free_blocks(vorbis_info_heap *h){
  vorbis_heap_extra *e=(vorbis_heap_extra *)h->extra;
  while(e){
    vorbis_heap_extra *next=e->next;
    _ogg_free(e);
    e=next;
  }
  if(h->chunk)_ogg_free(h->chunk);
  h->chunk=NULL;
  h->chunk_size=0;
  h->chunk_used=0;
  h->extra=NULL;
}

static void _heap_free(vorbis_info_heap *h){
  _heap_free_blocks(h);
  memset(h,0,sizeof(*h));
}

static void _heap_clear_retain(vorbis_info_heap *h){
  if(h->extra){
    h->want=h->used;
    _heap_free_blocks(h);
  }
  h->chunk_used=0;
  h->used=0;
}

void *_vorbis_info_alloc(vorbis_info *vi,long bytes){
  return _heap_alloc(vi,&vi->info_heap,bytes);
}

void *_vorbis_info_calloc(vorbis_info *vi,long count,long size){
  return _heap_calloc(vi,&vi->info_heap,count,size);
}

void *_vorbis_book_alloc(vorbis_info *vi,long bytes){
  return _heap_alloc(vi,&vi->book_heap,bytes);
}

void *_vorbis_table_alloc(vorbis_info *vi,long bytes){
  return _heap_alloc(vi,&vi->table_heap,bytes);
}

void *_vorbis_book_calloc(vorbis_info *vi,long count,long size){
  return _heap_calloc(vi,&vi->book_heap,count,size);
}

/* used by synthesis, which has a full, alloced vi */
void vorbis_info_init(vorbis_info *vi){
  vorbis_info_heap info_heap=vi->info_heap;
  vorbis_info_heap book_heap=vi->book_heap;
  vorbis_info_heap table_heap=vi->table_heap;
  long hint=vi->book_scratch_hint;
  memset(vi,0,sizeof(*vi));
  vi->info_heap=info_heap;
  vi->book_heap=book_heap;
  vi->table_heap=table_heap;
  vi->book_scratch_hint=hint;
  vi->codec_setup=(codec_setup_info *)
    _vorbis_info_calloc(vi,1,sizeof(codec_setup_info));
}

/* microVorbis: codec_setup and everything under it live in the setup heaps,
   so clearing frees no struct on its own. The backends' free_info hooks are
   no-ops for this reason and are not called. */
void vorbis_info_clear(vorbis_info *vi){
  if(vi->book_scratch && !vi->book_scratch_lent)_ogg_free(vi->book_scratch);
  _heap_free(&vi->info_heap);
  _heap_free(&vi->book_heap);
  _heap_free(&vi->table_heap);
  memset(vi,0,sizeof(*vi));
}

void vorbis_info_clear_retain(vorbis_info *vi){
  vorbis_info_heap info_heap=vi->info_heap;
  vorbis_info_heap book_heap=vi->book_heap;
  vorbis_info_heap table_heap=vi->table_heap;
  long hint=vi->book_scratch_hint;
  if(vi->book_scratch && !vi->book_scratch_lent)_ogg_free(vi->book_scratch);
  _heap_clear_retain(&info_heap);
  _heap_clear_retain(&book_heap);
  _heap_clear_retain(&table_heap);
  memset(vi,0,sizeof(*vi));
  vi->info_heap=info_heap;
  vi->book_heap=book_heap;
  vi->table_heap=table_heap;
  vi->book_scratch_hint=hint;
}

void vorbis_info_lend_scratch(vorbis_info *vi,void *buf,long size){
  /* only into an empty scratch: vorbis_info_init leaves it empty, and the
     codebooks of a header are unpacked once */
  if(vi->book_scratch || !buf || size<=0)return;
  vi->book_scratch=buf;
  vi->book_scratch_size=size;
  vi->book_scratch_lent=1;
}

/* Let go of the codebook scratch once the setup header's codebooks are
   unpacked (freeing it unless it was lent), remembering how much this header
   needed for the next stream. */
static void _vorbis_book_scratch_release(vorbis_info *vi){
  if(vi->book_scratch_peak>vi->book_scratch_hint)
    vi->book_scratch_hint=vi->book_scratch_peak;
  if(vi->book_scratch && !vi->book_scratch_lent)_ogg_free(vi->book_scratch);
  vi->book_scratch=NULL;
  vi->book_scratch_size=0;
  vi->book_scratch_peak=0;
  vi->book_scratch_lent=0;
}

/* Residue type 0 decodes through vorbis_book_decodevs_add, which has no table
   path, and floor books have none either, so only the stage books of residue
   types 1 and 2 get tables. */
void vorbis_info_build_tables(vorbis_info *vi){
  codec_setup_info *ci=(codec_setup_info *)vi->codec_setup;
  int i,j,s;

  for(i=0;i<ci->residues;i++){
    vorbis_info_residue0 *info=(vorbis_info_residue0 *)ci->residue_param[i];
    if(ci->residue_type[i]==0)continue;
    for(j=0;j<info->partitions;j++)
      for(s=0;s<8;s++)
	if(info->stagemasks[j]&(1<<s))
	  vorbis_book_init_packed(ci->book_param+info->stagebooks[(j<<3)+s],vi);
  }
}

/* Header packing/unpacking ********************************************/

static int _vorbis_unpack_info(vorbis_info *vi,oggpack_buffer *opb){
  codec_setup_info     *ci=(codec_setup_info *)vi->codec_setup;
  if(!ci)return(OV_EFAULT);

  vi->version=oggpack_read(opb,32);
  if(vi->version!=0)return(OV_EVERSION);

  vi->channels=oggpack_read(opb,8);
  vi->rate=oggpack_read(opb,32);

  vi->bitrate_upper=(ogg_int32_t)oggpack_read(opb,32);
  vi->bitrate_nominal=(ogg_int32_t)oggpack_read(opb,32);
  vi->bitrate_lower=(ogg_int32_t)oggpack_read(opb,32);

  {
    /* Reject a truncated header before shifting: oggpack_read returns the -1
       EOP sentinel on overrun, and 1<<-1 is undefined. Mirrors floor1.c's
       rangebits guard; the EOP check below only fires after the shift. */
    int bs0=oggpack_read(opb,4);
    int bs1=oggpack_read(opb,4);
    if(bs0<0||bs1<0)goto err_out;
    ci->blocksizes[0]=1<<bs0;
    ci->blocksizes[1]=1<<bs1;
  }

  if(vi->rate<1)goto err_out;
  if(vi->channels<1)goto err_out;
  if(ci->blocksizes[0]<64)goto err_out; 
  if(ci->blocksizes[1]<ci->blocksizes[0])goto err_out;
  if(ci->blocksizes[1]>8192)goto err_out;
  
  if(oggpack_read(opb,1)!=1)goto err_out; /* EOP check */

  return(0);
 err_out:
  vorbis_info_clear(vi);
  return(OV_EBADHEADER);
}

/* The decoder discards Vorbis comments entirely, so this validates and skips
   the comment packet without allocating or storing anything. The caller
   (vorbis_synthesis_headerin) records that the comment header was seen. */
static int _vorbis_unpack_comment(oggpack_buffer *opb){
  int i;
  int vendorlen;
  int comments;

  vendorlen=oggpack_read(opb,32);
  if(vendorlen<0)return(OV_EBADHEADER);
  if(vendorlen>opb->storage-oggpack_bytes(opb))return(OV_EBADHEADER);
  /* skip the vendor string; the decoder never exposes it */
  oggpack_adv(opb,(long)vendorlen*8);

  comments=oggpack_read(opb,32);
  if(comments<0||comments>=INT_MAX||comments>(opb->storage-oggpack_bytes(opb))>>2)return(OV_EBADHEADER);

  /* skip each user comment without allocating; the decoder never exposes them */
  for(i=0;i<comments;i++){
    int len=oggpack_read(opb,32);
    if(len<0||len>opb->storage-oggpack_bytes(opb))return(OV_EBADHEADER);
    oggpack_adv(opb,(long)len*8);
  }
  if(oggpack_read(opb,1)!=1)return(OV_EBADHEADER); /* EOP check */

  return(0);
}

/* all of the real encoding details are here.  The modes, books,
   everything */
static int _vorbis_unpack_books(vorbis_info *vi,oggpack_buffer *opb){
  codec_setup_info     *ci=(codec_setup_info *)vi->codec_setup;
  int i;

  /* codebooks */
  ci->books=oggpack_read(opb,8)+1;
  if(ci->books<=0)goto err_out;
  ci->book_param=(codebook *)_vorbis_book_calloc(vi,ci->books,sizeof(*ci->book_param));
  if(!ci->book_param)goto err_out;
  for(i=0;i<ci->books;i++){
    if(vorbis_book_unpack(opb,ci->book_param+i,vi))goto err_out;
  }
  _vorbis_book_scratch_release(vi);

  /* Each section below reads its count into a local, validates it against
     VI_SETUP_MAX (the old fixed-array size; the 6-bit read +1 can't exceed
     it, but don't trust the bit width alone), allocates the section's
     table(s) zeroed, and only then publishes the count, so a nonzero count
     always has its type and param tables. */

  /* time backend settings */
  {
    int n=oggpack_read(opb,6)+1;
    if(n<1 || n>VI_SETUP_MAX)goto err_out;
    ci->time_type=(int *)_vorbis_info_calloc(vi,n,sizeof(*ci->time_type));
    if(!ci->time_type)goto err_out;
    ci->times=n;
  }
  for(i=0;i<ci->times;i++){
    ci->time_type[i]=oggpack_read(opb,16);
    if(ci->time_type[i]<0 || ci->time_type[i]>=VI_TIMEB)goto err_out;
    /* ci->time_param[i]=_time_P[ci->time_type[i]]->unpack(vi,opb);
       Vorbis I has no time backend */
    /*if(!ci->time_param[i])goto err_out;*/
  }

  /* floor backend settings */
  {
    int n=oggpack_read(opb,6)+1;
    if(n<1 || n>VI_SETUP_MAX)goto err_out;
    ci->floor_type=(int *)_vorbis_info_calloc(vi,n,sizeof(*ci->floor_type));
    ci->floor_param=(vorbis_info_floor **)
      _vorbis_info_calloc(vi,n,sizeof(*ci->floor_param));
    if(!ci->floor_type || !ci->floor_param)goto err_out;
    ci->floors=n;
  }
  for(i=0;i<ci->floors;i++){
    ci->floor_type[i]=oggpack_read(opb,16);
    if(ci->floor_type[i]<0 || ci->floor_type[i]>=VI_FLOORB)goto err_out;
    ci->floor_param[i]=_floor_P[ci->floor_type[i]]->unpack(vi,opb);
    if(!ci->floor_param[i])goto err_out;
  }

  /* residue backend settings */
  {
    int n=oggpack_read(opb,6)+1;
    if(n<1 || n>VI_SETUP_MAX)goto err_out;
    ci->residue_type=(int *)_vorbis_info_calloc(vi,n,sizeof(*ci->residue_type));
    ci->residue_param=(vorbis_info_residue **)
      _vorbis_info_calloc(vi,n,sizeof(*ci->residue_param));
    if(!ci->residue_type || !ci->residue_param)goto err_out;
    ci->residues=n;
  }
  for(i=0;i<ci->residues;i++){
    ci->residue_type[i]=oggpack_read(opb,16);
    if(ci->residue_type[i]<0 || ci->residue_type[i]>=VI_RESB)goto err_out;
    ci->residue_param[i]=_residue_P[ci->residue_type[i]]->unpack(vi,opb);
    if(!ci->residue_param[i])goto err_out;
  }

  /* map backend settings */
  {
    int n=oggpack_read(opb,6)+1;
    if(n<1 || n>VI_SETUP_MAX)goto err_out;
    ci->map_type=(int *)_vorbis_info_calloc(vi,n,sizeof(*ci->map_type));
    ci->map_param=(vorbis_info_mapping **)
      _vorbis_info_calloc(vi,n,sizeof(*ci->map_param));
    if(!ci->map_type || !ci->map_param)goto err_out;
    ci->maps=n;
  }
  for(i=0;i<ci->maps;i++){
    ci->map_type[i]=oggpack_read(opb,16);
    if(ci->map_type[i]<0 || ci->map_type[i]>=VI_MAPB)goto err_out;
    ci->map_param[i]=_mapping_P[ci->map_type[i]]->unpack(vi,opb);
    if(!ci->map_param[i])goto err_out;
  }
  
  /* mode settings */
  {
    int n=oggpack_read(opb,6)+1;
    if(n<1 || n>VI_SETUP_MAX)goto err_out;
    ci->mode_param=(vorbis_info_mode **)
      _vorbis_info_calloc(vi,n,sizeof(*ci->mode_param));
    if(!ci->mode_param)goto err_out;
    ci->modes=n;
  }
  for(i=0;i<ci->modes;i++){
    ci->mode_param[i]=(vorbis_info_mode *)
      _vorbis_info_calloc(vi,1,sizeof(*ci->mode_param[i]));
    if(!ci->mode_param[i])goto err_out;
    ci->mode_param[i]->blockflag=oggpack_read(opb,1);
    ci->mode_param[i]->windowtype=oggpack_read(opb,16);
    ci->mode_param[i]->transformtype=oggpack_read(opb,16);
    ci->mode_param[i]->mapping=oggpack_read(opb,8);

    if(ci->mode_param[i]->windowtype>=VI_WINDOWB)goto err_out;
    if(ci->mode_param[i]->transformtype>=VI_WINDOWB)goto err_out;
    if(ci->mode_param[i]->mapping>=ci->maps)goto err_out;
    if(ci->mode_param[i]->mapping<0)goto err_out;
  }
  
  if(oggpack_read(opb,1)!=1)goto err_out; /* top level EOP check */

  return(0);
 err_out:
  vorbis_info_clear(vi);
  return(OV_EBADHEADER);
}

/* The Vorbis header is in three packets; the initial small packet in
   the first page that identifies basic parameters, a second packet
   with bitstream comments and a third packet that holds the
   codebook. */

static int _vorbis_headerin(vorbis_info *vi,ogg_packet *op){
  oggpack_buffer opb;
  
  if(op){
    oggpack_readinit(&opb,op->packet,op->bytes);

    /* Which of the three types of header is this? */
    /* Also verify header-ness, vorbis */
    {
      char buffer[6];
      int packtype=oggpack_read(&opb,8);
      memset(buffer,0,6);
      _v_readstring(&opb,buffer,6);
      if(memcmp(buffer,"vorbis",6)){
	/* not a vorbis header */
	return(OV_ENOTVORBIS);
      }
      switch(packtype){
      case 0x01: /* least significant *bit* is read first */
	if(!op->b_o_s){
	  /* Not the initial packet */
	  return(OV_EBADHEADER);
	}
	if(vi->rate!=0){
	  /* previously initialized info header */
	  return(OV_EBADHEADER);
	}

	return(_vorbis_unpack_info(vi,&opb));

      case 0x03: /* least significant *bit* is read first */
	if(vi->rate==0){
	  /* um... we didn't get the initial header */
	  return(OV_EBADHEADER);
	}
        if(vi->comment_header_seen){
          /* previously initialized comment header */
          return(OV_EBADHEADER);
        }
        {
          int ret=_vorbis_unpack_comment(&opb);
          if(ret==0)vi->comment_header_seen=1;
          return(ret);
        }

      case 0x05: /* least significant *bit* is read first */
	if(vi->rate==0 || !vi->comment_header_seen){
	  /* um... we didn;t get the initial header or comments yet */
	  return(OV_EBADHEADER);
	}
        if(vi->codec_setup==NULL){
          /* improperly initialized vorbis_info */
          return(OV_EFAULT);
        }
        if(((codec_setup_info *)vi->codec_setup)->books>0){
          /* previously initialized setup header */
          return(OV_EBADHEADER);
        }

	return(_vorbis_unpack_books(vi,&opb));

      default:
	/* Not a valid vorbis header type */
	return(OV_EBADHEADER);
	break;
      }
    }
  }
  return(OV_EBADHEADER);
}

int vorbis_synthesis_headerin(vorbis_info *vi,ogg_packet *op){
  int ret=_vorbis_headerin(vi,op);
  /* microVorbis: let go of a scratch buffer lent for this header on every
     path, including those that return before unpacking the codebooks */
  if(vi->book_scratch_lent){
    vi->book_scratch=NULL;
    vi->book_scratch_size=0;
    vi->book_scratch_lent=0;
  }
  return ret;
}
