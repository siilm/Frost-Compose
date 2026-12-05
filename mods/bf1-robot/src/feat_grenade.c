// Features: G1-1 Revive smoke, G1-2 Objective approach throw, G1-3 Enemy-behind-cover throw,
//           G1-4 Anti-tank throwable priority vs vehicles & mindless grenade suppression
#include "proxy_internal.h"

typedef uint8_t (*OrigGrenadeFn)(Addr player, uint32_t bot, const float *my_pos, float dt,
                                 uint8_t has_target, const float *target_pos, void *cmd,
                                 uint8_t is_armor);
typedef uint8_t (*OrigGrenadeClassifyFn)(Addr soldier, uint64_t bot, void *out_info);
typedef uint8_t (*OrigBallisticFn)(const float *from_xyz, const float *to_xyz, const void *info,
                                   float *out_pitch, uint8_t do_raycast);
typedef uint8_t (*OrigSoldierPosFn)(Addr soldier, float *out_xyz);
typedef void (*GameInputFn)(Addr input_ctx, uint32_t concept_id, uint32_t value);

typedef struct {
  Addr soldier;
  Addr smoked_revive_target;
  uint8_t stage; /* 0 = idle, 1 = aiming, 2 = releasing */
  GrenadeContext ctx;
  SpotVec target;
  uint64_t start_tick;
  uint64_t cooldown_tick;
} VirtualThrowState;

static VirtualThrowState g_vthrow[256];

/* Grenade type enum from FUN_1800a4010 (0xA4010):
   0=Frag/Stick, 1=Impact, 2=Mini, 3=Gas, 4=Incendiary, 5=Smoke, 6=Unused, 7=ATGrenade/LightAT */
bool grenade_should_allow(uint32_t gtype, bool is_armor, bool has_los, float dist,
                          bool in_charge_wave, bool at_priority_enabled) {
  if (!at_priority_enabled) return true;

  if (is_armor) {
    /* Against enemy vehicles: allow AT/LightAT (type 7); suppress frag/impact/mini (0,1,2). */
    if (gtype == 7u) return true;
    if (gtype <= 2u) return false;
    return false;
  }

  /* Against infantry: conserve AT grenades (type 7) unless very close or in a charge wave. */
  if (gtype == 7u && !in_charge_wave && dist > 16.0f) {
    return false;
  }

  /* Save smoke grenades (type 5) from mindless throws against lone open-field infantry;
     contextual smoke (revive / assault approach) is triggered explicitly by grenade_plan_context. */
  if (gtype == 5u && has_los && !in_charge_wave) {
    return false;
  }

  return true;
}

GrenadeContext grenade_plan_context(uint32_t gtype, bool is_reviving, float corpse_dist,
                                    bool has_obj, bool obj_hostile, float obj_dist,
                                    bool has_recent_cover, float cover_dist,
                                    uint64_t cover_age_ticks, bool friendly_near_target,
                                    bool in_wave) {
  if (gtype == 6u || gtype > 7u) return GREN_CTX_NONE;

  /* G1-1: Medic throws smoke when approaching a downed teammate to revive. */
  if (is_reviving) {
    if (gtype == 5u && corpse_dist >= 4.0f && corpse_dist <= 22.0f) {
      return GREN_CTX_REVIVE_SMOKE;
    }
    return GREN_CTX_NONE;
  }

  /* G1-3: Enemy recently ducked behind cover (0.33s..4.0s since LOS lost) -> throw explosive/area. */
  if (has_recent_cover && cover_age_ticks >= 20u && cover_age_ticks <= 240u &&
      gtype <= 4u && cover_dist >= 9.0f && cover_dist <= 34.0f && !friendly_near_target) {
    return GREN_CTX_ENEMY_COVER;
  }

  /* G1-2: Approaching hostile/contested objective -> smoke to screen advance, or area/frag into point. */
  if (has_obj && obj_hostile && obj_dist >= 12.0f && obj_dist <= 34.0f) {
    if (gtype == 5u) {
      return GREN_CTX_OBJECTIVE_APPROACH;
    }
    if (gtype <= 4u && !friendly_near_target && (in_wave || obj_dist <= 28.0f)) {
      return GREN_CTX_OBJECTIVE_APPROACH;
    }
  }

  return GREN_CTX_NONE;
}

