// Features: Batch 4 Combat Realism
//   2.1 Smoke grenade impact on AI accuracy (distance-scaled penalty, >30m hold fire)
//   2.2 Lifecycle per-class accuracy controller (exact shots via MOD_COMBAT+0x1C0 + hits via 0x06AECC)
//   2.3 First-contact shock_time (0.4~0.8s default, veteran faster / rookie slower)
//   2.4 Crosshair max turn-rate clamp per tick (simulates human mouse movement; smaller deltas untouched)
#include "proxy_internal.h"

typedef uint8_t (*OrigSoldierPosFn)(Addr soldier, float *out_xyz);
typedef uint8_t (*OrigTransformFn)(Addr comp, uint32_t flags, float *out_mat16);
typedef void (*OrigLog16Fn)(uint64_t, uint64_t, uint64_t, uint64_t,
                            uint64_t, uint64_t, uint64_t, uint64_t,
                            uint64_t, uint64_t, uint64_t, uint64_t,
                            uint64_t, uint64_t, uint64_t, uint64_t);

typedef struct {
  Addr soldier;
  uint32_t prev_contact_rounds;
  uint32_t shots;
  uint32_t hits;
} BotLifeAcc;

typedef struct {
  Addr soldier;
  bool valid;
  float prev_yaw;
  float prev_pitch;
} BotAimHistory;

typedef struct {
  Addr soldier;
  int32_t prev_smoke_ammo;
  bool tracking;
} HumanSmokeWatch;

static uint32_t g_combat_gen = UINT32_MAX;
static SmokeCloud g_smokes[COMBAT_MAX_SMOKES];
static BotLifeAcc g_life_acc[256];
static BotAimHistory g_aim_hist[256];
static HumanSmokeWatch g_human_smoke;

static float clampf_c(float v, float lo, float hi) {
  if (v < lo) return lo;
  if (v > hi) return hi;
  return v;
}

static float wrap_pi_c(float a) {
  const float kPi = 3.14159265f;
  const float kTwoPi = 6.28318530f;
  while (a > kPi) a -= kTwoPi;
  while (a < -kPi) a += kTwoPi;
  return a;
}

static float norm_2pi_c(float a) {
  const float kTwoPi = 6.28318530f;
  while (a < 0.0f) a += kTwoPi;
  while (a >= kTwoPi) a -= kTwoPi;
  return a;
}

static uint32_t cbt_hash32(uint32_t x) {
  x ^= x >> 16;
  x *= 0x7feb352du;
  x ^= x >> 15;
  x *= 0x846ca68bu;
  x ^= x >> 16;
  return x;
}

void combat_smoke_register(SpotVec pos, ULONGLONG now_ms, float radius_m, ULONGLONG duration_ms) {
  if (radius_m < 3.0f) radius_m = 3.0f;
  if (duration_ms < 2000ULL) duration_ms = 2000ULL;

  /* Reuse an expired slot first, or overwrite the oldest active slot. */
  int slot = -1;
  ULONGLONG oldest = UINT64_MAX;
  int oldest_idx = 0;
  for (int i = 0; i < COMBAT_MAX_SMOKES; ++i) {
    if (!g_smokes[i].active || now_ms >= g_smokes[i].expires_ms) {
      slot = i;
      break;
    }
    if (g_smokes[i].created_ms < oldest) {
      oldest = g_smokes[i].created_ms;
      oldest_idx = i;
    }
  }
  if (slot < 0) slot = oldest_idx;

  g_smokes[slot].active = true;
  g_smokes[slot].pos = pos;
  g_smokes[slot].radius_m = radius_m;
  g_smokes[slot].created_ms = now_ms;
  g_smokes[slot].expires_ms = now_ms + duration_ms;
  director_metric(DIR_STAT_SMOKE_CLOUDS);
}

