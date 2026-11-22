/* XPlayer_Draw - XPLAYER class slot +$1A: draw the player and its hit spark, when its body box (40 px
 * around it) touches the screen.
 *
 * self: the player.
 * The hit spark (g_HitSparkSpr, Spr_Draw) shows at sparkX/sparkY while sparkTimer counts down
 * (2 a frame in two-player mode). Blinking (flags6 $40) draws the player on odd g_LevelFrame
 * only. Its frame's tiles are uploaded when stale (Spr_UploadFrame18); nothing when no frame
 * is uploaded; then the sprite pieces (Spr_EmitStream) at its screen position + $80, animDist
 * behind for a distance-driven animation (as ACTOR Draw).
 * (The frame's record is looked up and never used.) */
#include "xmen2.h"

#if defined(XMEN2_NATIVE)
#ifdef __cplusplus
extern "C"
#endif
int hd_pose_force(int *bank, int *frame, int tile0, int tiles);	/* XMEN2_POSE_SWEEP (platform/native/hd.cpp) */
#ifdef __cplusplus
extern "C"
#endif
void hd_pose_log(long def, int frame, int tile0, int tiles);	/* XMEN2_POSE_LOG */
#ifdef __cplusplus
extern "C"
#endif
void hd_player_draw(int x, int y, int flags, long def, int frame, int tile0);	/* whole-character HD overlay (hd.cpp) */
#ifdef __cplusplus
extern "C"
#endif
void hd_obj_draw(int x, int y, int flags, long def, int frame, int type, int tile_lo, int tile_hi);
#endif

void XPlayer_Draw(register XPlayer *self)
{
	SprInst *spr;
	short frame;

	spr = &self->spr;
	/* the game's bound (ACT_, phase 6 R8): the spark's timer and the frame's upload are the game's;
	   the box's 40 px reach into the margins */
	if (self->boxLeft - 40 - g_CameraX <= ACT_R(320) && self->boxRight + 40 - g_CameraX >= ACT_L(0)
	    && self->boxTop - 40 - g_CameraY <= 224 && self->boxBottom + 40 - g_CameraY >= 0) {
		if (self->sparkTimer) {
			self->sparkTimer -= g_TwoPlayerStep + 1;
			Spr_Draw(&g_HitSparkSpr, self->sparkX - g_CameraX, self->sparkY - g_CameraY);
		}
		if (self->flags6 & 0x40 && (g_LevelFrame & 1) == 0)
			return;
#if defined(XMEN2_NATIVE)
		if (self == &g_Player1)
			hd_pose_log((long)spr->def.raw(), (int)spr->frame, spr->tileBase, spr->tileCount);
		{
			int bank, fr;
			if (self == &g_Player1 && hd_pose_force(&bank, &fr, spr->tileBase, spr->tileCount)) {	/* pose sweep: this frame */
				void *d = bank ? CODEPTR(Art_PlayerSpr3) : CODEPTR(Art_EvilWolverineSpr);
				if (spr->def != d || spr->frame != fr || spr->uploaded != fr) {
					spr->def = d;
					spr->frame = (u8)fr;
					spr->flags &= ~0x20;
					spr->uploaded = 0xFF;
				}
			}
		}
#endif
		if ((spr->flags & 0x20) == 0)
			Spr_UploadFrame18(spr);
		frame = spr->uploaded;
		if (frame != 0xFF) {
			SprFrame *rec = SPR_FRAME(spr->def, frame);
			short x = self->anim && (*(u8 *)self->anim & 0x30) == 0x20
				? ((self->x - self->animDist) >> 8) - g_CameraX : (self->x >> 8) - g_CameraX;
			short y = self->anim && (*(u8 *)self->anim & 0x30) == 0x30
				? ((self->y - self->animDist) >> 8) - g_CameraY : (self->y >> 8) - g_CameraY;

#if defined(XMEN2_NATIVE)
			if (self == &g_Player1)
				hd_player_draw(x, y, (int)spr->flags, (long)spr->def.raw(), (int)frame, (int)spr->tileBase);
			else	/* other players' and enemies' (XPLAYER class) pictures: like any object */
				hd_obj_draw(x, y, (int)spr->flags, (long)spr->def.raw(), (int)frame, 0x18, (int)spr->tileBase,
					(int)spr->tileBase + (u8)rec->tileCount - 1);
			if (WS)	/* phase 6, 16:9: pieces reach past the box test; clip them to the wide view */
				Spr_EmitStreamClip(spr, x + 0x80, y + 0x80, self->spr.tileBase);
			else
#endif
			Spr_EmitStream(spr, x + 0x80, y + 0x80, self->spr.tileBase);
		}
	}
}