SpotVec grenade_compute_throw_point(GrenadeContext ctx, uint32_t gtype, SpotVec my_pos,
                                    SpotVec anchor_pos, uint32_t bot_seed) {
  SpotVec out = anchor_pos;
  if (ctx == GREN_CTX_REVIVE_SMOKE) {
    /* Place smoke slightly on the medic's side of the corpse (80% along path) to screen revive. */
    out.x = my_pos.x + (anchor_pos.x - my_pos.x) * 0.80f;
    out.y = anchor_pos.y + 0.25f;
    out.z = my_pos.z + (anchor_pos.z - my_pos.z) * 0.80f;
    return out;
  }
  if (ctx == GREN_CTX_OBJECTIVE_APPROACH && gtype == 5u) {
    /* Screen the approach corridor: 65% of the way toward the objective. */
    out.x = my_pos.x + (anchor_pos.x - my_pos.x) * 0.65f;
    out.y = my_pos.y + (anchor_pos.y - my_pos.y) * 0.65f + 0.25f;
    out.z = my_pos.z + (anchor_pos.z - my_pos.z) * 0.65f;
    return out;
  }
  if (ctx == GREN_CTX_OBJECTIVE_APPROACH) {
    /* Slight radial spread around objective center so teammates don't stack every grenade identically. */
    float ang = (float)((bot_seed * 73u) % 360u) * (3.14159265f / 180.0f);
    float rad = 1.5f + (float)(bot_seed % 4u) * 0.8f;
    out.x += cosf(ang) * rad;
    out.z += sinf(ang) * rad;
    out.y += 0.35f;
    return out;
  }
  /* GREN_CTX_ENEMY_COVER: aim directly at last-seen cover coordinate with slight elevation. */
  out.y += 0.35f;
  return out;
}

static float wrap_angle_pi(float a) {
  const float kPi = 3.14159265f;
  const float kTwoPi = 6.28318530f;
  while (a > kPi) a -= kTwoPi;
  while (a < -kPi) a += kTwoPi;
  return a;
}

static bool any_friendly_near(uint32_t my_team, uint32_t self_bot, SpotVec target, float radius_m) {
  uint32_t roster_n = spot_int(director_mod + MOD_ROSTER_COUNT);
  Addr game = spot_ptr(director_mod + MOD_GAME_BASE);
  if (roster_n == UINT32_MAX || roster_n > 256u || !game) return false;
  OrigSoldierPosFn get_pos = (OrigSoldierPosFn)(director_mod + MOD_FN_SOLDIER_POS);
  float r2 = radius_m * radius_m;
  for (uint32_t i = 0; i < roster_n; ++i) {
    if (i == self_bot) continue;
    Addr p = spot_ptr(director_mod + MOD_ROSTER_PTRS + (Addr)i * 8u);
    if (!p || spot_int(p + 0x1c34u) != my_team) continue;
    Addr s = spot_ptr(p + 0x1d18u);
    Addr hp_c = s ? spot_ptr(s + 0x210u) : 0;
    float hp = 0.0f;
    if (!hp_c || spot_ptr(hp_c) != game + SOLDIER_HP_VT ||
        !spot_read(hp_c + 0x20u, &hp, sizeof(hp)) || hp <= 0.0f) continue;
    SpotVec fp = {0, 0, 0};
    if (get_pos(s, &fp.x) && distance_xz2(fp, target) <= r2) {
      return true;
    }
  }
  return false;
}