static bool seg_hits_smoke_cloud(SpotVec a, SpotVec b, SpotVec c, float radius_m) {
  float r2 = radius_m * radius_m;
  /* Check endpoints first (shooter in smoke or target in smoke). */
  if (fabsf(a.y - c.y) <= 6.5f && distance_xz2(a, c) <= r2) return true;
  if (fabsf(b.y - c.y) <= 6.5f && distance_xz2(b, c) <= r2) return true;

  /* Check XZ closest point on segment a->b to cloud center c. */
  float vx = b.x - a.x;
  float vz = b.z - a.z;
  float len2 = vx * vx + vz * vz;
  if (len2 < 1e-4f) return false;
  float t = ((c.x - a.x) * vx + (c.z - a.z) * vz) / len2;
  if (t < 0.0f) t = 0.0f;
  if (t > 1.0f) t = 1.0f;
  float px = a.x + vx * t;
  float py = a.y + (b.y - a.y) * t;
  float pz = a.z + vz * t;
  if (fabsf(py - c.y) > 6.5f) return false;
  float dx = px - c.x;
  float dz = pz - c.z;
  return (dx * dx + dz * dz) <= r2;
}

SmokeEval combat_eval_smoke_against_list(const SmokeCloud *clouds, unsigned count, ULONGLONG now_ms,
                                         SpotVec shooter_pos, SpotVec target_pos,
                                         float hold_fire_m) {
  SmokeEval res = { false, false, 1.0f };
  if (!clouds || count == 0u) return res;
  if (hold_fire_m < 1.0f) hold_fire_m = 1.0f;

  bool hit = false;
  for (unsigned i = 0; i < count; ++i) {
    if (!clouds[i].active || now_ms >= clouds[i].expires_ms) continue;
    if (seg_hits_smoke_cloud(shooter_pos, target_pos, clouds[i].pos, clouds[i].radius_m)) {
      hit = true;
      break;
    }
  }
  if (!hit) return res;

  float dist = sqrtf(distance_xz2(shooter_pos, target_pos));
  res.in_smoke = true;
  if (dist > hold_fire_m) {
    res.hold_fire = true;
    res.error_mult = 6.5f;
  } else {
    float frac = clampf_c(dist / hold_fire_m, 0.0f, 1.0f);
    /* Steep distance-scaled dispersion: 2.0x at 0m -> 6.5x approaching hold_fire_m. */
    res.error_mult = 2.0f + 4.5f * frac;
  }
  return res;
}

SmokeEval combat_eval_smoke(SpotVec shooter_pos, SpotVec target_pos, ULONGLONG now_ms) {
  return combat_eval_smoke_against_list(g_smokes, COMBAT_MAX_SMOKES, now_ms, shooter_pos,
                                        target_pos, (float)g_tweaks.smoke_hold_fire_m);
}

static float combat_body_half_rad(float dist) {
  float d = (dist < 2.5f) ? 2.5f : dist;
  return atanf(0.48f / d);
}

float combat_lifecycle_aim_scale(uint32_t shots, uint32_t hits, float target_acc) {
  target_acc = clampf_c(target_acc, 0.01f, 0.90f);
  /* Class baseline: Scout 0.50 -> 0.64x, Medic 0.35 -> 0.91x, Support 0.25 -> 1.28x, Assault 0.20 -> 1.60x. */
  float base = clampf_c(0.32f / target_acc, 0.40f, 6.00f);
  if (shots == 0u) return base;

  /* Bayesian-smoothed observed lifecycle hit rate avoids early-shot oscillation. */
  const float prior_n = 6.0f;
  float obs = ((float)hits + prior_n * target_acc) / ((float)shots + prior_n);
  float ratio = clampf_c(obs / target_acc, 0.30f, 4.00f);
  float feedback = powf(ratio, 1.25f);
  return clampf_c(base * feedback, 0.25f, 8.00f);
}

