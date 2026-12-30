#ifndef OUTRUNNERS_TINY3D_COMPAT_H
#define OUTRUNNERS_TINY3D_COMPAT_H

#include <ppu-types.h>
#include <sysutil/video.h>

#ifdef __cplusplus
extern "C" {
#endif

extern u32 *Video_buffer[2];
extern int Video_currentBuffer;
extern int Video_pitch;
extern videoResolution Video_Resolution;

enum
{
	TINY3D_CRT_OFF = 0,
	TINY3D_CRT_CURVE = 1,
	TINY3D_CRT_FLAT = 2,
	TINY3D_CRT_SCANLINE = 3,
	TINY3D_PRESENT_NEAREST = 4,
	TINY3D_PRESENT_LINEAR = 5
};

int tiny3d_Init(u32 vertex_buff_size);
void tiny3d_Flip(void);
int tiny3d_MenuActive(void);
int tiny3d_Is16x9(void);
int tiny3d_PresentCRT(int mode, const u32 *src0, int w0, const u32 *src1, int w1,
	int src_h, int src_stride, int dst_x0, int dst_y0, int dst_w, int dst_h);

#ifdef __cplusplus
}
#endif

#endif
