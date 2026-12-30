/**
 *    Name:        video_spu.c
 *    Description: The OutRunners video fuse (runtime/src/video.c, Slice 0) as an SPU program:
 *                 one band of rows of both screens, layers drawn and mixed on the spot.
 *    Version:     0.3.0 (Slice 2 — six SPUs, P2 deferred blit)
 *    Created:     24-11-2026
 *
 *    license:BSD-3-Clause (same as the decomp this is extracted from)
 *
 *    Slice 2 changes (on top of Slice 1's 0.2.0):
 *    - dma_sprite_rows: the screen-1 addressing fix. The address was
 *      (shown + screen) * HEIGHT * WIDTH * 2, but video.sprites is
 *      [screen][shown][y][x], so screen 1's rows came from block (shown+1) —
 *      the other screen's buffer, or the previous frame's list — instead of
 *      block (2*screen + shown). Each sprite's screen comes from bit 11 of
 *      its width word, so the two screens' buffers genuinely differ; Slice 1
 *      would have rendered screen 1's sprites wrong (its hardware test is
 *      still pending, so this was caught by code review, not by a diff).
 *    - gather_band_text_strips: the whole band's text characters are gathered
 *      before inputs-ready. Their bytes live in VRAM and the per-row gather
 *      ran after the handshake, while the game writes VRAM for the next
 *      frame — a non-deterministic hash flake waiting to happen. The per-row
 *      gather now handles tile strips only (repacked buffer, immutable).
 *    b18 single-screen: a disabled screen is skipped completely, not just in
 *    mix_row. Its sprite rows are not DMA'd in (dma_sprite_rows), its output
 *    rows are not DMA'd out (dma_output_chunk), and its chunk state is not
 *    set — the PPU gates the same screen in the snapshot, the launch
 *    descriptor, the blit and the hash. What cannot be skipped is the layer
 *    work: the fuse computes each layer row once and mixes it twice
 *    (design 7.2), so the zoomed/scrolled/text/bitmap/backdrop rows and the
 *    strip gathers run regardless of how many screens are enabled.
 *    Nothing else in the render changed: the band still comes from desc.y0/y1,
 *    the output still goes to desc.frame_ea, the sprite rows still come from
 *    desc.sprites_ea + shown_sprites — the PPU now points those at video.frame
 *    and at its per-frame sprite snapshot instead of Slice 1's spu_frame and
 *    video.sprites (the snapshot closes the erase race: s32_video_sprites
 *    erases the shown buffer ~2.5 ms after frame_shown, mid-render).
 *
 *    What this is: a faithful extraction of the fuse path — per-row layer setup + per-pixel
 *    functions + mix_row + the fuse loop — with only what an SPU needs. The two-pass path,
 *    all sprite drawing, the asset/scaffold init and the frame hash stay on the PPU; they are
 *    not in this file. Slice 1 renders band 0 ([0, 37)) for comparison: the PPU still renders
 *    the whole frame, and the PPU memcmps this band against its own. The SPU's inputs come
 *    from the PPU's descriptor (SPU_DESIGN.md 5/7): the register page first, then the VRAM
 *    pages the band touches (collected here, from the registers), the full palette and the
 *    mixer regs — then the inputs-ready flag — then per-chunk tile/text strip gathers
 *    (DMA-list gets into ls_tile_strips / ls_text_strips), sprite rows, and the output rows
 *    DMA'd to the PPU's spu_frame buffer.
 *
 *    What changed vs video.c (mechanical, logic-identical):
 *    - The board's memories (s32_board.video_ram / palette / mixer / sprite_ram,
 *      runtime/include/s32/machine.h) are LS buffers the PPU fills by DMA: video_word and
 *      video_byte read ls_vram through a per-frame page map (the SPU collects the band's
 *      pages itself, from the register page; see collect_vram_pages), mixer_register reads
 *      ls_mixer, palette_color reads ls_palette, tile_pen reads ls_tile_strips through
 *      tile_slot and text_pixel reads ls_text_strips through text_slot.
 *    - video.visible is a file-scope 'visible' (same fields); s32_board.tilebank_external
 *      and sprite_control_latched[2] and s32_display_enabled() come from the descriptor.
 *    - mix_row reads its sprite row from state->sprite_rows + (sprite_y - sprite_base) and
 *      writes its output row to state->out_base + (y - out_y0): the SPU only holds the
 *      chunk's 8 rows, not the whole 224-row frame (video.c indexes video.sprites and
 *      video.frame by absolute row).
 *    - The per-frame setup structs and mix states are file-scope statics, not stack locals:
 *      they total ~8.7KB and would not fit the 8KB stack budget on top of call frames.
 *      They are single-use per band (no reentrancy), so static is safe.
 *    - fused_layers_setup drops the s32_video_tile_observer calls (the observer is a PPU
 *      census tool; it is always NULL on the SPU).
 *    - find_clip_runs, the draw_row macro, the two-pass draw_* and all sprite drawing are
 *      not needed by the fuse and are not in this file.
 *
 *    Slice 1 notes (read before changing the gather):
 *    - Strips are per (tile, row), 16 bytes — NOT per tile (256 bytes). A chunk's rows
 *      touch at most 832 distinct (tile, row) pairs (measured 640 at 320 wide over 600
 *      attract-mode frames; analytic worst 832 at 416 wide, max zoom-in), which fits the
 *      1024-strip buffer; a whole tile per strip would need 832*256 = 208 KB and not fit.
 *      Text characters are 32-byte strips (512 max per chunk, the buffer holds exactly
 *      that). The gather enumerates the chunk's strips by walking its pixels exactly as
 *      the render does (same cell math), sorts the keys, dedups, and issues one DMA-list
 *      get per kind. tile_slot/text_slot binary-search the sorted keys; tile_pen and
 *      text_pixel cache the last strip, so the search runs once per tile, not per pixel.
 *    - Text graphics live in VRAM, so their strip bytes carry the big-endian byte lane:
 *      text_pixel reads strip[((y&7)*4 + (x&7)/2) ^ S32_BYTE_LANE], the same byte
 *      video_byte would return. Tile pens are a plain byte array — no lane.
 *    - The page map covers VRAM only (tilemap pages, text cells, line tables, the
 *      register page, bitmap rows). Text graphics and tile pens do NOT go through it.
 *    - A strip the render needs but the gather missed sets gather_miss and the band
 *      ends with SPU_VIDEO_ERR_GATHER_MISS instead of rendering wrong pixels.
 */

#include <spu_intrinsics.h>
#include <spu_mfcio.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "spu_video.h"      /* the PPU <-> SPU contract (descriptor, control block) */

#define WIDTH   416                 /* S32_VIDEO_MAX_WIDTH (s32/video.h) */
#define HEIGHT  224                 /* S32_VIDEO_HEIGHT */
#define SCREENS 2                   /* S32_SCREENS (s32/machine.h) */

/* S32_BYTE_LANE (s32/machine.h:50-51): the byte of a word at an even address is its low
   one on a big-endian host. PPU and SPU are both big-endian, so 1, as on the PPU. */
#define S32_BYTE_LANE 1u
#define S32_VIDEO_RAM_SIZE 0x20000

/* The layers in the mixer's order: its registers come in this order (video.c) */
enum
{
	LAYER_TEXT,
	LAYER_NBG0,
	LAYER_NBG1,
	LAYER_NBG2,
	LAYER_NBG3,
	LAYER_BITMAP,
	LAYER_SPRITES,
	LAYER_BACKDROP,
	LAYERS
};

/* A rectangle with inclusive edges (the clip windows keep one past their right and bottom edges) */
typedef struct area
{
	int left;
	int right;
	int top;
	int bottom;
} area;

/* A layer in the mixer's list */
typedef struct mix_layer
{
	uint16_t palette_base;
	uint16_t sprite_blend;      /* sprite groups this layer blends with */
	uint8_t blend;              /* layers this one blends with */
	uint8_t index;              /* LAYER_ */
	uint8_t priority;           /* the register's priority << 3 | the layer's own rank */
	uint8_t shift;              /* of the pixel, before the palette base is added */
	uint8_t offsets;            /* color offsets 0 or 1, or none (2) */
} mix_layer;

typedef struct sprite_grouping
{
	uint8_t shift;      /* where the group is in a sprite pixel */
	uint8_t mask;
	uint8_t base;       /* the first group's priority register */
} sprite_grouping;

/* ---- the PPU -> SPU descriptor (spu_video.h) ---- */

/* The control block is a GLOBAL, not static: the PPU writes it by DMA before launch, so its
   contents are opaque to the SPU compiler (a static would constant-fold and -O2 would delete
   the render as dead code — proven in Slice 0.5). 'desc' is an alias for its descriptor part;
   the render code below reads desc.* exactly as Slice 0.5 did. */
spu_video_ctl ctl;
#define desc (ctl.desc)

/* The VRAM subset for the band, through the page map (see video_word/video_byte): the SPU
   collects it itself, from the register page — tilemap pages (4 tilemaps x 4 = 16) + text
   cells (one 4KB map = 4) + line tables (2KB = 2) + the register page (1) + the band's
   bitmap rows (8bpp: 37 rows x 512B = 19). Analytic worst 42 pages; the buffer holds 48.
   Text graphics do NOT go through this map: they are gathered as 32B strips into
   ls_text_strips (design 5.2/6.4). Tile pens do not go through it either (repacked buffer). */
#define ROW_TILE_STRIPS 432
#define TILE_HT_SIZE    1024
#define LS_VRAM_PAGES   44

static uint8_t ls_vram[LS_VRAM_PAGES * 1024] __attribute__((aligned(16)));
static uint16_t ls_mixer[SCREENS][64] __attribute__((aligned(16)));         /* 256 B: the mixer regs, 0x40/screen */
static uint16_t ls_palette[SCREENS][0x4000] __attribute__((aligned(16)));   /* 64 KB: the full palette (union is Slice 3) */
static uint8_t ls_tile_strips[2][ROW_TILE_STRIPS * 16] __attribute__((aligned(16)));  /* double-buffered tile rows, 16 B each */
static uint8_t ls_text_strips[SPU_VIDEO_TEXT_STRIPS * 32] __attribute__((aligned(16)));  /* 16 KB: text chars, 32 B each */
/* Hash table for O(1) tile strip dedup & lookup ((key << 10) | slot), plus double-buffered DMA lists. */
static uint32_t tile_ht[TILE_HT_SIZE] __attribute__((aligned(16)));
static mfc_list_element_t tile_list[2][ROW_TILE_STRIPS] __attribute__((aligned(16)));
static uint32_t text_keys[SPU_VIDEO_TEXT_STRIPS];
static mfc_list_element_t text_list[SPU_VIDEO_TEXT_STRIPS];
static uint16_t ls_sprites[SCREENS][8][WIDTH] __attribute__((aligned(16))); /* 13,312 B: sprite rows, per chunk */
static uint32_t ls_output[SCREENS][8][WIDTH] __attribute__((aligned(16)));  /* 26,624 B: output rows, per chunk (b35: 16-aligned so the vector blit can load quads) */
static uint16_t fuse_rows[LAYERS][WIDTH] __attribute__((aligned(16)));  /* 6,656 B: the fuse's scratch rows */
static area visible;                          /* 320 or 416 x 224 */
static int wide_pad_px;                       /* 48 in centered 416 wide-FOV mode, else 0 */

/* The control block's main-RAM address (main()'s argument): the SPU DMAs the block in from
   it at kick and puts it back with the flags. Set once, before the signal loop. */
static uint64_t ctl_ea;

/* Set when the render calls for a strip the gather missed: the band ends with
   SPU_VIDEO_ERR_GATHER_MISS instead of rendering wrong pixels. */
static int gather_miss;

/* The per-frame setup and mixer state: file-scope, not stack (see the header comment).
   clip_setup's lists[32][16] dominate: 5 layers x 1152 B + 2 mix_states x ~1364 B. */
typedef struct clip_setup clip_setup;
typedef struct zoomed_setup zoomed_setup;
typedef struct scrolled_setup scrolled_setup;
typedef struct text_setup text_setup;
typedef struct bitmap_setup bitmap_setup;
typedef struct backdrop_setup backdrop_setup;
typedef struct mix_state mix_state;

/* ---- DMA (real MFC calls; dma_stub.c is gone as of Slice 1) ---- */

/* Tags: inputs (band + chunk gathers), outputs, and the control block. Fire-and-forget
   issue + an explicit wait at the phase boundary, so a batch of small DMAs overlaps. */
#define DMA_TAG_IN    1
#define DMA_TAG_OUT   2
#define DMA_TAG_CTL   3
#define DMA_TAG_TRACE 4
#define DMA_TAG_TILE0 5
#define DMA_TAG_TILE1 6
#define DMA_TAG_OUT2  7

static void wait_tag(unsigned t)
{
	mfc_write_tag_mask(1u << t);
	mfc_read_tag_status_all();
}

static void dma_get(void *ls, uint64_t ea, uint32_t size)
{
	mfc_get(ls, ea, size, DMA_TAG_IN, 0, 0);
}

static void dma_put(const void *ls, uint64_t ea, uint32_t size)
{
	mfc_put((void *)ls, ea, size, DMA_TAG_OUT, 0, 0);
}

static inline void dma_put_tag(const void *ls, uint64_t ea, uint32_t size, unsigned tag)
{
	mfc_put((void *)ls, ea, size, tag, 0, 0);
}

static void dma_wait_in(void)
{
	wait_tag(DMA_TAG_IN);
}

static void dma_wait_out(void)
{
	wait_tag(DMA_TAG_OUT);
}

/* The control block back to main RAM (inputs-ready and done): whole-struct put, waited. */
static void dma_put_ctl(void)
{
	mfc_put(&ctl, ctl_ea, sizeof(ctl), DMA_TAG_CTL, 0, 0);
	wait_tag(DMA_TAG_CTL);
}

