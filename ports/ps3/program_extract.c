/* The Shape B program-data extractor (step 2, piece 4): program_extract.h.
 *
 *    The program region is interleave32 (2 MB, tools/orunners_rom.py
 *    build_program): interleave32(epr-15620, epr-15621) (256 KB) x4 over
 *    0x000000-0x0FFFFF, then interleave32(mpr-15538, mpr-15539) (1 MB) at
 *    0x100000. The pieces + the units + the names are program_table.h
 *    (generated from symbols.txt + src/ram.h + the host's text files):
 *    849 data pieces (the code is left out), their raw bytes sliced
 *    straight from the region, their units from the table's blob.
 */
#include "program_extract.h"
#include "program_table.h"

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

/* The program region (2 MB) from rom_dir, or NULL. */
static uint8_t *program_build_region(const char *rom_dir)
{
	uint8_t *region = malloc(PROGRAM_REGION_SIZE);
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

/* names.bin: the header (the names count) + per name {char name[64],
   uint32 address}, in the table's order (sorted by name). All
   multi-byte fields are little-endian (program_extract.h). */
static int program_write_names(const char *assets_dir)
{
	const size_t size = 4 + (size_t)PROGRAM_NAME_COUNT * (PROGRAM_NAME_SIZE + 4);
	uint8_t *file = malloc(size ? size : 1);
	uint8_t *at;
	size_t index;
	char dir[1024];
	int ok;

	if (!file)
		return 0;
	at = file;
	put32le(at, PROGRAM_NAME_COUNT);
	at += 4;
	for (index = 0; index < PROGRAM_NAME_COUNT; index++, at += PROGRAM_NAME_SIZE + 4)
	{
		memset(at, 0, PROGRAM_NAME_SIZE);
		memcpy(at, program_names[index].name, strlen(program_names[index].name));
		put32le(at + PROGRAM_NAME_SIZE, program_names[index].address);
	}
	snprintf(dir, sizeof(dir), "%s/data", assets_dir);
	mkdir_p(dir);
	ok = write_file(dir, "names.bin", file, size);
	free(file);
	return ok;
}

/* program.bin: the header (the pieces count, the data bytes) + per piece
   {char name[64], uint32 address, uint32 size, uint32 units_off} + the
   raw piece bytes, in piece order + the units blob (each piece's units,
   in piece order). All multi-byte fields are little-endian
   (program_extract.h). */
static int program_write_bin(const char *assets_dir, const uint8_t *region)
{
	const size_t head_size = 8 + (size_t)PROGRAM_PIECE_COUNT * (PROGRAM_PIECE_NAME_SIZE + 12);
	const size_t size = head_size + (size_t)PROGRAM_DATA_BYTES + (size_t)PROGRAM_UNITS_SIZE;
	uint8_t *file = malloc(size ? size : 1);
	uint8_t *at, *data, *units;
	size_t index;
	char dir[1024];
	int ok;

	if (!file)
		return 0;
	at = file;
	put32le(at, PROGRAM_PIECE_COUNT);
	at += 4;
	put32le(at, PROGRAM_DATA_BYTES);
	at += 4;
	for (index = 0; index < PROGRAM_PIECE_COUNT; index++, at += PROGRAM_PIECE_NAME_SIZE + 12)
	{
		memset(at, 0, PROGRAM_PIECE_NAME_SIZE);
		memcpy(at, program_pieces[index].name, strlen(program_pieces[index].name));
		put32le(at + PROGRAM_PIECE_NAME_SIZE, program_pieces[index].address);
		put32le(at + PROGRAM_PIECE_NAME_SIZE + 4, program_pieces[index].size);
		put32le(at + PROGRAM_PIECE_NAME_SIZE + 8, program_pieces[index].units_off);
	}
	data = at;
	units = data + (size_t)PROGRAM_DATA_BYTES;
	for (index = 0; index < PROGRAM_PIECE_COUNT; index++)
	{
		memcpy(data, region + program_pieces[index].address, program_pieces[index].size);
		data += program_pieces[index].size;
		if (program_pieces[index].units_off != PROGRAM_NO_UNITS)
			memcpy(units, (const uint8_t *)program_units_blob + program_pieces[index].units_off,
				program_pieces[index].size);
		units += program_pieces[index].units_off != PROGRAM_NO_UNITS ? program_pieces[index].size : 0;
	}
	if ((size_t)(data - file) != head_size + (size_t)PROGRAM_DATA_BYTES
		|| (size_t)(units - file) != size)
	{
		free(file);
		return 0;
	}
	snprintf(dir, sizeof(dir), "%s/data", assets_dir);
	mkdir_p(dir);
	ok = write_file(dir, "program.bin", file, size);
	free(file);
	return ok;
}

int program_extract(const char *rom_dir, const char *assets_dir)
{
	uint8_t *region = program_build_region(rom_dir);
	int ok = 0;

	if (!region)
	{
		ps3_heartbeat("program extract: cannot read epr-15620 / epr-15621 / mpr-15538 / mpr-15539");
		return 0;
	}
	/* names.bin first, program.bin (the marker) last. */
	if (!program_write_names(assets_dir))
	{
		ps3_heartbeat("program extract: cannot write names.bin");
		free(region);
		return 0;
	}
	ps3_heartbeat("program extract: names.bin written");
	ok = program_write_bin(assets_dir, region);
	if (!ok)
		ps3_heartbeat("program extract: cannot write program.bin");
	else
		ps3_heartbeat("program extract: program.bin written");
	free(region);
	return ok;
}