/* Distance-aware Miss Halo shaping:
   Native 0x13B0E0 error (~0.7 deg at 10m) oscillates through zero and stays inside the ~2.6 deg
   soldier torso angular half-width. On miss windows (determined by target_acc + closed-loop
   observed hit rate), push out_err OUTSIDE the torso angular silhouette so low target accuracy
   produces unmistakably observable suppressive near-misses instead of accidental chest hits.
   Returns true if this window was shaped into a deliberate miss halo. */
bool combat_shape_lifecycle_error(float *err_yaw, float *err_pitch, float dist,
                                  uint32_t shots, uint32_t hits, float target_acc,
                                  uint32_t seed_window) {
  if (!err_yaw || !err_pitch) return false;
  target_acc = clampf_c(target_acc, 0.01f, 0.90f);

  float life_scale = combat_lifecycle_aim_scale(shots, hits, target_acc);
  *err_yaw *= life_scale;
  *err_pitch *= life_scale;

  /* Closed-loop effective hit-window probability. */
  float p_hit = target_acc;
  if (shots >= 3u) {
    float obs = (float)hits / (float)shots;
    if (obs > target_acc * 1.15f) {
      float suppress = clampf_c(target_acc / obs, 0.08f, 0.85f);
      p_hit *= suppress;
    } else if (obs < target_acc * 0.75f) {
      p_hit = fminf(0.92f, p_hit * 1.35f);
    }
  }

  uint32_t h = cbt_hash32(seed_window);
  float u = (float)(h & 0xffffu) / 65535.0f;
  if (u < p_hit) {
    /* Converge window: keep scaled native error (tighter for high-accuracy targets). */
    return false;
  }

  /* Suppressive near-miss halo outside torso angular half-width. */
  float body_rad = combat_body_half_rad(dist);
  float miss_sev = clampf_c(1.0f - target_acc, 0.10f, 0.99f);
  float frac = (float)((h >> 16) & 0xffu) / 255.0f;
  float halo_mult = (1.20f + 0.50f * miss_sev) + (0.65f + 0.95f * miss_sev) * frac;
  float min_yaw = clampf_c(body_rad * halo_mult, 0.014f, 0.42f);

  float sign = (*err_yaw < -1e-4f) ? -1.0f : ((*err_yaw > 1e-4f) ? 1.0f : ((h & 0x1000000u) ? 1.0f : -1.0f));
  if (fabsf(*err_yaw) < min_yaw) {
    *err_yaw = sign * min_yaw;
  }
  float p_frac = (float)((h >> 24) & 0x7fu) / 127.0f;
  float pitch_bias = (p_frac - 0.30f) * body_rad * (0.55f + 0.65f * miss_sev);
  *err_pitch = clampf_c(*err_pitch + pitch_bias, -0.35f, 0.35f);
  return true;
}

/* Close-quarters in-smoke blind-fire dispersion & intermittent firing hesitation.
   Returns true if firing was held this window due to smoke blindness, false if blind-spraying. */
bool combat_apply_smoke_dispersion(float *err_yaw, float *err_pitch, uint8_t *ready_flag,
                                   float dist, float smoke_factor, uint32_t seed_window) {
  if (!err_yaw || !err_pitch || !ready_flag) return false;
  float factor = clampf_c(smoke_factor, 0.20f, 3.00f);
  uint32_t h = cbt_hash32(seed_window ^ 0x51a07e11u);

  /* Intermittent hesitation inside smoke (scales with smoke_factor, up to 65% of windows at 300%). */
  uint32_t hold_pct = (factor >= 0.80f) ? (uint32_t)clampf_c(22.0f * factor, 0.0f, 65.0f) : 0u;
  if (hold_pct > 0u && ((h & 0xffffu) % 100u) < hold_pct) {
    *ready_flag = 0u;
    return true;
  }

  float body_rad = combat_body_half_rad(dist);
  float frac = (float)((h >> 16) & 0xffu) / 255.0f;
  float mult = (1.60f + 1.60f * factor) * (0.85f + 0.45f * frac);
  float min_yaw = clampf_c(body_rad * mult, 0.045f, 0.65f);
  float sign = (h & 0x1000000u) ? 1.0f : -1.0f;
  *err_yaw = sign * fmaxf(fabsf(*err_yaw), min_yaw);
  float p_frac = (float)((h >> 25) & 0x7fu) / 127.0f;
  *err_pitch = clampf_c((p_frac - 0.35f) * min_yaw * 0.55f, -0.38f, 0.38f);
  return false;
}

