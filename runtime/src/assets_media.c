/**
 *    Name:        assets_media.c
 *    Description: loads the media of the game's assets: the tilesets, the sprite sheets and the MultiPCM's
 *                 samples with their headers (game/assets.h)
 *    Version:     0.1.0
 *    Created:     27-10-2026
 *    Modified:    27-10-2026
 *    Author:      Sebastian Toyos
 *
 *    license:BSD-3-Clause
 *    The files are the extractor's (extract_assets.py):
 *    - assets/tilesets: tilesets.txt (a tileset a line: its name, then the tile numbers it holds as hex
 *      ranges FIRST-LAST, in the order its PNG lays them out, 32 a row), and NAME.png, 8-bit indexes whose
 *      low 4 bits are the pens (tools/tilesets.py);
 *    - assets/sprites: sheets.txt (the sheets, a line each), NAME.png and NAME.json (its 'bits', 4 or 8, and
 *      its 'frames': where each piece is in the PNG, x, y, width, height, and the place of its graphics in
 *      the sprite chips, 'word': bank << 20 | offset, in 32-bit words). A piece is rows of words, each word
 *      8 pens of 4 bits or 4 of 8, the first pen in its top bits; a 4-bit sheet's index holds the pen in its
 *      low 4 bits (the rest are the sheet's palette slots);
 *    - assets/sound/samples: samples.txt (where each sample is in the MultiPCM's 4 MB: 'OFFSET LENGTH NAME',
 *      and 'page P sets S...': the sound sets that put page P, the 512 KB from P x 80000, in a window of
 *      the chip), NAME.wav (mono, 8 bits unsigned or 16 bits; the chip's bytes are signed), and headers.txt
 *      (the 512 sample headers, tools/pcm_samples.py: their fields by name and the sample each one plays).
 *    The graphics and the samples are kept by the places the game's numbers give them (a tile number, a
 *    place of the sprite chips, a place of the MultiPCM's address space): what no asset holds reads as the
 *    board's empty chips do, all ones.
 */
#include "game/assets.h"

#include "assets_internal.h"
#include "json.h"
#include "png.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TILE_COUNT     0x8000u
#define TILESET_ROW    32u           /* tiles a row of a tileset's PNG */
#define TILESET_NAME_SIZE 64u        /* a tileset's name in tiles.bin's header (the longest is 28) */
#define TILE_PALETTE_PROGRAM 0x200000u /* the program ROM's size: a tile's palette offset lies in it */

/* Defined below, with the samples: the binary tilesets path uses them. */
static uint32_t le32(const uint8_t *at);
static uint8_t *read_binary_file(const char *path, size_t *size);
#define PCM_SIZE       0x400000u
#define PCM_HEADERS    0x200u
#define PCM_HEADER     12u
#define PCM_FIXED      0x100000u     /* the chip's addresses below it are its own; above, two windows */
#define PCM_WINDOW     0x80000u
#define PCM_SETS       32

/* ---- lines of a text ---- */

/* The words of the line at 'line' (up to a '#' or its end) into 'words': how many */
static int line_words(char *line, char **words, int room)
{
	int count = 0;
	char *hash = strchr(line, '#');

	if (hash)
		*hash = 0;
	for (char *at = strtok(line, " \t\r"); at && count < room; at = strtok(NULL, " \t\r"))
		words[count++] = at;
	return count;
}

/* The lines of 'text' one after the other: each call hands the next one (cut in place), NULL at the end */
static char *next_text_line(char **at)
{
	char *line = *at;
	char *end;

	if (!line || !*line)
		return NULL;
	end = strchr(line, '\n');
	if (end)
	{
		*end = 0;
		*at = end + 1;
	}
	else
		*at = line + strlen(line);
	return line;
}

/* ---- the tilesets ---- */

static const uint8_t *tile_pens[TILE_COUNT];

/* Where in the program ROM each tile's palette starts (tile_palettes.json),
   by tile number; 0 when no section names the tile. The PNG path does not
   build it (a PNG's palette slots are per tileset, not per tile); the binary
   path does. Nothing reads it yet — the game's colours come from its own
   palette RAM, as the PNG path's pens do — it is carried so the binary
   keeps what the host's index knows. */
static uint32_t tile_palette_offset[TILE_COUNT];

/* 1 when the tilesets came from the Shape B binary (tilesets/tiles.bin),
   0 when they came from the PNGs (tilesets.txt + *.png); main.c logs it
   after assets_load. */
int assets_tilesets_binary;

static int assets_read_tilesets_png(const char *folder)
{
	char *text = assets_read_file(assets_path(folder, "tilesets/tilesets.txt"));
	char *cursor = text;
	char *line;
	uint32_t filled = 0;

	if (!text)
	{
		snprintf(assets_problem, ASSETS_PROBLEM_SIZE, "%s cannot be read", assets_path(folder, "tilesets/tilesets.txt"));
		return 0;
	}
	while ((line = next_text_line(&cursor)) != NULL)
	{
		char *words[256];
		const int count = line_words(line, words, 256);
		uint32_t tiles = 0, index = 0;
		char png_path[512];
		png_image image;
		const char *wrong;
		uint8_t *pens;

		if (count < 2)
			continue;
		for (int word = 1; word < count; word++)
		{
			const unsigned long first = strtoul(words[word], NULL, 16);
			const char *dash = strchr(words[word], '-');
			const unsigned long last = dash ? strtoul(dash + 1, NULL, 16) : first;

			if (last < first || last >= TILE_COUNT)
			{
				snprintf(assets_problem, ASSETS_PROBLEM_SIZE, "the tileset %s has tiles the board has not", words[0]);
				free(text);
				return 0;
			}
			tiles += (uint32_t)(last - first + 1);
		}
		snprintf(png_path, sizeof(png_path), "tilesets/%s.png", words[0]);
		if ((wrong = png_read(assets_path(folder, png_path), &image)) != NULL)
		{
			snprintf(assets_problem, ASSETS_PROBLEM_SIZE, "%s %s", assets_path(folder, png_path), wrong);
			free(text);
			return 0;
		}
		if (image.width != TILESET_ROW * 16 || image.height < (tiles + TILESET_ROW - 1) / TILESET_ROW * 16
			|| !(pens = malloc((size_t)tiles * 256)))
		{
			snprintf(assets_problem, ASSETS_PROBLEM_SIZE, "%s is not as large as its tiles", assets_path(folder, png_path));
			png_free(&image);
			free(text);
			return 0;
		}
		for (int word = 1; word < count; word++)
		{
			const uint32_t first = (uint32_t)strtoul(words[word], NULL, 16);
			const char *dash = strchr(words[word], '-');
			const uint32_t last = dash ? (uint32_t)strtoul(dash + 1, NULL, 16) : first;

			for (uint32_t tile = first; tile <= last; tile++, index++)
			{
				uint8_t *tile_out = &pens[(size_t)index * 256];
				const uint32_t left = index % TILESET_ROW * 16, top = index / TILESET_ROW * 16;

				for (int y = 0; y < 16; y++)
					for (int x = 0; x < 16; x++)
						tile_out[y * 16 + x] = image.pixels[(size_t)(top + y) * image.width + left + x] & 0x0f;
				if (tile_pens[tile])
				{
					snprintf(assets_problem, ASSETS_PROBLEM_SIZE, "tile %04X is in two tilesets", tile);
					png_free(&image);
					free(text);
					return 0;
				}
				tile_pens[tile] = tile_out;
				filled++;
			}
		}
		png_free(&image);
	}
	free(text);
	if (filled != TILE_COUNT)
	{
		snprintf(assets_problem, ASSETS_PROBLEM_SIZE, "the tilesets hold %u of the board's %u tiles", filled, TILE_COUNT);
		return 0;
	}
	return 1;
}

