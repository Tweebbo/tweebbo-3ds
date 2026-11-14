#include "gen/game_rooms.h"
#include "sim.h"
#include "language.h"
#include "world.h"
#include <stdlib.h>
#include "assets.h"
#include "catalog.h"
#include "path.h"
#include "proto.h"
#include <ctype.h>
#include <stdio.h>
#include <string.h>

#define SIM_ENTS 16
#define SIM_ITEMS 128
#define PATH_CAP 160
#define TICK_MS 500
#define HANDOUT_TICKS 600
#define DRINK_TICKS 180
#define BOT_COUNT 0

typedef struct {
  bool used, bot, leaving;
  u32 id, guest;
  char name[24];
  u64 look;
  u8 x, y, dir, flags;
  u16 z;
  u8 path[PATH_CAP][2];
  int plen, ppos;
  int wave_ticks, active_ticks, drink_ticks;
  bool dirty;
  u8 drink, pending_drink;
  u32 pending_item;
  u64 next_think, reply_at, stop_dance_at;
  char reply[64];
} SEnt;

typedef struct { bool used; u32 id; u16 def; u8 x, y, rot, state; u16 z; u8 use_ticks, serve_delay, serve_drink, use_result; u32 serve_guest; } SItem;

static struct {
  const RoomModel *model;
  u8 w, h;
  char rows[64 * 64];
  SItem items[SIM_ITEMS];
  SEnt ents[SIM_ENTS];
  u32 next_eid, me, next_guest;
  u64 next_tick, next_spawn;
  int spawned;
  u32 credits;
  /** "My offline room": a classic room the player furnishes from the offline furniture box. */
  bool mine;
  u32 next_item;
} S;

// ---------------------------------------------------------------- my offline room
// Classic layout A with its original background. Furniture comes from a fixed box (OFFLINE_BOX),
// never from the online inventory, and the layout is saved to the SD card only: offline play
// cannot touch online credits or items.
#define MY_ROOM "my-room"
#define MY_ROOM_FILE DATA_DIR "/offline-room.txt"
#define INV_BASE 900000u
static const struct { u16 def; u8 count; } OFFLINE_BOX[] = {
  {1009, 2}, {1015, 2}, {1016, 2}, {1064, 2}, {1006, 2}, {1012, 1}, {1004, 2}, {1025, 1}, {1005, 4}, {1001, 2},
  {1023, 2}, {1017, 1}, {1018, 2}, {1028, 1}, {1029, 2}, {1032, 2}, {1033, 1}, {1053, 2}, {1046, 2}, {1073, 2},
  {1075, 2}, {1071, 1}, {1081, 2}, {1082, 2}, {1060, 1}, {1061, 1}, {1045, 1}, {1050, 1}, {1052, 2}, {1246, 2},
};
static RoomModel my_model;

// ---------------------------------------------------------------- helpers

static bool tile(int x, int y) { return x >= 0 && y >= 0 && x < S.w && y < S.h && S.rows[y * S.w + x] != 'x'; }

static SEnt *ent(u32 id) {
  for (int i = 0; i < SIM_ENTS; i++) if (S.ents[i].used && S.ents[i].id == id) return &S.ents[i];
  return NULL;
}

static SItem *item(u32 id) {
  for (int i = 0; i < SIM_ITEMS; i++) if (S.items[i].used && S.items[i].id == id) return &S.items[i];
  return NULL;
}

static bool covers(const SItem *it, int x, int y) {
  int w, h;
  def_size(it->def, it->rot, &w, &h);
  return x >= it->x && y >= it->y && x < it->x + w && y < it->y + h;
}

static SItem *item_at(int x, int y) {
  SItem *best = NULL;
  if (!tile(x, y)) return NULL;
  for (int i = 0; i < SIM_ITEMS; i++) {
    SItem *it = &S.items[i];
    const FurniDef *d = it->used ? def_get(it->def) : NULL;
    if (!d || d->kind == KIND_WALL || !covers(it, x, y)) continue;
    if (!best || it->z > best->z || (it->z == best->z && d->kind != KIND_FLOOR)) best = it;
  }
  return best;
}

/** Seat drawn in the room image (the lobby): its facing direction, or -1 (pack.py DRAWN_SEAT_ROOMS). */
static int drawn_seat(int x, int y) {
  for (int i = 0; i < public_seat_count; i++)
    if (public_seats[i].x == x && public_seats[i].y == y && !strcmp(public_seats[i].room, S.model->key)) return public_seats[i].dir;
  return -1;
}

/** Solid tile drawn in the room image (the lobby counter, tables, lamps). */
static bool drawn_block(int x, int y) {
  for (int i = 0; i < public_blocked_count; i++)
    if (public_blocked[i].x == x && public_blocked[i].y == y && !strcmp(public_blocked[i].room, S.model->key)) return true;
  return false;
}

static bool can_walk(int x, int y, bool goal) {
  if (!tile(x, y) || drawn_block(x, y)) return false;
  SItem *it = item_at(x, y);
  if (!it) return true;
  const FurniDef *d = def_get(it->def);
  if (!d) return false;
  if (d->flags & DEF_GATE) return it->state == 1;
  if (d->flags & (DEF_LAY | DEF_TELEPORTER)) return goal;
  if (d->kind == KIND_FLOOR) return true;
  if (d->kind == KIND_SIT) return goal;
  return false;
}

static bool occupied(int x, int y, u32 except) {
  for (int i = 0; i < SIM_ENTS; i++) {
    SEnt *e = &S.ents[i];
    if (e->used && e->id != except && e->x == x && e->y == y) return true;
  }
  return false;
}

