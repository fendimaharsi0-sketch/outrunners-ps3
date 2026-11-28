/* The Shape B sound-data extractor (step 2, piece 5): sound_extract.h.
 *
 *    The sound region is epr-15550.ic31 as-is (512 KB,
 *    tools/orunners_rom.py build_sound). The pieces + the units + the
 *    names are sound_table.h (generated from sound_symbols.txt +
 *    sound_formats.json's pieces): 396 data pieces (the code is left
 *    out), their raw bytes sliced straight from the region, their units
 *    from the table's blob.
 */
#include "sound_extract.h"
#include "sound_table.h"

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

static void put32le(uint8_t *at, uint32_t value)
{
	at[0] = (uint8_t)value;
	at[1] = (uint8_t)(value >> 8);
	at[2] = (uint8_t)(value >> 16);
	at[3] = (uint8_t)(value >> 24);
}

/* The sound region (512 KB) from rom_dir, or NULL. */
static uint8_t *sound_build_region(const char *rom_dir)
{
	char path[1024];
	uint8_t *region = NULL;
	size_t size = 0;

	snprintf(path, sizeof(path), "%s/epr-15550.ic31", rom_dir);
	region = read_whole(path, &size);
	if (!region || size != SOUND_REGION_SIZE)
	{
		free(region);
		return NULL;
	}
	return region;
}

/* names.bin: the header (the names count) + per name {char name[64],
   uint32 address}, in the table's order (sorted by name). All
   multi-byte fields are little-endian (sound_extract.h). */
static int sound_write_names(const char *assets_dir)
{
	const size_t size = 4 + (size_t)SOUND_NAME_COUNT * (SOUND_NAME_SIZE + 4);
	uint8_t *file = malloc(size ? size : 1);
	uint8_t *at;
	size_t index;
	char dir[1024];
	int ok;

	if (!file)
		return 0;
	at = file;
	put32le(at, SOUND_NAME_COUNT);
	at += 4;
	for (index = 0; index < SOUND_NAME_COUNT; index++, at += SOUND_NAME_SIZE + 4)
	{
		memset(at, 0, SOUND_NAME_SIZE);
		memcpy(at, sound_names[index].name, strlen(sound_names[index].name));
		put32le(at + SOUND_NAME_SIZE, sound_names[index].address);
	}
	snprintf(dir, sizeof(dir), "%s/sound/data", assets_dir);
	mkdir_p(dir);
	ok = write_file(dir, "names.bin", file, size);
	free(file);
	return ok;
}

/* sound.bin: the header (the pieces count, the data bytes) + per piece
   {char name[64], uint32 address, uint32 size, uint32 units_off} + the
   raw piece bytes, in piece order + the units blob (each piece's units,
   in piece order). All multi-byte fields are little-endian
   (sound_extract.h). */
static int sound_write_bin(const char *assets_dir, const uint8_t *region)
{
	const size_t head_size = 8 + (size_t)SOUND_PIECE_COUNT * (SOUND_PIECE_NAME_SIZE + 12);
	const size_t size = head_size + (size_t)SOUND_DATA_BYTES + (size_t)SOUND_UNITS_SIZE;
	uint8_t *file = malloc(size ? size : 1);
	uint8_t *at, *data, *units;
	size_t index;
	char dir[1024];
	int ok;

	if (!file)
		return 0;
	at = file;
	put32le(at, SOUND_PIECE_COUNT);
	at += 4;
	put32le(at, SOUND_DATA_BYTES);
	at += 4;
	for (index = 0; index < SOUND_PIECE_COUNT; index++, at += SOUND_PIECE_NAME_SIZE + 12)
	{
		memset(at, 0, SOUND_PIECE_NAME_SIZE);
		memcpy(at, sound_pieces[index].name, strlen(sound_pieces[index].name));
		put32le(at + SOUND_PIECE_NAME_SIZE, sound_pieces[index].address);
		put32le(at + SOUND_PIECE_NAME_SIZE + 4, sound_pieces[index].size);
		put32le(at + SOUND_PIECE_NAME_SIZE + 8, sound_pieces[index].units_off);
	}
	data = at;
	units = data + (size_t)SOUND_DATA_BYTES;
	for (index = 0; index < SOUND_PIECE_COUNT; index++)
	{
		memcpy(data, region + sound_pieces[index].address, sound_pieces[index].size);
		data += sound_pieces[index].size;
		if (sound_pieces[index].units_off != SOUND_NO_UNITS)
			memcpy(units, (const uint8_t *)sound_units_blob + sound_pieces[index].units_off,
				sound_pieces[index].size);
		units += sound_pieces[index].units_off != SOUND_NO_UNITS ? sound_pieces[index].size : 0;
	}
	if ((size_t)(data - file) != head_size + (size_t)SOUND_DATA_BYTES
		|| (size_t)(units - file) != size)
	{
		free(file);
		return 0;
	}
	snprintf(dir, sizeof(dir), "%s/sound/data", assets_dir);
	mkdir_p(dir);
	ok = write_file(dir, "sound.bin", file, size);
	free(file);
	return ok;
}

int sound_extract(const char *rom_dir, const char *assets_dir)
{
	uint8_t *region = sound_build_region(rom_dir);
	int ok = 0;

	if (!region)
	{
		ps3_heartbeat("sound extract: cannot read epr-15550.ic31");
		return 0;
	}
	/* names.bin first, sound.bin (the marker) last. */
	if (!sound_write_names(assets_dir))
	{
		ps3_heartbeat("sound extract: cannot write names.bin");
		free(region);
		return 0;
	}
	ps3_heartbeat("sound extract: names.bin written");
	ok = sound_write_bin(assets_dir, region);
	if (!ok)
		ps3_heartbeat("sound extract: cannot write sound.bin");
	else
		ps3_heartbeat("sound extract: sound.bin written");
	free(region);
	return ok;
}