/* A tile's 128 raw bytes as its 256 pens (tools/core/asset_formats.py
   tile_sheet_pens, reversed): row y's 8 bytes hold 16 pens, two a byte,
   high nibble first, in the order TILE_ROW_ORDER (MAME's x offsets); pen
   (x, y) is the high nibble when x is even, the low nibble when odd. */
static const uint8_t tile_row_order[8] = { 0, 2, 1, 3, 4, 6, 5, 7 };

/* The Shape B binary (tilesets/tiles.bin): 1 when it builds the same
   tile_pens[] the PNG path builds, else 0 (missing or corrupt — the caller
   falls back to the PNGs). Nothing is touched on failure: the file is
   validated whole before any global is written. */
static int assets_read_tilesets_binary(const char *folder)
{
	uint8_t *bin = NULL, *seen = NULL, *pens = NULL;
	uint32_t *palettes = NULL;
	size_t bin_size = 0, head = 8, slot;
	uint32_t sets, set, filled = 0;

	bin = read_binary_file(assets_path(folder, "tilesets/tiles.bin"), &bin_size);
	if (!bin || bin_size < 8)
	{
		free(bin);
		return 0;
	}
	sets = le32(bin);
	if (sets == 0 || sets > 256 || le32(bin + 4) != TILE_COUNT)
	{
		free(bin);
		return 0;
	}
	seen = calloc(TILE_COUNT, 1);
	if (!seen)
	{
		free(bin);
		return 0;
	}
	/* the header: each tileset's name (NUL-terminated in its 64 bytes) +
	   ranges; every tile in exactly one range (the PNG path's duplicate
	   check), and the file exactly the header + the tiles + the palettes. */
	for (set = 0; set < sets; set++)
	{
		uint32_t ranges, range;

		if (head + TILESET_NAME_SIZE + 4 > bin_size || !memchr(bin + head, 0, TILESET_NAME_SIZE))
		{
			free(seen);
			free(bin);
			return 0;
		}
		ranges = le32(bin + head + TILESET_NAME_SIZE);
		if (ranges == 0 || ranges > 1024 || head + TILESET_NAME_SIZE + 4 + (size_t)ranges * 8 > bin_size)
		{
			free(seen);
			free(bin);
			return 0;
		}
		head += TILESET_NAME_SIZE + 4;
		for (range = 0; range < ranges; range++, head += 8)
		{
			const uint32_t first = le32(bin + head), last = le32(bin + head + 4);
			uint32_t tile;

			if (first > last || last >= TILE_COUNT)
			{
				free(seen);
				free(bin);
				return 0;
			}
			for (tile = first; tile <= last; tile++)
			{
				if (seen[tile])
				{
					free(seen);
					free(bin);
					return 0;
				}
				seen[tile] = 1;
			}
			filled += last - first + 1;
		}
	}
	free(seen);
	if (filled != TILE_COUNT)
	{
		free(bin);
		return 0;
	}
	if (bin_size != head + (size_t)TILE_COUNT * 128 + (size_t)TILE_COUNT * 4)
	{
		free(bin);
		return 0;
	}
	/* the palette offsets: a program-ROM address, or 0 (unknown). */
	for (slot = 0; slot < TILE_COUNT; slot++)
		if (le32(bin + head + (size_t)TILE_COUNT * 128 + slot * 4) >= TILE_PALETTE_PROGRAM)
		{
			free(bin);
			return 0;
		}
	pens = malloc((size_t)TILE_COUNT * 256);
	palettes = malloc((size_t)TILE_COUNT * 4);
	if (!pens || !palettes)
	{
		free(pens);
		free(palettes);
		free(bin);
		return 0;
	}
	/* decode: the raw tiles, in PNG order, into pens + palette offsets
	   (locals — the globals are written only by the commit below). */
	{
		size_t at = 8, index = 0;

		for (set = 0; set < sets; set++)
		{
			const uint32_t ranges = le32(bin + at + TILESET_NAME_SIZE);

			at += TILESET_NAME_SIZE + 4;
			for (uint32_t range = 0; range < ranges; range++, at += 8)
			{
				const uint32_t first = le32(bin + at), last = le32(bin + at + 4);

				for (uint32_t tile = first; tile <= last; tile++, index++)
				{
					const uint8_t *raw = bin + head + index * 128;
					uint8_t *out = pens + index * 256;

					(void)tile;
					for (int y = 0; y < 16; y++)
						for (int x = 0; x < 16; x++)
						{
							const uint8_t byte = raw[y * 8 + tile_row_order[x / 2]];

							out[y * 16 + x] = (uint8_t)(x % 2 == 0 ? byte >> 4 : byte & 0x0f);
						}
					palettes[index] = le32(bin + head + (size_t)TILE_COUNT * 128 + index * 4);
				}
			}
		}
	}
	/* commit: the pens (one block, a tile's pens at its PNG-order slot)
	   and the palette offsets, by tile number. */
	{
		size_t at = 8, index = 0;

		for (set = 0; set < sets; set++)
		{
			const uint32_t ranges = le32(bin + at + TILESET_NAME_SIZE);

			at += TILESET_NAME_SIZE + 4;
			for (uint32_t range = 0; range < ranges; range++, at += 8)
			{
				const uint32_t first = le32(bin + at), last = le32(bin + at + 4);

				for (uint32_t tile = first; tile <= last; tile++, index++)
				{
					tile_pens[tile] = pens + index * 256;
					tile_palette_offset[tile] = palettes[index];
				}
			}
		}
	}
	free(palettes);
	free(bin);
	return 1;
}

/* The tilesets, from the Shape B binary when it is there (tilesets/
   tiles.bin), else from the PNGs (tilesets.txt + *.png).
   assets_tilesets_binary says which path was taken. */
int assets_read_tilesets(const char *folder)
{
	assets_tilesets_binary = 0;
	if (assets_read_tilesets_binary(folder))
	{
		assets_tilesets_binary = 1;
		return 1;
	}
	return assets_read_tilesets_png(folder);
}

