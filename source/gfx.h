// Exported textures (atlas and room backgrounds) and drawing primitives.
#pragma once
#include <citro2d.h>
#include "assets.h"
#include "avatar_effects.h"
bool gfx_avatar_effect(u64 key,u16 effect,const AvatarFxDraw *parts,unsigned count,bool mirrored,float x,float y,float scale,u8 alpha);
bool gfx_battle_load(int arena);
void gfx_battle_free(void);
void gfx_battle_blend(int mode);
void gfx_battle_sprite(unsigned id,float x,float y,float kx,float ky,u32 color,float left,float top,float right,float bottom);

void gfx_modulate(u32 color);
void gfx_highlight(int kind,u32 rgb,int strength);
bool gfx_init(void);
void gfx_exit(void);
/** Region of an atlas page drawn at (x, y). `flip` mirrors horizontally in place. */
void gfx_sprite(int page, int sx, int sy, int sw, int sh, float x, float y, float scale, bool flip, u32 color);
/** Furniture layer: loads its texture from romfs:/furni on demand (LRU cache). */
void gfx_furni(u16 def, const FurniPart *part, float x, float y, float scale, u32 color);
/** Like gfx_furni; false when the texture is not loaded yet (the caller can try again later). */
bool gfx_furni_drawn(u16 def, const FurniPart *part, float x, float y, float scale, u32 color);
/** Catalogue icon of a furniture item, centered on (cx, cy) and shrunk to fit `box`. */
void gfx_furni_icon(u16 def, float cx, float cy, float box);
/** Catalogue icon at a whole-number zoom (top-screen preview). */
void gfx_furni_icon_scaled(u16 def, float cx, float cy, float k);
/** Preloads a furniture texture (when entering a room). */
void gfx_furni_preload(u16 def);
/** Furniture texture loads and evictions since the last call, and the cache size and budget. */
void gfx_perf_take(u32 *loads, u32 *evictions, u32 *bytes, u32 *budget);
/** Pet part with its breed palette; `solid` paints it a single color (shadow). */
void gfx_pet(int palette, const PetPart *p, float x, float y, float scale, bool flip, u32 color, bool solid);
/** Call once per frame: frees old textures when over budget. */
void gfx_frame(void);
/** Call after FrameBegin, before drawing either screen. */
void gfx_suspend_room(void);
bool gfx_snow_load(void);
void gfx_snow_free(void);
void gfx_snow_sprite(unsigned id, float x, float y, float kx, float ky, u32 color,
                     float left, float top, float right, float bottom);
void gfx_filter(bool linear);
void gfx_additive(bool on);
/** Pre-rendered background of a classic room; NULL if not packed. */
const RoomBackground *gfx_room(const char *model);
/** Frees the loaded room background. */
void gfx_room_release(void);
void gfx_room_draw(const RoomBackground *bg, float x, float y, float scale);
bool gfx_room_ready(const RoomBackground *bg);
/** Loads the pages of a layered public room (freeing the previous one). NULL if it has none. */
const Scene *gfx_scene(const char *model);
void gfx_scene_sprite(const SceneSprite *s, float x, float y, float zoom, u8 alpha);
/** Activity artwork of the loaded scene by name (NULL when this room has none). */
const SceneArt *gfx_art(const char *name);
/** Draws it with its top-left at (x, y), scaled kx/ky, multiplied by `color`. */
void gfx_art_draw(const SceneArt *a, float x, float y, float kx, float ky, u32 color);
/** Second pass in a solid color with alpha (teal water veil, like source-atop on the web). */
void gfx_sprite_solid(int page, int sx, int sy, int sw, int sh, float x, float y, float sx_scale, float sy_scale, bool flip, u32 color);
/** Like gfx_sprite with separate x and y scales. */
void gfx_sprite_xy(int page, int sx, int sy, int sw, int sh, float x, float y, float kx, float ky, bool flip, u32 color);

// Text with the system font.
void text_begin(void);
/** Draws and returns the width in pixels. `align`: 0 left, 1 center, 2 right. */
float text_draw(const char *s, float x, float y, float size, u32 color, int align);
float text_width(const char *s, float size);
/** Cuts `s` with "…" so it does not exceed `max` pixels. */
void text_fit(char *s, float size, float max);

void fill_rect(float x, float y, float w, float h, u32 color);
void fill_round(float x, float y, float w, float h, float r, u32 color);

bool gfx_fastfood_load(void);
void gfx_fastfood_free(void);
void gfx_fastfood_sprite(unsigned id, float x, float y, float kx, float ky, u32 color,
                     float left, float top, float right, float bottom);
