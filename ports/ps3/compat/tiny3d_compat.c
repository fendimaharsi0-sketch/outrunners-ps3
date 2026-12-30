/**
 *    Minimal PSL1GHT RSX display layer matching the Tiny3D globals and
 *    3-function API used by ports/ps3 (double-buffered XRGB scanout + XMB
 *    menu state callback), so the port builds cleanly with standard PSL1GHT.
 */
#include "tiny3d.h"
#include "crt_shaders.h"

#include <rsx/rsx.h>
#include <sysutil/sysutil.h>
#include <sys/systime.h>

#include <malloc.h>
#include <stdlib.h>
#include <string.h>

#define TINY3D_CB_SIZE   (1024 * 1024)
#define TINY3D_HOST_SIZE (2 * 1024 * 1024)

#define CRT_TEX_W        1024
#define CRT_TEX_H        256
#define CRT_TEX_PITCH    (CRT_TEX_W * 4)
#define CRT_QUAD_FLOATS  80 /* 4 vertices * (pos2 + uv2 + texel2 + native2 + 3*vec4) */
#define CRT_MODES        4 /* 0: curve, 1: flat, 2: scanline, 3: plain blit */

u32 *Video_buffer[2] = { NULL, NULL };
int Video_currentBuffer = 0;
int Video_pitch = 0;
videoResolution Video_Resolution = { 0, 0 };

static gcmContextData *rsx_ctx = NULL;
static void *rsx_host_mem = NULL;
static u32 fb_offsets[2] = { 0, 0 };
static volatile int menu_active = 0;
static int flip_in_flight = 0;
static u8 video_aspect = 0;

/* RSX CRT shader resources (1 = ready, 0 = uninit, -1 = failed) */
static int crt_state = 0;
static rsxVertexProgram *crt_vp = NULL;
static void *crt_vp_ucode = NULL;
static rsxFragmentProgram *crt_fp[CRT_MODES] = { NULL, NULL, NULL, NULL };
static u32 crt_fp_off[CRT_MODES] = { 0, 0, 0, 0 };
static u32 crt_fp_unit[CRT_MODES] = { 0, 0, 0, 0 };
static u32 *crt_tex[2] = { NULL, NULL };
static u32 crt_tex_off[2] = { 0, 0 };
static void *crt_depth = NULL;
static u32 crt_depth_off = 0;
static float *crt_vbuf = NULL;
static u32 crt_vbuf_off = 0;

static void sysutil_event_cb(u64 status, u64 param, void *usrdata)
{
	(void)param;
	(void)usrdata;
	switch (status)
	{
		case SYSUTIL_DRAW_BEGIN:
		case SYSUTIL_MENU_OPEN:
			menu_active = 1;
			break;
		case SYSUTIL_DRAW_END:
		case SYSUTIL_MENU_CLOSE:
			menu_active = 0;
			break;
		case SYSUTIL_EXIT_GAME:
			exit(0);
			break;
		default:
			break;
	}
}

int tiny3d_Init(u32 vertex_buff_size)
{
	videoState state;
	videoConfiguration vconfig;
	size_t buf_bytes;

	(void)vertex_buff_size;
	if (rsx_ctx)
		return 0;

	rsx_host_mem = memalign(1024 * 1024, TINY3D_HOST_SIZE);
	if (!rsx_host_mem)
		return -1;
	if (rsxInit(&rsx_ctx, TINY3D_CB_SIZE, TINY3D_HOST_SIZE, rsx_host_mem) != 0 || !rsx_ctx)
		return -2;

	if (videoGetState(VIDEO_PRIMARY, 0, &state) != 0)
		return -3;
	if (videoGetResolution(state.displayMode.resolution, &Video_Resolution) != 0)
		return -4;

	Video_pitch = (int)Video_Resolution.width * 4;
	memset(&vconfig, 0, sizeof(vconfig));
	vconfig.resolution = state.displayMode.resolution;
	vconfig.format = VIDEO_BUFFER_FORMAT_XRGB;
	vconfig.pitch = (u32)Video_pitch;
	vconfig.aspect = state.displayMode.aspect;
	video_aspect = state.displayMode.aspect;
	if (videoConfigure(VIDEO_PRIMARY, &vconfig, NULL, 0) != 0)
		return -5;

	gcmSetFlipMode(GCM_FLIP_VSYNC);
	buf_bytes = (size_t)Video_pitch * (size_t)Video_Resolution.height;
	for (int i = 0; i < 2; i++)
	{
		Video_buffer[i] = (u32 *)rsxMemalign(64, buf_bytes);
		if (!Video_buffer[i])
			return -6;
		memset(Video_buffer[i], 0, buf_bytes);
		if (rsxAddressToOffset(Video_buffer[i], &fb_offsets[i]) != 0)
			return -7;
		gcmSetDisplayBuffer((u8)i, fb_offsets[i], (u32)Video_pitch,
			Video_Resolution.width, Video_Resolution.height);
	}
	gcmResetFlipStatus();
	Video_currentBuffer = 0;
	flip_in_flight = 0;
	sysUtilRegisterCallback(SYSUTIL_EVENT_SLOT0, sysutil_event_cb, NULL);
	return 0;
}

