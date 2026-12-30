/**
 *    Name:        main.c
 *    Description: OutRunners on PS3 (PSL1GHT + Tiny3D): the same game and
 *                 board as ports/sdl2, with the SDL2 window replaced by a
 *                 direct blit into Tiny3D's back display buffer, cellAudio
 *                 for the sound, cellPad for the controls and
 *                 sysGetCurrentTime for the frame pace. Draft port.
 *
 *    license:BSD-3-Clause
 *
 *    The game (src/) and the board (runtime/) run as they are: this file only
 *    wraps them, following ports/sdl2/main.c hook for hook. When VBLANK
 *    starts, six SPUs render both screens into video.frame (one frame
 *    behind the game — P2 deferred blit, Slice 2), and the port blits the
 *    finished frame side by side into the back display buffer (no vertices,
 *    no texture, no draw commands: b6 proved Tiny3D's vertex path wedges
 *    the box, b7 proved Clear + Flip alone runs at full frame rate); when
 *    the board reads the controls the port hands it the two pads; when the
 *    game finishes a frame the port resamples the frame's sound (55555 Hz)
 *    to the 48 kHz audio port and waits for the frame's time (60 a second)
 *    to pass. The PPU draw runs only if the SPUs fail (fallback).
 *
 *    Assets: /dev_hdd0/game/OUTR00001/USRDIR/assets (extract_assets.py's
 *    output from the player's own MAME orunners ROM set; nothing of the ROM
 *    is in the executable). Saves beside them: orunners.eeprom,
 *    orunners.bookkeeping.
 *
 *    Controls (PS1-era style; per player, player 2 on the second pad):
 *      left stick X or D-pad  the wheel (stick analog, D-pad full lock)
 *      Cross / R2             gas (full / analog)  Square / L2   brake (full / analog)
 *      R1 / L1                shift up / down
 *      Start                  start            Select   coin
 *      L3 (player 1)          service          R3 (player 1)  test (operator menu)
 *      Start + Select         open / close Quick Menu (either player)
 *      Triangle               display mode: screen 1 / screen 2 / dual (b18, both players since b36)
 *      Circle (player 1)      filter: off / bilinear / crt-flat / crt-curve / scanline
 */
#include "s32/machine.h"
#include "s32/program.h"
#include "s32/video.h"
#include "sound/chips.h"
#include "game/assets.h"
#include "spu_render.h"
#include "rom_provision.h"
#include "quick_menu_font.h"

#include <tiny3d.h>
#include <io/pad.h>
#include <audio/audio.h>
#include <sys/systime.h>
#include <sys/thread.h>
#include <sys/event_queue.h>
#include <lv2/thread.h>
#include <sysutil/sysutil.h>
#include <sysutil/video.h>

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TITLE               "OutRunners"
#define PLAYERS             2
#define APPID               "OUTR00001"
#define ASSETS_DIR          "/dev_hdd0/game/" APPID "/USRDIR/assets"
#define EEPROM_PATH         "/dev_hdd0/game/" APPID "/USRDIR/orunners.eeprom"
#define BACKUP_RAM_PATH     "/dev_hdd0/game/" APPID "/USRDIR/orunners.bookkeeping"

#ifndef BUILD_TAG
#define BUILD_TAG "dev"    /* set by ports/ps3/Makefile: -DBUILD_TAG */
#endif

#define WHEEL_LEFT          0x10       /* the wheel's travel, as MAME has it */
#define WHEEL_CENTRE        0x80
#define WHEEL_RIGHT         0xf0
#define STICK_DEAD_ZONE     8
#define BACKUP_RAM_START    0x1f00     /* what the game keeps of the sound board's RAM: 701F00-701FF9 */
#define BACKUP_RAM_SIZE     0xfa

/* the sound: the mix at 55555 Hz (8 MHz / 144), the PS3 audio port at 48 kHz */
#define SRC_RATE            55555.55555555555
#define DST_RATE            48000.0
#define AUDIO_BLOCKS        8
#define SRC_RING_FRAMES     8192       /* source frames waiting to be resampled */
#define AUDIO_TARGET        (SRC_RING_FRAMES / 4) /* aim for ~46 ms buffered */
#define AUDIO_AHEAD         4          /* port blocks between play and write position */

static padData pads[PLAYERS];
static uint64_t next_frame;            /* system-time us the next frame waits for */

/* b26: the audio is the PCSX-ReARMed fork's ps3/src/audio.c feeder, adapted
   to this game's rate (55555 Hz in, same 48 kHz port out): the game thread
   only appends to the source ring; a feeder thread wakes on each block the
   port consumes, resamples into the port 4 blocks ahead, and keeps the ring
   about a quarter full. That is what the b25 synchronous feed lacked — no
   cushion, a trim measured on a near-empty ring, a window counted per block
   written, and a guard (write_block == readIndex) that compared a block
   number against a pointer (readIndex is the ADDRESS of the live counter,
   samples/audio/audiosync), so it never fired and the feed could overwrite
   the block being played. Slow-down stretch is the fork's: the resample
   step follows the production speed measured over a 96-block window. */
static u32 audio_port;
static int audio_ready;
static int16_t src_ring[SRC_RING_FRAMES][2];
static volatile unsigned audio_rd, audio_wr; /* free-running frame counters */
static volatile int audio_running;
static audioPortConfig audio_pcfg;
static sys_event_queue_t audio_queue;
static sys_ipc_key_t audio_qkey;
static sys_ppu_thread_t audio_thread;
static double audio_pos;           /* fractional read position within the next frame */
static double audio_speed_target = 1.0;
static double audio_speed_now = 1.0;
static unsigned audio_last_w, audio_win_frames, audio_win_blocks;

/* b26: set when the displayed area shrinks (Triangle mode change) or the
   system menu closes — both display buffers are cleared at the next safe
   point in on_frame_shown, so no stale frame survives in the area the new
   mode never writes. */
static int display_clear_pending;

/* Video filter mode (Circle toggle, session-only, default 0 = off/nearest):
   0 = off (nearest, SPU blit)
   1 = bilinear (SPU blit)
   2 = crt-flat (RSX shader POST=2)
   3 = crt-curve (RSX shader POST=1)
   4 = scanline (RSX shader POST=3) */
static int filter_mode;

/* Quick Menu state (Start + Select opens/closes, pauses game cleanly) */
static bool menu_open_requested;
static int menu_cursor;
static int test_pulse_frames;
static int restart_pending;
static void (*real_time_passes)(uint64_t until);
static void time_passes_timed(uint64_t until);

static int filter_to_crt_mode(int mode)
{
	switch (mode)
	{
		case 2: return TINY3D_CRT_FLAT;
		case 3: return TINY3D_CRT_CURVE;
		case 4: return TINY3D_CRT_SCANLINE;
		default: return TINY3D_CRT_OFF;
	}
}

static const char *filter_mode_name(int mode)
{
	switch (mode)
	{
		case 1: return "filter bilinear";
		case 2: return "filter crt-flat";
		case 3: return "filter crt-curve";
		case 4: return "filter scanline";
		default: return "filter off";
	}
}
/* b28: set by the XMB park in on_frame_done when the menu closes; the next
   on_frame_shown drops the parked gap from the slice period. */
static int frame_shown_gap;

static char eeprom_path[] = EEPROM_PATH;
static char backup_ram_path[] = BACKUP_RAM_PATH;
static uint8_t backup_ram_saved[BACKUP_RAM_SIZE];

/* ---- time ---- */

static uint64_t now_us(void)
{
	uint64_t sec, nsec;

	sysGetCurrentTime(&sec, &nsec);
	return sec * 1000000u + nsec / 1000u;
}

/* ---- heartbeat log: one line per boot stage + one per second of play, so a
   hang on a black screen still says where it stopped. Open-append-close per
   line: the bytes are on the HDD even if the machine hangs right after. */
/* public release: one fixed name, overwritten each boot — the b38 suffixed
   names (tag + boot epoch) made a new file per run and spammed the user's
   storage. The fixed name is the one that already worked on hardware (it
   was the b39 fallback). */
static FILE *hb_file = NULL;
static uint32_t hb_calls = 0;

static void hb_flush_at_exit(void)
{
	if (hb_file)
		fflush(hb_file);
}

