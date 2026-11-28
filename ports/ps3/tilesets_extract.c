/* The Shape B tileset extractor (step 2, piece 2): tilesets_extract.h.
 *
 *    The tile region is interleave16(mpr-15548.ic3, mpr-15549.ic11) (4 MB,
 *    tools/orunners_rom.py build_tiles). The tileset index is
 *    tilesets_table.h (generated from tilesets.txt + tile_palettes.json):
 *    37 tilesets, 47 ranges, 32768 tiles, in PNG order.
 */
#include "tilesets_extract.h"
#include "tilesets_table.h"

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

/* The tile region (ic3 + ic11, interleaved 16-bit: even bytes from ic3,
   odd bytes from ic11) from rom_dir, or NULL. */
static uint8_t *tiles_build_region(const char *rom_dir)
{
	char path[1024];
	uint8_t *region = malloc(TILESETS_REGION_SIZE), *even = NULL, *odd = NULL;
	size_t size_even = 0, size_odd = 0;
	size_t at;

	if (!region)
		return NULL;
	snprintf(path, sizeof(path), "%s/mpr-15548.ic3", rom_dir);
	even = read_whole(path, &size_even);
	snprintf(path, sizeof(path), "%s/mpr-15549.ic11", rom_dir);
	odd = read_whole(path, &size_odd);
	if (!even || !odd || size_even != TILESETS_REGION_SIZE / 2 || size_odd != TILESETS_REGION_SIZE / 2)
	{
		free(region);
		free(even);
		free(odd);
		return NULL;
	}
	for (at = 0; at < TILESETS_REGION_SIZE / 2; at++)
	{
		region[at * 2] = even[at];
		region[at * 2 + 1] = odd[at];
	}
	free(even);
	free(odd);
	return region;
}

/* tiles.bin's header size: 8 + per tileset (64 + 4 + 8 per range). */
static size_t tiles_header_size(void)
{
	size_t size = 8, set;

	for (set = 0; set < TILESET_COUNT; set++)
		size += TILESETS_NAME_SIZE + 4 + (size_t)tileset_entries[set].range_count * 8;
	return size;
}

static void put32le(uint8_t *at, uint32_t value)
{
	at[0] = (uint8_t)value;
	at[1] = (uint8_t)(value >> 8);
	at[2] = (uint8_t)(value >> 16);
	at[3] = (uint8_t)(value >> 24);
}

/* tiles.bin: the header (the tileset index, from tilesets_table.h) + the
   raw 128-byte tiles in PNG order + the palette offsets in the same order.
   All multi-byte fields are little-endian (tilesets_extract.h). */
static int tiles_write_bin(const char *assets_dir, const uint8_t *region)
{
	char dir[1024];
	size_t head_size = tiles_header_size();
	size_t size = head_size + (size_t)TILESET_TILE_COUNT * TILESETS_TILE_BYTES
		+ (size_t)TILESET_TILE_COUNT * 4;
	uint8_t *file = malloc(size ? size : 1);
	uint8_t *at, *tiles, *palettes;
	size_t set;
	int ok;

	if (!file)
		return 0;
	at = file;
	put32le(at, TILESET_COUNT);
	at += 4;
	put32le(at, TILESET_TILE_COUNT);
	at += 4;
	for (set = 0; set < TILESET_COUNT; set++, at += TILESETS_NAME_SIZE + 4)
	{
		size_t range;

		memset(at, 0, TILESETS_NAME_SIZE);
		memcpy(at, tileset_entries[set].name, strlen(tileset_entries[set].name));
		put32le(at + TILESETS_NAME_SIZE, tileset_entries[set].range_count);
		for (range = 0; range < tileset_entries[set].range_count; range++)
		{
			put32le(at + TILESETS_NAME_SIZE + 4 + range * 8, tileset_entries[set].ranges[range].first);
			put32le(at + TILESETS_NAME_SIZE + 4 + range * 8 + 4, tileset_entries[set].ranges[range].last);
		}
		at += (size_t)tileset_entries[set].range_count * 8;
	}
	tiles = at;
	palettes = tiles + (size_t)TILESET_TILE_COUNT * TILESETS_TILE_BYTES;
	{
		size_t slot = 0;

		for (set = 0; set < TILESET_COUNT; set++)
		{
			size_t range;

			for (range = 0; range < tileset_entries[set].range_count; range++)
			{
				uint32_t tile;

				for (tile = tileset_entries[set].ranges[range].first;
					tile <= tileset_entries[set].ranges[range].last; tile++, slot++)
				{
					memcpy(tiles + slot * TILESETS_TILE_BYTES,
						region + (size_t)tile * TILESETS_TILE_BYTES, TILESETS_TILE_BYTES);
					put32le(palettes + slot * 4, tile_palette_offsets[tile]);
				}
			}
		}
	}
	snprintf(dir, sizeof(dir), "%s/tilesets", assets_dir);
	mkdir_p(dir);
	ok = write_file(dir, "tiles.bin", file, size);
	free(file);
	return ok;
}

int tilesets_extract(const char *rom_dir, const char *assets_dir)
{
	uint8_t *region = tiles_build_region(rom_dir);
	int ok = 0;

	if (!region)
	{
		ps3_heartbeat("tilesets extract: cannot read mpr-15548.ic3 / mpr-15549.ic11");
		return 0;
	}
	ok = tiles_write_bin(assets_dir, region);
	if (!ok)
		ps3_heartbeat("tilesets extract: cannot write tiles.bin");
	else
		ps3_heartbeat("tilesets extract: tiles.bin written");
	free(region);
	return ok;
}
