/* hd.h - hd_textures: the picture drawn at 2x-4x the Genesis's resolution, with a folder of PNGs
 * standing in for the game's 8x8 tiles (platform/native/hd.cpp; docs/HD_TEXTURES.md).
 *
 * The game and its 1x picture are exactly as without the option. The VDP renderer tags every pixel
 * with the pattern (tile) it came from (gvdp_set_tag_out); hd_row() then draws that pixel as an SxS
 * block: from the tile's HD PNG when the pack has one (flipped as the game flipped the tile, its
 * colors moved with the game's palette: fades, flashes, character palettes), else the pixel's own
 * color. Presentation only: no game state, no netplay state, no digest.
 */
#ifndef XMEN2_HD_H
#define XMEN2_HD_H

#include <stdint.h>

struct HdBuffer { const uint32_t *px; int scale; };   /* S*512 x S*480 ARGB */

void hd_window_open(void);                 /* a played run has a window: HD may draw (host_open) */
bool hd_enabled(void);                     /* the option is on, a window is open (or XMEN2_HD_TEST) */
int  hd_scale(void);                       /* 2-4 (hd_dump alone: 4) */
void hd_set_main(const uint32_t *fb1x);    /* the main 1x buffer (main.cpp's s_fb) */
void hd_set_target(const uint32_t *fb1x);  /* the 1x buffer the next render goes to (plat_scan_target) */
uint32_t *hd_frame_begin(int h, const uint8_t *vram, const uint32_t *cram_argb);   /* tag buffer, or null: no HD this frame */
void hd_set_under(const uint8_t *idx, const uint32_t *tags);   /* what plane A covers, per column (gvdp_set_under_out) */
void hd_row(int row, const uint32_t *argb1x, const uint32_t *tags, int n, const uint32_t *cram_argb);
void hd_frame_end(int w, int h);           /* the frame is rendered: dumps and snapshots */
bool hd_buffer_for(const uint32_t *fb1x, HdBuffer *out);   /* the HD picture drawn with that 1x buffer */
void hd_osd_into(const uint32_t *orig1x, const uint32_t *over1x, int stride, int w, int h, uint32_t *hd, int hd_stride);
void hd_request_snapshot(void);            /* F8 (host_sdl.cpp): the next frame is saved for painting over */
void hd_request_level(void);               /* F7: the level's whole maps are saved (hd.cpp, "the whole level") */
extern "C" void hd_player_draw(int x, int y, int flags, long def, int frame, int tile0);   /* player 1's sprite this frame: screen origin, SprInst flags, definition, frame */
extern "C" void hd_pose_log(long def, int frame, int tile0, int tiles);   /* XMEN2_POSE_LOG=1: player 1's frame each draw */
extern "C" int hd_pose_force(int *bank, int *frame, int tile0, int tiles);   /* XMEN2_POSE_SWEEP: 1 = show this Wolverine frame */
bool hd_loading(void);                     /* a stage's HD art is still being read (the game waits: host_sdl.cpp) */
void hd_shot_if_wanted(uint64_t frame);    /* XMEN2_HD_SHOTS=n,m + XMEN2_DUMP_DIR: that frame's HD picture as a PNG */

#endif