static bool step_virtual_throw(uint32_t bot, Addr soldier, const float *my_pos,
                               const uint64_t info[6], uint64_t tick, BotInputCmd *cmd) {
  VirtualThrowState *vt = &g_vthrow[bot];
  Addr game = spot_ptr(director_mod + MOD_GAME_BASE);
  if (!game || !cmd || !my_pos) { vt->stage = 0; return false; }

  uint64_t elapsed = (tick >= vt->start_tick) ? (tick - vt->start_tick) : 0;
  uint64_t limit = (vt->stage == 1u) ? 30u : 6u;
  if (elapsed > limit || vt->soldier != soldier) {
    vt->stage = 0;
    vt->cooldown_tick = tick + 90u;
    return false;
  }

  float pitch = 0.0f;
  OrigBallisticFn ballistic = (OrigBallisticFn)(director_mod + MOD_FN_BALLISTIC);
  if (!ballistic(my_pos, &vt->target.x, info, &pitch, vt->stage == 1u ? 1u : 0u)) {
    vt->stage = 0;
    vt->cooldown_tick = tick + 90u;
    return false;
  }

  float dx = vt->target.x - my_pos[0];
  float dz = vt->target.z - my_pos[2];
  float desired_yaw = -atan2f(dx, dz);
  if (desired_yaw < 0.0f) desired_yaw += 6.28318530f;

  float cur_yaw = cmd->yaw;
  float diff = wrap_angle_pi(desired_yaw - cur_yaw);
  float step = diff;
  if (step > 0.35f) step = 0.35f;
  if (step < -0.35f) step = -0.35f;
  float new_yaw = cur_yaw + step;
  if (new_yaw < 0.0f) new_yaw += 6.28318530f;
  if (new_yaw >= 6.28318530f) new_yaw -= 6.28318530f;

  cmd->move_forward = 0.0f;
  cmd->move_strafe = 0.0f;
  cmd->yaw = new_yaw;
  cmd->pitch = pitch;
  cmd->fire = 0;
  cmd->reload = 0;
  cmd->zoom_ads = 0;
  cmd->sprint = 0;

  if (vt->stage == 1u && fabsf(wrap_angle_pi(desired_yaw - new_yaw)) < 0.15f && elapsed >= 8u) {
    vt->stage = 2u;
    vt->start_tick = tick;
    elapsed = 0;
  }

  Addr input_ctx = director_mod + MOD_INPUT_TABLE + (Addr)bot * 0x1000u;
  GameInputFn enable_fn = (GameInputFn)(game + GAME_FN_INPUT_ENABLE);
  GameInputFn button_fn = (GameInputFn)(game + GAME_FN_INPUT_BUTTON);
  enable_fn(input_ctx, 0x5babcc60u, 1u);

  if (vt->stage == 2u && elapsed < 3u) {
    button_fn(input_ctx, 0x5babcc60u, 1u);
    return true;
  }
  button_fn(input_ctx, 0x5babcc60u, 0u);

  if (vt->stage == 2u) {
    /* Throw completed: set cooldown both locally and in native 0x684710 table. */
    uint64_t next_cd = tick + 420u + (uint64_t)((bot * 37u) % 240u);
    uint32_t gtype = (uint32_t)(info[5] & 0xffffffffu);
    if (gtype == 5u && g_tweaks.enable_combat_realism && g_tweaks.enable_smoke_accuracy) {
      combat_smoke_register(vt->target, proxy_now_ms(), 9.5f, 18000ULL);
    }
    vt->stage = 0;
    vt->cooldown_tick = next_cd;
    *(uint64_t *)(director_mod + MOD_GRENADE_TABLE + (Addr)bot * 0x48u + 0x20u) = next_cd;
    if (vt->ctx == GREN_CTX_REVIVE_SMOKE) director_metric(DIR_STAT_GREN_REVIVE_SMOKE);
    else if (vt->ctx == GREN_CTX_OBJECTIVE_APPROACH) director_metric(DIR_STAT_GREN_OBJ_THROW);
    else if (vt->ctx == GREN_CTX_ENEMY_COVER) director_metric(DIR_STAT_GREN_COVER_THROW);
    return false;
  }
  return true;
}

