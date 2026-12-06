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

int tiny3d_Init(u32 vertex_buff_size);
void tiny3d_Flip(void);
int tiny3d_MenuActive(void);

#ifdef __cplusplus
}
#endif

#endif