// Players pass through each other, so only furniture (can_walk) blocks a route; occupied()
// is still used to pick free tiles to stand on or spawn at.
static bool walk_cb(void *ctx, int x, int y, bool goal) {
  (void)ctx;
  return can_walk(x, y, goal);
}

static void send(const Writer *w) { sim_deliver(w->buf, w->len); }

static void w_ent(Writer *w, const SEnt *e) {
  w_var(w, e->id); w_str(w, e->name);
  w_u8(w, e->x); w_u8(w, e->y); w_u8(w, e->dir); w_u8(w, e->flags);
  w_var(w, e->look); w_u16(w, e->z); w_var(w, e->guest);
}

static void w_item(Writer *w, const SItem *it) {
  w_var(w, it->id); w_u16(w, it->def);
  w_u8(w, it->x); w_u8(w, it->y); w_u8(w, it->rot); w_u8(w, it->state);
  w_var(w, 0); w_u16(w, it->z);
}

static void notice(const char *text) {
  Writer w; w_begin(&w, S_NOTICE); w_str(&w, text); send(&w);
}

static int count_ents(void) {
  int n = 0;
  for (int i = 0; i < SIM_ENTS; i++) n += S.ents[i].used;
  return n;
}

static void online(void) {
  Writer w; w_begin(&w, S_ONLINE); w_var(&w, (u64)count_ents()+5); send(&w);
}

static void carry(const SEnt *e) {
  Writer w; w_begin(&w, S_CARRY); w_var(&w, e->id); w_u8(&w, e->drink); w_var(&w, (u64)e->drink_ticks * TICK_MS); send(&w);
}

// ---------------------------------------------------------------- actions

static void walk_to(SEnt *e, int x, int y) {
  SItem *bed = item_at(x, y);
  const FurniDef *bd = bed ? def_get(bed->def) : NULL;
  if (bd && (bd->flags & DEF_LAY)) { if (bed->rot % 2 == 0) y = bed->y; else x = bed->x; }
  if (!tile(x, y)) return;
  if (e->x == x && e->y == y) {
    if (bd && (bd->flags & DEF_LAY)) {
      e->plen = e->ppos = 0;
      e->flags = (e->flags & ~(FLAG_SIT | FLAG_DANCE | FLAG_WAVE)) | FLAG_LAY;
      e->dir = bed->rot * 2; e->dirty = true;
    }
    return;
  }
  static u8 path[PATH_CAP][2];
  int n = path_find(S.w, S.h, e->x, e->y, x, y, walk_cb, &e->id, path, PATH_CAP);
  if (n < 0) return;
  memcpy(e->path, path, sizeof(u8[2]) * (size_t)n);
  e->plen = n; e->ppos = 0;
  if (e->flags & (FLAG_SIT | FLAG_LAY)) { e->flags &= ~(FLAG_SIT | FLAG_LAY); e->dirty = true; }
}

static void say(SEnt *e, const char *text) {
  char clean[101];
  int n = 0;
  for (const char *p = text; *p && n < 100; p++) if ((u8)*p >= 32) clean[n++] = *p;
  clean[n] = 0;
  char *start = clean;
  while (*start == ' ') start++;
  for (int i = (int)strlen(start) - 1; i >= 0 && start[i] == ' '; i--) start[i] = 0;
  if (!*start) return;
  Writer w; w_begin(&w, S_CHAT); w_var(&w, e->id); w_str(&w, start); send(&w);
}

static void gesture(SEnt *e, int kind) {
  switch (kind) {
    case GESTURE_WAVE: e->flags |= FLAG_WAVE; e->wave_ticks = 4; break;
    case GESTURE_DANCE:
      if (e->ppos < e->plen) return;
      e->flags ^= FLAG_DANCE; e->flags &= ~(FLAG_SIT|FLAG_LAY); break;
    case GESTURE_SIT:
      if (e->ppos < e->plen) return;
      if(e->flags & (FLAG_SIT|FLAG_LAY))e->flags &= ~(FLAG_SIT|FLAG_LAY);
      else e->flags |= FLAG_SIT;
      e->flags &= ~FLAG_DANCE; e->dir &= ~1;
      break;
    default: return;
  }
  e->dirty = true;
}

static bool beside(const SEnt *e, const SItem *it) {
  if (abs((int)e->z-(int)it->z)>64) return false;
  int w, h;
  def_size(it->def, it->rot, &w, &h);
  for (int y = it->y; y < it->y + h; y++)
    for (int x = it->x; x < it->x + w; x++)
      if ((e->x > x ? e->x - x : x - e->x) + (e->y > y ? e->y - y : y - e->y) == 1) return true;
  return false;
}

static void item_update(const SItem *it) {
  Writer w; w_begin(&w,S_ITEM_UPDATE);w_item(&w,it);send(&w);
}

static void deliver_drink(SEnt *e, SItem *it, u8 drink) {
  e->drink = drink; e->drink_ticks = DRINK_TICKS; e->pending_item = 0;
  e->flags &= ~FLAG_DANCE;
  // Face the dispenser when receiving the drink.
  e->dir = dir_of(it->x - e->x, it->y - e->y);
  e->dirty = true;
  carry(e);
}

static void serve(SEnt *e, SItem *it, u8 drink) {
  const FurniDef *d=def_get(it->def);
  e->pending_item=0;
  if(it->serve_guest)return;
  if(d->use_ticks){it->state=1;it->use_ticks=d->use_ticks;item_update(it);}
  if(d->use_delay){it->serve_guest=e->id;it->serve_drink=drink;it->serve_delay=d->use_delay;return;}
  deliver_drink(e,it,drink);
}

