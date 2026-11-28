/**
 *    Name:        spu_repack.h
 *    Description: Tile pens, repacked for the SPU (SPU_DESIGN.md 6.1).
 *    Version:     0.1.0 (Slice 1)
 *    Created:     24-11-2026
 *
 *    license:BSD-3-Clause
 *
 *    assets_graphics() hands the video a per-tile pointer table whose
 *    entries point into per-tileset mallocs: a tile's pens live wherever
 *    its tileset's PNG put them, so an SPU cannot find tile N's pens by
 *    arithmetic. The repack copies every tile's 256 pens into ONE
 *    contiguous 8 MB buffer (tile N at pens + N*256) and builds a pointer
 *    table into it. The PPU keeps rendering from the original table (the
 *    reference for Slice 1's comparison); only the SPU reads the repacked
 *    buffer, by arithmetic: repacked_base + tile*256 + row*16.
 *
 *    Platform-independent (stdlib only): the host harness can build it too.
 */
#ifndef SPU_REPACK_H
#define SPU_REPACK_H

#include "s32/video.h"

#include <stddef.h>
#include <stdint.h>

typedef struct spu_repack
{
	uint8_t *pens;              /* the contiguous buffer: tile_count * 256 bytes */
	const uint8_t **tile_pens;  /* per-tile pointers into pens */
	s32_graphics graphics;      /* tile_pens + tile_count + the source's sprite fns */
} spu_repack;

/* Copy every tile's pens out of src's scattered table into one contiguous
   buffer. Returns the number of tiles whose copy does not match the source
   (0 = clean). On allocation failure returns -1 and leaves out untouched.
   The buffer stays allocated until spu_repack_free. */
int spu_repack_tiles(const s32_graphics *src, spu_repack *out);

void spu_repack_free(spu_repack *out);

#endif
