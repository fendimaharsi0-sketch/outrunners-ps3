/* The Shape B sprite extractor (step 2, piece 3): sprites_extract.h.
 *
 *    The sprite region is ROM_LOAD64_WORD over the 8 sprite chips (16 MB,
 *    tools/orunners_rom.py build_sprites): four 16-bit lanes of 8-byte
 *    groups from each of two bases. The program region is interleave32
 *    (2 MB, build_program); the piece records (9785 x 12 bytes) sit in it
 *    at 0x122B74. The sheet map is sprites_table.h (generated from
 *    sprite_sheets.txt + sprite_palettes.json): the extractor lays the
 *    sheets out as the host's extract does (sheet_parts, then sheet_layout),
 *    and adds the unused strips (graphics no piece covers, as the host's
 *    extract_sprites tail does), so sprites.bin holds the same 9786 frames
 *    the host's sheets.txt + JSONs hold.
 */
#include "sprites_extract.h"
#include "sprites_table.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <sys/stat.h>

/* Defined in main.c (non-static); declared here so this module needs no
   shared-header change (the rom_provision.c pattern). */
extern void ps3_heartbeat(const char *msg);

/* A whole file into memory (the caller frees it), or NULL. */
static uint8_t *read_whole(const char *path, size_t *size)
{
	FILE *input = fopen(path, "rb");
	uint8_t *data = NULL;
	long length;

	if (!input)
		return NULL;
	if (fseek(input, 0, SEEK_END) == 0 && (length = ftell(input)) > 0 && fseek(input, 0, SEEK_SET) == 0
		&& (data = malloc((size_t)length)) != NULL && fread(data, 1, (size_t)length, input) != (size_t)length)
	{
		free(data);
		data = NULL;
	}
	fclose(input);
	if (data)
		*size = (size_t)length;
	return data;
}

/* Create a directory and its parents (already there is fine; the fopen below
   reports a real failure). */
static void mkdir_p(const char *path)
{
	char tmp[1024];
	size_t len = strlen(path), at;

	if (len == 0 || len >= sizeof(tmp))
		return;
	memcpy(tmp, path, len + 1);
	for (at = 1; at < len; at++)
		if (tmp[at] == '/')
		{
			tmp[at] = 0;
			mkdir(tmp, 0777);
			tmp[at] = '/';
		}
	mkdir(tmp, 0777);
}

/* Write 'size' bytes to dir/name (creating dir), or 0 on failure. */
static int write_file(const char *dir, const char *name, const uint8_t *data, size_t size)
{
	char path[1024];
	FILE *out;

	snprintf(path, sizeof(path), "%s/%s", dir, name);
	out = fopen(path, "wb");
	if (!out)
		return 0;
	if (fwrite(data, 1, size, out) != size)
	{
		fclose(out);
		return 0;
	}
	fclose(out);
	return 1;
}

static uint32_t le16(const uint8_t *at)
{
	return (uint32_t)at[0] | (uint32_t)at[1] << 8;
}

static void put32le(uint8_t *at, uint32_t value)
{
	at[0] = (uint8_t)value;
	at[1] = (uint8_t)(value >> 8);
	at[2] = (uint8_t)(value >> 16);
	at[3] = (uint8_t)(value >> 24);
}

/* ---- the regions ---- */

/* The sprite chips (tools/orunners_rom.py SPRITE_CHIPS): four 16-bit lanes
   of 8-byte groups from each base; every 32-bit word of the image is big
   endian (the image starts as all 0xFF, as the chips leave it). */
static const char *const sprite_chips[2][4] = {
	{ "mpr-15540.ic14", "mpr-15542.ic15", "mpr-15544.ic10", "mpr-15546.ic38" },
	{ "mpr-15541.ic22", "mpr-15543.ic23", "mpr-15545.ic18", "mpr-15547.ic41" },
};
static const uint32_t sprite_bases[2] = { 0x000000u, 0x800000u };

