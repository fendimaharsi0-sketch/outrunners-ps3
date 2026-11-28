/* ROM provisioning for the PS3 port (b41-romprov, step 1).
 *
 *    The flow (design: workspace/outrunners-ps3/ROM_PROVISION_DESIGN.md):
 *    CHECK_ROM_GATE (rom/ valid? skip the scan) -> SCAN (the three roots,
 *    dev_hdd0, dev_usb000, dev_usb001, for orunners / orunnersj / orunnersu
 *    .zip) -> UNZIP (to rom/, then CRC32+size verify) -> CHECK_ASSETS
 *    (assets/ missing or empty? extract) -> assets_load. No ROM anywhere, or
 *    an invalid one, parks on WAIT_FOR_ROM: X rescans, Start quits to XMB.
 *
 *    The zip reader and the CRC32 are rom_set.c's (runtime/src/rom_set.c),
 *    adapted: that file loads the set into the board's memory, this one
 *    writes the 17 files to rom/ on disk. The 17-file table is the same
 *    (tools/orunners_rom.py) — one table for every accepted zip name; a zip
 *    that lacks files or fails CRC is invalid and the app complains.
 *
	 *    Step 1 stub: rom_extract() does nothing (the Shape B extractor is step
 *    2). The PKG still carries the pre-extracted assets, so a missing
 *    assets/ here just falls through to assets_load, which fails cleanly as
 *    it does today.
 *
 *    Step 2 so far (pieces 1-5): rom_extract() extracts the PCM samples,
 *    the tilesets, the sprites, the program data and the sound data from
 *    rom/ when their binaries are missing.
 */
#include "rom_provision.h"
#include "pcm_extract.h"
#include "tilesets_extract.h"
#include "sprites_extract.h"
#include "program_extract.h"
#include "sound_extract.h"

#include <tiny3d.h>
#include <io/pad.h>
#include <sysutil/sysutil.h>
#include <sys/systime.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <sys/stat.h>

/* Defined in main.c (non-static) and runtime/src/inflate.c; declared here so
   this module needs no shared-header change. */
extern void ps3_heartbeat(const char *msg);
extern int inflate_raw(const uint8_t *in, size_t in_size, uint8_t *out, size_t out_size);

#define ROM_DIR		"/dev_hdd0/game/OUTR00001/USRDIR/rom"
#define ROM_ASSETS_DIR	"/dev_hdd0/game/OUTR00001/USRDIR/assets"
#define ZIP_SIZE_MOST	(64u * 1024u * 1024u)	/* a real orunners.zip is ~10-15 MB */

#define ZIP_END		0x06054B50u	/* the end of the central directory */
#define ZIP_ENTRY	0x02014B50u	/* a central directory entry */
#define ZIP_LOCAL	0x04034B50u	/* a local header */
#define ZIP_STORED	0
#define ZIP_DEFLATED	8
#define ZIP_COMMENT_MOST 0xFFFFu

/* The roots in priority order (Fendi 2026-11-28), and the accepted set names. */
static const char *const rom_roots[] = { "/dev_hdd0", "/dev_usb000", "/dev_usb001" };
static const char *const rom_names[] = { "orunners.zip", "orunnersj.zip", "orunnersu.zip" };

typedef struct
{
	const char *name;
	uint32_t crc, size;
} rom_file;

enum
{
	IC37, IC40, IC36, IC39, IC31, IC3, IC11, IC14, IC15, IC10, IC38, IC22, IC23, IC18, IC41, IC1, IC2, FILES
};

/* The set's 17 files (MAME 'orunners', World) — tools/orunners_rom.py. */
static const rom_file rom_files[FILES] = {
	{ "epr-15620.ic37", 0x84f5ad92u, 0x020000u },
	{ "epr-15621.ic40", 0xd98b765au, 0x020000u },
	{ "mpr-15538.ic36", 0x93958820u, 0x080000u },
	{ "mpr-15539.ic39", 0x219760fau, 0x080000u },
	{ "epr-15550.ic31", 0x0205d2edu, 0x080000u },
	{ "mpr-15548.ic3", 0xb6470a66u, 0x200000u },
	{ "mpr-15549.ic11", 0x81d12520u, 0x200000u },
	{ "mpr-15540.ic14", 0xa10d72b4u, 0x200000u },
	{ "mpr-15542.ic15", 0x40952374u, 0x200000u },
	{ "mpr-15544.ic10", 0x39e3df45u, 0x200000u },
	{ "mpr-15546.ic38", 0xe3fcc12cu, 0x200000u },
	{ "mpr-15541.ic22", 0xa2003c2du, 0x200000u },
	{ "mpr-15543.ic23", 0x933e8e7bu, 0x200000u },
	{ "mpr-15545.ic18", 0x53dd0235u, 0x200000u },
	{ "mpr-15547.ic41", 0xedcb2a43u, 0x200000u },
	{ "mpr-15551.ic1", 0x4894bc73u, 0x200000u },
	{ "mpr-15552.ic2", 0x1c4b5e73u, 0x200000u },
};