void tiny3d_Flip(void)
{
	if (!rsx_ctx)
		return;
	if (flip_in_flight)
	{
		for (int waits = 0; waits < 5000 && gcmGetFlipStatus() != 0; waits++)
			sysUsleep(100);
	}
	if (rsx_ctx->end - rsx_ctx->current < 1024)
	{
		u32 begin_off = 0;
		if (gcmAddressToOffset(rsx_ctx->begin, &begin_off) == 0)
		{
			gcmControlRegister volatile *ctrl = gcmGetControlRegister(rsx_ctx);
			rsxSetJumpCommand(rsx_ctx, begin_off);
			__asm__ volatile("sync" : : : "memory");
			ctrl->put = begin_off;
			for (int waits = 0; waits < 5000 && ctrl->get != begin_off; waits++)
				sysUsleep(30);
			rsx_ctx->current = rsx_ctx->begin;
		}
	}
	gcmResetFlipStatus();
	if (gcmSetFlip(rsx_ctx, (u8)Video_currentBuffer) == 0)
	{
		rsxFlushBuffer(rsx_ctx);
		gcmSetWaitFlip(rsx_ctx);
		rsxFlushBuffer(rsx_ctx);
		flip_in_flight = 1;
		Video_currentBuffer ^= 1;
	}
	else
	{
		flip_in_flight = 0;
	}
	sysUtilCheckCallback();
}

int tiny3d_MenuActive(void)
{
	return menu_active;
}

int tiny3d_Is16x9(void)
{
	return video_aspect == VIDEO_ASPECT_16_9;
}

static void rsx_fifo_ensure_space(u32 needed_words)
{
	if (!rsx_ctx)
		return;
	if ((u32)(rsx_ctx->end - rsx_ctx->current) < needed_words)
	{
		u32 begin_off = 0;
		if (gcmAddressToOffset(rsx_ctx->begin, &begin_off) == 0)
		{
			gcmControlRegister volatile *ctrl = gcmGetControlRegister(rsx_ctx);
			rsxSetJumpCommand(rsx_ctx, begin_off);
			__asm__ volatile("sync" : : : "memory");
			ctrl->put = begin_off;
			for (int waits = 0; waits < 5000 && ctrl->get != begin_off; waits++)
				sysUsleep(30);
			rsx_ctx->current = rsx_ctx->begin;
		}
	}
}

static u32 crt_load_fp(rsxFragmentProgram *p, u32 *unit)
{
	void *uc = NULL;
	void *m = NULL;
	u32 sz = 0;
	u32 off = 0;
	rsxProgramAttrib *a;

	rsxFragmentProgramGetUCode(p, &uc, &sz);
	if (!uc || sz == 0)
		return 0;
	m = rsxMemalign(64, sz);
	if (!m)
		return 0;
	memcpy(m, uc, sz);
	if (rsxAddressToOffset(m, &off) != 0)
		return 0;
	a = rsxFragmentProgramGetAttrib(p, "tex");
	*unit = a ? a->index : 0;
	return off;
}