/* ---- SPU progress trace (b15 diagnostic) ---- */

/* One 16-byte record per startup stage, fire-and-forget to main RAM, so the
   PPU can see where a wedged SPU stopped. The trace slots live in main RAM
   (trace_ea, one 16-slot block per SPU, passed as thread arg1); the PPU dumps
   them when it disables the SPU path. Stages: 1 main entered, 2 signal
   received, 3 control block in, 4 register page + mixer in, 5 palette in,
   6 text gather done, 7 inputs-ready written, 8 render done, 0xE0 render
   error (extra = the error code). Word 1 is decrementer ticks since main
   entry (timebase 80 MHz, so / 80 = us); word 2 is ctl.seq (the previous
   frame's until the new control block is in). */
/* Stages: 1 main entered, 2 signal ... */
#define TRACE_SLOTS   16
static uint64_t trace_ea;
static uint32_t trace_next;
static uint32_t trace_t0;
static uint32_t trace_recs[TRACE_SLOTS][4] __attribute__((aligned(16)));

static void trace_stage(uint32_t stage, uint32_t extra)
{
	uint32_t slot;

	if (!trace_ea || trace_next >= TRACE_SLOTS)
		return;
	slot = trace_next++;
	trace_recs[slot][0] = stage;
	trace_recs[slot][1] = trace_t0 - spu_readch(SPU_RdDec);
	trace_recs[slot][2] = ctl.seq;
	trace_recs[slot][3] = extra;
	mfc_putf(trace_recs[slot], trace_ea + (uint64_t)slot * 16, 16, DMA_TAG_TRACE, 0, 0);
}

/* ---- small helpers (video.c, verbatim) ---- */

static bool bit(uint32_t value, int number)
{
	return (value >> number) & 1;
}

static int sign_extend(uint32_t value, int bits)
{
	const uint32_t sign = 1u << (bits - 1);
	return (int)((value & ((sign << 1) - 1)) ^ sign) - (int)sign;
}

/* x >> count, rounding down for negative numbers too */
static int shift_down(int value, int count)
{
	return value >= 0 ? value >> count : ~(~value >> count);
}

/* ---- the board's memories, as LS buffers ---- */

/* A VRAM word, by word index: the page map turns the absolute page into the slot the PPU
   DMA'd it to. A missing page (0xFF) is a PPU bug — there is deliberately no check here,
   this runs once per pixel. */
static inline uint16_t video_word(uint32_t index)
{
	const uint32_t at = index & 0xffff;
	const uint32_t slot = desc.vram_page_map[at >> 9];

	return *(const uint16_t *)&ls_vram[(slot << 10) | ((at & 0x1ff) << 1)];
}

/* A VRAM byte, by byte address (text graphics and the bitmap layer). Same page map as
   video_word: the PPU puts the pages the chunk's bytes live in into ls_vram. */
static inline uint8_t video_byte(uint32_t address)
{
	const uint32_t at = (address ^ S32_BYTE_LANE) & (S32_VIDEO_RAM_SIZE - 1);
	const uint32_t slot = desc.vram_page_map[at >> 10];

	return ls_vram[(slot << 10) | (at & 0x3ff)];
}

/* A register of the tilemap chip, by its offset from 0x31FF00 */
static uint16_t video_register(uint32_t offset)
{
	return video_word((0x1ff00 + offset) / 2);
}

/* A register of a screen's mixer, by its offset in the mixer's window */
static uint16_t mixer_register(int screen, uint32_t offset)
{
	return ls_mixer[screen][offset / 2];
}

/* ---- tiles and text cells ---- */

/* The chunk's gathered strips, sorted by key with the DMA list in the same order: the list
   element's position is the strip's slot. tile_keys/text_keys hold the keys (tile*16+row /
   character); tile_list/text_list the DMA lists. The counts are set by gather_chunk, before
   the chunk renders. */
static int tile_strip_count;
static int text_strip_count;
static const uint8_t *cur_tile_strips;

/* Binary search over the sorted text keys: the slot of a strip, or -1 if the gather missed it. */
static int strip_slot(const uint32_t *keys, int count, uint32_t key)
{
	int lo = 0, hi = count - 1;

	while (lo <= hi)
	{
		const int mid = (lo + hi) / 2;

		if (keys[mid] == key)
			return mid;
		if (keys[mid] < key)
			lo = mid + 1;
		else
			hi = mid - 1;
	}
	return -1;
}

/* O(1) hash lookup for tile strips gathered into tile_ht for the current row. */
static inline int tile_slot(uint32_t tile, int row)
{
	const uint32_t key = (tile << 4) | (uint32_t)row;
	uint32_t h = (key * 2654435761u) >> 22;

	for (;;)
	{
		const uint32_t entry = tile_ht[h];

		if (entry == 0xffffffffu)
		{
			gather_miss = 1;
			return -1;
		}
		if ((entry >> 10) == key)
			return (int)(entry & 0x3ffu);
		h = (h + 1u) & (TILE_HT_SIZE - 1u);
	}
}

/* The slot of a text character's 32-byte strip in ls_text_strips. */
static int text_slot(uint32_t character)
{
	const int slot = strip_slot(text_keys, text_strip_count, character);

	if (slot < 0)
		gather_miss = 1;
	return slot;
}

/* A pixel of the text layer (64 x 32 cells of 8x8, a 512 x 256 map). The cells' page and the bank of
   their graphics come from register 0x5C; the graphics are in video RAM too, 32 bytes a character,
   four bytes a row, the high nibble first. */
static uint16_t text_pixel(uint16_t control, int y, int x)
{
	const uint16_t cell = video_word((uint32_t)((control >> 4) & 0x1f) << 11 | (uint32_t)(y >> 3) << 6 | (uint32_t)(x >> 3));
	const uint32_t character = (uint32_t)(control & 7) << 9 | (cell & 0x1ff);
	/* consecutive pixels of a character share its strip: same one-entry cache as tile_pen */
	static uint32_t last_char = 0xffffffffu;
	static int last_slot;
	const int off = (y & 7) * 4 + (x & 7) / 2;
	uint8_t value;
	int pen;

	if (character != last_char)
	{
		last_char = character;
		last_slot = text_slot(character);
	}
	if (last_slot < 0)
		return 0;
	/* the strip holds the VRAM bytes verbatim, so the byte lane applies exactly as in
	   video_byte: the byte at address a is the strip's byte at (a ^ S32_BYTE_LANE). */
	value = ls_text_strips[last_slot * 32 + (off ^ (int)S32_BYTE_LANE)];
	pen = (x & 1) ? (value & 0x0f) : (value >> 4);

	return pen ? (uint16_t)(((cell >> 9) & 0x7f) << 4 | pen) : 0;
}

/* ---- clip windows ---- */

static void clip_area(area *target, const area *bounds)
{
	if (bounds->left > target->left)
		target->left = bounds->left;
	if (bounds->right < target->right)
		target->right = bounds->right;
	if (bounds->top > target->top)
		target->top = bounds->top;
	if (bounds->bottom < target->bottom)
		target->bottom = bounds->bottom;
}

static inline int wide_win_edge(int x, bool is_right)
{
	if (!wide_pad_px)
		return x;
	if (!is_right && x <= 0)
		return 0;
	if (is_right && x >= 319)
		return 415;
	return x + wide_pad_px;
}

/* Window 0-4 (0x60 + 8 each: left, top, right, bottom), with one past its right and bottom edges */
static void window_of(int number, bool flip, area *window)
{
	const uint32_t at = 0x60 + 8 * (uint32_t)number;
	int left = video_register(at) & 0x1ff;
	const int top = video_register(at + 2) & 0xff;
	int right = (video_register(at + 4) & 0x1ff) + 1;
	const int bottom = (video_register(at + 6) & 0xff) + 1;

	if (wide_pad_px)
	{
		left = (left <= 0) ? 0 : left + wide_pad_px;
		right = (right >= 320) ? 416 : right + wide_pad_px;
	}
	if (!flip)
	{
		window->left = left;
		window->right = right;
		window->top = top;
		window->bottom = bottom;
	}
	else
	{
		window->left = visible.right + 1 - right;
		window->right = visible.right + 1 - left;
		window->top = visible.bottom + 1 - bottom;
		window->bottom = visible.bottom + 1 - top;
	}
}

static void sort_by_left(const area *windows, int *order)
{
	for (int index = 1; index < 5; index++)
	{
		const int key = order[index];
		int place = index - 1;

		while (place >= 0 && windows[order[place]].left > windows[key].left)
		{
			order[place + 1] = order[place];
			place--;
		}
		order[place + 1] = key;
	}
}

/* The list for a set of windows: taken from left to right, a window that starts inside the last run
   stretches it */
static void merge_windows(uint16_t *list, const area *windows, const int *order, int set, const area *edges)
{
	uint16_t *end = list;

	*end++ = (uint16_t)edges->left;
	for (int index = 0; index < 5; index++)
	{
		const area *window = &windows[order[index]];

		if (!bit((uint32_t)set, order[index]))
			continue;
		if (end != list + 1 && window->left <= end[-1])
		{
			if (window->right > end[-1])
				end[-1] = (uint16_t)window->right;
		}
		else
		{
			*end++ = (uint16_t)window->left;
			*end++ = (uint16_t)window->right;
		}
	}
	*end = (uint16_t)edges->right;
}

/* Windows 2 and 3 can take their columns from the line table instead, row by row (0xFFFF: none) */
static void line_window(int number, int line, bool flip, uint32_t table, const area *edges, area *window, int *crossing)
{
	const uint16_t left = video_word(table + 0x100 * (uint32_t)(number - 2) + (uint32_t)line);
	const uint16_t right = video_word(table + 0x200 + 0x100 * (uint32_t)(number - 2) + (uint32_t)line);

	if (left == 0xffff || right == 0xffff)
		*crossing &= ~(1 << number);
	else
	{
		int l = wide_win_edge(left & 0x1ff, false);
		int r = wide_win_edge(right & 0x1ff, true) + 1;

		if (!flip)
		{
			window->left = l;
			window->right = r;
		}
		else
		{
			window->left = visible.right + 1 - r;
			window->right = visible.right + 1 - l;
		}
	}
	clip_area(window, edges);
	if (window->left >= window->right)
		*crossing &= ~(1 << number);
}

/* A layer's clip windows for one frame, split so one row's runs can be worked out on their own: the
   windows (sorted), the merged run lists of each set of windows (0-31), and whether the layer draws
   outside its windows. find_clip_runs in video.c does the same work for all 224 rows at once. */
struct clip_setup
{
	bool enabled;
	bool line_windows;
	bool flip;
	uint16_t line_control;
	int selected;
	area edges;
	area windows[5];
	int order[5];
	uint16_t lists[32][16];
};

/* The first half of find_clip_runs: the windows and the set lists. Hands back what the first run of
   each row does — drawn when the layer draws outside its windows, or has them off. */
static bool clip_setup_for_layer(bool enabled, bool outside, int selected, clip_setup *setup)
{
	setup->enabled = enabled;
	setup->flip = bit(video_register(0x00), 9);
	setup->line_control = video_register(0x04);
	setup->line_windows = bit(setup->line_control, 4) || bit(setup->line_control, 5);
	setup->selected = selected;
	setup->edges.left = visible.left;
	setup->edges.right = visible.right + 1;
	setup->edges.top = visible.top;
	setup->edges.bottom = visible.bottom + 1;

	memset(setup->lists, 0, sizeof(setup->lists));
	setup->lists[0][0] = (uint16_t)setup->edges.left;
	setup->lists[0][1] = (uint16_t)setup->edges.right;
	if (!enabled)
		return true;

	for (int number = 0; number < 5; number++)
	{
		window_of(number, setup->flip, &setup->windows[number]);
		clip_area(&setup->windows[number], &setup->edges);
		setup->order[number] = number;
	}
	sort_by_left(setup->windows, setup->order);
	for (int set = 1; set < 32; set++)
		if (set & selected)
			merge_windows(setup->lists[set], setup->windows, setup->order, set, &setup->edges);
	return outside;
}

/* The second half, for one row: the list of the set of windows crossing that row — or, with line
   windows, a list merged for that row alone into 'scratch' (16 entries, like the lists above). */
static const uint16_t *clip_runs_for_row(const clip_setup *setup, int y, uint16_t *scratch)
{
	int crossing = 0;

	if (!setup->enabled)
		return setup->lists[0];
	for (int number = 0; number < 5; number++)
		if (bit((uint32_t)setup->selected, number) && y >= setup->windows[number].top && y < setup->windows[number].bottom)
			crossing |= 1 << number;
	if (!setup->line_windows)
		return setup->lists[crossing];

	{
		area row_windows[5];
		int row_order[5];

		for (int number = 0; number < 5; number++)
		{
			row_windows[number] = setup->windows[number];
			row_order[number] = number;
		}
		for (int number = 2; number <= 3; number++)
			if (bit(setup->line_control, number + 2) && bit((uint32_t)setup->selected, number))
				line_window(number, setup->flip ? visible.bottom - y : y, setup->flip,
					(uint32_t)(setup->line_control >> 10) * 0x400, &setup->edges, &row_windows[number], &crossing);
		sort_by_left(row_windows, row_order);
		memset(scratch, 0, 16 * sizeof(scratch[0]));
		merge_windows(scratch, row_windows, row_order, crossing, &setup->edges);
		return scratch;
	}
}

/* ---- the layers ---- */