/* ---- the sprite sheets ---- */

#define SPRITE_RECORD_COUNT 9785u	/* the piece records at 0x122B74 */
#define SPRITE_REGION_WORDS 0x400000u	/* the sprite ROM's 32-bit words */
#define SPRITE_PROGRAM_SIZE 0x200000u	/* the program ROM's size: a piece's palette offset lies in it */
#define SPRITE_SHEET_NAME_SIZE 64u	/* a sheet's name in sprites.bin's header (the longest is 43) */
#define SPRITE_ROW_NAME_SIZE 48u	/* a row's name in sprites.bin's header (the longest is 35) */
#define SPRITE_FRAME_FIELDS 11u	/* the uint32 fields of a frame in sprites.bin */

typedef struct
{
	uint32_t first;
	uint32_t count;
	uint32_t *words;
} sprite_block;

typedef struct
{
	int sheet;
	int bits;
	uint32_t x, y, width, height;
	uint32_t word, words;
} sprite_piece;

static sprite_block *sprite_blocks;
static size_t sprite_block_count;
static size_t last_block;
static uint32_t *sprite_words_flat;

/* 1 when the sprites came from the Shape B binary (sprites/sprites.bin),
   0 when they came from the PNGs (sheets.txt + *.png + *.json); main.c logs
   it after assets_load. */
int assets_sprites_binary;

/* A piece's palette, by record number (the binary path builds them; the
   PNG path leaves them 0 — the PNGs' palette slots are per sheet, not per
   piece — as the tilesets' palette offsets are). Nothing reads them yet —
   the game's colours come from its own palette RAM, as the PNG path's pens
   do — they are carried so the binary keeps what the host's index knows.
   The flags are bit 0: opaque; bits 1-2: the palette's source (0 none,
   1 drawn, 2 nearby, 3 chosen). */
static uint32_t sprite_record_palette[SPRITE_RECORD_COUNT];
static uint8_t sprite_record_palette_flags[SPRITE_RECORD_COUNT];

/* The blocks from the pieces (sorted by word, merged where they touch or
   overlap, skipping empty pieces): the blocks the game reads, in *blocks
   with *count; the caller frees them (and their words) on failure. The PNG
   path and the binary path share it, so both builds agree. by_word is
   defined below, with the pieces; the helper needs it here. */
static int by_word(const void *first, const void *second);

static int sprite_build_blocks(sprite_piece *pieces, size_t piece_count, sprite_block **blocks_out,
	size_t *count_out)
{
	sprite_block *blocks;
	size_t count = 0;

	*blocks_out = NULL;
	*count_out = 0;
	qsort(pieces, piece_count, sizeof(*pieces), by_word);
	blocks = calloc(piece_count ? piece_count : 1, sizeof(*blocks));
	if (!blocks)
		return 0;
	for (size_t index = 0; index < piece_count; index++)
	{
		sprite_block *last = count ? &blocks[count - 1] : NULL;
		const uint32_t end = pieces[index].word + pieces[index].words;

		if (pieces[index].words == 0)
			continue;
		if (last && pieces[index].word <= last->first + last->count)
		{
			if (end > last->first + last->count)
				last->count = end - last->first;
			continue;
		}
		blocks[count].first = pieces[index].word;
		blocks[count].count = pieces[index].words;
		count++;
	}
	for (size_t block = 0; block < count; block++)
		if (!(blocks[block].words = malloc((size_t)blocks[block].count * 4)))
		{
			for (size_t at = 0; at < block; at++)
				free(blocks[at].words);
			free(blocks);
			return 0;
		}
	last_block = 0;
	*blocks_out = blocks;
	*count_out = count;
	return 1;
}

static int by_word(const void *first, const void *second)
{
	const uint32_t one = ((const sprite_piece *)first)->word, other = ((const sprite_piece *)second)->word;

	return one < other ? -1 : one > other;
}

/* The block holding 'place', or sprite_block_count when none does */
static size_t block_of(uint32_t place)
{
	size_t low = 0, high = sprite_block_count;

	if (last_block < sprite_block_count && place - sprite_blocks[last_block].first < sprite_blocks[last_block].count)
		return last_block;
	while (low < high)
	{
		const size_t middle = (low + high) / 2;

		if (sprite_blocks[middle].first <= place)
			low = middle + 1;
		else
			high = middle;
	}
	if (low == 0 || place - sprite_blocks[low - 1].first >= sprite_blocks[low - 1].count)
		return sprite_block_count;
	return last_block = low - 1;
}

static uint32_t sprite_word(uint32_t place)
{
	if (sprite_words_flat)
		return place < SPRITE_REGION_WORDS ? sprite_words_flat[place] : 0xffffffffu;
	{
		const size_t block = block_of(place);

		/* (no chip holds graphics where no block is) */
		return block < sprite_block_count ? sprite_blocks[block].words[place - sprite_blocks[block].first] : 0xffffffffu;
	}
}

/* The pieces of the sheet 'name' (its JSON) added to 'pieces' */
static int sheet_pieces(const char *folder, const char *name, int sheet, sprite_piece **pieces, size_t *count,
	size_t *room)
{
	char json_path[512];
	char *text;
	json_value *document;
	const json_value *frames, *bits;
	char error[128];

	snprintf(json_path, sizeof(json_path), "sprites/%s.json", name);
	if (!(text = assets_read_file(assets_path(folder, json_path))))
	{
		snprintf(assets_problem, ASSETS_PROBLEM_SIZE, "%s cannot be read", assets_path(folder, json_path));
		return 0;
	}
	document = json_parse(text, error, sizeof(error));
	free(text);
	frames = json_member(document, "frames");
	bits = json_member(document, "bits");
	if (!frames || frames->kind != JSON_ARRAY || !bits || (bits->number != 4 && bits->number != 8))
	{
		snprintf(assets_problem, ASSETS_PROBLEM_SIZE, "%s cannot be read%s%s", json_path, document ? "" : ": ", document ? "" : error);
		json_free(document);
		return 0;
	}
	for (size_t index = 0; index < frames->count; index++)
	{
		const json_value *frame = &frames->items[index];
		const json_value *x = json_member(frame, "x"), *y = json_member(frame, "y");
		const json_value *width = json_member(frame, "width"), *height = json_member(frame, "height");
		const char *word = json_text(frame, "word");
		sprite_piece *piece;

		if (!x || !y || !width || !height || !word)
		{
			snprintf(assets_problem, ASSETS_PROBLEM_SIZE, "%s has a piece without its place", json_path);
			json_free(document);
			return 0;
		}
		if (*count == *room)
		{
			sprite_piece *grown;

			*room = *room ? *room * 2 : 4096;
			if (!(grown = realloc(*pieces, *room * sizeof(**pieces))))
			{
				json_free(document);
				return 0;
			}
			*pieces = grown;
		}
		piece = &(*pieces)[(*count)++];
		piece->sheet = sheet;
		piece->bits = (int)bits->number;
		piece->x = (uint32_t)x->number;
		piece->y = (uint32_t)y->number;
		piece->width = (uint32_t)width->number;
		piece->height = (uint32_t)height->number;
		piece->word = (uint32_t)strtoul(word, NULL, 16);
		piece->words = piece->width / (32u / (uint32_t)piece->bits) * piece->height;
	}
	json_free(document);
	return 1;
}

