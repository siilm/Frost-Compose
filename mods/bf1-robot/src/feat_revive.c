// Features: G2-2 Two-stage medic revive (assess/cancel vs committed lock) & G3-3 Squad medic priority
#include "proxy_internal.h"

typedef uint8_t (*OrigSupportFn)(Addr player, uint32_t bot, const float *my_pos, float dt,
                                 uint8_t has_enemy, void *cmd, uint8_t has_nav, float nav_yaw);
typedef uint8_t (*OrigSoldierPosFn)(Addr soldier, float *out_xyz);
typedef uint8_t (*OrigReachableFn)(uint32_t bot, const float *xyz);

static ReviveBotState g_revive_state[256];

static const RevivePolicy g_revive_policy = {
  .commit_dist_m = 4.0f,
  .threat_dist_m = 18.0f,
  .under_fire_ticks = 120u /* 2.0s @ 60Hz */
};

static bool read_soldier_hp(Addr soldier, float *out_hp) {
  if (!soldier) return false;
  Addr hp_comp = spot_ptr(soldier + 0x210);
  if (!hp_comp) return false;
  Addr game = spot_ptr(director_mod + MOD_GAME_BASE);
  if (!game || spot_ptr(hp_comp) != game + SOLDIER_HP_VT) return false;
  float hp = 0.0f;
  if (!spot_read(hp_comp + 0x20, &hp, sizeof(hp))) return false;
  *out_hp = hp;
  return true;
}

uint32_t director_read_squad_id(Addr player, uint32_t bot_idx) {
  if (player && director_mod) {
    Addr game = spot_ptr(director_mod + MOD_GAME_BASE);
    if (game) {
      uint32_t off = spot_int(game + GAME_SQUAD_OFF_PTR);
      if (off != UINT32_MAX && off - 0x1de0u < 0x2220u) {
        uint32_t sq = spot_int(player + (Addr)off + 0x34u);
        if (sq != UINT32_MAX && sq > 0u && sq < 64u) return sq;
      }
    }
  }
  /* Deterministic 5-man logical squad fallback if native squadId is 0/unassigned. */
  return (bot_idx / 5u) + 1u;
}

ReviveAction revive_evaluate_step(ReviveBotState *st, Addr soldier, Addr target_soldier,
                                  uint64_t tick, float hp, bool has_los_enemy, float enemy_dist,
                                  float corpse_dist, uint32_t native_stage,
                                  const RevivePolicy *pol) {
  if (!st || !pol) return REVIVE_ACT_PASS;

  if (st->soldier != soldier || st->target_soldier != target_soldier) {
    st->soldier = soldier;
    st->target_soldier = target_soldier;
    st->last_hp = hp;
    st->last_dmg_tick = 0;
    st->stage = REVIVE_STAGE_ASSESSING;
  } else if (hp + 0.5f < st->last_hp) {
    st->last_dmg_tick = tick;
    st->last_hp = hp;
  } else if (hp > st->last_hp) {
    st->last_hp = hp;
  }

  /* Once committed (stage 2), never abort on fire/enemy threats. */
  if (st->stage == REVIVE_STAGE_COMMITTED) {
    return REVIVE_ACT_LOCK_COMMITTED;
  }

  /* Transition to Stage 2 (committed) upon entering commit radius or equipping syringe. */
  if (native_stage >= 1u || corpse_dist <= pol->commit_dist_m) {
    st->stage = REVIVE_STAGE_COMMITTED;
    return REVIVE_ACT_LOCK_COMMITTED;
  }

  /* Stage 1 (assessing): cancel if taking fire recently or enemy within close threat range. */
  bool under_fire = (st->last_dmg_tick != 0) && (tick >= st->last_dmg_tick) &&
                    (tick - st->last_dmg_tick <= pol->under_fire_ticks);
  bool close_threat = has_los_enemy && isfinite(enemy_dist) && (enemy_dist < pol->threat_dist_m);
  if (under_fire || close_threat) {
    st->stage = REVIVE_STAGE_NONE;
    return REVIVE_ACT_CANCEL_THREAT;
  }

  return REVIVE_ACT_PASS;
}

/* G3-3: Post-pass right after native 0xF3D10 revive planning.
   If a medic is currently assigned a non-squad corpse in stage 0 (not yet committed)
   and a reachable downed squadmate exists within 32m, retarget the medic to their squadmate. */
