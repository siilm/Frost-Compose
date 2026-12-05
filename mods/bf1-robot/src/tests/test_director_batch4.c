// Synthetic unit tests for Battlefield-Director Batch 4:
//   - Language-independent Commo Rose quick-commands & quick-commands.txt rules
//   - 2.1 Smoke grenade impact on AI accuracy & >30m hold-fire
//   - 2.2 Lifecycle per-class accuracy controller
//   - 2.3 First-contact shock_time (veteran < regular < rookie)
//   - 2.4 Single-tick crosshair max turn-rate clamp
//   - 2.5 Extended configurable parameters (kit ratios, rookie/vet ratios, aggression, faster defaults)
#include "proxy_internal.h"
#include <assert.h>

static void test_commorose_and_quick_commands(void) {
  /* Language-independent Frostbite ID_CHAT_* parsing */
  assert(player_cmd_is_commorose("ID_CHAT_REQUEST_MEDIC"));
  assert(player_cmd_is_commorose("  id_chat_request_ammo "));
  assert(!player_cmd_is_commorose("!medic"));
  assert(!player_cmd_is_commorose("hello"));

  assert(player_cmd_parse("ID_CHAT_REQUEST_MEDIC") == PCMD_MEDIC);
  assert(player_cmd_parse("ID_CHAT_REQUEST_AMMO") == PCMD_AMMO);
  assert(player_cmd_parse("ID_CHAT_NEED_BACKUP") == PCMD_SUPPORT);
  assert(player_cmd_parse("ID_CHAT_GOGOGO") == PCMD_ATTACK);
  assert(player_cmd_parse("ID_CHAT_ATTACK") == PCMD_ATTACK);
  assert(player_cmd_parse("ID_CHAT_RETREAT") == PCMD_RETREAT);
  assert(player_cmd_parse("ID_CHAT_THANK_YOU") == PCMD_NONE);

  /* Supply: same-squad strictly prioritized first; if only 1 in squad, fill to 2 from team. */
  CmdCandidate sup[4] = {
    { .bot = 10, .dist_m = 6.0f,  .same_squad = false, .eligible = true },
    { .bot = 11, .dist_m = 45.0f, .same_squad = true,  .eligible = true },
    { .bot = 12, .dist_m = 12.0f, .same_squad = false, .eligible = true },
    { .bot = 13, .dist_m = 20.0f, .same_squad = false, .eligible = true },
  };
  uint32_t out[8] = {0};
  unsigned n = player_cmd_select_responders(sup, 4, PCMD_MEDIC, out, 8);
  assert(n == 2u);
  assert(out[0] == 11u); /* squadmate chosen FIRST even though farther */
  assert(out[1] == 10u); /* nearest team friendly fills slot 2 */

  /* Supply: if 0 in squad, pick 2 nearest team friendlies. */
  sup[1].same_squad = false;
  n = player_cmd_select_responders(sup, 4, PCMD_AMMO, out, 8);
  assert(n == 2u);
  assert(out[0] == 10u && out[1] == 12u);

  /* Attack: quick-commands.txt -> ONLY same-squad members respond, never other squads! */
  CmdCandidate atk[4] = {
    { .bot = 20, .dist_m = 5.0f,  .same_squad = false, .eligible = true },
    { .bot = 21, .dist_m = 25.0f, .same_squad = true,  .eligible = true },
    { .bot = 22, .dist_m = 40.0f, .same_squad = true,  .eligible = true },
    { .bot = 23, .dist_m = 8.0f,  .same_squad = false, .eligible = true },
  };
  n = player_cmd_select_responders(atk, 4, PCMD_ATTACK, out, 8);
  assert(n == 2u);
  assert(out[0] == 21u && out[1] == 22u);
}