static int assets_read_sprites_png(const char *folder)
{
	char *list = assets_read_file(assets_path(folder, "sprites/sheets.txt"));
	char *cursor = list;
	char *line;
	char **names = NULL;
	int sheet_count = 0, sheet_room = 0;
	sprite_piece *pieces = NULL;
	size_t piece_count = 0, piece_room = 0;
	int read = 1;

	if (!list)
	{
		snprintf(assets_problem, ASSETS_PROBLEM_SIZE, "%s cannot be read", assets_path(folder, "sprites/sheets.txt"));
		return 0;
	}
	while (read && (line = next_text_line(&cursor)) != NULL)
	{
		char *words[2];

		if (line_words(line, words, 2) < 1)
			continue;
		if (sheet_count == sheet_room)
		{
			char **grown;

			sheet_room = sheet_room ? sheet_room * 2 : 256;
			if (!(grown = realloc(names, (size_t)sheet_room * sizeof(char *))))
				break;
			names = grown;
		}
		names[sheet_count] = words[0];
		read = sheet_pieces(folder, words[0], sheet_count, &pieces, &piece_count, &piece_room);
		sheet_count++;
	}
	/* the blocks: the places the pieces cover, one block a run of them that touch or overlap */
	if (read && !sprite_build_blocks(pieces, piece_count, &sprite_blocks, &sprite_block_count))
	{
		snprintf(assets_problem, ASSETS_PROBLEM_SIZE, "no memory for the sprites");
		read = 0;
	}
	/* each sheet's pieces into their blocks: their pens as the chip's words */
	for (int sheet = 0; read && sheet < sheet_count; sheet++)
	{
		char png_path[512];
		png_image image;
		const char *wrong;

		snprintf(png_path, sizeof(png_path), "sprites/%s.png", names[sheet]);
		if ((wrong = png_read(assets_path(folder, png_path), &image)) != NULL)
		{
			snprintf(assets_problem, ASSETS_PROBLEM_SIZE, "%s %s", assets_path(folder, png_path), wrong);
			read = 0;
			break;
		}
		for (size_t index = 0; read && index < piece_count; index++)
		{
			const sprite_piece *piece = &pieces[index];
			const uint32_t per_word = 32u / (uint32_t)piece->bits;
			const uint32_t row_words = piece->width / per_word;
			const uint8_t mask = piece->bits == 4 ? 0x0f : 0xff;

			if (piece->sheet != sheet || piece->words == 0)
				continue;
			if (piece->x + piece->width > image.width || piece->y + piece->height > image.height)
			{
				snprintf(assets_problem, ASSETS_PROBLEM_SIZE, "%s is smaller than its pieces", assets_path(folder, png_path));
				read = 0;
				break;
			}
			for (uint32_t row = 0; row < piece->height; row++)
				for (uint32_t column = 0; column < row_words; column++)
				{
					const uint8_t *pens = &image.pixels[(size_t)(piece->y + row) * image.width + piece->x + column * per_word];
					const uint32_t place = piece->word + row * row_words + column;
					uint32_t value = 0;

					for (uint32_t pen = 0; pen < per_word; pen++)
						value |= (uint32_t)(pens[pen] & mask) << (32 - (uint32_t)piece->bits * (pen + 1));
					sprite_blocks[block_of(place)].words[place - sprite_blocks[block_of(place)].first] = value;
				}
		}
		png_free(&image);
	}
	free(pieces);
	free(names);
	free(list);
	return read;
}

/* A sheet's header in sprites.bin, as the loader reads it. */
typedef struct
{
	uint32_t bits, frame_count, row_count, palette_count;
	uint32_t palettes[8];
} sprite_sheet_head;

/* The Shape B binary (sprites/sprites.bin): 1 when it builds the same
   sprite_blocks[] the PNG path builds, else 0 (missing or corrupt — the
   caller falls back to the PNGs). Nothing is touched on failure: the file
   is validated whole before any global is written. The frames' word ranges
   define the blocks (the shared helper); the words section fills them in
   block order; each frame's record is checked against the raw piece
   records the file carries (their size, place and bank must decode to the
   frame), and every record must appear in exactly one frame. */