void ps3_heartbeat(const char *msg)
{
	/* the first line of a run truncates the log, so each run starts fresh
	   and no old log has to be deleted by hand; keep the stream open so
	   periodic lines do not pay fopen/fclose HDD stalls every second. */
	static char path[128];

	if (!hb_file)
	{
		if (path[0] == '\0')
			snprintf(path, sizeof(path), "/dev_hdd0/game/" APPID "/USRDIR/heartbeat.log");
		hb_file = fopen(path, "w");
		if (!hb_file)
			return;
		atexit(hb_flush_at_exit);
	}
	fprintf(hb_file, "%llu %s\n", (unsigned long long)now_us(), msg);
	if (hb_calls < 80 || strstr(msg, "error") || strstr(msg, "timeout") || strstr(msg, "FAIL")
		|| strstr(msg, "mode") || strstr(msg, "xmb") || strstr(msg, "filter")
		|| strstr(msg, "menu") || strstr(msg, "wide") || strstr(msg, "restart")
		|| strstr(msg, "program_run"))
		fflush(hb_file);
	hb_calls++;
}

static void hb_frame(uint64_t frame)
{
	char buf[64];

	snprintf(buf, sizeof(buf), "frame %llu", (unsigned long long)frame);
	ps3_heartbeat(buf);
}

/* one numbered line per stage, first few frames only (no log spam at 60/s) */
static void hb_num(const char *tag, int n)
{
	char buf[64];

	snprintf(buf, sizeof(buf), "%s %d", tag, n);
	ps3_heartbeat(buf);
}

/* ---- files: same bytes as ports/sdl2, low byte first either way ---- */

static void save_eeprom(void)
{
	uint8_t bytes[S32_EEPROM_WORDS * 2];
	FILE *output;

	if (!s32_board.eeprom.dirty)
		return;
	output = fopen(eeprom_path, "wb");
	if (!output)
		return;
	for (int word = 0; word < S32_EEPROM_WORDS; word++)
	{
		bytes[word * 2] = (uint8_t)s32_board.eeprom.data[word];
		bytes[word * 2 + 1] = (uint8_t)(s32_board.eeprom.data[word] >> 8);
	}
	fwrite(bytes, 1, sizeof(bytes), output);
	fclose(output);
	s32_board.eeprom.dirty = false;
}

static void load_eeprom(void)
{
	FILE *input = fopen(eeprom_path, "rb");
	uint8_t bytes[S32_EEPROM_WORDS * 2];

	if (!input)
		return;
	if (fread(bytes, 1, sizeof(bytes), input) == sizeof(bytes))
		for (int word = 0; word < S32_EEPROM_WORDS; word++)
			s32_board.eeprom.data[word] = (uint16_t)(bytes[word * 2] | bytes[word * 2 + 1] << 8);
	fclose(input);
}

static void save_backup_ram(void)
{
	const uint8_t *kept = &s32_board.shared_ram[BACKUP_RAM_START];
	uint8_t bytes[BACKUP_RAM_SIZE];
	uint16_t halfword;
	FILE *output;

	if (memcmp(kept, backup_ram_saved, BACKUP_RAM_SIZE) == 0)
		return;
	output = fopen(backup_ram_path, "wb");
	if (!output)
		return;
	for (int at = 0; at < BACKUP_RAM_SIZE; at += 2)
	{
		memcpy(&halfword, &kept[at], sizeof(halfword));
		bytes[at] = (uint8_t)halfword;
		bytes[at + 1] = (uint8_t)(halfword >> 8);
	}
	if (fwrite(bytes, 1, BACKUP_RAM_SIZE, output) == BACKUP_RAM_SIZE)
		memcpy(backup_ram_saved, kept, BACKUP_RAM_SIZE);
	fclose(output);
}

static void load_backup_ram(void)
{
	FILE *input = fopen(backup_ram_path, "rb");
	uint8_t *kept = &s32_board.shared_ram[BACKUP_RAM_START];
	uint8_t bytes[BACKUP_RAM_SIZE];

	if (!input)
		return;
	if (fread(bytes, 1, sizeof(bytes), input) == sizeof(bytes))
	{
		for (int at = 0; at < BACKUP_RAM_SIZE; at += 2)
		{
			const uint16_t halfword = (uint16_t)(bytes[at] | bytes[at + 1] << 8);
			memcpy(&kept[at], &halfword, sizeof(halfword));
		}
		memcpy(backup_ram_saved, kept, BACKUP_RAM_SIZE);
	}
	fclose(input);
}

/* ---- the picture: both screens blitted straight into the back display buffer ---- */

/* Tiny3D's display buffers, pitch and resolution: plain globals in its
   library, so the port can write the back buffer directly */
extern u32 *Video_buffer[2];
extern int Video_currentBuffer;
extern int Video_pitch;
extern videoResolution Video_Resolution;

/* The blit: both screens side by side into the back display buffer (XRGB,
   0x00RRGGBB per pixel — the same byte order the texture upload used).
   b7 proved the vertex path wedges the box (b6 hung between "polygon 0"
   and "verts 0") while Clear + Flip runs at full frame rate, so no
   vertices, no texture, no draw commands at all, and no tiny3d_Clear
   either: its RSX clear command would run after this write and wipe it.
   Returns the blit duration in us (the row copies, not the flip). */
/* ---- slice instrumentation (b20): one line per 60 frames with the frame's work split (means over
   the window, integer us). logic is the residual: everything inside program_run that is not otherwise
   timed (V60 logic + tasks + input + any PPU fallback draw). The Z80 program is NOT in it: every
   time_passes call is timed by time_passes_timed() into sound. wait includes the frame hash; flip is
   the tiny3d_Flip() call cost, not the vsync wait — that is sleep, which is pacing idle, subtracted
   from the residual, not printed. sound also includes the end-of-frame tail in on_frame_done
   (sound_chips_end_frame + mix + audio push/feed); the time_passes call there is already timed by
   the wrapper, so it is not timed again. */
static uint64_t slice_period_us, slice_sound_us, slice_launch_us, slice_wait_us;
static uint64_t slice_blit_us, slice_flip_us, slice_sleep_us;
static uint64_t slice_n;

static void (*real_time_passes)(uint64_t);
static void time_passes_timed(uint64_t until)
{
	uint64_t t0 = now_us();

	real_time_passes(until);
	slice_sound_us += now_us() - t0;
}

static void flip_timed(void)
{
	uint64_t t0 = now_us();

	tiny3d_Flip();
	slice_flip_us += now_us() - t0;
}

static void slice_emit(int shown_count)
{
	if (slice_n == 0)
		return;
	{
		uint64_t period = slice_period_us / slice_n;
		uint64_t sound = slice_sound_us / slice_n;
		uint64_t launch = slice_launch_us / slice_n;
		uint64_t wait = slice_wait_us / slice_n;
		uint64_t blit = slice_blit_us / slice_n;
		uint64_t flip = slice_flip_us / slice_n;
		uint64_t sleep = slice_sleep_us / slice_n;
		uint64_t other = sound + launch + wait + blit + flip + sleep;
		uint64_t logic = period > other ? period - other : 0;
		/* b22: fps + speed from the SAME 60-frame mean period the slice
		   fields use (not the periodic line's single-frame frame_us, which
		   runs ~2.5 ms above the mean in the b21 log). Integer only:
		   fps10 is tenths of fps, speed is percent of 60 fps. */
		uint64_t fps10 = period ? 10000000ull / period : 0;
		uint64_t speed = fps10 / 6;
		char buf[256];
#ifdef S32_PROFILE_BUS
		uint64_t bus_us = 0, bus_calls = 0, bus_plain = 0, bus_path = 0;

		/* b37-diag: sample-and-clear here, same reset discipline as the
		   other slice accumulators; the means below are per frame. */
		s32_profile_bus_sample(&bus_us, &bus_calls, &bus_plain, &bus_path);
		bus_us /= slice_n;
		bus_calls /= slice_n;
		bus_plain /= slice_n;
		bus_path /= slice_n;
		snprintf(buf, sizeof(buf),
			"slice frame %d logic %lluus sound %lluus launch %lluus wait %lluus blit %lluus flip %lluus bus %lluus calls %llu plain %llu buspath %llu fps %llu.%llu speed %llu%%",
			shown_count,
			(unsigned long long)logic, (unsigned long long)sound,
			(unsigned long long)launch, (unsigned long long)wait,
			(unsigned long long)blit, (unsigned long long)flip,
			(unsigned long long)bus_us, (unsigned long long)bus_calls,
			(unsigned long long)bus_plain, (unsigned long long)bus_path,
			(unsigned long long)(fps10 / 10), (unsigned long long)(fps10 % 10),
			(unsigned long long)speed);
#else
		snprintf(buf, sizeof(buf),
			"slice frame %d logic %lluus sound %lluus launch %lluus wait %lluus blit %lluus flip %lluus fps %llu.%llu speed %llu%%",
			shown_count,
			(unsigned long long)logic, (unsigned long long)sound,
			(unsigned long long)launch, (unsigned long long)wait,
			(unsigned long long)blit, (unsigned long long)flip,
			(unsigned long long)(fps10 / 10), (unsigned long long)(fps10 % 10),
			(unsigned long long)speed);
#endif
		ps3_heartbeat(buf);
	}
	slice_period_us = slice_sound_us = slice_launch_us = slice_wait_us = 0;
	slice_blit_us = slice_flip_us = slice_sleep_us = 0;
	slice_n = 0;
}

