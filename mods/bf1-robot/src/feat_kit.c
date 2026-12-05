// Feature: G4-3 Match-wide 4-class infantry balance (25% target, +-15% / 10%-40% bounds)
#include "proxy_internal.h"

typedef uint32_t (*OrigKitSelectFn)(Addr player, uint32_t bot, Addr kit_obj, uint32_t pref_class);

uint32_t kit_balance_choose_weighted(const uint32_t counts[4], const uint32_t weights[4],
                                     uint32_t tol_pct, uint32_t fallback_pref, uint32_t seed) {
  uint32_t pref = fallback_pref & 3u;
  uint32_t w[4] = { 25u, 25u, 25u, 25u };
  uint32_t wsum = 0u;
  if (weights) {
    for (uint32_t i = 0; i < 4; ++i) wsum += weights[i];
    if (wsum > 0u) {
      for (uint32_t i = 0; i < 4; ++i) w[i] = weights[i];
    } else {
      wsum = 100u;
    }
  } else {
    wsum = 100u;
  }

  /* If all weights are equal (default 25/25/25/25) and tol == 15, preserve exact original logic. */
  bool uniform = (w[0] == w[1] && w[1] == w[2] && w[2] == w[3] && tol_pct == 15u);
  uint32_t total = counts[0] + counts[1] + counts[2] + counts[3];
  if (uniform) {
    if (total == 0) return pref;
    uint32_t min_c = counts[0];
    for (uint32_t i = 1; i < 4; ++i) if (counts[i] < min_c) min_c = counts[i];

    bool any_below_floor = false;
    for (uint32_t i = 0; i < 4; ++i) {
      if (counts[i] * 10u < total) { any_below_floor = true; break; }
    }
    if (any_below_floor) {
      if (counts[pref] == min_c && counts[pref] * 10u < total) return pref;
      for (uint32_t k = 0; k < 4; ++k) {
        uint32_t c = (seed + k) & 3u;
        if (counts[c] == min_c) return c;
      }
    }
    uint32_t next_total = total + 1u;
    bool pref_over_cap = (total >= 3u) && ((counts[pref] + 1u) * 10u > next_total * 4u);
    bool pref_skewed = (counts[pref] > min_c + 1u);
    if (pref_over_cap || pref_skewed) {
      for (uint32_t k = 0; k < 4; ++k) {
        uint32_t c = (seed + k) & 3u;
        if (counts[c] == min_c) return c;
      }
    }
    return pref;
  }

  /* General weighted mode: normalize targets and enforce [target - tol, target + tol]. */
  float tol = (float)tol_pct / 100.0f;
  float target[4];
  for (uint32_t i = 0; i < 4; ++i) target[i] = (float)w[i] / (float)wsum;

  if (total == 0u) {
    if (w[pref] > 0u) return pref;
    uint32_t best = 0u;
    for (uint32_t i = 1; i < 4; ++i) if (w[i] > w[best]) best = i;
    return best;
  }

  float next_total = (float)(total + 1u);
  int best_deficit_cls = -1;
  float best_deficit = -1e9f;
  int rescue_cls = -1;
  float rescue_deficit = -1e9f;

  for (uint32_t k = 0; k < 4; ++k) {
    uint32_t c = (seed + k) & 3u;
    if (w[c] == 0u) continue;
    float share = (float)counts[c] / (float)total;
    float deficit = target[c] - share;
    if (deficit > best_deficit) {
      best_deficit = deficit;
      best_deficit_cls = (int)c;
    }
    float floor_s = target[c] - tol;
    if (floor_s < 0.0f) floor_s = 0.0f;
    if (share < floor_s && deficit > rescue_deficit) {
      rescue_deficit = deficit;
      rescue_cls = (int)c;
    }
  }

  if (rescue_cls >= 0) return (uint32_t)rescue_cls;

  float pref_next_share = (float)(counts[pref] + 1u) / next_total;
  float pref_ceil = target[pref] + tol;
  if (pref_ceil > 1.0f) pref_ceil = 1.0f;
  float pref_deficit = target[pref] - ((float)counts[pref] / (float)total);
  if (w[pref] == 0u || (total >= 3u && pref_next_share > pref_ceil) ||
      (best_deficit_cls >= 0 && best_deficit - pref_deficit > 0.12f)) {
    return (best_deficit_cls >= 0) ? (uint32_t)best_deficit_cls : pref;
  }
  return pref;
}

uint32_t kit_balance_choose(const uint32_t counts[4], uint32_t fallback_pref, uint32_t seed) {
  static const uint32_t eq[4] = { 25u, 25u, 25u, 25u };
  return kit_balance_choose_weighted(counts, eq, 15u, fallback_pref, seed);
}