static int assets_read_sprites_binary(const char *folder)
{
	uint8_t *bin = NULL;
	size_t bin_size = 0, at = 16, index;
	uint32_t sheet_count, frame_count, total_words;
	sprite_sheet_head *sheets = NULL;
	sprite_piece *pieces = NULL;
	uint32_t *records = NULL;
	uint8_t *seen = NULL;
	uint32_t *palettes = NULL;
	uint8_t *flags = NULL;
	sprite_block *blocks = NULL;
	size_t block_count = 0, words_at, words_seen = 0;
	int ok = 0;

	bin = read_binary_file(assets_path(folder, "sprites/sprites.bin"), &bin_size);
	if (!bin || bin_size < 16)
	{
		free(bin);
		return 0;
	}
	sheet_count = le32(bin);
	frame_count = le32(bin + 4);
	total_words = le32(bin + 12);
	if (sheet_count == 0 || sheet_count > 4096 || frame_count == 0 || frame_count > 65536
		|| le32(bin + 8) != SPRITE_RECORD_COUNT || total_words == 0 || total_words > SPRITE_REGION_WORDS)
	{
		free(bin);
		return 0;
	}
	sheets = malloc(sheet_count * sizeof(*sheets));
	pieces = malloc(frame_count * sizeof(*pieces));
	records = malloc(frame_count * sizeof(*records));
	seen = calloc(SPRITE_RECORD_COUNT, 1);
	palettes = malloc((size_t)SPRITE_RECORD_COUNT * 4);
	flags = malloc(SPRITE_RECORD_COUNT);
	if (!sheets || !pieces || !records || !seen || !palettes || !flags)
		goto done;
	/* the sheets: name (NUL-terminated in its 64 bytes) + bits + counts +
	   palette offsets (a program-ROM address, or 0) */
	for (uint32_t sheet = 0; sheet < sheet_count; sheet++)
	{
		uint32_t bits, frames, rows, pals;

		if (at + SPRITE_SHEET_NAME_SIZE + 16 > bin_size || !memchr(bin + at, 0, SPRITE_SHEET_NAME_SIZE))
			goto done;
		bits = le32(bin + at + SPRITE_SHEET_NAME_SIZE);
		frames = le32(bin + at + SPRITE_SHEET_NAME_SIZE + 4);
		rows = le32(bin + at + SPRITE_SHEET_NAME_SIZE + 8);
		pals = le32(bin + at + SPRITE_SHEET_NAME_SIZE + 12);
		if ((bits != 4 && bits != 8) || frames == 0 || frames > frame_count || rows == 0 || rows > frames
			|| pals == 0 || pals > 8
			|| (bits == 8 && pals != 1) || at + SPRITE_SHEET_NAME_SIZE + 16 + (size_t)pals * 4 > bin_size)
			goto done;
		sheets[sheet].bits = bits;
		sheets[sheet].frame_count = frames;
		sheets[sheet].row_count = rows;
		sheets[sheet].palette_count = pals;
		for (uint32_t pal = 0; pal < pals; pal++)
		{
			sheets[sheet].palettes[pal] = le32(bin + at + SPRITE_SHEET_NAME_SIZE + 16 + pal * 4);
			if (sheets[sheet].palettes[pal] >= SPRITE_PROGRAM_SIZE)
				goto done;
		}
		at += SPRITE_SHEET_NAME_SIZE + 16 + (size_t)pals * 4;
	}
	/* the rows: each sheet's rows cover its frames in order, first to last */
	for (uint32_t sheet = 0; sheet < sheet_count; sheet++)
	{
		uint32_t first = 0;

		for (uint32_t row = 0; row < sheets[sheet].row_count; row++)
		{
			uint32_t at_first, count;

			if (at + SPRITE_ROW_NAME_SIZE + 8 > bin_size || !memchr(bin + at, 0, SPRITE_ROW_NAME_SIZE))
				goto done;
			at_first = le32(bin + at + SPRITE_ROW_NAME_SIZE);
			count = le32(bin + at + SPRITE_ROW_NAME_SIZE + 4);
			if (at_first != first || count == 0 || count > sheets[sheet].frame_count - first)
				goto done;
			first += count;
			at += SPRITE_ROW_NAME_SIZE + 8;
		}
		if (first != sheets[sheet].frame_count)
			goto done;
	}
	/* the frames: each one's place in its sheet, its size, and its palette */
	{
		uint32_t frames_seen = 0;

		for (uint32_t sheet = 0; sheet < sheet_count; sheet++)
			frames_seen += sheets[sheet].frame_count;
		if (frames_seen != frame_count)
			goto done;
	}
	for (index = 0; index < frame_count; index++)
	{
		const uint8_t *field = bin + at;
		uint32_t record, sheet, slot, bits, x, y, width, height, word, palette, flag;
		uint32_t per_word, words;

		if (at + SPRITE_FRAME_FIELDS * 4 > bin_size)
			goto done;
		record = le32(field);
		sheet = le32(field + 4);
		slot = le32(field + 8);
		bits = le32(field + 12);
		x = le32(field + 16);
		y = le32(field + 20);
		width = le32(field + 24);
		height = le32(field + 28);
		word = le32(field + 32);
		palette = le32(field + 36);
		flag = le32(field + 40);
		at += SPRITE_FRAME_FIELDS * 4;
		if (sheet >= sheet_count || bits != sheets[sheet].bits || slot >= sheets[sheet].palette_count
			|| palette != sheets[sheet].palettes[slot] || palette >= SPRITE_PROGRAM_SIZE
			|| (flag & ~0x301u) != 0 || width == 0 || height == 0 || x > 1024 || width > 1024 - x)
			goto done;
		per_word = 32u / bits;
		if (width % per_word != 0)
			goto done;
		words = width / per_word * height;
		if (words == 0 || word >= SPRITE_REGION_WORDS || words > SPRITE_REGION_WORDS - word)
			goto done;
		if (record == 0xFFFFFFFFu)
		{
			/* an unused strip: 8 pixels wide, 4 bits, at the sheet's origin */
			if (width != 8 || bits != 4 || x != 0 || y != 0)
				goto done;
		}
		else
		{
			uint32_t source;

			if (record >= SPRITE_RECORD_COUNT || seen[record])
				goto done;
			seen[record] = 1;
			source = (flag >> 8) & 3u;
			if ((palette == 0) != (source == 0))
				goto done;
			palettes[record] = palette;
			flags[record] = (uint8_t)((flag & 1u) | (source << 1));
		}
		records[index] = record;
		pieces[index].sheet = (int)sheet;
		pieces[index].bits = (int)bits;
		pieces[index].x = x;
		pieces[index].y = y;
		pieces[index].width = width;
		pieces[index].height = height;
		pieces[index].word = word;
		pieces[index].words = words;
	}
	for (uint32_t record = 0; record < SPRITE_RECORD_COUNT; record++)
		if (!seen[record])
			goto done;
	/* the records: each frame's record must decode to the frame (the size
	   in its high byte is the rows, in its low the words a row; the word's
	   bank is in the width word's bits 13 and 15, its bits 16-19 in the
	   height word's top nibble) */
	if (at + (size_t)SPRITE_RECORD_COUNT * 12 > bin_size)
		goto done;
	for (index = 0; index < frame_count; index++)
	{
		const uint8_t *record = bin + at + (size_t)records[index] * 12;
		uint32_t size, address, height_word, width_word, bank, per_row;
		uint32_t width, height, word, words;

		if (records[index] == 0xFFFFFFFFu)
			continue;
		size = (uint32_t)record[0] | (uint32_t)record[1] << 8;
		address = (uint32_t)record[2] | (uint32_t)record[3] << 8;
		height_word = (uint32_t)record[6] | (uint32_t)record[7] << 8;
		width_word = (uint32_t)record[10] | (uint32_t)record[11] << 8;
		bank = ((width_word & 0x2000u) >> 13) | ((width_word & 0x8000u) >> 14);
		per_row = size & 0xFFu;
		height = size >> 8;
		width = per_row * (32u / (uint32_t)pieces[index].bits);
		word = (bank << 20) | ((height_word & 0xF000u) << 4) | address;
		words = per_row * height;
		if (width != pieces[index].width || height != pieces[index].height || word != pieces[index].word
			|| words != pieces[index].words)
			goto done;
	}
	at += (size_t)SPRITE_RECORD_COUNT * 12;
	/* the words: the file ends exactly at the blob's end, and the blob
	   holds exactly the blocks' words */
	if (bin_size - at != (size_t)total_words * 4)
		goto done;
	words_at = at;
	if (!sprite_build_blocks(pieces, frame_count, &blocks, &block_count))
		goto done;
	for (size_t block = 0; block < block_count; block++)
		words_seen += blocks[block].count;
	if (words_seen != total_words)
		goto done;
	for (size_t block = 0; block < block_count; block++)
		for (uint32_t word = 0; word < blocks[block].count; word++)
		{
			blocks[block].words[word] = le32(bin + words_at);
			words_at += 4;
		}
	/* commit: the blocks and the pieces' palettes, by record number */
	sprite_blocks = blocks;
	sprite_block_count = block_count;
	last_block = 0;
	blocks = NULL;
	memcpy(sprite_record_palette, palettes, (size_t)SPRITE_RECORD_COUNT * 4);
	memcpy(sprite_record_palette_flags, flags, SPRITE_RECORD_COUNT);
	ok = 1;
done:
	if (blocks)
	{
		for (size_t block = 0; block < block_count; block++)
			free(blocks[block].words);
		free(blocks);
	}
	free(sheets);
	free(pieces);
	free(records);
	free(seen);
	free(palettes);
	free(flags);
	free(bin);
	return ok;
}