static uint64_t blit_frame(int shown_count)
{
	const uint32_t *pixels[2];
	int widths[2];
	int res_w = (int)Video_Resolution.width;
	int res_h = (int)Video_Resolution.height;
	uint64_t t0 = now_us();

	pixels[0] = NULL;
	pixels[1] = NULL;
	/* b18: only the displayed screens are blitted; a hidden screen's plane
	   is stale and nobody reads it. A hidden screen's widths entry stays 0,
	   so the row loop below skips it without a special case. The integer
	   scale and centering come from the shared helper (b22). */
	for (int screen = 0; screen < 2; screen++)
	{
		if (!spu_render_screen_shown(screen))
		{
			widths[screen] = 0;
			continue;
		}
		pixels[screen] = s32_video_frame(screen, &widths[screen]);
	}
	if (shown_count < 3)
	{
		char buf[64];

		snprintf(buf, sizeof(buf), "frame %d w=%d,%d", shown_count, widths[0], widths[1]);
		ps3_heartbeat(buf);
	}
	if (res_w > 0 && res_h > 0)
	{
		int scale, dw, x0, y0;
		u32 *dst = Video_buffer[Video_currentBuffer];
		int pitch32 = Video_pitch / 4;

		/* b22: the geometry comes from the shared helper (the same values
		   the SPU blit gets in its descriptor); the borders were blacked
		   once at init, so no per-buffer memsetting here any more. */
		spu_render_blit_geom(&scale, &x0, &y0, &dw);
		for (int y = 0; y < S32_VIDEO_HEIGHT; y++)
		{
			/* one scaled row, built once, then memcpy'd down: the copy
			   is bus-bound to RSX memory, so wide stores beat scalar */
			u32 row[2048];
			int off = 0;

			for (int screen = 0; screen < 2; screen++)
			{
				for (int x = 0; x < widths[screen]; x++)
				{
					u32 px = pixels[screen][y * S32_VIDEO_MAX_WIDTH + x];

					for (int sx = 0; sx < scale; sx++)
						row[(off + x) * scale + sx] = px;
				}
				off += widths[screen];
			}
			for (int sy = 0; sy < scale; sy++)
				memcpy(dst + (y0 + y * scale + sy) * pitch32 + x0, row,
					(size_t)dw * sizeof(u32));
		}
	}
	return now_us() - t0;
}

static bool is_sdtv_output(void)
{
	/* NTSC 480i/480p (<= 480) and PAL 576i/576p (<= 576) */
	return Video_Resolution.height > 0 && Video_Resolution.height <= 576;
}

static uint64_t present_frame(int shown_count)
{
	int crt_mode = filter_to_crt_mode(filter_mode);

	if (is_sdtv_output())
		return blit_frame(shown_count);

	if (Video_Resolution.width > 0 && Video_Resolution.height > 0)
	{
		int fit_x0, fit_y0, fit_dw, fit_dh;
		int int_scale, int_x0, int_y0, int_dw;
		bool need_rsx_fit;

		spu_render_fit_geom(&fit_x0, &fit_y0, &fit_dw, &fit_dh);
		spu_render_blit_geom(&int_scale, &int_x0, &int_y0, &int_dw);
		need_rsx_fit = (fit_dw != int_dw) || (fit_dh != S32_VIDEO_HEIGHT * int_scale);

		if (crt_mode == TINY3D_CRT_OFF && need_rsx_fit)
			crt_mode = (filter_mode == 1) ? TINY3D_PRESENT_LINEAR : TINY3D_PRESENT_NEAREST;

		if (crt_mode != TINY3D_CRT_OFF)
		{
			const u32 *pixels[2] = { NULL, NULL };
			int widths[2] = { 0, 0 };
			uint64_t t0 = now_us();

			for (int screen = 0; screen < 2; screen++)
			{
				if (!spu_render_screen_shown(screen))
					continue;
				pixels[screen] = s32_video_frame(screen, &widths[screen]);
			}
			if (tiny3d_PresentCRT(crt_mode, pixels[0], widths[0], pixels[1], widths[1],
				S32_VIDEO_HEIGHT, S32_VIDEO_MAX_WIDTH,
				fit_x0, fit_y0, fit_dw, fit_dh) == 0)
				return now_us() - t0;
			/* soft-fail: fall back to CPU blit if RSX present failed */
			ps3_heartbeat("rsx present fallback to ppu blit");
			filter_mode = 0;
			spu_render_set_filter(false);
			spu_render_set_rsx_present(false);
		}
	}
	return blit_frame(shown_count);
}

static void qm_fill_rect(u32 *fb, int fb_w, int fb_h, int pitch32,
	int x, int y, int w, int h, u32 color, int blend)
{
	int x0 = x < 0 ? 0 : x;
	int y0 = y < 0 ? 0 : y;
	int x1 = x + w > fb_w ? fb_w : x + w;
	int y1 = y + h > fb_h ? fb_h : y + h;
	u32 a = (color >> 24) & 0xffu;
	u32 inv = 255u - a;
	u32 sr = ((color >> 16) & 0xffu) * a;
	u32 sg = ((color >> 8) & 0xffu) * a;
	u32 sb = (color & 0xffu) * a;

	for (int py = y0; py < y1; py++)
	{
		u32 *row = fb + py * pitch32;
		if (!blend || a == 255u)
		{
			u32 rgb = color & 0x00ffffffu;
			for (int px = x0; px < x1; px++)
				row[px] = rgb;
		}
		else
		{
			for (int px = x0; px < x1; px++)
			{
				u32 d = row[px];
				u32 r = (sr + ((d >> 16) & 0xffu) * inv) >> 8;
				u32 g = (sg + ((d >> 8) & 0xffu) * inv) >> 8;
				u32 b = (sb + (d & 0xffu) * inv) >> 8;
				row[px] = (r << 16) | (g << 8) | b;
			}
		}
	}
}

static void qm_draw_text(u32 *fb, int fb_w, int fb_h, int pitch32,
	int x, int y, int sc, const char *text, u32 color)
{
	u32 rgb = color & 0x00ffffffu;
	int cx = x;

	while (*text)
	{
		unsigned char c = (unsigned char)*text++;
		if (c < 0x20 || c > 0x7e)
			c = '?';
		const uint8_t *glyph = g_qm_font8x8[c - 0x20];
		for (int row = 0; row < 8; row++)
		{
			uint8_t bits = glyph[row];
			if (!bits)
				continue;
			for (int col = 0; col < 8; col++)
			{
				if (bits & (0x80u >> col))
					qm_fill_rect(fb, fb_w, fb_h, pitch32, cx + col * sc, y + row * sc, sc, sc, 0xff000000u | rgb, 0);
			}
		}
		cx += 8 * sc;
	}
}

static const char *qm_filter_short(int mode)
{
	switch (mode)
	{
		case 1: return "BILINEAR";
		case 2: return "CRT-FLAT";
		case 3: return "CRT-CURVE";
		case 4: return "SCANLINE";
		default: return "OFF";
	}
}

static void qm_step_display_mode(int dir)
{
	int mode = spu_render_display_mode();
	mode = (mode + dir + 3) % 3;
	spu_render_set_display_mode(mode);
	display_clear_pending = 1;
	ps3_heartbeat(mode == 0 ? "display mode dual" :
		mode == 1 ? "display mode 1" : "display mode 2");
}

static void qm_step_filter(int dir)
{
	if (is_sdtv_output())
	{
		filter_mode = 0;
		spu_render_set_filter(false);
		spu_render_set_rsx_present(false);
		ps3_heartbeat("filter locked nearest (SDTV)");
		return;
	}
	filter_mode = (filter_mode + dir + 5) % 5;
	spu_render_set_filter(filter_mode == 1);
	spu_render_set_rsx_present(filter_mode >= 2);
	display_clear_pending = 1;
	ps3_heartbeat(filter_mode_name(filter_mode));
}

static void qm_toggle_widescreen(void)
{
	if (is_sdtv_output() || spu_render_display_mode() == 0)
		return;
	bool on = !spu_render_widescreen();
	spu_render_set_widescreen(on);
	display_clear_pending = 1;
	ps3_heartbeat(on ? "widescreen single on" : "widescreen single off");
}