/* The four pages of tilemap 0-3 (upper left, upper right, lower left, lower right) and its tile bank */
static int pages_of(int number, int *pages)
{
	const uint16_t upper = video_register(0x40 + 4 * (uint32_t)number);
	const uint16_t lower = video_register(0x42 + 4 * (uint32_t)number);

	pages[0] = upper & 0x7f;
	pages[1] = (upper >> 8) & 0x7f;
	pages[2] = lower & 0x7f;
	pages[3] = (lower >> 8) & 0x7f;
	/* the I/O chip's port H gives each tilemap a bank of its own (System 32: one, with register 0x00) */
	return (desc.tilebank_external >> (2 * number)) & 3;
}

/* Register 0x00 flips tilemap 0-3 against the whole screen's flip (bit 9); bit 8 keeps them from
   flipping vertically */
static void flips_of(int number, bool *flip_x, bool *flip_y)
{
	const uint16_t control = video_register(0x00);
	const bool screen_flip = bit(control, 9);
	const bool layer_flip = bit(control, number);

	*flip_x = layer_flip ? !screen_flip : screen_flip;
	*flip_y = (layer_flip && !bit(control, 8)) ? !screen_flip : screen_flip;
}

/* One row of a layer through its runs, which alternate between drawn and cleared starting with 'drawn'.
   Overlapping windows can make a run start before the last one ended: it is drawn again.
   draw_row_into is draw_row's loop (video.c), but into a caller-owned row instead of a layer buffer:
   identical run-walking, identical pixels. The empty[] bookkeeping is not needed — a row of zeros
   mixes exactly like the transparent row. */
/* ---- inlined layer row drawers (zero indirect pixel calls) ---- */

static inline void clear_span(uint16_t *pixels, int x0, int x1)
{
	for (int x = x0; x < x1; x++)
		pixels[x] = 0;
}

typedef struct zoomed_row
{
	int pages[2];       /* left and right page of the row's half */
	int bank;
	int line;           /* the row within the pages */
	uint32_t x_start;   /* source column at the left edge, 12.20 */
	uint32_t x_step;
} zoomed_row;

/* NBG0/NBG1: draw_zoomed's frame setup, kept so one row can be drawn on its own. source_y is the
   source row at visible.top (after the flips); it steps by y_step a row, so the row's source
   is source_y + y_step * (y - top), the same values draw_zoomed's loop reaches by adding. */
struct zoomed_setup
{
	int pages[4];
	int bank;
	uint32_t x_start;
	uint32_t x_step;
	uint32_t source_y;
	uint32_t y_step;
	clip_setup clip;
	bool first_drawn;
};

static void zoomed_setup_for_layer(int number, zoomed_setup *setup)
{
	const uint32_t scroll = 0x10 + 8 * (uint32_t)number;
	const uint32_t center = 0x30 + 4 * (uint32_t)number;
	int x_zoom = video_register(0x50 + 4 * (uint32_t)number) & 0xfff;
	int y_zoom = bit(video_register(0x00), 14) ? video_register(0x52 + 4 * (uint32_t)number) & 0xfff : x_zoom;
	uint32_t x_step;
	uint32_t y_step;
	uint32_t x_start;
	uint32_t source_y;
	bool flip_x;
	bool flip_y;

	setup->first_drawn = clip_setup_for_layer(bit(video_register(0x02), 11 + number), bit(video_register(0x02), 6 + number),
		(video_register(0x06) >> (4 * number)) & 0x0f, &setup->clip);
	setup->bank = pages_of(number, setup->pages);
	flips_of(number, &flip_x, &flip_y);
	if (x_zoom < 0x80)
		x_zoom = 0x80;
	if (y_zoom < 0x80)
		y_zoom = 0x80;
	x_step = (0x200u << 20) / (uint32_t)x_zoom;
	y_step = (0x200u << 20) / (uint32_t)y_zoom;

	/* the scroll with its fraction, less the center (one bit more of it while zoomed) */
	x_start = (uint32_t)(video_register(scroll + 2) & 0x3ff) << 20;
	x_start += (uint32_t)(video_register(scroll) & 0xff00) << 4;
	source_y = (uint32_t)(video_register(scroll + 6) & 0x1ff) << 20;
	source_y += (uint32_t)(video_register(scroll + 4) & 0xfe00) << 4;
	x_start -= (uint32_t)sign_extend(video_register(center), x_zoom != 0x200 ? 10 : 9) * x_step;
	source_y -= (uint32_t)sign_extend(video_register(center + 2), y_zoom != 0x200 ? 10 : 9) * y_step;
	x_start += (uint32_t)visible.left * x_step;
	source_y += (uint32_t)visible.top * y_step;
	if (flip_y)
	{
		source_y += (uint32_t)(visible.bottom - 2 * visible.top) * y_step;
		y_step = 0u - y_step;
	}
	if (flip_x)
	{
		x_start += (uint32_t)(visible.right - wide_pad_px - 2 * visible.left) * x_step;
		x_step = 0u - x_step;
	}
	else if (wide_pad_px)
		x_start -= (uint32_t)wide_pad_px * x_step;
	setup->x_start = x_start;
	setup->x_step = x_step;
	setup->source_y = source_y;
	setup->y_step = y_step;
}

static void zoomed_row_into(const zoomed_setup *setup, int y, uint16_t *out)
{
	const uint32_t source_y = setup->source_y + setup->y_step * (uint32_t)(y - visible.top);
	const int half = (source_y >> 27) & 2;
	const int row_line = (source_y >> 20) & 0xff;
	const int pages[2] = { setup->pages[half], setup->pages[half + 1] };
	const int bank = setup->bank;
	const uint32_t x_start = setup->x_start;
	const uint32_t x_step = setup->x_step;
	const uint32_t cell_y_base = (uint32_t)(row_line >> 4) << 5;
	uint16_t scratch[16];
	const uint16_t *runs = clip_runs_for_row(&setup->clip, y, scratch);
	bool drawn = setup->first_drawn;
	uint32_t prev_cell_id = 0xffffffffu;
	uint16_t prev_cell = 0;
	const uint8_t *prev_strip = NULL;
	uint16_t prev_color = 0;

	for (;; runs++, drawn = !drawn)
	{
		const int rx0 = runs[0];
		const int rx1 = runs[1] < WIDTH ? runs[1] : WIDTH;

		if (drawn)
		{
			uint32_t column = x_start + x_step * (uint32_t)(rx0 - visible.left);

			for (int x = rx0; x < rx1; x++, column += x_step)
			{
				const uint32_t src_x = (column >> 20) & 0x1ff;
				const uint32_t cell_id = ((column >> 29) & 1u) << 5 | (src_x >> 4);

				if (cell_id != prev_cell_id)
				{
					const int page = pages[(column >> 29) & 1];
					const uint16_t cell = video_word((uint32_t)page << 9 | cell_y_base | (src_x >> 4));
					uint32_t tile = (uint32_t)bank << 13 | (cell & 0x1fff);
					const int line = (cell & 0x8000) ? 15 - (row_line & 15) : (row_line & 15);
					int slot;

					if (tile >= desc.tile_count)
						tile %= desc.tile_count;
					slot = tile_slot(tile, line);
					prev_cell_id = cell_id;
					prev_cell = cell;
					prev_strip = slot >= 0 ? &cur_tile_strips[slot * 16] : NULL;
					prev_color = (uint16_t)(((cell >> 4) & 0x1ff) << 4);
				}
				if (prev_strip)
				{
					const int col = (prev_cell & 0x4000) ? 15 - (int)(src_x & 15) : (int)(src_x & 15);
					const uint8_t pen = prev_strip[col];

					out[x] = pen ? (uint16_t)(prev_color | pen) : 0;
				}
				else
					out[x] = 0;
			}
		}
		else
			clear_span(out, rx0, rx1);
		if (runs[1] > visible.right)
			break;
	}
}

/* NBG2/NBG3: draw_scrolled's frame setup, kept so one row can be drawn on its own. */
struct scrolled_setup
{
	uint32_t table;
	bool row_scroll;
	bool row_select;
	int x_scroll;
	int y_scroll;
	int pages[4];
	int bank;
	bool flip_x;
	bool flip_y;
	clip_setup clip;
	bool first_drawn;
};

static void scrolled_setup_for_layer(int number, scrolled_setup *setup)
{
	const uint16_t line_control = video_register(0x04);
	const bool line_windows = bit(line_control, number + 2);
	bool flip_x;
	bool flip_y;

	setup->table = (uint32_t)(line_control >> 10) * 0x400 + 0x100 * (uint32_t)(number - 2);
	setup->row_scroll = bit(line_control, number - 2) && !line_windows;
	setup->row_select = bit(line_control, number) && !line_windows;
	setup->x_scroll = (video_register(0x12 + 8 * (uint32_t)number) & 0x3ff) - (video_register(0x30 + 4 * (uint32_t)number) & 0x1ff);
	setup->y_scroll = video_register(0x16 + 8 * (uint32_t)number) & 0x1ff;
	setup->bank = pages_of(number, setup->pages);
	setup->first_drawn = clip_setup_for_layer(bit(video_register(0x02), 11 + number), bit(video_register(0x02), 6 + number),
		(video_register(0x06) >> (4 * number)) & 0x0f, &setup->clip);
	flips_of(number, &flip_x, &flip_y);
	setup->flip_x = flip_x;
	setup->flip_y = flip_y;
}

static void scrolled_row_into(const scrolled_setup *setup, int y, uint16_t *out)
{
	const int line = setup->flip_y ? visible.bottom - y : y;
	int source_y = setup->y_scroll + line;
	int row_x_start = setup->flip_x ? (visible.right - wide_pad_px + setup->x_scroll) : (visible.left + setup->x_scroll - wide_pad_px);
	const int x_step = setup->flip_x ? -1 : 1;
	int pages[2];
	int row_line;
	const int bank = setup->bank;
	uint16_t scratch[16];
	const uint16_t *runs;
	bool drawn = setup->first_drawn;

	if (setup->row_scroll)
		row_x_start += video_word(setup->table + (uint32_t)line) & 0x3ff;
	if (setup->row_select)
		source_y = (setup->y_scroll + video_word(setup->table + 0x200 + (uint32_t)line)) & 0x1ff;
	pages[0] = setup->pages[(source_y >> 7) & 2];
	pages[1] = setup->pages[((source_y >> 7) & 2) + 1];
	row_line = source_y & 0xff;
	runs = clip_runs_for_row(&setup->clip, y, scratch);

	for (;; runs++, drawn = !drawn)
	{
		const int rx0 = runs[0];
		const int rx1 = runs[1] < WIDTH ? runs[1] : WIDTH;

		if (drawn)
		{
			const uint32_t cell_y_base = (uint32_t)(row_line >> 4) << 5;
			int x = rx0;

			while (x < rx1)
			{
				const uint32_t col = (uint32_t)(row_x_start + x_step * (x - visible.left));
				const int page = pages[(col >> 9) & 1];
				const uint16_t cell = video_word((uint32_t)page << 9 | cell_y_base | ((col >> 4) & 0x1f));
				uint32_t tile = (uint32_t)bank << 13 | (cell & 0x1fff);
				const int tile_line = (cell & 0x8000) ? 15 - (row_line & 15) : (row_line & 15);
				int slot;
				int run = x_step > 0 ? (int)(16u - (col & 15u)) : (int)((col & 15u) + 1u);

				if (x + run > rx1)
					run = rx1 - x;
				if (tile >= desc.tile_count)
					tile %= desc.tile_count;
				slot = tile_slot(tile, tile_line);
				if (slot >= 0)
				{
					const uint8_t *strip = &cur_tile_strips[slot * 16];
					const uint16_t color_base = (uint16_t)(((cell >> 4) & 0x1ff) << 4);
					const int fx = (cell & 0x4000) != 0;
					int c0 = fx ? 15 - (int)(col & 15u) : (int)(col & 15u);
					const int dc = (fx ^ (x_step < 0)) ? -1 : 1;

					for (int k = 0; k < run; k++, c0 += dc)
					{
						const uint8_t pen = strip[c0];

						out[x + k] = pen ? (uint16_t)(color_base | pen) : 0;
					}
				}
				else
					clear_span(out, x, x + run);
				x += run;
			}
		}
		else
			clear_span(out, rx0, rx1);
		if (runs[1] > visible.right)
			break;
	}
}

/* The text layer: draw_text's per-row loop, into a scratch row. */
struct text_setup
{
	uint16_t control;
	bool flip;
};

static void text_row_into(const text_setup *setup, int y, uint16_t *out)
{
	const uint16_t control = setup->control;
	const uint32_t page_base = (uint32_t)((control >> 4) & 0x1f) << 11;
	const uint32_t bank_bits = (uint32_t)(control & 7) << 9;

	if (!setup->flip)
	{
		const uint32_t cy_base = page_base | ((uint32_t)(y >> 3) << 6);
		const int off = (y & 7) * 4;
		uint32_t last_char = 0xffffffffu;
		int last_slot = -1;

		for (int x = visible.left; x <= visible.right; x += 8)
		{
			if (wide_pad_px && (x < wide_pad_px || x >= 320 + wide_pad_px))
			{
				clear_span(out, x, x + 8);
				continue;
			}
			const uint16_t cell = video_word(cy_base | (uint32_t)((x - wide_pad_px) >> 3));
			const uint32_t character = bank_bits | (cell & 0x1ff);
			const uint16_t pal = (uint16_t)(((cell >> 9) & 0x7f) << 4);
			const uint8_t *strip;

			if (character != last_char)
			{
				last_char = character;
				last_slot = text_slot(character);
			}
			if (last_slot < 0)
			{
				clear_span(out, x, x + 8);
				continue;
			}
			strip = &ls_text_strips[last_slot * 32 + off];
			if (*(const uint32_t *)strip == 0)
			{
				clear_span(out, x, x + 8);
				continue;
			}
			for (int k = 0; k < 4; k++)
			{
				const uint8_t v = strip[k ^ (int)S32_BYTE_LANE];
				const uint8_t p0 = v >> 4;
				const uint8_t p1 = v & 0x0f;

				out[x + k * 2] = p0 ? (uint16_t)(pal | p0) : 0;
				out[x + k * 2 + 1] = p1 ? (uint16_t)(pal | p1) : 0;
			}
		}
		return;
	}
	for (int x = visible.left; x <= visible.right; x++)
	{
		if (wide_pad_px && (x < wide_pad_px || x >= 320 + wide_pad_px))
			out[x] = 0;
		else
			out[x] = text_pixel(control, 255 - y, 511 - (x - wide_pad_px));
	}
}