static int crt_ensure_init(void)
{
	static const unsigned char *const fp_bins[CRT_MODES] = {
		post1_fpo, /* TINY3D_CRT_CURVE (POST=1) */
		post2_fpo, /* TINY3D_CRT_FLAT  (POST=2) */
		post3_fpo, /* TINY3D_CRT_SCANLINE (POST=3) */
		blit_fpo   /* TINY3D_PRESENT_NEAREST / LINEAR */
	};
	u32 sz = 0;
	size_t tex_bytes = (size_t)CRT_TEX_PITCH * (size_t)CRT_TEX_H;
	size_t depth_bytes = (size_t)Video_pitch * (size_t)Video_Resolution.height;
	size_t vbuf_bytes = (size_t)2 * CRT_QUAD_FLOATS * sizeof(float);

	if (crt_state != 0)
		return crt_state > 0 ? 0 : -1;
	if (!rsx_ctx || Video_pitch <= 0 || Video_Resolution.width == 0 || Video_Resolution.height == 0)
		return -1;

	crt_vp = (rsxVertexProgram *)post_vpo;
	rsxVertexProgramGetUCode(crt_vp, &crt_vp_ucode, &sz);
	if (!crt_vp_ucode || sz == 0)
	{
		crt_state = -1;
		return -1;
	}
	for (int i = 0; i < CRT_MODES; i++)
	{
		crt_fp[i] = (rsxFragmentProgram *)fp_bins[i];
		crt_fp_off[i] = crt_load_fp(crt_fp[i], &crt_fp_unit[i]);
		if (crt_fp_off[i] == 0)
		{
			crt_state = -1;
			return -1;
		}
	}
	for (int i = 0; i < 2; i++)
	{
		crt_tex[i] = (u32 *)rsxMemalign(128, tex_bytes);
		if (!crt_tex[i])
		{
			crt_state = -1;
			return -1;
		}
		memset(crt_tex[i], 0, tex_bytes);
		if (rsxAddressToOffset(crt_tex[i], &crt_tex_off[i]) != 0)
		{
			crt_state = -1;
			return -1;
		}
	}
	crt_depth = rsxMemalign(64, depth_bytes);
	if (!crt_depth || rsxAddressToOffset(crt_depth, &crt_depth_off) != 0)
	{
		crt_state = -1;
		return -1;
	}
	crt_vbuf = (float *)rsxMemalign(128, vbuf_bytes);
	if (!crt_vbuf || rsxAddressToOffset(crt_vbuf, &crt_vbuf_off) != 0)
	{
		crt_state = -1;
		return -1;
	}
	memset(crt_vbuf, 0, vbuf_bytes);
	crt_state = 1;
	return 0;
}

static void crt_set_surface(int buf_idx)
{
	gcmSurface sf;
	u32 scr_w = Video_Resolution.width;
	u32 scr_h = Video_Resolution.height;
	float scale[4] = { scr_w * 0.5f, scr_h * -0.5f, 0.5f, 0.0f };
	float offs[4]  = { scr_w * 0.5f, scr_h * 0.5f, 0.5f, 0.0f };

	memset(&sf, 0, sizeof(sf));
	sf.colorFormat = GCM_SURFACE_X8R8G8B8;
	sf.colorTarget = GCM_SURFACE_TARGET_0;
	sf.colorLocation[0] = GCM_LOCATION_RSX;
	sf.colorOffset[0] = fb_offsets[buf_idx];
	sf.colorPitch[0] = (u32)Video_pitch;
	for (int i = 1; i < 4; i++)
	{
		sf.colorLocation[i] = GCM_LOCATION_RSX;
		sf.colorOffset[i] = 0;
		sf.colorPitch[i] = 64;
	}
	sf.depthFormat = GCM_SURFACE_ZETA_Z24S8;
	sf.depthLocation = GCM_LOCATION_RSX;
	sf.depthOffset = crt_depth_off;
	sf.depthPitch = (u32)Video_pitch;
	sf.type = GCM_SURFACE_TYPE_LINEAR;
	sf.antiAlias = GCM_SURFACE_CENTER_1;
	sf.width = (u16)scr_w;
	sf.height = (u16)scr_h;
	rsxSetSurface(rsx_ctx, &sf);
	rsxSetViewport(rsx_ctx, 0, 0, (u16)scr_w, (u16)scr_h, 0.0f, 1.0f, scale, offs);
	rsxSetScissor(rsx_ctx, 0, 0, (u16)scr_w, (u16)scr_h);
	rsxSetColorMask(rsx_ctx, GCM_COLOR_MASK_B | GCM_COLOR_MASK_G | GCM_COLOR_MASK_R | GCM_COLOR_MASK_A);
	rsxSetColorMaskMrt(rsx_ctx, 0);
	rsxSetDepthTestEnable(rsx_ctx, GCM_FALSE);
	rsxSetDepthWriteEnable(rsx_ctx, GCM_FALSE);
	rsxSetCullFaceEnable(rsx_ctx, GCM_FALSE);
	rsxSetBlendEnable(rsx_ctx, GCM_FALSE);
	rsxSetUserClipPlaneControl(rsx_ctx,
		GCM_USER_CLIP_PLANE_DISABLE, GCM_USER_CLIP_PLANE_DISABLE, GCM_USER_CLIP_PLANE_DISABLE,
		GCM_USER_CLIP_PLANE_DISABLE, GCM_USER_CLIP_PLANE_DISABLE, GCM_USER_CLIP_PLANE_DISABLE);
}