static void qm_draw(int shown_count)
{
	int res_w = (int)Video_Resolution.width;
	int res_h = (int)Video_Resolution.height;
	int pitch32 = Video_pitch / 4;
	u32 *fb = Video_buffer[Video_currentBuffer];
	int sc = (res_h >= 1000) ? 3 : (res_w >= 600) ? 2 : 1;
	int bw = 296 * sc;
	int bh = 166 * sc;
	int bx = (res_w - bw) / 2;
	int by = (res_h - bh) / 2;
	bool sdtv = is_sdtv_output();
	int dmode = spu_render_display_mode();
	char line[64];

	if (res_w <= 0 || res_h <= 0 || !fb)
		return;
	memset(fb, 0, (size_t)Video_pitch * (size_t)res_h);
	(void)blit_frame(shown_count);
	/* Panel border + dark slate body + header bar */
	qm_fill_rect(fb, res_w, res_h, pitch32, bx - 2 * sc, by - 2 * sc, bw + 4 * sc, bh + 4 * sc, 0xffe8b64cu, 0);
	qm_fill_rect(fb, res_w, res_h, pitch32, bx, by, bw, bh, 0xdc101420u, 1);
	qm_fill_rect(fb, res_w, res_h, pitch32, bx, by, bw, 20 * sc, 0xff192a48u, 0);
	qm_draw_text(fb, res_w, res_h, pitch32, bx + 108 * sc, by + 6 * sc, sc, "QUICK MENU", 0xffe8b64cu);

	for (int i = 0; i < 7; i++)
	{
		int iy = by + (28 + i * 16) * sc;
		bool sel = (menu_cursor == i);
		u32 col = sel ? 0xffffffffu : 0xffb8c4d8u;

		if (sel)
			qm_fill_rect(fb, res_w, res_h, pitch32, bx + 8 * sc, iy - 2 * sc, bw - 16 * sc, 12 * sc, 0xff28558au, 0);
		switch (i)
		{
			case 0:
				snprintf(line, sizeof(line), "%c 1. RESUME", sel ? '>' : ' ');
				break;
			case 1:
				snprintf(line, sizeof(line), "%c 2. DISPLAY MODE    <%-9s>", sel ? '>' : ' ',
					dmode == 0 ? "DUAL" : (dmode == 1 ? "SCREEN 1" : "SCREEN 2"));
				break;
			case 2:
				snprintf(line, sizeof(line), "%c 3. VIDEO FILTER    <%-9s>", sel ? '>' : ' ',
					sdtv ? "SDTV LOCK" : qm_filter_short(filter_mode));
				if (sdtv && !sel) col = 0xff7d8596u;
				break;
			case 3:
			{
				bool active = !sdtv && dmode != 0 && spu_render_widescreen();
				snprintf(line, sizeof(line), "%c 4. WIDESCREEN MODE <%-9s>", sel ? '>' : ' ',
					active ? "ON" : "OFF");
				if ((sdtv || dmode == 0) && !sel) col = 0xff7d8596u;
				break;
			}
			case 4:
				snprintf(line, sizeof(line), "%c 5. SERVICE MENU    >", sel ? '>' : ' ');
				break;
			case 5:
				snprintf(line, sizeof(line), "%c 6. RESTART GAME", sel ? '>' : ' ');
				break;
			default:
				snprintf(line, sizeof(line), "%c 7. QUIT GAME", sel ? '>' : ' ');
				break;
		}
		qm_draw_text(fb, res_w, res_h, pitch32, bx + 12 * sc, iy, sc, line, col);
	}
	qm_fill_rect(fb, res_w, res_h, pitch32, bx + 10 * sc, by + bh - 20 * sc, bw - 20 * sc, sc, 0xff32415eu, 0);
	qm_draw_text(fb, res_w, res_h, pitch32, bx + 20 * sc, by + bh - 14 * sc, sc,
		"U/D:NAV  L/R:CHG  X:OK  O:BACK", 0xff8ea2bcu);
}

/* Returns: 0 = resume, 1 = restart, 2 = quit */
static int quick_menu_run(int shown_count)
{
	padData p[PLAYERS];
	bool prev_combo = true;
	bool prev_up = true, prev_dn = true, prev_lt = true, prev_rt = true;
	bool prev_x = true, prev_o = true;
	int action = 0;

	/* Silence audio immediately while paused */
	audio_rd = audio_wr;
	menu_cursor = 0;
	ps3_heartbeat("quick menu opened");

	for (;;)
	{
		bool combo = false, up = false, dn = false, lt = false, rt = false;
		bool x_btn = false, o_btn = false;

		sysUtilCheckCallback();
		for (int player = 0; player < PLAYERS; player++)
		{
			if (ioPadGetData((u32)player, &p[player]) != 0)
				continue;
			if (p[player].BTN_START && p[player].BTN_SELECT)
				combo = true;
			if (player == 0)
			{
				up = p[0].BTN_UP != 0;
				dn = p[0].BTN_DOWN != 0;
				lt = p[0].BTN_LEFT != 0;
				rt = p[0].BTN_RIGHT != 0;
				x_btn = p[0].BTN_CROSS != 0;
				o_btn = p[0].BTN_CIRCLE != 0;
			}
		}

		if ((combo && !prev_combo) || (o_btn && !prev_o))
		{
			action = 0;
			break;
		}
		if (up && !prev_up)
			menu_cursor = (menu_cursor + 6) % 7;
		if (dn && !prev_dn)
			menu_cursor = (menu_cursor + 1) % 7;
		if (lt && !prev_lt)
		{
			if (menu_cursor == 1) qm_step_display_mode(-1);
			else if (menu_cursor == 2) qm_step_filter(-1);
			else if (menu_cursor == 3) qm_toggle_widescreen();
		}
		if (rt && !prev_rt)
		{
			if (menu_cursor == 1) qm_step_display_mode(1);
			else if (menu_cursor == 2) qm_step_filter(1);
			else if (menu_cursor == 3) qm_toggle_widescreen();
		}
		if (x_btn && !prev_x)
		{
			if (menu_cursor == 0) { action = 0; break; }
			else if (menu_cursor == 1) qm_step_display_mode(1);
			else if (menu_cursor == 2) qm_step_filter(1);
			else if (menu_cursor == 3) qm_toggle_widescreen();
			else if (menu_cursor == 4)
			{
				test_pulse_frames = 6;
				ps3_heartbeat("service menu requested");
				action = 0;
				break;
			}
			else if (menu_cursor == 5) { action = 1; break; }
			else if (menu_cursor == 6) { action = 2; break; }
		}
		prev_combo = combo;
		prev_up = up;
		prev_dn = dn;
		prev_lt = lt;
		prev_rt = rt;
		prev_x = x_btn;
		prev_o = o_btn;

		qm_draw(shown_count);
		flip_timed();
		sysUsleep(16000);
	}

	audio_win_frames = audio_win_blocks = 0;
	audio_last_w = audio_wr;
	display_clear_pending = 1;
	frame_shown_gap = 1;
	next_frame = 0;
	ps3_heartbeat("quick menu closed");
	return action;
}

static void on_game_restart(void)
{
	save_eeprom();
	save_backup_ram();
	s32_init(NULL);
	sound_chips_attach();
	sound_cpu_attach();
	real_time_passes = s32_board.time_passes;
	if (real_time_passes)
		s32_board.time_passes = time_passes_timed;
	load_eeprom();
	load_backup_ram();
	audio_rd = audio_wr;
	audio_pos = 0.0;
	audio_speed_target = audio_speed_now = 1.0;
	audio_win_frames = audio_win_blocks = 0;
	audio_last_w = audio_wr;
	test_pulse_frames = 0;
	menu_open_requested = false;
	restart_pending = 0;
	display_clear_pending = 1;
	frame_shown_gap = 1;
	next_frame = 0;
	ps3_heartbeat("game restarted from quick menu");
}