static uint32_t crc32_of(const uint8_t *data, uint32_t size)
{
	static uint32_t table[256];
	uint32_t crc = 0xFFFFFFFFu, index;
	int bit;

	if (table[1] == 0u)
		for (index = 0; index < 256u; index++)
		{
			table[index] = index;
			for (bit = 0; bit < 8; bit++)
				table[index] = (table[index] >> 1) ^ (0xEDB88320u & (0u - (table[index] & 1u)));
		}
	for (index = 0; index < size; index++)
		crc = (crc >> 8) ^ table[(crc ^ data[index]) & 0xFFu];
	return ~crc;
}

static uint32_t little16(const uint8_t *bytes)
{
	return (uint32_t)bytes[0] | (uint32_t)bytes[1] << 8;
}

static uint32_t little32(const uint8_t *bytes)
{
	return little16(bytes) | little16(bytes + 2) << 16;
}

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

/* Write one file's bytes to dir/name, or 0 on failure. */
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

/* The .zip at 'zip_path' into 'dir': each of the 17 files by its MAME name,
   CRC32+size verified. Returns the number of files written (17 = the whole
   set), or -1 when the file is not a .zip, is too big, or cannot be read. */
static int rom_unzip(const char *zip_path, const char *dir)
{
	uint8_t *zip = NULL;
	size_t size = 0;
	size_t end, entry, local;
	uint32_t entries, index;
	int written = 0;
	int file;

	zip = read_whole(zip_path, &size);
	if (!zip || size > ZIP_SIZE_MOST)
	{
		free(zip);
		return -1;
	}
	if (size < 22)
	{
		free(zip);
		return -1;
	}
	for (end = size - 22;; end--)
	{
		if (little32(zip + end) == ZIP_END)
			break;
		if (end == 0 || size - end > 22 + ZIP_COMMENT_MOST)
		{
			free(zip);
			return -1;
		}
	}
	mkdir(dir, 0777);	/* already there is fine; the fopen below reports a real failure */
	entries = little16(zip + end + 10);
	entry = little32(zip + end + 16);
	for (index = 0; index < entries; index++)
	{
		uint32_t method, crc, packed, unpacked;
		uint8_t *data;

		if (entry > size || size - entry < 46 || little32(zip + entry) != ZIP_ENTRY)
			break;
		method = little16(zip + entry + 10);
		crc = little32(zip + entry + 16);
		packed = little32(zip + entry + 20);
		unpacked = little32(zip + entry + 24);
		local = little32(zip + entry + 42);
		entry += 46 + little16(zip + entry + 28) + little16(zip + entry + 30) + little16(zip + entry + 32);
		/* match by CRC32+size, not by name (dumps circulate under old names) */
		for (file = 0; file < FILES; file++)
			if (rom_files[file].crc == crc && rom_files[file].size == unpacked)
				break;
		if (file == FILES || local > size || size - local < 30 || little32(zip + local) != ZIP_LOCAL)
			continue;
		local += 30 + little16(zip + local + 26) + little16(zip + local + 28);
		if (local > size || packed > size - local || (method == ZIP_STORED && packed != unpacked)
			|| (data = malloc(unpacked)) == NULL)
			continue;	/* (what the entry says does not fit the file) */
		if ((method == ZIP_STORED ? (memcpy(data, zip + local, unpacked), 1)
				: method == ZIP_DEFLATED && inflate_raw(zip + local, packed, data, unpacked))
			&& crc32_of(data, unpacked) == crc
			&& write_file(dir, rom_files[file].name, data, unpacked))
			written++;
		free(data);
	}
	free(zip);
	return written;
}

