#include "wired_visuals.h"
#include "ui.h"
#include "scene.h"
#include "furniture.h"
#include "language.h"
#include "igloo.h"
#include "avatar.h"
#include <jansson.h>
#include "catalog.h"
#include "gfx.h"
#include "net.h"
#include "pets.h"
#include "pool.h"
#include "bar.h"
#include "proto.h"
#include "world.h"
#include "world_activity.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define TW 64
#define TH 32
#define HALF_W 32
#define HALF_H 16

#define BUBBLE_H 19
#define BUBBLE_ROW 21
#define BUBBLE_MAX 7
#define BUBBLE_SCROLL_MS 4000
#define BUBBLE_SPEED 0.18f
#define BUBBLE_BASE 74
#define BUBBLE_TEXT 12.0f

typedef struct {
  bool used;
  char name[NAME_CAP], text[104];
  s8 width;u8 flags;
  u32 color;
  float wx, mouth_wy, y;
  int row;
  u64 t0;
} Bubble;

static struct {
  float cam_x, cam_y, zoom;
  bool overview, snapped;
  const RoomBackground *bg;
  const Scene *scene;
  float bx0, by0, bx1, by1;
  Bubble chat[BUBBLE_MAX];
  u64 last_shift, last_frame, joined_at;
  int dest_x, dest_y;
  u64 dest_until;
  u32 selected;
} V = {.zoom = 1};

static json_t *owner_snapshot;
static u32 owner_revision;

static void iso(float x, float y, float *sx, float *sy) {
  *sx = (x - y) * HALF_W;
  *sy = (x + y) * HALF_H;
}

static u32 rgba(u32 rgb, u8 a) { return C2D_Color32(rgb >> 16 & 255, rgb >> 8 & 255, rgb & 255, a); }

void scene_select(u32 eid) { V.selected = eid; }
u32 scene_selected(void) { return V.selected; }
bool scene_overview(void) { return V.overview; }

bool scene_animation_active(u64 now) {
  // Build mode draws every tick only while the ghost is being moved (and the camera settles).
  if (world_animation_active(now) || pool_room() || !V.snapped || (G.on && build_busy(now))) return true;
  for (int i = 0; i < BUBBLE_MAX; i++) if (V.chat[i].used) return true;
  return false;
}

bool scene_water_tile(int x, int y) {
  if (!V.scene || V.scene->water < 0 || x < 0 || y < 0 || x >= W.w || y >= W.h) return false;
  char c = W.rows[y * W.w + x];
  return c >= '0' && c <= '9' && c - '0' <= V.scene->water;
}

/** Overview zoom: always exactly 0.5x. A whole-number ratio keeps the pixel art intact: with
    integer screen positions every pixel is the plain average of a 2x2 block of the original,
    while fractional scales (the old fit-to-screen 0.2-0.5x) sampled scattered texels and broke
    outlines. Rooms larger than the 0.5x view scroll with the player instead of shrinking. */
static float overview_zoom(void) { return 0.5f; }

void scene_toggle_overview(void) {
  V.overview = !V.overview;
  V.zoom = V.overview ? overview_zoom() : 1;
  V.snapped = false;
  gfx_filter(V.overview);
}

void scene_mark_destination(int x, int y, u64 now) {
  if (!world_walkable_tile(x, y)) { V.dest_until = 0; return; }
  V.dest_x = x; V.dest_y = y; V.dest_until = now + 15000;
}

static void draw_prompt(void);

void scene_room_changed(u64 now) {
  owner_revision = W.owners_rev - 1;
  // A connection renewal sends ROOM again: only clear the bubbles when the room changes.
  static char last_slug[sizeof W.slug];
  if (strcmp(last_slug, W.slug)) memset(V.chat, 0, sizeof V.chat);
  snprintf(last_slug, sizeof last_slug, "%s", W.slug);
  // Park and pool: their own layers. Everything else: classic background or exported floor.
  V.scene = gfx_scene(W.model);
  V.bg = V.scene ? NULL : gfx_room(W.model);
  if (V.scene) gfx_room_release();
  if (!V.bg && !V.scene) {
    // Public models that reuse a classic background of the same shape (renderer.ts).
    for (int i = 0; i < room_background_count && !V.bg; i++) {
      const RoomBackground *bg = &room_backgrounds[i];
      if (bg->door_x != W.door_x || bg->door_y != W.door_y) continue;
      bool same = true;
      const char *p = bg->rows;
      for (int y = 0; y < W.h && same; y++) {
        for (int x = 0; x < W.w; x++, p++) if (!*p || *p == '\n' || ((*p != 'x') != world_tile(x, y))) { same = false; break; }
        if (*p == '\n') p++; else if (*p) same = false;
      }
      if (same) V.bg = gfx_room(bg->model);
    }
  }
  if (V.scene) {
    for (int i = 0; i < V.scene->count; i++) {
      const SceneSprite *sp = &V.scene->sprites[i];
      // The floor sets the bounds; the sky under a rooftop is wider than the room.
      if (!sp->background || sp->role == 1) continue;
      V.bx0 = sp->x; V.by0 = sp->y; V.bx1 = sp->x + sp->dw; V.by1 = sp->y + sp->dh;
    }
  } else if (V.bg) {
    V.bx0 = V.bg->x; V.by0 = V.bg->y; V.bx1 = V.bg->x + V.bg->w; V.by1 = V.bg->y + V.bg->h;
  } else {
    V.bx0 = V.by0 = 1e9f; V.bx1 = V.by1 = -1e9f;
    for (int y = 0; y < W.h; y++)
      for (int x = 0; x < W.w; x++) {
        if (!world_tile(x, y)) continue;
        float sx, sy;
        iso(x, y, &sx, &sy);
        V.bx0 = fminf(V.bx0, sx - HALF_W - 14); V.bx1 = fmaxf(V.bx1, sx + HALF_W + 14);
        V.by0 = fminf(V.by0, sy - 130); V.by1 = fmaxf(V.by1, sy + TH + 10);
      }
  }
  // Preload only the furniture around the player (the 0.5x view plus two tiles); the rest loads
  // when it first comes into view, so a large room does not fill the cache only to evict it.
  const Ent *me = world_ent(W.me);
  for (int i = 0; i < MAX_ITEMS; i++) {
    const Item *it = &W.items[i];
    if (!it->used) continue;
    int du = (int)it->x - (me ? me->x : it->x), dv = (int)it->y - (me ? me->y : it->y);
    if (abs(du - dv) <= 14 && abs(du + dv) <= 17) gfx_furni_preload(it->def);
  }
  if (V.overview) V.zoom = overview_zoom();
  V.snapped = false;
  V.joined_at = now;
  V.dest_until = 0;
  V.selected = 0;
}

// ---------------------------------------------------------------- camera

static void camera(u64 now) {
  float lw = TOP_W / V.zoom, lh = TOP_H / V.zoom, tx, ty;
  Ent *me = world_ent(W.me);
  if (G.on) {
    // While building, the camera follows the ghost furniture, also in the 0.5x overview.
    float sx, sy;
    iso(G.x + .5f, G.y + .5f, &sx, &sy);
    float height=G.z+G.z_fine/100.f;
    float top=V.by0-fmaxf(0,height-world_floor_height(G.x,G.y));
    tx = lw * .5f - sx;
    ty = lh * .6f - sy + height;
    if (V.bx1 - V.bx0 >= lw) tx = fminf(-V.bx0, fmaxf(lw - V.bx1, tx)); else tx = lw / 2 - (V.bx0 + V.bx1) / 2;
    if (V.by1 - top >= lh) ty = fminf(-top, fmaxf(lh - V.by1, ty)); else ty = lh / 2 - (top + V.by1) / 2;
  } else if (!V.overview && pool_camera(&tx, &ty, now)) {
    // Wobble Squabble players see the whole pole; a landing jumper sees the pool.
    tx = lw * .5f - tx;
    ty = lh * .6f - ty;
    if (V.bx1 - V.bx0 >= lw) tx = fminf(-V.bx0, fmaxf(lw - V.bx1, tx)); else tx = lw / 2 - (V.bx0 + V.bx1) / 2;
    if (V.by1 - V.by0 >= lh) ty = fminf(-V.by0, fmaxf(lh - V.by1, ty)); else ty = lh / 2 - (V.by0 + V.by1) / 2;
  } else if (!me) {
    tx = lw / 2 - (V.bx0 + V.bx1) / 2;
    ty = lh / 2 - (V.by0 + V.by1) / 2;
  } else {
    float px, py, sx, sy;
    ent_pos(me, now, &px, &py);
    iso(px, py, &sx, &sy);
    float height=ent_height(me,now),top=V.by0-fmaxf(0,height-world_floor_height(me->x,me->y));
    tx = lw * .5f - sx;
    ty = lh * .68f - sy + height;
    // No extra black when the room is larger than the screen.
    if (V.bx1 - V.bx0 >= lw) tx = fminf(-V.bx0, fmaxf(lw - V.bx1, tx));
    else tx = lw / 2 - (V.bx0 + V.bx1) / 2;
    if (V.by1 - top >= lh) ty = fminf(-top, fmaxf(lh - V.by1, ty));
    else ty = lh / 2 - (top + V.by1) / 2;
  }
  if (!V.snapped) { V.cam_x = tx; V.cam_y = ty; V.snapped = true; }
  V.cam_x += (tx - V.cam_x) * .12f;
  V.cam_y += (ty - V.cam_y) * .12f;
}