static void approach(SEnt *e,SItem *it,u8 drink) {
  int w, h, n = 0;
  u8 cand[32][3];
  def_size(it->def, it->rot, &w, &h);
  static const s8 N4[4][2] = {{0, -1}, {1, 0}, {0, 1}, {-1, 0}};
  // Free tiles next to the dispenser, nearest first.
  for (int y = it->y; y < it->y + h; y++)
    for (int x = it->x; x < it->x + w; x++)
      for (int k = 0; k < 4 && n < 32; k++) {
        int nx = x + N4[k][0], ny = y + N4[k][1];
        if (!can_walk(nx, ny, false)) continue;
        int dist = (e->x > nx ? e->x - nx : nx - e->x) + (e->y > ny ? e->y - ny : ny - e->y);
        cand[n][0] = (u8)nx; cand[n][1] = (u8)ny; cand[n][2] = (u8)(dist > 255 ? 255 : dist); n++;
      }
  for (int i = 1; i < n; i++)
    for (int j = i; j > 0 && cand[j][2] < cand[j - 1][2]; j--) {
      u8 t[3]; memcpy(t, cand[j], 3); memcpy(cand[j], cand[j - 1], 3); memcpy(cand[j - 1], t, 3);
    }
  for (int i = 0; i < n; i++) {
    walk_to(e, cand[i][0], cand[i][1]);
    if (e->ppos < e->plen) { e->pending_item = it->id; e->pending_drink = drink; return; }
  }
  if (!e->bot) notice("Leave a free tile beside the dispenser to get a drink.");
}

static void request_drink(SEnt *e, u32 id, u8 drink) {
  if (!id && !drink) { e->drink = 0; e->drink_ticks = 0; e->pending_item = 0; carry(e); return; }
  SItem *it=item(id);const FurniDef *d=it?def_get(it->def):NULL;
  if(!d || !d->drink)return;
  int choices[32],count=0;
  for(const char *p=d->drinks;p && *p && count<32;){choices[count++]=atoi(p);p=strchr(p,',');if(p)p++;}
  if(!count)return;
  if(!drink)drink=(u8)choices[rnd_range(0,count)];
  bool valid=false;for(int i=0;i<count;i++)valid|=choices[i]==drink;
  if(!valid)return;
  e->pending_item=0;
  if(beside(e,it))serve(e,it,drink);else approach(e,it,drink);
}

static void use_stateful(SEnt *e,SItem *it) {
  const FurniDef *d=def_get(it->def);
  if(!(d->use_flags&USE_STATE) || ((d->use_flags&USE_RIGHTS) && !world_can_decorate()))return;
  if((d->use_flags&USE_TOUCH) && !beside(e,it)){approach(e,it,0);return;}
  if((d->flags&DEF_GATE) && it->state && occupied(it->x,it->y,0))return;
  if(d->use_random){
    if(it->use_ticks)return;
    if(d->kind==KIND_DICE){it->state=d->use_random;it->use_result=rnd_range(0,d->use_random);it->use_ticks=7;}
    else{it->state=3*d->use_random+1;it->use_result=rnd_range(1,d->use_random+1);it->use_ticks=1;}
    item_update(it);return;
  }
  it->state=d->use_ticks?1:(it->state+1)%(d->states>1?d->states:2);
  it->use_ticks=d->use_ticks;
  item_update(it);
}

static bool valid_name(const char *n) {
  int len = (int)strlen(n);
  if (len < 3 || len > 20) return false;
  for (const char *p = n; *p; p++) if (!isalnum((u8)*p) && *p != '_' && *p != '-') return false;
  return true;
}

static bool valid_look(u64 look) {
  int hair = (int)(((look >> 2) & 7) | (((look >> 19) & 7) << 3));
  int top = (int)(((look >> 12) & 3) | (((look >> 22) & 31) << 2));
  return (look >> 32) <= (u64)wardrobe_faces_count && hair < wardrobe_hair_count && top < wardrobe_tops_count &&
         (int)((look >> 27) & 7) < wardrobe_bottoms_count && (int)((look >> 30) & 3) < wardrobe_shoes_count;
}

// ---------------------------------------------------------------- bots

static const char *ANIMALS[] = {"Penguin", "Fox", "Cat", "Panda", "Koala", "Owl", "Otter", "Tiger", "Hedgehog",
                                "Lynx", "Seal", "Llama", "Raccoon", "Badger", "Dolphin", "Falcon", "Octopus", "Axolotl"};
static const char *ADJECTIVES[] = {"Swift", "Happy", "Wise", "Wild", "Calm", "Brave", "Curious", "Golden", "Shy",
                                   "Bold", "Night", "Cosmic", "Chill", "Turbo"};
static const char *LINES[] = {
  "Hey everyone!", "This lobby is so cozy", "Anyone want a coffee?", "brb", "lol",
  "Who else is on a 3DS?", "Nice outfit!", "I love these sofas", "Hello from the browser!",
  "Let's dance!", "Has anyone seen the park?", "The cola machine works!", "gg",
  "First time here, hi!", "Chilling...", "What's up?",
};
static const char *GREETINGS[] = {"Hi!", "Hey there!", "Hello :)", "Welcome!", "Yo!", "Hiya!"};

void random_name(char *out, int cap) {
  snprintf(out, (size_t)cap, "%s%s%d", ANIMALS[rnd_range(0, COUNT(ANIMALS))],
           ADJECTIVES[rnd_range(0, COUNT(ADJECTIVES))], rnd_range(10, 1000));
}

