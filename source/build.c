#include "language.h"
// Build mode: place and move furniture with the Circle Pad / D-Pad,
// rotate with L/R, place with A and cancel with B. Mirrors the rules of
// renderer.canPlace() and ui.ts (startPlacing, placeAt) in the web edition.
#include <3ds.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "catalog.h"
#include "gfx.h"
#include "net.h"
#include "scene.h"
#include "ui_int.h"
#include "world.h"

Ghost G;
_Static_assert(sizeof(Ghost)==28,"Precise placement must retain the ghost memory budget");

static struct {
  u32 inv_id, moving;
  bool pending;
  u64 pending_since, repeat_at;
  int last_dir;
  int wall_slot;
  /** Why the ghost cannot be placed here (NULL when it fits), shown on the Build Desk card. */
  const char *reason;
  char reason_buf[96];
  u64 busy_until;
} B;

bool build_active(void) { return G.on; }
bool build_busy(u64 now) { return G.on && (B.pending || now < B.busy_until); }
static void busy(void) { B.busy_until = now_ms() + 1500; }
void build_touch_busy(void) { busy(); }

/** 0: nobody on the tile; 1: the local player; 2: someone else. */
static int actor_at(int x, int y, bool pets_only) {
  u64 now = now_ms();
  for (int i = 0; i < MAX_ENTS; i++) {
    const Ent *e = &W.ents[i];
    if (!e->used) continue;
    if ((!pets_only && e->x == x && e->y == y) ||
        (ent_moving(e, now) && (int)(e->fx + .5f) == x && (int)(e->fy + .5f) == y)) return e->id == W.me ? 1 : 2;
  }
  return 0;
}

static bool refuse(const char *why) { B.reason = why; return false; }

// Builder :stackmode (server room.rs): 0 normal, 1 stack on any item, 2 flat. It lasts while
// the player stays in the room where it was typed, like on the server.
static struct { int mode; char slug[32]; } STACK;

void build_stack_command(const char *text) {
  if (strncmp(text, ":stackmode", 10) || (text[10] && text[10] != ' ') || !world_can_decorate()) return;
  const char *arg = text + 10;
  while (*arg == ' ') arg++;
  int mode = !strcmp(arg, "") ? STACK.mode == 0 && !strcmp(STACK.slug, W.slug) ? 1 : 0
           : !strcmp(arg, "0") || !strcmp(arg, "off") ? 0 : !strcmp(arg, "1") || !strcmp(arg, "on") ? 1
           : !strcmp(arg, "2") || !strcmp(arg, "flat") ? 2 : -1;
  if (mode < 0) return;
  STACK.mode = mode;
  snprintf(STACK.slug, sizeof STACK.slug, "%s", W.slug);
}

static int stack_mode(void) { return strcmp(STACK.slug, W.slug) ? 0 : STACK.mode; }

/** Keep a wall item in the part of the wall face that shows the whole sprite (Kepler local y). */
static void wall_clamp(void) {
  int lo, hi;
  if (G.wall && furni_wall_range(G.def, &lo, &hi)) {
    if (G.z < lo) G.z = lo;
    if (G.z > hi) G.z = hi;
  }
}