typedef struct bitmap_row
{
	uint32_t start;     /* the row in video RAM: a byte offset (8 bits a pixel) or a word (4 bits) */
	int x_scroll;
	int color;
	bool bits8;
} bitmap_row;

/* The bitmap layer: draw_bitmap's frame setup, kept so one row can be drawn on its own. */
struct bitmap_setup
{
	bool bits8;
	int x_scroll;
	int y_scroll;
	int color;
	clip_setup clip;
	bool first_drawn;
};

static void bitmap_setup_for_layer(bitmap_setup *setup)
{
	setup->bits8 = bit(video_register(0x00), 11);
	setup->x_scroll = video_register(0x88) & 0x1ff;
	setup->y_scroll = video_register(0x8a) & 0x1ff;
	setup->color = (video_register(0x8c) << 4) & 0x1fff0 & ~((1 << (setup->bits8 ? 8 : 4)) - 1);
	setup->first_drawn = clip_setup_for_layer(bit(video_register(0x02), 15), bit(video_register(0x02), 10), 0x10,
		&setup->clip);
}

static void bitmap_row_into(const bitmap_setup *setup, int y, uint16_t *out)
{
	const uint32_t start = setup->bits8 ? 512 * (uint32_t)((y + setup->y_scroll) & 0xff) : 128 * (uint32_t)((y + setup->y_scroll) & 0x1ff);
	const int x_scroll = setup->x_scroll;
	const int color = setup->color;
	const bool bits8 = setup->bits8;
	uint16_t scratch[16];
	const uint16_t *runs = clip_runs_for_row(&setup->clip, y, scratch);
	bool drawn = setup->first_drawn;

	for (;; runs++, drawn = !drawn)
	{
		const int rx0 = runs[0];
		const int rx1 = runs[1] < WIDTH ? runs[1] : WIDTH;

		if (drawn)
		{
			if (bits8)
			{
				for (int x = rx0; x < rx1; x++)
				{
					const int column = (x + x_scroll) & 0x1ff;
					const int pixel = video_byte(start + (uint32_t)column) + color;

					out[x] = (pixel & 0xff) ? (uint16_t)pixel : 0;
				}
			}
			else
			{
				for (int x = rx0; x < rx1; x++)
				{
					const int column = (x + x_scroll) & 0x1ff;
					const int pixel = ((video_word(start + (uint32_t)column / 4) >> (4 * (column & 3))) & 0x0f) + color;

					out[x] = (pixel & 0x0f) ? (uint16_t)pixel : 0;
				}
			}
		}
		else
			clear_span(out, rx0, rx1);
		if (runs[1] > visible.right)
			break;
	}
}

/* The backdrop: draw_backdrop's per-row color, into a scratch row. The flip maps the row the layer
   buffer would hold for output row y to the loop row (flip ? bottom - y : y), so the color is worked
   out from that row, not from y. */
struct backdrop_setup
{
	uint16_t control;
	bool flip;
};

static void backdrop_row_into(const backdrop_setup *setup, int y, uint16_t *out)
{
	const uint16_t color = (uint16_t)((setup->control & 0x1e00) +
		(bit(setup->control, 15) ? (setup->control + (setup->flip ? visible.bottom - y : y)) & 0x1ff : 0));
#ifdef __SPU__
	const vec_ushort8 vcol = spu_splats(color);
	vec_ushort8 *vout = (vec_ushort8 *)out;
	const int n = (visible.right + 1 + 7) >> 3;

	for (int i = 0; i < n; i++)
		vout[i] = vcol;
#else
	for (int x = visible.left; x <= visible.right; x++)
		out[x] = color;
#endif
}

/* The per-frame setup structs and mixer states: file-scope statics, not stack locals (see the
   header comment). They live for the whole band. */
static zoomed_setup spu_zoom[2];
static scrolled_setup spu_scroll[2];
static text_setup spu_text;
static bitmap_setup spu_bitmap;
static backdrop_setup spu_backdrop;

/* The layers' per-frame setup, as draw_layers does it — same registers, same order — but the rows
   are drawn later, one at a time, by the fuse loop. The s32_video_tile_observer calls are dropped:
   the observer is a PPU census tool, always NULL on the SPU. */
static int fused_layers_setup(zoomed_setup *zoom, scrolled_setup *scroll, text_setup *text, bitmap_setup *bitmap,
	backdrop_setup *backdrop)
{
	const uint16_t control = video_register(0x00);
	const uint16_t off = video_register(0x02);
	const uint16_t more_off = video_register(0x8e);
	int drawn = 0;

	if (!bit(off, 0) && !bit(more_off, 1))
	{
		zoomed_setup_for_layer(0, &zoom[0]);
		drawn |= 1 << LAYER_NBG0;
	}
	if (!bit(off, 1) && !bit(more_off, 2))
	{
		zoomed_setup_for_layer(1, &zoom[1]);
		drawn |= 1 << LAYER_NBG1;
	}
	if (!bit(off, 2) && !bit(more_off, 3) && !bit(control, 12))
	{
		scrolled_setup_for_layer(2, &scroll[0]);
		drawn |= 1 << LAYER_NBG2;
	}
	if (!bit(off, 3) && !bit(more_off, 4) && !bit(control, 13))
	{
		scrolled_setup_for_layer(3, &scroll[1]);
		drawn |= 1 << LAYER_NBG3;
	}
	if (!bit(off, 4) && !bit(more_off, 0))
	{
		text->control = video_register(0x5c);
		text->flip = bit(video_register(0x00), 9);
		drawn |= 1 << LAYER_TEXT;
	}
	if (!bit(off, 5) && !bit(more_off, 5))
	{
		bitmap_setup_for_layer(bitmap);
		drawn |= 1 << LAYER_BITMAP;
	}
	backdrop->control = video_register(0x5e);
	backdrop->flip = bit(video_register(0x00), 9);
	return drawn;
}

/* ---- the mixer ---- */

/* Which color offset a layer takes (0x3E bit 15 and the layer's bit there pick how its own flag counts) */
static uint8_t color_offsets(int screen, bool layer_bit, bool layer_flag)
{
	switch ((bit(mixer_register(screen, 0x3e), 15) ? 2 : 0) | (layer_bit ? 1 : 0))
	{
		case 1: return 2;
		case 2: return layer_flag ? 0 : 2;
		default: return layer_flag ? 0 : 1;
	}
}

/* The sprite groups a layer blends with: the group equal to a value, at most it, at least it, or all */
static uint16_t sprite_blend(int encoding)
{
	const int value = encoding & 0x0f;

	switch ((encoding >> 4) & 3)
	{
		case 0: return (uint16_t)(1 << value);
		case 1: return (uint16_t)((1 << value) | ((1 << value) - 1));
		case 2: return (uint16_t)(~((1 << value) - 1) & 0xffff);
		default: return 0xffff;
	}
}

/* The sprite groupings register 0x4C picks */
static const sprite_grouping groupings[16] = {
	{ 14, 0x00, 0x01 }, { 14, 0x01, 0x02 }, { 13, 0x03, 0x04 }, { 12, 0x07, 0x08 },
	{ 14, 0x01, 0x00 }, { 13, 0x03, 0x00 }, { 12, 0x07, 0x00 }, { 11, 0x0f, 0x00 },
	{ 14, 0x01, 0x00 }, { 13, 0x03, 0x00 }, { 12, 0x07, 0x00 }, { 11, 0x0f, 0x00 },
	{ 13, 0x01, 0x00 }, { 12, 0x03, 0x00 }, { 11, 0x07, 0x00 }, { 10, 0x0f, 0x00 }
};

/* The first layer down the list that is not transparent there; the backdrop always is. A sprite pixel
   all ones lets the layers below show, and the shadow pen darkens them. */
static const mix_layer *top_layer(const mix_layer *entry, const uint16_t *const *rows, int x, int sprite_pixel,
	int shadow_mask, int sprite_bits, int shadow_pen, int *pixel, int *shadow)
{
	for (;; entry++)
	{
		if (entry->index != LAYER_SPRITES)
		{
			*pixel = rows[entry->index][x] & 0x1fff;
			if (*pixel != 0 || entry->index == LAYER_BACKDROP)
				return entry;
			continue;
		}
		*pixel = sprite_pixel;
		*shadow = ~sprite_pixel & shadow_mask;
		if ((sprite_pixel & 0x7fff) != 0x7fff)
		{
			*pixel = sprite_pixel & sprite_bits;
			if ((*pixel & 0x7ffe) != shadow_pen)
				return entry;
			*shadow = 1;
		}
	}
}

static inline uint16_t palette_color(int screen, const mix_layer *entry, int pixel)
{
	return ls_palette[screen][(entry->palette_base + ((pixel >> entry->shift) & 0xfff0) + (pixel & 0x0f)) & 0x3fff];
}

/* The mixer's per-frame state: everything mix() works out before its row loop, so one row can be
   mixed on its own — the fuse mixes each row right after its layers are drawn for it. */
struct mix_state
{
	int blend_factor;
	sprite_grouping grouping;
	int shadow_mask;
	int sprite_bits;
	int shadow_pen;
	uint8_t sprite_flips;
	int offsets[3][3];
	mix_layer orders[16][8];
	mix_layer orders_nosprite[8];
	int sprite_y;
	int sprite_dy;
	/* SPU: the sprite rows and output rows for this chunk, in LS. video.c indexes
	   video.sprites / video.frame by absolute row; the SPU only holds the chunk's rows. */
	const uint16_t *sprite_rows;   /* ls_sprites[screen], rows [sprite_base, sprite_base+8) */
	int sprite_base;
	uint32_t *out_base;            /* ls_output[screen], rows [out_y0, out_y0+8) */
	int out_y0;
};

static mix_state spu_states[SCREENS];

static void mix_setup(int screen, int drawn, mix_state *state)
{
	const uint16_t blend_control = mixer_register(screen, 0x4e);
	const bool blending = bit(blend_control, 11);
	const uint16_t sprite_control = mixer_register(screen, 0x4c);
	const sprite_grouping grouping = groupings[sprite_control & 0x0f];
	mix_layer sorted[8];
	int count = 0;

	state->blend_factor = (blend_control >> 8) & 7;
	state->shadow_mask = bit(sprite_control, 2) ? 0x8000 : 0;
	state->sprite_bits = ((1 << grouping.shift) - 1) & 0x3fff;
	state->shadow_pen = 0x7ffe & state->sprite_bits;
	state->sprite_flips = desc.sprite_control_latched_2;

	for (int channel = 0; channel < 3; channel++)
	{
		state->offsets[0][channel] = sign_extend(mixer_register(screen, 0x40 + 2 * (uint32_t)channel), 6);
		state->offsets[1][channel] = sign_extend(mixer_register(screen, 0x46 + 2 * (uint32_t)channel), 6);
		state->offsets[2][channel] = 0;
	}

	/* the layers that are on and have a priority, then the backdrop, from the top down */
	for (int index = LAYER_TEXT; index <= LAYER_BITMAP; index++)
	{
		const uint16_t control = mixer_register(screen, 0x20 + 2 * (uint32_t)index);
		const uint16_t blend = mixer_register(screen, 0x30 + 2 * (uint32_t)index);

		if (!bit((uint32_t)drawn, index) || (control & 0x0f) == 0)
			continue;
		sorted[count].index = (uint8_t)index;
		sorted[count].priority = (uint8_t)((control & 0x0f) << 3 | (6 - index));
		sorted[count].palette_base = (uint16_t)((control & 0x00f0) << 6);
		sorted[count].shift = (control >> 8) & 3;
		sorted[count].blend = blending ? (uint8_t)((blend >> 6) & 0xff) : 0;
		sorted[count].sprite_blend = sprite_blend(blend & 0x3f);
		sorted[count].offsets = color_offsets(screen, bit(mixer_register(screen, 0x3e), index), bit(blend, 14));
		count++;
	}
	sorted[count].index = LAYER_BACKDROP;
	sorted[count].priority = 1 << 3;
	sorted[count].palette_base = (uint16_t)((mixer_register(screen, 0x2c) & 0x00f0) << 6);
	sorted[count].shift = (mixer_register(screen, 0x2c) >> 8) & 3;
	sorted[count].blend = 0;
	sorted[count].sprite_blend = 0;
	sorted[count].offsets = color_offsets(screen, bit(mixer_register(screen, 0x3e), 8), bit(mixer_register(screen, 0x3e), 14));
	count++;
	for (int index = 0; index < count; index++)
		for (int other = index + 1; other < count; other++)
			if (sorted[other].priority > sorted[index].priority)
			{
				const mix_layer swap = sorted[other];

				sorted[other] = sorted[index];
				sorted[index] = swap;
			}

	for (int index = 0; index < count; index++)
		state->orders_nosprite[index] = sorted[index];

	/* each sprite group goes in above the first layer of a lower priority */
	for (int group = 0; group <= grouping.mask; group++)
	{
		const uint16_t control = mixer_register(screen, 2 * (uint32_t)(grouping.base | group));
		const int priority = (control & 0x0f) << 3 | 7;
		int place = count;
		int copied = 0;
		mix_layer *sprites;

		for (int index = 0; index < count; index++)
		{
			if (priority > sorted[index].priority && place == count)
				place = copied++;
			state->orders[group][copied++] = sorted[index];
		}
		sprites = &state->orders[group][place];
		sprites->index = LAYER_SPRITES;
		sprites->priority = (uint8_t)priority;
		sprites->palette_base = (uint16_t)((((sprite_control & 3) != 3) ? control : sprite_control) & 0x00f0) << 6;
		sprites->shift = (control >> 8) & 3;
		sprites->blend = 0;
		sprites->sprite_blend = 0;
		sprites->offsets = color_offsets(screen, bit(mixer_register(screen, 0x3e), 6), bit(sprite_control, 15));
	}

	state->grouping = grouping;
	state->sprite_y = bit(state->sprite_flips, 1) ? visible.bottom : visible.top;
	state->sprite_dy = bit(state->sprite_flips, 1) ? -1 : 1;
}

