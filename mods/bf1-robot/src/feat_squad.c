// Features: G3-1 Delayed intra-squad event propagation (<=15s) &
//           G3-2 Idle non-vehicle squad leader investigates squadmate death
#include "proxy_internal.h"

typedef uint8_t (*OrigSoldierPosFn)(Addr soldier, float *out_xyz);
typedef uint8_t (*OrigReachableFn)(uint32_t bot, const float *xyz);

typedef struct {
  uint8_t team;
  uint8_t squad_id;
  uint8_t alive;
  Addr soldier;
  SpotVec last_pos;
} SquadBotSnap;

typedef struct {
  bool active;
  SpotVec target;
  ULONGLONG expires_ms;
  uint32_t serial;
} SquadInvestigateTask;

typedef struct {
  ULONGLONG until_ms;
  SpotVec flee_target;
  uint32_t serial;
  ULONGLONG cooldown_until_ms;
} RookiePanicState;

static uint32_t g_sq_generation = UINT32_MAX;
static SquadBotSnap g_sq_bots[256];
static int16_t g_sq_leader[3][33];
static BotVibeRole g_sq_vibe[256];
static RookiePanicState g_sq_panic[256];
static SquadEventQueue g_sq_queue;
static SquadInvestigateTask g_sq_investigate[256];
static uint32_t g_sq_nav_serial = 1;

static uint32_t sq_hash32(uint32_t x) {
  x ^= x >> 16;
  x *= 0x7feb352du;
  x ^= x >> 15;
  x *= 0x846ca68bu;
  x ^= x >> 16;
  return x;
}

BotVibeRole squad_assign_vibe_pct(bool is_leader, uint32_t generation, uint32_t team,
                                  uint32_t squad_id, uint32_t bot,
                                  uint32_t rookie_pct, uint32_t veteran_pct) {
  if (is_leader) {
    return VIBE_VETERAN;
  }
  if (rookie_pct > 100u) rookie_pct = 100u;
  if (veteran_pct > 100u) veteran_pct = 100u;
  if (rookie_pct + veteran_pct > 100u) veteran_pct = 100u - rookie_pct;

  uint32_t sq_seed = sq_hash32((generation * 131u) ^ (team * 977u) ^ (squad_id * 31337u));
  /* Small per-squad personality variance (+-5%) while respecting 0% and 100% hard boundaries. */
  uint32_t eff_rookie = rookie_pct;
  if (rookie_pct > 5u && rookie_pct < 95u) {
    int32_t jitter = (int32_t)(sq_seed % 11u) - 5;
    int32_t val = (int32_t)rookie_pct + jitter;
    if (val < 0) val = 0;
    if (val > 100) val = 100;
    eff_rookie = (uint32_t)val;
  }
  uint32_t eff_vet = veteran_pct;
  if (eff_rookie + eff_vet > 100u) eff_vet = 100u - eff_rookie;

  uint32_t bot_roll = sq_hash32(sq_seed ^ (bot * 2654435761u)) % 100u;
  if (bot_roll < eff_rookie) return VIBE_ROOKIE;
  if (bot_roll < eff_rookie + eff_vet) return VIBE_VETERAN;
  return VIBE_REGULAR;
}

BotVibeRole squad_assign_vibe(bool is_leader, uint32_t generation, uint32_t team,
                              uint32_t squad_id, uint32_t bot) {
  uint32_t sq_seed = sq_hash32((generation * 131u) ^ (team * 977u) ^ (squad_id * 31337u));
  if (is_leader) {
    uint32_t ldr_roll = sq_hash32(sq_seed ^ (bot * 2654435761u)) % 100u;
    return (ldr_roll < 35u) ? VIBE_VETERAN : VIBE_REGULAR;
  }
  uint32_t rookie_pct = 30u + (sq_seed % 26u);
  uint32_t bot_roll = sq_hash32(sq_seed ^ (bot * 2654435761u)) % 100u;
  return (bot_roll < rookie_pct) ? VIBE_ROOKIE : VIBE_REGULAR;
}

float squad_vibe_aim_scale(BotVibeRole role, bool is_panicking) {
  if (is_panicking) return 2.60f;
  if (role == VIBE_VETERAN) return 0.68f;
  if (role == VIBE_ROOKIE) return 1.55f;
  return 1.00f;
}

