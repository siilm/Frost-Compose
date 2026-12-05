// Features: G5-1 Defender advantage & conservative attackers, G5-2 Timed charge waves,
//           plus Batch 1 CallHook coordinator & telemetry
#include "proxy_internal.h"

typedef void (*OrigRevivePlanFn)(Addr arg1);
typedef uint8_t (*OrigFootPointFn)(uint32_t bot, float *out_xyz, uint32_t *out_serial);
typedef uint8_t (*OrigReachableFn)(uint32_t bot, const float *xyz);
typedef void (*OrigBipodFn)(uint32_t bot, Addr soldier, const float *pos, uint8_t flag,
                            BotInputCmd *cmd);
typedef float *(*OrigAimErrorFn)(float *out, void *state, uint64_t seed, Addr enemy_player,
                                 Addr enemy_soldier, uint8_t visible, float dist, float dt,
                                 uint8_t has_nav, uint8_t covered, float err_scale,
                                 uint8_t reset_flag);

Addr director_mod = 0;
static volatile LONG g_dir_stats[DIR_STAT_COUNT];
static DirectorState g_director;
static uint8_t g_prev_alive[256];
static uint32_t g_wave_serial = 1;

void director_metric(unsigned field) {
  if (field < DIR_STAT_COUNT) InterlockedIncrement(g_dir_stats + field);
}

void director_summary(void) {
  LONG c[DIR_STAT_COUNT];
  for (unsigned i = 0; i < DIR_STAT_COUNT; ++i) c[i] = InterlockedExchange(g_dir_stats + i, 0);
  plog("director_stats kit_rebal=%ld rev_cancel=%ld rev_lock=%ld sq_rev=%ld "
       "arm_frag_sup=%ld arm_at_ok=%ld rev_smoke=%ld obj_gren=%ld cov_gren=%ld "
       "sq_q=%ld sq_del=%ld sq_inv=%ld panic=%ld panic_shots=%ld pcmd_sup=%ld pcmd_tac=%ld "
       "waves=%ld cons_ticks=%ld surge_ticks=%ld wave_active=%u "
       "cbt_shots=%ld cbt_hits=%ld smokes=%ld smk_hold=%ld smk_pen=%ld shock_hold=%ld turn_clamp=%ld "
       "wep_filt=%ld wep_sw=%ld",
       c[DIR_STAT_KIT_REBALANCE], c[DIR_STAT_REVIVE_CANCEL_FIRE], c[DIR_STAT_REVIVE_COMMIT_LOCK],
       c[DIR_STAT_SQUAD_REVIVE_PREF], c[DIR_STAT_GREN_SUPPRESS_ARMOR_FRAG],
       c[DIR_STAT_GREN_AT_ALLOW], c[DIR_STAT_GREN_REVIVE_SMOKE], c[DIR_STAT_GREN_OBJ_THROW],
       c[DIR_STAT_GREN_COVER_THROW], c[DIR_STAT_SQ_EVT_QUEUED], c[DIR_STAT_SQ_EVT_DELIVERED],
       c[DIR_STAT_SQ_LEADER_INVESTIGATE], c[DIR_STAT_ROOKIE_PANIC_TRIGGERS],
       c[DIR_STAT_ROOKIE_PANIC_SHOTS], c[DIR_STAT_PLAYER_CMD_SUPPLY],
       c[DIR_STAT_PLAYER_CMD_TACTICAL], c[DIR_STAT_WAVE_TRIGGERS],
       c[DIR_STAT_CONSERVATIVE_TICKS], c[DIR_STAT_SURGE_TICKS], g_director.wave_active ? 1u : 0u,
       c[DIR_STAT_COMBAT_SHOTS], c[DIR_STAT_COMBAT_HITS], c[DIR_STAT_SMOKE_CLOUDS],
       c[DIR_STAT_SMOKE_HOLD_FIRE], c[DIR_STAT_SMOKE_PENALTY], c[DIR_STAT_SHOCK_HOLD],
       c[DIR_STAT_TURN_CLAMPED], c[DIR_STAT_WEP_FILTERED], c[DIR_STAT_WEP_SLOT_SWITCH]);
}