static void on_frame_shown(void)
{
	static int shown_count;
	static uint64_t last_shown_us;
	uint64_t t0 = now_us();
	uint64_t frame_us = last_shown_us ? t0 - last_shown_us : 0;
	uint64_t blit_us = 0;
	spu_present_t present;

	/* b27/b28/b29: XMB menu open — the SPU deferred blit is suppressed
	   while the menu is up (spu_render_set_xmb_open below): the SPU's
	   MFC put is async with no fence vs the flip or VSH's draw, so it
	   can land after the menu is drawn, while the PPU blit is
	   synchronous and finishes before the flip is queued. Proven by
	   Fendi: PPU blit + XMB is normal, SPU blit + XMB overflows. The
	   game itself pauses in on_frame_done (b28/b29 park); while parked
	   this function does not run at all. On close, clear both buffers:
	   the system may have drawn menu graphics into the border areas
	   the blit never rewrites. */
	sysUtilCheckCallback();
	{
		static int menu_was_open;
		int menu_open = tiny3d_MenuActive() ? 1 : 0;

		spu_render_set_xmb_open(menu_open != 0);
		if (menu_open && !menu_was_open)
			ps3_heartbeat("xmb menu open (game paused, spu blit off)");
		if (!menu_open && menu_was_open)
		{
			ps3_heartbeat("xmb menu closed (spu blit on)");
			display_clear_pending = 1;
		}
		menu_was_open = menu_open;
	}
	/* b28: the park in on_frame_done left a gap (menu open time) since
	   the last shown frame; drop it from the slice period. */
	if (frame_shown_gap)
	{
		last_shown_us = 0;
		frame_shown_gap = 0;
	}
	last_shown_us = t0;
	if (frame_us)
	{
		slice_period_us += frame_us;
		slice_n++;
	}
	if (shown_count < 3)
		hb_num("shown-entry", shown_count);

	/* Frame-139 experiment #2 (FRAME139_INVESTIGATION.md): log the two
	   phase-sensitive states per screen for frames 135-145 — fade_level
	   and the NBG0 scrolls from video_registers — so the hardware run can
	   be compared against the host table (host: fade steps 33/34/35/36/37
	   on frames 136/138/140/142/144; screen 0's scroll steps on even
	   frames, screen 1's on odd). LOG-ONLY: reads work RAM, changes
	   nothing. Offsets verified by offsetof (struct game/screen, ram.h):
	   screen_1 +0x8000, screen_2 +0x18000, fade_level +0x150,
	   game_mode +0x80, mode_step +0x81, video_registers +0xE200. */
	if (shown_count >= 135 && shown_count <= 145)
	{
		const uint8_t *work = s32_board.work_ram;
		const uint16_t *regs = (const uint16_t *)(work + 0xE200);
		char dbuf[192];

		for (int s = 0; s < 2; s++)
		{
			const uint8_t *scr = work + 0x8000 + (uint32_t)s * 0x10000;
			uint32_t nx = (uint32_t)regs[8 + s * 4] | ((uint32_t)regs[9 + s * 4] << 16);
			uint32_t ny = (uint32_t)regs[10 + s * 4] | ((uint32_t)regs[11 + s * 4] << 16);

			snprintf(dbuf, sizeof(dbuf),
				"f139 frame %d s%d mode %u step %u fade %u nbg0x 0x%08x nbg0y 0x%08x",
				shown_count, s, scr[0x80], scr[0x81], scr[0x150], nx, ny);
			ps3_heartbeat(dbuf);
		}
		snprintf(dbuf, sizeof(dbuf),
			"f139 frame %d vr8-15 %04x %04x %04x %04x %04x %04x %04x %04x",
			shown_count, regs[8], regs[9], regs[10], regs[11],
			regs[12], regs[13], regs[14], regs[15]);
		ps3_heartbeat(dbuf);
	}

	/* Slice 2 (P2 deferred blit): finish the in-flight frame first — wait
	   for the six dones, hash it — then present it, then launch this
	   frame's render. The SPU's frame is one behind the game state; the
	   PPU draw runs only on fallback (a timed-out or errored frame), when
	   the in-flight frame's state is already gone, so the current frame is
	   drawn and presented instead. */
	{
		uint64_t t_ready = now_us();

		present = spu_render_frame_ready(shown_count);
		slice_wait_us += now_us() - t_ready;
	}
	if (menu_open_requested)
	{
		int action;

		menu_open_requested = false;
		if (present == SPU_PRESENT_PPU)
			s32_video_draw_frame();
		action = quick_menu_run(shown_count);
		if (action == 2)
		{
			program_stop();
			return;
		}
		if (action == 1)
		{
			restart_pending = 1;
			program_request_restart();
			return;
		}
	}
	/* b26: clear both display buffers on a mode change (or an XMB close).
	   The blit writes only the game area, centred — dual is 1920 wide,
	   single 1280 — so after dual -> single the 320 px side bars keep the
	   last dual frame in BOTH buffers (they were blacked once, at boot).
	   Safe here: frame_ready just observed the in-flight SPU frame's
	   dones, and the next launch / blit has not started, so nothing races
	   the memset. One black frame on the switch, then the new mode. */
	if (display_clear_pending)
	{
		size_t buf_bytes = (size_t)Video_pitch * (size_t)Video_Resolution.height;

		display_clear_pending = 0;
		memset(Video_buffer[0], 0, buf_bytes);
		memset(Video_buffer[1], 0, buf_bytes);
	}
	if (present == SPU_PRESENT_SPU)
	{
		/* b24: the SPUs will blit this frame at the start of the next
		   invocation (deferred blit, into the buffer just flipped to below);
		   the PPU blits only when the SPU blit is off for this frame
		   (geometry failed validation in frame_ready). */
		if (spu_render_frame_blitted())
			blit_us = 0;
		else
			blit_us = present_frame(shown_count);
		slice_blit_us += blit_us;
		if (shown_count < 3)
			hb_num("blitted", shown_count);
		if (shown_count < 3)
			hb_num("pre-flip", shown_count);
		flip_timed();
	}
	else if (present == SPU_PRESENT_PPU)
	{
		s32_video_draw_frame();
		if (shown_count < 3)
			hb_num("drawn", shown_count);
		blit_us = present_frame(shown_count);
		slice_blit_us += blit_us;
		if (shown_count < 3)
			hb_num("blitted", shown_count);
		if (shown_count < 3)
			hb_num("pre-flip", shown_count);
		flip_timed();
		/* every displayed PPU frame is hashed, SPU live or dead: in pure
		   PPU mode (SPU never started) these frames ARE the 600-frame
		   comparison record — gating on spu_render_active() left the
		   periodic hash at 0 forever (b13). */
		spu_render_record_ppu_frame(shown_count);
	}
	/* PRESENT_NOTHING: the first frame, or recovering from a fallback —
	   no blit, no flip; the display keeps showing the previous frame. */
	if (shown_count < 3)
		hb_num("flipped", shown_count);

	/* Launch this frame's render. If the launch itself disables the path
	   (inputs timeout — the SPUs are terminated inside it) and nothing was
	   presented for this frame yet, draw this frame on the PPU and present
	   it: the state is still current, the game has not run yet. */
	{
		uint64_t t_launch = now_us();
		bool launched = spu_render_frame_launch(shown_count);

		slice_launch_us += now_us() - t_launch;
		if (!launched && present != SPU_PRESENT_PPU)
		{
			s32_video_draw_frame();
			slice_blit_us += present_frame(shown_count);
			flip_timed();
			/* a PPU frame was displayed with no hash line yet (present was
			   NOTHING, so frame_ready hashed nothing): record it. When present
			   was SPU, frame_ready already wrote the SPU frame's line, so this
			   must not record a second one. */
			if (present == SPU_PRESENT_NOTHING)
				spu_render_record_ppu_frame(shown_count);
		}
	}
	if (shown_count % 60 == 0)
	{
		spu_render_log_periodic(shown_count, frame_us, blit_us);
		slice_emit(shown_count);
		if (hb_file)
			fflush(hb_file);
	}
	shown_count++;
}

/* ---- the controls ---- */

static int clamp(int value, int low, int high)
{
	return value < low ? low : (value > high ? high : value);
}