u64 random_look(void) {
  return (u64)rnd_range(0, 4) | (u64)rnd_range(0, 7) << 2 | (u64)rnd_range(0, 8) << 5 |
         (u64)rnd_range(0, 16) << 8 | (u64)rnd_range(0, 4) << 12 | (u64)rnd_range(0, 8) << 14 |
         (u64)rnd_range(0, 4) << 17;
}

/** Tiles next to the door: if someone stops there, nobody else can enter. */
static bool near_door(int x, int y) {
  int dx = x - S.model->door_x, dy = y - S.model->door_y;
  return dx >= -1 && dx <= 1 && dy >= -1 && dy <= 1;
}

/** Walks in to the arrival tile or, if taken, the nearest free one. */
static void enter(SEnt *e) {
  int tx = S.model->target_x, ty = S.model->target_y;
  if (tx == 255) return;
  for (int r = 0; r < 4; r++)
    for (int dy = -r; dy <= r; dy++)
      for (int dx = -r; dx <= r; dx++) {
        if ((dx < 0 ? -dx : dx) != r && (dy < 0 ? -dy : dy) != r) continue;
        int x = tx + dx, y = ty + dy;
        if (!can_walk(x, y, false) || near_door(x, y)) continue;
        walk_to(e, x, y);
        if (e->ppos < e->plen) return;
      }
}

static u16 public_floor(int x,int y) {
  for(const GameRoomPort *p=game_room_ports;p->model;p++)if(!strcmp(S.model->key,p->model)){
    if(x<0||y<0||x>=S.w||y>=S.h)return 0;
    char cell=S.rows[y*S.w+x];return cell>='0'&&cell<='9'?(cell-'0')*p->height_unit:0;
  }
  return 0;
}

static SEnt *add_ent(const char *name, u64 look, bool bot) {
  SEnt *e = NULL;
  for (int i = 0; i < SIM_ENTS && !e; i++) if (!S.ents[i].used) e = &S.ents[i];
  if (!e) return NULL;
  memset(e, 0, sizeof *e);
  e->used = true; e->bot = bot;
  e->id = S.next_eid++;
  e->guest = S.next_guest++;
  snprintf(e->name, sizeof e->name, "%s", name);
  e->look = look;
  e->x = S.model->door_x; e->y = S.model->door_y; e->dir = S.model->dir;
  e->z=public_floor(e->x,e->y);
  Writer w; w_begin(&w, S_ENTITY_ADD); w_ent(&w, e); send(&w);
  enter(e);
  online();
  return e;
}

static void remove_ent(SEnt *e) {
  Writer w; w_begin(&w, S_ENTITY_REMOVE); w_var(&w, e->id); send(&w);
  e->used = false;
  online();
}

static void random_tile(int *x, int *y) {
  for (int tries = 0; tries < 200; tries++) {
    int tx = rnd_range(0, S.w), ty = rnd_range(0, S.h);
    if (can_walk(tx, ty, false) && !occupied(tx, ty, 0) && !near_door(tx, ty)) { *x = tx; *y = ty; return; }
  }
  *x = *y = -1;
}

static bool random_seat(int *x, int *y) {
  int seen = 0;
  *x = *y = -1;
  for (int i = 0; i < SIM_ITEMS; i++) {
    SItem *it = &S.items[i];
    const FurniDef *d = it->used ? def_get(it->def) : NULL;
    if (!d || d->kind != KIND_SIT) continue;
    int w, h;
    def_size(it->def, it->rot, &w, &h);
    for (int ty = it->y; ty < it->y + h; ty++)
      for (int tx = it->x; tx < it->x + w; tx++)
        if (!occupied(tx, ty, 0) && rnd_range(0, ++seen) == 0) { *x = tx; *y = ty; }
  }
  // Bots also take the seats drawn in the lobby image.
  for (int i = 0; i < public_seat_count; i++) {
    const PublicSeat *ps = &public_seats[i];
    if (!strcmp(ps->room, S.model->key) && !occupied(ps->x, ps->y, 0) && rnd_range(0, ++seen) == 0) { *x = ps->x; *y = ps->y; }
  }
  return *x >= 0;
}

static SItem *random_dispenser(void) {
  SItem *pick = NULL;
  int seen = 0;
  for (int i = 0; i < SIM_ITEMS; i++) {
    const FurniDef *d = S.items[i].used ? def_get(S.items[i].def) : NULL;
    if (d && d->drink && rnd_range(0, ++seen) == 0) pick = &S.items[i];
  }
  return pick;
}

static void think(SEnt *e, u64 now) {
  if (e->reply[0] && now >= e->reply_at) { say(e, e->reply); e->reply[0] = 0; }
  if (e->stop_dance_at && now >= e->stop_dance_at) {
    e->stop_dance_at = 0;
    if (e->flags & FLAG_DANCE) gesture(e, GESTURE_DANCE);
  }
  if (e->ppos < e->plen || e->pending_item || now < e->next_think) return;
  if (e->leaving) { remove_ent(e); S.next_spawn = now + (u64)rnd_range(8000, 20000); return; }
  e->next_think = now + (u64)rnd_range(2500, 9000);
  int r = rnd_range(0, 100), x, y;
  if (r < 40) { random_tile(&x, &y); if (x >= 0) walk_to(e, x, y); }
  else if (r < 58) { if (random_seat(&x, &y)) walk_to(e, x, y); }
  else if (r < 65) gesture(e, GESTURE_WAVE);
  else if (r < 71 && !(e->flags & FLAG_SIT)) {
    gesture(e, GESTURE_DANCE);
    if (e->flags & FLAG_DANCE) e->stop_dance_at = now + (u64)rnd_range(6000, 15000);
  }
  else if (r < 86) say(e, LINES[rnd_range(0, COUNT(LINES))]);
  else if (r < 93 && !e->drink) { SItem *it = random_dispenser(); if (it) request_drink(e, it->id, 0); }
  else if (r < 95 && count_ents() > 3) {
    // Leaves through the door; another visitor will arrive later.
    e->leaving = true;
    if (S.model->target_x != 255) walk_to(e, S.model->target_x, S.model->target_y);
  }
}