float combat_shock_time_sec(BotVibeRole vibe, unsigned min_ms, unsigned max_ms, uint32_t seed) {
  if (min_ms < 50u) min_ms = 50u;
  if (max_ms < min_ms) max_ms = min_ms;
  float lo = (float)min_ms;
  float hi = (float)max_ms;
  float span = hi - lo;

  float band_lo = lo;
  float band_hi = hi;
  if (vibe == VIBE_VETERAN) {
    band_lo = lo;
    band_hi = lo + span * 0.30f;
  } else if (vibe == VIBE_ROOKIE) {
    band_lo = lo + span * 0.70f;
    band_hi = hi;
  } else {
    band_lo = lo + span * 0.30f;
    band_hi = lo + span * 0.70f;
  }
  float u = (float)(cbt_hash32(seed) & 0xffffu) / 65535.0f;
  return (band_lo + (band_hi - band_lo) * u) / 1000.0f;
}

bool combat_clamp_turn_angles(float *yaw, float *pitch, float prev_yaw, float prev_pitch,
                              float max_deg_per_tick, uint8_t *fire_flag) {
  if (!yaw || !pitch) return false;
  if (max_deg_per_tick < 1.0f) max_deg_per_tick = 1.0f;
  const float max_rad = max_deg_per_tick * (3.14159265f / 180.0f);

  float dyaw = wrap_pi_c(*yaw - prev_yaw);
  float dpitch = *pitch - prev_pitch;
  bool clamped = false;
  bool large_snap = false;

  if (fabsf(dyaw) > max_rad) {
    if (fabsf(dyaw) > max_rad * 1.5f) large_snap = true;
    dyaw = (dyaw > 0.0f) ? max_rad : -max_rad;
    *yaw = norm_2pi_c(prev_yaw + dyaw);
    clamped = true;
  }
  if (fabsf(dpitch) > max_rad) {
    if (fabsf(dpitch) > max_rad * 1.5f) large_snap = true;
    dpitch = (dpitch > 0.0f) ? max_rad : -max_rad;
    *pitch = clampf_c(prev_pitch + dpitch, -1.4f, 1.4f);
    clamped = true;
  }
  if (large_snap && fire_flag && *fire_flag) {
    *fire_flag = 0u;
  }
  return clamped;
}

static bool ascii_contains_ci(const char *hay, const char *needle) {
  if (!hay || !needle || !*needle) return false;
  size_t nlen = strlen(needle);
  for (; *hay; ++hay) {
    size_t k = 0;
    while (k < nlen && hay[k]) {
      char a = hay[k];
      char b = needle[k];
      if (a >= 'A' && a <= 'Z') a = (char)(a + ('a' - 'A'));
      if (b >= 'A' && b <= 'Z') b = (char)(b + ('a' - 'A'));
      if (a != b) break;
      ++k;
    }
    if (k == nlen) return true;
  }
  return false;
}