uint32_t director_hook_kit_select(Addr player, uint32_t bot, Addr kit_obj, uint32_t pref_class) {
  OrigKitSelectFn orig = (OrigKitSelectFn)(director_mod + MOD_FN_KIT_SELECT);
  if (!director_mod || !g_tweaks.enable_kit_balance || bot >= 256 || !player) {
    return orig(player, bot, kit_obj, pref_class);
  }

  uint32_t my_team = spot_int(player + 0x1c34);
  if (my_team != 1u && my_team != 2u) {
    return orig(player, bot, kit_obj, pref_class);
  }

  uint32_t roster_n = spot_int(director_mod + MOD_ROSTER_COUNT);
  if (roster_n == UINT32_MAX || roster_n > 256u) roster_n = 0;

  uint32_t counts[4] = {0, 0, 0, 0};
  for (uint32_t i = 0; i < roster_n; ++i) {
    if (i == bot) continue;
    Addr other = spot_ptr(director_mod + MOD_ROSTER_PTRS + (Addr)i * 8u);
    if (!other) continue;
    if (spot_int(other + 0x1c34) != my_team) continue;
    uint32_t cls = spot_int(director_mod + MOD_KIT_CLASSES + (Addr)i * 4u);
    if (cls < 4u) counts[cls]++;
  }

  uint64_t tick = 0;
  spot_read(director_mod + MOD_TICK, &tick, sizeof(tick));
  uint32_t weights[4] = {
    g_tweaks.kit_assault_pct,
    g_tweaks.kit_medic_pct,
    g_tweaks.kit_support_pct,
    g_tweaks.kit_scout_pct
  };
  uint32_t chosen = kit_balance_choose_weighted(counts, weights, g_tweaks.kit_tolerance_pct,
                                                pref_class, bot ^ (uint32_t)tick);
  if (chosen != (pref_class & 3u)) {
    director_metric(DIR_STAT_KIT_REBALANCE);
  }
  return orig(player, bot, kit_obj, chosen);
}

typedef const char *(*OrigStrstrFn)(const char *, const char *);
typedef int (*OrigStrcmpFn)(const char *, const char *);
typedef Addr (*OrigActiveWeaponFn)(Addr soldier);
typedef void (*GameInputEnableFn)(Addr input_buf, uint32_t hash, uint8_t enabled);
typedef void (*GameInputButtonFn)(Addr input_buf, uint32_t hash, uint8_t pressed);

static ULONGLONG g_wep_switch_pulse_ms[256];
static uint32_t g_wep_switch_last_hash[256];

/* Hook at 0x0F6C36 (CALL 0x19C068 strstr(asset_path, "DUMMY")) inside FUN_1800f63c0.
   Returning non-NULL causes bf1bot.dll to skip the candidate and try the next unlock in that slot. */
const char *director_hook_equip_filter(const char *asset_path, const char *needle) {
  OrigStrstrFn orig = (OrigStrstrFn)(director_mod + MOD_FN_STRSTR);
  const char *hit = orig(asset_path, needle);
  if (hit) return hit;
  if (asset_path && weapon_pool_is_disabled(asset_path)) {
    director_metric(DIR_STAT_WEP_FILTERED);
    return asset_path;
  }
  return NULL;
}

/* Hook at 0x0F69BD (CALL 0x1D2370 strcmp(asset_path, target)) inside Support mortar pre-selection.
   Returning non-zero skips pre-selecting a disabled mortar. */
int director_hook_mortar_presel(const char *asset_path, const char *target) {
  OrigStrcmpFn orig = (OrigStrcmpFn)(director_mod + MOD_FN_STRCMP);
  int r = orig(asset_path, target);
  if (r == 0 && asset_path && weapon_pool_is_disabled(asset_path)) {
    director_metric(DIR_STAT_WEP_FILTERED);
    return 1;
  }
  return r;
}

/* Pure decision logic: given whether each loadout slot was populated with an allowed asset and the
   soldier's currently held slot index, report whether the active slot is blocked and which fallback
   slot-switch input hash (if any) to send. */
uint32_t weapon_pool_eval_slot_switch(bool slot0_ok, bool slot1_ok, bool slot2_ok, bool slot5_ok,
                                      int active_slot, bool *out_blocked) {
  bool blocked = false;
  if (active_slot == 0 && !slot0_ok) blocked = true;
  else if (active_slot == 1 && !slot1_ok) blocked = true;
  else if (active_slot == 2 && !slot2_ok) blocked = true;
  else if (active_slot == 5 && !slot5_ok) blocked = true;

  if (out_blocked) *out_blocked = blocked;
  if (!blocked) return 0u;
  if (slot0_ok) return GAME_WEAPON_SLOT0_HASH;
  if (slot1_ok) return GAME_WEAPON_SLOT1_HASH;
  return 0u;
}