static uint8_t *sprites_build_region(const char *rom_dir)
{
	uint8_t *region = malloc(SPRITES_REGION_SIZE);
	size_t base, lane;

	if (!region)
		return NULL;
	memset(region, 0xFF, SPRITES_REGION_SIZE);
	for (base = 0; base < 2; base++)
		for (lane = 0; lane < 4; lane++)
		{
			char path[1024];
			uint8_t *chip = NULL;
			size_t size = 0, word;

			snprintf(path, sizeof(path), "%s/%s", rom_dir, sprite_chips[base][lane]);
			chip = read_whole(path, &size);
			if (!chip || size != 0x200000u)
			{
				free(chip);
				free(region);
				return NULL;
			}
			for (word = 0; word < size / 2; word++)
			{
				region[sprite_bases[base] + word * 8 + lane * 2] = chip[word * 2];
				region[sprite_bases[base] + word * 8 + lane * 2 + 1] = chip[word * 2 + 1];
			}
			free(chip);
		}
	return region;
}

/* interleave32 (tools/orunners_rom.py): every 32-bit word takes a 16-bit
   word of each chip, the first chip's first. */
static void interleave32(const uint8_t *low, const uint8_t *high, uint8_t *out, size_t size)
{
	size_t word;

	for (word = 0; word < size / 2; word++)
	{
		out[word * 4] = low[word * 2];
		out[word * 4 + 1] = low[word * 2 + 1];
		out[word * 4 + 2] = high[word * 2];
		out[word * 4 + 3] = high[word * 2 + 1];
	}
}

/* The program region (2 MB): interleave32(epr-15620, epr-15621) (256 KB) x4
   over 0x000000-0x0FFFFF, then interleave32(mpr-15538, mpr-15539) (1 MB) at
   0x100000. */
static uint8_t *program_build_region(const char *rom_dir)
{
	uint8_t *region = malloc(SPRITES_PROGRAM_SIZE);
	char path[1024];
	uint8_t *low = NULL, *high = NULL;
	size_t size_low = 0, size_high = 0;
	int repeat;

	if (!region)
		return NULL;
	snprintf(path, sizeof(path), "%s/epr-15620.ic37", rom_dir);
	low = read_whole(path, &size_low);
	snprintf(path, sizeof(path), "%s/epr-15621.ic40", rom_dir);
	high = read_whole(path, &size_high);
	if (!low || !high || size_low != 0x20000u || size_high != 0x20000u)
	{
		free(region);
		free(low);
		free(high);
		return NULL;
	}
	{
		uint8_t *code = malloc(0x40000u);

		if (!code)
		{
			free(region);
			free(low);
			free(high);
			return NULL;
		}
		interleave32(low, high, code, 0x20000u);
		for (repeat = 0; repeat < 4; repeat++)
			memcpy(region + (size_t)repeat * 0x40000u, code, 0x40000u);
		free(code);
	}
	free(low);
	free(high);
	low = high = NULL;
	snprintf(path, sizeof(path), "%s/mpr-15538.ic36", rom_dir);
	low = read_whole(path, &size_low);
	snprintf(path, sizeof(path), "%s/mpr-15539.ic39", rom_dir);
	high = read_whole(path, &size_high);
	if (!low || !high || size_low != 0x80000u || size_high != 0x80000u)
	{
		free(region);
		free(low);
		free(high);
		return NULL;
	}
	interleave32(low, high, region + 0x100000u, 0x80000u);
	free(low);
	free(high);
	return region;
}

/* A piece record (12 little-endian bytes: the size, the address's low 16
   bits, then the height and width words) as the frame it names
   (tools/core/asset_formats.py sprite_records). */
static void decode_record(const uint8_t *record, uint32_t bits, uint32_t *width, uint32_t *height,
	uint32_t *word, uint32_t *words)
{
	const uint32_t size = le16(record), address = le16(record + 2);
	const uint32_t height_word = le16(record + 6), width_word = le16(record + 10);
	const uint32_t bank = ((width_word & 0x2000u) >> 13) | ((width_word & 0x8000u) >> 14);
	const uint32_t per_row = size & 0xFFu;

	*height = size >> 8;
	*width = per_row * (32u / bits);
	*word = (bank << 20) | ((height_word & 0xF000u) << 4) | address;
	*words = per_row * (*height);
}

/* ---- the sheets ---- */

#define SHEET_WIDTH 1024u	/* pixels a row of a sheet runs to before it wraps */
#define SHEET_GAP 2u		/* see-through pixels between frames */
#define SHEET_SLOTS 8u		/* palettes a 4-bit sheet holds (1 for 8-bit) */

