/* The Shape B sprite extractor (step 2, piece 3).
 *
 *    Builds the sprite + program regions from rom/ and writes the PS3-native
 *    sprites under assets/sprites/:
 *      sprites.bin      header {uint32 sheet_count, uint32 frame_count,
 *                       uint32 record_count, uint32 total_words} +
 *                       per sheet {char name[64], uint32 bits, uint32
 *                       frame_count, uint32 row_count, uint32 palette_count,
 *                       palette_count x uint32 palette_offset} + per row
 *                       {char name[48], uint32 first, uint32 count} (first:
 *                       the row's first frame in its sheet) + per frame 11 x
 *                       uint32 {record (0xFFFFFFFF: no record, an unused
 *                       strip), sheet, slot, bits, x, y, width, height, word,
 *                       palette_offset, flags (bit 0: opaque; bits 8-9: the
 *                       palette's source, 0 none, 1 drawn, 2 nearby, 3
 *                       chosen)} + record_count x 12 raw piece-record bytes,
 *                       verbatim from the program region at 0x122B74 +
 *                       total_words x uint32 words, little-endian, in block
 *                       order: the loader's blocks (the pieces' word ranges
 *                       sorted by word and merged where they touch or
 *                       overlap, as assets_read_sprites builds them), each
 *                       covered word once, in ascending place order.
 *                       All multi-byte fields are little-endian, so the file
 *                       the PS3 writes is the file the host test reads (and
 *                       the loader reads it back the same way on either
 *                       endianness); a word's value is the sprite ROM's
 *                       big-endian 32-bit word at that place, so its pens
 *                       are the host PNGs' pens.
 *    The sheet map + the pieces' bits, palettes and opaque flags are
 *    sprites_table.h (generated from sprite_sheets.txt +
 *    sprite_palettes.json); the loader does NOT use that table (it reads
 *    sprites.bin's own header). The sprite region is ROM_LOAD64_WORD over
 *    the 8 sprite chips (16 MB); the piece records come from the program
 *    region (interleave32, 2 MB) at 0x122B74.
 *    Why block order, not per piece: the pieces' word ranges overlap
 *    heavily (6,941,283 word slots for 4,171,548 covered words), so storing
 *    each piece's words would cost ~27.8 MB; block order stores each covered
 *    word once (~16.7 MB) and is exactly what the loader's sprite_blocks[]
 *    holds, so the loader fills its blocks straight from the blob.
 */
#ifndef PS3_SPRITES_EXTRACT_H
#define PS3_SPRITES_EXTRACT_H

/* The sprite region (16 MB): 0x400000 32-bit words. */
#define SPRITES_REGION_SIZE 0x1000000u
#define SPRITES_REGION_WORDS 0x400000u

/* The program region (2 MB) and the piece records in it. */
#define SPRITES_PROGRAM_SIZE 0x200000u
#define SPRITES_RECORD_OFFSET 0x122B74u
#define SPRITES_RECORD_COUNT 9785u
#define SPRITES_RECORD_BYTES 12u

/* A sheet / row name in sprites.bin's header (the longest are 43 / 35). */
#define SPRITES_NAME_SIZE 64u
#define SPRITES_ROW_NAME_SIZE 48u

/* A frame's bytes in sprites.bin (11 x uint32). */
#define SPRITES_FRAME_BYTES 44u

/* A piece with no record (an unused strip) carries this record number. */
#define SPRITES_NO_RECORD 0xFFFFFFFFu

/* A frame's palette source (flags bits 8-9); bit 0 of the flags is opaque. */
#define SPRITE_PAL_NONE 0u
#define SPRITE_PAL_DRAWN 1u
#define SPRITE_PAL_NEARBY 2u
#define SPRITE_PAL_CHOSEN 3u

/* Extract the sprites from rom_dir into assets_dir (sprites/).
   Returns 1 when sprites.bin is written, 0 otherwise. */
int sprites_extract(const char *rom_dir, const char *assets_dir);

#endif
