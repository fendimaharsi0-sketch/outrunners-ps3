/* Host-only test for the SPU deferred blit (b33 bilinear). NOT built by the
   Makefile — run it by hand after editing video_spu.c (see
   gen_test_blit_filter.sh). The four blit functions below are extracted
   verbatim from video_spu.c by that script, so the test runs the real code;
   the MFC DMA is stubbed as memcpy and the display buffer is a plain host
   array. The reference is an independent float bilinear (centered sampling,
   per-channel, rounded) written from the definition — a wrong tap, weight
   or edge clamp in the SPU code shows up as a channel difference far above
   the 1-LSB tolerance (the SPU's weights are quantized to 1/256, so a
   correct result differs by at most 1). The nearest path is checked the
   same way, so the b33 rewire of dma_blit_prev_band cannot silently break
   the filter-off blit. Exit 0 = all scales (1..4) x both modes match. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include "spu_video.h"
#include "spu_emu.h"	/* host emulation of the SPU intrinsics the b35 vector blit uses */

#define WIDTH 416
#define HEIGHT 224
#define SCREENS 2
#define LAYERS 8

static spu_video_desc desc;
static uint32_t ls_output[SCREENS][8][WIDTH];
static uint16_t fuse_rows[LAYERS][WIDTH] __attribute__((aligned(16)));

static void dma_get(void *ls, uint64_t ea, uint32_t size) { memcpy(ls, (void *)(uintptr_t)ea, size); }
static void dma_put(const void *ls, uint64_t ea, uint32_t size) { memcpy((void *)(uintptr_t)ea, ls, size); }
static void dma_wait_in(void) {}
static void dma_wait_out(void) {}

/* ---- extracted from video_spu.c (verbatim, see gen_test_blit_filter.sh) ---- */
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

/* ---- the test itself ---- */

#define DW 2560
#define DH 1080
static uint32_t src_frame[SCREENS][HEIGHT][WIDTH];
static uint32_t display_buf[DH][DW];

static uint32_t src_px(int x, int y)
{
	/* red ramps in x, green ramps in y, blue checker — a wrong tap or
	   weight shows up in a specific channel. */
	int r = (x * 31) / 319;
	int g = (y * 31) / 223;
	int b = ((x / 8) + (y / 8)) & 1 ? 31 : 0;

	return (uint32_t)r << 19 | (uint32_t)g << 11 | (uint32_t)b << 3;
}

static uint32_t ref_px(const uint32_t *src, int W, int H, int ox, int oy, int scale, int filter)
{
	if (!filter)
		return src[(oy / scale) * WIDTH + (ox / scale)];
	{
		float sx = (float)(ox + 0.5) / (float)scale - 0.5f;
		float sy = (float)(oy + 0.5) / (float)scale - 0.5f;
		int x0 = (int)floorf(sx), y0 = (int)floorf(sy);
		float fx = sx - (float)x0, fy = sy - (float)y0;
		int x1, y1, c;
		uint32_t out = 0;

		if (x0 < 0) { x0 = 0; fx = 0; }
		if (y0 < 0) { y0 = 0; fy = 0; }
		if (x0 > W - 1) { x0 = W - 1; fx = 0; }
		if (y0 > H - 1) { y0 = H - 1; fy = 0; }
		x1 = x0 + 1 < W ? x0 + 1 : W - 1;
		y1 = y0 + 1 < H ? y0 + 1 : H - 1;
		for (c = 0; c < 3; c++)
		{
			int sh = c == 0 ? 19 : (c == 1 ? 11 : 3);
			float a00 = (float)((src[y0 * WIDTH + x0] >> sh) & 31);
			float a10 = (float)((src[y0 * WIDTH + x1] >> sh) & 31);
			float a01 = (float)((src[y1 * WIDTH + x0] >> sh) & 31);
			float a11 = (float)((src[y1 * WIDTH + x1] >> sh) & 31);
			float v = (a00 * (1 - fx) + a10 * fx) * (1 - fy) +
				(a01 * (1 - fx) + a11 * fx) * fy;
			int iv = (int)(v + 0.5f);

			if (iv > 31) iv = 31;
			if (iv < 0) iv = 0;
			out |= (uint32_t)iv << sh;
		}
		return out;
	}
}