void director_revive_post_plan(void) {
  if (!director_mod || !g_tweaks.enable_squad_revive_priority) return;

  uint32_t roster_n = spot_int(director_mod + MOD_ROSTER_COUNT);
  uint32_t downed_n = spot_int(director_mod + MOD_DOWNED_COUNT);
  if (roster_n == UINT32_MAX || roster_n > 256u || downed_n == UINT32_MAX || downed_n == 0u) return;
  if (downed_n > 256u) downed_n = 256u;

  uint64_t tick = 0;
  if (!spot_read(director_mod + MOD_TICK, &tick, sizeof(tick))) return;

  OrigSoldierPosFn get_pos = (OrigSoldierPosFn)(director_mod + MOD_FN_SOLDIER_POS);
  OrigReachableFn is_reachable = (OrigReachableFn)(director_mod + MOD_FN_REACHABLE);

  for (uint32_t bot = 0; bot < roster_n; ++bot) {
    BYTE *sup = (BYTE *)(director_mod + MOD_SUPPORT_TABLE + (Addr)bot * 0x478u);
    uint32_t kind = *(uint32_t *)(sup + 0x18);
    uint32_t stage = *(uint32_t *)(sup + 0x20);
    if (kind != 1u || stage != 0u) continue;
    /* Respect Stage 2 committed lock: never retarget once committed. */
    if (g_revive_state[bot].stage == REVIVE_STAGE_COMMITTED) continue;

    Addr medic_player = spot_ptr(director_mod + MOD_ROSTER_PTRS + (Addr)bot * 8u);
    if (!medic_player) continue;
    Addr medic_soldier = *(Addr *)(sup + 0x00);
    Addr cur_target_player = *(Addr *)(sup + 0x08);
    if (!medic_soldier || !cur_target_player) continue;

    uint32_t medic_team = spot_int(medic_player + 0x1c34);
    uint32_t medic_sq = director_read_squad_id(medic_player, bot);
    if (medic_sq == 0u) continue;

    /* Already reviving a squadmate -> nothing to override. */
    if (director_read_squad_id(cur_target_player, bot) == medic_sq &&
        cur_target_player != medic_player) {
      /* Verify native squadId match (avoid false positive from fallback index). */
      Addr game = spot_ptr(director_mod + MOD_GAME_BASE);
      uint32_t off = game ? spot_int(game + GAME_SQUAD_OFF_PTR) : UINT32_MAX;
      if (off != UINT32_MAX && off - 0x1de0u < 0x2220u &&
          spot_int(cur_target_player + (Addr)off + 0x34u) == medic_sq) {
        continue;
      }
    }

    SpotVec medic_pos = {0, 0, 0};
    if (!get_pos(medic_soldier, &medic_pos.x)) continue;

    /* Find closest unclaimed downed squadmate within 32m. */
    int best_idx = -1;
    float best_d2 = 32.0f * 32.0f;
    for (uint32_t d = 0; d < downed_n; ++d) {
      const BYTE *row = (const BYTE *)(director_mod + MOD_DOWNED_TABLE + (Addr)d * 0x30u);
      Addr dp = *(const Addr *)(row + 0x00);
      Addr ds = *(const Addr *)(row + 0x08);
      if (!dp || !ds || dp == medic_player || dp == cur_target_player) continue;
      if (*(const uint32_t *)(row + 0x20) != medic_team) continue;
      if (*(const float *)(row + 0x1c) > 0.0f) continue;
      uint64_t down_tick = *(const uint64_t *)(row + 0x28);
      if (!down_tick || tick < down_tick + 3u || (tick - down_tick) >= 0x2d0u) continue;

      /* Check native squad match strictly. */
      Addr game = spot_ptr(director_mod + MOD_GAME_BASE);
      uint32_t off = game ? spot_int(game + GAME_SQUAD_OFF_PTR) : UINT32_MAX;
      if (off == UINT32_MAX || off - 0x1de0u >= 0x2220u) break;
      uint32_t dsq = spot_int(dp + (Addr)off + 0x34u);
      if (dsq == 0u || dsq != medic_sq) continue;

      SpotVec dpos = {
        *(const float *)(row + 0x10),
        *(const float *)(row + 0x14),
        *(const float *)(row + 0x18)
      };
      if (fabsf(dpos.y - medic_pos.y) > 5.0f) continue;
      float d2 = distance_xz2(dpos, medic_pos);
      if (d2 >= best_d2) continue;

      /* Ensure no other medic is already reviving this squadmate. */
      bool claimed = false;
      for (uint32_t o = 0; o < roster_n; ++o) {
        if (o == bot) continue;
        const BYTE *osup = (const BYTE *)(director_mod + MOD_SUPPORT_TABLE + (Addr)o * 0x478u);
        if (*(const uint32_t *)(osup + 0x18) == 1u &&
            *(const uint32_t *)(osup + 0x20) < 3u &&
            *(const Addr *)(osup + 0x10) == ds) {
          claimed = true;
          break;
        }
      }
      if (claimed) continue;

      if (!is_reachable(bot, &dpos.x)) continue;
      best_d2 = d2;
      best_idx = (int)d;
    }

    if (best_idx >= 0) {
      const BYTE *row = (const BYTE *)(director_mod + MOD_DOWNED_TABLE + (Addr)best_idx * 0x30u);
      *(Addr *)(sup + 0x08) = *(const Addr *)(row + 0x00);
      *(Addr *)(sup + 0x10) = *(const Addr *)(row + 0x08);
      memcpy(sup + 0xa0, row + 0x10, 12);
      memcpy(sup + 0xac, row + 0x10, 12);
      *(float *)(sup + 0xb8) = *(const float *)(row + 0x1c);
      g_revive_state[bot].target_soldier = *(const Addr *)(row + 0x08);
      g_revive_state[bot].stage = REVIVE_STAGE_ASSESSING;
      director_metric(DIR_STAT_SQUAD_REVIVE_PREF);
    }
  }
}