typedef struct
{
	uint32_t record, sheet, slot, bits, x, y, width, height, word, palette, flags;
} sprite_frame;

typedef struct
{
	char name[SPRITES_ROW_NAME_SIZE];
	uint32_t first, count;
} sprite_row;

typedef struct
{
	char name[SPRITES_NAME_SIZE];
	uint32_t bits, frame_count, row_count, palette_count;
	uint32_t palettes[8];
} sprite_sheet;

/* A row of records under construction (one table row's records in one part). */
typedef struct
{
	const char *name;
	uint32_t first, count;
} row_run;

/* A part of a sheet (extract_assets.py sheet_parts): one kind of pieces
   (4 or 8 bits a pen) and at most SHEET_SLOTS palettes for the 4-bit ones
   (1 for 8-bit); the first part keeps the sheet's path, the rest take
   _2, _3, ... */
typedef struct
{
	row_run *rows;
	size_t row_count, row_room;
	uint32_t bits;
	uint32_t slots[8];
	size_t slot_count;
} sheet_part;

static int slot_has(const sheet_part *part, uint32_t palette)
{
	size_t slot;

	for (slot = 0; slot < part->slot_count; slot++)
		if (part->slots[slot] == palette)
			return 1;
	return 0;
}

/* The frames of every part of every sheet, with their sheets and rows, from
   the program region's records + sprites_table.h. The frames are in sheet
   order (the host's sheets.txt order, parts included); the sheets and rows
   in the same order. Returns 1 on success. */