bool director_update_objectives(DirectorState *st, uint32_t generation, ULONGLONG now_ms,
                                const DirectorObjSample *samples, unsigned count,
                                unsigned wave_duration_s, unsigned wave_cooldown_s,
                                unsigned max_waves) {
  if (!st) return false;
  if (count > 64u) count = 64u;

  if (!st->initialized || st->generation != generation) {
    memset(st, 0, sizeof(*st));
    st->generation = generation;
    st->initialized = true;
    st->prev_count = count;
    if (samples && count) memcpy(st->prev, samples, count * sizeof(*samples));
    return false;
  }

  /* End active wave once timer expires and enter cooldown. */
  if (st->wave_active && now_ms >= st->wave_end_ms) {
    st->wave_active = false;
    st->cooldown_until_ms = now_ms + (ULONGLONG)wave_cooldown_s * 1000ULL;
  }

  /* Require a brief warm-up (3 samples) so initial map population does not false-trigger. */
  if (st->warmup_samples < 3u) {
    st->warmup_samples++;
    st->prev_count = count;
    if (samples && count) memcpy(st->prev, samples, count * sizeof(*samples));
    return false;
  }

  bool triggered = false;
  if (!st->wave_active && st->waves_triggered < max_waves && now_ms >= st->cooldown_until_ms &&
      samples && count > 0u && count == st->prev_count) {
    for (unsigned i = 0; i < count; ++i) {
      if (!samples[i].valid || !st->prev[i].valid) continue;
      bool owner_changed = (samples[i].owner != st->prev[i].owner);
      bool prog_shifted = (fabsf(samples[i].progress - st->prev[i].progress) >= 0.04f);
      if (owner_changed || prog_shifted) {
        st->wave_active = true;
        st->wave_pos = samples[i].pos;
        st->wave_end_ms = now_ms + (ULONGLONG)wave_duration_s * 1000ULL;
        st->waves_triggered++;
        triggered = true;
        break;
      }
    }
  }

  st->prev_count = count;
  if (samples && count) memcpy(st->prev, samples, count * sizeof(*samples));
  return triggered;
}

bool director_bot_in_wave(const DirectorState *st, SpotVec pos, float radius_m) {
  if (!st || !st->wave_active) return false;
  return distance_xz2(pos, st->wave_pos) <= radius_m * radius_m;
}

bool director_pos_in_wave(SpotVec pos) {
  return g_tweaks.enable_charge_waves && director_bot_in_wave(&g_director, pos, 95.0f);
}

void director_apply_input_pacing_ex(BotInputCmd *cmd, bool is_attacker, bool in_wave,
                                    bool recent_casualty, bool in_contact,
                                    bool defender_balance_enabled,
                                    unsigned attacker_aggression_pct) {
  if (!cmd) return;
  if (in_wave) {
    /* Charge wave: boost forward momentum & encourage sprint when pushing. */
    if (cmd->move_forward > 0.2f && !cmd->fire && !cmd->reload) {
      cmd->sprint = 1u;
    }
    return;
  }
  if (defender_balance_enabled && is_attacker) {
    if (attacker_aggression_pct <= 90u && (recent_casualty || in_contact)) {
      /* Conservative attacker engagement: scale forward speed smoothly by attacker_aggression_pct
         (50% -> 0.45x matching baseline, 10% -> 0.21x, 90% -> 0.69x). */
      float scale = 0.15f + 0.60f * ((float)attacker_aggression_pct / 100.0f);
      if (scale > 0.90f) scale = 0.90f;
      if (cmd->move_forward > 0.0f) {
        cmd->move_forward *= scale;
      }
      cmd->sprint = 0u;
    } else if (attacker_aggression_pct >= 115u && !cmd->fire && !cmd->reload && cmd->move_forward > 0.3f) {
      cmd->sprint = 1u;
    }
  }
}

