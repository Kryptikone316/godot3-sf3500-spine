/* CPU versions of screen-reading shaders. Shaders are not run, so an item whose shader reads SCREEN_TEXTURE is not
 * drawn unless the game supplies a CPU version: its repository replaces sw_screen_effects.cpp through EXTRA_OVERLAY.
 * Called once for each unrotated rectangle (sprite) of such an item. */
#ifndef SW_SCREEN_EFFECTS_H
#define SW_SCREEN_EFFECTS_H

#include "core/map.h"
#include "core/string_name.h"
#include "core/ustring.h"
#include "core/variant.h"

/* An effect may read the screen up to this far outside its rectangle (and only there): that area is redrawn for it. */
#define SW_SCREEN_EFFECT_MARGIN 32

struct SWScreenRect {
	const String *code; // the shader's code, to recognise which one it is
	const Map<StringName, Variant> *params; // the material's shader parameters that have been set
	uint32_t *pix; // render target, RGBA8 (bytes R,G,B,A); reading it gives the screen drawn so far
	int width, height;
	bool transparent;
	int x0, y0, x1, y1; // the rectangle in target pixels, not clipped
	int clip_x0, clip_y0, clip_x1, clip_y1;
	const uint32_t *tex; // the item's texture (NULL if none)
	int tex_w, tex_h;
	int src_x, src_y, src_w, src_h; // part of the texture the rectangle shows
	float alpha; // modulate alpha
};

void sw_screen_effect(const SWScreenRect &p_rect);

#endif // SW_SCREEN_EFFECTS_H
