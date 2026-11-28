#!/bin/sh
# Regenerate ports/ps3/spu/test_blit_filter.c from ports/ps3/spu/video_spu.c.
# The blit functions are extracted VERBATIM (brace-depth, from the function
# header to its closing brace) so the test always runs the real code — edit
# video_spu.c, re-run this script, re-run the test.
#   sh gen_test_blit_filter.sh && gcc -O2 -std=gnu11 -Wall test_blit_filter.c -o /tmp/test_blit_filter -lm && /tmp/test_blit_filter
set -e
cd "$(dirname "$0")"
OUT=test_blit_filter.c
SRC=video_spu.c

extract() {
	awk -v fn="$1" '
		!active && index($0, "static") == 1 && index($0, fn "(") > 0 { active=1; depth=0; seen=0 }
		active {
			print
			line = $0
			n = gsub(/\{/, "{", line)
			m = gsub(/\}/, "}", line)
			depth += n - m
			if (n > 0) seen=1
			if (seen && depth == 0) { active=0; seen=0; print "" }
		}
	' "$SRC"
}

{
cat <<'EOF'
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
EOF
extract blit_lerp_px
extract blit_lerp_vec
extract blit_expand_scalar
extract blit_expand_vec
extract blit_blend_rows_vec
extract dma_blit_chunk
extract dma_blit_chunk_filter
extract dma_blit_prev_band
cat <<'EOF'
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
EOF
} > "$OUT"
echo "wrote $OUT"