/* the state of every control once a frame, where the board reads them (VBLANK) */
static void on_controls_update(void)
{
	s32_inputs *input = &s32_board.input;
	bool shift_up[PLAYERS] = { false }, shift_down[PLAYERS] = { false };
	bool coin[PLAYERS] = { false }, start[PLAYERS] = { false };
	bool service = false, test = false;
	/* Triangle (player 1) cycles the display mode: one switch per press */
	static bool tri_prev;
	/* Circle (player 1) toggles the RSX bilinear filter: one switch per press */
	static bool circle_prev;
	static int controls_count;
	int wheels[PLAYERS], gases[PLAYERS], brakes[PLAYERS];

	if (controls_count < 3)
		hb_num("controls", controls_count);

	for (int player = 0; player < PLAYERS; player++)
	{
		padData *pad = &pads[player];

		if (ioPadGetData((u32)player, pad) != 0)
			continue;    /* keep last frame's state */
		/* the wheel: the stick where it is moved, else the D-pad at full
		   lock, else the centre */
		{
			int stick = (int)(pad->ANA_L_H & 0xff) - 0x80;

			if (stick > STICK_DEAD_ZONE || stick < -STICK_DEAD_ZONE)
				wheels[player] = clamp(WHEEL_CENTRE + stick * (WHEEL_RIGHT - WHEEL_CENTRE) / 0x80,
					WHEEL_LEFT, WHEEL_RIGHT);
			else if (pad->BTN_LEFT != pad->BTN_RIGHT)
				wheels[player] = pad->BTN_LEFT ? WHEEL_LEFT : WHEEL_RIGHT;
			else
				wheels[player] = WHEEL_CENTRE;
		}
		/* Pedals: Cross/Square (full on or off) plus R2/L2 (analog pressure,
		   with digital button fallback for controllers without pressure data) */
		{
			int r2 = (int)(pad->PRE_R2 & 0xff);
			int l2 = (int)(pad->PRE_L2 & 0xff);

			if (r2 == 0 && pad->BTN_R2)
				r2 = 0xff;
			else if (r2 < 8 && !pad->BTN_R2)
				r2 = 0;
			if (l2 == 0 && pad->BTN_L2)
				l2 = 0xff;
			else if (l2 < 8 && !pad->BTN_L2)
				l2 = 0;
			gases[player] = pad->BTN_CROSS ? 0xff : r2;
			brakes[player] = pad->BTN_SQUARE ? 0xff : l2;
		}
		shift_up[player] = pad->BTN_R1 != 0;
		shift_down[player] = pad->BTN_L1 != 0;
		coin[player] = pad->BTN_SELECT != 0;
		start[player] = pad->BTN_START != 0;
		if (player == 0)
		{
			test = pad->BTN_R3 != 0;
			/* L3 (b30) is the service switch: held, like the cabinet's
			   button — the Start-hold pulse never worked, because Start
			   is consumed by the game at once (it starts a game), so by
			   the time 5 s elapsed the game was in a race, where service
			   is ignored; and test (R3, a level) works, while service
			   was a 1-frame pulse. */
			service = pad->BTN_L3 != 0;
			/* Circle cycles the display filter (player 1 only, session-only):
			   off -> bilinear -> crt-flat -> crt-curve -> scanline -> off.
			   Locked to integer + nearest on 480p/576p SDTV (real CRT TV safety/sharpness). */
			if (pad->BTN_CIRCLE && !circle_prev)
			{
				if (is_sdtv_output())
				{
					filter_mode = 0;
					spu_render_set_filter(false);
					spu_render_set_rsx_present(false);
					ps3_heartbeat("filter locked nearest (SDTV)");
				}
				else
				{
					filter_mode = (filter_mode + 1) % 5;
					spu_render_set_filter(filter_mode == 1);
					spu_render_set_rsx_present(filter_mode >= 2);
					display_clear_pending = 1;
					ps3_heartbeat(filter_mode_name(filter_mode));
				}
			}
			circle_prev = pad->BTN_CIRCLE != 0;
		}
		/* Triangle cycles the display mode (b18; both players since b36):
		   screen 1 -> screen 2 -> dual -> screen 1. Edge-triggered, so
		   holding it switches once; tri_prev is shared, so both players
		   pressing at once switches once, not twice. The static only
		   updates on a successful pad read, so a dropped read cannot
		   double-switch. */
		if (pad->BTN_TRIANGLE && !tri_prev)
		{
			int mode = spu_render_display_mode();

			mode = mode >= 2 ? 0 : mode + 1;
			spu_render_set_display_mode(mode);
			/* b26: the new mode writes a smaller area (dual -> single
			   leaves the side bars); both buffers are cleared at the
			   next frame_shown, so no stale frame survives. */
			display_clear_pending = 1;
			ps3_heartbeat(mode == 0 ? "display mode dual" :
				mode == 1 ? "display mode 1" : "display mode 2");
		}
		tri_prev = pad->BTN_TRIANGLE != 0;
	}

	/* Start + Select together opens the Quick Menu (either player) */
	{
		static bool prev_qm_combo;
		bool qm_combo = (start[0] && coin[0]) || (start[1] && coin[1]);

		if (qm_combo)
		{
			if (!prev_qm_combo)
				menu_open_requested = true;
			start[0] = coin[0] = start[1] = coin[1] = false;
		}
		prev_qm_combo = qm_combo;
	}
	if (test_pulse_frames > 0)
	{
		test = true;
		test_pulse_frames--;
	}

	/* each player's 315-5296 (chip 0 player 1, chip 1 player 2); its ports are active low: a cleared bit
	   is a pressed button */
	for (int player = 0; player < PLAYERS; player++)
	{
		input->port_a[player] = (uint8_t)(0xff & ~(shift_up[player] ? 0x01 : 0) & ~(shift_down[player] ? 0x02 : 0));
		input->port_b[player] = 0xff;    /* no DJ / song buttons on this layout */
		input->port_e[player] = (uint8_t)(0xff & ~(coin[player] ? 0x04 : 0) & ~(start[player] ? 0x10 : 0));
	}
	if (service)
		input->port_e[0] &= (uint8_t)~0x01;
	if (test)
		input->port_e[0] &= (uint8_t)~0x02;
	input->analog[0] = (uint8_t)wheels[0];
	input->analog[1] = (uint8_t)gases[0];
	input->analog[2] = (uint8_t)brakes[0];
	input->analog[3] = (uint8_t)wheels[1];
	input->analog[6] = (uint8_t)gases[1];
	input->analog[7] = (uint8_t)brakes[1];
	if (controls_count < 3)
		hb_num("controls done", controls_count);
	controls_count++;
}

/* ---- the sound: the fork's feeder thread (b26; see the note at the audio
   statics above). The game thread only appends to the source ring; the
   feeder resamples into the port, 4 blocks ahead of the play position. ---- */

static void audio_push(const int16_t *mix, size_t count)
{
	unsigned w = audio_wr, space = SRC_RING_FRAMES - (w - audio_rd), i;
	/* b30: dynamic mix for home use — the cabinet's stereo is L = screen 1,
	   R = screen 2, which is correct hardware behaviour but wrong on a TV
	   when only one screen is shown. Fold to mono from the shown screen:
	   screen 1 shows L on both channels, screen 2 shows R on both, dual
	   keeps the normal stereo. Read once per push (per frame). */
	int mode = spu_render_display_mode();

	if (count > space)
		count = space;    /* overrun: drop the newest samples */
	for (i = 0; i < count; i++)
	{
		unsigned k = (w + i) & (SRC_RING_FRAMES - 1);
		int16_t l = mix[i * 2], r = mix[i * 2 + 1];

		if (mode == 1)
		{
			src_ring[k][0] = l;
			src_ring[k][1] = l;
		}
		else if (mode == 2)
		{
			src_ring[k][0] = r;
			src_ring[k][1] = r;
		}
		else
		{
			src_ring[k][0] = l;
			src_ring[k][1] = r;
		}
	}
	__asm__ volatile("lwsync" : : : "memory");
	audio_wr = w + count;
}