static int sprites_build_frames(const uint8_t *program, sprite_frame **frames_out, size_t *frame_count_out,
	sprite_sheet **sheets_out, size_t *sheet_count_out, sprite_row **rows_out, size_t *row_count_out)
{
	sprite_frame *frames = NULL;
	size_t frame_count = 0, frame_room = 0;
	sprite_sheet *sheets = NULL;
	size_t sheet_count = 0, sheet_room = 0;
	sprite_row *rows = NULL;
	size_t row_count = 0, row_room = 0;
	size_t sheet;
	int ok = 1;

	for (sheet = 0; sheet < SPRITE_SHEET_COUNT && ok; sheet++)
	{
		sheet_part *parts = NULL;
		size_t part_count = 0, part_room = 0;
		sheet_part current;
		const char *run_name = NULL;
		uint32_t run_first = 0, run_count = 0;
		size_t row;

		memset(&current, 0, sizeof(current));
		for (row = 0; row < sprite_sheets[sheet].row_count && ok; row++)
		{
			const sprite_sheet_row *table_row = &sprite_sheets[sheet].rows[row];
			uint32_t record;

			for (record = table_row->first; record < table_row->first + table_row->count && ok; record++)
			{
				const uint32_t bits = sprite_bits[record];
				const uint32_t palette = sprite_palette_offsets[record];
				const uint32_t most = bits == 4 ? SHEET_SLOTS : 1;
				const int fits = (current.bits == 0 || current.bits == bits)
					&& (slot_has(&current, palette) || current.slot_count < most);

				if (!fits)
				{
					/* the row so far goes to the current part, the part
					   closes, and this record starts a new one */
					if (run_count > 0)
					{
						row_run *grown;

						if (current.row_count == current.row_room)
						{
							current.row_room = current.row_room ? current.row_room * 2 : 8;
							grown = realloc(current.rows, current.row_room * sizeof(*grown));
							if (!grown)
							{
								ok = 0;
								break;
							}
							current.rows = grown;
						}
						current.rows[current.row_count].name = run_name;
						current.rows[current.row_count].first = run_first;
						current.rows[current.row_count].count = run_count;
						current.row_count++;
						run_count = 0;
					}
					if (current.row_count > 0)
					{
						sheet_part *grown;

						if (part_count == part_room)
						{
							part_room = part_room ? part_room * 2 : 4;
							grown = realloc(parts, part_room * sizeof(*grown));
							if (!grown)
							{
								ok = 0;
								break;
							}
							parts = grown;
						}
						parts[part_count++] = current;
					}
					else
						free(current.rows);
					memset(&current, 0, sizeof(current));
				}
				current.bits = bits;
				if (!slot_has(&current, palette))
					current.slots[current.slot_count++] = palette;
				if (run_count == 0)
				{
					run_name = table_row->name;
					run_first = record;
				}
				run_count++;
			}
			if (!ok)
				break;
			/* a row never spans table rows */
			if (run_count > 0)
			{
				row_run *grown;

				if (current.row_count == current.row_room)
				{
					current.row_room = current.row_room ? current.row_room * 2 : 8;
					grown = realloc(current.rows, current.row_room * sizeof(*grown));
					if (!grown)
					{
						ok = 0;
						break;
					}
					current.rows = grown;
				}
				current.rows[current.row_count].name = run_name;
				current.rows[current.row_count].first = run_first;
				current.rows[current.row_count].count = run_count;
				current.row_count++;
				run_count = 0;
			}
		}
		if (ok)
		{
			if (current.row_count > 0)
			{
				sheet_part *grown;

				if (part_count == part_room)
				{
					part_room = part_room ? part_room * 2 : 4;
					grown = realloc(parts, part_room * sizeof(*grown));
					if (!grown)
						ok = 0;
					else
						parts = grown;
				}
				if (ok)
					parts[part_count++] = current;
				else
					free(current.rows);
			}
			else
				free(current.rows);
			memset(&current, 0, sizeof(current));
		}
		/* each part is a sheet: lay its rows out (sheet_layout) and emit
		   its frames, rows and palette list */
		if (ok)
		{
			size_t part;

			for (part = 0; part < part_count && ok; part++)
			{
				sprite_sheet *out_sheet;
				uint32_t y = 0;
				size_t at;

				if (sheet_count == sheet_room)
				{
					sprite_sheet *grown;

					sheet_room = sheet_room ? sheet_room * 2 : 16;
					grown = realloc(sheets, sheet_room * sizeof(*grown));
					if (!grown)
					{
						ok = 0;
						break;
					}
					sheets = grown;
				}
				out_sheet = &sheets[sheet_count];
				memset(out_sheet, 0, sizeof(*out_sheet));
				if (part == 0)
					snprintf(out_sheet->name, sizeof(out_sheet->name), "%s", sprite_sheets[sheet].name);
				else
					snprintf(out_sheet->name, sizeof(out_sheet->name), "%s_%zu",
						sprite_sheets[sheet].name, part + 1);
				out_sheet->bits = parts[part].bits;
				out_sheet->palette_count = (uint32_t)parts[part].slot_count;
				for (at = 0; at < parts[part].slot_count; at++)
					out_sheet->palettes[at] = parts[part].slots[at];
				for (at = 0; at < parts[part].row_count && ok; at++)
				{
					sprite_row *out_row;
					uint32_t x = 0, line_height = 0;
					size_t member;

					if (row_count == row_room)
					{
						sprite_row *grown;

						row_room = row_room ? row_room * 2 : 64;
						grown = realloc(rows, row_room * sizeof(*grown));
						if (!grown)
						{
							ok = 0;
							break;
						}
						rows = grown;
					}
					out_row = &rows[row_count];
					memset(out_row, 0, sizeof(*out_row));
					snprintf(out_row->name, sizeof(out_row->name), "%s", parts[part].rows[at].name);
					out_row->first = out_sheet->frame_count;
					out_row->count = parts[part].rows[at].count;
					row_count++;
					out_sheet->row_count++;
					/* the row's frames, in record order; sheet_layout:
					   frames left to right SHEET_GAP apart, wrapping at
					   SHEET_WIDTH, the rows top to bottom */
					for (member = 0; member < parts[part].rows[at].count && ok; member++)
					{
						const uint32_t record = parts[part].rows[at].first + (uint32_t)member;
						uint32_t frame_width, frame_height, frame_word, frame_words;
						uint32_t slot;

						decode_record(program + SPRITES_RECORD_OFFSET + (size_t)record * SPRITES_RECORD_BYTES,
							sprite_bits[record], &frame_width, &frame_height, &frame_word, &frame_words);
						(void)frame_words;
						if (x != 0 && x + frame_width > SHEET_WIDTH)
						{
							y += line_height + SHEET_GAP;
							x = 0;
							line_height = 0;
						}
						if (frame_count == frame_room)
						{
							sprite_frame *grown;

							frame_room = frame_room ? frame_room * 2 : 1024;
							grown = realloc(frames, frame_room * sizeof(*grown));
							if (!grown)
							{
								ok = 0;
								break;
							}
							frames = grown;
						}
						{
							sprite_frame *frame = &frames[frame_count++];

							frame->record = record;
							frame->sheet = (uint32_t)sheet_count;
							for (slot = 0; slot < parts[part].slot_count; slot++)
								if (parts[part].slots[slot] == sprite_palette_offsets[record])
									break;
							frame->slot = slot;
							frame->bits = sprite_bits[record];
							frame->x = x;
							frame->y = y;
							frame->width = frame_width;
							frame->height = frame_height;
							frame->word = frame_word;
							frame->palette = sprite_palette_offsets[record];
							frame->flags = (sprite_opaque[record] ? 1u : 0u)
								| ((uint32_t)sprite_palette_sources[record] << 8);
						}
						x += frame_width + SHEET_GAP;
						if (frame_height > line_height)
							line_height = frame_height;
						out_sheet->frame_count++;
					}
					/* the next row starts below this one */
					y += line_height + SHEET_GAP;
				}
				sheet_count++;
			}
		}
		{
			size_t part;

			for (part = 0; part < part_count; part++)
				free(parts[part].rows);
			free(parts);
		}
		free(current.rows);
	}
	if (!ok)
	{
		free(frames);
		free(sheets);
		free(rows);
		return 0;
	}
	*frames_out = frames;
	*frame_count_out = frame_count;
	*sheets_out = sheets;
	*sheet_count_out = sheet_count;
	*rows_out = rows;
	*row_count_out = row_count;
	return 1;
}