/* 1 when dir holds all 17 files with matching size + CRC32, else 0. */
static int rom_dir_valid(const char *dir)
{
	char path[1024];
	int file;

	for (file = 0; file < FILES; file++)
	{
		uint8_t *data;
		size_t size = 0;

		snprintf(path, sizeof(path), "%s/%s", dir, rom_files[file].name);
		data = read_whole(path, &size);
		if (!data)
			return 0;
		if (size != rom_files[file].size || crc32_of(data, (uint32_t)size) != rom_files[file].crc)
		{
			free(data);
			return 0;
		}
		free(data);
	}
	return 1;
}

/* The first ROM .zip at the three roots (priority: hdd0, usb000, usb001;
   within a root: orunners, orunnersj, orunnersu). 1 when found (path written
   to 'path'), else 0. */
static int rom_scan(char *path, size_t size)
{
	size_t root, name;

	for (root = 0; root < sizeof(rom_roots) / sizeof(rom_roots[0]); root++)
		for (name = 0; name < sizeof(rom_names) / sizeof(rom_names[0]); name++)
		{
			FILE *probe;

			snprintf(path, size, "%s/%s", rom_roots[root], rom_names[name]);
			probe = fopen(path, "rb");
			if (probe)
			{
				fclose(probe);
				return 1;
			}
		}
	return 0;
}

/* 1 when the Shape B PCM samples are already extracted (pcm.bin, the
   marker pcm_extract writes), else 0. A missing samples dir (the PKG no
   longer carries it) reads as missing, as does an upgrade over a PKG that
   carried the WAVs — the WAVs are not the marker. */
static int rom_pcm_present(void)
{
	FILE *probe = fopen(ROM_ASSETS_DIR "/sound/samples/pcm.bin", "rb");

	if (!probe)
		return 0;
	fclose(probe);
	return 1;
}

/* 1 when the Shape B tilesets are already extracted (tiles.bin, the
   marker tilesets_extract writes), else 0. A missing tilesets dir (the PKG
   no longer carries it) reads as missing, as does an upgrade over a PKG
   that carried the PNGs — the PNGs are not the marker. */
static int rom_tilesets_present(void)
{
	FILE *probe = fopen(ROM_ASSETS_DIR "/tilesets/tiles.bin", "rb");

	if (!probe)
		return 0;
	fclose(probe);
	return 1;
}

/* 1 when the Shape B sprites are already extracted (sprites.bin, the
   marker sprites_extract writes), else 0. A missing sprites dir (the PKG
   no longer carries it) reads as missing, as does an upgrade over a PKG
   that carried the PNGs — the PNGs are not the marker. */
static int rom_sprites_present(void)
{
	FILE *probe = fopen(ROM_ASSETS_DIR "/sprites/sprites.bin", "rb");

	if (!probe)
		return 0;
	fclose(probe);
	return 1;
}

/* 1 when the Shape B program data is already extracted (program.bin, the
   marker program_extract writes), else 0. A missing data dir (the PKG
   no longer carries it) reads as missing, as does an upgrade over a PKG
   that carried the text files — the text files are not the marker. */
static int rom_program_present(void)
{
	FILE *probe = fopen(ROM_ASSETS_DIR "/data/program.bin", "rb");

	if (!probe)
		return 0;
	fclose(probe);
	return 1;
}

/* 1 when the Shape B sound data is already extracted (sound.bin, the
   marker sound_extract writes), else 0. A missing sound/data dir (the PKG
   no longer carries it) reads as missing, as does an upgrade over a PKG
   that carried the text files and MIDI files — the text and MIDI files
   are not the marker. */
static int rom_sound_present(void)
{
	FILE *probe = fopen(ROM_ASSETS_DIR "/sound/data/sound.bin", "rb");

	if (!probe)
		return 0;
	fclose(probe);
	return 1;
}

/* Step 2, pieces 1-5 (PCM + tilesets + sprites + program data + sound
   data): extract each type from rom/ when its binary is missing. The PKG
   carries no pre-extracted assets any more. Returns 1 when every
   attempted type is present (extracted or already there), 0 when any
   extraction failed — the caller still runs assets_load, which fails
   cleanly without them. Each type is attempted in turn (no early return),
   so one type's failure does not skip the rest. */