static bool can_place(Ghost *g) {
  const FurniDef *def = def_get(g->def);
  B.reason = NULL;
  if (!world_can_decorate() || !def) return refuse(TR("You cannot decorate this room."));
  if (def->kind == KIND_WALL) {
    g->z_fine=0;
    int lo, hi;
    bool ranged = furni_wall_range(g->def, &lo, &hi);
    bool door = g->rot % 2 == 0 && g->x == W.door_x + 1 && g->y == W.door_y;
    if (!world_tile(g->x, g->y) || (g->rot % 2 == 0 ? world_tile(g->x - 1, g->y) : world_tile(g->x, g->y - 1)))
      return refuse(TR("Choose a spot along the wall."));
    if (door) return refuse(TR("The door must stay clear."));
    if (g->z < 8 || g->z > 110 || (ranged && (g->z < lo || g->z > hi))) return refuse(TR("The wall ends here."));
    return true;
  }
  bool magic=def_height_helper(def)!=0;
  const Item *original = g->ignore ? world_item(g->ignore) : NULL;
  if (original) {
    if(!stack_mode()&&world_supports_items(original))return refuse(TR("Something is standing on it."));
    int ow, oh;
    def_size(original->def, original->rot, &ow, &oh);
    for (int dy = 0; dy < oh; dy++)
      for (int dx = 0; dx < ow; dx++) {
        int x = original->x + dx, y = original->y + dy;
        if (!magic&&(def->kind != KIND_FLOOR || def->seat > 0) && actor_at(x, y, false)) return refuse(TR("Someone is using it."));
      }
  }
  int w, h;
  def_size(g->def, (u8)g->rot, &w, &h);
  // Name the first rule the footprint breaks, in the order the server checks them.
  for (int dy = 0; dy < h; dy++)
    for (int dx = 0; dx < w; dx++) {
      int x = g->x + dx, y = g->y + dy;
      if (x == W.door_x && y == W.door_y) return refuse(TR("The door must stay clear."));
      if (!magic && !world_tile(x, y) && !(x >= 0 && y >= 0 && x < W.w && y < W.h && world_item_at(x, y)))
        return refuse(TR("Part of it is off the floor."));
    }
  WorldPlacement placement;
  if(!world_placement(g->def,g->x,g->y,g->rot,g->ignore,stack_mode(),&placement)) {
    for (int dy = 0; dy < h; dy++)
      for (int dx = 0; dx < w; dx++) {
        const Item *it = world_item_at(g->x + dx, g->y + dy);
        const FurniDef *other = it && it->id != g->ignore ? def_get(it->def) : NULL;
        if (other) {
          snprintf(B.reason_buf, sizeof B.reason_buf, TR("%s is already here."), other->name);
          return refuse(B.reason_buf);
        }
      }
    return refuse(TR("This spot is taken."));
  }
  for (int dy = 0; dy < h; dy++)
    for (int dx = 0; dx < w; dx++) {
      int x = g->x + dx, y = g->y + dy;
      int who = magic || (placement.helper_cells&(1ull<<(dy*w+dx))) ? 0 : actor_at(x, y, def->kind == KIND_FLOOR && def->seat == 0);
      if (who == 1) return refuse(TR("Your character is in the way."));
      if (who == 2) return refuse(TR("Someone is standing there."));
    }
  u32 height=placement.height100;
  g->z=(int)(height/100);g->z_fine=(u8)(height%100);return true;
}

// ---------------------------------------------------------------- walls

typedef struct { int x, y, rot; } WallSlot;

/** Tiles next to a wall (like renderer.wallAt), in traversal order. */
static int wall_slots(WallSlot *out, int cap) {
  int n = 0;
  for (int y = 0; y < W.h; y++)
    for (int x = 0; x < W.w; x++) {
      if (!world_tile(x, y)) continue;
      for (int rot = 0; rot < 2 && n < cap; rot++) {
        if (world_tile(x - (rot == 0), y - (rot == 1))) continue;
        if (rot == 0 && x == W.door_x + 1 && y == W.door_y) continue;
        out[n++] = (WallSlot){x, y, rot};
      }
    }
  return n;
}

static void wall_apply(void) {
  static WallSlot slots[256];
  int n = wall_slots(slots, 256);
  if (!n) return;
  B.wall_slot = ((B.wall_slot % n) + n) % n;
  G.x = slots[B.wall_slot].x; G.y = slots[B.wall_slot].y; G.rot = slots[B.wall_slot].rot;
}

// ---------------------------------------------------------------- controls