/* ---- the unused strips ---- */

typedef struct
{
	uint32_t end;
	const char *sheet;
} strip_end;

static int by_end(const void *first, const void *second)
{
	const strip_end *one = first, *other = second;

	if (one->end != other->end)
		return one->end < other->end ? -1 : 1;
	return strcmp(one->sheet, other->sheet);
}

static int sheet_named(sprite_sheet *sheets, size_t sheet_count, const char *name)
{
	size_t sheet;

	for (sheet = 0; sheet < sheet_count; sheet++)
		if (strcmp(sheets[sheet].name, name) == 0)
			return 1;
	return 0;
}

/* The graphics no piece covers and that are not empty (0xFF): sheets of
   8-pixel-wide 4-bit strips in unused/, named after the sheet whose
   graphics end before them (extract_assets.py extract_sprites' tail).
   Appends the strips' sheets, rows and frames; the rooms start at the
   counts (realloc grows them). Returns 1 on success. */
static int sprites_add_strips(const uint8_t *region, sprite_frame **frames_io, size_t *frame_count_io,
	size_t *frame_room_io, sprite_sheet **sheets_io, size_t *sheet_count_io, size_t *sheet_room_io,
	sprite_row **rows_io, size_t *row_count_io, size_t *row_room_io)
{
	sprite_frame *frames = *frames_io;
	size_t frame_count = *frame_count_io, frame_room = *frame_room_io;
	sprite_sheet *sheets = *sheets_io;
	size_t sheet_count = *sheet_count_io, sheet_room = *sheet_room_io;
	sprite_row *rows = *rows_io;
	size_t row_count = *row_count_io, row_room = *row_room_io;
	uint8_t *covered = calloc(SPRITES_REGION_WORDS, 1);
	strip_end *ends = NULL;
	size_t end_count = 0, word = 0;
	int ok = 1;

	if (!covered)
		return 0;
	ends = malloc((frame_count ? frame_count : 1) * sizeof(*ends));
	if (!ends)
	{
		free(covered);
		return 0;
	}
	for (size_t index = 0; index < frame_count; index++)
	{
		const sprite_frame *frame = &frames[index];
		const uint32_t words = frame->width / (32u / frame->bits) * frame->height;
		uint32_t at;

		for (at = 0; at < words; at++)
			covered[frame->word + at] = 1;
		ends[end_count].end = frame->word + words;
		ends[end_count].sheet = sheets[frame->sheet].name;
		end_count++;
	}
	qsort(ends, end_count, sizeof(*ends), by_end);
	while (word < SPRITES_REGION_WORDS && ok)
	{
		if (covered[word]
			|| (region[(size_t)word * 4] == 0xFF && region[(size_t)word * 4 + 1] == 0xFF
				&& region[(size_t)word * 4 + 2] == 0xFF && region[(size_t)word * 4 + 3] == 0xFF))
		{
			word++;
			continue;
		}
		{
			const uint32_t start = (uint32_t)word;
			const char *before = NULL;
			char name[SPRITES_NAME_SIZE];
			int zeros = 1;
			uint32_t at_word;

			while (word < SPRITES_REGION_WORDS && !covered[word]
				&& !(region[(size_t)word * 4] == 0xFF && region[(size_t)word * 4 + 1] == 0xFF
					&& region[(size_t)word * 4 + 2] == 0xFF && region[(size_t)word * 4 + 3] == 0xFF))
				word++;
			for (at_word = start; at_word < (uint32_t)word; at_word++)
				if (region[(size_t)at_word * 4] != 0 || region[(size_t)at_word * 4 + 1] != 0
					|| region[(size_t)at_word * 4 + 2] != 0 || region[(size_t)at_word * 4 + 3] != 0)
				{
					zeros = 0;
					break;
				}
			for (size_t index = 0; index < end_count; index++)
				if (ends[index].end <= start)
					before = ends[index].sheet;
			if (before)
			{
				/* 44 bytes hold the longest sheet name (43); the whole
				   strip name then fits in 64 ("unused/after_" + it +
				   "_zeros"). */
				char plain[44];
				size_t at_char, to = 0;

				for (at_char = 0; before[at_char] && to + 1 < sizeof(plain); at_char++)
					plain[to++] = before[at_char] == '/' ? '_' : before[at_char];
				plain[to] = 0;
				snprintf(name, sizeof(name), "unused/after_%s%s", plain, zeros ? "_zeros" : "");
			}
			else
				snprintf(name, sizeof(name), "unused/after_start%s", zeros ? "_zeros" : "");
			while (sheet_named(sheets, sheet_count, name))
				strncat(name, "_more", sizeof(name) - strlen(name) - 1);
			if (sheet_count == sheet_room)
			{
				sprite_sheet *grown;

				sheet_room = sheet_room ? sheet_room * 2 : 16;
				grown = realloc(sheets, sheet_room * sizeof(*grown));
				if (!grown)
				{
					ok = 0;
					break;
				}
				sheets = grown;
			}
			{
				sprite_sheet *out_sheet = &sheets[sheet_count];

				memset(out_sheet, 0, sizeof(*out_sheet));
				snprintf(out_sheet->name, sizeof(out_sheet->name), "%s", name);
				out_sheet->bits = 4;
				out_sheet->frame_count = 1;
				out_sheet->row_count = 1;
				out_sheet->palette_count = 1;
				out_sheet->palettes[0] = 0;
			}
			if (row_count == row_room)
			{
				sprite_row *grown;

				row_room = row_room ? row_room * 2 : 64;
				grown = realloc(rows, row_room * sizeof(*grown));
				if (!grown)
				{
					ok = 0;
					break;
				}
				rows = grown;
			}
			memset(&rows[row_count], 0, sizeof(rows[row_count]));
			snprintf(rows[row_count].name, sizeof(rows[row_count].name), "strip");
			rows[row_count].first = 0;
			rows[row_count].count = 1;
			row_count++;
			if (frame_count == frame_room)
			{
				sprite_frame *grown;

				frame_room = frame_room ? frame_room * 2 : 1024;
				grown = realloc(frames, frame_room * sizeof(*grown));
				if (!grown)
				{
					ok = 0;
					break;
				}
				frames = grown;
			}
			{
				sprite_frame *frame = &frames[frame_count++];

				frame->record = SPRITES_NO_RECORD;
				frame->sheet = (uint32_t)sheet_count;
				frame->slot = 0;
				frame->bits = 4;
				frame->x = 0;
				frame->y = 0;
				frame->width = 8;
				frame->height = (uint32_t)word - start;
				frame->word = start;
				frame->palette = 0;
				frame->flags = 0;
			}
			sheet_count++;
		}
	}
	free(covered);
	free(ends);
	if (!ok)
		return 0;
	*frames_io = frames;
	*frame_count_io = frame_count;
	*frame_room_io = frame_room;
	*sheets_io = sheets;
	*sheet_count_io = sheet_count;
	*sheet_room_io = sheet_room;
	*rows_io = rows;
	*row_count_io = row_count;
	*row_room_io = row_room;
	return 1;
}