static void audio_fill_block(float *out)
{
	/* snapshot the producer position once; the barrier orders the ring reads after it */
	unsigned w = audio_wr, r = audio_rd, avail, i;
	double ratio, step;

	__asm__ volatile("lwsync" : : : "memory");
	avail = w - r;
	{
		/* production rate over about half a second (96 blocks, counted
		   per block the feeder fills — driven by what the port consumes,
		   so it is a true wall-clock window; b27: the game keeps
		   running behind the XMB menu, so no pause reset here) */
		audio_win_frames += w - audio_last_w;
		audio_last_w = w;
		if (++audio_win_blocks >= 96)
		{
			double sp = (double)audio_win_frames * DST_RATE
				/ (96.0 * (double)AUDIO_BLOCK_SAMPLES) / SRC_RATE;
			/* near full speed: full speed (the measurement is +-3%
			   coarse, because the game delivers sound in one ~926-frame
			   burst per frame and a window edge can cut a burst); far
			   below half: a stall or a load, not a slow game */
			audio_speed_target = sp >= 0.95 || sp < 0.45 ? 1.0 : sp < 0.5 ? 0.5 : sp;
			audio_win_frames = audio_win_blocks = 0;
		}
		audio_speed_now += (audio_speed_target - audio_speed_now) * 0.03;
	}
	if (audio_speed_now < 0.999)
	{
		/* play at the rate the game produces (50..95%), and correct the
		   buffer level by up to +-2% around that */
		ratio = 1.0 + 0.02 * ((double)avail - AUDIO_TARGET) / AUDIO_TARGET;
		if (ratio < 0.98) ratio = 0.98;
		if (ratio > 1.02) ratio = 1.02;
		ratio *= audio_speed_now;
	}
	else
	{
		ratio = 1.0 + 0.005 * ((double)avail - AUDIO_TARGET) / AUDIO_TARGET;
		if (ratio < 0.995) ratio = 0.995;
		if (ratio > 1.005) ratio = 1.005;
	}
	step = SRC_RATE / DST_RATE * ratio;
	for (i = 0; i < AUDIO_BLOCK_SAMPLES; i++)
	{
		if (w - r < 2)
		{
			/* dry: silence, never a replayed stale block */
			out[i * 2] = out[i * 2 + 1] = 0.f;
			continue;
		}
		{
			unsigned a = r & (SRC_RING_FRAMES - 1), b = (r + 1) & (SRC_RING_FRAMES - 1);
			float f = (float)audio_pos;

			out[i * 2] = (src_ring[a][0] + (src_ring[b][0] - src_ring[a][0]) * f) * (1.f / 32768.f);
			out[i * 2 + 1] = (src_ring[a][1] + (src_ring[b][1] - src_ring[a][1]) * f) * (1.f / 32768.f);
		}
		audio_pos += step;
		while (audio_pos >= 1.0)
		{
			audio_pos -= 1.0;
			r++;
		}
	}
	/* ring reads complete before the producer may reuse the slots */
	__asm__ volatile("lwsync" : : : "memory");
	audio_rd = r;
}

static void audio_feeder(void *arg)
{
	float *base = (float *)(uintptr_t)audio_pcfg.audioDataStart;
	u64 *read_index = (u64 *)(uintptr_t)audio_pcfg.readIndex;
	u64 nb = audio_pcfg.numBlocks, filled = 0, prev_ri;

	(void)arg;
	/* blocks are counted monotonically; the port's index wraps every nb blocks */
	prev_ri = *read_index;
	filled = prev_ri + AUDIO_AHEAD;
	while (audio_running)
	{
		sys_event_t ev;
		u64 ri, played, target;

		if (sysEventQueueReceive(audio_queue, &ev, 100 * 1000) != 0 && !audio_running)
			break;
		ri = *read_index;
		played = (ri + nb - prev_ri) % nb;    /* blocks consumed since the last wake-up */
		prev_ri = ri;
		target = filled + played;
		if (target - filled > nb - 1)
			target = filled + nb - 1;
		/* refill every block between our last write and AHEAD past the play
		   position, so a late wake-up never leaves an old block to be replayed */
		while (filled < target)
		{
			filled++;
			audio_fill_block(base + (filled % nb) * 2 * AUDIO_BLOCK_SAMPLES);
		}
	}
	sysThreadExit(0);
}

static int audio_init(void)
{
	audioPortParam param;

	if (audioInit() != 0)
		return 0;
	memset(&param, 0, sizeof(param));
	param.numChannels = AUDIO_PORT_2CH;
	param.numBlocks = AUDIO_BLOCKS;
	param.attrib = 0;
	param.level = 1.0f;
	if (audioPortOpen(&param, &audio_port) != 0)
		return 0;
	if (audioGetPortConfig(audio_port, &audio_pcfg) != 0)
		return 0;
	if (audioCreateNotifyEventQueue(&audio_queue, &audio_qkey) != 0)
		return 0;
	if (audioSetNotifyEventQueue(audio_qkey) != 0)
		return 0;
	sysEventQueueDrain(audio_queue);
	/* the port starts with silence, not whatever the 8 blocks held */
	memset((void *)(uintptr_t)audio_pcfg.audioDataStart, 0,
		audio_pcfg.numBlocks * 2 * AUDIO_BLOCK_SAMPLES * sizeof(float));
	audio_running = 1;
	if (sysThreadCreate(&audio_thread, audio_feeder, NULL, 100, 0x4000,
			THREAD_JOINABLE, (char *)"audio") != 0)
	{
		audio_running = 0;
		return 0;
	}
	audioPortStart(audio_port);
	audio_ready = 1;
	return 1;
}

static void audio_shutdown(void)
{
	u64 rv;

	if (!audio_running)
		return;
	audio_running = 0;
	sysThreadJoin(audio_thread, &rv);
	audioPortStop(audio_port);
	audioRemoveNotifyEventQueue(audio_qkey);
	audioPortClose(audio_port);
	sysEventQueueDestroy(audio_queue, 0);
	audioQuit();
}

/* ---- the frame ---- */

static void wait_for_frame(void)
{
	uint64_t now = now_us();

	next_frame += 1000000u / S32_FRAME_RATE;
	if (now > next_frame + 1000000u / 4)
		next_frame = now;    /* far behind (the machine was busy): start over */
	while ((now = now_us()) < next_frame)
	{
		uint64_t left = next_frame - now;

		if (left > 2000)
			sysUsleep((u32)(left - 1000));
	}
}

static void on_frame_done(void)
{
	size_t count;
	const int16_t *mix;
	static int done_count;

	if (done_count < 5)
		hb_num("frame_done entry", done_count);

	/* b29: XMB menu open (Fendi: the game must pause behind the menu).
	   Park here on the game task: no time_passes, so the sound board's
	   clock freezes and no samples are pushed — the game state stands
	   still and the feeder drains the ring to silence. The machine is
	   NOT stepped while parked (nothing calls s32_wait), so on_frame_shown
	   does not run either. FLIP-ONLY park (b28 blitted the frozen frame
	   here and the menu still overlapped): the loop only flips, at
	   vsync pace, and writes nothing to either buffer — the system
	   draws the menu into the back buffer and the flips carry it to
	   the screen, with no game pixels to overwrite it. That is the
	   remaining untested cell: b26 flipped nothing, b28 flipped a
	   blitted frame, b29 flips empty buffers. On close, the normal
	   path resumes; wait_for_frame's far-behind rule resets the
	   pacing, so there is no catch-up burst. flip_timed is deliberately
	   not used here (its slice accounting would absorb the whole park). */
	sysUtilCheckCallback();
	if (tiny3d_MenuActive())
	{
		for (;;)
		{
			sysUtilCheckCallback();
			if (!tiny3d_MenuActive())
				break;
			tiny3d_Flip();
			sysUsleep(4000);
		}
		frame_shown_gap = 1;
	}

	/* the sound board up to the frame's end, then the samples that start before it */
	if (s32_board.time_passes)
		s32_board.time_passes(s32_board.cycles);
	/* (the time_passes call above is already timed by time_passes_timed into sound; only the
	   synthesis tail is timed here) */
	{
		uint64_t t_snd = now_us();

		sound_chips_end_frame(s32_board.cycles);
		mix = sound_chips_frame_mix(&count);
		if (mix && count)
			audio_push(mix, count);    /* the feeder thread drains it */
		slice_sound_us += now_us() - t_snd;
	}
	if (done_count < 5)
		hb_num("frame_done audio ok", done_count);

	if (program_frames() % 60 == 0)
		hb_frame(program_frames());
	if (program_frames() % 600 == 0)
	{
		save_eeprom();
		save_backup_ram();
	}
	{
		uint64_t t_sleep = now_us();

		wait_for_frame();
		slice_sleep_us += now_us() - t_sleep;
	}
	if (hb_file && (program_frames() % 600 == 0))
		fflush(hb_file);
	if (restart_pending)
		return;
	if (done_count < 5)
		hb_num("frame_done wait ok", done_count);
	done_count++;
}

static void on_irq_changed(bool asserted)
{
	program_irq_line(asserted);
}

static void on_log(const char *message)
{
	(void)message;
}

/* ---- b30: the loading screen ---- */

/* LOADING... in a 5x7 bitmap font — the whole string uses 8 glyphs (L O A
   D I N G .), so no font file is needed: the boot is too early for the
   game's own font, and a font file would be one more thing to ship. Each
   row is 5 bits, bit 4 first (leftmost). */
static const uint8_t *loading_glyph(char c)
{
	static const uint8_t glyphs[8][7] =
	{
		{ 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1f }, /* L */
		{ 0x0e, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0e }, /* O */
		{ 0x0e, 0x11, 0x11, 0x1f, 0x11, 0x11, 0x11 }, /* A */
		{ 0x1e, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1e }, /* D */
		{ 0x0e, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0e }, /* I */
		{ 0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11 }, /* N */
		{ 0x0e, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0f }, /* G */
		{ 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04 }  /* . */
	};

	switch (c)
	{
	case 'L': return glyphs[0];
	case 'O': return glyphs[1];
	case 'A': return glyphs[2];
	case 'D': return glyphs[3];
	case 'I': return glyphs[4];
	case 'N': return glyphs[5];
	case 'G': return glyphs[6];
	default: return glyphs[7];
	}
}