bool squad_apply_vibe_input_pct(BotInputCmd *cmd, BotVibeRole role, bool is_panicking,
                                bool in_contact, uint64_t tick, uint32_t bot,
                                uint32_t panic_fire_pct) {
  if (!cmd) return false;
  if (panic_fire_pct > 50u) panic_fire_pct = 50u;
  if (is_panicking) {
    /* Panicked rookie: sprint while fleeing, with configurable chance of wild erratic bursts. */
    uint32_t window = (uint32_t)(tick / 12u);
    uint32_t roll = sq_hash32(window * 7919u ^ (bot * 104729u)) % 100u;
    if (panic_fire_pct > 0u && roll < panic_fire_pct && !cmd->reload) {
      float jy = ((float)((sq_hash32(window ^ bot) & 0xffu)) / 255.0f - 0.5f) * 0.90f;
      float jp = ((float)((sq_hash32(window + bot * 3u) & 0xffu)) / 255.0f - 0.5f) * 0.40f;
      cmd->yaw += jy;
      if (cmd->yaw < 0.0f) cmd->yaw += 6.28318530f;
      if (cmd->yaw >= 6.28318530f) cmd->yaw -= 6.28318530f;
      cmd->pitch += jp;
      if (cmd->pitch > 1.2f) cmd->pitch = 1.2f;
      if (cmd->pitch < -1.2f) cmd->pitch = -1.2f;
      cmd->fire = 1u;
      cmd->zoom_ads = 0u;
      cmd->sprint = 0u;
      return true;
    }
    if (cmd->move_forward > 0.1f && !cmd->reload) {
      cmd->move_forward = 1.0f;
      cmd->sprint = 1u;
      cmd->zoom_ads = 0u;
    }
    return false;
  }

  if (role == VIBE_ROOKIE && in_contact && cmd->move_forward > 0.0f) {
    cmd->move_forward *= 0.78f;
  } else if (role == VIBE_VETERAN && !cmd->fire && !cmd->reload && cmd->move_forward > 0.3f) {
    cmd->move_forward = fminf(1.0f, cmd->move_forward * 1.15f);
    if (cmd->move_forward > 0.55f) cmd->sprint = 1u;
  }
  return false;
}

bool squad_apply_vibe_input(BotInputCmd *cmd, BotVibeRole role, bool is_panicking,
                            bool in_contact, uint64_t tick, uint32_t bot) {
  return squad_apply_vibe_input_pct(cmd, role, is_panicking, in_contact, tick, bot, 8u);
}

BotVibeRole squad_get_bot_vibe(uint32_t bot) {
  if (bot >= 256u || !g_tweaks.enable_squad_vibe) return VIBE_REGULAR;
  return g_sq_vibe[bot];
}

bool squad_bot_is_panicking(uint32_t bot, ULONGLONG now_ms) {
  if (bot >= 256u || !g_tweaks.enable_squad_vibe) return false;
  return g_sq_vibe[bot] == VIBE_ROOKIE && g_sq_panic[bot].until_ms > now_ms;
}

static SpotVec compute_panic_flee_target(SpotVec my_pos, SpotVec threat_pos, uint32_t seed) {
  float dx = my_pos.x - threat_pos.x;
  float dz = my_pos.z - threat_pos.z;
  float len = sqrtf(dx * dx + dz * dz);
  float base_ang = (len > 1.0f) ? atan2f(dz, dx)
                                : ((float)(sq_hash32(seed) % 360u) * (3.14159265f / 180.0f));
  /* Scatter angle +-55 degrees so panicked rookies bolt in different directions. */
  float spread = ((float)(sq_hash32(seed ^ 0x55aau) % 111u) - 55.0f) * (3.14159265f / 180.0f);
  float dist = 35.0f + (float)(sq_hash32(seed ^ 0xaa55u) % 21u);
  SpotVec out = {
    my_pos.x + cosf(base_ang + spread) * dist,
    my_pos.y,
    my_pos.z + sinf(base_ang + spread) * dist
  };
  return out;
}