/* ---- sprites.bin ---- */

typedef struct
{
	uint32_t first, count;
} sprite_block;

static int by_word(const void *first, const void *second)
{
	const uint32_t one = ((const sprite_frame *)first)->word;
	const uint32_t other = ((const sprite_frame *)second)->word;

	return one < other ? -1 : one > other;
}

/* sprites.bin: the header + the sheets + the rows + the frames + the raw
   piece records + the words, in block order (each covered word once).
   All multi-byte fields are little-endian (sprites_extract.h). */
static int sprites_write_bin(const char *assets_dir, const uint8_t *program, const uint8_t *region,
	sprite_frame *frames, size_t frame_count, sprite_sheet *sheets, size_t sheet_count,
	sprite_row *rows, size_t row_count)
{
	sprite_frame *sorted = NULL;
	sprite_block *blocks = NULL;
	size_t block_count = 0, block_room = 0, total_words = 0, index;
	uint8_t *file = NULL;
	size_t head_size = 16, size, at;
	char dir[1024];
	int ok = 0;

	/* the blocks: the frames' word ranges, sorted by word and merged where
	   they touch or overlap (assets_read_sprites' blocks, exactly) */
	sorted = malloc((frame_count ? frame_count : 1) * sizeof(*sorted));
	if (!sorted)
		return 0;
	memcpy(sorted, frames, frame_count * sizeof(*sorted));
	qsort(sorted, frame_count, sizeof(*sorted), by_word);
	for (index = 0; index < frame_count; index++)
	{
		const uint32_t words = sorted[index].width / (32u / sorted[index].bits) * sorted[index].height;
		sprite_block *last = block_count ? &blocks[block_count - 1] : NULL;

		if (words == 0)
			continue;
		if (last && sorted[index].word <= last->first + last->count)
		{
			if (sorted[index].word + words > last->first + last->count)
				last->count = sorted[index].word + words - last->first;
			continue;
		}
		if (block_count == block_room)
		{
			sprite_block *grown;

			block_room = block_room ? block_room * 2 : 256;
			grown = realloc(blocks, block_room * sizeof(*grown));
			if (!grown)
				goto done;
			blocks = grown;
		}
		blocks[block_count].first = sorted[index].word;
		blocks[block_count].count = words;
		block_count++;
	}
	for (index = 0; index < block_count; index++)
		total_words += blocks[index].count;
	/* the sizes: the header + the sheets + the rows + the frames + the
	   records + the words */
	for (index = 0; index < sheet_count; index++)
		head_size += SPRITES_NAME_SIZE + 16 + (size_t)sheets[index].palette_count * 4;
	head_size += row_count * (SPRITES_ROW_NAME_SIZE + 8);
	head_size += frame_count * SPRITES_FRAME_BYTES;
	size = head_size + (size_t)SPRITES_RECORD_COUNT * SPRITES_RECORD_BYTES + total_words * 4;
	file = malloc(size ? size : 1);
	if (!file)
		goto done;
	at = 0;
	put32le(file + at, (uint32_t)sheet_count);
	at += 4;
	put32le(file + at, (uint32_t)frame_count);
	at += 4;
	put32le(file + at, SPRITES_RECORD_COUNT);
	at += 4;
	put32le(file + at, (uint32_t)total_words);
	at += 4;
	for (index = 0; index < sheet_count; index++)
	{
		size_t pal;

		memset(file + at, 0, SPRITES_NAME_SIZE);
		memcpy(file + at, sheets[index].name, strlen(sheets[index].name));
		at += SPRITES_NAME_SIZE;
		put32le(file + at, sheets[index].bits);
		at += 4;
		put32le(file + at, sheets[index].frame_count);
		at += 4;
		put32le(file + at, sheets[index].row_count);
		at += 4;
		put32le(file + at, sheets[index].palette_count);
		at += 4;
		for (pal = 0; pal < sheets[index].palette_count; pal++, at += 4)
			put32le(file + at, sheets[index].palettes[pal]);
	}
	for (index = 0; index < row_count; index++)
	{
		memset(file + at, 0, SPRITES_ROW_NAME_SIZE);
		memcpy(file + at, rows[index].name, strlen(rows[index].name));
		at += SPRITES_ROW_NAME_SIZE;
		put32le(file + at, rows[index].first);
		at += 4;
		put32le(file + at, rows[index].count);
		at += 4;
	}
	for (index = 0; index < frame_count; index++)
	{
		put32le(file + at, frames[index].record);
		at += 4;
		put32le(file + at, frames[index].sheet);
		at += 4;
		put32le(file + at, frames[index].slot);
		at += 4;
		put32le(file + at, frames[index].bits);
		at += 4;
		put32le(file + at, frames[index].x);
		at += 4;
		put32le(file + at, frames[index].y);
		at += 4;
		put32le(file + at, frames[index].width);
		at += 4;
		put32le(file + at, frames[index].height);
		at += 4;
		put32le(file + at, frames[index].word);
		at += 4;
		put32le(file + at, frames[index].palette);
		at += 4;
		put32le(file + at, frames[index].flags);
		at += 4;
	}
	memcpy(file + at, program + SPRITES_RECORD_OFFSET,
		(size_t)SPRITES_RECORD_COUNT * SPRITES_RECORD_BYTES);
	at += (size_t)SPRITES_RECORD_COUNT * SPRITES_RECORD_BYTES;
	/* the words, in block order: the region's big-endian word at each
	   covered place, written little-endian */
	for (index = 0; index < block_count; index++)
	{
		uint32_t place;

		for (place = 0; place < blocks[index].count; place++, at += 4)
		{
			const uint8_t *bytes = region + ((size_t)blocks[index].first + place) * 4;
			const uint32_t value = ((uint32_t)bytes[0] << 24) | ((uint32_t)bytes[1] << 16)
				| ((uint32_t)bytes[2] << 8) | (uint32_t)bytes[3];

			put32le(file + at, value);
		}
	}
	if (at != size)
		goto done;
	snprintf(dir, sizeof(dir), "%s/sprites", assets_dir);
	mkdir_p(dir);
	ok = write_file(dir, "sprites.bin", file, size);
done:
	free(sorted);
	free(blocks);
	free(file);
	return ok;
}