void director_apply_input_pacing(BotInputCmd *cmd, bool is_attacker, bool in_wave,
                                 bool recent_casualty, bool in_contact,
                                 bool defender_balance_enabled) {
  director_apply_input_pacing_ex(cmd, is_attacker, in_wave, recent_casualty, in_contact,
                                 defender_balance_enabled, 50u);
}

float director_aim_error_scale(bool is_attacker, bool is_defender, bool in_wave,
                               bool defender_balance_enabled) {
  if (!defender_balance_enabled) return 1.0f;
  if (in_wave) return 0.94f;
  if (is_defender) return 0.88f;
  if (is_attacker) return 1.12f;
  return 1.0f;
}

static bool bot_is_attacker_role(uint32_t team) {
  uint32_t mode = spot_int(director_mod + MOD_GAME_MODE);
  if (mode == 2u) return team == 1u; /* Operations / Breakthrough: Team 1 attacks, Team 2 defends */
  return false;
}

static bool bot_is_defender_role(uint32_t team) {
  uint32_t mode = spot_int(director_mod + MOD_GAME_MODE);
  if (mode == 2u) return team == 2u;
  return false;
}

static void director_poll_world_tick(void) {
  static ULONGLONG last_poll_ms = 0;
  ULONGLONG now = proxy_now_ms();
  if (now - last_poll_ms < 500ULL) return;
  last_poll_ms = now;

  uint32_t gen = spot_int(director_mod + MOD_GENERATION);
  if (gen == UINT32_MAX) return;

  /* 1. Sample objective capture progress for G5-2 timed charge waves. */
  if (g_tweaks.enable_charge_waves) {
    uint32_t ngoals = spot_int(director_mod + MOD_GOALS_COUNT);
    if (ngoals != UINT32_MAX && ngoals <= 64u) {
      DirectorObjSample samples[64];
      memset(samples, 0, sizeof(samples));
      for (uint32_t i = 0; i < ngoals; ++i) {
        Addr row = director_mod + MOD_GOALS_TABLE + (Addr)i * 0x38u;
        uint8_t active = 0;
        spot_read(row + 0x34u, &active, 1);
        Addr ent = spot_ptr(row + 0x00u);
        if (!active || !ent) continue;
        uint8_t flags = 0;
        spot_read(ent + 0x2fcu, &flags, 1);
        if ((flags & 0x12u) != 0x12u) continue;
        samples[i].valid = 1u;
        samples[i].owner = (int32_t)spot_int(ent + 0x180u);
        spot_read(ent + 0x2ecu, &samples[i].progress, sizeof(float));
        spot_read(row + 0x08u, &samples[i].pos, sizeof(SpotVec));
      }
      if (director_update_objectives(&g_director, gen, now, samples, ngoals,
                                     g_tweaks.charge_wave_duration_s,
                                     g_tweaks.charge_wave_cooldown_s, 3u)) {
        g_wave_serial++;
        director_metric(DIR_STAT_WAVE_TRIGGERS);
        plog("director_charge_wave_begin wave=%u pos=%.1f,%.1f,%.1f dur=%us",
             g_director.waves_triggered, g_director.wave_pos.x, g_director.wave_pos.y,
             g_director.wave_pos.z, g_tweaks.charge_wave_duration_s);
      }
    }
  }

  /* 2. Track team casualties for G5-1 conservative attacker reaction. */
  if (g_tweaks.enable_defender_balance) {
    uint32_t roster_n = spot_int(director_mod + MOD_ROSTER_COUNT);
    Addr game = spot_ptr(director_mod + MOD_GAME_BASE);
    if (roster_n != UINT32_MAX && roster_n <= 256u && game) {
      for (uint32_t i = 0; i < roster_n; ++i) {
        Addr p = spot_ptr(director_mod + MOD_ROSTER_PTRS + (Addr)i * 8u);
        uint8_t alive = 0;
        uint32_t team = 0;
        if (p) {
          team = spot_int(p + 0x1c34u);
          Addr s = spot_ptr(p + 0x1d18u);
          Addr hp_c = s ? spot_ptr(s + 0x210u) : 0;
          float hp = 0.0f;
          if (hp_c && spot_ptr(hp_c) == game + SOLDIER_HP_VT &&
              spot_read(hp_c + 0x20u, &hp, sizeof(hp)) && hp > 0.0f) {
            alive = 1u;
          }
        }
        if (g_prev_alive[i] && !alive && (team == 1u || team == 2u)) {
          g_director.team_casualty_ms[team] = now;
        }
        g_prev_alive[i] = alive;
      }
    }
  }

  /* 3. Batch 2, 3 & 4: Squad delayed events, squad_vibe/panic, commands, and combat smoke/accuracy. */
  squad_poll_tick(gen, now);
  commands_poll_tick(gen, now);
  combat_poll_tick(gen, now);
}