static int rom_extract(void)
{
	int ok = 1;

	if (rom_pcm_present())
	{
		ps3_heartbeat("rom extract: PCM present");
	}
	else
	{
		ps3_heartbeat("rom extract: PCM missing, extracting from rom/");
		if (!pcm_extract(ROM_DIR, ROM_ASSETS_DIR))
		{
			ps3_heartbeat("rom extract: PCM extraction FAILED");
			ok = 0;
		}
		else
			ps3_heartbeat("rom extract: PCM ok");
	}
	if (rom_tilesets_present())
	{
		ps3_heartbeat("rom extract: tilesets present");
	}
	else
	{
		ps3_heartbeat("rom extract: tilesets missing, extracting from rom/");
		if (!tilesets_extract(ROM_DIR, ROM_ASSETS_DIR))
		{
			ps3_heartbeat("rom extract: tilesets extraction FAILED");
			ok = 0;
		}
		else
			ps3_heartbeat("rom extract: tilesets ok");
	}
	if (rom_sprites_present())
	{
		ps3_heartbeat("rom extract: sprites present");
	}
	else
	{
		ps3_heartbeat("rom extract: sprites missing, extracting from rom/");
		if (!sprites_extract(ROM_DIR, ROM_ASSETS_DIR))
		{
			ps3_heartbeat("rom extract: sprites extraction FAILED");
			ok = 0;
		}
		else
			ps3_heartbeat("rom extract: sprites ok");
	}
	if (rom_program_present())
	{
		ps3_heartbeat("rom extract: program data present");
	}
	else
	{
		ps3_heartbeat("rom extract: program data missing, extracting from rom/");
		if (!program_extract(ROM_DIR, ROM_ASSETS_DIR))
		{
			ps3_heartbeat("rom extract: program data extraction FAILED");
			ok = 0;
		}
		else
			ps3_heartbeat("rom extract: program data ok");
	}
	if (rom_sound_present())
	{
		ps3_heartbeat("rom extract: sound data present");
	}
	else
	{
		ps3_heartbeat("rom extract: sound data missing, extracting from rom/");
		if (!sound_extract(ROM_DIR, ROM_ASSETS_DIR))
		{
			ps3_heartbeat("rom extract: sound data extraction FAILED");
			ok = 0;
		}
		else
			ps3_heartbeat("rom extract: sound data ok");
	}
	return ok;
}

/* ---- the wait screen ---- */

/* A 5x7 bitmap font — the whole wait message uses 34 glyphs, so no font file
   is needed (the boot is too early for the game's own font). Each row is 5
   bits, bit 4 first (leftmost). The table covers exactly the characters in
   the wait message below; a new character needs a new glyph here. */