/* The sprite sheets, from the Shape B binary when it is there (sprites/
   sprites.bin), else from the PNGs (sheets.txt + *.png + *.json).
   assets_sprites_binary says which path was taken. */
static void sprite_flatten_blocks(void)
{
	uint32_t *flat = (uint32_t *)malloc((size_t)SPRITE_REGION_WORDS * sizeof(uint32_t));

	if (!flat)
		return;
	memset(flat, 0xff, (size_t)SPRITE_REGION_WORDS * sizeof(uint32_t));
	for (size_t block = 0; block < sprite_block_count; block++)
	{
		if (sprite_blocks[block].first < SPRITE_REGION_WORDS)
		{
			uint32_t copy_count = sprite_blocks[block].count;

			if (copy_count > SPRITE_REGION_WORDS - sprite_blocks[block].first)
				copy_count = SPRITE_REGION_WORDS - sprite_blocks[block].first;
			memcpy(flat + sprite_blocks[block].first, sprite_blocks[block].words,
				(size_t)copy_count * sizeof(uint32_t));
		}
		free(sprite_blocks[block].words);
	}
	free(sprite_blocks);
	sprite_blocks = NULL;
	sprite_block_count = 0;
	free(sprite_words_flat);
	sprite_words_flat = flat;
}

int assets_read_sprites(const char *folder)
{
	int ok;

	assets_sprites_binary = 0;
	if (assets_read_sprites_binary(folder))
	{
		assets_sprites_binary = 1;
		sprite_flatten_blocks();
		return 1;
	}
	ok = assets_read_sprites_png(folder);
	if (ok)
		sprite_flatten_blocks();
	return ok;
}

/* ---- the samples ---- */

typedef struct
{
	uint32_t offset;
	uint32_t length;
	const uint8_t *data;
	char *name;
} pcm_block;

static pcm_block *pcm_blocks;
static size_t pcm_block_count;
static size_t last_pcm;
static uint8_t pcm_headers[PCM_HEADERS * PCM_HEADER];
static int set_pages[PCM_SETS];

/* The blob the binary path's blocks point into (pcm.bin's sample bytes);
   the WAV path's blocks point at their own WAV reads instead. */
static uint8_t *pcm_blob;

/* 1 when the samples came from the Shape B binary (pcm.bin), 0 from the
   WAVs; main.c logs it after assets_load. */
int assets_samples_binary;

/* A binary block has no name (pcm.bin carries none); sample_place only
   runs on the WAV path's headers, so this is never matched, only kept
   non-NULL. */
static char pcm_no_name[] = "";

/* A WAV's samples as the chip's bytes (signed: the WAV's unsigned 8 bits, or the top of its 16): NULL when
   it is no mono PCM WAV */
static uint8_t *read_wav(const char *path, uint32_t *length)
{
	FILE *input = fopen(path, "rb");
	uint8_t head[12], chunk[8];
	int bits = 0, mono = 0;
	uint8_t *samples = NULL;

	if (!input)
		return NULL;
	if (fread(head, 1, 12, input) != 12 || memcmp(head, "RIFF", 4) != 0 || memcmp(head + 8, "WAVE", 4) != 0)
	{
		fclose(input);
		return NULL;
	}
	while (fread(chunk, 1, 8, input) == 8)
	{
		const uint32_t size = (uint32_t)chunk[4] | (uint32_t)chunk[5] << 8 | (uint32_t)chunk[6] << 16 | (uint32_t)chunk[7] << 24;

		if (memcmp(chunk, "fmt ", 4) == 0 && size >= 16)
		{
			uint8_t format[16];

			if (fread(format, 1, 16, input) != 16)
				break;
			mono = format[0] == 1 && format[1] == 0 && format[2] == 1 && format[3] == 0;
			bits = format[14];
			if (fseek(input, (long)(size - 16 + (size & 1)), SEEK_CUR) != 0)
				break;
		}
		else if (memcmp(chunk, "data", 4) == 0 && mono && (bits == 8 || bits == 16))
		{
			uint8_t *raw = malloc(size ? size : 1);

			if (!raw || fread(raw, 1, size, input) != size)
			{
				free(raw);
				break;
			}
			*length = bits == 8 ? size : size / 2;
			for (uint32_t at = 0; at < *length; at++)
				raw[at] = (uint8_t)((bits == 8 ? raw[at] : raw[at * 2 + 1] + 0x80) ^ 0x80);
			samples = raw;
			break;
		}
		else if (fseek(input, (long)(size + (size & 1)), SEEK_CUR) != 0)
			break;
	}
	fclose(input);
	return samples;
}

static int by_offset(const void *first, const void *second)
{
	const uint32_t one = ((const pcm_block *)first)->offset, other = ((const pcm_block *)second)->offset;

	return one < other ? -1 : one > other;
}

/* The place in the 4 MB of the sample 'name' (NAME or NAME+X) on one of 'pages' (a bit a page; 0: the chip's
   fixed part), plus X: -1 when no such sample is there */
static int64_t sample_place(const char *reference, unsigned pages)
{
	char name[256];
	const char *plus = strchr(reference, '+');
	const size_t length = plus ? (size_t)(plus - reference) : strlen(reference);

	if (length >= sizeof(name))
		return -1;
	memcpy(name, reference, length);
	name[length] = 0;
	for (size_t index = 0; index < pcm_block_count; index++)
	{
		const pcm_block *block = &pcm_blocks[index];

		if (strcmp(block->name, name) != 0)
			continue;
		if (pages == 0 ? block->offset < PCM_FIXED : ((pages >> (block->offset / PCM_WINDOW)) & 1u) != 0)
			return (int64_t)block->offset + (plus ? strtoll(plus + 1, NULL, 16) : 0);
	}
	return -1;
}