static void test_smoke_accuracy_and_hold_fire(void) {
  SmokeCloud clouds[2];
  memset(clouds, 0, sizeof(clouds));
  clouds[0].active = true;
  clouds[0].pos = (SpotVec){ 20.0f, 0.0f, 0.0f };
  clouds[0].radius_m = 9.5f;
  clouds[0].created_ms = 1000ULL;
  clouds[0].expires_ms = 19000ULL;

  /* Clear air -> no penalty */
  SmokeEval clear = combat_eval_smoke_against_list(clouds, 2, 5000ULL,
                                                   (SpotVec){ 0.0f, 0.0f, 50.0f },
                                                   (SpotVec){ 20.0f, 0.0f, 50.0f }, 30.0f);
  assert(!clear.in_smoke && !clear.hold_fire && fabsf(clear.error_mult - 1.0f) < 1e-4f);

  /* Target inside smoke at 10m vs 25m -> farther has strictly higher error penalty */
  SmokeEval near_smk = combat_eval_smoke_against_list(clouds, 2, 5000ULL,
                                                      (SpotVec){ 10.0f, 0.0f, 0.0f },
                                                      (SpotVec){ 20.0f, 0.0f, 0.0f }, 30.0f);
  SmokeEval mid_smk  = combat_eval_smoke_against_list(clouds, 2, 5000ULL,
                                                      (SpotVec){ -5.0f, 0.0f, 0.0f },
                                                      (SpotVec){ 20.0f, 0.0f, 0.0f }, 30.0f);
  assert(near_smk.in_smoke && !near_smk.hold_fire && near_smk.error_mult >= 3.0f);
  assert(mid_smk.in_smoke && !mid_smk.hold_fire && mid_smk.error_mult > near_smk.error_mult + 1.5f);

  /* > 30m through/in smoke -> hold fire! */
  SmokeEval far_smk = combat_eval_smoke_against_list(clouds, 2, 5000ULL,
                                                     (SpotVec){ -20.0f, 0.0f, 0.0f },
                                                     (SpotVec){ 20.0f, 0.0f, 0.0f }, 30.0f);
  assert(far_smk.in_smoke && far_smk.hold_fire);

  /* Expired smoke cloud -> clear again */
  SmokeEval expired = combat_eval_smoke_against_list(clouds, 2, 20000ULL,
                                                     (SpotVec){ 10.0f, 0.0f, 0.0f },
                                                     (SpotVec){ 20.0f, 0.0f, 0.0f }, 30.0f);
  assert(!expired.in_smoke && !expired.hold_fire);

  /* Hold-fire threshold 6m is respected (no longer clamped up to 10m) */
  SmokeEval at_8m = combat_eval_smoke_against_list(clouds, 2, 5000ULL,
                                                   (SpotVec){ 12.0f, 0.0f, 0.0f },
                                                   (SpotVec){ 20.0f, 0.0f, 0.0f }, 6.0f);
  assert(at_8m.in_smoke && at_8m.hold_fire);

  /* Close-quarters in-smoke dispersion at 4m with 300% factor -> blind spray well outside torso or hold */
  float body_4m = atanf(0.48f / 4.0f);
  unsigned smk_holds = 0, smk_sprays = 0;
  for (uint32_t w = 1; w <= 100; ++w) {
    float ey = 0.005f, ep = 0.0f;
    uint8_t rdy = 1u;
    if (combat_apply_smoke_dispersion(&ey, &ep, &rdy, 4.0f, 3.0f, w)) {
      assert(rdy == 0u);
      smk_holds++;
    } else {
      assert(rdy == 1u);
      assert(fabsf(ey) > body_4m * 2.5f);
      smk_sprays++;
    }
  }
  assert(smk_holds > 25u && smk_sprays > 15u);
}