/* Per-tick enforcement (called from director_hook_bipod_input at 0x133FC8):
   When a whole slot (e.g., all primary weapons in pistol-only mode) was filtered out at spawn,
   Frostbite retains the kit's stock default weapon in slot 0 and spawns the bot holding it.
   Suppress firing while holding any unpopulated slot and switch the bot to an allowed slot. */
void weapon_pool_enforce_active(uint32_t bot, Addr soldier, BotInputCmd *cmd) {
  if (!director_mod || !soldier || !cmd || bot >= 256u || weapon_pool_count() == 0u) return;

  Addr base = director_mod + MOD_EQUIP_SLOTS + (Addr)bot * 0x80u;
  Addr slot0_asset = spot_ptr(base + 0x00u);
  Addr slot1_asset = spot_ptr(base + 0x08u);
  Addr slot2_asset = spot_ptr(base + 0x10u);
  Addr slot3_asset = spot_ptr(base + 0x18u);
  Addr slot5_asset = spot_ptr(base + 0x28u);
  Addr slot7_asset = spot_ptr(base + 0x38u);

  /* Only enforce on bots that passed through FUN_1800f63c0 loadout selection. */
  if (!slot0_asset && !slot1_asset && !slot2_asset && !slot3_asset && !slot5_asset && !slot7_asset) {
    return;
  }

  Addr game = spot_ptr(director_mod + MOD_GAME_BASE);
  if (!game) return;
  Addr wcomp = spot_ptr(soldier + 0x8e0u);
  if (!wcomp || spot_ptr(wcomp) != game + 0x2c6c788u) return;
  Addr slots_beg = spot_ptr(wcomp + 0x7c0u);
  Addr slots_end = spot_ptr(wcomp + 0x7c8u);
  if (!slots_beg || slots_end <= slots_beg || slots_end - slots_beg > 0x200u) return;
  size_t nslots = (size_t)((slots_end - slots_beg) / 8u);
  if (nslots > 10u) nslots = 10u;

  /* In pistol-only mode (slot 0 blocked, slot 1 allowed), ensure semi-auto trigger cadence is enabled. */
  if (!slot0_asset && slot1_asset) {
    uint8_t cur_flag = 0;
    if (spot_read(director_mod + MOD_SEMI_AUTO_FLAGS + bot, &cur_flag, 1) && cur_flag == 0) {
      *(uint8_t *)(director_mod + MOD_SEMI_AUTO_FLAGS + bot) = 1u;
    }
  }

  OrigActiveWeaponFn get_active = (OrigActiveWeaponFn)(director_mod + MOD_FN_ACTIVE_WEAPON);
  Addr active_wep = get_active(soldier);
  if (!active_wep) return;

  int active_slot = -1;
  for (size_t s = 0; s < nslots; ++s) {
    if (spot_ptr(slots_beg + (Addr)s * 8u) == active_wep) {
      active_slot = (int)s;
      break;
    }
  }

  bool blocked = false;
  uint32_t target_hash = weapon_pool_eval_slot_switch(
      slot0_asset != 0, slot1_asset != 0, slot2_asset != 0, slot5_asset != 0,
      active_slot, &blocked);

  Addr input_buf = director_mod + MOD_INPUT_TABLE + (Addr)bot * 0x1000u;
  GameInputEnableFn fn_en = (GameInputEnableFn)(game + GAME_FN_INPUT_ENABLE);
  GameInputButtonFn fn_btn = (GameInputButtonFn)(game + GAME_FN_INPUT_BUTTON);

  if (!blocked) {
    if (g_wep_switch_last_hash[bot] != 0u) {
      fn_btn(input_buf, g_wep_switch_last_hash[bot], 0u);
      g_wep_switch_last_hash[bot] = 0u;
    }
    return;
  }

  cmd->fire = 0u;
  cmd->zoom_ads = 0u;
  if (!target_hash) return;

  ULONGLONG now = proxy_now_ms();
  if (now >= g_wep_switch_pulse_ms[bot]) {
    fn_en(input_buf, target_hash, 1u);
    fn_btn(input_buf, target_hash, 1u);
    g_wep_switch_last_hash[bot] = target_hash;
    g_wep_switch_pulse_ms[bot] = now + 180ULL;
    director_metric(DIR_STAT_WEP_SLOT_SWITCH);
  } else if (g_wep_switch_last_hash[bot] != 0u) {
    fn_btn(input_buf, g_wep_switch_last_hash[bot], 0u);
    g_wep_switch_last_hash[bot] = 0u;
  }
}