/* Hook at 0x13109F (call 0xF3D10): per-tick Director poll + native revive planner + G3-3 post-pass */
static void director_hook_revive_plan(Addr arg1) {
  OrigRevivePlanFn orig = (OrigRevivePlanFn)(director_mod + MOD_FN_REVIVE_PLAN);
  combat_poll_fast_tick(proxy_now_ms());
  director_poll_world_tick();
  orig(arg1);
  director_revive_post_plan();
}

/* Hook at 0xE44C7 (call 0xD47B0): custom per-bot world-coordinate navigation override.
   Panicked rookies take priority over routine native goals so they immediately bolt away. */
static uint8_t director_hook_foot_point(uint32_t bot, float *out_xyz, uint32_t *out_serial) {
  OrigFootPointFn orig = (OrigFootPointFn)(director_mod + MOD_FN_FOOT_POINT);
  if (director_mod && bot < 256u && out_xyz && out_serial &&
      g_tweaks.enable_squad_vibe && squad_bot_is_panicking(bot, proxy_now_ms())) {
    Addr player = spot_ptr(director_mod + MOD_ROSTER_PTRS + (Addr)bot * 8u);
    Addr soldier = player ? spot_ptr(player + 0x1d18u) : 0;
    if (soldier && spot_ptr(player + 0x1d58u) == soldier) {
      typedef uint8_t (*OrigSoldierPosFn)(Addr, float *);
      SpotVec pos = {0, 0, 0};
      if (((OrigSoldierPosFn)(director_mod + MOD_FN_SOLDIER_POS))(soldier, &pos.x) &&
          squad_query_custom_nav(bot, pos, out_xyz, out_serial)) {
        return 1;
      }
    }
  }

  uint8_t native_ok = orig(bot, out_xyz, out_serial);
  if (native_ok) return native_ok;

  if (!director_mod || bot >= 256u || !out_xyz || !out_serial) {
    return 0;
  }

  Addr player = spot_ptr(director_mod + MOD_ROSTER_PTRS + (Addr)bot * 8u);
  Addr soldier = player ? spot_ptr(player + 0x1d18u) : 0;
  if (!soldier) return 0;

  /* Do not pull vehicle crew. */
  if (spot_ptr(player + 0x1d58u) != soldier) return 0;

  typedef uint8_t (*OrigSoldierPosFn)(Addr, float *);
  SpotVec pos = {0, 0, 0};
  if (!((OrigSoldierPosFn)(director_mod + MOD_FN_SOLDIER_POS))(soldier, &pos.x)) return 0;

  /* Priority 1 (Batch 3 G4-2): Panicked rookie flees first. */
  ULONGLONG now = proxy_now_ms();
  if (squad_bot_is_panicking(bot, now) && squad_query_custom_nav(bot, pos, out_xyz, out_serial)) {
    return 1;
  }

  /* Priority 2 (Batch 3 G2-1 / G2-3): Player supply & tactical commands have high priority. */
  if (commands_query_custom_nav(bot, pos, out_xyz, out_serial)) {
    return 1;
  }

  /* Priority 3 (Batch 2 G3-2): Squad leader investigating a fallen squadmate's suspicious location. */
  if (squad_query_custom_nav(bot, pos, out_xyz, out_serial)) {
    return 1;
  }

  /* Priority 2 (Batch 1 G5-2): Charge wave surge toward contested objective. */
  if (!g_tweaks.enable_charge_waves || !g_director.wave_active) return 0;

  /* Only nudge ~half of nearby bots (staggered by bot index) who are 18m..95m from wave_pos,
     so the surge looks like an organic multi-angle assault rather than single-file clumping. */
  if ((bot & 1u) != 0u) return 0;

  float d2 = distance_xz2(pos, g_director.wave_pos);
  if (d2 < 18.0f * 18.0f || d2 > 95.0f * 95.0f) return 0;

  /* Spread destination slightly around objective center per bot (radius 4..10m). */
  float angle = (float)((bot * 47u) % 360u) * (3.14159265f / 180.0f);
  float r = 4.0f + (float)(bot % 7u);
  float dest[3] = {
    g_director.wave_pos.x + cosf(angle) * r,
    g_director.wave_pos.y,
    g_director.wave_pos.z + sinf(angle) * r
  };

  OrigReachableFn reachable = (OrigReachableFn)(director_mod + MOD_FN_REACHABLE);
  if (!reachable(bot, dest)) return 0;

  out_xyz[0] = dest[0];
  out_xyz[1] = dest[1];
  out_xyz[2] = dest[2];
  *out_serial = (g_wave_serial & 0x0fffffffu) | 0x10000000u;
  return 1;
}