static inline int clamp31(int v)
{
	v &= ~(v >> 31);
	return (v | ((31 - v) >> 31)) & 31;
}

static inline const mix_layer *top_layer_nosprite(const mix_layer *entry, const uint16_t *const *rows, int x, int *pixel)
{
	for (;; entry++)
	{
		*pixel = rows[entry->index][x] & 0x1fff;
		if (*pixel != 0 || entry->index == LAYER_BACKDROP)
			return entry;
	}
}

/* One row of a screen's frame, from the rows its layers drew for it (the fuse's scratch rows) —
   the body of mix()'s row loop, unchanged, except the sprite row and the output row come from
   this chunk's LS buffers (state->sprite_rows / state->out_base) instead of the whole-frame
   video.sprites / video.frame. */
static void mix_row(mix_state *state, int screen, int y, const uint16_t *const *layer_rows)
{
	const uint16_t *rows[LAYERS];
	int sprite_x = bit(state->sprite_flips, 0) ? visible.right : visible.left;
	const int sprite_dx = bit(state->sprite_flips, 0) ? -1 : 1;
	uint32_t * __restrict__ out_row = state->out_base + (size_t)(y - state->out_y0) * WIDTH;
	const uint16_t * __restrict__ srow = state->sprite_rows + (size_t)(state->sprite_y - state->sprite_base) * WIDTH;

	for (int index = LAYER_TEXT; index <= LAYER_BITMAP; index++)
		rows[index] = layer_rows[index];
	rows[LAYER_SPRITES] = srow;
	rows[LAYER_BACKDROP] = layer_rows[LAYER_BACKDROP];

	for (int x = visible.left; x <= visible.right; x++, sprite_x += sprite_dx)
	{
		const int sprite_pixel = srow[sprite_x];
		const int group = (sprite_pixel >> state->grouping.shift) & state->grouping.mask;
		int shadow = 0;
		int pixel;
		const mix_layer *first = (sprite_pixel == 0xffff)
			? top_layer_nosprite(state->orders_nosprite, rows, x, &pixel)
			: top_layer(state->orders[group], rows, x, sprite_pixel, state->shadow_mask, state->sprite_bits,
				state->shadow_pen, &pixel, &shadow);
		uint16_t color = palette_color(screen, first, pixel);
		int red = (color & 0x1f) + state->offsets[first->offsets][0];
		int green = ((color >> 5) & 0x1f) + state->offsets[first->offsets][1];
		int blue = ((color >> 10) & 0x1f) + state->offsets[first->offsets][2];

		if (__builtin_expect(first->blend != 0, 0))
		{
			int below;
			const mix_layer *second = top_layer(first + 1, rows, x, sprite_pixel, state->shadow_mask, state->sprite_bits,
				state->shadow_pen, &below, &shadow);

			if (bit(first->blend, second->index) && (second->index != LAYER_SPRITES || bit(first->sprite_blend, group)))
			{
				color = palette_color(screen, second, below);
				red = shift_down(red * (7 - state->blend_factor) + ((color & 0x1f) + state->offsets[second->offsets][0]) * (state->blend_factor + 1), 3);
				green = shift_down(green * (7 - state->blend_factor) + (((color >> 5) & 0x1f) + state->offsets[second->offsets][1]) * (state->blend_factor + 1), 3);
				blue = shift_down(blue * (7 - state->blend_factor) + (((color >> 10) & 0x1f) + state->offsets[second->offsets][2]) * (state->blend_factor + 1), 3);
			}
		}
		if (__builtin_expect(shadow != 0, 0))
		{
			red = shift_down(red, 1);
			green = shift_down(green, 1);
			blue = shift_down(blue, 1);
		}
		out_row[x] = (uint32_t)clamp31(red) << 19 | (uint32_t)clamp31(green) << 11 | (uint32_t)clamp31(blue) << 3;
	}
	state->sprite_y += state->sprite_dy;
}

/* ---- the band: DMA-in, strip gather, render ---- */

/* The band's VRAM pages, collected from the register page (which is DMA'd first, into slot
   0). The render's video_word/video_byte reads only touch: tilemap pages (pages_of), text
   cells, line tables, the register page, and the band's bitmap rows. Text graphics and tile
   pens do NOT go through this map (strips). A page the band needs but the map cannot hold
   ends the band with SPU_VIDEO_ERR_PAGES — never a silent out-of-bounds read. */
static int next_vram_slot;      /* slots assigned so far this band (slot 0 = registers) */

static int add_vram_page(int page)
{
	int slot;

	page &= 0x7f;
	if (desc.vram_page_map[page] != 0xff)
		return 0;
	if (next_vram_slot >= LS_VRAM_PAGES)
		return -1;
	slot = next_vram_slot++;
	desc.vram_page_map[page] = (uint8_t)slot;
	dma_get(&ls_vram[slot * 1024], desc.vram_ea + (uint64_t)page * 1024, 1024);
	return 0;
}

static int collect_vram_pages(int drawn)
{
	for (int n = 0; n < 4; n++)
	{
		int p[4];

		pages_of(n, p);
		for (int i = 0; i < 4; i++)
			if (add_vram_page(p[i]) != 0)
				return -1;
	}
	/* text cells: the 4KB map at ((control>>4)&0x1f)<<11 (4 pages, 512 words each) */
	if (drawn & (1 << LAYER_TEXT))
	{
		const uint16_t control = video_register(0x5c);
		const uint32_t base = (uint32_t)((control >> 4) & 0x1f) << 11;

		for (uint32_t w = base; w < base + 0x800; w += 512)
			if (add_vram_page((int)((w >> 9) & 0x7f)) != 0)
				return -1;
	}
	/* line tables: [base, base+0x400) words (2 pages, 512 words each) */
	{
		const uint16_t lc = video_register(0x04);
		const uint32_t base = (uint32_t)(lc >> 10) * 0x400;

		for (uint32_t w = base; w < base + 0x400; w += 512)
			if (add_vram_page((int)((w >> 9) & 0x7f)) != 0)
				return -1;
	}
	/* bitmap rows for the band's rows, if the bitmap layer is drawn */
	if (drawn & (1 << LAYER_BITMAP))
	{
		const bool bits8 = bit(video_register(0x00), 11);
		const int y_scroll = video_register(0x8a) & 0x1ff;

		for (int y = (int)desc.y0; y < (int)desc.y1; y++)
		{
			uint32_t start, end;

			if (bits8)
			{
				start = 512u * (uint32_t)((y + y_scroll) & 0xff);
				end = start + 511u;
			}
			else
			{
				start = 256u * (uint32_t)((y + y_scroll) & 0x1ff);
				end = start + 255u;
			}
			if (add_vram_page((int)(((start & 0x1ffff) >> 10) & 0x7f)) != 0)
				return -1;
			if (add_vram_page((int)(((end & 0x1ffff) >> 10) & 0x7f)) != 0)
				return -1;
		}
	}
	return 0;
}

/* Shell sort of the text keys. */
static void sort_keys(uint32_t *keys, int count)
{
	for (int gap = count / 2; gap > 0; gap /= 2)
		for (int i = gap; i < count; i++)
		{
			const uint32_t key = keys[i];
			int j = i;

			while (j >= gap && keys[j - gap] > key)
			{
				keys[j] = keys[j - gap];
				j -= gap;
			}
			keys[j] = key;
		}
}

/* The whole band's text characters, gathered BEFORE inputs-ready (Slice 2):
   loop only over unique 8-pixel tile rows (5-6 rows instead of 37) and dedup
   in O(1) via a 512-byte stack bitmap (character is 12 bits = 4096 max). */
static int gather_band_text_strips(int drawn)
{
	uint32_t seen[128];
	int prev_ty = -1;

	text_strip_count = 0;
	if (!(drawn & (1 << LAYER_TEXT)))
		return 0;
	memset(seen, 0, sizeof(seen));
	for (int y = (int)desc.y0; y < (int)desc.y1; y++)
	{
		const int ty = spu_text.flip ? ((255 - y) >> 3) : (y >> 3);
		const uint32_t row_base = ((uint32_t)((spu_text.control >> 4) & 0x1f) << 11) | ((uint32_t)ty << 6);
		const uint32_t bank_bits = (uint32_t)(spu_text.control & 7) << 9;
		uint32_t prev = 0xffffffffu;

		if (ty == prev_ty)
			continue;
		prev_ty = ty;
		for (int cx = 0; cx < 64; cx++)
		{
			const uint16_t cell = video_word(row_base | (uint32_t)cx);
			const uint32_t character = bank_bits | (cell & 0x1ff);
			const uint32_t word_idx = character >> 5;
			const uint32_t bit_mask = 1u << (character & 31);

			if (character == prev)
				continue;
			prev = character;
			if (seen[word_idx] & bit_mask)
				continue;
			seen[word_idx] |= bit_mask;
			if (text_strip_count >= SPU_VIDEO_TEXT_STRIPS)
				return SPU_VIDEO_ERR_TEXT_STRIPS;
			text_keys[text_strip_count++] = character;
		}
	}
	sort_keys(text_keys, text_strip_count);
	for (int i = 0; i < text_strip_count; i++)
	{
		text_list[i].notify = 0;
		text_list[i].reserved = 0;
		text_list[i].size = 32;
		text_list[i].eal = (uint32_t)(desc.vram_ea + (uint64_t)text_keys[i] * 32);
	}
	if (text_strip_count > 0)
		mfc_getl(ls_text_strips, 0, (uint32_t)(uintptr_t)text_list, (uint32_t)text_strip_count * 8,
			DMA_TAG_IN, 0, 0);
	dma_wait_in();
	ctl.text_strips = (uint32_t)text_strip_count;
	return 0;
}

static inline int tile_ht_insert(uint32_t key, int buf)
{
	uint32_t h = (key * 2654435761u) >> 22;

	for (;;)
	{
		const uint32_t entry = tile_ht[h];

		if (entry == 0xffffffffu)
		{
			const int slot = tile_strip_count;
			const uint32_t tile = key >> 4, row = key & 15;

			if (slot >= ROW_TILE_STRIPS)
				return -1;
			tile_strip_count = slot + 1;
			tile_ht[h] = (key << 10) | (uint32_t)slot;
			tile_list[buf][slot].notify = 0;
			tile_list[buf][slot].reserved = 0;
			tile_list[buf][slot].size = 16;
			tile_list[buf][slot].eal = (uint32_t)(desc.tile_pens_ea + (uint64_t)tile * 256 + (uint64_t)row * 16);
			return 0;
		}
		if ((entry >> 10) == key)
			return 0;
		h = (h + 1u) & (TILE_HT_SIZE - 1u);
	}
}

/* Gather one row's tile strips into tile_ht + tile_list[buf] and start the
   async mfc_getl into ls_tile_strips[buf] on DMA_TAG_TILE0 + buf. */