static void crt_bind_texture(u32 unit, u32 offset, int linear)
{
	gcmTexture t;

	memset(&t, 0, sizeof(t));
	t.format = GCM_TEXTURE_FORMAT_A8R8G8B8 | GCM_TEXTURE_FORMAT_LIN | GCM_TEXTURE_FORMAT_NRM;
	t.mipmap = 1;
	t.dimension = GCM_TEXTURE_DIMS_2D;
	t.cubemap = GCM_FALSE;
	t.remap = ((GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_B_SHIFT) |
	           (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_G_SHIFT) |
	           (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_R_SHIFT) |
	           (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_A_SHIFT) |
	           (GCM_TEXTURE_REMAP_COLOR_B << GCM_TEXTURE_REMAP_COLOR_B_SHIFT) |
	           (GCM_TEXTURE_REMAP_COLOR_G << GCM_TEXTURE_REMAP_COLOR_G_SHIFT) |
	           (GCM_TEXTURE_REMAP_COLOR_R << GCM_TEXTURE_REMAP_COLOR_R_SHIFT) |
	           (GCM_TEXTURE_REMAP_COLOR_A << GCM_TEXTURE_REMAP_COLOR_A_SHIFT));
	t.width = CRT_TEX_W;
	t.height = CRT_TEX_H;
	t.depth = 1;
	t.location = GCM_LOCATION_RSX;
	t.pitch = CRT_TEX_PITCH;
	t.offset = offset;
	rsxInvalidateTextureCache(rsx_ctx, GCM_INVALIDATE_TEXTURE);
	rsxLoadTexture(rsx_ctx, unit, &t);
	rsxTextureControl(rsx_ctx, unit, GCM_TRUE, 0 << 8, 12 << 8, GCM_TEXTURE_MAX_ANISO_1);
	rsxTextureFilter(rsx_ctx, unit, 0,
		linear ? GCM_TEXTURE_LINEAR : GCM_TEXTURE_NEAREST,
		linear ? GCM_TEXTURE_LINEAR : GCM_TEXTURE_NEAREST,
		GCM_TEXTURE_CONVOLUTION_QUINCUNX);
	rsxTextureWrapMode(rsx_ctx, unit, GCM_TEXTURE_CLAMP_TO_EDGE, GCM_TEXTURE_CLAMP_TO_EDGE, GCM_TEXTURE_CLAMP_TO_EDGE,
		0, GCM_TEXTURE_ZFUNC_LESS, 0);
}

