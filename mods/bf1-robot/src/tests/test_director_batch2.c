// Synthetic unit tests for Batch 2 features:
//   G1-1..G1-3 contextual throwables, G3-1 delayed squad event queue, G3-2 leader death investigation
#include "proxy_internal.h"
#include <assert.h>

static void test_contextual_grenade_planner(void) {
  /* G1-1: Medic approaching downed teammate with Smoke (type=5) at 12m -> REVIVE_SMOKE. */
  assert(grenade_plan_context(5u, true, 12.0f, false, false, 0.0f, false, 0.0f, 0, true, false)
         == GREN_CTX_REVIVE_SMOKE);
  /* Medic carrying Frag (type=0) while reviving must NOT throw frag on corpse! */
  assert(grenade_plan_context(0u, true, 12.0f, false, false, 0.0f, false, 0.0f, 0, false, false)
         == GREN_CTX_NONE);
  /* Too close (<4m) or too far (>22m) -> no revive smoke. */
  assert(grenade_plan_context(5u, true, 3.0f, false, false, 0.0f, false, 0.0f, 0, false, false)
         == GREN_CTX_NONE);

  /* G1-3: Enemy ducked behind cover 60 ticks (1s) ago at 18m -> ENEMY_COVER with Frag/Gas/Incendiary. */
  assert(grenade_plan_context(0u, false, 0.0f, false, false, 0.0f, true, 18.0f, 60u, false, false)
         == GREN_CTX_ENEMY_COVER);
  assert(grenade_plan_context(4u, false, 0.0f, false, false, 0.0f, true, 18.0f, 60u, false, false)
         == GREN_CTX_ENEMY_COVER);
  /* Friendly near cover target -> suppress lethal cover throw! */
  assert(grenade_plan_context(0u, false, 0.0f, false, false, 0.0f, true, 18.0f, 60u, true, false)
         == GREN_CTX_NONE);
  /* Stale cover (>240 ticks = 4s) -> no throw. */
  assert(grenade_plan_context(0u, false, 0.0f, false, false, 0.0f, true, 18.0f, 300u, false, false)
         == GREN_CTX_NONE);

  /* G1-2: Objective approach with Smoke (allowed even with friendlies) vs Frag (needs clear). */
  assert(grenade_plan_context(5u, false, 0.0f, true, true, 24.0f, false, 0.0f, 0, true, false)
         == GREN_CTX_OBJECTIVE_APPROACH);
  assert(grenade_plan_context(0u, false, 0.0f, true, true, 24.0f, false, 0.0f, 0, false, false)
         == GREN_CTX_OBJECTIVE_APPROACH);
  assert(grenade_plan_context(0u, false, 0.0f, true, true, 24.0f, false, 0.0f, 0, true, false)
         == GREN_CTX_NONE);
  /* Friendly-owned non-contested objective -> no throw. */
  assert(grenade_plan_context(5u, false, 0.0f, true, false, 24.0f, false, 0.0f, 0, false, false)
         == GREN_CTX_NONE);

  /* Throw point geometry: smoke lands between bot and anchor (65% for obj, 80% for revive). */
  SpotVec me = { 0.0f, 0.0f, 0.0f }, obj = { 20.0f, 0.0f, 0.0f };
  SpotVec pt_smoke = grenade_compute_throw_point(GREN_CTX_OBJECTIVE_APPROACH, 5u, me, obj, 1);
  assert(pt_smoke.x > 12.5f && pt_smoke.x < 13.5f);
  SpotVec pt_rev = grenade_compute_throw_point(GREN_CTX_REVIVE_SMOKE, 5u, me, obj, 1);
  assert(pt_rev.x > 15.5f && pt_rev.x < 16.5f);

  printf("  [PASS] test_contextual_grenade_planner\n");
}

static void test_squad_delayed_queue_and_investigate(void) {
  /* Verify all delays strictly respect <= 15s cap and shorter help/supply delay. */
  for (uint32_t seed = 0; seed < 50; ++seed) {
    uint32_t d_kill = squad_event_delay_ms(SQ_EVT_MATE_KILLED, (float)(seed * 2), 15000u, seed);
    assert(d_kill >= 2500u && d_kill <= 15000u);
    uint32_t d_help = squad_event_delay_ms(SQ_EVT_HELP_SUPPLY, 30.0f, 15000u, seed);
    assert(d_help >= 1500u && d_help <= 4500u);
    uint32_t d_clamp = squad_event_delay_ms(SQ_EVT_MATE_KILLED, 100.0f, 99999u, seed);
    assert(d_clamp <= 15000u);
  }

  /* Push delayed events, verify non-instant delivery and exact maturity ordering. */
  SquadEventQueue q;
  memset(&q, 0, sizeof(q));
  SquadEvent e1 = { SQ_EVT_MATE_KILLED, 1, 2, 10, {50, 0, 50}, 1000, 9000 };
  SquadEvent e2 = { SQ_EVT_HELP_SUPPLY, 1, 2, 11, {60, 0, 60}, 1000, 3500 };
  assert(squad_queue_push(&q, &e1));
  assert(squad_queue_push(&q, &e2));

  SquadEvent out[4];
  /* At t=3000: neither delivered yet (no instant squad ESP!). */
  assert(squad_queue_pop_ready(&q, 3000, out, 4) == 0);
  /* At t=4000: help event delivered, kill event still pending. */
  assert(squad_queue_pop_ready(&q, 4000, out, 4) == 1);
  assert(out[0].kind == SQ_EVT_HELP_SUPPLY && q.count == 1);
  /* At t=9500: kill event delivered, queue empty. */
  assert(squad_queue_pop_ready(&q, 9500, out, 4) == 1);
  assert(out[0].kind == SQ_EVT_MATE_KILLED && q.count == 0);

  /* Ring overflow resilience: pushing 140 events keeps newest 128 without crashing. */
  for (unsigned i = 0; i < 140; ++i) {
    SquadEvent ev = { SQ_EVT_ORDER, 1, 1, (uint16_t)i, {0, 0, 0}, i * 10ULL, i * 10ULL + 1000ULL };
    assert(squad_queue_push(&q, &ev));
  }
  assert(q.count == SQUAD_EVENT_QUEUE_CAP);

  /* G3-2 leader investigation eligibility: must be alive, on-foot, idle, not reviving, 8..85m. */
  assert(squad_leader_can_investigate(true, false, false, false, 35.0f));
  assert(!squad_leader_can_investigate(false, false, false, false, 35.0f)); /* dead */
  assert(!squad_leader_can_investigate(true, true, false, false, 35.0f));   /* in vehicle */
  assert(!squad_leader_can_investigate(true, false, true, false, 35.0f));   /* in combat */
  assert(!squad_leader_can_investigate(true, false, false, true, 35.0f));   /* reviving */
  assert(!squad_leader_can_investigate(true, false, false, false, 4.0f));   /* already there */
  assert(!squad_leader_can_investigate(true, false, false, false, 120.0f)); /* too far */

  printf("  [PASS] test_squad_delayed_queue_and_investigate\n");
}

int main(void) {
  test_contextual_grenade_planner();
  test_squad_delayed_queue_and_investigate();
  printf("test_director_batch2: ALL PASSED\n");
  return 0;
}