// In the overview everything lands on whole screen pixels (see overview_zoom).
static float scr_x(float wx) { return V.overview ? roundf((V.cam_x + wx) * V.zoom) : roundf(V.cam_x * V.zoom) + wx * V.zoom; }
static float scr_y(float wy) { return V.overview ? roundf((V.cam_y + wy) * V.zoom) : roundf(V.cam_y * V.zoom) + wy * V.zoom; }

// ---------------------------------------------------------------- poses

typedef struct { Pose pose; int frame; float lift, dx, dy, depth, anchor_y; } PoseInfo;

/** An expression from the server's ACTION is shown until its time runs out. */
static bool expression_on(const Ent *e, u64 now) { return e->action && (!e->action_until || now < e->action_until); }

/** Sit height of a seat drawn in this public room's image (pack.py DRAWN_SEAT_ROOMS), or 0. */
static int public_seat_height(int x, int y) {
  for (int i = 0; i < public_seat_count; i++)
    if (public_seats[i].x == x && public_seats[i].y == y && !strcmp(public_seats[i].room, W.model)) return public_seats[i].height;
  return 0;
}

static bool in_water(const Ent *e) { return scene_water_tile(e->x, e->y); }

static PoseInfo pose_of(const Ent *e, u64 now, bool moving) {
  PoseInfo p = {POSE_STD, 0, ent_height(e, now), 0, 0, 0, ANCHOR_Y};
  if (in_water(e)) {
    static const int BOB[6] = {0, 1, 2, 3, 2, 1};
    p.pose = moving ? POSE_SWIM : POSE_FLOAT;
    p.frame = BOB[(now / 160) % 6];
    return p;
  }
  if ((e->flags & FLAG_LAY) && (!moving || (e->flags & FLAG_ROLL))) {
    Item *bed = world_item_at(e->x, e->y);
    const FurniDef *d = bed ? def_get(bed->def) : NULL;
    float height = bed ? (d ? d->seat : 32) + bed->z : 32;
    p.pose = POSE_LAY;
    p.lift = height - 32 - (bed ? bed->z : 0) + ent_height(e, now);
    p.dx = e->dir == 0 ? -47 : 10; p.dy = e->dir == 0 ? 32 : 30; p.depth = 2; p.anchor_y = 62;
    return p;
  }
  if ((e->flags & FLAG_SIT) && (!moving || (e->flags & FLAG_ROLL))) {
    Item *seat = world_item_at(e->x, e->y);
    const FurniDef *d = seat ? def_get(seat->def) : NULL;
    if (d && d->kind == KIND_SIT) { p.pose = POSE_SIT; p.lift = d->seat - SEATED_HIP + ent_height(e, now); }
    else if (!seat && public_seat_height(e->x, e->y) > 0) {
      // Seats drawn in the lobby image: the sitter goes between the seat back and its near arm.
      p.pose = POSE_SIT; p.lift = public_seat_height(e->x, e->y) - SEATED_HIP + ent_height(e, now); p.depth = .6f;
    }
    else p.pose = POSE_FLOOR;
    return p;
  }
  if (moving && (e->flags & FLAG_ROLL)) return p;
  if (moving) { p.pose = POSE_WALK; p.frame = (int)(now / 125) & 3; }
  else if (e->action == 4 && expression_on(e, now)) { p.pose = POSE_KISS; p.frame = (int)(now / 220) & 1; }
  else if (e->action == 5 && expression_on(e, now)) { p.pose = POSE_LAUGH; p.frame = (int)(now / 160) & 3; p.dy = (now / 70) % 2 ? 1 : 0; }
  else if (e->action == 7 && expression_on(e, now)) p.pose = POSE_THUMB;
  else if (e->action == 8 && expression_on(e, now)) p.pose = POSE_SIGN;
  else if (e->flags & FLAG_WAVE) { p.pose = POSE_WAVE; p.frame = (int)(now / 220) & 1; }
  else if (e->flags & FLAG_DANCE) {
    p.pose = POSE_DANCE;
    p.frame = (int)(now / 160) & 7;
    if (e->dance >= 1 && e->dance <= 4) p.frame += DANCE_STYLE_STEP * (e->dance - 1);
  }
  return p;
}

static int angle_dir(float dx, float dy) {
  return ((int)lroundf(atan2f(dx, -dy) / ((float)M_PI / 4)) + 8) & 7;
}

static int body_dir(const Ent *e, bool moving) {
  if (!moving || (e->flags & FLAG_ROLL)) return e->dir;
  if (e->move_dir >= 0) return e->move_dir;
  return angle_dir(e->x - e->fx, e->y - e->fy);
}

static float head_x[MAX_ENTS], head_y[MAX_ENTS];
static bool head_ready;
/** Turns the head toward the nearest avatar when it is one turn step away. */
static int head_dir(const Ent *e, u64 now, bool moving) {
  if (moving) return body_dir(e, true);
  if (e->flags & (FLAG_WAVE | FLAG_DANCE)) return e->dir;
  if (!head_ready) {
    for (int i = 0; i < MAX_ENTS; i++) if (W.ents[i].used) ent_pos(&W.ents[i], now, &head_x[i], &head_y[i]);
    head_ready = true;
  }
  float ex, ey, best = 9, tx = 0, ty = 0;
  bool found = false;
  ex = head_x[e - W.ents]; ey = head_y[e - W.ents];
  for (int i = 0; i < MAX_ENTS; i++) {
    const Ent *o = &W.ents[i];
    if (!o->used || o->id == e->id) continue;
    float x = head_x[i], y = head_y[i];
    float d = (x - ex) * (x - ex) + (y - ey) * (y - ey);
    if (d > .1f && d < best) { best = d; tx = x; ty = y; found = true; }
  }
  if (!found) return e->dir;
  float dx = tx - ex, dy = ty - ey;
  if (hypotf(dx, dy) < .4f) return e->dir;
  int facing = angle_dir(dx, dy), turn = (facing - e->dir + 8) & 7;
  return turn == 1 || turn == 7 ? facing : e->dir;
}

// ---------------------------------------------------------------- drawing

typedef struct { float depth; int seq; const Item *item; const FurniPart *part; const Ent *ent; const SceneSprite *layer; const Pet *pet; u8 fade; } Drawable;
/* Build mode "x-ray": furniture and players in front of the ghost, and the local player, are
   drawn see-through so the spot being furnished stays visible. 255 = opaque. */
static u8 xray = 255;
enum { FADE_NONE, FADE_FRONT, FADE_ME };
/* Shared by scene_draw and the Build Desk plan, which is rendered after the scene each frame. */
static Drawable scene_list[4096];

/* Back-to-front order for scene_draw: a stable bottom-up merge sort of small (depth, index)
   keys. Equal depths keep list order (seq), as the former qsort comparison did, at a fraction
   of the cost of moving whole Drawables through a comparison callback. */
typedef struct { float depth; u16 at; } DepthKey;
enum { SCENE_LIST = 4096 };
static DepthKey depth_keys[2][SCENE_LIST];
static const DepthKey *depth_order(const Drawable *list, int n) {
  DepthKey *a = depth_keys[0], *b = depth_keys[1];
  for (int i = 0; i < n; i++) a[i] = (DepthKey){list[i].depth, (u16)i};
  for (int w = 1; w < n; w *= 2) {
    for (int lo = 0; lo < n; lo += 2 * w) {
      int mid = lo + w < n ? lo + w : n, hi = lo + 2 * w < n ? lo + 2 * w : n, i = lo, j = mid, k = lo;
      while (i < mid && j < hi) b[k++] = a[j].depth < a[i].depth ? a[j++] : a[i++];
      while (i < mid) b[k++] = a[i++];
      while (j < hi) b[k++] = a[j++];
    }
    DepthKey *t = a; a = b; b = t;
  }
  return a;
}

/* Per-item values of the frame being drawn, filled while scene_draw builds its list: the parts
   of one item reuse its position, variant and appearance instead of repeating the catalogue
   and appearance searches for every part (a dense room draws over a thousand parts). */