static int gather_and_fetch_row(int y, int drawn, int buf)
{
	tile_strip_count = 0;
	memset(tile_ht, 0xff, sizeof(tile_ht));

	for (int layer = 0; layer < 4; layer++)
	{
		if (!(drawn & (1 << (LAYER_NBG0 + layer))))
			continue;
		if (layer < 2)
		{
			const zoomed_setup *z = &spu_zoom[layer];
			const uint32_t source_y = z->source_y + z->y_step * (uint32_t)(y - visible.top);
			const int half = (int)((source_y >> 27) & 2);
			const int line = (int)((source_y >> 20) & 0xff);
			const uint32_t cell_y_base = (uint32_t)(line >> 4) << 5;
			const int pages[2] = { z->pages[half], z->pages[half + 1] };
			uint32_t column = z->x_start;
			uint32_t prev_cell_id = 0xffffffffu;

			for (int x = visible.left; x <= visible.right; x++, column += z->x_step)
			{
				const uint32_t src_x = (column >> 20) & 0x1ff;
				const uint32_t cell_id = ((column >> 29) & 1u) << 5 | (src_x >> 4);
				int page;
				uint16_t cell;
				uint32_t tile;
				int row_in_tile;

				if (cell_id == prev_cell_id)
					continue;
				prev_cell_id = cell_id;
				page = pages[(column >> 29) & 1];
				cell = video_word((uint32_t)page << 9 | cell_y_base | (src_x >> 4));
				tile = (uint32_t)z->bank << 13 | (cell & 0x1fff);
				if (tile >= desc.tile_count)
					tile %= desc.tile_count;
				row_in_tile = (cell & 0x8000) ? 15 - (line & 15) : (line & 15);
				if (tile_ht_insert((tile << 4) | (uint32_t)row_in_tile, buf) != 0)
					return SPU_VIDEO_ERR_TILE_STRIPS;
			}
		}
		else
		{
			const scrolled_setup *s = &spu_scroll[layer - 2];
			const int ln = s->flip_y ? visible.bottom - y : y;
			int source_y = s->y_scroll + ln;
			int x_start = s->flip_x ? (visible.right - wide_pad_px + s->x_scroll) : (visible.left + s->x_scroll - wide_pad_px);
			const int x_step = s->flip_x ? -1 : 1;
			int pages[2];
			int line;
			uint32_t cell_y_base;
			int x = visible.left;

			if (s->row_scroll)
				x_start += video_word(s->table + (uint32_t)ln) & 0x3ff;
			if (s->row_select)
				source_y = (s->y_scroll + video_word(s->table + 0x200 + (uint32_t)ln)) & 0x1ff;
			pages[0] = s->pages[(source_y >> 7) & 2];
			pages[1] = s->pages[((source_y >> 7) & 2) + 1];
			line = source_y & 0xff;
			cell_y_base = (uint32_t)(line >> 4) << 5;
			while (x <= visible.right)
			{
				const uint32_t col = (uint32_t)(x_start + x_step * (x - visible.left));
				const int page = pages[(col >> 9) & 1];
				const uint16_t cell = video_word((uint32_t)page << 9 | cell_y_base | ((col >> 4) & 0x1f));
				uint32_t tile = (uint32_t)s->bank << 13 | (cell & 0x1fff);
				const int row_in_tile = (cell & 0x8000) ? 15 - (line & 15) : (line & 15);
				const int run = x_step > 0 ? (int)(16u - (col & 15u)) : (int)((col & 15u) + 1u);

				if (tile >= desc.tile_count)
					tile %= desc.tile_count;
				if (tile_ht_insert((tile << 4) | (uint32_t)row_in_tile, buf) != 0)
					return SPU_VIDEO_ERR_TILE_STRIPS;
				x += run;
			}
		}
	}
	if (tile_strip_count > 0)
		mfc_getl(ls_tile_strips[buf], 0, (uint32_t)(uintptr_t)tile_list[buf],
			(uint32_t)tile_strip_count * 8, (unsigned)(DMA_TAG_TILE0 + buf), 0, 0);
	if (tile_strip_count > (int)ctl.tile_strips)
		ctl.tile_strips = (uint32_t)tile_strip_count;
	return 0;
}

/* The chunk's sprite rows (SPU_DESIGN.md 5.2): 2 screens x rows, from the shown sprite
   buffer. The PPU draws the next list into the other buffer, so the shown one is stable
   while this SPU reads it — and Slice 1 waits for the SPU inside frame_shown, so the
   erase at the next sprite update cannot land mid-read either.
   Slice 2 fix (found by code review, Slice 1 untested): the address was
   (shown + screen) * HEIGHT * WIDTH * 2, but video.sprites is [screen][shown][y][x],
   so screen 1's rows came from block (shown+1) — the other screen's buffer, or the
   previous frame's list — instead of block (2*screen + shown). Each sprite's screen
   comes from bit 11 of its width word (video.c draw_sprite), so the two screens'
   buffers genuinely differ and the old formula rendered screen 1's sprites wrong.
   The correct offset is (2*screen + shown) * HEIGHT * WIDTH * 2. */
static void dma_sprite_rows(int sprite_base, int rows)
{
	for (int screen = 0; screen < SCREENS; screen++)
	{
		/* b18: a hidden screen's sprite rows are never read (its mix_row is
		   gated), so DMA'ing them in wastes bus time and LS wait. */
		if (!desc.display_enabled[screen])
			continue;
		dma_get(ls_sprites[screen], desc.sprites_ea +
			(uint64_t)(screen * 2 + desc.shown_sprites) * (uint64_t)HEIGHT * WIDTH * 2 +
			(uint64_t)sprite_base * WIDTH * 2, (uint32_t)rows * WIDTH * 2);
	}
	dma_wait_in();
}

/* The chunk's output rows (SPU_DESIGN.md 5.3): 2 x mfc_put into the PPU's spu_frame buffer
   (NOT video.frame — the PPU frame stays the comparison reference). Waited: the next chunk
   reuses ls_output, and done must not be set before the rows land. */
static void dma_output_chunk(int chunk, int rows)
{
	for (int screen = 0; screen < SCREENS; screen++)
	{
		/* b18: a hidden screen's plane is stale by design — nobody blits
		   or hashes it — so putting its rows out wastes bus time. */
		if (!desc.display_enabled[screen])
			continue;
		dma_put(ls_output[screen], desc.frame_ea + (uint64_t)screen * (uint64_t)HEIGHT * WIDTH * 4 +
			(uint64_t)chunk * WIDTH * 4, (uint32_t)rows * WIDTH * 4);
	}
	dma_wait_out();
}

/* b22 (b24: now the shared expand+put, called only by dma_blit_prev_band —
   the deferred blit — not from the chunk loop any more): expand each row
   in ls_output horizontally by desc.blit_scale into the fuse_rows scratch
   and DMA-put it scale times into display_ea (the buffer the PPU just
   flipped to). fuse_rows is the scratch because it is dead here: in the
   deferred blit the render has not started yet. Per screen, not one
   combined row like the PPU blit: the same bytes, in two puts. The screen's
   first destination column follows the PPU blit's `off`: the shown widths
   before this screen, times scale. Waited: the caller reuses fuse_rows (the
   render, or the next chunk), and done must not be set before the rows land. */
static void dma_blit_chunk(int chunk, int rows)
{
	uint32_t scale;
	int r, screen;

	if (desc.blit_scale == 0)
		return;
	scale = desc.blit_scale;
#ifdef __SPU__
	_Static_assert(sizeof(ls_tile_strips) >= 2 * 416 * 4 * 4, "double blit row must fit ls_tile_strips");
	{
		static const vec_uchar16 shuf_s4_0 = { 0,1,2,3, 0,1,2,3, 0,1,2,3, 0,1,2,3 };
		static const vec_uchar16 shuf_s4_1 = { 4,5,6,7, 4,5,6,7, 4,5,6,7, 4,5,6,7 };
		static const vec_uchar16 shuf_s4_2 = { 8,9,10,11, 8,9,10,11, 8,9,10,11, 8,9,10,11 };
		static const vec_uchar16 shuf_s4_3 = { 12,13,14,15, 12,13,14,15, 12,13,14,15, 12,13,14,15 };
		static const vec_uchar16 shuf_s3_0 = { 0,1,2,3, 0,1,2,3, 0,1,2,3, 4,5,6,7 };
		static const vec_uchar16 shuf_s3_1 = { 4,5,6,7, 4,5,6,7, 8,9,10,11, 8,9,10,11 };
		static const vec_uchar16 shuf_s3_2 = { 8,9,10,11, 12,13,14,15, 12,13,14,15, 12,13,14,15 };
		static const vec_uchar16 shuf_s2_0 = { 0,1,2,3, 0,1,2,3, 4,5,6,7, 4,5,6,7 };
		static const vec_uchar16 shuf_s2_1 = { 8,9,10,11, 8,9,10,11, 12,13,14,15, 12,13,14,15 };
		uint32_t *blit_bufs[2] = {
			(uint32_t *)ls_tile_strips[0],
			(uint32_t *)(ls_tile_strips[0] + 416 * 4 * 4)
		};
		int buf_idx = 0;
		int armed[2] = { 0, 0 };
		const uint32_t width = desc.width;
		const uint32_t row_bytes = width * scale * 4;

		for (r = 0; r < rows; r++)
		{
			const int y = chunk + r;

			for (screen = 0; screen < SCREENS; screen++)
			{
				uint32_t xoff = desc.blit_x0;
				const uint32_t *src = ls_output[screen][r];
				uint32_t *blit_row;
				unsigned tag;
				uint32_t x;
				uint32_t sy;
				int s;

				if (!desc.display_enabled[screen])
					continue;
				for (s = 0; s < screen; s++)
					if (desc.display_enabled[s])
						xoff += width * scale;
				tag = buf_idx ? DMA_TAG_OUT2 : DMA_TAG_OUT;
				if (armed[buf_idx])
					wait_tag(tag);
				blit_row = blit_bufs[buf_idx];
				if (scale == 4)
				{
					vec_uint4 *dst4 = (vec_uint4 *)blit_row;
					for (x = 0; x + 4 <= width; x += 4, dst4 += 4)
					{
						vec_uint4 v = *(const vec_uint4 *)(src + x);
						dst4[0] = spu_shuffle(v, v, shuf_s4_0);
						dst4[1] = spu_shuffle(v, v, shuf_s4_1);
						dst4[2] = spu_shuffle(v, v, shuf_s4_2);
						dst4[3] = spu_shuffle(v, v, shuf_s4_3);
					}
				}
				else if (scale == 3)
				{
					vec_uint4 *dst4 = (vec_uint4 *)blit_row;
					for (x = 0; x + 4 <= width; x += 4, dst4 += 3)
					{
						vec_uint4 v = *(const vec_uint4 *)(src + x);
						dst4[0] = spu_shuffle(v, v, shuf_s3_0);
						dst4[1] = spu_shuffle(v, v, shuf_s3_1);
						dst4[2] = spu_shuffle(v, v, shuf_s3_2);
					}
				}
				else if (scale == 2)
				{
					vec_uint4 *dst4 = (vec_uint4 *)blit_row;
					for (x = 0; x + 4 <= width; x += 4, dst4 += 2)
					{
						vec_uint4 v = *(const vec_uint4 *)(src + x);
						dst4[0] = spu_shuffle(v, v, shuf_s2_0);
						dst4[1] = spu_shuffle(v, v, shuf_s2_1);
					}
				}
				else
				{
					for (x = 0; x < width; x++)
					{
						uint32_t px = src[x];
						for (uint32_t sx = 0; sx < scale; sx++)
							blit_row[x * scale + sx] = px;
					}
				}
				for (; x < width; x++)
				{
					uint32_t px = src[x];
					for (uint32_t sx = 0; sx < scale; sx++)
						blit_row[x * scale + sx] = px;
				}
				for (sy = 0; sy < scale; sy++)
				{
					uint64_t ea = desc.display_ea +
						(uint64_t)(desc.blit_y0 + (uint32_t)y * scale + sy) *
							(uint64_t)desc.display_pitch +
						(uint64_t)xoff * 4;
					dma_put_tag(blit_row, ea, row_bytes, tag);
				}
				armed[buf_idx] = 1;
				buf_idx ^= 1;
			}
		}
		if (armed[0])
			wait_tag(DMA_TAG_OUT);
		if (armed[1])
			wait_tag(DMA_TAG_OUT2);
	}
#else
	_Static_assert(sizeof(fuse_rows) >= 416 * 4 * 4, "blit row must fit fuse_rows");
	{
		uint32_t *blit_row = (uint32_t *)fuse_rows;
		for (r = 0; r < rows; r++)
		{
			const int y = chunk + r;

			for (screen = 0; screen < SCREENS; screen++)
			{
				uint32_t xoff = desc.blit_x0;
				uint32_t x;
				uint32_t sy;
				int s;

				if (!desc.display_enabled[screen])
					continue;
				for (s = 0; s < screen; s++)
					if (desc.display_enabled[s])
						xoff += desc.width * scale;
				for (x = 0; x < desc.width; x++)
				{
					uint32_t px = ls_output[screen][r][x];
					uint32_t sx;

					for (sx = 0; sx < scale; sx++)
						blit_row[x * scale + sx] = px;
				}
				for (sy = 0; sy < scale; sy++)
				{
					uint64_t ea = desc.display_ea +
						(uint64_t)(desc.blit_y0 + (uint32_t)y * scale + sy) *
							(uint64_t)desc.display_pitch +
						(uint64_t)xoff * 4;
					dma_put(blit_row, ea, desc.width * scale * 4);
				}
				dma_wait_out();
			}
		}
		dma_wait_out();
	}
#endif
}

/* b33: one channel of a bilinear lerp, weight w256 (0..256) toward b.
   The channels are 5-bit (0..31), so the integer form (weights over 256,
   rounded) is exact to a fraction of a step — no float, same idiom as
   mix_row's integer blend. b34: the delta form, one multiply per channel
   (ra + (rb-ra)*w/256 — identical values, verified: the 256*ra term is
   a multiple of 256 so the rounding is unchanged) with 16-bit operands
   (the SPU's multiply is 16-bit; a 32-bit multiply is a multi-instruction
   sequence, and the b33 lerp's two 32-bit multiplies per channel plus its
   per-pixel divisions cost ~18 ms a frame). */
static inline uint32_t blit_lerp_px(uint32_t a, uint32_t b, int w256)
{
	uint16_t ra = (uint16_t)((a >> 19) & 31), ga = (uint16_t)((a >> 11) & 31), ba = (uint16_t)((a >> 3) & 31);
	uint16_t rb = (uint16_t)((b >> 19) & 31), gb = (uint16_t)((b >> 11) & 31), bb = (uint16_t)((b >> 3) & 31);
	uint16_t w = (uint16_t)w256;
	int16_t dr = (int16_t)((int)rb - (int)ra), dg = (int16_t)((int)gb - (int)ga), db = (int16_t)((int)bb - (int)ba);
	uint16_t r = (uint16_t)((int)ra + ((dr * (int)w + 128) >> 8));
	uint16_t g = (uint16_t)((int)ga + ((dg * (int)w + 128) >> 8));
	uint16_t bl = (uint16_t)((int)ba + ((db * (int)w + 128) >> 8));

	return (uint32_t)r << 19 | (uint32_t)g << 11 | (uint32_t)bl << 3;
}

/* b35: the vector lerp — 4 packed pixels at once, same values as
   blit_lerp_px. Float: the channels are 5-bit and the weights 8-bit, so
   every intermediate is exact in float (24-bit mantissa) and the
   +0.5/truncate matches the integer (x+128)>>8 rounding exactly. The
   integer form would need spu_mule, which only takes 16-bit vectors —
   packing the channels down to 16 bits costs more shuffles than the
   float converts save. The scalar lerp is ~55 instructions a pixel;
   this is ~9 a pixel. */
