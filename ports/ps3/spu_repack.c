/**
 *    Name:        spu_repack.c
 *    Description: Tile pens, repacked for the SPU (SPU_DESIGN.md 6.1).
 *    Version:     0.1.0 (Slice 1)
 *    Created:     24-11-2026
 *
 *    license:BSD-3-Clause
 *
 *    One contiguous 8 MB buffer holding all tile pens, so the SPU can
 *    address a tile's pens as repacked_base + tile*256 + row*16. The PPU
 *    keeps its original table (the Slice 1 reference); this only builds
 *    the SPU's copy. Verified at boot by comparing every tile's 256 bytes
 *    against the source — a mismatch disables the SPU path, it never
 *    renders garbage silently.
 */
#include "spu_repack.h"

#include <malloc.h>
#include <stdlib.h>
#include <string.h>

int spu_repack_tiles(const s32_graphics *src, spu_repack *out)
{
	uint8_t *pens;
	const uint8_t **table;
	int mismatches = 0;

	if (!src || !src->tile_pens || src->tile_count == 0 || !out)
		return -1;
	/* 128-byte aligned: the SPU DMAs it, and DMA needs 16-byte alignment */
	pens = (uint8_t *)memalign(128, (size_t)src->tile_count * 256);
	table = (const uint8_t **)malloc((size_t)src->tile_count * sizeof(table[0]));
	if (!pens || !table)
	{
		free(pens);
		free(table);
		return -1;
	}
	for (uint32_t tile = 0; tile < src->tile_count; tile++)
	{
		table[tile] = &pens[(size_t)tile * 256];
		memcpy(&pens[(size_t)tile * 256], src->tile_pens[tile], 256);
	}
	/* verify: every tile byte-identical to the source (design 11, risk 8) */
	for (uint32_t tile = 0; tile < src->tile_count; tile++)
		if (memcmp(&pens[(size_t)tile * 256], src->tile_pens[tile], 256) != 0)
			mismatches++;
	if (mismatches != 0)
	{
		free(pens);
		free(table);
		return mismatches;
	}
	out->pens = pens;
	out->tile_pens = table;
	out->graphics.tile_pens = table;
	out->graphics.tile_count = src->tile_count;
	out->graphics.sprite_word = src->sprite_word;
	out->graphics.sprite_banks = src->sprite_banks;
	return 0;
}

void spu_repack_free(spu_repack *out)
{
	if (!out)
		return;
	free(out->pens);
	free((void *)out->tile_pens);
	out->pens = NULL;
	out->tile_pens = NULL;
}
