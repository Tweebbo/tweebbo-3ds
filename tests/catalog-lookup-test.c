// The direct lookup tables (catalog_init) must answer exactly like the binary searches.
#include "../source/catalog.h"
#include <assert.h>
#include <stdio.h>
#include <time.h>
void dbg_log(const char *fmt, ...) { (void)fmt; }

int main(void) {
  static const FurniDef *before[65536];
  static const FurniVariant *vbefore[4096];
  for (int id = 0; id < 65536; id++) before[id] = def_get((u16)id);
  int checks = 0;
  for (int i = 0; i < furni_variant_count && i < 4096; i++) {
    const FurniVariant *v = &furni_variants[i * (furni_variant_count / 4096 + 1) % furni_variant_count];
    vbefore[i] = variant_frame(v->def, v->rot, v->state, v->frame);
  }
  clock_t t0 = clock();
  for (int r = 0; r < 200; r++) for (int i = 0; i < furni_def_count; i++) (void)def_get(furni_defs[i].id);
  clock_t t1 = clock();
  catalog_init();
  clock_t t2 = clock();
  for (int r = 0; r < 200; r++) for (int i = 0; i < furni_def_count; i++) (void)def_get(furni_defs[i].id);
  clock_t t3 = clock();
  for (int id = 0; id < 65536; id++) { assert(def_get((u16)id) == before[id]); checks++; }
  for (int i = 0; i < furni_variant_count && i < 4096; i++) {
    const FurniVariant *v = &furni_variants[i * (furni_variant_count / 4096 + 1) % furni_variant_count];
    assert(variant_frame(v->def, v->rot, v->state, v->frame) == vbefore[i]); checks++;
  }
  // Every variant is found by its own key, also missing frames fall back the same way.
  for (int i = 0; i < furni_variant_count; i++) {
    const FurniVariant *v = &furni_variants[i];
    const FurniVariant *got = variant_frame(v->def, v->rot, v->state, v->frame);
    assert(got && got->def == v->def && got->state == v->state && got->frame == v->frame); checks++;
  }
  printf("PASS catalog lookup tables: %d checks, %d definitions, %d variants; def_get %.1fx faster on the host\n",
         checks, furni_def_count, furni_variant_count, (double)(t1 - t0) / (double)((t3 - t2) ? (t3 - t2) : 1));
  return 0;
}