void build_start(u16 def, u32 inv_id, u32 moving) {
  if (!world_can_decorate()) {
    ui_toast(moving ? TR("You can arrange furniture only in rooms you create.")
                    : TR("You can place furniture only in rooms you create. Open Rooms to create your own."), now_ms());
    return;
  }
  const FurniDef *d = def_get(def);
  memset(&B, 0, sizeof B);
  B.inv_id = moving ? moving : inv_id;
  B.moving = moving;
  memset(&G, 0, sizeof G);
  G.on = true;
  G.def = def;
  G.ignore = moving;
  G.wall = d && d->kind == KIND_WALL;
  const Item *it = moving ? world_item(moving) : NULL;
  Ent *me = world_ent(W.me);
  // The player stops where they are: walking would move the reference point while furnishing.
  if (me && ent_moving(me, now_ms())) send_walk(me->x, me->y);
  if (it) { G.x = it->x; G.y = it->y; G.rot = it->rot; G.z = it->z; G.z_fine=it->z_fine; }
  else if (me) {
    // The tile in front of the player, not the one the player stands on.
    static const s8 FRONT[8][2] = {{0, -1}, {1, -1}, {1, 0}, {1, 1}, {0, 1}, {-1, 1}, {-1, 0}, {-1, -1}};
    G.x = me->x + FRONT[me->dir & 7][0]; G.y = me->y + FRONT[me->dir & 7][1];
    G.rot = def_rotation(def, 0);
    if (!G.wall) {
      // First free spot in rings around that tile; otherwise stay in front and explain why.
      // The first pass keeps the tiles next to the door free, so a suggestion never blocks the
      // way in; the second accepts them if nothing else fits.
      int fx = G.x, fy = G.y;
      bool found = false;
      for (int pass = 0; pass < 2 && !found; pass++)
        for (int r = 0; r <= 8 && !found; r++)
          for (int dy = -r; dy <= r && !found; dy++)
            for (int dx = -r; dx <= r && !found; dx++) {
              if ((dx < 0 ? -dx : dx) != r && (dy < 0 ? -dy : dy) != r) continue;
              Ghost probe = G; probe.x = fx + dx; probe.y = fy + dy;
              if (probe.x < 0 || probe.y < 0 || probe.x >= W.w || probe.y >= W.h) continue;
              if (!pass) {
                int w, h;
                def_size(probe.def, (u8)probe.rot, &w, &h);
                if (W.door_x >= probe.x - 1 && W.door_x <= probe.x + w && W.door_y >= probe.y - 1 && W.door_y <= probe.y + h) continue;
              }
              if (can_place(&probe)) { G.x = probe.x; G.y = probe.y; found = true; }
            }
      if (!found && !world_tile(fx, fy)) { G.x = me->x; G.y = me->y; }
    }
  }
  if (G.wall) {
    // Start at the wall slot closest to the item or the player.
    static WallSlot slots[256];
    int n = wall_slots(slots, 256), best = 0, best_d = 1 << 30;
    for (int i = 0; i < n; i++) {
      int dd = (slots[i].x - G.x) * (slots[i].x - G.x) + (slots[i].y - G.y) * (slots[i].y - G.y);
      if (dd < best_d) { best_d = dd; best = i; }
    }
    B.wall_slot = best;
    wall_apply();
    if (!it) G.z = 60;
    wall_clamp();
  }
  G.ok = can_place(&G);
  busy();
  ui_close();
  ui_build_reset();
}

void build_cancel(void) {
  if (B.pending) return;
  memset(&G, 0, sizeof G);
}

static void place(void) {
  if (B.pending) return;
  G.ok = can_place(&G);
  if (!G.ok) { ui_toast(G.wall ? TR("Choose a free spot on the wall.") : TR("That spot is not free."), now_ms()); return; }
  B.pending = true;
  B.pending_since = now_ms();
  if (B.moving) send_move(B.moving, G.x, G.y, G.rot, G.z);
  else send_place(B.inv_id, G.x, G.y, G.rot, G.z);
}

void build_result(u32 item_id) {
  if (!G.on || !B.pending || item_id != B.inv_id) return;
  B.pending = false;
  memset(&G, 0, sizeof G);
}

void build_notice(void) { B.pending = false; }

