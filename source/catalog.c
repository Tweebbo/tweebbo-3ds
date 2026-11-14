#include <stdlib.h>
#include <string.h>
#include "catalog.h"

/* Direct lookup tables, built once by catalog_init() before the other threads start.
 * Every furniture part drawn in a frame used to repeat several binary searches over the
 * definitions and the variants (64-bit keys); a 512-item room spent ~10 ms of an Old 3DS
 * frame on them. Without the tables (tests, or a failed allocation) the searches below run. */
static u16 *def_slot;            /* definition id -> index + 1, 0 when unknown */
static int *variant_lo, *variant_hi; /* variants of each definition, by definition index */

void catalog_init(void) {
  if (def_slot || furni_def_count <= 0 || furni_def_count >= 65535) return;
  u16 *slot = calloc(65536, sizeof *slot);
  int *lo = malloc((size_t)furni_def_count * sizeof *lo), *hi = malloc((size_t)furni_def_count * sizeof *hi);
  bool ok = slot && lo && hi;
  for (int i = 0; ok && i < furni_def_count; i++) {
    if (slot[furni_defs[i].id] || (i && furni_defs[i - 1].id >= furni_defs[i].id)) ok = false;
    else slot[furni_defs[i].id] = (u16)(i + 1);
    if (ok) { lo[i] = 0; hi[i] = -1; }
  }
  for (int j = 0; ok && j < furni_variant_count; j++) {
    int s = slot[furni_variants[j].def];
    if (!s) continue;
    s--;
    if (hi[s] < lo[s]) { lo[s] = hi[s] = j; continue; }
    if (hi[s] != j - 1) ok = false; /* variants of one definition must be contiguous */
    else hi[s] = j;
  }
  if (!ok) { free(slot); free(lo); free(hi); return; }
  variant_lo = lo; variant_hi = hi;
  def_slot = slot;
}

const FurniDef *def_get(u16 id) {
  if (def_slot) { u16 s = def_slot[id]; return s ? &furni_defs[s - 1] : NULL; }
  int lo = 0, hi = furni_def_count - 1;
  while (lo <= hi) {
    int mid = (lo + hi) / 2;
    if (furni_defs[mid].id == id) return &furni_defs[mid];
    if (furni_defs[mid].id < id) lo = mid + 1; else hi = mid - 1;
  }
  return NULL;
}

bool floor_switch(u16 def) {
  for (int i = 0; i < floor_switch_count; i++) if (floor_switches[i] == def) return true;
  return false;
}

u8 def_rotation(u16 id, u8 rot) {
  const FurniDef *d = def_get(id);
  rot &= 3;
  if (!d || !d->rotations || (d->rotations >> rot & 1)) return rot;
  for (int r = rot; r < 4; r++) if (d->rotations >> r & 1) return (u8)r;
  for (int r = 0; r < 4; r++) if (d->rotations >> r & 1) return (u8)r;
  return rot;
}

void def_size(u16 id, u8 rot, int *w, int *h) {
  const FurniDef *d = def_get(id);
  if (!d) { *w = *h = 1; return; }
  if (def_rotation(id, rot) % 2) { *w = d->h; *h = d->w; } else { *w = d->w; *h = d->h; }
}

static const FurniVariant *find(u16 def, u8 rot, u8 state, u16 frame) {
  u16 s = def_slot ? def_slot[def] : 0;
  if (s) {
    /* Only this definition's variants, with a 32-bit key. */
    int lo = variant_lo[s - 1], hi = variant_hi[s - 1];
    u32 key = (u32)rot << 24 | (u32)state << 16 | frame;
    while (lo <= hi) {
      int mid = (lo + hi) / 2;
      const FurniVariant *v = &furni_variants[mid];
      u32 k = (u32)v->rot << 24 | (u32)v->state << 16 | v->frame;
      if (k == key) return v;
      if (k < key) lo = mid + 1; else hi = mid - 1;
    }
    return NULL;
  }
  int lo = 0, hi = furni_variant_count - 1;
  u64 key = (u64)def << 32 | (u64)rot << 24 | (u64)state << 16 | frame;
  while (lo <= hi) {
    int mid = (lo + hi) / 2;
    const FurniVariant *v = &furni_variants[mid];
    u64 k = (u64)v->def << 32 | (u64)v->rot << 24 | (u64)v->state << 16 | v->frame;
    if (k == key) return v;
    if (k < key) lo = mid + 1; else hi = mid - 1;
  }
  return NULL;
}

const FurniVariant *variant_get(u16 def, u8 rot, u8 state) { return variant_frame(def, rot, state, 0); }

const FurniVariant *variant_frame(u16 def, u8 rot, u8 state, u16 frame) {
  // Only the graphic rotations that exist are exported (normalizeRotation on the web).
  rot = def_rotation(def, rot);
  const FurniVariant *v = find(def, rot, state, frame);
  if (!v) v = find(def, rot, state, 0);
  if (!v) v = find(def, rot, 0, 0);
  if (!v) {
    // One line per item at most: this runs every frame.
    static u16 logged[32];
    static int n;
    bool seen = false;
    for (int i = 0; i < n; i++) seen |= logged[i] == def;
    if (!seen && n < 32) { logged[n++] = def; dbg_log("no graphics for furniture %u rot %u state %u", def, rot, state); }
  }
  return v;
}

bool furni_wall_range(u16 def, int *min, int *max) {
  const FurniDef *d = def_get(def);
  if (!d || !d->wall_max) return false;
  *min = d->wall_min;
  *max = d->wall_max;
  return true;
}

u16 furni_frame(u16 def, u8 state, u64 time) {
  const FurniDef *d = def_get(def);
  if (!d) return 0;
  if(d->kind==KIND_DICE && d->use_random)return state==d->use_random?(time/100)%d->use_random:0;
  // Same as furniFrame() in furni.ts.
  if (state > 0 && (d->flags & DEF_HOLO)) return (u8)((time / 100) % 32);
  if (state == 2 && (d->flags & DEF_TELEPORTER)) return (u8)((time / 100) % 2);
  if (def == 8 && state == 1) return (u8)((time / 160) % 8);
  // E-Dice Class: a rolling die flashes between its face and frame 7 (client/src/furni.ts).
  if ((def == 7 || d->kind == KIND_DICE) && state == 7) return (u8)((time / 90) % 2);
  int lo = 0, hi = furni_animation_count - 1;
  while (lo <= hi) {
    int mid = (lo + hi) / 2;
    const FurniAnimation *a = &furni_animations[mid];
    if (a->def == def && a->state == state) {
      u64 step=time/a->tick;
      return a->frames[d && d->use_ticks?(step<a->period?step:(u64)(a->period-1)):step%a->period];
    }
    if (a->def < def || (a->def == def && a->state < state)) lo = mid + 1; else hi = mid - 1;
  }
  return 0;
}