/* Hook at 0x133FC8 (call 0xF7DC0): right before the 6 native engine input writes! */
static void director_hook_bipod_input(uint32_t bot, Addr soldier, const float *pos, uint8_t flag,
                                      BotInputCmd *cmd) {
  OrigBipodFn orig = (OrigBipodFn)(director_mod + MOD_FN_BIPOD);
  orig(bot, soldier, pos, flag, cmd);

  if (!director_mod || bot >= 256u || !pos || !cmd) return;
  if (g_tweaks.enable_defender_balance || g_tweaks.enable_charge_waves ||
      g_tweaks.enable_squad_vibe || g_tweaks.enable_combat_realism) {
    Addr player = spot_ptr(director_mod + MOD_ROSTER_PTRS + (Addr)bot * 8u);
    uint32_t team = player ? spot_int(player + 0x1c34u) : 0u;
    if (team == 1u || team == 2u) {
      SpotVec bpos = { pos[0], pos[1], pos[2] };
      bool in_wave = g_tweaks.enable_charge_waves && director_bot_in_wave(&g_director, bpos, 95.0f);

      uint8_t has_los = 0;
      spot_read(director_mod + MOD_COMBAT + (Addr)bot * 0x1f8u + 0x5cu, &has_los, 1);
      uint64_t tick = 0, last_seen = 0;
      spot_read(director_mod + MOD_TICK, &tick, sizeof(tick));
      spot_read(director_mod + MOD_COMBAT + (Addr)bot * 0x1f8u + 0x50u, &last_seen, sizeof(last_seen));
      bool in_contact = (has_los != 0) || (last_seen != 0 && tick >= last_seen && tick - last_seen < 180u);

      ULONGLONG now = proxy_now_ms();
      bool recent_cas = (g_director.team_casualty_ms[team] != 0) &&
                        (now >= g_director.team_casualty_ms[team]) &&
                        (now - g_director.team_casualty_ms[team] <= 12000ULL);

      bool is_att = bot_is_attacker_role(team);
      float before_fwd = cmd->move_forward;
      uint8_t before_spr = cmd->sprint;
      director_apply_input_pacing_ex(cmd, is_att, in_wave, recent_cas, in_contact,
                                     g_tweaks.enable_defender_balance,
                                     g_tweaks.attacker_aggression_pct);
      if (in_wave && cmd->sprint && !before_spr) {
        director_metric(DIR_STAT_SURGE_TICKS);
      } else if (!in_wave && cmd->move_forward < before_fwd - 0.01f) {
        director_metric(DIR_STAT_CONSERVATIVE_TICKS);
      }

      /* Batch 3 (G4-1 / G4-2): squad_vibe aggression & panicked rookie sprint/erratic fire. */
      bool panic_fired = false;
      if (g_tweaks.enable_squad_vibe) {
        BotVibeRole vibe = squad_get_bot_vibe(bot);
        bool panicking = squad_bot_is_panicking(bot, now);
        if (squad_apply_vibe_input_pct(cmd, vibe, panicking, in_contact, tick, bot,
                                       g_tweaks.panic_fire_chance_pct)) {
          panic_fired = true;
          director_metric(DIR_STAT_ROOKIE_PANIC_SHOTS);
        }
      }

      /* Batch 4 (2.4): Single-tick crosshair max turn-rate clamp (exempt erratic panic blind-fire). */
      if (g_tweaks.enable_combat_realism && !panic_fired) {
        combat_apply_turn_clamp(bot, soldier, cmd);
      }
    }
  }

  /* Weapon pool enforcement runs last so even panic fire cannot discharge a blocked slot. */
  if (weapon_pool_count() > 0u) {
    weapon_pool_enforce_active(bot, soldier, cmd);
  }
}