static const uint8_t *wait_glyph(char c)
{
	static const uint8_t glyphs[][7] =
	{
		{ 0x04, 0x04, 0x08, 0x00, 0x00, 0x00, 0x00 }, /* ' */
		{ 0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0x08 }, /* , */
		{ 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04 }, /* . */
		{ 0x00, 0x04, 0x00, 0x00, 0x00, 0x04, 0x00 }, /* : */
		{ 0x0e, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0e }, /* 0 */
		{ 0x04, 0x0c, 0x04, 0x04, 0x04, 0x04, 0x0e }, /* 1 */
		{ 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1f }, /* _ */
		{ 0x1e, 0x11, 0x11, 0x1e, 0x11, 0x11, 0x1e }, /* B */
		{ 0x11, 0x1b, 0x15, 0x15, 0x11, 0x11, 0x11 }, /* M */
		{ 0x0e, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0e }, /* O */
		{ 0x1e, 0x11, 0x11, 0x1e, 0x10, 0x10, 0x10 }, /* P */
		{ 0x1e, 0x11, 0x11, 0x1e, 0x14, 0x12, 0x11 }, /* R */
		{ 0x0f, 0x10, 0x10, 0x0e, 0x01, 0x01, 0x1e }, /* S */
		{ 0x11, 0x11, 0x0a, 0x04, 0x0a, 0x11, 0x11 }, /* X */
		{ 0x00, 0x00, 0x0e, 0x01, 0x0f, 0x11, 0x0f }, /* a */
		{ 0x10, 0x10, 0x16, 0x19, 0x11, 0x11, 0x1e }, /* b */
		{ 0x00, 0x00, 0x0e, 0x11, 0x10, 0x11, 0x0e }, /* c */
		{ 0x01, 0x01, 0x0d, 0x13, 0x11, 0x11, 0x0f }, /* d */
		{ 0x00, 0x00, 0x0e, 0x11, 0x1f, 0x10, 0x0e }, /* e */
		{ 0x06, 0x08, 0x08, 0x1e, 0x08, 0x08, 0x08 }, /* f */
		{ 0x10, 0x10, 0x16, 0x19, 0x11, 0x11, 0x11 }, /* h */
		{ 0x04, 0x00, 0x0c, 0x04, 0x04, 0x04, 0x0e }, /* i */
		{ 0x0c, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0e }, /* l */
		{ 0x00, 0x00, 0x16, 0x19, 0x11, 0x11, 0x11 }, /* n */
		{ 0x00, 0x00, 0x0e, 0x11, 0x11, 0x11, 0x0e }, /* o */
		{ 0x00, 0x00, 0x16, 0x19, 0x11, 0x1e, 0x10 }, /* p */
		{ 0x00, 0x00, 0x16, 0x19, 0x10, 0x10, 0x10 }, /* r */
		{ 0x00, 0x00, 0x0f, 0x10, 0x0e, 0x01, 0x1e }, /* s */
		{ 0x08, 0x08, 0x1e, 0x08, 0x08, 0x09, 0x06 }, /* t */
		{ 0x00, 0x00, 0x11, 0x11, 0x11, 0x13, 0x0d }, /* u */
		{ 0x00, 0x00, 0x11, 0x11, 0x11, 0x0a, 0x04 }, /* v */
		{ 0x00, 0x00, 0x11, 0x11, 0x15, 0x15, 0x0a }, /* w */
		{ 0x00, 0x00, 0x11, 0x0a, 0x04, 0x0a, 0x11 }, /* x */
		{ 0x00, 0x00, 0x11, 0x11, 0x0f, 0x01, 0x0e }, /* y */
	};
	static const uint8_t blank[7] = { 0, 0, 0, 0, 0, 0, 0 };

	switch (c)
	{
	case '\'': return glyphs[0];
	case ',': return glyphs[1];
	case '.': return glyphs[2];
	case ':': return glyphs[3];
	case '0': return glyphs[4];
	case '1': return glyphs[5];
	case '_': return glyphs[6];
	case 'B': return glyphs[7];
	case 'M': return glyphs[8];
	case 'O': return glyphs[9];
	case 'P': return glyphs[10];
	case 'R': return glyphs[11];
	case 'S': return glyphs[12];
	case 'X': return glyphs[13];
	case 'a': return glyphs[14];
	case 'b': return glyphs[15];
	case 'c': return glyphs[16];
	case 'd': return glyphs[17];
	case 'e': return glyphs[18];
	case 'f': return glyphs[19];
	case 'h': return glyphs[20];
	case 'i': return glyphs[21];
	case 'l': return glyphs[22];
	case 'n': return glyphs[23];
	case 'o': return glyphs[24];
	case 'p': return glyphs[25];
	case 'r': return glyphs[26];
	case 's': return glyphs[27];
	case 't': return glyphs[28];
	case 'u': return glyphs[29];
	case 'v': return glyphs[30];
	case 'w': return glyphs[31];
	case 'x': return glyphs[32];
	case 'y': return glyphs[33];
	default: return blank;
	}
}

/* The wait message, Fendi's wording verbatim, wrapped to four lines that fit
   the screen at every resolution (widest line 39 chars; at 1080p the scale
   is 8, so 39 * 6 * 8 = 1872 px of 1920). */
static const char *const wait_lines[] = {
	"Please place your own valid ROMs in one",
	"of the root directories: dev_hdd0,",
	"dev_usb000, or dev_usb001. Press 'X' to",
	"rescan, and 'Start' to exit to the XMB.",
};