uint8_t director_hook_support_update(Addr player, uint32_t bot, const float *my_pos, float dt,
                                     uint8_t has_enemy, void *cmd, uint8_t has_nav,
                                     float nav_yaw) {
  OrigSupportFn orig = (OrigSupportFn)(director_mod + MOD_FN_SUPPORT_UPDATE);
  if (!director_mod || bot >= 256u || !player || !my_pos) {
    return orig(player, bot, my_pos, dt, has_enemy, cmd, has_nav, nav_yaw);
  }

  /* G2-1 (Batch 3): If this bot is responding to a player !medic/!ammo call, boost drop cooldown near player. */
  SpotVec mpos = { my_pos[0], my_pos[1], my_pos[2] };
  commands_boost_support_if_assigned(bot, mpos);

  if (!g_tweaks.enable_two_stage_revive && !g_tweaks.enable_contextual_throwables) {
    return orig(player, bot, my_pos, dt, has_enemy, cmd, has_nav, nav_yaw);
  }

  BYTE *sup = (BYTE *)(director_mod + MOD_SUPPORT_TABLE + (Addr)bot * 0x478u);
  uint32_t kind = *(uint32_t *)(sup + 0x18);
  uint32_t native_stage = *(uint32_t *)(sup + 0x20);
  if (kind != 1u || native_stage >= 3u) {
    g_revive_state[bot].stage = REVIVE_STAGE_NONE;
    g_revive_state[bot].target_soldier = 0;
    return orig(player, bot, my_pos, dt, has_enemy, cmd, has_nav, nav_yaw);
  }

  Addr medic_soldier = spot_ptr(player + 0x1d18);
  Addr target_soldier = *(Addr *)(sup + 0x10);
  SpotVec cpos = { *(float *)(sup + 0xa0), *(float *)(sup + 0xa4), *(float *)(sup + 0xa8) };

  if (g_tweaks.enable_two_stage_revive) {
    float hp = 100.0f;
    read_soldier_hp(medic_soldier, &hp);

    uint64_t tick = 0;
    spot_read(director_mod + MOD_TICK, &tick, sizeof(tick));

    float corpse_dist = sqrtf(distance_xz2(mpos, cpos));

    float enemy_dist = 999.0f;
    if (has_enemy) {
      Addr enemy_soldier = spot_ptr(director_mod + MOD_COMBAT + (Addr)bot * 0x1f8u + 0x08u);
      SpotVec epos = {0, 0, 0};
      OrigSoldierPosFn get_pos = (OrigSoldierPosFn)(director_mod + MOD_FN_SOLDIER_POS);
      if (enemy_soldier && get_pos(enemy_soldier, &epos.x)) {
        enemy_dist = sqrtf(distance_xz2(mpos, epos));
      }
    }

    ReviveAction act = revive_evaluate_step(&g_revive_state[bot], medic_soldier, target_soldier,
                                            tick, hp, has_enemy != 0, enemy_dist, corpse_dist,
                                            native_stage, &g_revive_policy);
    if (act == REVIVE_ACT_CANCEL_THREAT) {
      /* Stage 1 cancel: abort approach cleanly, blacklist body briefly (2s), let combat take over. */
      static const char kReason[] = "director_under_fire";
      *(const char **)(sup + 0x428) = kReason;
      *(uint32_t *)(sup + 0x20) = 3u;
      *(uint8_t *)(sup + 0x401) = 0u;
      if (target_soldier) {
        uint32_t slot = (*(uint32_t *)(sup + 0x470)) & 3u;
        *(uint32_t *)(sup + 0x470) = *(uint32_t *)(sup + 0x470) + 1u;
        *(Addr *)(sup + 0x430 + (Addr)slot * 8u) = target_soldier;
        *(uint64_t *)(sup + 0x450 + (Addr)slot * 8u) = tick + 120u;
      }
      director_metric(DIR_STAT_REVIVE_CANCEL_FIRE);
      return 0;
    }

    if (act == REVIVE_ACT_LOCK_COMMITTED) {
      /* Stage 2 committed: prevent native close_enemy_defense from interrupting the revive. */
      *(uint64_t *)(sup + 0x410) = 0u;
      director_metric(DIR_STAT_REVIVE_COMMIT_LOCK);
      return orig(player, bot, my_pos, dt, 0u, cmd, has_nav, nav_yaw);
    }
  }

  /* G1-1 (Batch 2): While approaching a downed teammate in Stage 1, pop smoke if medic carries it. */
  if (native_stage == 0u &&
      director_grenade_try_revive_smoke(player, bot, my_pos, cpos, target_soldier,
                                        (BotInputCmd *)cmd)) {
    return 1;
  }

  return orig(player, bot, my_pos, dt, has_enemy, cmd, has_nav, nav_yaw);
}
