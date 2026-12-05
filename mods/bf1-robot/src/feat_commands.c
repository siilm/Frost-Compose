// Features: G2-1 Player ammo/medic request (<=2 nearest matching-class bots respond) &
//           G2-3 Player attack/retreat/support command (priority for nearby non-engaged friendlies)
#include "proxy_internal.h"

typedef uint8_t (*OrigChatCmdFn)(void *ctx, Addr mgr, const char *text);
typedef uint8_t (*OrigSoldierPosFn)(Addr soldier, float *out_xyz);
typedef uint8_t (*OrigReachableFn)(uint32_t bot, const float *xyz);
typedef uint8_t (*OrigEquipClassifyFn)(Addr soldier, uint64_t bot, uint32_t slot, void *out_info);

typedef struct {
  bool active;
  PlayerCmdKind kind;
  SpotVec target;
  ULONGLONG expires_ms;
  uint32_t serial;
} BotCmdTask;

static uint32_t g_cmd_generation = UINT32_MAX;
static BotCmdTask g_cmd_tasks[256];
static uint32_t g_cmd_serial = 1;

static char ascii_lower(char c) {
  return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

static bool token_ieq(const char *tok, size_t len, const char *lit) {
  if (strlen(lit) != len) return false;
  for (size_t i = 0; i < len; ++i) {
    if (ascii_lower(tok[i]) != lit[i]) return false;
  }
  return true;
}

static bool str_ieq(const char *a, const char *b) {
  while (*a && *b) {
    if (ascii_lower(*a) != ascii_lower(*b)) return false;
    ++a;
    ++b;
  }
  return *a == '\0' && *b == '\0';
}

bool player_cmd_is_commorose(const char *text) {
  if (!text) return false;
  while (*text == ' ' || *text == '\t') ++text;
  return strlen(text) >= 8 &&
         ascii_lower(text[0]) == 'i' && ascii_lower(text[1]) == 'd' && text[2] == '_' &&
         ascii_lower(text[3]) == 'c' && ascii_lower(text[4]) == 'h' &&
         ascii_lower(text[5]) == 'a' && ascii_lower(text[6]) == 't' && text[7] == '_';
}

PlayerCmdKind player_cmd_parse(const char *text) {
  if (!text) return PCMD_NONE;
  while (*text == ' ' || *text == '\t') ++text;
  if (!*text) return PCMD_NONE;

  /* Language-independent Frostbite Commo Rose IDs (BF1 server chat payload). */
  if (player_cmd_is_commorose(text)) {
    char tok[64];
    size_t n = 0;
    while (text[n] && text[n] != ' ' && text[n] != '\t' &&
           text[n] != '\r' && text[n] != '\n' && n + 1 < sizeof(tok)) {
      tok[n] = text[n];
      ++n;
    }
    tok[n] = '\0';
    if (str_ieq(tok, "ID_CHAT_REQUEST_MEDIC") || str_ieq(tok, "ID_CHAT_NEED_MEDIC"))
      return PCMD_MEDIC;
    if (str_ieq(tok, "ID_CHAT_REQUEST_AMMO") || str_ieq(tok, "ID_CHAT_NEED_AMMO"))
      return PCMD_AMMO;
    if (str_ieq(tok, "ID_CHAT_GOGOGO") || str_ieq(tok, "ID_CHAT_ATTACK") ||
        str_ieq(tok, "ID_CHAT_ATTACK_DEFEND") || str_ieq(tok, "ID_CHAT_ATTACK_OBJECTIVE") ||
        str_ieq(tok, "ID_CHAT_DEFEND_OBJECTIVE"))
      return PCMD_ATTACK;
    if (str_ieq(tok, "ID_CHAT_NEED_BACKUP") || str_ieq(tok, "ID_CHAT_FOLLOW_ME") ||
        str_ieq(tok, "ID_CHAT_REQUEST_BACKUP"))
      return PCMD_SUPPORT;
    if (str_ieq(tok, "ID_CHAT_RETREAT") || str_ieq(tok, "ID_CHAT_FALL_BACK"))
      return PCMD_RETREAT;
    return PCMD_NONE;
  }

  if (*text != '!' && *text != '/') return PCMD_NONE;
  ++text;
  size_t len = 0;
  while (text[len] && text[len] != ' ' && text[len] != '\t' &&
         text[len] != '\r' && text[len] != '\n') {
    ++len;
  }
  if (len == 0) return PCMD_NONE;

  if (token_ieq(text, len, "medic") || token_ieq(text, len, "heal") || token_ieq(text, len, "m"))
    return PCMD_MEDIC;
  if (token_ieq(text, len, "ammo") || token_ieq(text, len, "a"))
    return PCMD_AMMO;
  if (token_ieq(text, len, "attack") || token_ieq(text, len, "go") || token_ieq(text, len, "push"))
    return PCMD_ATTACK;
  if (token_ieq(text, len, "retreat") || token_ieq(text, len, "back") || token_ieq(text, len, "fall"))
    return PCMD_RETREAT;
  if (token_ieq(text, len, "support") || token_ieq(text, len, "rally") ||
      token_ieq(text, len, "follow") || token_ieq(text, len, "help"))
    return PCMD_SUPPORT;
  return PCMD_NONE;
}

unsigned player_cmd_select_responders(const CmdCandidate *cands, unsigned count,
                                      PlayerCmdKind kind, uint32_t *out_bots, unsigned max_out) {
  if (!cands || !out_bots || count == 0u || max_out == 0u || kind == PCMD_NONE) return 0u;

  bool is_supply = (kind == PCMD_MEDIC || kind == PCMD_AMMO);
  unsigned limit = is_supply ? 2u : 8u; /* Supply: up to 2 (same-squad first, fill from team to >=2). */
  if (limit > max_out) limit = max_out;

  bool picked[256];
  memset(picked, 0, sizeof(picked));
  unsigned n = 0u;

  while (n < limit) {
    int best = -1;
    float best_score = 1e9f;
    for (unsigned i = 0; i < count && i < 256u; ++i) {
      if (picked[i] || !cands[i].eligible) continue;
      /* quick-commands.txt: attack applies ONLY to the issuer's own squad. */
      if (kind == PCMD_ATTACK && !cands[i].same_squad) continue;
      float score = cands[i].dist_m;
      if (is_supply) {
        /* Same-squad matching bots strictly prioritized first; non-squad fills remaining slots up to 2. */
        if (cands[i].same_squad) score -= 10000.0f;
      } else if (cands[i].same_squad) {
        score -= 25.0f;
      }
      if (score < best_score) {
        best_score = score;
        best = (int)i;
      }
    }
    if (best < 0) break;
    picked[best] = true;
    out_bots[n++] = cands[best].bot;
  }
  return n;
}

static Addr find_human_player(uint32_t *out_team, SpotVec *out_pos) {
  Addr game = spot_ptr(director_mod + MOD_GAME_BASE);
  if (!game) return 0;
  Addr ctx = spot_ptr(game + GAME_CONTEXT);
  Addr pmgr = ctx ? spot_ptr(ctx + 0x68u) : 0;
  Addr plist = pmgr ? spot_ptr(pmgr + 0x2c0u) : 0;
  uint32_t pcount = pmgr ? spot_int(pmgr + 0x10u) : 0;
  if (!plist || pcount == UINT32_MAX || pcount > 256u) return 0;

  Addr local_id = spot_ptr(director_mod + MOD_LOCAL_ID);
  OrigSoldierPosFn get_pos = (OrigSoldierPosFn)(director_mod + MOD_FN_SOLDIER_POS);

  for (uint32_t i = 0; i < pcount; ++i) {
    Addr p = spot_ptr(plist + (Addr)i * 8u);
    if (!p) continue;
    uint64_t tag = 0;
    if (!spot_read(p + 0x38u, &tag, sizeof(tag))) continue;
    if ((tag & 0xffffffffffffff00ULL) == 0x4246314400000000ULL) continue; /* skip bots */
    if (local_id && tag != (uint64_t)local_id) continue;

    uint32_t team = spot_int(p + 0x1c34u);
    if (team != 1u && team != 2u) continue;
    Addr soldier = spot_ptr(p + 0x1d18u);
    SpotVec pos = {0, 0, 0};
    if (!soldier || !get_pos(soldier, &pos.x)) continue;

    if (out_team) *out_team = team;
    if (out_pos) *out_pos = pos;
    return p;
  }
  return 0;
}

static bool bot_has_supply_gear(Addr soldier, uint32_t bot, uint32_t want_kind) {
  OrigEquipClassifyFn classify = (OrigEquipClassifyFn)(director_mod + MOD_FN_EQUIP_CLASSIFY);
  uint32_t slots[2] = { 2u, 5u };
  for (int s = 0; s < 2; ++s) {
    uint64_t info[4];
    memset(info, 0, sizeof(info));
    if (classify(soldier, (uint64_t)bot, slots[s], info)) {
      uint32_t kind = (uint32_t)(info[2] >> 32);
      if (kind == want_kind) return true;
    }
  }
  return false;
}

static bool bot_engaged_or_reviving(uint32_t bot, uint64_t tick) {
  uint32_t skind = spot_int(director_mod + MOD_SUPPORT_TABLE + (Addr)bot * 0x478u + 0x18u);
  uint32_t sstage = spot_int(director_mod + MOD_SUPPORT_TABLE + (Addr)bot * 0x478u + 0x20u);
  if (skind == 1u && sstage < 3u) return true;

  Addr combat = director_mod + MOD_COMBAT + (Addr)bot * 0x1f8u;
  uint8_t has_los = 0;
  spot_read(combat + 0x5cu, &has_los, 1);
  if (has_los) return true;
  uint64_t last_seen = 0;
  spot_read(combat + 0x50u, &last_seen, sizeof(last_seen));
  return last_seen != 0 && tick >= last_seen && (tick - last_seen) < 180u;
}

static SpotVec compute_tactical_destination(PlayerCmdKind kind, uint32_t team, SpotVec ppos,
                                            uint32_t bot) {
  SpotVec anchor = ppos;
  if (kind == PCMD_ATTACK || kind == PCMD_RETREAT) {
    uint32_t ngoals = spot_int(director_mod + MOD_GOALS_COUNT);
    float best_d2 = 1e9f;
    SpotVec best_obj = ppos;
    bool found = false;
    if (ngoals != UINT32_MAX && ngoals <= 64u) {
      for (uint32_t i = 0; i < ngoals; ++i) {
        Addr row = director_mod + MOD_GOALS_TABLE + (Addr)i * 0x38u;
        uint8_t active = 0;
        spot_read(row + 0x34u, &active, 1);
        Addr ent = spot_ptr(row + 0x00u);
        if (!active || !ent) continue;
        int32_t owner = (int32_t)spot_int(ent + 0x180u);
        if (owner == (int32_t)team) continue;
        SpotVec opos = {0, 0, 0};
        if (!spot_read(row + 0x08u, &opos, sizeof(opos))) continue;
        float d2 = distance_xz2(ppos, opos);
        if (d2 < best_d2) { best_d2 = d2; best_obj = opos; found = true; }
      }
    }
    if (found) {
      float dx = best_obj.x - ppos.x;
      float dz = best_obj.z - ppos.z;
      float len = sqrtf(dx * dx + dz * dz);
      if (len > 1.0f) {
        if (kind == PCMD_ATTACK) {
          float step = (len < 45.0f) ? len : 40.0f;
          anchor.x = ppos.x + (dx / len) * step;
          anchor.z = ppos.z + (dz / len) * step;
        } else {
          /* Retreat opposite of hostile objective direction. */
          anchor.x = ppos.x - (dx / len) * 35.0f;
          anchor.z = ppos.z - (dz / len) * 35.0f;
        }
      }
    }
  }

  /* Spread rallying bots in a 3..7m ring around destination to avoid clumping. */
  float ang = (float)((bot * 53u) % 360u) * (3.14159265f / 180.0f);
  float rad = 3.0f + (float)(bot % 5u);
  anchor.x += cosf(ang) * rad;
  anchor.z += sinf(ang) * rad;
  return anchor;
}

typedef Addr (*OrigSquadObjFn)(uint32_t team, int32_t squad_id);

/* Query native Frostbite squad order objective position for (team, squad_id).
   Returns true ONLY when an active squad objective order is explicitly set on a capture point. */
static bool query_native_squad_order_pos(uint32_t team, uint32_t squad_id, SpotVec *out_pos) {
  if (!director_mod || (team != 1u && team != 2u) || squad_id < 1u || squad_id > 32u || !out_pos) {
    return false;
  }
  OrigSquadObjFn get_sq = (OrigSquadObjFn)(director_mod + MOD_FN_SQUAD_OBJ);
  Addr sq_obj = get_sq(team, (int32_t)squad_id);
  if (!sq_obj) return false;
  Addr order_holder = spot_ptr(sq_obj + 0x68u);
  Addr actual_target = order_holder ? spot_ptr(order_holder) : 0;
  if (!actual_target) return false;

  uint32_t ngoals = spot_int(director_mod + MOD_GOALS_COUNT);
  if (ngoals == UINT32_MAX || ngoals > 64u) return false;
  for (uint32_t i = 0; i < ngoals; ++i) {
    Addr target_ent = spot_ptr(director_mod + MOD_ORDER_TARGETS + (Addr)i * 8u);
    if (!target_ent) continue;
    /* In 0x140400, actual_order_target equals target_ent + 8 (int* piVar31 + 2). */
    if (actual_target == target_ent + 8u || actual_target == target_ent) {
      Addr row = director_mod + MOD_GOALS_TABLE + (Addr)i * 0x38u;
      uint8_t active = 0;
      spot_read(row + 0x34u, &active, 1);
      if (active && spot_read(row + 0x08u, out_pos, sizeof(*out_pos))) {
        return true;
      }
    }
  }
  return false;
}

uint8_t director_hook_chat_cmd(void *ctx, Addr mgr, const char *text) {
  OrigChatCmdFn orig = (OrigChatCmdFn)(director_mod + MOD_FN_CHAT_CMD);
  if (!director_mod || !g_tweaks.enable_player_commands || !text) {
    return orig(ctx, mgr, text);
  }

  PlayerCmdKind kind = player_cmd_parse(text);
  if (kind == PCMD_NONE) {
    return orig(ctx, mgr, text);
  }
  bool is_commorose = player_cmd_is_commorose(text);

  uint32_t human_team = 0;
  SpotVec human_pos = {0, 0, 0};
  Addr human = find_human_player(&human_team, &human_pos);
  if (!human) return is_commorose ? orig(ctx, mgr, text) : 0;

  uint32_t roster_n = spot_int(director_mod + MOD_ROSTER_COUNT);
  Addr game = spot_ptr(director_mod + MOD_GAME_BASE);
  if (roster_n == UINT32_MAX || roster_n > 256u || !game) {
    return is_commorose ? orig(ctx, mgr, text) : 1;
  }

  uint64_t tick = 0;
  spot_read(director_mod + MOD_TICK, &tick, sizeof(tick));
  ULONGLONG now = proxy_now_ms();
  uint32_t human_sq = director_read_squad_id(human, 0u);

  /* quick-commands.txt: attack applies ONLY when the human player's squad has an active
     squad objective order (attack/defend objective), and ONLY affects members of that squad. */
  SpotVec ordered_obj_pos = {0, 0, 0};
  if (kind == PCMD_ATTACK) {
    if (human_sq < 1u || human_sq > 32u ||
        !query_native_squad_order_pos(human_team, human_sq, &ordered_obj_pos)) {
      plog("director_player_cmd_ignored kind=attack reason=no_squad_order squad=%u", human_sq);
      return is_commorose ? orig(ctx, mgr, text) : 1;
    }
  }

  bool is_supply = (kind == PCMD_MEDIC || kind == PCMD_AMMO);
  float max_range = is_supply ? 95.0f : (kind == PCMD_ATTACK ? 250.0f : 75.0f);
  OrigSoldierPosFn get_pos = (OrigSoldierPosFn)(director_mod + MOD_FN_SOLDIER_POS);

  CmdCandidate cands[256];
  memset(cands, 0, sizeof(cands));
  unsigned ncands = 0u;
  for (uint32_t i = 0; i < roster_n; ++i) {
    Addr p = spot_ptr(director_mod + MOD_ROSTER_PTRS + (Addr)i * 8u);
    if (!p || p == human || spot_int(p + 0x1c34u) != human_team) continue;
    uint32_t bsq = director_read_squad_id(p, i);
    bool same_sq = (human_sq > 0u && bsq == human_sq);
    if (kind == PCMD_ATTACK && !same_sq) continue; /* never pull other squads */

    Addr s = spot_ptr(p + 0x1d18u);
    if (!s || spot_ptr(p + 0x1d58u) != s) continue; /* on-foot only */
    Addr hp_c = spot_ptr(s + 0x210u);
    float hp = 0.0f;
    if (!hp_c || spot_ptr(hp_c) != game + SOLDIER_HP_VT ||
        !spot_read(hp_c + 0x20u, &hp, sizeof(hp)) || hp <= 0.0f) continue;

    SpotVec bpos = {0, 0, 0};
    if (!get_pos(s, &bpos.x)) continue;
    float dist = sqrtf(distance_xz2(bpos, human_pos));
    if (dist > max_range) continue;

    bool ok = false;
    if (is_supply) {
      uint32_t skind = spot_int(director_mod + MOD_SUPPORT_TABLE + (Addr)i * 0x478u + 0x18u);
      uint32_t sstage = spot_int(director_mod + MOD_SUPPORT_TABLE + (Addr)i * 0x478u + 0x20u);
      if (!(skind == 1u && sstage < 3u)) {
        uint32_t want = (kind == PCMD_MEDIC) ? 2u : 3u;
        ok = bot_has_supply_gear(s, i, want);
      }
    } else if (kind == PCMD_ATTACK) {
      /* Squad members push toward ordered objective unless actively reviving. */
      uint32_t skind = spot_int(director_mod + MOD_SUPPORT_TABLE + (Addr)i * 0x478u + 0x18u);
      uint32_t sstage = spot_int(director_mod + MOD_SUPPORT_TABLE + (Addr)i * 0x478u + 0x20u);
      ok = !(skind == 1u && sstage < 3u);
    } else {
      /* G2-3: Nearby non-engaged friendlies only. */
      ok = !bot_engaged_or_reviving(i, tick);
    }

    if (!ok) continue;
    cands[ncands].bot = i;
    cands[ncands].dist_m = dist;
    cands[ncands].same_squad = same_sq;
    cands[ncands].eligible = true;
    ncands++;
  }

  uint32_t chosen[8];
  unsigned nchosen = player_cmd_select_responders(cands, ncands, kind, chosen, 8u);
  uint32_t serial = ++g_cmd_serial;
  ULONGLONG dur_ms = is_supply ? 20000ULL : (kind == PCMD_ATTACK ? 25000ULL : 22000ULL);

  for (unsigned k = 0; k < nchosen; ++k) {
    uint32_t b = chosen[k];
    g_cmd_tasks[b].active = true;
    g_cmd_tasks[b].kind = kind;
    if (is_supply) {
      g_cmd_tasks[b].target = human_pos;
    } else if (kind == PCMD_ATTACK) {
      SpotVec dest = ordered_obj_pos;
      float ang = (float)((b * 53u) % 360u) * (3.14159265f / 180.0f);
      float rad = 3.0f + (float)(b % 5u);
      dest.x += cosf(ang) * rad;
      dest.z += sinf(ang) * rad;
      g_cmd_tasks[b].target = dest;
    } else {
      g_cmd_tasks[b].target = compute_tactical_destination(kind, human_team, human_pos, b);
    }
    g_cmd_tasks[b].expires_ms = now + dur_ms;
    g_cmd_tasks[b].serial = serial;
    if (is_supply) {
      /* Clear heal/ammo cooldown immediately so responder drops pack upon arrival. */
      BYTE *sup = (BYTE *)(director_mod + MOD_SUPPORT_TABLE + (Addr)b * 0x478u);
      uint32_t cd_off = (kind == PCMD_MEDIC) ? 0x78u : 0x80u;
      *(uint64_t *)(sup + cd_off) = 0u;
      squad_notify_help_event(b, human_pos);
    }
  }

  director_metric(is_supply ? DIR_STAT_PLAYER_CMD_SUPPLY : DIR_STAT_PLAYER_CMD_TACTICAL);
  plog("director_player_cmd kind=%u commorose=%u responders=%u candidates=%u",
       (unsigned)kind, is_commorose ? 1u : 0u, nchosen, ncands);
  /* For Commo Rose messages, pass through to native chat so HUD text & voice still trigger! */
  return is_commorose ? orig(ctx, mgr, text) : 1;
}

void commands_poll_tick(uint32_t generation, ULONGLONG now_ms) {
  if (g_cmd_generation != generation) {
    g_cmd_generation = generation;
    memset(g_cmd_tasks, 0, sizeof(g_cmd_tasks));
    return;
  }
  uint64_t tick = 0;
  if (director_mod) spot_read(director_mod + MOD_TICK, &tick, sizeof(tick));
  for (uint32_t i = 0; i < 256u; ++i) {
    if (!g_cmd_tasks[i].active) continue;
    if (now_ms >= g_cmd_tasks[i].expires_ms) {
      g_cmd_tasks[i].active = false;
      continue;
    }
    bool is_supply = (g_cmd_tasks[i].kind == PCMD_MEDIC || g_cmd_tasks[i].kind == PCMD_AMMO);
    if (!is_supply && director_mod && bot_engaged_or_reviving(i, tick)) {
      g_cmd_tasks[i].active = false;
    }
  }
}

void commands_boost_support_if_assigned(uint32_t bot, SpotVec my_pos) {
  if (!director_mod || !g_tweaks.enable_player_commands || bot >= 256u) return;
  BotCmdTask *t = &g_cmd_tasks[bot];
  if (!t->active || (t->kind != PCMD_MEDIC && t->kind != PCMD_AMMO)) return;
  if (distance_xz2(my_pos, t->target) <= 12.0f * 12.0f) {
    BYTE *sup = (BYTE *)(director_mod + MOD_SUPPORT_TABLE + (Addr)bot * 0x478u);
    *(uint64_t *)(sup + 0x28u) = 0u; /* clear support scan throttle */
    *(uint64_t *)(sup + (t->kind == PCMD_MEDIC ? 0x78u : 0x80u)) = 0u;
    if (distance_xz2(my_pos, t->target) <= 4.0f * 4.0f) {
      t->active = false;
    }
  }
}

uint8_t commands_query_custom_nav(uint32_t bot, SpotVec my_pos, float *out_xyz,
                                  uint32_t *out_serial) {
  if (!director_mod || !g_tweaks.enable_player_commands || bot >= 256u ||
      !out_xyz || !out_serial) {
    return 0;
  }
  BotCmdTask *t = &g_cmd_tasks[bot];
  if (!t->active) return 0;

  ULONGLONG now = proxy_now_ms();
  float arrival = (t->kind == PCMD_MEDIC || t->kind == PCMD_AMMO) ? 3.5f : 5.0f;
  if (now >= t->expires_ms || distance_xz2(my_pos, t->target) <= arrival * arrival) {
    t->active = false;
    return 0;
  }

  OrigReachableFn reachable = (OrigReachableFn)(director_mod + MOD_FN_REACHABLE);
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
