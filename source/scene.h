// Top screen: the room at native resolution (64×32 per tile).
#pragma once
#include "common.h"

#define TOP_W 400
#define TOP_H 240

void scene_room_changed(u64 now);
void scene_chat(u32 eid, const char *text, u64 now);
void scene_draw(u64 now);
bool scene_animation_active(u64 now);
/** Toggles between 1:1 following the avatar and the overview. */
void scene_toggle_overview(void);
bool scene_overview(void);
/** Water tile in the pool. */
bool scene_water_tile(int x, int y);
void scene_mark_destination(int x, int y, u64 now);
void scene_select(u32 eid);
u32 scene_selected(void);
/** Pixel-art handheld over 3DS players (12×13 px × k). */
void console_badge(float x, float y, float k);
/** Badge of a native device (DEVICE_*): 3DS 12×13, Switch 14×9, Vita 12×9. */
void device_badge(int device, float x, float y, float k);
/** The same badge in a chosen console colour (0..BADGE_STYLE_COUNT-1, see BADGE_STYLE_NAMES). */
void device_badge_styled(int device, int style, float x, float y, float k);
extern const char *const BADGE_STYLE_NAMES[];
void device_badge_size(int device, int *w, int *h);

/** Ghost furniture in build mode (like renderer.ghost on the web). */
typedef struct {
  bool on, wall, ok;
  u8 z_fine;
  u16 def;
  int x, y, rot, z;
  u32 ignore; /* item being moved (not drawn in its old place) */
} Ghost;
extern Ghost G;
/** True while the ghost was moved in the last moments (build mode then draws every tick). */
bool build_busy(u64 now);
/** The part of the room the top screen shows, in world pixels (iso coordinates, floor level). */
void scene_view_rect(float *x0, float *y0, float *x1, float *y1);
/** Build Desk plan: real furniture sprites at map scale (see scene.c). */
bool scene_draw_plan(float ox, float oy, float k, bool ghost_only, u8 alpha);
/** Build Desk plan: the room's own background art at plan scale.
    1 drawn, 0 the room has none, -1 not ready yet (repainting). */
int scene_draw_plan_room(float ox, float oy, float k);
/** Build Desk plan: vertical screen range the plan occupies (items outside are skipped). */
void scene_plan_clip(float y0, float y1);
int scene_avatar_count(void);
/** "Ⓐ action" prompt at the bottom of the top screen (NULL hides it). */
void scene_prompt(const char *text);

u64 scene_look(u32 eid);
/** World point (iso pixels) on the top screen, and the current zoom (activity drawings). */
void scene_to_screen(float wx, float wy, float *x, float *y);
float scene_zoom(void);

void scene_chat_styled(u32 eid,const char *text,u64 now,s8 width,u8 flags);

#ifdef TWEEBBO_DEBUG
/** Debug counters of the last scene_draw (Build Desk review fixtures). */
typedef struct { int drawn, capacity, ghost_parts, avatars, furni_dropped; } SceneStats;
void scene_stats(SceneStats *out);
#endif
