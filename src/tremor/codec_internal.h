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

 function: libvorbis codec headers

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

#ifndef _V_CODECI_H_
#define _V_CODECI_H_

#include "codebook.h"

#define VI_SETUP_MAX 64  /* modes/maps/times/floors/residues: 6-bit read +1 */

/* microVorbis: allocate parsed setup from vi's heaps (info.c). info_alloc
   serves codec_setup and the mode/mapping/floor/residue structs; book_alloc
   serves the codebook array and decode tables. The calloc forms zero the
   memory (a reused heap is not zeroed). All return NULL on failure, and
   nothing they return is freed on its own: see vorbis_info_heap. */
extern void *_vorbis_info_alloc(vorbis_info *vi,long bytes);
extern void *_vorbis_info_calloc(vorbis_info *vi,long count,long size);
extern void *_vorbis_book_alloc(vorbis_info *vi,long bytes);
extern void *_vorbis_book_calloc(vorbis_info *vi,long count,long size);

/* microVorbis: the same for the optional residue tables, from their own heap.
   They are kept between streams like the rest, but must not cost a stream its
   setup. So everything setup requires, these heaps' blocks included, is
   allocated with setup_malloc: when memory runs out, it frees the last stream's
   idle tables and tries again. book selects the codebook placement policy. */
extern void *_vorbis_table_alloc(vorbis_info *vi,long bytes);
extern void *_vorbis_setup_malloc(vorbis_info *vi,long bytes,int book);

typedef void vorbis_look_mapping;
typedef void vorbis_look_floor;
typedef void vorbis_look_residue;
typedef void vorbis_look_transform;

/* mode ************************************************************/
typedef struct {
  int blockflag;
  int windowtype;
  int transformtype;
  int mapping;
} vorbis_info_mode;

typedef void vorbis_info_floor;
typedef void vorbis_info_residue;
typedef void vorbis_info_mapping;

typedef struct private_state {
  /* local lookup storage */
  const void             *window[2];

  /* backend lookups are tied to the mode, not the backend or naked mapping */
  int                     modebits;
  vorbis_look_mapping   **mode;

  ogg_int64_t sample_count;

} private_state;

/* codec_setup_info contains all the setup information specific to the
   specific compression/decompression mode in progress (eg,
   psychoacoustic settings, channel setup, options, codebook
   etc).  
*********************************************************************/

typedef struct codec_setup_info {

  /* Vorbis supports only short and long blocks, but allows the
     encoder to choose the sizes */

  long blocksizes[2];

  /* modes are the primary means of supporting on-the-fly different
     blocksizes, different channel mappings (LR or M/A),
     different residue backends, etc.  Each mode consists of a
     blocksize flag and a mapping (along with the mapping setup */

  int        modes;
  int        maps;
  int        times;
  int        floors;
  int        residues;
  int        books;

  /* microVorbis: these were fixed [64] tables (the 6-bit-count spec max);
     they are now heap-allocated by _vorbis_unpack_books to the parsed
     counts above. Each count is set only after its table(s) are allocated,
     so a nonzero count always has its tables.
     VI_SETUP_MAX caps every allocation at the old fixed size. */
  vorbis_info_mode      **mode_param;     /* [modes] */
  int                    *map_type;       /* [maps] */
  vorbis_info_mapping   **map_param;      /* [maps] */
  int                    *time_type;      /* [times] */
  int                    *floor_type;     /* [floors] */
  vorbis_info_floor     **floor_param;    /* [floors] */
  int                    *residue_type;   /* [residues] */
  vorbis_info_residue   **residue_param;  /* [residues] */
  codebook               *book_param;

  int    passlimit[32];     /* iteration limit per couple/quant pass */
  int    coupling_passes;
} codec_setup_info;

#endif