/* Safely inspect human soldier's grenade slot (slot 6) for smoke grenade discharge. */
static void poll_human_smoke_throw(ULONGLONG now_ms) {
  if (!director_mod || !g_tweaks.enable_smoke_accuracy) return;
  Addr game = spot_ptr(director_mod + MOD_GAME_BASE);
  if (!game) return;
  Addr ctx = spot_ptr(game + GAME_CONTEXT);
  Addr pmgr = ctx ? spot_ptr(ctx + 0x68u) : 0;
  Addr plist = pmgr ? spot_ptr(pmgr + 0x2c0u) : 0;
  uint32_t pcount = pmgr ? spot_int(pmgr + 0x10u) : 0;
  if (!plist || pcount == UINT32_MAX || pcount > 256u) return;

  Addr local_id = spot_ptr(director_mod + MOD_LOCAL_ID);
  Addr human_soldier = 0;
  for (uint32_t i = 0; i < pcount; ++i) {
    Addr p = spot_ptr(plist + (Addr)i * 8u);
    if (!p) continue;
    uint64_t tag = 0;
    if (!spot_read(p + 0x38u, &tag, sizeof(tag))) continue;
    if ((tag & 0xffffffffffffff00ULL) == 0x4246314400000000ULL) continue;
    if (local_id && tag != (uint64_t)local_id) continue;
    Addr s = spot_ptr(p + 0x1d18u);
    if (s && spot_ptr(p + 0x1d58u) == s) {
      human_soldier = s;
    }
    break;
  }
  if (!human_soldier) {
    g_human_smoke.tracking = false;
    g_human_smoke.soldier = 0;
    return;
  }

  /* Follow 0xA4010 weapon chain: soldier+0x8E0 -> +0x7C0 -> slot 6 (+0x30) -> +0x288 -> +0x2F0. */
  Addr wcomp = spot_ptr(human_soldier + 0x8e0u);
  if (!wcomp || spot_ptr(wcomp) != game + 0x2c6c788u) return;
  Addr slots_beg = spot_ptr(wcomp + 0x7c0u);
  Addr slots_end = spot_ptr(wcomp + 0x7c8u);
  if (!slots_beg || slots_end < slots_beg + 0x38u || slots_end - slots_beg > 0x200u) return;
  Addr swep = spot_ptr(slots_beg + 0x30u);
  if (!swep || spot_ptr(swep) != game + 0x2c715e0u) return;
  Addr firing_holder = spot_ptr(swep + 0x288u);
  Addr firing = firing_holder ? spot_ptr(firing_holder + 0x2f0u) : 0;
  if (!firing || spot_ptr(firing) != game + 0x2dfe890u) return;

  /* Confirm grenade is smoke by inspecting firing data -> projectile/weapon asset name. */
  bool is_smoke = false;
  Addr fdata_wrap = spot_ptr(firing + 0x130u);
  Addr fdata = fdata_wrap ? spot_ptr(fdata_wrap + 0x10u) : 0;
  Addr pdata = fdata ? spot_ptr(fdata + 0xe0u) : 0;
  Addr name_candidates[2] = {
    pdata ? spot_ptr(pdata + 0x10u) : 0,
    fdata ? spot_ptr(fdata + 0x10u) : 0
  };
  for (int k = 0; k < 2 && !is_smoke; ++k) {
    if (!name_candidates[k]) continue;
    char buf[96];
    memset(buf, 0, sizeof(buf));
    if (spot_read(name_candidates[k], buf, sizeof(buf) - 1)) {
      buf[sizeof(buf) - 1] = '\0';
      if (ascii_contains_ci(buf, "smoke")) is_smoke = true;
    }
  }
  if (!is_smoke) {
    g_human_smoke.tracking = false;
    return;
  }

  int32_t clip = 0, reserve = 0;
  if (!spot_read(firing + 0x220u, &clip, sizeof(clip)) ||
      !spot_read(firing + 0x224u, &reserve, sizeof(reserve))) {
    return;
  }
  if (clip < 0) clip = 0;
  if (reserve < 0) reserve = 0;
  int32_t total = clip + reserve;

  if (!g_human_smoke.tracking || g_human_smoke.soldier != human_soldier) {
    g_human_smoke.soldier = human_soldier;
    g_human_smoke.prev_smoke_ammo = total;
    g_human_smoke.tracking = true;
    return;
  }

  if (total < g_human_smoke.prev_smoke_ammo) {
    /* Human just threw a smoke grenade! Project landing point using look pitch so nearby/foot
       throws reliably cover the player and close-quarters bots inside the cloud. */
    Addr tcomp = spot_ptr(human_soldier + 0x38u);
    float mat[16];
    memset(mat, 0, sizeof(mat));
    OrigTransformFn get_tf = (OrigTransformFn)(director_mod + MOD_FN_TRANSFORM);
    if (tcomp && get_tf(tcomp, 0xffu, mat)) {
      SpotVec pos = { mat[12], mat[13], mat[14] };
      float fx = mat[8], fy = mat[9], fz = mat[10];
      float flen = sqrtf(fx * fx + fz * fz);
      float throw_d = (fy < -0.25f) ? 2.0f : (fy < 0.05f) ? 6.5f : (fy < 0.25f) ? 9.0f : 14.0f;
      SpotVec land = pos;
      if (flen > 0.05f) {
        land.x += (fx / flen) * throw_d;
        land.z += (fz / flen) * throw_d;
      }
      combat_smoke_register(land, now_ms, 10.5f, 20000ULL);
    } else {
      OrigSoldierPosFn get_pos = (OrigSoldierPosFn)(director_mod + MOD_FN_SOLDIER_POS);
      SpotVec pos = {0, 0, 0};
      if (get_pos(human_soldier, &pos.x)) {
        combat_smoke_register(pos, now_ms, 10.5f, 20000ULL);
      }
    }
  }
  g_human_smoke.prev_smoke_ammo = total;
}