static void bots_answer(const char *text, u64 now) {
  char low[128];
  int n = 0;
  for (const char *p = text; *p && n < 127; p++) low[n++] = (char)tolower((u8)*p);
  low[n] = 0;
  if (!strstr(low, "hi") && !strstr(low, "hello") && !strstr(low, "hey")) return;
  int answered = 0;
  for (int i = 0; i < SIM_ENTS && answered < 2; i++) {
    SEnt *e = &S.ents[i];
    if (!e->used || !e->bot || e->reply[0] || rnd_range(0, 3) == 0) continue;
    snprintf(e->reply, sizeof e->reply, "%s", GREETINGS[rnd_range(0, COUNT(GREETINGS))]);
    e->reply_at = now + (u64)rnd_range(700, 2500);
    gesture(e, GESTURE_WAVE);
    answered++;
  }
}

// ---------------------------------------------------------------- tick

static void tick(u64 now) {
  for(int i=0;i<SIM_ITEMS;i++){
    SItem *it=&S.items[i];if(!it->used)continue;
    if(it->serve_guest && it->serve_delay && --it->serve_delay==0){
      SEnt *guest=ent(it->serve_guest);
      if(guest && beside(guest,it))deliver_drink(guest,it,it->serve_drink);
      it->serve_guest=0;
    }
    if(it->use_ticks && --it->use_ticks==0){
      const FurniDef *d=def_get(it->def);
      if(d->use_random){
        if(d->kind==KIND_DICE)it->state=it->use_result;
        else if(it->state==3*d->use_random+1){it->state=3*d->use_random+2;it->use_ticks=8;}
        else if(it->state==3*d->use_random+2){it->state=d->use_random+it->use_result;it->use_ticks=1;}
        else it->state=2*d->use_random+it->use_result;
      }else it->state=0;
      it->serve_guest=0;item_update(it);
    }
  }
  for (int i = 0; i < SIM_ENTS; i++) {
    SEnt *e = &S.ents[i];
    if (!e->used) continue;
    if (e->ppos < e->plen) {
      int nx = e->path[e->ppos][0], ny = e->path[e->ppos][1];
      bool last = e->ppos == e->plen - 1;
      if (can_walk(nx, ny, last)) {
        e->ppos++;
        e->dir = dir_of(nx - e->x, ny - e->y);
        e->x = (u8)nx; e->y = (u8)ny;
        SItem *seat = last ? item_at(nx, ny) : NULL;
        const FurniDef *d = seat ? def_get(seat->def) : NULL;
        if (d && (d->kind == KIND_SIT || (d->flags & DEF_LAY))) {
          e->flags = (u8)((e->flags & ~(FLAG_SIT | FLAG_LAY | FLAG_DANCE | FLAG_WAVE)) | (d->kind == KIND_SIT ? FLAG_SIT : FLAG_LAY));
          e->dir = (u8)(seat->rot * 2);
        } else if (last && !seat && drawn_seat(nx, ny) >= 0) {
          e->flags = (u8)((e->flags & ~(FLAG_SIT | FLAG_LAY | FLAG_DANCE | FLAG_WAVE)) | FLAG_SIT);
          e->dir = (u8)drawn_seat(nx, ny);
        }
      } else {
        e->plen = e->ppos = 0;
      }
      e->dirty = true;
    }
    if (e->wave_ticks > 0 && --e->wave_ticks == 0) { e->flags &= ~FLAG_WAVE; e->dirty = true; }
    if (e->ppos >= e->plen && e->pending_item) {
      SItem *it = item(e->pending_item);
      if (it && beside(e, it)) {if(e->pending_drink)serve(e,it,e->pending_drink);else use_stateful(e,it);}
      e->pending_item = 0;
    }
    if (e->drink_ticks > 0 && --e->drink_ticks == 0) { e->drink = 0; carry(e); }
    if (!e->bot && ++e->active_ticks >= HANDOUT_TICKS) {
      e->active_ticks = 0;
      S.credits += 10;
      Writer w; w_begin(&w, S_CREDITS); w_var(&w, S.credits); send(&w);
      notice("+10 credits for hanging out here.");
      profile_save(e->name, e->look, S.credits);
    }
  }
  int dirty = 0;
  for(int i=0;i<SIM_ENTS;i++) {
    SEnt *e=&S.ents[i];if(!e->used)continue;
    SItem *it=item_at(e->x,e->y);const FurniDef *d=it?def_get(it->def):NULL;
    u16 z=it?it->z:public_floor(e->x,e->y);
    if(d&&(d->kind==KIND_FLOOR||(e->ppos>=e->plen&&!(e->flags&(FLAG_SIT|FLAG_LAY))&&(d->kind==KIND_SIT||(d->flags&DEF_LAY)))))z+=d->seat;
    if(e->z!=z){e->z=z;e->dirty=true;}
  }
  for (int i = 0; i < SIM_ENTS; i++) dirty += S.ents[i].used && S.ents[i].dirty;
  if (dirty) {
    Writer w; w_begin(&w, S_DELTAS); w_var(&w, (u64)dirty);
    for (int i = 0; i < SIM_ENTS; i++) {
      SEnt *e = &S.ents[i];
      if (!e->used || !e->dirty) continue;
      e->dirty = false;
      bool more = e->ppos < e->plen;
      w_var(&w, e->id); w_u8(&w, e->x); w_u8(&w, e->y); w_u8(&w, e->dir); w_u8(&w, e->flags);
      w_u8(&w, more ? e->path[e->ppos][0] : 255); w_u8(&w, more ? e->path[e->ppos][1] : 255);
      w_u16(&w, e->z);
    }
    send(&w);
  }
  (void)now;
}