/* A line of headers.txt as its header's 12 bytes (tools/pcm_samples.py header_bytes) */
static int header_line(char *line, const char *path)
{
	static const struct
	{
		const char *name;
		int at, shift, bits;
	} envelope[] = {
		{ "lfo_vibrato", 7, 0, 8 }, { "attack", 8, 4, 4 }, { "decay1", 8, 0, 4 }, { "decay_level", 9, 4, 4 },
		{ "decay2", 9, 0, 4 }, { "key_rate_scale", 10, 4, 4 }, { "release", 10, 0, 4 }, { "lfo_amplitude", 11, 0, 8 }
	};
	char *words[32];
	const int count = line_words(line, words, 32);
	unsigned long number;
	int window;
	int64_t address = -1;
	uint32_t start, loop = 0, length = 0, format = 0;
	uint8_t *raw;

	if (count == 0)
		return 1;
	number = strtoul(words[0], NULL, 16);
	window = strcmp(words[1], "window_a") == 0 ? 1 : strcmp(words[1], "window_b") == 0 ? 2 : 0;
	if (count < 3 || number >= PCM_HEADERS || (!window && strcmp(words[1], "fixed") != 0))
	{
		snprintf(assets_problem, ASSETS_PROBLEM_SIZE, "%s has a line that is no header", path);
		return 0;
	}
	raw = &pcm_headers[number * PCM_HEADER];
	memset(raw, 0, PCM_HEADER);
	for (int word = 2; word < count; word++)
	{
		char *equals = strchr(words[word], '=');
		const char *key = words[word], *value;
		int64_t place;

		if (!equals)
			continue;
		*equals = 0;
		value = equals + 1;
		if (strcmp(key, "loop") == 0)
			loop = (uint32_t)strtoul(value, NULL, 16);
		else if (strcmp(key, "length") == 0)
			length = (uint32_t)strtoul(value, NULL, 16);
		else if (strcmp(key, "format") == 0)
			format = (uint32_t)strtoul(value, NULL, 16);
		else if (strcmp(key, "at") == 0 || strcmp(key, "sample") == 0 || strcmp(key, "sets") == 0
			|| strcmp(key, "unplayed_sets") == 0)
		{
			if (key[0] == 'a')
				place = (int64_t)strtoul(value, NULL, 16);
			else if (key[0] == 's' && key[1] == 'a')
				place = sample_place(value, 0);
			else
			{
				/* sets S,S:NAME: the sample on the pages those sets put in the window */
				const char *colon = strrchr(value, ':');
				unsigned pages = 0;

				if (!colon)
					return 0;
				for (const char *set = value; set < colon; set = strchr(set, ',') ? strchr(set, ',') + 1 : colon)
				{
					const long sound_set = strtol(set, NULL, 10);

					if (sound_set >= 0 && sound_set < PCM_SETS && set_pages[sound_set] >= 0)
						pages |= 1u << set_pages[sound_set];
				}
				place = sample_place(colon + 1, pages);
				if (place >= 0)
					place &= PCM_WINDOW - 1;
			}
			if (place < 0 || (address >= 0 && address != place))
			{
				snprintf(assets_problem, ASSETS_PROBLEM_SIZE, "%s: header %03lX names a sample that is not there", path, number);
				return 0;
			}
			address = place;
		}
		else
			for (size_t field = 0; field < sizeof(envelope) / sizeof(envelope[0]); field++)
				if (strcmp(key, envelope[field].name) == 0)
					raw[envelope[field].at] |= (uint8_t)((strtoul(value, NULL, 16) & ((1u << envelope[field].bits) - 1)) << envelope[field].shift);
	}
	if (address < 0)
	{
		snprintf(assets_problem, ASSETS_PROBLEM_SIZE, "%s: header %03lX plays no sample", path, number);
		return 0;
	}
	start = (window ? (window == 1 ? 0x100000u : 0x180000u) + (uint32_t)address : (uint32_t)address) | format << 21;
	raw[0] = (uint8_t)(start >> 16);
	raw[1] = (uint8_t)(start >> 8);
	raw[2] = (uint8_t)start;
	raw[3] = (uint8_t)(loop >> 8);
	raw[4] = (uint8_t)loop;
	raw[5] = (uint8_t)((0x10000u - length) >> 8);
	raw[6] = (uint8_t)(0x10000u - length);
	return 1;
}

/* A little-endian uint32 at 'at' (pcm.bin's fields are little-endian). */
static uint32_t le32(const uint8_t *at)
{
	return (uint32_t)at[0] | (uint32_t)at[1] << 8 | (uint32_t)at[2] << 16 | (uint32_t)at[3] << 24;
}

/* A whole binary file into memory (the caller frees it), or NULL; its size
   in *size. (assets_read_file gives no size, and the binary path validates
   pcm.bin's length against its own header.) */
static uint8_t *read_binary_file(const char *path, size_t *size)
{
	FILE *input = fopen(path, "rb");
	uint8_t *data = NULL;
	long length;

	if (!input)
		return NULL;
	if (fseek(input, 0, SEEK_END) == 0 && (length = ftell(input)) >= 0 && fseek(input, 0, SEEK_SET) == 0
		&& (data = malloc((size_t)length + 1)) != NULL && fread(data, 1, (size_t)length, input) != (size_t)length)
	{
		free(data);
		data = NULL;
	}
	fclose(input);
	if (data)
		*size = (size_t)length;
	return data;
}

/* The Shape B binary (pcm.bin + pcm_headers.bin): 1 when it builds the
   same pcm_blocks[] + headers the WAV path builds, else 0 (missing or
   corrupt — the caller falls back to the WAVs). Nothing is touched on
   failure: the file is validated whole before any global is written. */
static int assets_read_samples_binary(const char *folder)
{
	uint8_t *bin = NULL, *headers = NULL;
	size_t bin_size = 0, headers_size = 0, blob_len;
	uint32_t count, blob_size;
	int pages[PCM_SETS];
	pcm_block *blocks = NULL;
	uint8_t *blob = NULL;
	size_t index;

	bin = read_binary_file(assets_path(folder, "sound/samples/pcm.bin"), &bin_size);
	headers = read_binary_file(assets_path(folder, "sound/samples/pcm_headers.bin"), &headers_size);
	if (!bin || !headers || headers_size != PCM_HEADERS * PCM_HEADER || bin_size < 4 + PCM_SETS * 4)
	{
		free(bin);
		free(headers);
		return 0;
	}
	count = le32(bin);
	if (count == 0 || count > 4096 || bin_size < 4 + PCM_SETS * 4 + (size_t)count * 12)
	{
		free(bin);
		free(headers);
		return 0;
	}
	blob_len = bin_size - (4 + PCM_SETS * 4 + (size_t)count * 12);
	if (blob_len == 0 || blob_len > PCM_SIZE)
	{
		free(bin);
		free(headers);
		return 0;
	}
	blob_size = (uint32_t)blob_len;
	/* every record: a place the chip can hold, and bytes inside the blob
	   (the comparisons are written so no sum can wrap). */
	for (index = 0; index < count; index++)
	{
		const uint8_t *record = bin + 4 + PCM_SETS * 4 + index * 12;
		uint32_t offset = le32(record), length = le32(record + 4), at = le32(record + 8);

		if (length == 0 || offset >= PCM_SIZE || length > PCM_SIZE - offset
			|| at >= blob_size || length > blob_size - at)
		{
			free(bin);
			free(headers);
			return 0;
		}
	}
	/* the set_pages: a 512 KB page of the 4 MB region, or -1. */
	for (int set = 0; set < PCM_SETS; set++)
	{
		pages[set] = (int32_t)le32(bin + 4 + (size_t)set * 4);
		if (pages[set] < -1 || pages[set] > 7)
		{
			free(bin);
			free(headers);
			return 0;
		}
	}
	blob = malloc(blob_size);
	blocks = malloc(count * sizeof(*blocks));
	if (!blob || !blocks)
	{
		free(blob);
		free(blocks);
		free(bin);
		free(headers);
		return 0;
	}
	memcpy(blob, bin + 4 + PCM_SETS * 4 + count * 12, blob_size);
	for (index = 0; index < count; index++)
	{
		const uint8_t *record = bin + 4 + PCM_SETS * 4 + index * 12;

		blocks[index].offset = le32(record);
		blocks[index].length = le32(record + 4);
		blocks[index].data = blob + le32(record + 8);
		blocks[index].name = pcm_no_name;
	}
	/* commit: the blob, the blocks (sorted by offset, as assets_pcm_byte's
	   binary search needs), the headers verbatim, and the set_pages. */
	memcpy(pcm_headers, headers, PCM_HEADERS * PCM_HEADER);
	memcpy(set_pages, pages, sizeof(pages));
	pcm_blob = blob;
	pcm_blocks = blocks;
	pcm_block_count = count;
	free(bin);
	free(headers);
	qsort(pcm_blocks, pcm_block_count, sizeof(*pcm_blocks), by_offset);
	return 1;
}