void combat_poll_fast_tick(ULONGLONG now_ms) {
  static ULONGLONG last_fast_ms = 0;
  if (!director_mod || !g_tweaks.enable_combat_realism || !g_tweaks.enable_smoke_accuracy) return;
  if (now_ms - last_fast_ms < 100ULL) return;
  last_fast_ms = now_ms;
  poll_human_smoke_throw(now_ms);
}

static void sync_bot_shots(uint32_t bot) {
  if (!director_mod || bot >= 256u) return;
  Addr p = spot_ptr(director_mod + MOD_ROSTER_PTRS + (Addr)bot * 8u);
  Addr soldier = p ? spot_ptr(p + 0x1d18u) : 0;
  BotLifeAcc *st = &g_life_acc[bot];

  uint32_t cur_rounds = spot_int(director_mod + MOD_COMBAT + (Addr)bot * 0x1f8u + 0x1c0u);
  if (cur_rounds == UINT32_MAX) cur_rounds = 0u;

  if (soldier != st->soldier) {
    st->soldier = soldier;
    st->shots = 0u;
    st->hits = 0u;
    st->prev_contact_rounds = cur_rounds;
    return;
  }
  if (!soldier) return;

  if (cur_rounds > st->prev_contact_rounds) {
    uint32_t delta = cur_rounds - st->prev_contact_rounds;
    if (delta > 8u) delta = 8u;
    st->shots += delta;
    for (uint32_t k = 0; k < delta; ++k) director_metric(DIR_STAT_COMBAT_SHOTS);
  }
  st->prev_contact_rounds = cur_rounds;
}

void combat_poll_tick(uint32_t generation, ULONGLONG now_ms) {
  if (!director_mod || !g_tweaks.enable_combat_realism) return;
  if (g_combat_gen != generation) {
    g_combat_gen = generation;
    memset(g_smokes, 0, sizeof(g_smokes));
    memset(g_life_acc, 0, sizeof(g_life_acc));
    memset(g_aim_hist, 0, sizeof(g_aim_hist));
    memset(&g_human_smoke, 0, sizeof(g_human_smoke));
    return;
  }

  /* Expire old smoke clouds cleanly. */
  for (int i = 0; i < COMBAT_MAX_SMOKES; ++i) {
    if (g_smokes[i].active && now_ms >= g_smokes[i].expires_ms) {
      g_smokes[i].active = false;
    }
  }

  poll_human_smoke_throw(now_ms);

  if (g_tweaks.enable_lifecycle_accuracy) {
    uint32_t roster_n = spot_int(director_mod + MOD_ROSTER_COUNT);
    if (roster_n != UINT32_MAX && roster_n <= 256u) {
      for (uint32_t i = 0; i < roster_n; ++i) {
        sync_bot_shots(i);
      }
    }
  }
}