/* Hook at 0xBA6D5 (call 0x13B0E0): scale native aim error + Batch 4 shock_time/lifecycle/smoke. */
static float *director_hook_aim_error(float *out, void *state, uint64_t seed, Addr enemy_player,
                                      Addr enemy_soldier, uint8_t visible, float dist, float dt,
                                      uint8_t has_nav, uint8_t covered, float err_scale,
                                      uint8_t reset_flag) {
  OrigAimErrorFn orig = (OrigAimErrorFn)(director_mod + MOD_FN_AIM_ERROR);
  uint32_t bot = UINT32_MAX;
  if (director_mod && state) {
    Addr base = director_mod + MOD_COMBAT + 0xa0u;
    Addr ptr = (Addr)state;
    if (ptr >= base) {
      Addr delta = ptr - base;
      if (delta % 0x1f8u == 0 && delta / 0x1f8u < 256u) {
        bot = (uint32_t)(delta / 0x1f8u);
        if (g_tweaks.enable_defender_balance) {
          Addr player = spot_ptr(director_mod + MOD_ROSTER_PTRS + (Addr)bot * 8u);
          uint32_t team = player ? spot_int(player + 0x1c34u) : 0u;
          bool is_att = bot_is_attacker_role(team);
          bool is_def = bot_is_defender_role(team);
          err_scale *= director_aim_error_scale(is_att, is_def, g_director.wave_active, true);
        }
        if (g_tweaks.enable_squad_vibe) {
          BotVibeRole vibe = squad_get_bot_vibe(bot);
          bool panicking = squad_bot_is_panicking(bot, proxy_now_ms());
          err_scale *= squad_vibe_aim_scale(vibe, panicking);
        }
      }
    }
  }
  float *res = orig(out, state, seed, enemy_player, enemy_soldier, visible, dist, dt,
                    has_nav, covered, err_scale, reset_flag);
  if (bot < 256u && g_tweaks.enable_combat_realism && res) {
    combat_post_aim_error(bot, state, enemy_soldier, visible, dist, res);
  }
  return res;
}