typedef struct { u32 frame; float sx, sy, z, z_raw; const FurniVariant *v; u32 color; const char *clock; bool dressed; u64 outfit; } ItemDraw;
static ItemDraw item_draw[MAX_ITEMS];
static u32 draw_frame;
static const ItemDraw *item_draw_get(const Item *it) {
  ptrdiff_t i = it - W.items;
  return i >= 0 && i < MAX_ITEMS && item_draw[i].frame == draw_frame ? &item_draw[i] : NULL;
}

static void draw_item_part_body(const Item *it, const FurniPart *p, u64 now) {
  float sx, sy, z;
  u64 outfit = 0;
  bool dressed;
  u32 color;
  const char *clock;
  const ItemDraw *c = item_draw_get(it);
  if (c) { sx = c->sx; sy = c->sy; z = c->z; dressed = c->dressed; outfit = c->outfit; color = c->color; clock = c->clock; }
  else {
    float x, y;
    item_pos(it, now, &x, &y, &z);
    const FurniDef *d = def_get(it->def);
    if (d && d->kind == KIND_WALL) {
      int lo, hi;
      if (furni_wall_range(it->def, &lo, &hi)) {
        if (z < lo) z = lo;
        if (z > hi) z = hi;
      }
      z += world_floor_height(it->x, it->y);
    }
    iso(x, y, &sx, &sy);
    dressed = d && d->feature == F_MANNEQUIN && furniture_item_look(it->id, &outfit);
    color = furniture_item_color(it->id);
    clock = furniture_clock_text(it->id);
  }
  bool add = p->flags & PART_ADD;
  u8 alpha = it->id == 0 && G.on ? (u8)(p->alpha * 7 / 10) : p->alpha;
  if (add) gfx_additive(true);
  if(!dressed||p->h<=64)gfx_furni(it->def, p, scr_x(sx + p->ox), scr_y(sy + p->oy - z), V.zoom, rgba(color,alpha));
  if (add) gfx_additive(false);
  if(dressed){
    const FurniVariant *variant=c?c->v:variant_frame(it->def,it->rot,it->state,furni_frame(it->def,it->state,item_animation_time(it,now)));
    if(variant&&variant->count&&p==&variant->parts[variant->count-1])avatar_draw_mannequin(outfit,it->rot*2,scr_x(sx-ANCHOR_X),scr_y(sy+HALF_H-10-ANCHOR_Y-z),V.zoom);
  }
  if(clock){
    const FurniVariant *variant=c?c->v:variant_frame(it->def,it->rot,it->state,furni_frame(it->def,it->state,item_animation_time(it,now)));
    if(variant&&variant->count&&p==&variant->parts[variant->count-1]){
      float top=0;for(int i=0;i<variant->count;i++)if(variant->parts[i].oy<top)top=variant->parts[i].oy;
      float cx=scr_x(sx),cy=scr_y(sy+top-z)-19,w=text_width(clock,11)+10;
      fill_rect(cx-w/2,cy,w,17,rgba(0x233238,255));text_draw(clock,cx,cy+2,11,rgba(0xfff8e5,255),1);
    }
  }
}

// The owner snapshot (founders on show and character skins) is JSON; it is parsed into these
// small tables once per revision instead of walking the JSON for every avatar on every frame.
#define MAX_OWNERS 16
#define MAX_SKINS 64
static struct { u32 guest; bool presence; } owners[MAX_OWNERS];
static struct { u32 guest; u8 skin; } skins[MAX_SKINS];
static int owner_n, skin_n;

static void owners_refresh(void) {
  if (owner_revision == W.owners_rev) return;
  json_decref(owner_snapshot);
  owner_snapshot = W.owners_json ? json_loads(W.owners_json, 0, NULL) : NULL;
  owner_revision = W.owners_rev;
  owner_n = skin_n = 0;
  json_t *entry;
  size_t i;
  json_array_foreach(json_object_get(owner_snapshot, "visible"), i, entry)
    if (owner_n < MAX_OWNERS) {
      owners[owner_n].guest = (u32)json_integer_value(json_object_get(entry, "guest"));
      owners[owner_n++].presence = json_is_true(json_object_get(entry, "presence"));
    }
  json_array_foreach(json_object_get(owner_snapshot, "skins"), i, entry) {
    int skin = (int)json_integer_value(json_object_get(entry, "skin"));
    if (skin_n < MAX_SKINS && skin >= 1 && skin <= 7)
      skins[skin_n].guest = (u32)json_integer_value(json_object_get(entry, "guest")), skins[skin_n++].skin = (u8)skin;
  }
}

/** The founder entry of this guest (-1 when they are not a founder on show). */
static int owner_index(u32 guest) {
  owners_refresh();
  for (int i = 0; i < owner_n; i++) if (owners[i].guest == guest) return i;
  return -1;
}

static u64 appearance(const Ent *e) {
  bool founder = owner_index(e->guest) >= 0;
  for (int i = 0; i < skin_n; i++)
    if (skins[i].guest == e->guest) return e->look | ((u64)skins[i].skin << 48);
  return pool_look(e, e->look) | (founder ? AV_FOUNDER : (e->flags & 128) ? AV_FRANK : 0);
}

static void founder_diamond(float x, float y, float width, u8 alpha) {
  u32 gold = C2D_Color32(0xe9, 0xc4, 0x63, alpha);
  float dx = width * V.zoom, dy = width * .48f * V.zoom;
  C2D_DrawLine(x, y - dy, gold, x + dx, y, gold, 1, .5f);
  C2D_DrawLine(x + dx, y, gold, x, y + dy, gold, 1, .5f);
  C2D_DrawLine(x, y + dy, gold, x - dx, y, gold, 1, .5f);
  C2D_DrawLine(x - dx, y, gold, x, y - dy, gold, 1, .5f);
}

u64 scene_look(u32 eid) { Ent *e = world_ent(eid); return e ? appearance(e) : 0; }

static void draw_ent_body(const Ent *e, u64 now) {
  float px, py, sx, sy;
  ent_pos(e, now, &px, &py);
  iso(px, py, &sx, &sy);
  bool moving = ent_moving(e, now);
  PoseInfo p = pose_of(e, now, moving);
  float h = ent_height(e, now);
  if (igloo_draw(e, body_dir(e, moving), p.pose, now, scr_x(roundf(sx)), scr_y(roundf(sy + HALF_H) - h), V.zoom)) return;
  bool swim = p.pose == POSE_SWIM || p.pose == POSE_FLOAT;
  if (swim) {
    bool talking = now < e->talk_until && (now / 140) % 2 == 0;
    bool blink = (now + e->id * 1777) % 5200 < 130;
    float ex=scr_x(roundf(sx)+p.dx),ey=scr_y(roundf(sy+HALF_H)+p.dy-p.lift);
    if(e->effect)avatar_effect_layers(e->effect,body_dir(e,moving),now/80,moving,ex,ey,V.zoom,true);
    avatar_draw_swim_effected(appearance(e), body_dir(e, moving), p.pose, p.frame, (talking ? EXPR_TALK : 0) | (blink ? EXPR_BLINK : 0),
                     head_dir(e, now, moving), scr_x(roundf(sx) - SWIM_ANCHOR_X), scr_y(roundf(sy + HALF_H) - p.anchor_y - p.lift), V.zoom,e->effect);
    if(e->effect)avatar_effect_layers(e->effect,body_dir(e,moving),now/80,moving,ex,ey,V.zoom,false);
    return;
  }
  bool fx=e->effect!=0;
  float effect_x=scr_x(roundf(sx)+p.dx),effect_y=scr_y(roundf(sy+HALF_H)+p.dy-p.lift);
  bool effect_shadow=fx&&p.pose!=POSE_LAY&&p.pose!=POSE_SIT&&avatar_effect_shadow(e->effect,body_dir(e,moving),effect_x,effect_y,V.zoom);
  if (p.pose != POSE_LAY&&!effect_shadow)
    C2D_DrawEllipseSolid(scr_x(roundf(sx) - 14), scr_y(roundf(sy + HALF_H - h) - 7), 0.5f, 28 * V.zoom, 14 * V.zoom,
                         C2D_Color32(0, 0, 0, 64));
  static u32 arrival_id[MAX_ENTS];
  static u64 arrival_at[MAX_ENTS];
  int slot = (int)(e - W.ents);
  int owner = owner_index(e->guest);
  bool presence = owner >= 0 && owners[owner].presence;
  if (slot >= 0 && slot < MAX_ENTS && presence && p.pose != POSE_LAY) {
    if (arrival_id[slot] != e->id) { arrival_id[slot] = e->id; arrival_at[slot] = now; }
    u64 age = now - arrival_at[slot];
    float cx = scr_x(sx), cy = scr_y(sy + HALF_H - h);
    if (age < 1000) founder_diamond(cx, cy, 25 + 12 * age / 1000.f, (u8)(255 * (1000 - age) / 1000));
    founder_diamond(cx, cy, 25, 255);
    static const int corners[4][2] = {{0,-12},{25,0},{0,12},{-25,0}};
    for (int i = 0; i < 4; i++) fill_rect(roundf(cx + corners[i][0] * V.zoom) - 1, roundf(cy + corners[i][1] * V.zoom) - 1, 3, 3, rgba(0xffe7a2, 255));
  } else if (slot >= 0 && slot < MAX_ENTS) arrival_id[slot] = 0;
  bool talking = now < e->talk_until && (now / 140) % 2 == 0;
  // Sleep (action 6) keeps the eyes closed.
  // Away players doze: eyes closed until they are back.
  bool blink = e->away || (now + e->id * 1777) % 5200 < 130 || (e->action == 6 && expression_on(e, now));
  int drink = now < e->drink_until ? e->drink : 0;
  int bar = bar_sip(e, now, moving);
  bool sip = bar >= 0 ? bar == 1 : !moving && (now + e->id * 177) % 6000 < 900;
  int upper = (p.pose == POSE_SIT || p.pose == POSE_FLOOR)
    ? avatar_seated_expr(expression_on(e, now) ? e->action : 0, (e->flags & FLAG_WAVE) != 0) : 0;
  if (upper) p.frame = (int)(now / (e->action == 5 ? 160 : 220)) & 3;
  if(fx)avatar_effect_layers(e->effect,body_dir(e,moving),now/80,moving,effect_x,effect_y,V.zoom,true);
  if(fx)avatar_draw_effected(appearance(e),body_dir(e,moving),p.pose,p.frame,(talking?EXPR_TALK:0)|(blink?EXPR_BLINK:0)|upper,
              head_dir(e,now,moving),drink,sip,scr_x(roundf(sx)+p.dx-ANCHOR_X),scr_y(roundf(sy+HALF_H)+p.dy-p.anchor_y-p.lift),V.zoom,255,e->effect,now/80);
  else avatar_draw(appearance(e), body_dir(e, moving), p.pose, p.frame, (talking ? EXPR_TALK : 0) | (blink ? EXPR_BLINK : 0) | upper,
              head_dir(e, now, moving), drink, sip,
              scr_x(roundf(sx) + p.dx - ANCHOR_X), scr_y(roundf(sy + HALF_H) + p.dy - p.anchor_y - p.lift), V.zoom, 255);
  if(fx)avatar_effect_layers(e->effect,body_dir(e,moving),now/80,moving,effect_x,effect_y,V.zoom,false);
}