void combat_record_bot_hit(uint32_t shooter_bot, int32_t victim) {
  if (shooter_bot >= 256u || victim == (int32_t)shooter_bot) return;
  g_life_acc[shooter_bot].hits++;
  director_metric(DIR_STAT_COMBAT_HITS);
}

/* Hook at 0x06AECC (CALL 0xC57E0 for "native_damage shooter=%d victim=%d amount=%.3f ...").
   All 16 x64 ABI slots are forwarded verbatim as uint64_t so varargs stack layout is 100% preserved. */
void director_hook_native_damage(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                                 uint64_t a5, uint64_t a6, uint64_t a7, uint64_t a8,
                                 uint64_t a9, uint64_t a10, uint64_t a11, uint64_t a12,
                                 uint64_t a13, uint64_t a14, uint64_t a15, uint64_t a16) {
  if (g_tweaks.enable_combat_realism && g_tweaks.enable_lifecycle_accuracy) {
    int32_t shooter = (int32_t)a2;
    int32_t victim = (int32_t)a3;
    double amount = 0.0;
    memcpy(&amount, &a4, sizeof(amount));
    uint64_t shooter_vehicle = a15;
    if (shooter >= 0 && shooter < 256 && shooter != victim && amount > 0.0 && shooter_vehicle == 0u) {
      combat_record_bot_hit((uint32_t)shooter, victim);
    }
  }
  OrigLog16Fn orig = (OrigLog16Fn)(director_mod + MOD_FN_LOG_ORIG);
  orig(a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15, a16);
}

static float class_target_accuracy(uint32_t cls) {
  switch (cls & 3u) {
    case 0u: return (float)g_tweaks.acc_assault_pct / 100.0f;
    case 1u: return (float)g_tweaks.acc_medic_pct / 100.0f;
    case 2u: return (float)g_tweaks.acc_support_pct / 100.0f;
    case 3u: return (float)g_tweaks.acc_scout_pct / 100.0f;
    default: return 0.25f;
  }
}