static void test_lifecycle_accuracy_controller(void) {
  /* Baseline ordering: Scout 50% < Medic 35% < Support 25% < Assault 20% (lower error = sharper aim) */
  float s_scout   = combat_lifecycle_aim_scale(0, 0, 0.50f);
  float s_medic   = combat_lifecycle_aim_scale(0, 0, 0.35f);
  float s_support = combat_lifecycle_aim_scale(0, 0, 0.25f);
  float s_assault = combat_lifecycle_aim_scale(0, 0, 0.20f);
  assert(s_scout < s_medic && s_medic < s_support && s_support < s_assault);

  /* Assault over-hitting (9/20 = 45% vs 20% target) -> widen spread significantly */
  float assault_hot = combat_lifecycle_aim_scale(20, 9, 0.20f);
  assert(assault_hot > s_assault * 1.4f);

  /* Assault under-hitting (1/20 = 5% vs 20% target) -> tighten spread */
  float assault_cold = combat_lifecycle_aim_scale(20, 1, 0.20f);
  assert(assault_cold < s_assault * 0.65f);

  /* Scout under-hitting (1/12 vs 50% target) -> tighten sharply */
  float scout_cold = combat_lifecycle_aim_scale(12, 1, 0.50f);
  assert(scout_cold < s_scout * 0.60f);

  /* Miss Halo geometry: 1% target (5% * 20%) at 5m forces >94% miss windows strictly outside torso */
  float body_5m = atanf(0.48f / 5.0f);
  unsigned misses_1pct = 0, misses_85pct = 0;
  for (uint32_t w = 1; w <= 200; ++w) {
    float ey = 0.001f, ep = 0.0f; /* near-zero native error wave crossing zero */
    if (combat_shape_lifecycle_error(&ey, &ep, 5.0f, 10, 2, 0.01f, w * 97u)) {
      assert(fabsf(ey) > body_5m * 1.4f);
      misses_1pct++;
    }
    float ey2 = 0.005f, ep2 = 0.0f;
    if (combat_shape_lifecycle_error(&ey2, &ep2, 5.0f, 0, 0, 0.85f, w * 97u)) {
      misses_85pct++;
    }
  }
  assert(misses_1pct >= 190u);
  assert(misses_85pct <= 50u);
}

static void test_shock_time_by_vibe(void) {
  for (uint32_t seed = 1; seed <= 40; ++seed) {
    float vet = combat_shock_time_sec(VIBE_VETERAN, 400u, 800u, seed);
    float reg = combat_shock_time_sec(VIBE_REGULAR, 400u, 800u, seed);
    float rke = combat_shock_time_sec(VIBE_ROOKIE,  400u, 800u, seed);
    assert(vet >= 0.399f && vet <= 0.521f);
    assert(reg >= 0.519f && reg <= 0.681f);
    assert(rke >= 0.679f && rke <= 0.801f);
    assert(vet <= reg && reg <= rke);
  }
}

static void test_crosshair_turn_clamp(void) {
  const float kDeg = 3.14159265f / 180.0f;

  /* 1. Small turn (4 deg <= 10 deg limit): MUST remain completely untouched */
  float yaw = 1.0f + 4.0f * kDeg;
  float pitch = 0.1f + 3.0f * kDeg;
  uint8_t fire = 1u;
  bool clamped = combat_clamp_turn_angles(&yaw, &pitch, 1.0f, 0.1f, 10.0f, &fire);
  assert(!clamped);
  assert(fabsf(yaw - (1.0f + 4.0f * kDeg)) < 1e-5f);
  assert(fabsf(pitch - (0.1f + 3.0f * kDeg)) < 1e-5f);
  assert(fire == 1u);

  /* 2. Large yaw flick (+50 deg > 10 deg limit): clamped to +10 deg and fire held during snap */
  yaw = 1.0f + 50.0f * kDeg;
  pitch = 0.1f;
  fire = 1u;
  clamped = combat_clamp_turn_angles(&yaw, &pitch, 1.0f, 0.1f, 10.0f, &fire);
  assert(clamped);
  assert(fabsf(yaw - (1.0f + 10.0f * kDeg)) < 1e-4f);
  assert(fire == 0u);

  /* 3. Wrap-around across 0 / 2*PI boundary (prev=5 deg, target=320 deg -> delta=-45 deg -> clamped to 355 deg) */
  float prev_y = 5.0f * kDeg;
  yaw = 320.0f * kDeg;
  pitch = 0.0f;
  fire = 1u;
  clamped = combat_clamp_turn_angles(&yaw, &pitch, prev_y, 0.0f, 10.0f, &fire);
  assert(clamped);
  assert(fabsf(yaw - 355.0f * kDeg) < 1e-3f);
  assert(fire == 0u);
}