/* Draw LOADING... centred in both display buffers and flip once, so the
   ~24 s asset load that follows never looks like a hang. The text stays
   on screen until the game loop's first blit overwrites it. */
static void show_loading(void)
{
	static const char text[] = "LOADING...";
	int res_w = (int)Video_Resolution.width;
	int res_h = (int)Video_Resolution.height;
	int pitch32 = Video_pitch / 4;
	int sc = res_h / 135;
	int tw, x0, y0, i;

	if (sc < 4)
		sc = 4;
	if (sc > 8)
		sc = 8;
	tw = 10 * 6 * sc - sc;
	x0 = (res_w - tw) / 2;
	y0 = (res_h - 7 * sc) / 2;
	for (int b = 0; b < 2; b++)
	{
		u32 *dst = Video_buffer[b];

		for (i = 0; text[i]; i++)
		{
			const uint8_t *g = loading_glyph(text[i]);
			int cx = x0 + i * 6 * sc;

			for (int row = 0; row < 7; row++)
				for (int col = 0; col < 5; col++)
					if (g[row] & (0x10 >> col))
						for (int sy = 0; sy < sc; sy++)
							for (int sx = 0; sx < sc; sx++)
								dst[(y0 + row * sc + sy) * pitch32 + cx + col * sc + sx] = 0xffffffffu;
		}
	}
	tiny3d_Flip();
	ps3_heartbeat("loading shown");
}

int main(void)
{
	const char *problem;
	FILE *probe;

	{
		char buf[64];

		snprintf(buf, sizeof(buf), "--- boot %s ---", BUILD_TAG);
		ps3_heartbeat(buf);
	}
	{
		int rc = tiny3d_Init(1024 * 1024);
		char buf[64];

		snprintf(buf, sizeof(buf), "tiny3d init rc=%d", rc);
		ps3_heartbeat(buf);
	}
	/* b18: the active resolution, so the log states it instead of leaving
	   it to be inferred from the blit time (Tiny3D follows the system's
	   current display mode; the port never sets one). */
	{
		char buf[64];

		snprintf(buf, sizeof(buf), "display %dx%d",
			(int)Video_Resolution.width, (int)Video_Resolution.height);
		ps3_heartbeat(buf);
	}
	/* b19: the default display mode, so the log states it (default is
	   screen 1 since b19; Triangle cycles 1 -> 2 -> dual -> 1). */
	{
		int mode = spu_render_display_mode();

		ps3_heartbeat(mode == 0 ? "display mode dual" :
			mode == 1 ? "display mode 1" : "display mode 2");
	}
	/* b22: blacken both display buffers once, here — the borders never
	   change, and the SPU blit writes only the game area (the PPU blit
	   used to blacken lazily per buffer; with the SPU owning the blit
	   that block is gone). The PPU never writes the buffers per-frame any
	   more, so no dirty PPU cache line can cover an SPU write. */
	{
		size_t buf_bytes = (size_t)Video_pitch * (size_t)Video_Resolution.height;

		memset(Video_buffer[0], 0, buf_bytes);
		memset(Video_buffer[1], 0, buf_bytes);
	}
	/* b30: the asset load below takes ~24 s with a black screen — show
	   LOADING... first, so the boot never looks hung. */
	show_loading();

	ioPadInit(7);
	for (int player = 0; player < PLAYERS; player++)
		ioPadSetPressMode((u32)player, 1);    /* pressure for the L2/R2 pedals */
	ps3_heartbeat("pad init ok");

	audio_init();    /* silent if it fails; the game still runs */
	ps3_heartbeat(audio_ready ? "audio init ok" : "audio init FAILED (continuing silent)");

	/* b41-romprov: the user's ROM set first (gate on rom/, else scan the
	   roots, unzip and verify); 1 = the user quit to XMB from the wait screen. */
	if (rom_provision_run())
		return 1;

	/* the folder of the game's assets: the installed one, else beside the executable.
	   The probe is data/program.bin, not data/layout.json: the program data
	   is extracted on-device now (step 2, piece 4) and the PKG no longer
	   carries layout.json, so probing for it would fail even when the
	   binary assets are present (and fall back to the beside-executable
	   host path, wrong on PS3). program.bin is written by the extraction
	   (rom_extract, above), so it is present whenever the assets are. */
	problem = NULL;
	probe = fopen(ASSETS_DIR "/data/program.bin", "rb");
	ps3_heartbeat("assets load start");
	if (probe)
	{
		fclose(probe);
		problem = assets_load(ASSETS_DIR);
	}
	else
		problem = assets_load("assets");
	if (problem)
	{
		char buf[256];

		snprintf(buf, sizeof(buf), "assets load FAILED: %.200s", problem);
		ps3_heartbeat(buf);
		return 1;
	}
	ps3_heartbeat("assets load ok");
	ps3_heartbeat(assets_samples_binary ? "assets samples: binary (pcm.bin)" : "assets samples: WAV");
	ps3_heartbeat(assets_tilesets_binary ? "assets tilesets: binary (tiles.bin)" : "assets tilesets: PNG");
	ps3_heartbeat(assets_sprites_binary ? "assets sprites: binary (sprites.bin)" : "assets sprites: PNG");
	ps3_heartbeat(assets_program_binary ? "assets program data: binary (program.bin)" : "assets program data: text");
	ps3_heartbeat(assets_sound_binary ? "assets sound data: binary (sound.bin)" : "assets sound data: text+MIDI");

	/* the board, the video, the sound board and the game, as ports/sdl2 sets them up */
	s32_board.irq_changed = on_irq_changed;
	s32_board.controls_update = on_controls_update;
	s32_board.log = on_log;
	s32_board.now_us = now_us;    /* b37-diag: the bus-time hook; machine.c reads it only under S32_PROFILE_BUS */
	s32_board.frame_timing = true;
	s32_board.program_at = data_byte_at;
	s32_init(NULL);
	ps3_heartbeat("s32_init ok");
	s32_video_init_graphics(assets_graphics());
	spu_render_init();    /* Slice 1: repack + SPU thread group (logs its own result) */
	s32_board.frame_shown = on_frame_shown;
	s32_board.sound_at = assets_sound_data;
	s32_board.sound_byte_at = assets_sound_byte;
	s32_board.pcm_at = assets_pcm_byte;
	{
		uint8_t *flat_sound_byte_rom = (uint8_t *)malloc(S32_SOUND_ROM_SIZE);
		uint8_t *flat_pcm_rom = (uint8_t *)malloc(S32_PCM_ROM_SIZE);

		if (flat_sound_byte_rom)
		{
			for (uint32_t offset = 0; offset < S32_SOUND_ROM_SIZE; offset++)
			{
				const uint8_t *p = assets_sound_byte(offset);
				flat_sound_byte_rom[offset] = p ? *p : 0xffu;
			}
			s32_board.sound_byte_rom = flat_sound_byte_rom;
		}
		if (flat_pcm_rom)
		{
			for (uint32_t offset = 0; offset < S32_PCM_ROM_SIZE; offset++)
				flat_pcm_rom[offset] = assets_pcm_byte(offset);
			s32_board.pcm_rom = flat_pcm_rom;
		}
		ps3_heartbeat((flat_sound_byte_rom && flat_pcm_rom) ? "sound flat roms ok" : "sound flat roms fallback");
	}
	sound_chips_attach();
	sound_cpu_attach();
	load_eeprom();
	load_backup_ram();
	program_reset();
	ps3_heartbeat("program_reset ok");
	program_set_restart_callback(on_game_restart);
	program_frame_done = on_frame_done;
	next_frame = now_us();

	/* b20: slice instrumentation — time the sound program (Z80) wherever the board runs it, so the
	   slice line can split logic from sound. Interposition only: the wrapper times the call and
	   nothing else changes. Installed after sound_cpu_attach() set the pointer (and after
	   program_reset(), so nothing reassigns it later; s32_init preserves whatever it is set to). */
	real_time_passes = s32_board.time_passes;
	if (real_time_passes)
		s32_board.time_passes = time_passes_timed;

	ps3_heartbeat("program_run entry");
	program_run();
	ps3_heartbeat("program_run returned");

	spu_render_shutdown();
	save_eeprom();
	save_backup_ram();
	audio_shutdown();
	if (hb_file)
	{
		fclose(hb_file);
		hb_file = NULL;
	}
	return 0;
}
