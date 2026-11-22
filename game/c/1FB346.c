/* Spr_Draw - draw a sprite instance at a position.
 *
 * spr: the instance (object+$2E).  x, y: where (pixels; Actor_Draw passes screen coordinates).
 * Its frame is uploaded when stale (queued). Nothing when no frame is uploaded. By definition
 * type: preloaded ($20) or raw-tile ($18/$19) pieces go into the hardware sprite list at x/y +$80,
 * with its tileBase: Spr_EmitPre / Spr_EmitStream when the frame's bounding box lies within
 * (g_CameraX, g_CameraY) .. +(320, 224) of x/y (note: x/y are compared with the camera position
 * itself), else the clipping Spr_EmitPreClip / Spr_EmitStreamClip; a sprite carrying objects uses
 * Spr_EmitPreLinked (at +$80) / Spr_EmitStreamLinked (at x, y: it adds the $80 itself). */
#include "xmen2.h"

/* NATIVE, 16:9 (phase 6): always the clipping emitters. The test for the unclipped ones compares
   screen x with the camera position itself, so a frame past the view's right edge can go out
   unclipped, its x past 511, and the VDP's 9 bits put it into the wide view's left margin. */
#if defined(XMEN2_NATIVE)
#define NO_CLIP_OK	!WS &&
#ifdef __cplusplus
extern "C"
#endif
void hd_obj_draw(int x, int y, int flags, long def, int frame, int type, int tile_lo, int tile_hi);	/* hd.cpp */
#else
#define NO_CLIP_OK
#endif

void Spr_Draw(SprInst *spr, short x, short y)
{
	short frame;
	short tile = spr->tileBase;
	register short type;
	SprFrame *f;
#ifndef XMEN2_MPW
	SprDef *def;
#endif

	if ((spr->flags & 0x20) == 0)
		Spr_UploadFrame(spr, 0);
	frame = spr->uploaded;
	if (frame == 0xFF)
		return;
#ifdef XMEN2_MPW
	type = ((SprDef *)spr->def)->type;
	f = SPR_FRAME(spr->def, frame);
#else
	def = (SprDef *)spr->def;
	if (!def)	/* no definition: the 68000 reads the vector table (type $00: nothing drawn) */
		def = (SprDef *)Vectors;
	type = def->type;
	f = SPR_FRAME(def, frame);
#endif
#if defined(XMEN2_NATIVE)
	{	/* hd_textures: which VRAM tiles this frame of this object uses (whole-object HD pictures, hd.cpp) */
		int lo = 0x7FFF, hi = -1, i;
		if (type == 0x20) {
			SprPiecePre *p = (SprPiecePre *)((u8 *)def + (u16)f->pieces);
			for (i = 0; i < (u8)f->pieceCount; i++, p++) {
				int t = p->tile & 0x7FF, sz = p->attr & 0xF, nt = ((sz >> 2) + 1) * ((sz & 3) + 1);
				if (p->attr & 0x4000)	/* not uploaded yet */
					continue;
				if (t < lo) lo = t;
				if (t + nt - 1 > hi) hi = t + nt - 1;
			}
		} else if (type == 0x18 || type == 0x19) {
			lo = tile; hi = tile + (u8)f->tileCount - 1;
		}
		if (hi >= lo)
			hd_obj_draw(x, y, (int)spr->flags, (long)spr->def.raw(), (int)frame, type, lo, hi);
	}
#endif
	if (type == 0x20) {
		if (spr->firstChild == 0xFF) {
			if (NO_CLIP_OK f->left + x >= g_CameraX && f->right + x <= g_CameraX + 0x140
			    && f->top + y > g_CameraY && f->bottom + y <= g_CameraY + 0xE0)
				Spr_EmitPre(spr, x + 0x80, y + 0x80, tile);
			else
				Spr_EmitPreClip(spr, x + 0x80, y + 0x80, tile);
		} else
			Spr_EmitPreLinked(spr, x + 0x80, y + 0x80, tile);
	} else if (type == 0x18 || type == 0x19) {
		if (spr->firstChild == 0xFF) {
			if (NO_CLIP_OK f->left + x >= g_CameraX && f->right + x <= g_CameraX + 0x140
			    && f->top + y > g_CameraY && f->bottom + y <= g_CameraY + 0xE0)
				Spr_EmitStream(spr, x + 0x80, y + 0x80, tile);
			else
				Spr_EmitStreamClip(spr, x + 0x80, y + 0x80, tile);
		} else
			Spr_EmitStreamLinked(spr, x, y, tile);
	}
}