static void tile_cursor(int x, int y, float height, u32 color) {
  float sx, sy;
  iso(x, y, &sx, &sy);
  float cx = scr_x(sx), top = scr_y(sy-height), z = V.zoom;
  float l = cx - HALF_W * z, r = cx + HALF_W * z, mid = top + HALF_H * z, bot = top + TH * z;
  C2D_DrawLine(cx, top, color, r, mid, color, 1, 0.5f);
  C2D_DrawLine(r, mid, color, cx, bot, color, 1, 0.5f);
  C2D_DrawLine(cx, bot, color, l, mid, color, 1, 0.5f);
  C2D_DrawLine(l, mid, color, cx, top, color, 1, 0.5f);
}

/** Pixel-art handheld of each native console; same arts as client/src/console-badge.ts. */
static const char *const BADGE_3DS[] = {
  ".KKKKKKKKKK.", "K##########K", "K#SSSSSSSS#K", "K#SLSSSSSS#K", "K#SSSSSSSS#K", "K##########K", ".KHHHHHHHHK.",
  "K##########K", "K#c#ssss#b#K", "Kccc#ss#b#bK", "K#c#ssss#b#K", "K##########K", ".KKKKKKKKKK.",
};
static const char *const BADGE_SWITCH[] = {
  ".KKKKKKKKKKKK.", "KBBKSSSSSSKRRK", "KBcKSLSSSSKRbK", "KBBKSSSSSSKbRK", "KBbKSSSSSSKRRK",
  "KBBKSSSSSSKRcK", "KBBKSSSSSSKRRK", "KBBKKKKKKKKRRK", ".KKKKKKKKKKKK.",
};
static const char *const BADGE_VITA[] = {
  ".KKKKKKKKKK.", "KWWKBBBBKWWK", "KWcKBBBBKcWK", "KWWKBBBBKWWK", "KwWKBLLBKWWK",
  "KWWKBBBBKWWK", "KWWKBBBBKWWK", "KWWKKKKKKWWK", ".KKKKKKKKKK.",
};
typedef struct { char ch; u8 r, g, b; } BadgeColor;
static const BadgeColor PAL_3DS[] = {{'K',0x14,0x18,0x1c},{'#',0x3f,0xa6,0xe0},{'H',0x23,0x66,0x8f},{'S',0x8f,0xd9,0xff},{'L',0xe8,0xf8,0xff},{'s',0xd7,0xee,0xf8},{'c',0x2b,0x31,0x38},{'b',0x2b,0x31,0x38}};
static const BadgeColor PAL_SWITCH[] = {{'K',0x14,0x18,0x1c},{'B',0x00,0xc3,0xe3},{'R',0xff,0x45,0x54},{'S',0x23,0x2a,0x30},{'L',0x8f,0xd9,0xff},{'c',0x14,0x18,0x1c},{'b',0xf6,0xf6,0xef}};
static const BadgeColor PAL_VITA[] = {{'K',0x14,0x18,0x1c},{'W',0x2c,0x35,0x3d},{'B',0x1b,0x5b,0x91},{'L',0x2d,0x7f,0xc4},{'c',0x0f,0x14,0x17},{'w',0x8f,0xd9,0xff}};

static void badge_draw(const char *const *art, int rows, const BadgeColor *pal, int pal_n, float x, float y, float k) {
  // One rectangle per run of equal pixels in a row (not one per pixel): far fewer quads.
  for (int r = 0; r < rows; r++)
    for (int c = 0; art[r][c];) {
      char ch = art[r][c];
      int run = 1;
      while (art[r][c + run] == ch) run++;
      if (ch != '.')
        for (int p = 0; p < pal_n; p++)
          if (pal[p].ch == ch) {
            C2D_DrawRectSolid(x + c * k, y + r * k, 0.5f, k * run, k, C2D_Color32(pal[p].r, pal[p].g, pal[p].b, 255));
            break;
          }
      c += run;
    }
}

/* Console icon colours (s2c BADGE_STYLE); same order and values as BADGE_STYLE_NAMES and
   STYLE_SHELL in client/src/console-badge.ts: shell, darker shell, buttons, second Joy-Con. */
const char *const BADGE_STYLE_NAMES[BADGE_STYLE_COUNT] = {"Original", "Mint & White", "Cosmo Black", "Flame Red", "Coral Pink", "Purple", "Pearl White", "Lime Green"};
static const u32 STYLE_SHELL[BADGE_STYLE_COUNT][4] = {
  {0, 0, 0, 0},
  {0xf4f7f5, 0x7fd6b6, 0x3fae8a, 0xa9e6cf},
  {0x2b3138, 0x171b20, 0x9aa4ad, 0x3a3f45},
  {0xd8392f, 0x8f1d18, 0x2b3138, 0xd8392f},
  {0xf497ad, 0xc4607a, 0x2b3138, 0xf497ad},
  {0x8a5bd0, 0x5a3694, 0x2b3138, 0x8a5bd0},
  {0xeef0f3, 0xb4bac2, 0x5b636b, 0xeef0f3},
  {0x9ed03a, 0x62881c, 0x2b3138, 0xff5fa2},
};
static void restyle(BadgeColor *pal, int n, int device, int style) {
  if (style <= 0 || style >= BADGE_STYLE_COUNT) return;
  const u32 *s = STYLE_SHELL[style];
  for (int i = 0; i < n; i++) {
    char ch = pal[i].ch;
    u32 c = 0xffffffff;
    if (device == DEVICE_SWITCH) c = ch == 'B' ? s[0] : ch == 'R' ? s[3] : c;
    else if (device == DEVICE_VITA) c = ch == 'W' ? s[0] : c;
    else c = ch == '#' ? s[0] : ch == 'H' ? s[1] : (ch == 'c' || ch == 'b') ? s[2] : c;
    if (c != 0xffffffff) { pal[i].r = c >> 16 & 255; pal[i].g = c >> 8 & 255; pal[i].b = c & 255; }
  }
}

/** Width and height in native pixels of the badge of a device. */
void device_badge_size(int device, int *w, int *h) {
  if (device == DEVICE_SWITCH) { if (w) *w = 14; if (h) *h = 9; }
  else if (device == DEVICE_VITA) { if (w) *w = 12; if (h) *h = 9; }
  else { if (w) *w = 12; if (h) *h = 13; }
}

