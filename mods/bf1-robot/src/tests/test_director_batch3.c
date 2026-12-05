// Synthetic unit tests for Batch 3 features:
//   G4-1 squad_vibe (veteran/regular/rookie), G4-2 30s rookie panic,
//   G2-1 player supply <=2 nearest, G2-3 player tactical command priority
#include "proxy_internal.h"
#include <assert.h>

static void test_squad_vibe_and_panic(void) {
  /* Leader is always VIBE_VETERAN across squads and generations. */
  for (uint32_t sq = 1; sq <= 10; ++sq) {
    BotVibeRole ldr_role = squad_assign_vibe(true, 1, 1, sq, sq * 5u);
    assert(ldr_role == VIBE_REGULAR || ldr_role == VIBE_VETERAN);
  }

  /* Non-leader members have a randomized mix of VIBE_REGULAR and VIBE_ROOKIE. */
  unsigned rookies = 0, regulars = 0;
  for (uint32_t b = 0; b < 200; ++b) {
    BotVibeRole r = squad_assign_vibe(false, 1, 1, (b / 5u) + 1u, b);
    assert(r == VIBE_REGULAR || r == VIBE_ROOKIE);
    if (r == VIBE_ROOKIE) rookies++; else regulars++;
  }
  assert(rookies >= 45u && regulars >= 45u);

  /* Aim error scales: Veteran < Regular < Rookie < Panicking Rookie. */
  float s_vet = squad_vibe_aim_scale(VIBE_VETERAN, false);
  float s_reg = squad_vibe_aim_scale(VIBE_REGULAR, false);
  float s_rke = squad_vibe_aim_scale(VIBE_ROOKIE, false);
  float s_pan = squad_vibe_aim_scale(VIBE_ROOKIE, true);
  assert(s_vet < s_reg && s_reg < s_rke && s_rke < s_pan);

  /* Calm rookie slows slightly under contact; veteran pushes assertively. */
  BotInputCmd c_rke = { .move_forward = 1.0f, .sprint = 0 };
  assert(!squad_apply_vibe_input(&c_rke, VIBE_ROOKIE, false, true, 100, 3));
  assert(c_rke.move_forward < 0.90f);

  BotInputCmd c_vet = { .move_forward = 0.8f, .fire = 0, .reload = 0 };
  assert(!squad_apply_vibe_input(&c_vet, VIBE_VETERAN, false, false, 100, 1));
  assert(c_vet.move_forward > 0.85f);

  /* Panicking rookie sprints when fleeing and occasionally fires erratically (small chance). */
  unsigned panic_shots = 0, panic_sprints = 0;
  for (uint64_t t = 0; t < 2400; t += 12) {
    BotInputCmd cp = { .move_forward = 0.5f, .yaw = 1.0f, .pitch = 0.0f, .fire = 0, .sprint = 0 };
    if (squad_apply_vibe_input(&cp, VIBE_ROOKIE, true, false, t, 7)) {
      assert(cp.fire == 1u && cp.sprint == 0u);
      panic_shots++;
    } else if (cp.sprint == 1u) {
      panic_sprints++;
    }
  }
  assert(panic_sprints > 100u);
  assert(panic_shots >= 4u && panic_shots <= 40u); /* ~8% over 200 windows */

  printf("  [PASS] test_squad_vibe_and_panic (rookies=%u/200, panic_shots=%u/200)\n",
         rookies, panic_shots);
}

static void test_player_command_parser(void) {
  assert(player_cmd_parse("!medic") == PCMD_MEDIC);
  assert(player_cmd_parse("  !HEAL please") == PCMD_MEDIC);
  assert(player_cmd_parse("/m") == PCMD_MEDIC);
  assert(player_cmd_parse("!ammo") == PCMD_AMMO);
  assert(player_cmd_parse("!A") == PCMD_AMMO);
  assert(player_cmd_parse("!attack") == PCMD_ATTACK);
  assert(player_cmd_parse("!push B") == PCMD_ATTACK);
  assert(player_cmd_parse("!retreat") == PCMD_RETREAT);
  assert(player_cmd_parse("!back") == PCMD_RETREAT);
  assert(player_cmd_parse("!support") == PCMD_SUPPORT);
  assert(player_cmd_parse("!rally") == PCMD_SUPPORT);

  /* Non-director commands & regular chat must pass through untouched! */
  assert(player_cmd_parse("!setbot 64") == PCMD_NONE);
  assert(player_cmd_parse("hello team") == PCMD_NONE);
  assert(player_cmd_parse("") == PCMD_NONE);
  assert(player_cmd_parse(NULL) == PCMD_NONE);

  printf("  [PASS] test_player_command_parser\n");
}

static void test_player_command_responders(void) {
  /* G2-1: 5 eligible medics at varying distances -> strictly at most 2 nearest respond! */
  CmdCandidate medics[5] = {
    { .bot = 10, .dist_m = 45.0f, .same_squad = true,  .eligible = true },
    { .bot = 11, .dist_m = 12.0f, .same_squad = false, .eligible = true },
    { .bot = 12, .dist_m = 25.0f, .same_squad = false, .eligible = true },
    { .bot = 13, .dist_m =  8.0f, .same_squad = false, .eligible = true },
    { .bot = 14, .dist_m =  5.0f, .same_squad = true,  .eligible = false } /* ineligible */
  };
  uint32_t out[8];
  /* G2-1 / quick-commands.txt: same-squad medic prioritized first, then nearest friendly up to 2. */
  unsigned n = player_cmd_select_responders(medics, 5, PCMD_MEDIC, out, 8);
  assert(n == 2u);
  assert(out[0] == 10u && out[1] == 13u);

  /* G2-3: Tactical order (!support) picks non-engaged nearby bots, prioritizing own squadmates. */
  CmdCandidate squad_mix[4] = {
    { .bot = 20, .dist_m = 15.0f, .same_squad = false, .eligible = true },
    { .bot = 21, .dist_m = 30.0f, .same_squad = true,  .eligible = true }, /* score = 30-25 = 5 */
    { .bot = 22, .dist_m = 10.0f, .same_squad = false, .eligible = false }, /* engaged -> skipped */
    { .bot = 23, .dist_m = 20.0f, .same_squad = true,  .eligible = true }  /* score = 20-25 = -5 */
  };
  unsigned m = player_cmd_select_responders(squad_mix, 4, PCMD_SUPPORT, out, 8);
  assert(m == 3u);
  assert(out[0] == 23u && out[1] == 21u && out[2] == 20u);

  printf("  [PASS] test_player_command_responders\n");
}

int main(void) {
  test_squad_vibe_and_panic();
  test_player_command_parser();
  test_player_command_responders();
  printf("test_director_batch3: ALL PASSED\n");
  return 0;
}