static void test_extended_tuning_and_defaults(void) {
  /* Weighted kit balance: e.g. 50% Assault, 30% Medic, 20% Support, 0% Scout */
  uint32_t w[4] = { 50u, 30u, 20u, 0u };
  uint32_t counts[4] = { 0, 0, 0, 0 };
  for (uint32_t i = 0; i < 40; ++i) {
    uint32_t c = kit_balance_choose_weighted(counts, w, 10u, i & 3u, i * 17u);
    assert(c != 3u); /* 0% weight Scout never picked */
    counts[c]++;
  }
  assert(counts[0] > counts[1] && counts[1] > counts[2] && counts[3] == 0u);

  /* Leader is always VIBE_VETERAN regardless of non-leader veteran_pct */
  assert(squad_assign_vibe_pct(true, 1u, 1u, 1u, 7u, 100u, 0u) == VIBE_VETERAN);
  assert(squad_assign_vibe_pct(true, 2u, 2u, 4u, 19u, 35u, 0u) == VIBE_VETERAN);

  /* Configurable squad vibe ratios */
  unsigned rookies = 0, vets = 0;
  for (uint32_t b = 1; b <= 100; ++b) {
    BotVibeRole r0 = squad_assign_vibe_pct(false, 1u, 1u, 1u, b, 0u, 100u);
    assert(r0 == VIBE_VETERAN);
    BotVibeRole r1 = squad_assign_vibe_pct(false, 1u, 1u, 1u, b, 100u, 0u);
    assert(r1 == VIBE_ROOKIE);
    BotVibeRole rm = squad_assign_vibe_pct(false, 1u, 1u, 1u, b, 35u, 20u);
    if (rm == VIBE_ROOKIE) rookies++;
    if (rm == VIBE_VETERAN) vets++;
  }
  assert(rookies >= 15u && rookies <= 55u);
  assert(vets >= 8u && vets <= 38u);

  /* Configurable attacker aggression */
  BotInputCmd c_low = { .move_forward = 1.0f, .sprint = 1u };
  director_apply_input_pacing_ex(&c_low, true, false, true, true, true, 30u);
  assert(c_low.move_forward < 0.50f && c_low.sprint == 0u);

  BotInputCmd c_hi = { .move_forward = 1.0f, .sprint = 0u };
  director_apply_input_pacing_ex(&c_hi, true, false, true, true, true, 130u);
  assert(c_hi.move_forward >= 0.99f && c_hi.sprint == 1u);

  /* Verify faster default timers from tweaks_load with nonexistent INI path */
  TweaksConfig tw;
  memset(&tw, 0, sizeof(tw));
  tweaks_load(L"Z:\\nonexistent_bf1_director_test.ini", &tw);
  assert(tw.squad_info_max_delay_ms == 5000u);
  assert(tw.rookie_panic_duration_s == 10u);
  assert(tw.smoke_hold_fire_m == 6u);
  assert(tw.smoke_accuracy_factor_pct == 100u);
  assert(tw.acc_scout_pct == 50u && tw.acc_assault_pct == 20u && tw.acc_medic_pct == 35u);
  assert(tw.shock_time_min_ms == 400u && tw.shock_time_max_ms == 800u);
  assert(tw.max_turn_deg_per_tick == 10u);
}