/** Badge of a native device (D.._3DS/_SWITCH/_VITA) with the top-left corner at (x, y). */
void device_badge_styled(int device, int style, float x, float y, float k) {
  BadgeColor pal[8];
  const BadgeColor *src = device == DEVICE_SWITCH ? PAL_SWITCH : device == DEVICE_VITA ? PAL_VITA : PAL_3DS;
  int n = device == DEVICE_SWITCH ? COUNT(PAL_SWITCH) : device == DEVICE_VITA ? COUNT(PAL_VITA) : COUNT(PAL_3DS);
  memcpy(pal, src, sizeof *pal * (size_t)n);
  restyle(pal, n, device, style);
  if (device == DEVICE_SWITCH) badge_draw(BADGE_SWITCH, 9, pal, n, x, y, k);
  else if (device == DEVICE_VITA) badge_draw(BADGE_VITA, 9, pal, n, x, y, k);
  else badge_draw(BADGE_3DS, 13, pal, n, x, y, k);
}
void device_badge(int device, float x, float y, float k) { device_badge_styled(device, 0, x, y, k); }

/** 12×13 px icon drawn pixel by pixel (same as client/src/console-badge.ts). */
void console_badge(float x, float y, float k) { device_badge(DEVICE_3DS, x, y, k); }

static void fallback_floor(void) {
  u32 a = C2D_Color32(0xc5, 0xae, 0x88, 255), b = C2D_Color32(0xc8, 0xb2, 0x8d, 255);
  for (int y = 0; y < W.h; y++)
    for (int x = 0; x < W.w; x++) {
      if (!world_tile(x, y)) continue;
      float sx, sy, z = V.zoom;
      iso(x, y, &sx, &sy);
      float cx = scr_x(sx), top = scr_y(sy);
      u32 c = (x + y) % 2 ? a : b;
      C2D_DrawTriangle(cx, top, c, cx + HALF_W * z, top + HALF_H * z, c, cx - HALF_W * z, top + HALF_H * z, c, 0.5f);
      C2D_DrawTriangle(cx - HALF_W * z, top + HALF_H * z, c, cx + HALF_W * z, top + HALF_H * z, c, cx, top + TH * z, c, 0.5f);
    }
}

static void draw_ent(const Ent *e,u64 now){
  if(!wired_visuals_alpha(true,e->id,now))return;
  int highlight=0,strength=0;u32 rgb=0;wired_visuals_highlight(true,e->id,now,&highlight,&rgb,&strength);
  gfx_highlight(highlight,rgb,strength);
  gfx_modulate(0xffffff|((u32)(wired_visuals_alpha(true,e->id,now)*xray/255)<<24));
  draw_ent_body(e,now);gfx_highlight(0,0,0);gfx_modulate(0xffffffff);
  float x,y,sx,sy;ent_pos(e,now,&x,&y);iso(x,y,&sx,&sy);PoseInfo p=pose_of(e,now,ent_moving(e,now));
  wired_visuals_draw(true,e->id,scr_x(sx+p.dx),scr_y(sy+HALF_H+p.dy-p.anchor_y-p.lift),V.zoom,ui_wired_visual_focus(true,e->id),now);
}
static void draw_item_part(const Item *it,const FurniPart *p,u64 now){
  if(!wired_visuals_alpha(false,it->id,now))return;
  int highlight=0,strength=0;u32 rgb=0;wired_visuals_highlight(false,it->id,now,&highlight,&rgb,&strength);
  gfx_highlight(highlight,rgb,strength);
  gfx_modulate(0xffffff|((u32)(wired_visuals_alpha(false,it->id,now)*xray/255)<<24));
  draw_item_part_body(it,p,now);gfx_highlight(0,0,0);gfx_modulate(0xffffffff);
  const ItemDraw *c=item_draw_get(it);
  const FurniVariant *v=c?c->v:variant_frame(it->def,it->rot,it->state,furni_frame(it->def,it->state,item_animation_time(it,now)));
  if(v&&v->count&&p==&v->parts[v->count-1]){float x,y,z,sx,sy,top=0;if(c){sx=c->sx;sy=c->sy;z=c->z_raw;}else{item_pos(it,now,&x,&y,&z);iso(x,y,&sx,&sy);}for(int i=0;i<v->count;i++)if(v->parts[i].oy<top)top=v->parts[i].oy;wired_visuals_draw(false,it->id,scr_x(sx),scr_y(sy+top-z),V.zoom,ui_wired_visual_focus(false,it->id),now);}
}

static void draw_bubbles(u64 now) {
  float dt = V.last_frame ? fminf(100, (float)(now - V.last_frame)) : 0;
  bool any = false;
  for (int i = 0; i < BUBBLE_MAX; i++) any |= V.chat[i].used;
  if (any && now - V.last_shift > BUBBLE_SCROLL_MS) {
    for (int i = 0; i < BUBBLE_MAX; i++) V.chat[i].row++;
    V.last_shift = now;
  }
  for (int i = 0; i < BUBBLE_MAX; i++) {
    Bubble *b = &V.chat[i];
    if (!b->used) continue;
    float target = BUBBLE_BASE - b->row * BUBBLE_ROW;
    b->y = isnan(b->y) ? target : fmaxf(target, b->y - dt * BUBBLE_SPEED);
    if (b->y < -BUBBLE_H || b->row >= BUBBLE_MAX) { b->used = false; continue; }
    float cx = scr_x(b->wx);
    // Dot rising from the head to the new bubble.
    float t = (now - b->t0) / 220.0f;
    if (t < 1) {
      float hy = scr_y(b->mouth_wy);
      C2D_DrawCircleSolid(cx, hy + (b->y - hy) * t, 0.5f, 3.5f, rgba(b->color, 255));
    }
    char name[NAME_CAP+3], text[112];
    snprintf(name, sizeof name, "%s%s", b->name,b->name[0]?": ":"");
    snprintf(text, sizeof text, "%s", b->text);
    float limit=b->width==0?180:b->width==1?280:b->width==2?400:TOP_W-12;
    text_fit(name,BUBBLE_TEXT,fminf(TOP_W-12,limit)*.55f);
    float nw = text_width(name, BUBBLE_TEXT) + 1;
    text_fit(text, BUBBLE_TEXT, fminf(TOP_W-12,limit) - 18 - nw);
    float w = nw + text_width(text, BUBBLE_TEXT) + 18;
    float left = roundf(fmaxf(2, fminf(TOP_W - w - 2, cx - w / 2)));
    float top = roundf(b->y - BUBBLE_H);
    fill_round(left, top, w, BUBBLE_H, BUBBLE_H / 2.0f, rgba(b->color, 255));
    fill_round(left + 2, top + 2, w - 4, BUBBLE_H - 4, (BUBBLE_H - 4) / 2.0f, C2D_Color32(255, 255, 255, 255));
    // The system font has no bold: the name is drawn twice.
    float ty = top + 3;
    text_draw(name, left + 9, ty, BUBBLE_TEXT, C2D_Color32(0, 0, 0, 255), 0);
    text_draw(name, left + 9.6f, ty, BUBBLE_TEXT, C2D_Color32(0, 0, 0, 255), 0);
    text_draw(text, left + 9 + nw, ty, BUBBLE_TEXT, C2D_Color32(0, 0, 0, 255), 0);
    if(b->flags&1)text_draw(text, left + 9.6f + nw, ty, BUBBLE_TEXT, C2D_Color32(0, 0, 0, 255), 0);
  }
}

static void bubble_add(u32 eid, const char *text, u64 now,s8 width,u8 flags) {
  Ent *e = world_ent(eid);
  if (!e) return;
  float px, py, wx, wy;
  ent_pos(e, now, &px, &py);
  iso(px, py, &wx, &wy);
  u64 talk = 500 + strlen(text) * 70;
  e->talk_until = now + (talk > 3500 ? 3500 : talk);
  u32 c = look_shirt_rgb(e->look);
  // Nearly white shirts darken the border, like the web client.
  if ((c >> 16 & 255) + (c >> 8 & 255) + (c & 255) >= 600)
    c = (u32)((c >> 16 & 255) * .9f) << 16 | (u32)((c >> 8 & 255) * .9f) << 8 | (u32)((c & 255) * .9f);
  int slot = -1;
  for (int i = 0; i < BUBBLE_MAX; i++) {
    if (!V.chat[i].used) { if (slot < 0) slot = i; continue; }
    V.chat[i].row++;
  }
  if (slot < 0) {
    for (int i = 0; i < BUBBLE_MAX; i++) if (slot < 0 || V.chat[i].row > V.chat[slot].row) slot = i;
  }
  Bubble *b = &V.chat[slot];
  memset(b, 0, sizeof *b);
  b->used = true;
  snprintf(b->name, sizeof b->name, "%s", flags&2?"":e->name);b->width=width;b->flags=flags;
  snprintf(b->text, sizeof b->text, "%s", text);
  b->color = c;
  PoseInfo p=pose_of(e,now,ent_moving(e,now));
  b->wx = wx+p.dx;
  b->mouth_wy = wy + HALF_H + p.dy - p.anchor_y + 42 - p.lift;
  b->y = NAN;
  b->t0 = now;
  V.last_shift = now;
}

