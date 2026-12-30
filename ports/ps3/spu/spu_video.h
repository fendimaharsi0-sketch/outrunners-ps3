/**
 *    Name:        spu_video.h
 *    Description: The PPU <-> SPU contract for the OutRunners SPU renderer
 *                 (SPU_DESIGN.md): the band descriptor the PPU writes per
 *                 frame, the control block the SPU DMAs in and out, and the
 *                 sizes the LS budget (design section 4) is built on.
 *    Version:     0.1.0 (Slice 1 — one SPU, band 0, comparison mode)
 *    Created:     24-11-2026
 *
 *    license:BSD-3-Clause
 *
 *    Compiled by both ppu-gcc (ports/ps3/spu_video.c) and spu-gcc
 *    (ports/ps3/spu/video_spu.c): plain C, no platform headers. The layout
 *    is fixed — the PPU writes the descriptor fields, the SPU DMAs the whole
 *    control block in, works, and DMAs it back with the flags and stats
 *    filled in. Keep the struct a multiple of 16 bytes (DMA) and every
 *    effective address the PPU puts in it below 4 GB (the DMA list holds
 *    only the low 32 bits of an address).
 */

#ifndef SPU_VIDEO_H
#define SPU_VIDEO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SPU_VIDEO_WIDTH    416                 /* S32_VIDEO_MAX_WIDTH */
#define SPU_VIDEO_HEIGHT   224                 /* S32_VIDEO_HEIGHT */
#define SPU_VIDEO_SCREENS  2                   /* S32_SCREENS */

/* Slice 1 renders band 0 only: rows [0, 37), the first band of the 6-way
   split (37, 37, 38, 37, 38, 37). The PPU still renders the whole frame. */
#define SPU_VIDEO_BAND_Y0  0
#define SPU_VIDEO_BAND_Y1  37

/* LS budget (SPU_DESIGN.md section 4, sized by the host measurement
   2026-11-24: 25 VRAM pages, 640 tile-row strips, 16 text chars per
   8-row chunk over 600 attract-mode frames; analytic worsts: 42 pages,
   832 strips, 512 chars): */
#define SPU_VIDEO_VRAM_PAGES   48              /* 48 KB: analytic worst 42 */
#define SPU_VIDEO_TILE_STRIPS  1024            /* 16 KB: analytic worst 832 */
#define SPU_VIDEO_TEXT_STRIPS  512             /* 16 KB: absolute max 512 */
#define SPU_VIDEO_CHUNK_ROWS   8               /* rows per DMA/render chunk */

/* The SPU's commands (ctl.cmd) */
enum
{
	SPU_VIDEO_CMD_RENDER = 0,
	SPU_VIDEO_CMD_QUIT = 1
};

/* The SPU's error codes (ctl.error): 0 is a clean render */
enum
{
	SPU_VIDEO_OK = 0,
	SPU_VIDEO_ERR_PAGES = 1,        /* the band's VRAM pages exceed the page map */
	SPU_VIDEO_ERR_TILE_STRIPS = 2,  /* a chunk's tile strips exceed the strip buffer */
	SPU_VIDEO_ERR_TEXT_STRIPS = 3,  /* a chunk's text characters exceed the strip buffer */
	SPU_VIDEO_ERR_NO_DISPLAY = 4,   /* neither screen enabled: nothing to render */
	SPU_VIDEO_ERR_GATHER_MISS = 5   /* the render needed a strip the gather missed */
};

/* ---- the PPU -> SPU descriptor (one per band, written by the PPU per frame) ---- */