int sprites_extract(const char *rom_dir, const char *assets_dir)
{
	uint8_t *region = sprites_build_region(rom_dir);
	uint8_t *program = NULL;
	sprite_frame *frames = NULL;
	size_t frame_count = 0, frame_room = 0;
	sprite_sheet *sheets = NULL;
	size_t sheet_count = 0, sheet_room = 0;
	sprite_row *rows = NULL;
	size_t row_count = 0, row_room = 0;
	int ok = 0;

	if (!region)
	{
		ps3_heartbeat("sprites extract: cannot read the 8 sprite chips");
		return 0;
	}
	program = program_build_region(rom_dir);
	if (!program)
	{
		ps3_heartbeat("sprites extract: cannot read epr-15620 / epr-15621 / mpr-15538 / mpr-15539");
		free(region);
		return 0;
	}
	if (!sprites_build_frames(program, &frames, &frame_count, &sheets, &sheet_count, &rows, &row_count))
	{
		ps3_heartbeat("sprites extract: cannot lay the sheets out");
		free(region);
		free(program);
		return 0;
	}
	/* the strips grow the arrays: the rooms start at the counts */
	frame_room = frame_count;
	sheet_room = sheet_count;
	row_room = row_count;
	if (!sprites_add_strips(region, &frames, &frame_count, &frame_room, &sheets, &sheet_count, &sheet_room,
		&rows, &row_count, &row_room))
	{
		ps3_heartbeat("sprites extract: cannot add the unused strips");
		free(region);
		free(program);
		free(frames);
		free(sheets);
		free(rows);
		return 0;
	}
	ok = sprites_write_bin(assets_dir, program, region, frames, frame_count, sheets, sheet_count, rows, row_count);
	if (!ok)
		ps3_heartbeat("sprites extract: cannot write sprites.bin");
	else
		ps3_heartbeat("sprites extract: sprites.bin written");
	free(region);
	free(program);
	free(frames);
	free(sheets);
	free(rows);
	return ok;
}