/** Map tap at fractional tile coordinates: walls take the nearest wall edge to the stylus. */
void build_tap_point(float fx, float fy) {
  if (!G.on || B.pending) return;
  busy();
  if (G.wall) {
    static WallSlot slots[256];
    int n = wall_slots(slots, 256), best = -1;
    float best_d = 9;
    for (int i = 0; i < n; i++) {
      // The middle of the slot's wall edge: rot 0 is the x-1 side, rot 1 the y-1 side.
      float ex = slots[i].x + (slots[i].rot == 1 ? .5f : 0), ey = slots[i].y + (slots[i].rot == 0 ? .5f : 0);
      float d = (ex - fx) * (ex - fx) + (ey - fy) * (ey - fy);
      if (d < best_d) { best_d = d; best = i; }
    }
    if (best >= 0) { B.wall_slot = best; wall_apply(); wall_clamp(); }
  } else {
    int x = (int)floorf(fx), y = (int)floorf(fy);
    if (x >= 0 && y >= 0 && x < W.w && y < W.h) { G.x = x; G.y = y; }
  }
  G.ok = can_place(&G);
}

void build_tap_tile(int x, int y) {
  if (!G.on || B.pending) return;
  if (G.wall) {
    static WallSlot slots[256];
    int n = wall_slots(slots, 256);
    for (int i = 0; i < n; i++) if (slots[i].x == x && slots[i].y == y) { B.wall_slot = i; wall_apply(); wall_clamp(); break; }
  } else { G.x = x; G.y = y; }
  G.ok = can_place(&G);
}

/** Screen direction of the pad → step on the isometric grid. */
static const s8 STEP[8][2] = {{-1, -1}, {0, -1}, {1, -1}, {1, 0}, {1, 1}, {0, 1}, {-1, 1}, {-1, 0}};

static int pad_dir(u32 held) {
  circlePosition cp;
  hidCircleRead(&cp);
  int dx = cp.dx, dy = cp.dy;
  if (held & KEY_DUP) dy += 150;
  if (held & KEY_DDOWN) dy -= 150;
  if (held & KEY_DRIGHT) dx += 150;
  if (held & KEY_DLEFT) dx -= 150;
  if (dx * dx + dy * dy < 50 * 50) return -1;
  float a = atan2f((float)dx, (float)dy);
  return ((int)lroundf(a / ((float)M_PI / 4)) + 8) & 7;
}

bool build_input(u32 down, u32 held, u64 now) {
  if (!G.on) return false;
  if (B.pending && now - B.pending_since > 8000) B.pending = false;
  if (down & KEY_B) { build_cancel(); return true; }
  if (down & KEY_A) { place(); return true; }
  // X pulls back to the 0.5x overview (L and R stay rotate / height); the camera follows the ghost.
  if (down & KEY_X) { scene_toggle_overview(); busy(); }
  // Y: the 2.5D view on the touch screen switches between the whole room and close to the item.
  if (down & KEY_Y) { ui_build_zoom(); busy(); }
  if (B.pending) return true;
  if (down & (KEY_L | KEY_R)) {
    if (G.wall) {
      // On the wall, L/R lower and raise the item.
      G.z += (down & KEY_R) ? 6 : -6;
      if (G.z < 8) G.z = 8;
      if (G.z > 110) G.z = 110;
      wall_clamp();
    } else G.rot = def_rotation(G.def, (u8)((G.rot + 1) & 3));
    G.ok = can_place(&G);
    busy();
  }
  int dir = pad_dir(held);
  if (dir < 0) { B.last_dir = -1; return true; }
  // First step immediately, then repeat like a cursor.
  if (dir != B.last_dir || now >= B.repeat_at) {
    if (G.wall) {
      // Wall slots are walked in a line: right/down move forward.
      B.wall_slot += (dir >= 1 && dir <= 4) ? 1 : -1;
      wall_apply(); wall_clamp();
    } else {
      int nx = G.x + STEP[dir][0], ny = G.y + STEP[dir][1];
      if (nx >= 0 && ny >= 0 && nx < W.w && ny < W.h) { G.x = nx; G.y = ny; }
    }
    G.ok = can_place(&G);
    busy();
    B.repeat_at = now + (dir == B.last_dir ? 110 : 320);
    B.last_dir = dir;
  }
  return true;
}