static CallHook director_hooks[] = {
  {0x0f64d4, DIR_FEAT_KIT,      "\xe8\x37\x62\xf8\xff", (Addr)director_hook_kit_select,     {0}},
  {0x13109f, DIR_FEAT_REVIVE | DIR_FEAT_DIRECTOR | DIR_FEAT_SQUAD | DIR_FEAT_COMMANDS | DIR_FEAT_COMBAT,
                                "\xe8\x6c\x2c\xfc\xff", (Addr)director_hook_revive_plan,    {0}},
  {0x1339b4, DIR_FEAT_REVIVE | DIR_FEAT_GRENADE | DIR_FEAT_COMMANDS,
                                "\xe8\x17\xaa\xfe\xff", (Addr)director_hook_support_update, {0}},
  {0x13387d, DIR_FEAT_GRENADE | DIR_FEAT_COMBAT,
                                "\xe8\x0e\x93\xfe\xff", (Addr)director_hook_grenade_update, {0}},
  {0x120ef6, DIR_FEAT_GRENADE,  "\xe8\x95\xbc\xff\xff", (Addr)director_hook_grenade_update, {0}},
  {0x0e44c7, DIR_FEAT_DIRECTOR | DIR_FEAT_SQUAD | DIR_FEAT_COMMANDS,
                                "\xe8\xe4\x02\xff\xff", (Addr)director_hook_foot_point,     {0}},
  {0x133fc8, DIR_FEAT_DIRECTOR | DIR_FEAT_SQUAD | DIR_FEAT_COMBAT | DIR_FEAT_WEAPONS,
                                "\xe8\xf3\x3d\xfc\xff", (Addr)director_hook_bipod_input,    {0}},
  {0x0ba6d5, DIR_FEAT_DIRECTOR | DIR_FEAT_SQUAD | DIR_FEAT_COMBAT,
                                "\xe8\x06\x0a\x08\x00", (Addr)director_hook_aim_error,      {0}},
  {0x104dcd, DIR_FEAT_COMMANDS, "\xe8\x4e\x15\xfb\xff", (Addr)director_hook_chat_cmd,       {0}},
  {0x06aecc, DIR_FEAT_COMBAT,   "\xe8\x0f\xa9\x05\x00", (Addr)director_hook_native_damage,  {0}},
  {0x0f6c36, DIR_FEAT_WEAPONS,  "\xe8\x2d\x54\x0a\x00", (Addr)director_hook_equip_filter,   {0}},
  {0x0f69bd, DIR_FEAT_WEAPONS,  "\xe8\xae\xb9\x0d\x00", (Addr)director_hook_mortar_presel,  {0}},
};

static CallHookGroup director_group = {
  .name = "director_hooks",
  .hooks = director_hooks,
  .count = (unsigned)(sizeof(director_hooks) / sizeof(*director_hooks)),
  .active_mask = 0,
  .mod = 0,
  .relay = NULL,
};

void director_install(HMODULE mod) {
  unsigned mask = 0;
  if (g_tweaks.enable_kit_balance) mask |= DIR_FEAT_KIT;
  if (g_tweaks.enable_two_stage_revive || g_tweaks.enable_squad_revive_priority) mask |= DIR_FEAT_REVIVE;
  if (g_tweaks.enable_at_grenade_priority || g_tweaks.enable_contextual_throwables) mask |= DIR_FEAT_GRENADE;
  if (g_tweaks.enable_defender_balance || g_tweaks.enable_charge_waves) mask |= DIR_FEAT_DIRECTOR;
  if (g_tweaks.enable_squad_delayed_info || g_tweaks.enable_squad_vibe) mask |= DIR_FEAT_SQUAD;
  if (g_tweaks.enable_player_commands) mask |= DIR_FEAT_COMMANDS;
  if (g_tweaks.enable_combat_realism) mask |= DIR_FEAT_COMBAT;
  if (weapon_pool_count() > 0u) mask |= DIR_FEAT_WEAPONS;
  if (!mask) return;

  director_mod = (Addr)mod;
  if (!call_hook_install_group(&director_group, (Addr)mod, mask)) {
    plog("director_hooks disabled: EXPECT or relay failed");
  }
}

void director_watchdog(void) {
  call_hook_watchdog_group(&director_group);
}

bool director_active(void) {
  return director_group.active_mask != 0;
}