int tiny3d_PresentCRT(int mode, const u32 *src0, int w0, const u32 *src1, int w1,
	int src_h, int src_stride, int dst_x0, int dst_y0, int dst_w, int dst_h)
{
	int slot = Video_currentBuffer & 1;
	int mode_idx;
	int linear = 1;
	int total_w = 0;
	u32 *tex;
	float *q;
	u32 voff;
	float scr_w, scr_h;
	float X0, Y0, X1, Y1;
	float u0, v0, u1, v1, tx, ty;
	float cp[3][4] = {
		{ 1.0f, 0.0f, 0.0f, 0.0f },
		{ 0.0f, 1.0f, 0.0f, 0.0f },
		{ 0.0f, 0.0f, 1.0f, 0.0f }
	};

	if (mode == TINY3D_CRT_CURVE || mode == TINY3D_CRT_FLAT || mode == TINY3D_CRT_SCANLINE)
		mode_idx = mode - 1;
	else if (mode == TINY3D_PRESENT_NEAREST)
	{
		mode_idx = 3;
		linear = 0;
	}
	else if (mode == TINY3D_PRESENT_LINEAR)
	{
		mode_idx = 3;
		linear = 1;
	}
	else
		return -1;
	if (!src0)
		w0 = 0;
	if (!src1)
		w1 = 0;
	total_w = w0 + w1;
	if (total_w <= 0 || total_w > CRT_TEX_W || src_h <= 0 || src_h > CRT_TEX_H)
		return -1;
	if (crt_ensure_init() != 0)
		return -1;

	/* Copy shown screen row(s) side-by-side into the RSX texture slot */
	tex = crt_tex[slot];
	for (int y = 0; y < src_h; y++)
	{
		u32 *dst_row = tex + y * CRT_TEX_W;
		if (w0 > 0)
			memcpy(dst_row, src0 + y * src_stride, (size_t)w0 * sizeof(u32));
		if (w1 > 0)
			memcpy(dst_row + w0, src1 + y * src_stride, (size_t)w1 * sizeof(u32));
	}

	rsx_fifo_ensure_space(4096);
	crt_set_surface(slot);
	rsxSetClearColor(rsx_ctx, 0x00000000u);
	rsxClearSurface(rsx_ctx, GCM_CLEAR_R | GCM_CLEAR_G | GCM_CLEAR_B | GCM_CLEAR_A);
	crt_bind_texture(crt_fp_unit[mode_idx], crt_tex_off[slot], linear);

	scr_w = (float)Video_Resolution.width;
	scr_h = (float)Video_Resolution.height;
	X0 = (float)dst_x0 / scr_w * 2.0f - 1.0f;
	Y0 = 1.0f - (float)dst_y0 / scr_h * 2.0f;
	X1 = (float)(dst_x0 + dst_w) / scr_w * 2.0f - 1.0f;
	Y1 = 1.0f - (float)(dst_y0 + dst_h) / scr_h * 2.0f;
	u0 = 0.0f;
	v0 = 0.0f;
	u1 = (float)total_w / (float)CRT_TEX_W;
	v1 = (float)src_h / (float)CRT_TEX_H;
	tx = 1.0f / (float)CRT_TEX_W;
	ty = 1.0f / (float)CRT_TEX_H;
	cp[0][3] = u1 - u0;
	cp[1][3] = v1 - v0;
	cp[2][3] = v0;

	q = crt_vbuf + slot * CRT_QUAD_FLOATS;
	voff = crt_vbuf_off + (u32)(slot * CRT_QUAD_FLOATS * (int)sizeof(float));
	{
		float v[4][8] = {
			{ X0, Y0, u0, v0, tx, ty, 0.0f, 0.0f },
			{ X1, Y0, u1, v0, tx, ty, 1.0f, 0.0f },
			{ X0, Y1, u0, v1, tx, ty, 0.0f, 1.0f },
			{ X1, Y1, u1, v1, tx, ty, 1.0f, 1.0f }
		};
		for (int k = 0; k < 4; k++)
		{
			memcpy(q + k * 20, v[k], sizeof(v[k]));
			memcpy(q + k * 20 + 8, cp, sizeof(cp));
		}
	}
	__asm__ volatile("sync" : : : "memory");
	rsxInvalidateVertexCache(rsx_ctx);
	rsxBindVertexArrayAttrib(rsx_ctx, GCM_VERTEX_ATTRIB_POS,  0, voff,      80, 2, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
	rsxBindVertexArrayAttrib(rsx_ctx, GCM_VERTEX_ATTRIB_TEX0, 0, voff + 8,  80, 2, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
	rsxBindVertexArrayAttrib(rsx_ctx, GCM_VERTEX_ATTRIB_TEX1, 0, voff + 16, 80, 2, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
	rsxBindVertexArrayAttrib(rsx_ctx, GCM_VERTEX_ATTRIB_TEX2, 0, voff + 24, 80, 2, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
	rsxBindVertexArrayAttrib(rsx_ctx, GCM_VERTEX_ATTRIB_TEX3, 0, voff + 32, 80, 4, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
	rsxBindVertexArrayAttrib(rsx_ctx, GCM_VERTEX_ATTRIB_TEX4, 0, voff + 48, 80, 4, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
	rsxBindVertexArrayAttrib(rsx_ctx, GCM_VERTEX_ATTRIB_TEX5, 0, voff + 64, 80, 4, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
	rsxLoadVertexProgram(rsx_ctx, crt_vp, crt_vp_ucode);
	rsxLoadFragmentProgramLocation(rsx_ctx, crt_fp[mode_idx], crt_fp_off[mode_idx], GCM_LOCATION_RSX);
	rsxDrawVertexArray(rsx_ctx, GCM_TYPE_TRIANGLE_STRIP, 0, 4);
	rsxBindVertexArrayAttrib(rsx_ctx, GCM_VERTEX_ATTRIB_TEX3, 0, 0, 0, 0, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
	rsxBindVertexArrayAttrib(rsx_ctx, GCM_VERTEX_ATTRIB_TEX4, 0, 0, 0, 0, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
	rsxBindVertexArrayAttrib(rsx_ctx, GCM_VERTEX_ATTRIB_TEX5, 0, 0, 0, 0, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
	return 0;
}