/* Draw the wait message centred in both display buffers and flip once. */
static void wait_show_message(void)
{
	int res_w = (int)Video_Resolution.width;
	int res_h = (int)Video_Resolution.height;
	int pitch32 = Video_pitch / 4;
	int sc = res_h / 135;
	int lines = (int)(sizeof(wait_lines) / sizeof(wait_lines[0]));
	int lh = 10 * sc;	/* line height: 7 px glyph + 3 px gap */
	int th = lines * lh - 3 * sc;
	int y0 = (res_h - th) / 2;
	int li;

	if (sc < 4)
		sc = 4;
	if (sc > 8)
		sc = 8;
	lh = 10 * sc;
	th = lines * lh - 3 * sc;
	y0 = (res_h - th) / 2;
	/* Clear both buffers first: the LOADING... screen is already drawn in
	   them (show_loading runs before the provisioning), and without this it
	   leaks through behind the wait message. Same clear as main.c's b22. */
	{
		size_t buf_bytes = (size_t)Video_pitch * (size_t)Video_Resolution.height;

		memset(Video_buffer[0], 0, buf_bytes);
		memset(Video_buffer[1], 0, buf_bytes);
	}
	for (int b = 0; b < 2; b++)
	{
		u32 *dst = Video_buffer[b];

		for (li = 0; li < lines; li++)
		{
			const char *text = wait_lines[li];
			int tw = 0, x0, i;

			for (i = 0; text[i]; i++)
				tw += 6 * sc;
			tw -= sc;
			x0 = (res_w - tw) / 2;
			for (i = 0; text[i]; i++)
			{
				const uint8_t *g = wait_glyph(text[i]);
				int cx = x0 + i * 6 * sc;

				for (int row = 0; row < 7; row++)
					for (int col = 0; col < 5; col++)
						if (g[row] & (0x10 >> col))
							for (int sy = 0; sy < sc; sy++)
								for (int sx = 0; sx < sc; sx++)
									dst[(y0 + li * lh + row * sc + sy) * pitch32 + cx + col * sc + sx] = 0xffffffffu;
			}
		}
	}
	tiny3d_Flip();
	ps3_heartbeat("rom wait screen shown");
}

/* Park on the wait screen until the user presses X (rescan, return 0) or
   Start (quit to XMB, return 1). One switch per press, like the in-game
   Triangle/Circle toggles; the flip-only park keeps the display and the
   system callbacks alive (b29). */
static int rom_wait_for_rom(void)
{
	static int cross_prev, start_prev;
	padData pad;

	wait_show_message();
	for (;;)
	{
		int cross, start;

		sysUtilCheckCallback();
		tiny3d_Flip();
		if (ioPadGetData(0, &pad) == 0)
		{
			cross = pad.BTN_CROSS != 0;
			start = pad.BTN_START != 0;
			if (cross && !cross_prev)
				return 0;
			if (start && !start_prev)
				return 1;
			cross_prev = cross;
			start_prev = start;
		}
		sysUsleep(4000);
	}
}

int rom_provision_run(void)
{
	char zip_path[1024];

	for (;;)
	{
		/* 1. Gate: rom/ already holds a valid set? Skip the scan. */
		if (rom_dir_valid(ROM_DIR))
		{
			ps3_heartbeat("rom gate: rom/ valid, scan skipped");
			break;
		}
		/* 2. Scan the roots for a ROM .zip. */
		if (!rom_scan(zip_path, sizeof(zip_path)))
		{
			char buf[256];

			snprintf(buf, sizeof(buf), "rom scan: no ROM at the roots");
			ps3_heartbeat(buf);
			if (rom_wait_for_rom())
				return 1;
			continue;
		}
		{
			char buf[1088];	/* 1024 (the zip path) + the prefix */

			snprintf(buf, sizeof(buf), "rom scan: found %s", zip_path);
			ps3_heartbeat(buf);
		}
		/* 3. Unzip it to rom/ and verify the whole set. */
		if (rom_unzip(zip_path, ROM_DIR) != FILES || !rom_dir_valid(ROM_DIR))
		{
			ps3_heartbeat("rom unzip/verify FAILED (incomplete or bad ROM)");
			if (rom_wait_for_rom())
				return 1;
			continue;
		}
		ps3_heartbeat("rom unzip ok, rom/ valid");
		break;
	}
	/* 4. Extract any asset type that is missing (step 2, pieces 1-5: PCM +
	   tilesets + sprites + program data + sound data). The PKG carries no
	   pre-extracted assets any more; a missing pcm.bin / tiles.bin /
	   sprites.bin / program.bin / sound.bin is what triggers the
	   extraction of that type. */
	rom_extract();
	return 0;
}