// ---------------------------------------------------------------- API

/** Public slug of a room model, as the server exposes it (lobby, park, pool…). */
static const char *model_slug(const char *model) {
  for(const GameRoomPort *p=game_room_ports;p->model;p++)if(!strcmp(model,p->model))return p->slug;
  if (!strcmp(model, "newbie_lobby")) return "lobby";
  if (!strcmp(model, "newbie_lobby_es")) return "lobby-es";
  if (!strcmp(model, "newbie_lobby_zh")) return "lobby-zh";
  if (!strcmp(model, "newbie_lobby_ja")) return "lobby-ja";
  if (!strcmp(model, "park_a")) return "park";
  if (!strcmp(model, "pool_a")) return "pool";
  if (!strcmp(model, "pool_b")) return "diving";
  if (!strcmp(model, "md_a")) return "rooftop";
  return model;
}

/** Accepts either a public slug or the packed model key. */
static const char *model_key(const char *room) {
  for(const GameRoomPort *p=game_room_ports;p->model;p++)if(!strcmp(room,p->slug))return p->model;
  if (!strcmp(room, "lobby")) return "newbie_lobby";
  if (!strcmp(room, "lobby-es")) return "newbie_lobby_es";
  if (!strcmp(room, "lobby-zh")) return "newbie_lobby_zh";
  if (!strcmp(room, "lobby-ja")) return "newbie_lobby_ja";
  if (!strcmp(room, "park")) return "park_a";
  if (!strcmp(room, "pool")) return "pool_a";
  if (!strcmp(room, "diving")) return "pool_b";
  if (!strcmp(room, "rooftop")) return "md_a";
  if (!strcmp(room, "igloo")) return "igloo_waddle";
  return room;
}

static void my_room_save(void) {
  FILE *f = fopen(MY_ROOM_FILE, "w");
  if (!f) return;
  for (int i = 0; i < SIM_ITEMS; i++)
    if (S.items[i].used) fprintf(f, "%u %u %u %u %u\n", S.items[i].def, S.items[i].x, S.items[i].y, S.items[i].rot, S.items[i].z);
  fclose(f);
}

/** Box entries still in the hand: the box count minus what stands in the room. */
static int box_left(int box) {
  int left = OFFLINE_BOX[box].count;
  for (int i = 0; i < SIM_ITEMS; i++) if (S.items[i].used && S.items[i].def == OFFLINE_BOX[box].def) left--;
  return left;
}

static void send_inventory(void) {
  Writer w;
  static u8 big[4096];
  w_begin_into(&w, S_INVENTORY, big, sizeof big);
  int n = 0;
  for (int b = 0; b < (int)COUNT(OFFLINE_BOX); b++) if (def_get(OFFLINE_BOX[b].def)) { int l = box_left(b); n += l > 0 ? l : 0; }
  w_var(&w, (u64)n);
  for (int b = 0; b < (int)COUNT(OFFLINE_BOX); b++) {
    if (!def_get(OFFLINE_BOX[b].def)) continue;
    // Stable ids per box slot and copy, so the hand can tell copies apart.
    for (int c = 0, l = box_left(b); c < l; c++) { w_var(&w, INV_BASE + (u32)b * 16 + (u32)c); w_u16(&w, OFFLINE_BOX[b].def); }
  }
  send(&w);
}

static void my_room_start(void) {
  const RoomBackground *bg = NULL;
  for (int i = 0; i < room_background_count; i++) if (!strcmp(room_backgrounds[i].model, "model_a")) bg = &room_backgrounds[i];
  if (!bg) return;
  my_model = (RoomModel){.key = "model_a", .name = "My offline room", .rows = bg->rows, .door_x = bg->door_x, .door_y = bg->door_y, .dir = 2};
  S.model = &my_model;
  S.mine = true;
}

static void my_room_load(void) {
  FILE *f = fopen(MY_ROOM_FILE, "r");
  if (!f) return;
  unsigned def, x, y, rot, z;
  for (int i = 0; i < SIM_ITEMS && fscanf(f, "%u %u %u %u %u", &def, &x, &y, &rot, &z) == 5;) {
    if (!def_get((u16)def) || x >= S.w || y >= S.h) continue;
    S.items[i++] = (SItem){true, ++S.next_item, (u16)def, (u8)x, (u8)y, (u8)rot, 0, (u16)z};
  }
  fclose(f);
}

/** Whether a piece fits in the offline room: every footprint tile on the floor, the door kept
 *  clear, and no other piece below it except rugs. Stacked pieces (z > 0) and wall items only
 *  need their anchor tile, as the client's Build Desk already checked the stack. */
