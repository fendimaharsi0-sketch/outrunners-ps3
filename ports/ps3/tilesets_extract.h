/* The Shape B tileset extractor (step 2, piece 2).
 *
 *    Builds the tile region from rom/ (mpr-15548.ic3 + mpr-15549.ic11,
 *    interleave16, 4 MB: 32768 tiles x 128 bytes) and writes the PS3-native
 *    tilesets under assets/tilesets/:
 *      tiles.bin        header {uint32 tileset_count, uint32 tile_count} +
 *                       per tileset {char name[64], uint32 range_count,
 *                       range_count x {uint32 first, uint32 last}} +
 *                       tile_count x 128 raw tile bytes, in PNG order (the
 *                       tilesets' ranges in order, as tilesets.txt lays
 *                       them out) + tile_count x uint32 palette offsets
 *                       (where in the program ROM each tile's palette
 *                       starts, 0 when unknown), in the same PNG order.
 *                       All multi-byte fields are little-endian, so the
 *                       file the PS3 writes is the file the host test reads
 *                       (and the loader reads it back the same way on
 *                       either endianness); the raw tile bytes are verbatim
 *                       region bytes, so they carry no byte order.
 *    The index + the palette offsets are tilesets_table.h (generated from
 *    tilesets.txt + tile_palettes.json); the loader does NOT use that table
 *    (it reads tiles.bin's own header).
 */
#ifndef PS3_TILESETS_EXTRACT_H
#define PS3_TILESETS_EXTRACT_H

/* The tile region (4 MB): 32768 tiles of 16x16 pixels at 4 bpp. */
#define TILESETS_REGION_SIZE 0x400000u
#define TILESETS_TILE_COUNT 0x8000u
#define TILESETS_TILE_BYTES 128u

/* A tileset name in tiles.bin's header (the longest is 28 chars). */
#define TILESETS_NAME_SIZE 64u

/* Extract the tilesets from rom_dir into assets_dir (tilesets/).
   Returns 1 when tiles.bin is written, 0 otherwise. */
int tilesets_extract(const char *rom_dir, const char *assets_dir);

#endif