/** Long messages become several bubbles (one per line that fits), so nothing is cut off. */
void scene_chat_styled(u32 eid, const char *text, u64 now,s8 width,u8 flags) {
  Ent *e = world_ent(eid);
  if (!e) return;
  char prefix[NAME_CAP+3];
  snprintf(prefix, sizeof prefix, "%s%s", flags&2?"":e->name,flags&2?"":": ");
  float limit=width==0?180:width==1?280:width==2?400:TOP_W-12;
  text_fit(prefix,BUBBLE_TEXT,fminf(TOP_W-12,limit)*.55f);
  float room = fmaxf(20,fminf(TOP_W-12,limit)-18-(text_width(prefix, BUBBLE_TEXT)+1));
  const char *p = text;
  while (*p == ' ') p++;
  for (int chunks = 0; *p && chunks < BUBBLE_MAX; chunks++) {
    char line[104];
    size_t used = 0, cut = 0;
    const char *q = p;
    while (*q) {
      size_t n = 1;
      while (((unsigned char)q[n] & 0xc0) == 0x80) n++;
      if (used + n >= sizeof line) break;
      memcpy(line + used, q, n); line[used + n] = 0;
      if (used && text_width(line, BUBBLE_TEXT) > room) break;
      used += n; q += n;
      if (*q == ' ') cut = used;
    }
    // Break at the last space when the line is full and a word would be split.
    if (*q && cut > 0) { used = cut; q = p + cut; }
    line[used] = 0;
    bubble_add(eid, line, now,width,flags);
    p = q;
    while (*p == ' ') p++;
  }
}

#ifdef TWEEBBO_DEBUG
static SceneStats last_stats;
void scene_stats(SceneStats *out) { *out = last_stats; }
#endif