static inline vec_uint4 blit_lerp_vec(vec_uint4 va, vec_uint4 vb, int w)
{
	vec_float4 wfrac = spu_convtf(spu_splats(w), 8);	/* w/256, exact */
	vec_uint4 ra = spu_and(spu_rlmask(va, -19), spu_splats(31u));
	vec_uint4 ga = spu_and(spu_rlmask(va, -11), spu_splats(31u));
	vec_uint4 ba = spu_and(spu_rlmask(va, -3), spu_splats(31u));
	vec_uint4 rb = spu_and(spu_rlmask(vb, -19), spu_splats(31u));
	vec_uint4 gb = spu_and(spu_rlmask(vb, -11), spu_splats(31u));
	vec_uint4 bb = spu_and(spu_rlmask(vb, -3), spu_splats(31u));
	vec_float4 ra_f = spu_convtf((vec_int4)ra, 0);
	vec_float4 rb_f = spu_convtf((vec_int4)rb, 0);
	vec_float4 ga_f = spu_convtf((vec_int4)ga, 0);
	vec_float4 gb_f = spu_convtf((vec_int4)gb, 0);
	vec_float4 ba_f = spu_convtf((vec_int4)ba, 0);
	vec_float4 bb_f = spu_convtf((vec_int4)bb, 0);
	vec_float4 r = spu_add(spu_madd(spu_sub(rb_f, ra_f), wfrac, ra_f), spu_splats(0.5f));
	vec_float4 g = spu_add(spu_madd(spu_sub(gb_f, ga_f), wfrac, ga_f), spu_splats(0.5f));
	vec_float4 b = spu_add(spu_madd(spu_sub(bb_f, ba_f), wfrac, ba_f), spu_splats(0.5f));
	vec_uint4 ru = (vec_uint4)spu_convts(r, 0);
	vec_uint4 gu = (vec_uint4)spu_convts(g, 0);
	vec_uint4 bu = (vec_uint4)spu_convts(b, 0);

	return spu_or(spu_or(spu_sl(ru, spu_splats(19u)), spu_sl(gu, spu_splats(11u))), spu_sl(bu, spu_splats(3u)));
}

/* b35: the scalar horizontal expand for source pixels [x0, x1): one lerp
   per output pixel, no division (the per-k weights are precomputed).
   The whole row on the host (the test's reference) and the head and tail
   on the SPU (where the vector loop's loads would run off the row's
   ends). */
static inline void blit_expand_scalar(const uint32_t *tmp, uint32_t *blit_row,
	uint32_t width, uint32_t scale, const int *kw256, const int *kprev,
	uint32_t x0, uint32_t x1)
{
	uint32_t x;
	int k;

	for (x = x0; x < x1; x++)
	{
		for (k = 0; k < (int)scale; k++)
		{
			uint32_t a, b;
			int w = kw256[k];

			if (kprev[k])
			{
				/* pair (x-1, x); at the left edge the sample is
				   clamped to x = 0. */
				if (x == 0)
				{
					blit_row[x * scale + (uint32_t)k] = tmp[0];
					continue;
				}
				a = tmp[x - 1];
				b = tmp[x];
			}
			else
			{
				/* pair (x, x+1); at the right edge the sample is
				   clamped to x = width-1. */
				if (x == width - 1)
				{
					blit_row[x * scale + (uint32_t)k] = tmp[width - 1];
					continue;
				}
				a = tmp[x];
				b = tmp[x + 1];
			}
			blit_row[x * scale + (uint32_t)k] = blit_lerp_px(a, b, w);
		}
	}
}

/* b35: the vector horizontal expand — 4 source pixels at a time, S lerps
   per group (one per k, each producing 4 outputs). The two taps are
   adjacent source pixels, so one tap is an aligned quad load and the
   other is a shuffle of two adjacent aligned quads (the +/-1 element
   offsets). x runs over [4, vec_end] in steps of 4 (vec_end = the largest
   multiple of 4 <= width-8, so both shuffle sources are in the row);
   the head [0, 4) and tail [vec_end+4, width) run scalar. The 4 results
   of one lerp land strided (x*scale+k for x..x+3), so they are stored
   scalar — the stores are 1 a pixel, the vector work is the win. */
static inline void blit_expand_vec(const uint32_t *tmp, uint32_t *blit_row,
	uint32_t width, uint32_t scale, const int *kw256, const int *kprev)
{
	static const vec_uchar16 pat_plus1 = { 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19 };
	static const vec_uchar16 pat_minus1 = { 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27 };
	uint32_t vec_end = (width - 8) & ~3u;
	uint32_t x;
	int k;

	if (vec_end < 4)
		return;
	for (x = 4; x <= vec_end; x += 4)
	{
		vec_uint4 v_m1 = *(const vec_uint4 *)(tmp + x - 4);	/* tmp[x-4..x-1] */
		vec_uint4 v0 = *(const vec_uint4 *)(tmp + x);		/* tmp[x..x+3] */
		vec_uint4 v1 = *(const vec_uint4 *)(tmp + x + 4);	/* tmp[x+4..x+7] */

		for (k = 0; k < (int)scale; k++)
		{
			vec_uint4 va, vb, out;

			if (kprev[k])
			{
				va = spu_shuffle(v_m1, v0, pat_minus1);	/* tmp[x-1..x+2] */
				vb = v0;				/* tmp[x..x+3] */
			}
			else
			{
				va = v0;				/* tmp[x..x+3] */
				vb = spu_shuffle(v0, v1, pat_plus1);	/* tmp[x+1..x+4] */
			}
			out = blit_lerp_vec(va, vb, kw256[k]);
			blit_row[x * scale + (uint32_t)k] = spu_extract(out, 0);
			blit_row[(x + 1) * scale + (uint32_t)k] = spu_extract(out, 1);
			blit_row[(x + 2) * scale + (uint32_t)k] = spu_extract(out, 2);
			blit_row[(x + 3) * scale + (uint32_t)k] = spu_extract(out, 3);
		}
	}
}

/* b35: the vector vertical blend — one output row from two source rows,
   4 pixels at a time. Both rows and tmp are 16-aligned (ls_output is
   aligned(16) as of b35, fuse_rows always was), so the loads and the
   store are aligned quads; the width is a multiple of 4 in practice
   (320), the tail runs scalar. */
static inline void blit_blend_rows_vec(const uint32_t *row0, const uint32_t *row1,
	uint32_t *tmp, uint32_t width, int w256)
{
	uint32_t x;

	for (x = 0; x + 4 <= width; x += 4)
	{
		vec_uint4 a = *(const vec_uint4 *)(row0 + x);
		vec_uint4 b = *(const vec_uint4 *)(row1 + x);

		*(vec_uint4 *)(tmp + x) = blit_lerp_vec(a, b, w256);
	}
	for (; x < width; x++)
		tmp[x] = blit_lerp_px(row0[x], row1[x], w256);
}

/* b33: the deferred blit with bilinear filtering (Circle). Same inputs as
   dma_blit_chunk, but each output row is a bilinear sample of the source:
   the vertical blend of two source rows (one weight per output row) into a
   tmp row, then the horizontal expand of tmp. The chunk fetched rows_out+2
   source rows: the row BEFORE the chunk (the first output row's vertical
   blend reads it — centered sampling starts half a source pixel before
   the chunk) and the row AFTER it (the last output row's blend); the chunk
   is 6 source rows so the fetch stays 8 rows (under the 16 KB MFC cap)
   and ls_output needs no extra row. tmp (width px) + the output row
   (width*scale px) share fuse_rows: 320 + 1280 = 1600 u32 of its 1664
   (dma_blit_prev_band falls back to the nearest chunk when the game is
   wider than that). One put per output row, waited like the nearest path
   (b23). fetch_start is the first fetched row (chunk-1, or 0 for the
   frame's first chunk); rows_fetch is the fetched row count, for the
   edge clamps (the last chunk's fetch is cut short at HEIGHT).
   b34: the horizontal expand loops over SOURCE pixels, not output
   pixels — output ox = S*x + k samples the source at
   sx = x + (2k+1-S)/(2S), so the S outputs of one source pixel use
   fixed per-k weights (the pair is (x-1, x) when 2k+1 < S, (x, x+1)
   otherwise), precomputed once below. The b33 version divided per
   output pixel (two divisions each — and the SPU has no divide
   instruction), which cost ~18 ms a frame. */
static void dma_blit_chunk_filter(int chunk, int rows_out, int fetch_start, int rows_fetch)
{
	uint32_t scale = desc.blit_scale;
	uint32_t width = desc.width;
	uint32_t *tmp = (uint32_t *)fuse_rows;
	uint32_t *blit_row = tmp + width;
	int kw256[4];	/* weight toward the second tap, 0..256, per k */
	int kprev[4];	/* 1 = the pair is (x-1, x), 0 = (x, x+1) */
	int k;
	int oy;

	/* the per-k weights depend only on the scale: at most 4 divisions
	   per chunk, not one per output pixel. */
	for (k = 0; k < (int)scale; k++)
	{
		int d = 2 * k + 1 - (int)scale;

		if (d < 0)
		{
			kprev[k] = 1;
			kw256[k] = (d + 2 * (int)scale) * 256 / (2 * (int)scale);
		}
		else
		{
			kprev[k] = 0;
			kw256[k] = d * 256 / (2 * (int)scale);
		}
	}

	for (oy = chunk * (int)scale; oy < (chunk + rows_out) * (int)scale; oy++)
	{
		int num = 2 * oy + 1 - (int)scale, den = 2 * (int)scale;
		int fy = num / den, fv_num = num - fy * den;
		int fy1, screen;
		int w256;

		/* floor for the negative top edge (C truncates toward 0). */
		if (num < 0)
		{
			fy = -1;
			fv_num = num + den;
		}
		/* the chunk fetched [fetch_start, fetch_start+rows_fetch):
		   clamp the blend rows into it (fv 0 = the edge row itself). */
		if (fy < fetch_start)
		{
			fy = fetch_start;
			fv_num = 0;
		}
		if (fy > fetch_start + rows_fetch - 1)
		{
			fy = fetch_start + rows_fetch - 1;
			fv_num = 0;
		}
		fy1 = fy + 1;
		if (fy1 > fetch_start + rows_fetch - 1)
		{
			fy1 = fy;
			fv_num = 0;
		}
		w256 = fv_num * 256 / den;
		for (screen = 0; screen < SCREENS; screen++)
		{
			uint32_t xoff = desc.blit_x0;
			int s;

			if (!desc.display_enabled[screen])
				continue;
			for (s = 0; s < screen; s++)
				if (desc.display_enabled[s])
					xoff += width * scale;
			/* the vertical blend, one weight for the whole row. */
			{
				const uint32_t *row0 = ls_output[screen][fy - fetch_start];
				const uint32_t *row1 = ls_output[screen][fy1 - fetch_start];

#ifdef __SPU__
				blit_blend_rows_vec(row0, row1, tmp, width, w256);
#else
				for (uint32_t x = 0; x < width; x++)
					tmp[x] = blit_lerp_px(row0[x], row1[x], w256);
#endif
			}
			/* the horizontal expand, one lerp per output pixel and no
			   division: the S outputs of source pixel x use the
			   precomputed per-k weights (see the function header). */
#ifdef __SPU__
			{
				uint32_t vec_end = (width - 8) & ~3u;
				uint32_t tail0 = vec_end + 4;

				if (tail0 < 4)
					tail0 = 4;
				blit_expand_scalar(tmp, blit_row, width, scale, kw256, kprev, 0, 4);
				blit_expand_vec(tmp, blit_row, width, scale, kw256, kprev);
				blit_expand_scalar(tmp, blit_row, width, scale, kw256, kprev, tail0, width);
			}
#else
			blit_expand_scalar(tmp, blit_row, width, scale, kw256, kprev, 0, width);
#endif
			{
				uint64_t ea = desc.display_ea +
					(uint64_t)(desc.blit_y0 + (uint32_t)oy) * (uint64_t)desc.display_pitch +
					(uint64_t)xoff * 4;

				dma_put(blit_row, ea, width * scale * 4);
			}
			/* b23: the MFC reads the LS source asynchronously — blit_row
			   must not be overwritten before this row's put completes. */
			dma_wait_out();
		}
	}
	dma_wait_out();
}

/* b24: the deferred blit — the previous frame's band, already in video.frame
   (frame_ea), into the buffer the PPU just flipped to (display_ea). The
   previous frame's rows are DMA'd from frame_ea into ls_output (the render's
   output scratch, dead before the render starts), then dma_blit_chunk's
   expand+put runs for each 8-row chunk. This runs at the start of the
   invocation, before the render overwrites video.frame — and, crucially,
   AFTER the PPU's flip queued display_ea, while the display still shows the
   other buffer: the SPU never writes a buffer the display is scanning. The
   blit is ~50 us per SPU (a few 13 KB gets + the scaled puts), far inside
   the vsync window. No-op when there is no previous frame (has_prev 0) or
   the blit is off (scale 0). b33: with desc.blit_filter the chunk is 6
   source rows (fetch 8: the row before + the row after the chunk, both
   read by the centered sampling) and dma_blit_chunk_filter samples
   bilinear; the filter costs ~1 ms of SPU time (parallel with the PPU's
   logic+sound) and 0 us of PPU blit — against the RSX path's ~5 ms of
   PPU time in b32. */