const char *build_state_text(void) {
  return B.pending ? TR("Placing…") : G.ok ? TR("Fits here. A places it.") : B.reason ? B.reason : TR("This spot is taken.");
}

/** A Build Desk action: a 26 px touch target with the matching button shown at its right. */
static bool desk_button(float x, float w, const char *label, const char *key, u32 face, bool enabled) {
  const float y = BOT_H - BD_BAR_H + 2, h = BD_BAR_H - 4;
  bool down = enabled && T.held && !T.dragging && T.x0 >= x && T.y0 >= y && T.x0 < x + w && T.y0 < y + h;
  fill_round(x, y, w, h, 6, sk_rgb(enabled ? 0x0b1216 : 0x3b464c));
  fill_round(x + 1, y + 1, w - 2, h - 2, 5, sk_rgb(!enabled ? 0x56636a : down ? 0x1c2830 : face));
  u32 ink = enabled ? 0xffffff : 0xa9b3b8;
  float kw = text_width(key, 9) + 8;
  fill_round(x + w - kw - 4, y + 6, kw, 14, 7, sk_rgba(0x000000, 90));
  sk_text(key, x + w - kw / 2 - 4, y + 7, 9, ink, 1, kw);
  sk_text(label, x + (w - kw - 4) / 2 + 1, y + 6, 11, ink, 1, w - kw - 10);
  return enabled && sk_hit(x, y, w, h);
}

/** Build Desk: a slim item strip, the room in 2.5D below it, and big actions at the bottom. */
void build_draw_panel(u64 now) {
  // The view first: the strip and the bar are drawn over its edges.
  ui_build_map(now);
  const FurniDef *d = def_get(G.def);
  const float sy = HEAD_H;
  fill_rect(0, sy, BOT_W, BD_STRIP_H, sk_rgb(0x22343c));
  fill_rect(0, sy + BD_STRIP_H - 1, BOT_W, 1, sk_rgb(0x0b1216));
  fill_round(3, sy + 2, BD_STRIP_H - 4, BD_STRIP_H - 4, 3, sk_rgb(SK_WHITE));
  gfx_furni_icon(G.def, 3 + (BD_STRIP_H - 4) / 2.f, sy + BD_STRIP_H / 2.f, BD_STRIP_H - 6);
  char pos[48];
  if (G.z_fine && !G.wall) snprintf(pos, sizeof pos, "%d, %d · %d.%02u", G.x, G.y, G.z, G.z_fine);
  else snprintf(pos, sizeof pos, "%d, %d · %d", G.x, G.y, G.z);
  float pw = sk_text(pos, BOT_W - 6, sy + 5, 9, 0x9aa7ad, 2, 80);
  sk_text(d ? d->name : TR("Item"), BD_STRIP_H + 3, sy + 4, 11, 0xffffff, 0, BOT_W - BD_STRIP_H - 14 - pw);
  // Action bar in place of the toolbar: rotate (or raise), view, place, cancel.
  const float by = BOT_H - BD_BAR_H;
  fill_rect(0, by, BOT_W, BD_BAR_H, sk_rgb(0x15232a));
  fill_rect(0, by, BOT_W, 1, sk_rgb(0x000000));
  float w = (BOT_W - 10) / 4.f;
  if (desk_button(2, w, G.wall ? TR("Raise") : TR("Rotate"), "L/R", 0x3d5866, !B.pending)) {
    if (G.wall) { G.z = G.z + 6 > 110 ? 110 : G.z + 6; wall_clamp(); }
    else G.rot = def_rotation(G.def, (u8)((G.rot + 1) & 3));
    G.ok = can_place(&G);
    busy();
  }
  if (desk_button(4 + w, w, ui_build_close() ? TR("Zoom out") : TR("Zoom in"), "Y", 0x3d5866, true)) { ui_build_zoom(); busy(); }
  if (desk_button(6 + 2 * w, w, TR("Place"), "A", 0x2f7a3b, G.ok && !B.pending)) place();
  if (desk_button(8 + 3 * w, w, TR("Cancel"), "B", 0x8a3a30, !B.pending)) { build_cancel(); return; }
}