void scene_draw(u64 now) {
  head_ready = false;
  gfx_filter(V.overview);
  if (!W.in_room) {
    NetState state = net_state();
    const char *status = state == NET_FULL ? "Tweebbo is at capacity" : state == NET_LOCKED ? "This room is locked" : state == NET_DENIED ? "Connection paused" : "Loading…";
    text_draw(status, TOP_W / 2, TOP_H / 2 - 8, 16, C2D_Color32(255, 255, 255, 255), 1);
    return;
  }
  if (pool_tower_view()) {
    // The jumper's own view: pool_tower.room over the whole screen.
    pool_draw_tower(now);
    draw_bubbles(now);
    draw_prompt();
    V.last_frame = now;
    return;
  }
  camera(now);
  if (V.scene) {
    // Sky and clouds under a rooftop first, then the floor.
    for (int pass = 0; pass < 2; pass++)
      for (int i = 0; i < V.scene->count; i++)
        if (V.scene->sprites[i].background && (V.scene->sprites[i].role == 1) == (pass == 0)) {
          const SceneSprite *sp = &V.scene->sprites[i];
          gfx_scene_sprite(sp, scr_x(sp->x), scr_y(sp->y), V.zoom, sp->alpha);
        }
  } else if (V.bg) gfx_room_draw(V.bg, scr_x(V.bg->x), scr_y(V.bg->y), V.zoom);
  else fallback_floor();

  if(furniture_light_background()&&furniture_light_alpha())fill_rect(0,0,TOP_W,TOP_H,rgba(furniture_light_color(),furniture_light_alpha()));
  Ent *me = world_ent(W.me);
  if (now < V.dest_until) {
    if (me && me->x == V.dest_x && me->y == V.dest_y && !ent_moving(me, now) && V.dest_until > now + 500) V.dest_until = now + 500;
    const Item *surface=world_item_at(V.dest_x,V.dest_y);
    float height=surface&&def_height_helper(def_get(surface->def))==2?item_z(surface):world_floor_height(V.dest_x,V.dest_y);
    tile_cursor(V.dest_x, V.dest_y, height, C2D_Color32(255, 255, 255, 240));
  }

  Drawable *list = scene_list;
  // Furniture and room layers never take the last ACTOR_SLOTS entries: the ghost, pets and
  // avatars always have room, even when a dense room fills the list.
  enum { ACTOR_SLOTS = 160 };
  const int furni_cap = COUNT(scene_list) - ACTOR_SLOTS;
  int n = 0, furni_dropped = 0;
  draw_frame++;
  for (int i = 0; i < MAX_ITEMS; i++) {
    const Item *it = &W.items[i];
    if (!it->used || (G.on && it->id == G.ignore)) continue;
    /* Position, height and appearance once per item; every part of the item reuses them. */
    float sx, sy, ix, iy, iz;
    item_pos(it, now, &ix, &iy, &iz);
    float iz_raw = iz;
    const FurniDef *wall_def = def_get(it->def);
    if (wall_def && wall_def->kind == KIND_WALL) {
      int lo, hi;
      if (furni_wall_range(it->def, &lo, &hi)) {
        if (iz < lo) iz = lo;
        if (iz > hi) iz = hi;
      }
      iz += world_floor_height(it->x, it->y);
    }
    iso(ix, iy, &sx, &sy);
    // Whole items far outside the view are skipped before their parts are looked up.
    {
      int fw, fh;
      def_size(it->def, it->rot, &fw, &fh);
      // Generous: the footprint's width in pixels plus the tallest classic sprites.
      float ax = scr_x(sx), ay = scr_y(sy - iz), margin = (HALF_W * (fw + fh) + 256) * V.zoom;
      if (ax < -margin || ax > TOP_W + margin || ay < -margin || ay > TOP_H + margin) continue;
    }
    const FurniVariant *v = variant_frame(it->def, it->rot, it->state, furni_frame(it->def, it->state, item_animation_time(it,now)));
    if (!v) continue;
    {
      ItemDraw *c = &item_draw[i];
      c->frame = draw_frame; c->sx = sx; c->sy = sy; c->z = iz; c->z_raw = iz_raw; c->v = v;
      c->color = furniture_item_color(it->id); c->clock = furniture_clock_text(it->id); c->outfit = 0;
      c->dressed = wall_def && wall_def->feature == F_MANNEQUIN && furniture_item_look(it->id, &c->outfit);
    }
    for (int k = 0; k < v->count; k++) {
      const FurniPart *p = &v->parts[k];
      float left = scr_x(sx + p->ox), top = scr_y(sy + p->oy - iz);
      if (left >= TOP_W || top >= TOP_H || left + p->w * V.zoom <= 0 || top + p->h * V.zoom <= 0) continue;
      bool shadow = p->flags & PART_SHADOW;
      // Shadows are only cast from the floor or whole stacks.
      if (shadow && (it->z_fine || it->z % 32)) continue;
      if (n >= furni_cap) { furni_dropped++; continue; }
      list[n] = (Drawable){shadow ? -10000 : ix + iy + p->depth + iz / 1024.0f, n, it, p, NULL, NULL, NULL};
      n++;
    }
  }
  if (V.scene) {
    // Layers with their own depth (trees, cabins, water…); animated ones change every 120 ms.
    for (int i = 0; i < V.scene->count && n < furni_cap; i++) {
      const SceneSprite *sp = &V.scene->sprites[i];
      if (sp->background) continue;
      if (sp->frames > 1 && sp->frame != (now / 120) % sp->frames) continue;
      // Booth curtains and the lift door: their open or closed picture (source/pool.c).
      if (sp->role >= 10 && (sp->role & 1) != pool_switch_closed((sp->role - 10) / 2)) continue;
      list[n] = (Drawable){sp->depth, n, NULL, NULL, NULL, sp, NULL};
      n++;
    }
  }
  pets_sync(now);
  for (int i = 0; i < pets_count() && n < COUNT(scene_list); i++) {
    const Pet *pt = pet_at(i);
    float px, py;
    pet_pos(pt, now, &px, &py);
    list[n] = (Drawable){px + py + .002f, n, NULL, NULL, NULL, NULL, pt};
    n++;
  }
  static Item ghost_item;
  if (G.on) {
    // Footprint in green or red, and the translucent item above everything on its tile.
    int gw, gh;
    def_size(G.def, (u8)G.rot, &gw, &gh);
    if (!G.wall)
      for (int y = 0; y < gh; y++)
        for (int x = 0; x < gw; x++) tile_cursor(G.x + x, G.y + y, G.z+G.z_fine/100.f, G.ok ? C2D_Color32(0x7b, 0xd3, 0x89, 255) : C2D_Color32(0xff, 0x6b, 0x6b, 255));
    ghost_item = (Item){.used = true, .id = 0, .def = G.def, .x = (u8)G.x, .y = (u8)G.y, .rot = (u8)G.rot, .z = (u16)G.z,.z_fine=G.z_fine};
    const FurniVariant *v = variant_get(G.def, def_rotation(G.def, (u8)G.rot), 0);
    for (int k = 0; v && k < v->count && n < COUNT(scene_list); k++) {
      const FurniPart *p = &v->parts[k];
      if (p->flags & PART_SHADOW) continue;
      list[n] = (Drawable){G.x + G.y + .9f + p->depth * .001f, n, &ghost_item, p, NULL, NULL, NULL};
      n++;
    }
  }
  for (int i = 0; i < MAX_ENTS && n < COUNT(scene_list); i++) {
    const Ent *e = &W.ents[i];
    if (!e->used || pool_hides(e)) continue;
    float px, py, sx, sy;
    ent_pos(e, now, &px, &py);
    // Off-screen avatars cost a dozen sprites each and draw nothing: skip them.
    iso(px, py, &sx, &sy);
    float ax = scr_x(sx), ay = scr_y(sy);
    if (ax < -80 * V.zoom || ax > TOP_W + 80 * V.zoom || ay < -40 * V.zoom || ay > TOP_H + 140 * V.zoom) continue;
    PoseInfo p = pose_of(e, now, ent_moving(e, now));
    list[n] = (Drawable){px + py + .002f + p.depth + ent_height(e, now) / 1024, n, NULL, NULL, e, NULL, NULL,
                         G.on && e->id == W.me ? FADE_ME : FADE_NONE};
    n++;
  }
  if (G.on) {
    // X-ray: what stands in front of the ghost and overlaps it on screen becomes see-through.
    float gx0 = 1e9f, gy0 = 1e9f, gx1 = -1e9f, gy1 = -1e9f, gsx, gsy;
    iso(G.x, G.y, &gsx, &gsy);
    float gz = G.z + G.z_fine / 100.f + (G.wall ? world_floor_height(G.x, G.y) : 0);
    const FurniVariant *gv = variant_get(G.def, def_rotation(G.def, (u8)G.rot), 0);
    for (int k = 0; gv && k < gv->count; k++) {
      const FurniPart *p = &gv->parts[k];
      float l = scr_x(gsx + p->ox), t = scr_y(gsy + p->oy - gz);
      gx0 = fminf(gx0, l); gy0 = fminf(gy0, t); gx1 = fmaxf(gx1, l + p->w * V.zoom); gy1 = fmaxf(gy1, t + p->h * V.zoom);
    }
    float gdepth = G.x + G.y + .9f;
    for (int i = 0; i < n && gx1 > gx0; i++) {
      Drawable *d = &list[i];
      if (d->fade || d->depth <= gdepth || d->item == &ghost_item) continue;
      float l, t, r, b;
      if (d->ent) {
        float px, py, sx, sy;
        ent_pos(d->ent, now, &px, &py);
        iso(px, py, &sx, &sy);
        l = scr_x(sx - 22); r = scr_x(sx + 22); t = scr_y(sy + HALF_H - 100); b = scr_y(sy + HALF_H + 4);
      } else if (d->item && d->part) {
        float ix, iy, iz, sx, sy;
        item_pos(d->item, now, &ix, &iy, &iz);
        iso(ix, iy, &sx, &sy);
        l = scr_x(sx + d->part->ox); t = scr_y(sy + d->part->oy - iz);
        r = l + d->part->w * V.zoom; b = t + d->part->h * V.zoom;
      } else continue;
      if (l < gx1 && r > gx0 && t < gy1 && b > gy0) d->fade = FADE_FRONT;
    }
  }
#ifdef TWEEBBO_DEBUG
  {
    int ghost = 0, avatars = 0;
    for (int i = 0; i < n; i++) { if (list[i].item == &ghost_item) ghost++; if (list[i].ent) avatars++; }
    last_stats = (SceneStats){n, COUNT(scene_list), ghost, avatars, furni_dropped};
  }
#endif
  const DepthKey *order = depth_order(list, n);
  for (int o = 0; o < n; o++) {
    const Drawable *d = &list[order[o].at];
    xray = d->fade == FADE_FRONT ? 90 : d->fade == FADE_ME ? 150 : 255;
    if (d->ent) draw_ent(d->ent, now);
    else if (d->pet) {
      float px, py, sx, sy;
      pet_pos(d->pet, now, &px, &py);
      iso(px, py, &sx, &sy);
      pet_draw(d->pet, now, scr_x(roundf(sx)), scr_y(roundf(sy)), V.zoom);
    } else if (d->layer) gfx_scene_sprite(d->layer, scr_x(d->layer->x), scr_y(d->layer->y), V.zoom, d->layer->alpha);
    else draw_item_part(d->item, d->part, now);
  }
  xray = 255;
  if(!furniture_light_background()&&furniture_light_alpha())fill_rect(0,0,TOP_W,TOP_H,rgba(furniture_light_color(),furniture_light_alpha()));
  // Wobble Squabble on the pole, the countdown, the diver and the splashes.
  pool_draw_room(now);

  // Paint typing after every badge so a nearby player's marker cannot hide the dots.
  for(int pass=0;pass<2;pass++) for (int i = 0; i < MAX_ENTS; i++) {
    const Ent *e = &W.ents[i];
    if (!e->used||!wired_visuals_alpha(true,e->id,now)) continue;
    if (G.on && e->id == W.me) continue;
    float px, py, sx, sy;
    ent_pos(e, now, &px, &py);
    iso(px, py, &sx, &sy);
    if (pass==0 && e->id == V.selected) {
      float w = text_width(e->name, 11) + 10, x = scr_x(sx), y = scr_y(sy + HALF_H) + 6;
      fill_round(x - w / 2, y, w, 15, 4, C2D_Color32(0, 0, 0, 190));
      text_draw(e->name, x, y + 1, 11, C2D_Color32(255, 255, 255, 255), 1);
    }
    float raise = 0;
    if(pass==1 && now<e->typing_until) {
      PoseInfo p=pose_of(e,now,ent_moving(e,now));
      // Keep the dots in screen pixels instead of enlarging them with room zoom.
      float k=1;
      float mouth_x=scr_x(sx+p.dx),mouth_y=scr_y(sy+HALF_H+p.dy-p.anchor_y+42-p.lift);
      int facing=body_dir(e,ent_moving(e,now));if(p.pose==POSE_LAY)facing=facing==0?4:2;
      int side=facing>=4&&facing<=6?-1:1;
      float offset=10*V.zoom+11*k;
      if(mouth_x+side*offset-11*k<0 || mouth_x+side*offset+11*k>TOP_W)side=-side;
      float bx=roundf(mouth_x+side*offset),by=roundf(mouth_y-k),tail=-side;
      u32 ink=rgba(0x202020,255),paper=rgba(0xffffff,255);
      fill_round(bx-9*k,by-12*k,18*k,10*k,3*k,ink);
      C2D_DrawTriangle(bx+tail*3*k,by-3*k,ink,bx+tail*9*k,by-6*k,ink,bx+tail*11*k,by+2*k,ink,.5f);
      fill_round(bx-8*k,by-11*k,16*k,8*k,2*k,paper);
      C2D_DrawTriangle(bx+tail*3*k,by-3*k,paper,bx+tail*8*k,by-4*k,paper,bx+tail*9*k,by,paper,.5f);
      for(int dot=-1;dot<=1;dot++)C2D_DrawCircleSolid(bx+dot*4*k,by-7*k,.5f,k,ink);
    }
    if(pass==1)continue;
    if (appearance(e) & AV_FOUNDER) {
      PoseInfo p = pose_of(e, now, ent_moving(e, now));
      float bx = scr_x(sx + p.dx), by = scr_y(sy + HALF_H + p.dy - p.anchor_y + 11 - p.lift)-raise;
      float width = text_width(TR("OWNER"), 10) + 10;
      fill_rect(bx - width / 2, by - 15, width, 15, rgba(0xdfb54d, 255));
      fill_rect(bx - width / 2 + 1, by - 14, width - 2, 13, rgba(0x26373a, 255));
      text_draw(TR("OWNER"), bx, by - 15, 10, rgba(0xffe3a0, 255), 1);
      raise += 16;
    }
    int device = e->device ? e->device : (e->flags & FLAG_3DS ? DEVICE_3DS : 0);
    if (device) {
      // Pixel-art handheld of each native console (3DS/Switch/Vita), like the web.
      PoseInfo p = pose_of(e, now, ent_moving(e, now));
      float k = V.zoom < 1 ? 1 : V.zoom;
      float bx = scr_x(sx + p.dx), by = scr_y(sy + HALF_H + p.dy - p.anchor_y + 16 - p.lift);
      int bw = 12, bh = 13;
      device_badge_size(device, &bw, &bh);
      device_badge_styled(device, e->badge_style, bx - bw * 0.5f * k, by - bh * k - raise, k);
      raise += bh * k + 2;
    }
    if (e->away) {
      // Away tag over the head, like the web: "zZ AFK" or the player's own text.
      PoseInfo p = pose_of(e, now, ent_moving(e, now));
      float ax = scr_x(sx + p.dx), ay = scr_y(sy + HALF_H + p.dy - p.anchor_y + 14 - p.lift) - raise;
      const char *label = e->away == 2 && world_away_text(e->id)[0] ? world_away_text(e->id) : TR("AFK");
      float tw = text_width(label, 10), w = roundf(tw + 22), h = 14, x = roundf(ax - w / 2), y = roundf(ay - h);
      fill_round(x - 1, y - 1, w + 2, h + 2, 4, rgba(0x202020, 255));
      fill_round(x, y, w, h, 3, rgba(e->away == 2 ? 0xfff4c2 : 0xe4ecf5, 255));
      float bob = sinf(now / 600.0f);
      text_draw("z", x + 4, y + 2 + bob, 8, rgba(0x5a6d86, 255), 0);
      text_draw("Z", x + 9, y - bob, 10, rgba(0x5a6d86, 255), 0);
      text_draw(label, x + 18, y, 10, rgba(0x202020, 255), 0);
      raise += h + 3;
    }
    if (e->id == W.me && now - V.joined_at < 7000) {
      float ax = scr_x(sx), ay = scr_y(sy + HALF_H - ANCHOR_Y + 22 - ent_height(e, now)) + sinf(now / 150.0f) * 3 - raise;
      u32 fill = C2D_Color32(0xff, 0xd1, 0x66, 255), ink = C2D_Color32(0, 0, 0, 255);
      C2D_DrawTriangle(ax - 8, ay - 13, ink, ax + 8, ay - 13, ink, ax, ay - 1, ink, 0.5f);
      C2D_DrawTriangle(ax - 6, ay - 12, fill, ax + 6, ay - 12, fill, ax, ay - 3, fill, 0.5f);
    }
  }
  wired_visuals_draw_labels(0, 0, TOP_W, TOP_H);
  draw_bubbles(now);
  draw_prompt();
  V.last_frame = now;
}