/* Called by feat_revive.c during Stage 1 revive approach for G1-1 (medic smoke). */
bool director_grenade_try_revive_smoke(Addr player, uint32_t bot, const float *my_pos,
                                       SpotVec corpse_pos, Addr target_soldier,
                                       BotInputCmd *cmd) {
  if (!director_mod || !g_tweaks.enable_contextual_throwables || bot >= 256u ||
      !player || !my_pos || !cmd) {
    return false;
  }
  Addr soldier = spot_ptr(player + 0x1d18u);
  if (!soldier) return false;

  uint64_t info[6];
  memset(info, 0, sizeof(info));
  OrigGrenadeClassifyFn classify = (OrigGrenadeClassifyFn)(director_mod + MOD_FN_GRENADE_CLASSIFY);
  if (!classify(soldier, (uint64_t)bot, info)) return false;

  uint32_t gtype = (uint32_t)(info[5] & 0xffffffffu);
  int32_t clip = (int32_t)(info[4] & 0xffffffffu);
  int32_t reserve = (int32_t)(info[4] >> 32);
  if (gtype != 5u || (clip < 1 && reserve < 1)) return false;

  uint64_t tick = 0;
  spot_read(director_mod + MOD_TICK, &tick, sizeof(tick));
  VirtualThrowState *vt = &g_vthrow[bot];

  if (vt->stage != 0 && vt->ctx == GREN_CTX_REVIVE_SMOKE) {
    return step_virtual_throw(bot, soldier, my_pos, info, tick, cmd);
  }
  if (vt->soldier == soldier && vt->smoked_revive_target == target_soldier) return false;
  if (tick < vt->cooldown_tick) return false;

  SpotVec mp = { my_pos[0], my_pos[1], my_pos[2] };
  float corpse_dist = sqrtf(distance_xz2(mp, corpse_pos));
  GrenadeContext ctx = grenade_plan_context(gtype, true, corpse_dist, false, false, 0.0f,
                                            false, 0.0f, 0, false, false);
  if (ctx != GREN_CTX_REVIVE_SMOKE) return false;

  vt->soldier = soldier;
  vt->smoked_revive_target = target_soldier;
  vt->stage = 1u;
  vt->ctx = GREN_CTX_REVIVE_SMOKE;
  vt->target = grenade_compute_throw_point(ctx, gtype, mp, corpse_pos, bot);
  vt->start_tick = tick;
  return step_virtual_throw(bot, soldier, my_pos, info, tick, cmd);
}

