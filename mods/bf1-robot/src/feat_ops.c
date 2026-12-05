// Feature: Operations / Breakthrough attacker spawn scoring & corridor repush (v3.5)
#include "proxy_internal.h"

static bool repair_breakthrough(void) {
  return spot_int(repair_mod + MOD_GAME_MODE) == 2;
}

static float ops_point_score(const OpsPoint *p) {
  return 1.5f * p->front_distance + fminf(0.6f * (float)p->nearby, 24.0f) +
         fminf(3.0f * (float)p->pending, 30.0f);
}

int repair_spawn(const OpsPoint *points, const Addr *entities, unsigned n, int selected) {
  if (selected < 0 || (unsigned)selected >= n || n > 128 || points[selected].team != 1 ||
      !repair_breakthrough()) return selected;
  const OpsPoint *base = points + selected;
  int best = selected;
  float best_score = ops_point_score(base);
  for (unsigned i = 0; i < n; ++i) {
    const OpsPoint *p = points + i;
    if (!entities[i] || !p->valid || p->team != base->team || p->non_base != base->non_base ||
        (p->non_base && p->recent != base->recent) ||
        !(p->front_distance >= 0 && p->front_distance + 5.0f < base->front_distance)) continue;
    float score = ops_point_score(p);
    if (score < best_score) { best = (int)i; best_score = score; }
  }
  if (best != selected) repair_metric(R2_SPAWN);
  return best;
}

void repair_repush(unsigned bot, unsigned native_try, const SpotVec *pos, unsigned kind) {
  static struct { Addr world, soldier; SpotVec pos; ULONGLONG hit, retry; } stuck[256];
  if (bot < 256 && kind == 2 && native_try && repair_breakthrough()) {
    Addr world = spot_ptr(repair_mod + MOD_WORLD);
    Addr player = spot_ptr(repair_mod + MOD_ROSTER_PTRS + 8 * bot);
    Addr soldier = player ? spot_ptr(player + 0x1d18) : 0;
    ULONGLONG now = proxy_now_ms();
    if (world && soldier) {
      if (stuck[bot].world == world && stuck[bot].soldier == soldier &&
          now >= stuck[bot].retry && now - stuck[bot].hit < 12000 &&
          distance_xz2(*pos, stuck[bot].pos) < 9.0f &&
          spot_int(repair_mod + 0x6267c0 + 0x38 * bot + 8) < 48) {
        native_try = 0; /* native path releases the corridor binding */
        stuck[bot].retry = now + 12000;
        repair_metric(R2_REPUSH);
      }
      stuck[bot].world = world;
      stuck[bot].soldier = soldier;
      stuck[bot].hit = now;
      stuck[bot].pos = *pos;
    }
  }
  ((void (*)(unsigned, unsigned))(repair_mod + 0x110c20))(bot, native_try);
}
