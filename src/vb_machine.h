/*
 * The Virtual Boy, without a frontend: Beetle VB (Mednafen) as a machine the
 * console (src/main_vb.c) and the PC (host/vb_host.cpp) drive the same way.
 * From Beetle VB's libretro.cpp (GPL v2), with the libretro side, the
 * settings, the cheats and the 3D modes taken out.
 */
#ifndef VB_MACHINE_H
#define VB_MACHINE_H
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The pad's bits (Beetle VB's order) */
enum {
   VB_PAD_A = 1 << 0, VB_PAD_B = 1 << 1, VB_PAD_R = 1 << 2, VB_PAD_L = 1 << 3,
   VB_PAD_RU = 1 << 4, VB_PAD_RR = 1 << 5,          /* right d-pad */
   VB_PAD_LR = 1 << 6, VB_PAD_LL = 1 << 7, VB_PAD_LD = 1 << 8, VB_PAD_LU = 1 << 9,   /* left d-pad */
   VB_PAD_START = 1 << 10, VB_PAD_SELECT = 1 << 11,
   VB_PAD_RL = 1 << 12, VB_PAD_RD = 1 << 13,
};

#define VB_FPS 50.27

/* The cartridge: `rom` stays the caller's for as long as the game runs (it
 * may be in flash: it is never written); a power of 2, 256 bytes to 16 MB.
 * Under 64 KB it is mirrored into a copy. 0 = not a VB image. */
int vb_load(const uint8_t *rom, size_t size, int sample_rate);
void vb_unload(void);
/* the V810 -> Thumb-2 recompiler (Cortex-M7 only): its code goes in `code`
 * (executable RAM). 0: not available, the interpreter runs. */
int vb_rec_init(uint8_t *code, uint32_t size);
void vb_rec_stats(uint32_t out[6]);   /* blocks, flushes, block runs, steps, code bytes */
void vb_reset(void);

/* The picture: the left eye, one byte per pixel, the shade (0-3; 0 when the
 * display is off), `pitch` bytes a line, 224 lines. width 384: every column;
 * width 320: one in six left out (5 kept of 6). pixels NULL: no picture
 * (a skipped frame). It is written while the next frame runs. */
void vb_set_output(uint8_t *pixels, int pitch, int width);
/* The 4 shades' brightness now (0-255), from the VIP's BRTA/BRTB/BRTC */
void vb_brightness(int out[4]);

/* One frame. `sound`: stereo pairs, room for `max` of them; returns how many. */
int vb_frame(uint16_t pad, int16_t *sound, int max);

/* Save states, to and from an open FILE * (Mednafen's format). 1 = done. */
int vb_state_save(void *file);
int vb_state_load(void *file, long size);

/* The cartridge's RAM (saves), its size (0: none) */
uint8_t *vb_sram(size_t *size);

#ifdef __cplusplus
}
#endif
#endif