uint8_t director_hook_grenade_update(Addr player, uint32_t bot, const float *my_pos, float dt,
                                     uint8_t has_target, const float *target_pos, void *cmd,
                                     uint8_t is_armor) {
  OrigGrenadeFn orig = (OrigGrenadeFn)(director_mod + MOD_FN_GRENADE_UPDATE);
  if (!director_mod || bot >= 256u || !player || !my_pos) {
    return orig(player, bot, my_pos, dt, has_target, target_pos, cmd, is_armor);
  }

  Addr soldier = spot_ptr(player + 0x1d18u);
  uint64_t tick = 0;
  spot_read(director_mod + MOD_TICK, &tick, sizeof(tick));
  uint32_t gstate = spot_int(director_mod + MOD_GRENADE_TABLE + (Addr)bot * 0x48u + 0x18u);
  VirtualThrowState *vt = &g_vthrow[bot];

  /* Continue any active Batch 2 contextual virtual throw cleanly. */
  if (!is_armor && g_tweaks.enable_contextual_throwables && vt->stage != 0 && soldier) {
    uint64_t info[6];
    memset(info, 0, sizeof(info));
    OrigGrenadeClassifyFn classify = (OrigGrenadeClassifyFn)(director_mod + MOD_FN_GRENADE_CLASSIFY);
    if (classify(soldier, (uint64_t)bot, info)) {
      if (step_virtual_throw(bot, soldier, my_pos, info, tick, (BotInputCmd *)cmd)) {
        return 1;
      }
    } else {
      vt->stage = 0;
    }
  }

  /* Batch 1 (G1-4): Filter native state 0 grenade decisions (AT priority vs armor, conserve AT/smoke). */
  if (g_tweaks.enable_at_grenade_priority && gstate == 0u && has_target && target_pos && soldier) {
    uint64_t info[6];
    memset(info, 0, sizeof(info));
    OrigGrenadeClassifyFn classify = (OrigGrenadeClassifyFn)(director_mod + MOD_FN_GRENADE_CLASSIFY);
    if (classify(soldier, (uint64_t)bot, info)) {
      uint32_t gtype = (uint32_t)(info[5] & 0xffffffffu);
      SpotVec mp = { my_pos[0], my_pos[1], my_pos[2] };
      SpotVec tp = { target_pos[0], target_pos[1], target_pos[2] };
      float dist = sqrtf(distance_xz2(mp, tp));
      uint8_t has_los = 0;
      spot_read(director_mod + MOD_COMBAT + (Addr)bot * 0x1f8u + 0x5cu, &has_los, 1);

      bool in_wave = director_pos_in_wave(mp);
      if (!grenade_should_allow(gtype, is_armor != 0, has_los != 0, dist, in_wave, true)) {
        if (is_armor) director_metric(DIR_STAT_GREN_SUPPRESS_ARMOR_FRAG);
        return 0;
      }
      if (is_armor && gtype == 7u) {
        director_metric(DIR_STAT_GREN_AT_ALLOW);
      }
    }
  }

  uint8_t prev_discharged = 0;
  spot_read(director_mod + MOD_GRENADE_TABLE + (Addr)bot * 0x48u + 0x38u, &prev_discharged, 1);
  uint8_t native_res = orig(player, bot, my_pos, dt, has_target, target_pos, cmd, is_armor);
  uint8_t after_discharged = 0;
  spot_read(director_mod + MOD_GRENADE_TABLE + (Addr)bot * 0x48u + 0x38u, &after_discharged, 1);
  if (!prev_discharged && after_discharged && g_tweaks.enable_combat_realism &&
      g_tweaks.enable_smoke_accuracy && soldier) {
    uint64_t sinfo[6];
    memset(sinfo, 0, sizeof(sinfo));
    OrigGrenadeClassifyFn classify = (OrigGrenadeClassifyFn)(director_mod + MOD_FN_GRENADE_CLASSIFY);
    if (classify(soldier, (uint64_t)bot, sinfo) && (uint32_t)(sinfo[5] & 0xffffffffu) == 5u) {
      SpotVec land = {0, 0, 0};
      if (spot_read(director_mod + MOD_GRENADE_TABLE + (Addr)bot * 0x48u + 0x3cu, &land, sizeof(land))) {
        combat_smoke_register(land, proxy_now_ms(), 9.5f, 18000ULL);
      }
    }
  }
  if (native_res || is_armor || !g_tweaks.enable_contextual_throwables || gstate != 0u ||
      !soldier || !cmd) {
    return native_res;
  }

  /* Batch 2 (G1-2 & G1-3): When native state 0 declines (no direct LOS target), check contextual triggers. */
  uint64_t native_cd = 0;
  spot_read(director_mod + MOD_GRENADE_TABLE + (Addr)bot * 0x48u + 0x20u, &native_cd, sizeof(native_cd));
  if (tick < native_cd || tick < vt->cooldown_tick) return 0;

  /* Throttle contextual scans to once every 15 ticks per bot. */
  if ((tick + bot) % 15u != 0u) return 0;

  uint64_t info[6];
  memset(info, 0, sizeof(info));
  OrigGrenadeClassifyFn classify = (OrigGrenadeClassifyFn)(director_mod + MOD_FN_GRENADE_CLASSIFY);
  if (!classify(soldier, (uint64_t)bot, info)) return 0;

  uint32_t gtype = (uint32_t)(info[5] & 0xffffffffu);
  int32_t clip = (int32_t)(info[4] & 0xffffffffu);
  int32_t reserve = (int32_t)(info[4] >> 32);
  if (clip < 1 && reserve < 1) return 0;

  uint32_t my_team = spot_int(player + 0x1c34u);
  SpotVec mp = { my_pos[0], my_pos[1], my_pos[2] };
  bool in_wave = director_pos_in_wave(mp);

  /* Check G1-3 enemy behind cover via MOD_COMBAT last_seen_pos (+0x180). */
  bool has_cover = false;
  SpotVec cover_pos = {0, 0, 0};
  float cover_dist = 999.0f;
  uint64_t cover_age = 9999u;
  Addr combat = director_mod + MOD_COMBAT + (Addr)bot * 0x1f8u;
  uint8_t has_los = 0;
  spot_read(combat + 0x5cu, &has_los, 1);
  if (!has_los) {
    uint64_t last_seen = 0;
    spot_read(combat + 0x50u, &last_seen, sizeof(last_seen));
    Addr cached_soldier = spot_ptr(combat + 0x178u);
    if (cached_soldier && last_seen != 0 && tick > last_seen) {
      cover_age = tick - last_seen;
      if (cover_age >= 20u && cover_age <= 240u &&
          spot_read(combat + 0x180u, &cover_pos, sizeof(cover_pos))) {
        cover_dist = sqrtf(distance_xz2(mp, cover_pos));
        has_cover = true;
      }
    }
  }

  /* Check G1-2 assigned hostile/contested objective. */
  bool has_obj = false, obj_hostile = false;
  SpotVec obj_pos = {0, 0, 0};
  float obj_dist = 999.0f;
  int32_t goal_idx = (int32_t)spot_int(director_mod + MOD_NAV_TABLE + (Addr)bot * 0x15a8u + 0x28u);
  uint32_t ngoals = spot_int(director_mod + MOD_GOALS_COUNT);
  if (goal_idx >= 0 && ngoals != UINT32_MAX && (uint32_t)goal_idx < ngoals && (uint32_t)goal_idx < 64u) {
    Addr row = director_mod + MOD_GOALS_TABLE + (Addr)goal_idx * 0x38u;
    Addr ent = spot_ptr(row + 0x00u);
    if (ent && spot_read(row + 0x08u, &obj_pos, sizeof(obj_pos))) {
      int32_t owner = (int32_t)spot_int(ent + 0x180u);
      float prog = 1.0f;
      spot_read(ent + 0x2ecu, &prog, sizeof(prog));
      has_obj = true;
      obj_hostile = (owner != (int32_t)my_team) || (prog < 0.92f);
      obj_dist = sqrtf(distance_xz2(mp, obj_pos));
    }
  }

  /* Evaluate priority: G1-3 cover throw first, then G1-2 objective approach. */
  SpotVec chosen_anchor = {0, 0, 0};
  bool friendly_near = false;
  if (has_cover && cover_dist >= 9.0f && cover_dist <= 34.0f) {
    chosen_anchor = cover_pos;
    friendly_near = (gtype != 5u) && any_friendly_near(my_team, bot, chosen_anchor, 6.0f);
  } else if (has_obj && obj_hostile) {
    chosen_anchor = obj_pos;
    friendly_near = (gtype != 5u) && any_friendly_near(my_team, bot, chosen_anchor, 6.5f);
  }

  GrenadeContext ctx = grenade_plan_context(gtype, false, 0.0f, has_obj, obj_hostile, obj_dist,
                                            has_cover, cover_dist, cover_age, friendly_near, in_wave);
  if (ctx == GREN_CTX_NONE) return 0;

  SpotVec anchor = (ctx == GREN_CTX_ENEMY_COVER) ? cover_pos : obj_pos;
  vt->soldier = soldier;
  vt->stage = 1u;
  vt->ctx = ctx;
  vt->target = grenade_compute_throw_point(ctx, gtype, mp, anchor, bot ^ (uint32_t)tick);
  vt->start_tick = tick;
  return step_virtual_throw(bot, soldier, my_pos, info, tick, (BotInputCmd *)cmd) ? 1 : 0;
}