typedef struct spu_video_desc
{
	uint32_t width;             /* 320 or 416 */
	uint32_t y0, y1;            /* the band: rows [y0, y1) this SPU renders */
	uint32_t tile_count;        /* video.graphics.tile_count (0x8000) */
	uint32_t tilebank_external; /* s32_board.tilebank_external */
	uint32_t frame_no;          /* the PPU frame this band belongs to */
	uint8_t sprite_control_latched_2;   /* s32_board.sprite_control_latched[2] */
	uint8_t display_enabled[SPU_VIDEO_SCREENS];  /* s32_display_enabled(screen) */
	uint8_t shown_sprites;      /* video.shown_sprites: which sprite buffer to DMA from */
	uint8_t wide_mode;          /* 1 = centered 416x224 wide-FOV (48 px extra left & right) */
	/* main-RAM addresses (all below 4 GB; the DMA list holds only low 32 bits) */
	uint64_t tile_pens_ea;      /* the repacked tile pens (8 MB contiguous) */
	uint64_t vram_ea;           /* s32_board.video_ram */
	uint64_t palette_ea;        /* s32_board.palette */
	uint64_t mixer_ea;          /* s32_board.mixer */
	uint64_t sprites_ea;        /* video.sprites */
	uint64_t frame_ea;          /* the SPU's output buffer (NOT video.frame) */
	/* b24: the deferred SPU blit. The SPU no longer blits a frame while it
	   renders it (b22/b23 wrote the back buffer while the display still
	   showed it — the flip only queues the switch for the next vsync, so
	   the SPU overwrote the displayed buffer: tearing at random scanout
	   positions, worse than a PC because the SPU spreads its writes over
	   ~12 ms). Instead each invocation blits the PREVIOUS frame first:
	   the previous frame's band, already in video.frame (frame_ea), into
	   display_ea — the buffer the PPU just flipped to at this frame_shown,
	   while the display still shows the other buffer — and only then renders
	   the current frame into video.frame. display_ea is therefore the buffer
	   just flipped to (Video_buffer[Video_currentBuffer] before the flip,
	   i.e. [Video_currentBuffer ^ 1] after it), NOT the back buffer. The
	   display buffer is RSX local memory (Tiny3D's Video_buffer[]), which
	   the SPU reaches by MFC put to its effective address — NotDC's spe_pix
	   does exactly this (texture decode + framebuffer convert "by DMA
	   straight into RSX memory"). The PPU fills these from the same geometry
	   blit_frame uses, so the bytes the SPU writes are the bytes the PPU
	   blit wrote. has_prev is 0 on the first frame / after a fallback (no
	   previous SPU frame to blit); scale 0 disables the SPU blit (the PPU
	   blits instead). The regular mfc_put takes a full 64-bit EA, so the
	   4 GB limit (DMA-list transfers only) does not apply here. display_ea /
	   pitch / x0 are 16-byte aligned (the PPU validates at launch); scale
	   is 1..4. Edge cases: the blit uses this invocation's width and
	   display_enabled (the current frame's), so a mode/width change between
	   frames mis-blits one frame; a launch skipped for a blanked screen
	   (no screen enabled) skips one frame at the transition. */
	uint64_t display_ea;        /* the buffer just flipped to (b24: prev frame's target) */
	uint32_t display_pitch;     /* Video_pitch, bytes per display row */
	uint32_t blit_scale;        /* integer scale, 0 = no SPU blit */
	uint32_t blit_x0;           /* first displayed column, pixels */
	uint32_t blit_y0;           /* first displayed row, pixels */
	uint32_t blit_dw;           /* displayed width (total * scale), pixels */
	uint32_t has_prev;          /* b24: 1 = blit the previous frame first, 0 = render only */
	uint32_t blit_filter;       /* b33: 1 = the deferred blit samples bilinear, 0 = nearest */
	uint32_t _pad3[3];          /* keep the descriptor a multiple of 16 bytes */
	/* VRAM 1KB page -> slot in ls_vram, 0xFF = not present. The SPU fills
	   this itself (it collects the band's pages from the register page);
	   the PPU leaves it zeroed. */
	uint8_t vram_page_map[128];
} spu_video_desc;

/* ---- the control block: descriptor + flags + stats, DMA'd both ways ---- */

typedef struct spu_video_ctl
{
	spu_video_desc desc;
	uint32_t cmd;               /* SPU_VIDEO_CMD_* */
	uint32_t seq;               /* the kick's sequence number (stale-flag guard) */
	volatile uint32_t inputs_ready;     /* SPU writes seq: all band inputs are in LS */
	volatile uint32_t done;             /* SPU writes seq: band rendered, output DMA'd */
	uint32_t error;             /* SPU_VIDEO_* */
	uint32_t pages_used;        /* VRAM pages the band collected */
	uint32_t tile_strips;       /* max tile-row strips in a chunk this band */
	uint32_t text_strips;       /* max text characters in a chunk this band */
	uint32_t chunks;            /* chunks rendered this band */
	uint32_t ticks;             /* SPU decrementer ticks for the render */
	uint32_t _pad2[2];
} spu_video_ctl;

/* DMA moves these whole: both structs must stay multiples of 16 bytes. */
_Static_assert(sizeof(spu_video_desc) % 16 == 0, "desc must be a multiple of 16");
_Static_assert(sizeof(spu_video_ctl) % 16 == 0, "ctl must be a multiple of 16");

#endif