int scene_avatar_count(void) {
  int n = 0;
  for (int i = 0; i < MAX_ENTS; i++) n += W.ents[i].used;
  return n;
}

static char prompt[96];
void scene_prompt(const char *text) { snprintf(prompt, sizeof prompt, "%s", text ? text : ""); }

/** Classic capsule with the console's A button. */
static void draw_prompt(void) {
  if (!prompt[0]) return;
  char t[96];
  snprintf(t, sizeof t, "%s", prompt);
  text_fit(t, 11, TOP_W - 70);
  float w = text_width(t, 11) + 40, x = roundf((TOP_W - w) / 2), y = TOP_H - 26;
  fill_round(x, y, w, 21, 10, C2D_Color32(0, 0, 0, 255));
  fill_round(x + 1, y + 1, w - 2, 19, 9, C2D_Color32(255, 255, 255, 245));
  C2D_DrawCircleSolid(x + 13, y + 10.5f, 0.5f, 8, C2D_Color32(0x2b, 0x31, 0x38, 255));
  text_draw("A", x + 13, y + 4, 10, C2D_Color32(255, 255, 255, 255), 1);
  text_draw(t, x + 26, y + 4, 11, C2D_Color32(0x22, 0x22, 0x22, 255), 0);
}

void scene_to_screen(float wx, float wy, float *x, float *y) { *x = scr_x(wx); *y = scr_y(wy); }

/** Build Desk plan: the room's real furniture sprites at a small scale `k` (map pixels per
    world pixel), origin (ox, oy) = map position of iso (0, 0). Floor heights are flattened
    to match the flat plan. Returns false while some textures were not loaded yet. With
    `ghost_only`, draws only the ghost (live, every frame) with `alpha`. */
static float plan_y0 = -1e9f, plan_y1 = 1e9f;
void scene_plan_clip(float y0, float y1) { plan_y0 = y0; plan_y1 = y1; }

int scene_draw_plan_room(float ox, float oy, float k) {
  // The same wall and floor art as the top screen (already in VRAM), drawn small.
  if (V.scene) {
    for (int pass = 0; pass < 2; pass++)
      for (int i = 0; i < V.scene->count; i++)
        if (V.scene->sprites[i].background && (V.scene->sprites[i].role == 1) == (pass == 0)) {
          const SceneSprite *sp = &V.scene->sprites[i];
          gfx_scene_sprite(sp, ox + sp->x * k, oy + sp->y * k, k, sp->alpha);
        }
    return 1;
  }
  if (!V.bg) return 0;
  if (!gfx_room_ready(V.bg)) return -1;
  gfx_room_draw(V.bg, ox + V.bg->x * k, oy + V.bg->y * k, k);
  return 1;
}

bool scene_draw_plan(float ox, float oy, float k, bool ghost_only, u8 alpha) {
  static Item ghost_plan;
  int n = 0;
  bool complete = true;
  if (!ghost_only)
    for (int i = 0; i < MAX_ITEMS; i++) {
      const Item *it = &W.items[i];
      if (!it->used || (G.on && it->id == G.ignore)) continue;
      const FurniDef *d = def_get(it->def);
      const FurniVariant *v = variant_frame(it->def, it->rot, it->state, 0);
      if (!d || !v) continue;
      {
        // Items whose base is outside the plan or the screen are not drawn (and not loaded).
        float bx, by;
        iso(it->x, it->y, &bx, &by);
        bx = ox + bx * k; by = oy + by * k;
        if (bx < -160 * k || bx > 512 + 160 * k || by < plan_y0 - 40 * k || by - 320 * k > plan_y1) continue;
      }
      float iz = item_z(it);
      if (d->kind == KIND_WALL) {
        int lo, hi;
        if (furni_wall_range(it->def, &lo, &hi)) { if (iz < lo) iz = lo; if (iz > hi) iz = hi; }
      } else iz -= world_floor_height(it->x, it->y);
      for (int p = 0; p < v->count && n < COUNT(scene_list); p++) {
        const FurniPart *part = &v->parts[p];
        if (part->flags & (PART_SHADOW | PART_ADD)) continue;
        scene_list[n] = (Drawable){it->x + it->y + part->depth + iz / 1024.0f, n, it, part, NULL, NULL, NULL, 0};
        n++;
      }
    }
  else if (G.on) {
    ghost_plan = (Item){.used = true, .def = G.def, .x = (u8)G.x, .y = (u8)G.y, .rot = (u8)G.rot,
                        .z = (u16)(G.wall ? G.z : G.z - world_floor_height(G.x, G.y) > 0 ? G.z - world_floor_height(G.x, G.y) : 0)};
    const FurniVariant *v = variant_get(G.def, def_rotation(G.def, (u8)G.rot), 0);
    for (int p = 0; v && p < v->count && n < COUNT(scene_list); p++) {
      const FurniPart *part = &v->parts[p];
      if (part->flags & (PART_SHADOW | PART_ADD)) continue;
      scene_list[n] = (Drawable){part->depth, n, &ghost_plan, part, NULL, NULL, NULL, 0};
      n++;
    }
  }
  const DepthKey *order = depth_order(scene_list, n);
  for (int o = 0; o < n; o++) {
    const Item *it = scene_list[order[o].at].item;
    const FurniPart *part = scene_list[order[o].at].part;
    float sx, sy;
    iso(it->x, it->y, &sx, &sy);
    float iz = item_z(it);
    if (!ghost_only) {
      const FurniDef *d = def_get(it->def);
      int lo, hi;
      if (d && d->kind == KIND_WALL) { if (furni_wall_range(it->def, &lo, &hi)) { if (iz < lo) iz = lo; if (iz > hi) iz = hi; } }
      else iz -= world_floor_height(it->x, it->y);
    }
    float x = ox + (sx + part->ox) * k, y = oy + (sy + part->oy - iz) * k;
    u32 color = ghost_only ? rgba(G.ok ? 0xbfffc8 : 0xffb4aa, (u8)(part->alpha * alpha / 255)) : rgba(furniture_item_color(it->id), part->alpha);
    if (!gfx_furni_drawn(it->def, part, x, y, k, color)) complete = false;
  }
  return complete;
}

void scene_view_rect(float *x0, float *y0, float *x1, float *y1) {
  *x0 = -V.cam_x; *y0 = -V.cam_y;
  *x1 = *x0 + TOP_W / V.zoom; *y1 = *y0 + TOP_H / V.zoom;
}
float scene_zoom(void) { return V.zoom; }

void scene_chat(u32 eid,const char *text,u64 now){scene_chat_styled(eid,text,now,-1,0);}
