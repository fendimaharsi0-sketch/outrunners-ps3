/**
 *    Name:        spu_render.h
 *    Description: The PPU side of the OutRunners SPU renderer, Slice 2.
 *    Version:     0.2.0 (Slice 2 — six SPUs, P2 deferred blit)
 *    Created:     24-11-2026
 *
 *    license:BSD-3-Clause
 *
 *    Six SPUs render the frame in row bands ([0,37), [37,74), [74,112),
 *    [112,149), [149,187), [187,224) — the design's split, computed from the
 *    live SPU count), both screens each, straight into video.frame, one frame
 *    behind the game (P2 deferred blit). The PPU draw is off in the normal
 *    path and stays only as the fallback. The displayed frame is the SPU's;
 *    correctness is proven by the per-frame hash, not by a memcmp (Slice 1's
 *    comparison mode is gone: there is no PPU frame to compare against any
 *    more, and the hash against the host baseline is the stronger check).
 *
 *    The frame_shown pipeline (main.c drives it, in this order):
 *      ready(frame_no)  — finish the in-flight frame: wait for all six dones
 *                          (bounded), hash it, decide what main.c presents.
 *      main.c blits + flips the presented frame (SPU's, or a PPU-drawn
 *                          fallback), then records the fallback frame's hash.
 *      launch(frame_no) — kick all six SPUs for this frame, snapshot the
 *                          sprite buffer first, wait for inputs-ready.
 *    A launch only ever happens after the previous kick's done flags were
 *    observed: the SPU DMAs the control block back with done, so overwriting
 *    a descriptor before that would let the stale put-back clobber the new
 *    one. The busy[] flags enforce it; a still-busy SPU means drain mode
 *    (PPU draws, no launch) until it finishes or the path is disabled.
 */
#ifndef SPU_RENDER_H
#define SPU_RENDER_H

#include <stdbool.h>
#include <stdint.h>

/* What main.c should present at this frame_shown. */
typedef enum
{
	SPU_PRESENT_SPU,     /* the SPU's in-flight frame is done: blit video.frame */
	SPU_PRESENT_PPU,     /* fallback: PPU must draw this frame, then blit */
	SPU_PRESENT_NOTHING  /* first frame / recovering: no blit, no flip */
} spu_present_t;

/* Start the SPU path (repack, alignments, thread group, hash file). Returns
   true when the SPUs are live. Safe to call once, after assets_load +
   s32_video_init_graphics. On failure it logs and returns false — the game
   runs PPU-only. */
bool spu_render_init(void);

/* Is the SPU path live (started, and not disabled after repeated failures)? */
bool spu_render_active(void);

/* Finish the in-flight frame (wait dones bounded, hash it, count failures)
   and say what main.c should present. Call once per frame, at the start of
   on_frame_shown. frame_no is the index of the frame_shown call. */
spu_present_t spu_render_frame_ready(int frame_no);

/* Kick all six SPUs for this frame (snapshot sprites, write the six band
   descriptors from the current state, wait for inputs-ready). Call once per
   frame, after the blit + flip. Returns false when nothing was launched
   (path off, draining, one launch skipped after a fallback, or the inputs
   wait timed out and the path was disabled — in that last case main.c must
   PPU-draw this frame and present it). */
bool spu_render_frame_launch(int frame_no);

/* Hash the PPU-drawn frame and append its line to the hash file. Call after
   the PPU draw + blit + flip, for every displayed PPU frame — including in
   pure PPU mode, when the SPU never started: those frames ARE the 600-frame
   comparison record. */
void spu_render_record_ppu_frame(int frame_no);

/* One heartbeat summary line (every 60 frames, called by main.c after the
   launch): last completed frame + hash, frame period, blit time, per-SPU
   render ticks + done offsets, fallback/timeout/error totals. */
void spu_render_log_periodic(int frame_no, uint64_t frame_us, uint64_t blit_us);

/* Stop the SPU thread group and free the repack + control blocks + hash
   file. Call after program_run returns. Safe when the SPU path never
   started. */
void spu_render_shutdown(void);

/* b22 (b24: deferred): whether the SPU will blit the last completed frame
   (set by frame_ready from the blit geometry validation — the SPU blits it
   at the start of the next invocation, into the buffer just flipped to).
   main.c skips blit_frame when this is true. */
bool spu_render_frame_blitted(void);

/* b22: the blit geometry, shared by the PPU blit (blit_frame in main.c) and
   the SPU blit (the launch descriptor): integer scale, first displayed
   column/row, and displayed width, all in display pixels. */
void spu_render_blit_geom(int *scale, int *x0, int *y0, int *dw);
void spu_render_fit_geom(int *x0, int *y0, int *dw, int *dh);

/* b18 display mode: which screens the port shows. 0 = both screens (the
   default, pre-b18 behavior), 1 = screen 0 only (player 1), 2 = screen 1
   only (player 2 / the attract screen). The hidden screen's game logic
   still runs; only its rendering is skipped — SPU mix + sprite DMA +
   output DMA, PPU blit + sprite snapshot + hash. The mode is a plain
   port-layer static: it resets to dual on every boot and is never saved. */
void spu_render_set_display_mode(int mode);

/* b27: the in-game XMB menu (PS button) is open. While it is, frame_ready
   reports the pipe frame as NOT SPU-blitted, so main.c presents it with
   the PPU blit instead: the PPU writes the back buffer BEFORE the flip
   and the system then draws the menu over the flipped frame, while the
   SPU's deferred blit — an MFC put into the just-flipped buffer AFTER
   the flip — would paint game pixels over the menu. The SPUs keep
   rendering into video.frame; only the display write is suppressed.
   Call once per frame from main.c (it reads tiny3d_MenuActive). */
void spu_render_set_xmb_open(bool open);

/* b30: the RSX bilinear filter is on. Same suppression as xmb_open: while
   it is, frame_ready reports the pipe frame as NOT SPU-blitted, so main.c
   presents it with the RSX textured quad instead — the SPU must not also
   write the frame into the display buffer. */
void spu_render_set_filter(bool on);
void spu_render_set_rsx_present(bool on);
void spu_render_set_widescreen(bool on);
bool spu_render_widescreen(void);

int spu_render_display_mode(void);
bool spu_render_screen_shown(int screen);

#endif