/* Called right AFTER orig 0x13B0E0 returns out_err = { err_yaw, err_pitch, uint8 ready_to_fire }. */
void combat_post_aim_error(uint32_t bot, void *state, Addr enemy_soldier, uint8_t visible,
                           float dist, float *out_err) {
  if (!director_mod || !g_tweaks.enable_combat_realism || bot >= 256u || !state || !out_err) {
    return;
  }
  uint8_t *ready_flag = (uint8_t *)(out_err + 2);

  /* 2.3 Shock time: delay first shot after target acquisition (veteran faster, rookie slower). */
  if (visible && *ready_flag) {
    float vis_sec = 0.0f;
    spot_read((Addr)state + 0x14u, &vis_sec, sizeof(vis_sec));
    BotVibeRole vibe = squad_get_bot_vibe(bot);
    uint32_t seed = bot * 2654435761u ^ (uint32_t)(enemy_soldier >> 4);
    float shock_s = combat_shock_time_sec(vibe, g_tweaks.shock_time_min_ms,
                                          g_tweaks.shock_time_max_ms, seed);
    if (vis_sec < shock_s) {
      *ready_flag = 0u;
      director_metric(DIR_STAT_SHOCK_HOLD);
    }
  }

  /* 2.2 Lifecycle accuracy controller: steer per-life hit rate toward class target with Miss Halo. */
  ULONGLONG now = proxy_now_ms();
  uint32_t win = (uint32_t)(now / 450ULL);
  if (g_tweaks.enable_lifecycle_accuracy) {
    sync_bot_shots(bot);
    uint32_t cls = spot_int(director_mod + MOD_KIT_CLASSES + (Addr)bot * 4u);
    BotVibeRole vibe = squad_get_bot_vibe(bot);
    float target_acc = class_target_accuracy(cls < 4u ? cls : 0u);
    if (vibe == VIBE_ROOKIE) target_acc *= (float)g_tweaks.rookie_acc_factor_pct / 100.0f;
    else if (vibe == VIBE_VETERAN) target_acc *= (float)g_tweaks.veteran_acc_factor_pct / 100.0f;
    else target_acc *= (float)g_tweaks.regular_acc_factor_pct / 100.0f;
    if (target_acc > 0.90f) target_acc = 0.90f;
    if (target_acc < 0.01f) target_acc = 0.01f;
    uint32_t acc_seed = (bot * 7919u) ^ (win * 104729u) ^ (g_life_acc[bot].shots * 31u);
    combat_shape_lifecycle_error(&out_err[0], &out_err[1], dist,
                                 g_life_acc[bot].shots, g_life_acc[bot].hits,
                                 target_acc, acc_seed);
  }

  /* 2.1 Smoke accuracy penalty & >hold_fire_m hold-fire (with close-quarters blind spray). */
  if (g_tweaks.enable_smoke_accuracy && visible && enemy_soldier) {
    Addr player = spot_ptr(director_mod + MOD_ROSTER_PTRS + (Addr)bot * 8u);
    Addr my_soldier = player ? spot_ptr(player + 0x1d18u) : 0;
    if (my_soldier) {
      OrigSoldierPosFn get_pos = (OrigSoldierPosFn)(director_mod + MOD_FN_SOLDIER_POS);
      SpotVec sp = {0, 0, 0}, tp = {0, 0, 0};
      if (get_pos(my_soldier, &sp.x) && get_pos(enemy_soldier, &tp.x)) {
        SmokeEval se = combat_eval_smoke(sp, tp, now);
        if (se.in_smoke) {
          float factor = (float)g_tweaks.smoke_accuracy_factor_pct / 100.0f;
          if (se.hold_fire || dist > (float)g_tweaks.smoke_hold_fire_m) {
            out_err[0] *= se.error_mult * factor;
            out_err[1] *= se.error_mult * factor;
            *ready_flag = 0u;
            director_metric(DIR_STAT_SMOKE_HOLD_FIRE);
          } else {
            uint32_t smk_seed = (bot * 13159u) ^ ((uint32_t)(now / 350ULL) * 2654435761u);
            if (combat_apply_smoke_dispersion(&out_err[0], &out_err[1], ready_flag,
                                              dist, factor, smk_seed)) {
              director_metric(DIR_STAT_SMOKE_HOLD_FIRE);
            } else {
              director_metric(DIR_STAT_SMOKE_PENALTY);
            }
          }
        }
      }
    }
  }
}

/* 2.4 Crosshair max turn-rate clamp called at the end of director_hook_bipod_input (0x133FC8). */
void combat_apply_turn_clamp(uint32_t bot, Addr soldier, BotInputCmd *cmd) {
  if (!g_tweaks.enable_combat_realism || bot >= 256u || !soldier || !cmd) return;
  BotAimHistory *h = &g_aim_hist[bot];
  if (!h->valid || h->soldier != soldier) {
    h->soldier = soldier;
    h->prev_yaw = cmd->yaw;
    h->prev_pitch = cmd->pitch;
    h->valid = true;
    return;
  }
  if (combat_clamp_turn_angles(&cmd->yaw, &cmd->pitch, h->prev_yaw, h->prev_pitch,
                               (float)g_tweaks.max_turn_deg_per_tick, &cmd->fire)) {
    director_metric(DIR_STAT_TURN_CLAMPED);
  }
  h->prev_yaw = cmd->yaw;
  h->prev_pitch = cmd->pitch;
}