static int assets_read_samples_wav(const char *folder)
{
	char *layout = assets_read_file(assets_path(folder, "sound/samples/samples.txt"));
	char *headers;
	char *cursor = layout;
	char *line;
	size_t room = 0;

	for (int set = 0; set < PCM_SETS; set++)
		set_pages[set] = -1;
	if (!layout)
	{
		snprintf(assets_problem, ASSETS_PROBLEM_SIZE, "%s cannot be read", assets_path(folder, "sound/samples/samples.txt"));
		return 0;
	}
	while ((line = next_text_line(&cursor)) != NULL)
	{
		char *words[64];
		const int count = line_words(line, words, 64);

		if (count >= 3 && strcmp(words[0], "page") == 0 && strcmp(words[2], "sets") == 0)
		{
			for (int word = 3; word < count; word++)
				if (atoi(words[word]) >= 0 && atoi(words[word]) < PCM_SETS)
					set_pages[atoi(words[word])] = atoi(words[1]);
		}
		else if (count >= 3 && strcmp(words[0], "uses") != 0)
		{
			pcm_block *block;
			const uint8_t *data = NULL;
			uint32_t length = 0;

			if (pcm_block_count == room)
			{
				pcm_block *grown;

				room = room ? room * 2 : 256;
				if (!(grown = realloc(pcm_blocks, room * sizeof(*pcm_blocks))))
					return 0;
				pcm_blocks = grown;
			}
			/* (a sample at more than one place: its bytes once) */
			for (size_t index = 0; index < pcm_block_count && !data; index++)
				if (strcmp(pcm_blocks[index].name, words[2]) == 0)
				{
					data = pcm_blocks[index].data;
					length = pcm_blocks[index].length;
				}
			if (!data)
			{
				char wav_path[512];

				snprintf(wav_path, sizeof(wav_path), "sound/samples/%s.wav", words[2]);
				if (!(data = read_wav(assets_path(folder, wav_path), &length)))
				{
					snprintf(assets_problem, ASSETS_PROBLEM_SIZE, "%s cannot be read", assets_path(folder, wav_path));
					free(layout);
					return 0;
				}
			}
			if (length != (uint32_t)strtoul(words[1], NULL, 16) || strtoul(words[0], NULL, 16) + length > PCM_SIZE)
			{
				snprintf(assets_problem, ASSETS_PROBLEM_SIZE, "the sample %s is not as long as samples.txt says", words[2]);
				free(layout);
				return 0;
			}
			block = &pcm_blocks[pcm_block_count++];
			block->offset = (uint32_t)strtoul(words[0], NULL, 16);
			block->length = length;
			block->data = data;
			block->name = malloc(strlen(words[2]) + 1);
			if (!block->name)
				return 0;
			strcpy(block->name, words[2]);
		}
	}
	free(layout);
	qsort(pcm_blocks, pcm_block_count, sizeof(*pcm_blocks), by_offset);
	if (!(headers = assets_read_file(assets_path(folder, "sound/samples/headers.txt"))))
	{
		snprintf(assets_problem, ASSETS_PROBLEM_SIZE, "%s cannot be read", assets_path(folder, "sound/samples/headers.txt"));
		return 0;
	}
	cursor = headers;
	while ((line = next_text_line(&cursor)) != NULL)
		if (!header_line(line, "headers.txt"))
		{
			if (!assets_problem[0])
				snprintf(assets_problem, ASSETS_PROBLEM_SIZE, "headers.txt has a line that is no header");
			free(headers);
			return 0;
		}
	free(headers);
	return 1;
}

/* The samples, from the Shape B binary when it is there (pcm.bin +
   pcm_headers.bin), else from the WAVs (samples.txt + headers.txt).
   assets_samples_binary says which path was taken. */
int assets_read_samples(const char *folder)
{
	assets_samples_binary = 0;
	if (assets_read_samples_binary(folder))
	{
		assets_samples_binary = 1;
		return 1;
	}
	return assets_read_samples_wav(folder);
}

uint8_t assets_pcm_byte(uint32_t place)
{
	size_t low = 0, high = pcm_block_count;

	place %= PCM_SIZE;
	if (place < sizeof(pcm_headers))
		return pcm_headers[place];
	if (last_pcm < pcm_block_count && place - pcm_blocks[last_pcm].offset < pcm_blocks[last_pcm].length)
		return pcm_blocks[last_pcm].data[place - pcm_blocks[last_pcm].offset];
	while (low < high)
	{
		const size_t middle = (low + high) / 2;

		if (pcm_blocks[middle].offset <= place)
			low = middle + 1;
		else
			high = middle;
	}
	if (low == 0 || place - pcm_blocks[low - 1].offset >= pcm_blocks[low - 1].length)
		return 0xff;    /* (no sample there) */
	last_pcm = low - 1;
	return pcm_blocks[low - 1].data[place - pcm_blocks[low - 1].offset];
}

/* ---- the graphics for the video ---- */

const s32_graphics *assets_graphics(void)
{
	static s32_graphics graphics;

	graphics.tile_pens = tile_pens;
	graphics.tile_count = TILE_COUNT;
	graphics.sprite_word = sprite_word;
	graphics.sprite_banks = 4;
	graphics.sprite_words = sprite_words_flat;
	graphics.sprite_words_count = sprite_words_flat ? SPRITE_REGION_WORDS : 0;
	return &graphics;
}