int main(void)
{
	int scale, filter, fails = 0;
	int screen, y, x;

	for (screen = 0; screen < SCREENS; screen++)
		for (y = 0; y < HEIGHT; y++)
			for (x = 0; x < WIDTH; x++)
				src_frame[screen][y][x] = src_px(x, y);

	for (scale = 1; scale <= 4; scale++)
	{
		for (filter = 0; filter <= 1; filter++)
		{
			int W = 320, H = HEIGHT;
			int x0 = (DW - 2 * W * scale) / 2, y0 = (DH - H * scale) / 2;
			int maxdiff = 0, bad = 0, checked = 0;

			memset(display_buf, 0, sizeof display_buf);
			memset(&desc, 0, sizeof desc);
			desc.width = (uint32_t)W;
			desc.display_ea = (uint64_t)(uintptr_t)&display_buf[0][0];
			desc.display_pitch = (uint32_t)DW * 4;
			desc.blit_scale = (uint32_t)scale;
			desc.blit_x0 = (uint32_t)x0;
			desc.blit_y0 = (uint32_t)y0;
			desc.blit_dw = (uint32_t)(2 * W * scale);
			desc.has_prev = 1;
			desc.blit_filter = (uint32_t)filter;
			desc.display_enabled[0] = 1;
			desc.display_enabled[1] = 1;
			/* the real band split (224 / 6 SPUs), each band blitted in
			   turn — this exercises every 7-row chunk boundary and the
			   partial last chunk of each band. */
			{
				static const int band_y0[6] = { 0, 37, 74, 112, 149, 186 };
				static const int band_y1[6] = { 37, 74, 112, 149, 186, 224 };
				int b;

				for (b = 0; b < 6; b++)
				{
					desc.y0 = (uint32_t)band_y0[b];
					desc.y1 = (uint32_t)band_y1[b];
					desc.frame_ea = (uint64_t)(uintptr_t)&src_frame[0][0][0];
					dma_blit_prev_band();
				}
			}
			for (screen = 0; screen < SCREENS; screen++)
			{
				for (y = 0; y < H * scale; y++)
				{
					for (x = 0; x < W * scale; x++)
					{
						uint32_t got = display_buf[y0 + y][x0 + screen * W * scale + x];
						uint32_t want = ref_px(&src_frame[screen][0][0], W, H, x, y, scale, filter);
						int c;

						checked++;
						for (c = 0; c < 3; c++)
						{
							int sh = c == 0 ? 19 : (c == 1 ? 11 : 3);
							int d = abs((int)((got >> sh) & 31) - (int)((want >> sh) & 31));

							if (d > maxdiff) maxdiff = d;
							if (d > 1) bad++;
						}
					}
				}
			}
			printf("scale %d filter %d: %d px checked, max channel diff %d, px with diff > 1: %d %s\n",
				scale, filter, checked, maxdiff, bad, bad ? "FAIL" : "ok");
			if (bad) fails++;
		}
	}
	/* b35: the vector helpers against the scalar ones, same inputs, same
	   outputs — the vector lerp (random pixels and weights), the vector
	   horizontal expand (the production path: scalar head + vector +
	   scalar tail) and the vector vertical blend. A wrong shuffle
	   pattern, a wrong mule lane or a wrong shift shows up here, not on
	   the console. */
	{
		uint32_t t_row[320], r0[320], r1[320];
		uint32_t out_s[320 * 4], out_v[320 * 4], tmp_s[320], tmp_v[320];
		int sc, k2, vb = 0;

		srand(12345);
		for (x = 0; x < 320; x++)
		{
			t_row[x] = (uint32_t)(rand() % 32) << 19 | (uint32_t)(rand() % 32) << 11 | (uint32_t)(rand() % 32) << 3;
			r0[x] = (uint32_t)(rand() % 32) << 19 | (uint32_t)(rand() % 32) << 11 | (uint32_t)(rand() % 32) << 3;
			r1[x] = (uint32_t)(rand() % 32) << 19 | (uint32_t)(rand() % 32) << 11 | (uint32_t)(rand() % 32) << 3;
		}
		/* the vector lerp vs the scalar lerp, 4 lanes at a time. */
		{
			int t;

			for (t = 0; t < 1000; t++)
			{
				uint32_t a[4], b[4];
				int w = rand() % 257, lane;

				for (lane = 0; lane < 4; lane++)
				{
					a[lane] = (uint32_t)(rand() % 32) << 19 | (uint32_t)(rand() % 32) << 11 | (uint32_t)(rand() % 32) << 3;
					b[lane] = (uint32_t)(rand() % 32) << 19 | (uint32_t)(rand() % 32) << 11 | (uint32_t)(rand() % 32) << 3;
				}
				{
					vec_uint4 va = { a[0], a[1], a[2], a[3] };
					vec_uint4 vb4 = { b[0], b[1], b[2], b[3] };
					vec_uint4 got = blit_lerp_vec(va, vb4, w);

					for (lane = 0; lane < 4; lane++)
						if (spu_extract(got, lane) != blit_lerp_px(a[lane], b[lane], w))
							vb++;
				}
			}
			printf("vector lerp vs scalar: %d mismatches / 4000 px %s\n", vb, vb ? "FAIL" : "ok");
			if (vb) fails++;
		}
		for (sc = 1; sc <= 4; sc++)
		{
			int kw[4], kp[4];
			uint32_t vec_end, tail0;

			for (k2 = 0; k2 < sc; k2++)
			{
				int d = 2 * k2 + 1 - sc;

				if (d < 0)
				{
					kp[k2] = 1;
					kw[k2] = (d + 2 * sc) * 256 / (2 * sc);
				}
				else
				{
					kp[k2] = 0;
					kw[k2] = d * 256 / (2 * sc);
				}
			}
			memset(out_s, 0, sizeof out_s);
			memset(out_v, 0, sizeof out_v);
			blit_expand_scalar(t_row, out_s, 320, (uint32_t)sc, kw, kp, 0, 320);
			vec_end = (320 - 8) & ~3u;
			tail0 = vec_end + 4;
			if (tail0 < 4)
				tail0 = 4;
			blit_expand_scalar(t_row, out_v, 320, (uint32_t)sc, kw, kp, 0, 4);
			blit_expand_vec(t_row, out_v, 320, (uint32_t)sc, kw, kp);
			blit_expand_scalar(t_row, out_v, 320, (uint32_t)sc, kw, kp, tail0, 320);
			{
				int bad2 = 0, i;

				for (i = 0; i < 320 * sc; i++)
					if (out_s[i] != out_v[i])
						bad2++;
				printf("vector expand scale %d: %d mismatches / %d px %s\n", sc, bad2, 320 * sc, bad2 ? "FAIL" : "ok");
				if (bad2) fails++;
			}
			{
				int bad3 = 0, w2 = rand() % 257, i;

				memset(tmp_s, 0, sizeof tmp_s);
				memset(tmp_v, 0, sizeof tmp_v);
				for (i = 0; i < 320; i++)
					tmp_s[i] = blit_lerp_px(r0[i], r1[i], w2);
				blit_blend_rows_vec(r0, r1, tmp_v, 320, w2);
				for (i = 0; i < 320; i++)
					if (tmp_s[i] != tmp_v[i])
						bad3++;
				printf("vector blend scale %d: %d mismatches / 320 px %s\n", sc, bad3, bad3 ? "FAIL" : "ok");
				if (bad3) fails++;
			}
		}
	}
	return fails ? 1 : 0;
}