static bool my_room_fits(u16 def, int x, int y, u8 rot, u16 z, u32 except) {
  const FurniDef *d = def_get(def);
  if (!d) return false;
  if (d->kind == KIND_WALL) return x >= 0 && y >= 0 && x < S.w && y < S.h;
  if (z > 0) return tile(x, y);
  int w, h;
  def_size(def, rot, &w, &h);
  for (int dy = 0; dy < h; dy++)
    for (int dx = 0; dx < w; dx++) {
      int tx = x + dx, ty = y + dy;
      if (!tile(tx, ty) || (tx == S.model->door_x && ty == S.model->door_y)) return false;
      for (int i = 0; i < SIM_ITEMS; i++) {
        const SItem *o = &S.items[i];
        const FurniDef *od = o->used && o->id != except ? def_get(o->def) : NULL;
        if (!od || od->kind == KIND_WALL || !covers(o, tx, ty)) continue;
        if (d->kind != KIND_FLOOR && od->kind != KIND_FLOOR) return false;
      }
    }
  return true;
}

static SItem *free_slot(void) {
  for (int i = 0; i < SIM_ITEMS; i++) if (!S.items[i].used) return &S.items[i];
  return NULL;
}

static void item_added(const SItem *it) { Writer w; w_begin(&w, S_ITEM_ADD); w_item(&w, it); send(&w); }

static void my_room_msg(SEnt *e, u8 kind, Reader *r) {
  (void)e;
  if (kind == C_PLACE) {
    u32 inv = (u32)r_var(r); u8 x = r_u8(r), y = r_u8(r), rot = r_u8(r); u16 z = r_u16(r);
    u32 b = (inv - INV_BASE) / 16;
    if (r->err || inv < INV_BASE || b >= COUNT(OFFLINE_BOX) || box_left((int)b) <= 0) { notice(TR("That item is not in your offline box.")); return; }
    if (!my_room_fits(OFFLINE_BOX[b].def, x, y, rot, z, 0)) { notice(TR("That spot is not free.")); return; }
    SItem *it = free_slot();
    if (!it) { notice(TR("Your offline room is full.")); return; }
    *it = (SItem){true, ++S.next_item, OFFLINE_BOX[b].def, x, y, rot, 0, z};
    { Writer w; w_begin(&w, S_INV_REMOVE); w_var(&w, inv); send(&w); }
    item_added(it);
    my_room_save();
    return;
  }
  if (kind == C_MOVE) {
    SItem *it = item((u32)r_var(r)); u8 x = r_u8(r), y = r_u8(r), rot = r_u8(r); u16 z = r_u16(r);
    if (r->err || !it) return;
    // A refused move sends the piece back to where it was, so the client does not keep the ghost spot.
    if (!my_room_fits(it->def, x, y, rot, z, it->id)) { notice(TR("That spot is not free.")); item_update(it); return; }
    it->x = x; it->y = y; it->rot = rot; it->z = z;
    item_update(it);
    my_room_save();
    return;
  }
  if (kind == C_ROTATE) {
    SItem *it = item((u32)r_var(r));
    if (r->err || !it) return;
    u8 rot = def_rotation(it->def, (u8)((it->rot + 1) & 3));
    if (!my_room_fits(it->def, it->x, it->y, rot, it->z, it->id)) { notice(TR("There is no room to turn it here.")); return; }
    it->rot = rot;
    item_update(it);
    my_room_save();
    return;
  }
  if (kind == C_PICKUP) {
    SItem *it = item((u32)r_var(r));
    if (r->err || !it) return;
    { Writer w; w_begin(&w, S_ITEM_REMOVE); w_var(&w, it->id); send(&w); }
    it->used = false;
    my_room_save();
    send_inventory();
  }
}

void sim_start(const char *room_key, u64 now) {
  memset(&S, 0, sizeof S);
  bool mine = room_key && !strcmp(room_key, MY_ROOM);
  room_key = model_key(room_key ? room_key : "lobby");
  S.model = &room_models[0];
  for (int i = 0; i < room_model_count; i++) if (!strcmp(room_models[i].key, room_key)) S.model = &room_models[i];
  if (mine) my_room_start();
  const char *p = S.model->rows;
  int y = 0, w = 0;
  memset(S.rows, 'x', sizeof S.rows);
  // First pass: dimensions; second: copy the rows.
  for (const char *q = p; *q; y++) {
    int x = 0;
    while (q[x] && q[x] != '\n') x++;
    if (x > w) w = x;
    q += x + (q[x] == '\n');
  }
  S.w = (u8)w; S.h = (u8)y;
  for (int ry = 0; ry < S.h && *p; ry++) {
    for (int x = 0; *p && *p != '\n'; x++, p++) S.rows[ry * S.w + x] = *p;
    if (*p == '\n') p++;
  }
  for (int i = 0; i < S.model->item_count && i < SIM_ITEMS; i++) {
    const RoomItem *src = &S.model->items[i];
    S.items[i] = (SItem){true, src->id, src->def, src->x, src->y, src->rot, 0, src->z};
  }
  if (S.mine) my_room_load();
  S.next_eid = 1;
  S.next_guest = 1000;
  S.next_tick = now + TICK_MS;
  S.next_spawn = now + 1500;
}