static void dma_blit_prev_band(void)
{
	int chunk;
	int filter = 0;
	int step;

	if (!desc.has_prev || desc.blit_scale == 0)
		return;
	/* the bilinear chunk needs tmp + the output row in fuse_rows
	   (width*(scale+1) u32s of its 1664); wider than that, the nearest
	   chunk runs instead (the game is 320 wide, so this never triggers
	   here — it is the guard for a wider mode). */
	filter = desc.blit_filter && (uint32_t)desc.width * (desc.blit_scale + 1) <= 1664;
	step = filter ? 6 : 8;
	for (chunk = (int)desc.y0; chunk < (int)desc.y1; chunk += step)
	{
		const int rows_out = (int)desc.y1 - chunk < step ? (int)desc.y1 - chunk : step;
		int fetch_start = chunk;
		int rows_fetch = rows_out;
		int screen;

		if (filter)
		{
			/* one row before the chunk (the first output row's blend)
			   + one after (the last's): 8 rows for 6 output rows. */
			fetch_start = chunk > 0 ? chunk - 1 : 0;
			rows_fetch = 8;
		}
		if (fetch_start + rows_fetch > HEIGHT)
			rows_fetch = HEIGHT - fetch_start;
		for (screen = 0; screen < SCREENS; screen++)
		{
			if (!desc.display_enabled[screen])
				continue;
			/* the previous frame's rows, same layout dma_output_chunk
			   writes: per-screen planes, HEIGHT*WIDTH*4 apart, rows
			   WIDTH*4 apart. One get per screen (8*416*4 = 13,312 B,
			   under the 16 KB MFC cap). */
			dma_get(ls_output[screen], desc.frame_ea + (uint64_t)screen * (uint64_t)HEIGHT * WIDTH * 4 +
				(uint64_t)fetch_start * WIDTH * 4, (uint32_t)rows_fetch * WIDTH * 4);
		}
		dma_wait_in();
		if (filter)
			dma_blit_chunk_filter(chunk, rows_out, fetch_start, rows_fetch);
		else
			dma_blit_chunk(chunk, rows_out);
	}
}

/* s32_video_draw_frame_fused, for this SPU's band [desc.y0, desc.y1): the same rows, the same
   layers, the same mix — 8 rows at a time, each chunk DMA'd out before the next starts.
   Returns an SPU_VIDEO_ERR_* code (0 = clean). The inputs-ready flag goes out after the
   band's inputs are all in LS, before the first chunk renders; main() sets done after
   this returns, whatever it returns. */
static int spu_video_render_band(void)
{
	int drawn;
	bool any = false;
	int err;

	/* the page map starts empty (0xFF = not present); slot 0 is the register page */
	memset(desc.vram_page_map, 0xff, sizeof(desc.vram_page_map));
	next_vram_slot = 1;
	gather_miss = 0;
	ctl.pages_used = 0;
	ctl.tile_strips = 0;
	ctl.text_strips = 0;
	ctl.chunks = 0;
	dma_get(&ls_vram[0], desc.vram_ea + 127u * 1024, 1024);
	dma_wait_in();
	desc.vram_page_map[127] = 0;
	trace_stage(4, 0);

	/* the mixer regs, one get; the full palette is 64 KB and one DMA caps at
	   16 KB (SPU_DESIGN.md 0), so four 16 KB gets. A single 64 KB get (b14)
	   is dropped by the MFC, its tag never completes, and the SPU hangs
	   before inputs-ready. */
	dma_get(ls_mixer, desc.mixer_ea, sizeof(ls_mixer));
	{
		int screen;

		_Static_assert(sizeof(ls_palette) == 4 * 16384, "palette is 4 x 16 KB DMAs");
		for (screen = 0; screen < SCREENS; screen++)
		{
			if (!desc.display_enabled[screen])
				continue;
			dma_get(&ls_palette[screen][0],
				desc.palette_ea + (uint64_t)screen * 32768u, 16384);
			dma_get(&ls_palette[screen][0x2000],
				desc.palette_ea + (uint64_t)screen * 32768u + 16384u, 16384);
		}
	}
	dma_wait_in();
	trace_stage(5, 0);

	{
		const bool hw_wide = bit(video_register(0x00), 15);
		const int width = (desc.wide_mode || hw_wide) ? 416 : 320;

		wide_pad_px = (desc.wide_mode && !hw_wide) ? 48 : 0;
		visible.left = 0;
		visible.right = width - 1;
		visible.top = 0;
		visible.bottom = HEIGHT - 1;
	}
	for (int screen = 0; screen < SCREENS; screen++)
		if (desc.display_enabled[screen])
			any = true;
	if (!any)
	{
		ctl.inputs_ready = ctl.seq;
		dma_put_ctl();
		return SPU_VIDEO_ERR_NO_DISPLAY;
	}

	drawn = fused_layers_setup(spu_zoom, spu_scroll, &spu_text, &spu_bitmap, &spu_backdrop);
	for (int screen = 0; screen < SCREENS; screen++)
		if (desc.display_enabled[screen])
			mix_setup(screen, drawn, &spu_states[screen]);

	/* mix_setup starts sprite_y at the frame's first row (top, or bottom when flipped) — but this SPU
	   renders only its band [y0, y1), so the sprite row for the band's first output row is y0 (or
	   HEIGHT-1-y0 flipped). Without this, mix_row indexes the sprite rows y0 rows off for every band
	   but the first (b16: SPU 1-5 read from before ls_sprites — garbage sprite pixels on 5/6 of the
	   frame). sprite_dy is already set by mix_setup; only the start needs the band offset. */
	for (int screen = 0; screen < SCREENS; screen++)
		if (desc.display_enabled[screen])
			spu_states[screen].sprite_y = bit(spu_states[screen].sprite_flips, 1) ?
				(int)visible.bottom - (int)desc.y0 : (int)visible.top + (int)desc.y0;

	if (collect_vram_pages(drawn) != 0)
		return SPU_VIDEO_ERR_PAGES;
	dma_wait_in();
	ctl.pages_used = (uint32_t)next_vram_slot;

	/* the band's text characters, before the handshake (Slice 2): their bytes live
	   in VRAM, so gathering them per row during the render would race the game's
	   VRAM writes. An error here returns before inputs-ready; main() still sets
	   done, so the PPU's inputs wait (which also accepts done) ends and the error
	   is reported at the next frame_shown like any other render error. */
	if ((err = gather_band_text_strips(drawn)) != 0)
		return err;
	trace_stage(6, 0);

	/* all band inputs are in LS: the game may write VRAM/palette from here on */
	ctl.inputs_ready = ctl.seq;
	dma_put_ctl();
	trace_stage(7, 0);

	/* b25: deferred blit of the previous frame, after the handshake so
	   the PPU's inputs wait ends here — and before the chunk loop, which
	   overwrites video.frame. Safe here: the blit reads video.frame and
	   writes the RSX display buffer, independent of the inputs DMA
	   (VRAM/palette), and nothing above writes ls_output. */
	dma_blit_prev_band();

	for (int chunk = (int)desc.y0; chunk < (int)desc.y1; chunk += 8)
	{
		const int rows = (int)desc.y1 - chunk < 8 ? (int)desc.y1 - chunk : 8;
		/* the sprite rows this chunk's output rows read: without the flip they are the
		   chunk's own rows; with it they are the mirror rows at the other end of the
		   frame (sprite_y runs bottom-up while y runs top-down). Same bit mix_setup
		   reads for sprite_y / sprite_dy, from the same descriptor byte. */
		const int sprite_base = bit(desc.sprite_control_latched_2, 1) ? HEIGHT - 1 - (chunk + rows - 1) : chunk;

		dma_sprite_rows(sprite_base, rows);
		for (int screen = 0; screen < SCREENS; screen++)
		{
			/* b18: only an enabled screen's chunk pointers are set — a
			   hidden screen's mix_row is gated, so its state is never
			   read; leaving it unset keeps the skip complete. */
			if (!desc.display_enabled[screen])
				continue;
			spu_states[screen].sprite_rows = ls_sprites[screen][0];
			spu_states[screen].sprite_base = sprite_base;
			spu_states[screen].out_base = ls_output[screen][0];
			spu_states[screen].out_y0 = chunk;
		}
		if ((err = gather_and_fetch_row(chunk, drawn, 0)) != 0)
			return err;
		for (int y = chunk; y < chunk + rows; y++)
		{
			const uint16_t *layer_rows[LAYERS];
			const int cur = (y - chunk) & 1;

			wait_tag((unsigned)(DMA_TAG_TILE0 + cur));
			cur_tile_strips = ls_tile_strips[cur];
			if (drawn & (1 << LAYER_NBG0))
				zoomed_row_into(&spu_zoom[0], y, fuse_rows[LAYER_NBG0]);
			if (drawn & (1 << LAYER_NBG1))
				zoomed_row_into(&spu_zoom[1], y, fuse_rows[LAYER_NBG1]);
			if (drawn & (1 << LAYER_NBG2))
				scrolled_row_into(&spu_scroll[0], y, fuse_rows[LAYER_NBG2]);
			if (drawn & (1 << LAYER_NBG3))
				scrolled_row_into(&spu_scroll[1], y, fuse_rows[LAYER_NBG3]);
			/* Tile layers for row y are finished: kick next row's tile strip DMA
			   so it overlaps with text/bitmap/backdrop and both screens' mix_row. */
			if (y + 1 < chunk + rows)
			{
				if ((err = gather_and_fetch_row(y + 1, drawn, cur ^ 1)) != 0)
					return err;
			}
			if (drawn & (1 << LAYER_TEXT))
				text_row_into(&spu_text, y, fuse_rows[LAYER_TEXT]);
			if (drawn & (1 << LAYER_BITMAP))
				bitmap_row_into(&spu_bitmap, y, fuse_rows[LAYER_BITMAP]);
			backdrop_row_into(&spu_backdrop, y, fuse_rows[LAYER_BACKDROP]);
			for (int index = LAYER_TEXT; index <= LAYER_BITMAP; index++)
				layer_rows[index] = fuse_rows[index];
			layer_rows[LAYER_BACKDROP] = fuse_rows[LAYER_BACKDROP];
			for (int screen = 0; screen < SCREENS; screen++)
				if (desc.display_enabled[screen])
					mix_row(&spu_states[screen], screen, y, layer_rows);
		}
		dma_output_chunk(chunk, rows);
		/* b24: no fused blit any more — the frame is blitted by the NEXT
		   invocation's deferred blit (dma_blit_prev_band), after the PPU's
		   flip queued its buffer. Blitting here wrote the back buffer while
		   the display still showed it (tearing). */
		ctl.chunks++;
	}
	if (gather_miss)
		return SPU_VIDEO_ERR_GATHER_MISS;
	return SPU_VIDEO_OK;
}

/* SPU entry: wait on signal 1, DMA the control block in (arg0 = its EA), render the band,
   DMA the block back with done + error + stats, and wait for the next kick. QUIT exits the
   thread (the PPU terminates the group on shutdown, so this is the clean path only).
   The thread arguments arrive as main's parameters in order (arg0..arg3): LV2 loads them
   into $3..$6 at thread start and the SPU crt0 passes $3/$4/$5 to main (crt0.S disassembly:
   _start saves $3/$4/$5 into $80/$81/$82 and restores them as main's arguments). PSL1GHT's
   samples (spudma, spuchain, spuparallel) and the fork's poly_spu_main.c all read the
   descriptor EA from main's FIRST parameter. There is no spe_id parameter: a 3-parameter
   main(spe_id, argp, envp) reads the descriptor from arg1 and the trace EA from arg2 (0) —
   exactly b15's blind trace (trace_ea 0, so trace_stage no-ops) and inputs timeout (the
   control block is DMA'd from the zeroed trace buffer, so inputs_ready is never set in the
   real descriptor). */
extern void spu_thread_exit(int);

int main(unsigned long long arg0, unsigned long long arg1, unsigned long long arg2, unsigned long long arg3)
{
	(void)arg2;
	(void)arg3;
	ctl_ea = arg0;
	/* arg1 is the EA of this SPU's trace slots in main RAM. */
	trace_ea = arg1;
	spu_writech(SPU_WrDec, 0xffffffffu);
	trace_t0 = spu_readch(SPU_RdDec);
	trace_stage(1, 0);
	for (;;)
	{
		unsigned sig = spu_read_signal1();
		unsigned t0;

		(void)sig;
		/* a new kick re-fills the trace from slot 0: the dump then shows the
		   latest frame's progress (slot 0 becomes stage 2, overwriting the
		   one-time stage 1 — which stays visible only if the signal never
		   arrives, exactly the case it diagnoses). */
		trace_next = 0;
		trace_stage(2, sig);
		mfc_get(&ctl, ctl_ea, sizeof(ctl), DMA_TAG_CTL, 0, 0);
		wait_tag(DMA_TAG_CTL);
		trace_stage(3, 0);
		if (ctl.cmd == SPU_VIDEO_CMD_QUIT)
			break;
		ctl.inputs_ready = 0;
		ctl.done = 0;
		ctl.error = 0;
		ctl.pages_used = 0;
		ctl.tile_strips = 0;
		ctl.text_strips = 0;
		ctl.chunks = 0;
		ctl.ticks = 0;
		t0 = spu_readch(SPU_RdDec);
		/* b25: the deferred blit moved into spu_video_render_band(),
		   right after inputs-ready — the PPU's handshake no longer
		   waits for it. */
		ctl.error = (uint32_t)spu_video_render_band();
		if (ctl.error != 0)
			trace_stage(0xe0, ctl.error);
		ctl.ticks = t0 - spu_readch(SPU_RdDec);
		ctl.done = ctl.seq;
		mfc_put(&ctl, ctl_ea, sizeof(ctl), DMA_TAG_CTL, 0, 0);
		wait_tag(DMA_TAG_CTL);
		trace_stage(8, ctl.error);
	}
	spu_thread_exit(0);
	return 0;
}