uint32_t squad_event_delay_ms(SquadEventKind kind, float dist_m, uint32_t max_delay_ms,
                              uint32_t seed) {
  if (max_delay_ms < 1000u) max_delay_ms = 1000u;
  if (max_delay_ms > 15000u) max_delay_ms = 15000u;

  uint32_t base = max_delay_ms / 4u;
  if (base < 500u) base = 500u;
  if (base > 2500u) base = 2500u;
  uint32_t span = (max_delay_ms > base) ? (max_delay_ms - base) : 0u;
  if (kind == SQ_EVT_HELP_SUPPLY) {
    /* Downed / supply calls use a shorter, responsive delay (<= half of max_delay_ms, cap 4.5s). */
    uint32_t cap = max_delay_ms / 2u;
    if (cap > 4500u) cap = 4500u;
    if (cap < 800u) cap = 800u;
    uint32_t lo = cap / 2u;
    if (lo < 500u) lo = 500u;
    if (cap <= lo) return cap;
    return lo + ((seed * 2654435761u) % (cap - lo + 1u));
  }
  if (kind == SQ_EVT_ORDER) {
    uint32_t cap = max_delay_ms < 4000u ? max_delay_ms : 4000u;
    uint32_t lo = cap / 3u;
    if (lo < 400u) lo = 400u;
    if (cap <= lo) return cap;
    return lo + ((seed * 2654435761u) % (cap - lo + 1u));
  }

  /* Kill / leader-killed propagation scales naturally with distance + jitter, strictly <= max_delay_ms. */
  float norm = dist_m / 80.0f;
  if (norm < 0.0f) norm = 0.0f;
  if (norm > 1.0f) norm = 1.0f;
  uint32_t dist_part = (uint32_t)(norm * (float)(span * 6u / 10u));
  uint32_t jitter_span = span - dist_part;
  uint32_t jitter = jitter_span ? ((seed * 2654435761u) % (jitter_span + 1u)) : 0u;
  uint32_t total = base + dist_part + jitter;
  if (total > max_delay_ms) total = max_delay_ms;
  return total;
}

bool squad_queue_push(SquadEventQueue *q, const SquadEvent *ev) {
  if (!q || !ev) return false;
  if (q->count >= SQUAD_EVENT_QUEUE_CAP) {
    /* Drop oldest event to keep ring fresh under heavy casualties. */
    memmove(&q->items[0], &q->items[1], (SQUAD_EVENT_QUEUE_CAP - 1u) * sizeof(SquadEvent));
    q->count = SQUAD_EVENT_QUEUE_CAP - 1u;
  }
  q->items[q->count++] = *ev;
  return true;
}

unsigned squad_queue_pop_ready(SquadEventQueue *q, ULONGLONG now_ms, SquadEvent *out,
                               unsigned max_out) {
  if (!q || !out || max_out == 0u) return 0u;
  unsigned delivered = 0u;
  unsigned write = 0u;
  for (unsigned i = 0; i < q->count; ++i) {
    if (delivered < max_out && q->items[i].deliver_at_ms <= now_ms) {
      out[delivered++] = q->items[i];
    } else {
      q->items[write++] = q->items[i];
    }
  }
  q->count = write;
  return delivered;
}

bool squad_leader_can_investigate(bool is_alive, bool in_vehicle, bool in_combat, bool in_revive,
                                  float dist_m) {
  if (!is_alive || in_vehicle || in_combat || in_revive) return false;
  return dist_m >= 8.0f && dist_m <= 85.0f;
}

static bool bot_is_in_vehicle(Addr player, Addr soldier) {
  if (!player || !soldier) return true;
  return spot_ptr(player + 0x1d58u) != soldier;
}

static bool bot_is_in_combat(uint32_t bot, uint64_t tick) {
  Addr combat = director_mod + MOD_COMBAT + (Addr)bot * 0x1f8u;
  uint8_t has_los = 0;
  spot_read(combat + 0x5cu, &has_los, 1);
  if (has_los) return true;
  uint64_t last_seen = 0;
  spot_read(combat + 0x50u, &last_seen, sizeof(last_seen));
  return last_seen != 0 && tick >= last_seen && (tick - last_seen) < 180u;
}

static bool bot_is_in_revive(uint32_t bot) {
  uint32_t kind = spot_int(director_mod + MOD_SUPPORT_TABLE + (Addr)bot * 0x478u + 0x18u);
  uint32_t stage = spot_int(director_mod + MOD_SUPPORT_TABLE + (Addr)bot * 0x478u + 0x20u);
  return kind == 1u && stage < 3u;
}

static void squad_reset_all(uint32_t generation) {
  g_sq_generation = generation;
  memset(g_sq_bots, 0, sizeof(g_sq_bots));
  memset(g_sq_vibe, 0, sizeof(g_sq_vibe));
  memset(g_sq_panic, 0, sizeof(g_sq_panic));
  memset(&g_sq_queue, 0, sizeof(g_sq_queue));
  memset(g_sq_investigate, 0, sizeof(g_sq_investigate));
  for (int t = 0; t < 3; ++t) {
    for (int s = 0; s < 33; ++s) g_sq_leader[t][s] = -1;
  }
}

