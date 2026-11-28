/* The Shape B PCM extractor (step 2, piece 1): pcm_extract.h.
 *
 *    The pcm region is mpr-15551.ic1 + mpr-15552.ic2 concatenated (4 MB,
 *    tools/orunners_rom.py build_pcm). The sample list is pcm_samples_table.h
 *    (generated from pcm_samples.txt): 241 places, 219 unique samples.
 */
#include "pcm_extract.h"
#include "pcm_samples_table.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <sys/stat.h>

/* Defined in main.c (non-static); declared here so this module needs no
   shared-header change (the rom_provision.c pattern). */
extern void ps3_heartbeat(const char *msg);

/* A unique sample: its first place in the region, its length, and where its
   bytes sit in the deduped blob. */
typedef struct
{
	const char *name;
	uint32_t offset;
	uint32_t length;
	uint32_t blob;
} pcm_unique;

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

/* The pcm region (ic1 + ic2) from rom_dir, or NULL. */
static uint8_t *pcm_build_region(const char *rom_dir)
{
	char path[1024];
	uint8_t *region = malloc(PCM_REGION_SIZE), *ic1 = NULL, *ic2 = NULL;
	size_t size1 = 0, size2 = 0;

	if (!region)
		return NULL;
	snprintf(path, sizeof(path), "%s/mpr-15551.ic1", rom_dir);
	ic1 = read_whole(path, &size1);
	snprintf(path, sizeof(path), "%s/mpr-15552.ic2", rom_dir);
	ic2 = read_whole(path, &size2);
	if (!ic1 || !ic2 || size1 != PCM_REGION_SIZE / 2 || size2 != PCM_REGION_SIZE / 2)
	{
		free(region);
		free(ic1);
		free(ic2);
		return NULL;
	}
	memcpy(region, ic1, PCM_REGION_SIZE / 2);
	memcpy(region + PCM_REGION_SIZE / 2, ic2, PCM_REGION_SIZE / 2);
	free(ic1);
	free(ic2);
	return region;
}

/* The deduped blob: each unique sample once, in first-occurrence order, plus
   the unique list and, for each of the 241 places, its sample's blob offset.
   The caller frees *blob and *uniques. Returns 1 on success, 0 on failure. */
static int pcm_build_blob(const uint8_t *region, uint8_t **blob, size_t *blob_size,
	pcm_unique **uniques, size_t *unique_count, uint32_t *place_blob)
{
	size_t count = 0, size = 0, place;

	*blob = NULL;
	*uniques = NULL;
	*unique_count = 0;
	*blob_size = 0;
	for (place = 0; place < PCM_SAMPLE_PLACES; place++)
	{
		const pcm_sample_place *at = &pcm_sample_places[place];
		size_t found;

		for (found = 0; found < count; found++)
			if (strcmp((*uniques)[found].name, at->name) == 0)
				break;
		if (found == count)
		{
			pcm_unique *grown;

			grown = realloc(*uniques, (count + 1) * sizeof(**uniques));
			if (!grown)
			{
				free(*uniques);
				*uniques = NULL;
				return 0;
			}
			*uniques = grown;
			(*uniques)[count].name = at->name;
			(*uniques)[count].offset = at->offset;
			(*uniques)[count].length = at->length;
			(*uniques)[count].blob = (uint32_t)size;
			size += at->length;
			count++;
		}
		place_blob[place] = (*uniques)[found].blob;
	}
	*blob = malloc(size ? size : 1);
	if (!*blob)
	{
		free(*uniques);
		*uniques = NULL;
		return 0;
	}
	for (place = 0; place < count; place++)
		memcpy(*blob + (*uniques)[place].blob, region + (*uniques)[place].offset, (*uniques)[place].length);
	*blob_size = size;
	*unique_count = count;
	return 1;
}

/* pcm_headers.bin: the region's first 0x1800 bytes, verbatim. */
static int pcm_write_headers(const char *assets_dir, const uint8_t *region)
{
	char dir[1024];

	snprintf(dir, sizeof(dir), "%s/sound/samples", assets_dir);
	mkdir_p(dir);
	return write_file(dir, "pcm_headers.bin", region, PCM_HEADERS_SIZE);
}

/* pcm.bin: the header {uint32 count, int32 set_pages[32]} + the 241
   records {uint32 offset, uint32 length, uint32 blob_offset} + the
   deduped blob. All multi-byte fields are little-endian (pcm_extract.h).
   The records come from pcm_sample_places + place_blob (each place's
   sample's blob offset); uniques/unique_count are not needed here — the
   blob already holds each unique sample once. */
static void put32le(uint8_t *at, uint32_t value)
{
	at[0] = (uint8_t)value;
	at[1] = (uint8_t)(value >> 8);
	at[2] = (uint8_t)(value >> 16);
	at[3] = (uint8_t)(value >> 24);
}

static int pcm_write_bin(const char *assets_dir, const uint8_t *blob, size_t blob_size,
	const pcm_unique *uniques, size_t unique_count, const uint32_t *place_blob)
{
	char dir[1024];
	size_t size = 4 + PCM_SETS * 4 + PCM_SAMPLE_PLACES * 12 + blob_size;
	uint8_t *file = malloc(size ? size : 1);
	uint8_t *at;
	size_t place;
	int ok;

	(void)uniques;
	(void)unique_count;
	if (!file)
		return 0;
	at = file;
	put32le(at, PCM_SAMPLE_PLACES);
	at += 4;
	for (int set = 0; set < PCM_SETS; set++, at += 4)
		put32le(at, (uint32_t)pcm_set_pages[set]);
	for (place = 0; place < PCM_SAMPLE_PLACES; place++, at += 12)
	{
		put32le(at, pcm_sample_places[place].offset);
		put32le(at + 4, pcm_sample_places[place].length);
		put32le(at + 8, place_blob[place]);
	}
	memcpy(at, blob, blob_size);
	snprintf(dir, sizeof(dir), "%s/sound/samples", assets_dir);
	mkdir_p(dir);
	ok = write_file(dir, "pcm.bin", file, size);
	free(file);
	return ok;
}

int pcm_extract(const char *rom_dir, const char *assets_dir)
{
	uint8_t *region = pcm_build_region(rom_dir);
	uint8_t *blob = NULL;
	pcm_unique *uniques = NULL;
	size_t blob_size = 0, unique_count = 0;
	uint32_t place_blob[PCM_SAMPLE_PLACES];
	int ok = 0;

	if (!region)
	{
		ps3_heartbeat("pcm extract: cannot read mpr-15551.ic1 / mpr-15552.ic2");
		return 0;
	}
	if (!pcm_write_headers(assets_dir, region))
	{
		ps3_heartbeat("pcm extract: cannot write pcm_headers.bin");
		free(region);
		return 0;
	}
	ps3_heartbeat("pcm extract: pcm_headers.bin written");
	if (!pcm_build_blob(region, &blob, &blob_size, &uniques, &unique_count, place_blob))
	{
		ps3_heartbeat("pcm extract: no memory for the sample blob");
		free(region);
		return 0;
	}
	ok = pcm_write_bin(assets_dir, blob, blob_size, uniques, unique_count, place_blob);
	if (!ok)
		ps3_heartbeat("pcm extract: cannot write pcm.bin");
	else
		ps3_heartbeat("pcm extract: pcm.bin written");
	free(blob);
	free(uniques);
	free(region);
	return ok;
}