static void join(const char *token, u64 now) {
  char name[24];
  u64 look;
  profile_load(name, sizeof name, &look, &S.credits);
  if (!valid_name(name)) random_name(name, sizeof name);
  if (!valid_look(look)) look = random_look();
  profile_save(name, look, S.credits);
  SEnt *e = add_ent(name, look, false);
  if (!e) return;
  S.me = e->id;
  Writer w;
  w_begin(&w, S_WELCOME);
  w_var(&w, e->id); w_str(&w, name); w_str(&w, token[0] ? token : "offline"); w_var(&w, S.credits); w_var(&w, e->guest);
  send(&w);
  // Room snapshot, in the same format as Room::snapshot.
  static char rows[64 * 65 + 1];
  int n = 0;
  for (int y = 0; y < S.h; y++) {
    for (int x = 0; x < S.w; x++) rows[n++] = S.rows[y * S.w + x];
    if (y + 1 < S.h) rows[n++] = '\n';
  }
  rows[n] = 0;
  // The snapshot may exceed the normal message buffer.
  static u8 big[16384];
  static Writer snapshot;
  Writer *room = &snapshot;
  w_begin_into(room, S_ROOM, big, sizeof big);
  w_str(room, S.mine ? MY_ROOM : model_slug(S.model->key)); w_str(room, S.mine ? TR(S.model->name) : S.model->name); w_str(room, S.model->key);
  w_u8(room, S.w); w_u8(room, S.h); w_str(room, rows);
  w_u8(room, S.model->door_x); w_u8(room, S.model->door_y);
  // In the offline room the player is the owner, so build mode is available.
  w_var(room, S.mine ? e->guest : 0); w_str(room, S.mine ? name : "");
  int items = 0;
  for (int i = 0; i < SIM_ITEMS; i++) items += S.items[i].used;
  w_var(room, (u64)items);
  for (int i = 0; i < SIM_ITEMS; i++) if (S.items[i].used) w_item(room, &S.items[i]);
  w_var(room, (u64)count_ents());
  for (int i = 0; i < SIM_ENTS; i++) if (S.ents[i].used) w_ent(room, &S.ents[i]);
  send(room);
  online();
  if (S.mine) send_inventory();
  (void)now;
}

void sim_receive(const u8 *data, int len) {
  Reader r;
  r_init(&r, data, len);
  u64 now = now_ms();
  u8 kind = r_u8(&r);
  char text[128];
  if (kind == C_HELLO) {
    r_u16(&r);
    r_str(&r, text, sizeof text);
    if (!S.me) join(text, now);
    return;
  }
  SEnt *e = ent(S.me);
  if (!e) return;
  switch (kind) {
    case C_WALK: { int x = r_u8(&r), y = r_u8(&r); if (!r.err) { e->pending_item = 0; walk_to(e, x, y); } break; }
    case C_CHAT: r_str(&r, text, sizeof text); if (!r.err) { say(e, text); bots_answer(text, now); } break;
    case C_GESTURE: { int g = r_u8(&r); if (!r.err) gesture(e, g); break; }
    case C_SET_NAME:
      r_str(&r, text, sizeof text);
      if (r.err) break;
      if (!valid_name(text)) { notice("Names need 3-20 letters, numbers, _ or -."); break; }
      snprintf(e->name, sizeof e->name, "%s", text);
      { Writer w; w_begin(&w, S_ENTITY_NAME); w_var(&w, e->id); w_str(&w, e->name); send(&w); }
      profile_save(e->name, e->look, S.credits);
      break;
    case C_SET_LOOK: {
      u64 look = r_var(&r);
      if (r.err || !valid_look(look)) break;
      e->look = look;
      Writer w; w_begin(&w, S_ENTITY_LOOK); w_var(&w, e->id); w_var(&w, look); send(&w);
      profile_save(e->name, e->look, S.credits);
      break;
    }
    case C_USE: {
      SItem *it = item((u32)r_var(&r));
      const FurniDef *d = it ? def_get(it->def) : NULL;
      if (!d) break;
      if (d->flags & DEF_LAY) {
        int w, h; def_size(it->def, it->rot, &w, &h);
        e->plen = e->ppos = 0;
        for (int side = 0; side < (it->rot % 2 ? h : w); side++) {
          int x = it->x + (it->rot % 2 ? 0 : side);
          int y = it->y + (it->rot % 2 ? side : 0);
          if (occupied(x, y, e->id)) continue;
          walk_to(e, x, y);
          if (e->plen || (e->x == x && e->y == y)) break;
        }
        break;
      }
      if (d->drink) { request_drink(e, it->id, 0); break; }
      if(d->use_flags&USE_STATE)use_stateful(e,it);
      break;
    }
    case C_DRINK: { u32 id = (u32)r_var(&r); u8 drink = r_u8(&r); if (!r.err) request_drink(e, id, drink); break; }
    case C_PLACE: case C_MOVE: case C_ROTATE: case C_PICKUP:
      if (S.mine) my_room_msg(e, kind, &r);
      else notice(TR("Furnish your own room offline: open Rooms and choose My offline room."));
      break;
    case C_BADGE_STYLE: case C_TYPING: case C_ACTIVE: break;
    default:
      notice("Not available offline yet.");
      break;
  }
}

void sim_update(u64 now) {
  // After a long pause (system keyboard, HOME Menu) ticks do not pile up.
  if (now > S.next_tick + 2000) S.next_tick = now;
  while (now >= S.next_tick) {
    for (int i = 0; i < SIM_ENTS; i++) if (S.ents[i].used && S.ents[i].bot) think(&S.ents[i], S.next_tick);
    tick(S.next_tick);
    S.next_tick += TICK_MS;
  }
  int bots = 0;
  for (int i = 0; i < SIM_ENTS; i++) bots += S.ents[i].used && S.ents[i].bot;
  if (S.me && bots < BOT_COUNT && now >= S.next_spawn && !occupied(S.model->door_x, S.model->door_y, 0)) {
    char name[24];
    random_name(name, sizeof name);
    SEnt *b = add_ent(name, random_look(), true);
    if (b) b->next_think = now + (u64)rnd_range(2000, 5000);
    S.next_spawn = now + (u64)rnd_range(1500, 6000);
  }
}