void squad_notify_help_event(uint32_t bot, SpotVec pos) {
  if (!director_mod || !g_tweaks.enable_squad_delayed_info || bot >= 256u) return;
  uint8_t team = g_sq_bots[bot].team;
  uint8_t sq = g_sq_bots[bot].squad_id;
  if ((team != 1u && team != 2u) || sq == 0u || sq > 32u) return;

  ULONGLONG now = proxy_now_ms();
  uint32_t delay = squad_event_delay_ms(SQ_EVT_HELP_SUPPLY, 20.0f,
                                        g_tweaks.squad_info_max_delay_ms,
                                        bot ^ (uint32_t)now);
  SquadEvent ev = {
    .kind = SQ_EVT_HELP_SUPPLY,
    .team = team,
    .squad_id = sq,
    .source_bot = (uint16_t)bot,
    .pos = pos,
    .created_ms = now,
    .deliver_at_ms = now + (ULONGLONG)delay
  };
  if (squad_queue_push(&g_sq_queue, &ev)) {
    director_metric(DIR_STAT_SQ_EVT_QUEUED);
  }
}

void squad_poll_tick(uint32_t generation, ULONGLONG now_ms) {
  if (!director_mod || (!g_tweaks.enable_squad_delayed_info && !g_tweaks.enable_squad_vibe)) return;
  if (g_sq_generation != generation) {
    squad_reset_all(generation);
  }

  uint32_t roster_n = spot_int(director_mod + MOD_ROSTER_COUNT);
  Addr game = spot_ptr(director_mod + MOD_GAME_BASE);
  if (roster_n == UINT32_MAX || roster_n > 256u || !game) return;

  uint64_t tick = 0;
  spot_read(director_mod + MOD_TICK, &tick, sizeof(tick));
  OrigSoldierPosFn get_pos = (OrigSoldierPosFn)(director_mod + MOD_FN_SOLDIER_POS);

  /* 1. Snapshot squad membership, alive status, and detect squadmate/leader deaths. */
  for (uint32_t i = 0; i < roster_n; ++i) {
    Addr p = spot_ptr(director_mod + MOD_ROSTER_PTRS + (Addr)i * 8u);
    uint8_t alive = 0;
    uint32_t team = 0, sq = 0;
    Addr soldier = 0;
    SpotVec pos = g_sq_bots[i].last_pos;
    if (p) {
      team = spot_int(p + 0x1c34u);
      if (team == 1u || team == 2u) {
        sq = director_read_squad_id(p, i);
        if (sq > 32u) sq = ((i / 5u) % 32u) + 1u;
      }
      soldier = spot_ptr(p + 0x1d18u);
      Addr hp_c = soldier ? spot_ptr(soldier + 0x210u) : 0;
      float hp = 0.0f;
      if (hp_c && spot_ptr(hp_c) == game + SOLDIER_HP_VT &&
          spot_read(hp_c + 0x20u, &hp, sizeof(hp)) && hp > 0.0f) {
        alive = 1u;
        get_pos(soldier, &pos.x);
      }
    }

    bool was_alive = (g_sq_bots[i].alive != 0u);
    uint8_t prev_team = g_sq_bots[i].team;
    uint8_t prev_sq = g_sq_bots[i].squad_id;

    if (was_alive && !alive && (prev_team == 1u || prev_team == 2u) &&
        prev_sq >= 1u && prev_sq <= 32u) {
      int16_t cur_ldr = g_sq_leader[prev_team][prev_sq];
      SquadEventKind kind = (cur_ldr == (int16_t)i) ? SQ_EVT_LEADER_KILLED : SQ_EVT_MATE_KILLED;
      float ref_dist = 35.0f;
      if (cur_ldr >= 0 && cur_ldr < (int16_t)roster_n && cur_ldr != (int16_t)i &&
          g_sq_bots[cur_ldr].alive) {
        ref_dist = sqrtf(distance_xz2(g_sq_bots[cur_ldr].last_pos, g_sq_bots[i].last_pos));
      }
      uint32_t delay = g_tweaks.enable_squad_delayed_info
        ? squad_event_delay_ms(kind, ref_dist, g_tweaks.squad_info_max_delay_ms, i ^ (uint32_t)tick)
        : 0u;
      SquadEvent ev = {
        .kind = kind,
        .team = prev_team,
        .squad_id = prev_sq,
        .source_bot = (uint16_t)i,
        .pos = g_sq_bots[i].last_pos,
        .created_ms = now_ms,
        .deliver_at_ms = now_ms + (ULONGLONG)delay
      };
      if (squad_queue_push(&g_sq_queue, &ev)) {
        director_metric(DIR_STAT_SQ_EVT_QUEUED);
      }
      if (cur_ldr == (int16_t)i) {
        g_sq_leader[prev_team][prev_sq] = -1;
      }
      g_sq_investigate[i].active = false;
      g_sq_panic[i].until_ms = 0;
    }

    g_sq_bots[i].team = (uint8_t)team;
    g_sq_bots[i].squad_id = (uint8_t)sq;
    g_sq_bots[i].alive = alive;
    g_sq_bots[i].soldier = soldier;
    g_sq_bots[i].last_pos = pos;
  }

  /* 2. Maintain a living squad leader per active squad. */
  for (int t = 1; t <= 2; ++t) {
    for (int s = 1; s <= 32; ++s) {
      int16_t ldr = g_sq_leader[t][s];
      if (ldr >= 0 && ldr < (int16_t)roster_n &&
          g_sq_bots[ldr].alive && g_sq_bots[ldr].team == (uint8_t)t &&
          g_sq_bots[ldr].squad_id == (uint8_t)s) {
        continue;
      }
      g_sq_leader[t][s] = -1;
      for (uint32_t i = 0; i < roster_n; ++i) {
        if (g_sq_bots[i].alive && g_sq_bots[i].team == (uint8_t)t &&
            g_sq_bots[i].squad_id == (uint8_t)s) {
          g_sq_leader[t][s] = (int16_t)i;
          break;
        }
      }
    }
  }

  /* 2b. Assign squad_vibe roles (G4-1): leader = veteran, others = randomized regular/rookie. */
  if (g_tweaks.enable_squad_vibe) {
    for (uint32_t i = 0; i < roster_n; ++i) {
      uint8_t t = g_sq_bots[i].team;
      uint8_t s = g_sq_bots[i].squad_id;
      if ((t == 1u || t == 2u) && s >= 1u && s <= 32u) {
        bool is_ldr = (g_sq_leader[t][s] == (int16_t)i);
        g_sq_vibe[i] = squad_assign_vibe_pct(is_ldr, generation, t, s, i,
                                             g_tweaks.squad_rookie_pct,
                                             g_tweaks.squad_veteran_pct);
      } else {
        g_sq_vibe[i] = VIBE_REGULAR;
      }
    }
  }

  /* 3. Deliver matured squad events -> G3-2 leader investigation & G4-2 rookie panic. */
  SquadEvent ready[16];
  unsigned nready = squad_queue_pop_ready(&g_sq_queue, now_ms, ready, 16u);
  for (unsigned k = 0; k < nready; ++k) {
    director_metric(DIR_STAT_SQ_EVT_DELIVERED);
    const SquadEvent *ev = &ready[k];
    if ((ev->team != 1u && ev->team != 2u) || ev->squad_id < 1u || ev->squad_id > 32u) continue;

    /* G4-2: Squad leader killed -> panic for nearby (<=65m witness range) ROOKIES in THIS squad ONLY. */
    if (ev->kind == SQ_EVT_LEADER_KILLED && g_tweaks.enable_squad_vibe) {
      ULONGLONG panic_dur = (ULONGLONG)g_tweaks.rookie_panic_duration_s * 1000ULL;
      for (uint32_t i = 0; i < roster_n; ++i) {
        if (i == ev->source_bot || !g_sq_bots[i].alive) continue;
        if (g_sq_bots[i].team != ev->team || g_sq_bots[i].squad_id != ev->squad_id) continue;
        if (g_sq_vibe[i] != VIBE_ROOKIE) continue;
        if (distance_xz2(g_sq_bots[i].last_pos, ev->pos) > 65.0f * 65.0f) continue;
        if (now_ms < g_sq_panic[i].cooldown_until_ms) continue;
        g_sq_panic[i].until_ms = now_ms + panic_dur;
        g_sq_panic[i].cooldown_until_ms = now_ms + panic_dur + (ULONGLONG)g_tweaks.rookie_panic_cooldown_s * 1000ULL;
        g_sq_panic[i].flee_target = compute_panic_flee_target(g_sq_bots[i].last_pos, ev->pos,
                                                              i ^ (uint32_t)now_ms);
        g_sq_panic[i].serial = ++g_sq_nav_serial;
        director_metric(DIR_STAT_ROOKIE_PANIC_TRIGGERS);
      }
      continue;
    }

    if (ev->kind != SQ_EVT_MATE_KILLED || !g_tweaks.enable_squad_delayed_info) continue;

    int16_t ldr = g_sq_leader[ev->team][ev->squad_id];
    if (ldr < 0 || ldr >= (int16_t)roster_n || ldr == (int16_t)ev->source_bot) continue;
    uint32_t lbot = (uint32_t)ldr;
    if (!g_sq_bots[lbot].alive || g_sq_investigate[lbot].active) continue;

    Addr lp = spot_ptr(director_mod + MOD_ROSTER_PTRS + (Addr)lbot * 8u);
    Addr ls = g_sq_bots[lbot].soldier;
    bool in_veh = bot_is_in_vehicle(lp, ls);
    bool in_cbt = bot_is_in_combat(lbot, tick);
    bool in_rev = bot_is_in_revive(lbot);
    float dist = sqrtf(distance_xz2(g_sq_bots[lbot].last_pos, ev->pos));

    if (squad_leader_can_investigate(true, in_veh, in_cbt, in_rev, dist)) {
      g_sq_investigate[lbot].active = true;
      g_sq_investigate[lbot].target = ev->pos;
      g_sq_investigate[lbot].expires_ms = now_ms + 25000ULL;
      g_sq_investigate[lbot].serial = ++g_sq_nav_serial;
      director_metric(DIR_STAT_SQ_LEADER_INVESTIGATE);
    }
  }

  /* 4. Expire / cancel active investigation tasks upon arrival, combat, vehicle entry, or timeout. */
  for (uint32_t i = 0; i < roster_n; ++i) {
    SquadInvestigateTask *t = &g_sq_investigate[i];
    if (!t->active) continue;
    if (!g_sq_bots[i].alive || now_ms >= t->expires_ms) {
      t->active = false;
      continue;
    }
    Addr p = spot_ptr(director_mod + MOD_ROSTER_PTRS + (Addr)i * 8u);
    if (bot_is_in_vehicle(p, g_sq_bots[i].soldier) || bot_is_in_combat(i, tick) ||
        bot_is_in_revive(i) || distance_xz2(g_sq_bots[i].last_pos, t->target) <= 4.5f * 4.5f) {
      t->active = false;
    }
  }
}

