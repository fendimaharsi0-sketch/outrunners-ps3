/**
 *    Minimal PSL1GHT RSX display layer matching the Tiny3D globals and
 *    3-function API used by ports/ps3 (double-buffered XRGB scanout + XMB
 *    menu state callback), so the port builds cleanly with standard PSL1GHT.
 */
#include "tiny3d.h"

#include <rsx/rsx.h>
#include <sysutil/sysutil.h>
#include <sys/systime.h>

#include <malloc.h>
#include <stdlib.h>
#include <string.h>

#define TINY3D_CB_SIZE   (1024 * 1024)
#define TINY3D_HOST_SIZE (2 * 1024 * 1024)

u32 *Video_buffer[2] = { NULL, NULL };
int Video_currentBuffer = 0;
int Video_pitch = 0;
videoResolution Video_Resolution = { 0, 0 };

static gcmContextData *rsx_ctx = NULL;
static void *rsx_host_mem = NULL;
static u32 fb_offsets[2] = { 0, 0 };
static volatile int menu_active = 0;
static int flip_in_flight = 0;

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