static void test_weapon_pool_filter_and_slot_switch(void) {
  WCHAR tmp_dir[MAX_PATH];
  DWORD n = GetTempPathW(MAX_PATH, tmp_dir);
  assert(n > 0 && n < MAX_PATH - 40);
  WCHAR ini_path[MAX_PATH];
  swprintf(ini_path, MAX_PATH, L"%sbf1_wep_pool_test_%lu.ini", tmp_dir, GetCurrentProcessId());

  FILE *f = _wfopen(ini_path, L"wb");
  assert(f != NULL);
  const char *content =
    "[director]\n"
    "enable_kit_balance=1\n"
    "\n"
    "[weapons]\n"
    "disabled=U_BARM1918_Wep_Bipod, U_MP18_Wep_Accuracy , U_M1911\n"
    "disabled=U_Mortar_HE,U_M1919Thompson\n";
  fwrite(content, 1, strlen(content), f);
  fclose(f);

  TweaksConfig tw;
  memset(&tw, 0, sizeof(tw));
  tweaks_load(ini_path, &tw);
  DeleteFileW(ini_path);

  assert(weapon_pool_count() == 5u);
  /* Exact basename matching on full Frostbite paths (case-insensitive) */
  assert(weapon_pool_is_disabled("Gameplay/Weapons/LMG/BARM1918/U_BARM1918_Wep_Bipod"));
  assert(weapon_pool_is_disabled("gameplay/weapons/smg/mp18/u_mp18_wep_accuracy"));
  assert(weapon_pool_is_disabled("Gameplay/Gadgets/Support/Mortar/U_Mortar_HE"));
  assert(weapon_pool_is_disabled("Y201/Gameplay/Weapons/M1919Thompson/U_M1919Thompson"));
  /* Unlisted M1911 skin variants inherit U_M1911 disable, while separate catalog entry stays allowed */
  assert(weapon_pool_is_disabled("Gameplay/Weapons/SideArms/ColtM1911/U_M1911_A1"));
  assert(weapon_pool_is_disabled("Gameplay/Weapons/SideArms/ColtM1911/U_M1911_Preorder_Triforce"));
  assert(!weapon_pool_is_disabled("Gameplay/Weapons/SideArms/ColtM1911/U_M1911_Suppressed"));
  assert(!weapon_pool_is_disabled("Gameplay/Weapons/SideArms/LugerP08/U_LugerP08"));

  /* Slot switch decision logic: pistol-only mode (slot 0 blocked, slot 1 allowed) */
  bool blocked = false;
  uint32_t sw = weapon_pool_eval_slot_switch(false, true, false, false, 0, &blocked);
  assert(blocked && sw == GAME_WEAPON_SLOT1_HASH);
  sw = weapon_pool_eval_slot_switch(false, true, false, false, 1, &blocked);
  assert(!blocked && sw == 0u);
  /* Blocked gadget in pistol-only mode switches back to slot 1 */
  sw = weapon_pool_eval_slot_switch(false, true, false, false, 2, &blocked);
  assert(blocked && sw == GAME_WEAPON_SLOT1_HASH);
  /* Primary-only mode (slot 0 allowed, slot 1 blocked) switches from slot 1 to slot 0 */
  sw = weapon_pool_eval_slot_switch(true, false, true, true, 1, &blocked);
  assert(blocked && sw == GAME_WEAPON_SLOT0_HASH);
  /* All firearms blocked suppresses fire with no switch target */
  sw = weapon_pool_eval_slot_switch(false, false, false, false, 0, &blocked);
  assert(blocked && sw == 0u);
  /* Gas mask / grenade / melee slots are unaffected */
  sw = weapon_pool_eval_slot_switch(false, true, false, false, 6, &blocked);
  assert(!blocked && sw == 0u);

  weapon_pool_clear();
  assert(weapon_pool_count() == 0u);
}

int main(void) {
  test_commorose_and_quick_commands();
  test_smoke_accuracy_and_hold_fire();
  test_lifecycle_accuracy_controller();
  test_shock_time_by_vibe();
  test_crosshair_turn_clamp();
  test_extended_tuning_and_defaults();
  test_weapon_pool_filter_and_slot_switch();
  printf("test_director_batch4: ALL PASSED\n");
  return 0;
}