uint8_t squad_query_custom_nav(uint32_t bot, SpotVec my_pos, float *out_xyz,
                               uint32_t *out_serial) {
  if (!director_mod || bot >= 256u || !out_xyz || !out_serial) {
    return 0;
  }

  ULONGLONG now = proxy_now_ms();
  OrigReachableFn reachable = (OrigReachableFn)(director_mod + MOD_FN_REACHABLE);

  /* Highest squad nav priority (G4-2): Panicked rookie fleeing aimlessly away from danger. */
  if (g_tweaks.enable_squad_vibe && squad_bot_is_panicking(bot, now)) {
    RookiePanicState *ps = &g_sq_panic[bot];
    if (distance_xz2(my_pos, ps->flee_target) <= 6.0f * 6.0f || !reachable(bot, &ps->flee_target.x)) {
      ps->flee_target = compute_panic_flee_target(my_pos, ps->flee_target,
                                                  bot ^ (uint32_t)now ^ ps->serial);
      ps->serial = ++g_sq_nav_serial;
    }
    if (reachable(bot, &ps->flee_target.x)) {
      out_xyz[0] = ps->flee_target.x;
      out_xyz[1] = ps->flee_target.y;
      out_xyz[2] = ps->flee_target.z;
      *out_serial = (ps->serial & 0x0fffffffu) | 0x10000000u;
      return 1;
    }
  }

  if (!g_tweaks.enable_squad_delayed_info) return 0;
  SquadInvestigateTask *t = &g_sq_investigate[bot];
  if (!t->active) return 0;

  if (now >= t->expires_ms || distance_xz2(my_pos, t->target) <= 4.5f * 4.5f) {
    t->active = false;
    return 0;
  }

  if (!reachable(bot, &t->target.x)) {
    t->active = false;
    return 0;
  }

  out_xyz[0] = t->target.x;
  out_xyz[1] = t->target.y;
  out_xyz[2] = t->target.z;
  *out_serial = (t->serial & 0x0fffffffu) | 0x10000000u;
  return 1;
}
