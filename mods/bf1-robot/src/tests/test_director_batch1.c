// Synthetic unit tests for Batch 1 Director features and CallHook x64 dispatch
#include "proxy_internal.h"
#include <assert.h>

static int g_callhook_orig_hits = 0;
static int g_callhook_wrap_hits = 0;

static int test_callhook_wrapper(int a, int b, int c, int d, int e, float f) {
  g_callhook_wrap_hits++;
  return a + b * 10 + c * 100 + d * 1000 + e * 10000 + (int)(f * 10.0f);
}

static void test_callhook_live_dispatch(void) {
  /* Allocate an executable page containing:
       sub rsp, 0x38
       mov dword ptr [rsp+0x20], 5        ; arg5 = 5
       mov dword ptr [rsp+0x28], 0x40200000 ; arg6 = 2.5f
       mov ecx, 1; mov edx, 2; mov r8d, 3; mov r9d, 4
       call +0x00000000  (placeholder 5-byte CALL at offset 0x30)
       add rsp, 0x38
       ret
     Install CallHook at offset 0x30 and execute the generated function! */
  BYTE *page = (BYTE *)VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
  assert(page != NULL);
  memset(page, 0x90, 4096);

  static const BYTE prologue[] = {
    0x48, 0x83, 0xec, 0x38,                         /* sub rsp, 0x38 */
    0xc7, 0x44, 0x24, 0x20, 0x05, 0x00, 0x00, 0x00, /* mov dword [rsp+0x20], 5 */
    0xc7, 0x44, 0x24, 0x28, 0x00, 0x00, 0x20, 0x40, /* mov dword [rsp+0x28], 2.5f */
    0xb9, 0x01, 0x00, 0x00, 0x00,                   /* mov ecx, 1 */
    0xba, 0x02, 0x00, 0x00, 0x00,                   /* mov edx, 2 */
    0x41, 0xb8, 0x03, 0x00, 0x00, 0x00,             /* mov r8d, 3 */
    0x41, 0xb9, 0x04, 0x00, 0x00, 0x00              /* mov r9d, 4 */
  };
  static const BYTE call_site[5] = { 0xe8, 0x11, 0x22, 0x33, 0x44 };
  static const BYTE epilogue[] = {
    0x48, 0x83, 0xc4, 0x38,                         /* add rsp, 0x38 */
    0xc3                                            /* ret */
  };

  size_t call_rva = sizeof(prologue);
  memcpy(page, prologue, sizeof(prologue));
  memcpy(page + call_rva, call_site, sizeof(call_site));
  memcpy(page + call_rva + 5, epilogue, sizeof(epilogue));

  DWORD old = 0;
  assert(VirtualProtect(page, 4096, PAGE_EXECUTE_READ, &old));

  /* Mismatch EXPECT must fail cleanly without touching target bytes. */
  CallHook bad_hooks[1] = {
    { (unsigned)call_rva, 1u, "\xe8\x99\x99\x99\x99", (Addr)test_callhook_wrapper, {0} }
  };
  CallHookGroup bad_grp = { "bad_call", bad_hooks, 1, 0, 0, NULL };
  assert(!call_hook_install_group(&bad_grp, (Addr)page, 1u));
  assert(memcmp(page + call_rva, call_site, 5) == 0);

  /* Valid EXPECT installs 0xE8 rel32 -> 16-byte RX relay stub -> C wrapper preserving all 6 args. */
  CallHook hooks[1] = {
    { (unsigned)call_rva, 1u, "\xe8\x11\x22\x33\x44", (Addr)test_callhook_wrapper, {0} }
  };
  CallHookGroup grp = { "test_call", hooks, 1, 0, 0, NULL };
  assert(call_hook_install_group(&grp, (Addr)page, 1u));
  assert(page[call_rva] == 0xe8);

  g_callhook_orig_hits = 0;
  g_callhook_wrap_hits = 0;
  typedef int (*ThunkFn)(void);
  int res = ((ThunkFn)(void *)page)();
  assert(g_callhook_wrap_hits == 1);
  assert(res == 1 + 20 + 300 + 4000 + 50000 + 25);

  call_hook_watchdog_group(&grp);
  VirtualFree(grp.relay, 0, MEM_RELEASE);
  VirtualFree(page, 0, MEM_RELEASE);
  printf("  [PASS] test_callhook_live_dispatch (res=%d)\n", res);
}

static void test_kit_balance(void) {
  /* Simulate spawning 64 teammates with a pathological all-Assault fallback preference (pref=0). */
  uint32_t counts[4] = {0, 0, 0, 0};
  for (uint32_t i = 0; i < 64; ++i) {
    uint32_t c = kit_balance_choose(counts, 0u, i * 13u + 7u);
    assert(c < 4u);
    counts[c]++;
  }
  for (uint32_t c = 0; c < 4; ++c) {
    /* Strict 25% +- 15% => [10%, 40%] => [7, 25] out of 64; our algorithm actually hits ~16 each. */
    assert(counts[c] >= 12u && counts[c] <= 20u);
  }

  /* Verify below-10% floor rescue: counts = {10, 10, 10, 2} (total=32; class 3 is 6.25% < 10%). */
  uint32_t skewed[4] = {10, 10, 10, 2};
  assert(kit_balance_choose(skewed, 0u, 1u) == 3u);

  /* Verify above-40% ceiling block: counts = {4, 2, 2, 2} (total=10; pref=0 would make 5/11 = 45.4%). */
  uint32_t cap_test[4] = {4, 2, 2, 2};
  uint32_t picked = kit_balance_choose(cap_test, 0u, 0u);
  assert(picked != 0u);

  printf("  [PASS] test_kit_balance (64-bot dist=%u/%u/%u/%u)\n",
         counts[0], counts[1], counts[2], counts[3]);
}

static void test_two_stage_revive(void) {
  ReviveBotState st;
  memset(&st, 0, sizeof(st));
  RevivePolicy pol = { .commit_dist_m = 4.0f, .threat_dist_m = 18.0f, .under_fire_ticks = 120u };

  /* Stage 1 (assessing): far from corpse (14m), no enemy, full HP -> PASS (approach). */
  assert(revive_evaluate_step(&st, 0x1000, 0x2000, 100, 100.0f, false, 999.0f, 14.0f, 0, &pol)
         == REVIVE_ACT_PASS);
  assert(st.stage == REVIVE_STAGE_ASSESSING);

  /* Stage 1: enemy spotted within 12m (< 18m threat_dist) -> CANCEL_THREAT! */
  assert(revive_evaluate_step(&st, 0x1000, 0x2000, 110, 100.0f, true, 12.0f, 10.0f, 0, &pol)
         == REVIVE_ACT_CANCEL_THREAT);

  /* Fresh attempt on new corpse 0x3000: takes 15 damage while assessing -> CANCEL_THREAT! */
  assert(revive_evaluate_step(&st, 0x1000, 0x3000, 200, 100.0f, false, 999.0f, 12.0f, 0, &pol)
         == REVIVE_ACT_PASS);
  assert(revive_evaluate_step(&st, 0x1000, 0x3000, 210, 85.0f, false, 999.0f, 9.0f, 0, &pol)
         == REVIVE_ACT_CANCEL_THREAT);

  /* Fresh attempt on corpse 0x4000: reaches commit radius (3.5m <= 4.0m) -> LOCK_COMMITTED! */
  assert(revive_evaluate_step(&st, 0x1000, 0x4000, 400, 100.0f, false, 999.0f, 8.0f, 0, &pol)
         == REVIVE_ACT_PASS);
  assert(revive_evaluate_step(&st, 0x1000, 0x4000, 420, 100.0f, false, 999.0f, 3.5f, 0, &pol)
         == REVIVE_ACT_LOCK_COMMITTED);
  assert(st.stage == REVIVE_STAGE_COMMITTED);

  /* Stage 2 committed: even under heavy fire AND close enemy (4m), remains LOCK_COMMITTED! */
  assert(revive_evaluate_step(&st, 0x1000, 0x4000, 430, 40.0f, true, 4.0f, 2.0f, 1, &pol)
         == REVIVE_ACT_LOCK_COMMITTED);
  assert(revive_evaluate_step(&st, 0x1000, 0x4000, 440, 20.0f, true, 2.5f, 1.5f, 2, &pol)
         == REVIVE_ACT_LOCK_COMMITTED);

  printf("  [PASS] test_two_stage_revive\n");
}

static void test_grenade_at_priority(void) {
  /* Against armor: AT (7) allowed, Frag/Impact/Mini (0,1,2) suppressed. */
  assert(grenade_should_allow(7u, true, true, 20.0f, false, true));
  assert(!grenade_should_allow(0u, true, true, 20.0f, false, true));
  assert(!grenade_should_allow(1u, true, true, 20.0f, false, true));
  assert(!grenade_should_allow(2u, true, true, 20.0f, false, true));

  /* Against infantry: AT conserved at long range (>16m) outside wave, allowed close or in wave. */
  assert(!grenade_should_allow(7u, false, true, 28.0f, false, true));
  assert(grenade_should_allow(7u, false, true, 12.0f, false, true));
  assert(grenade_should_allow(7u, false, true, 28.0f, true, true));

  /* Against infantry: Frag/Gas/Incendiary allowed; open-field Smoke suppressed outside wave. */
  assert(grenade_should_allow(0u, false, true, 22.0f, false, true));
  assert(grenade_should_allow(3u, false, true, 22.0f, false, true));
  assert(!grenade_should_allow(5u, false, true, 22.0f, false, true));
  assert(grenade_should_allow(5u, false, true, 22.0f, true, true));

  /* Feature disabled -> always pass through. */
  assert(grenade_should_allow(0u, true, true, 20.0f, false, false));

  printf("  [PASS] test_grenade_at_priority\n");
}

static void test_director_waves_and_pacing(void) {
  DirectorState st;
  memset(&st, 0, sizeof(st));
  DirectorObjSample objs[2] = {
    { 1, 2, 1.0f, { 100.0f, 0.0f, 100.0f } },
    { 1, 2, 1.0f, { 300.0f, 0.0f, 300.0f } }
  };

  /* Init + 3 warmup samples should never trigger wave even if values fluctuate. */
  assert(!director_update_objectives(&st, 1, 1000, objs, 2, 240, 600, 3));
  assert(!director_update_objectives(&st, 1, 2000, objs, 2, 240, 600, 3));
  assert(!director_update_objectives(&st, 1, 3000, objs, 2, 240, 600, 3));
  assert(!director_update_objectives(&st, 1, 4000, objs, 2, 240, 600, 3));
  assert(!st.wave_active);

  /* Objective 0 capture progress shifts by 0.05 -> Wave 1 triggers (240s duration). */
  objs[0].progress = 0.95f;
  assert(director_update_objectives(&st, 1, 5000, objs, 2, 240, 600, 3));
  assert(st.wave_active && st.waves_triggered == 1);
  assert(director_bot_in_wave(&st, (SpotVec){ 130.0f, 0.0f, 110.0f }, 95.0f));
  assert(!director_bot_in_wave(&st, (SpotVec){ 300.0f, 0.0f, 300.0f }, 95.0f));

  /* Wave expires at t = 5000 + 240000 = 245000; enters 600s cooldown until 845000. */
  objs[0].progress = 0.50f;
  assert(!director_update_objectives(&st, 1, 245000, objs, 2, 240, 600, 3));
  assert(!st.wave_active);

  /* During cooldown (t = 500000): progress change must NOT trigger wave. */
  objs[0].progress = 0.10f;
  assert(!director_update_objectives(&st, 1, 500000, objs, 2, 240, 600, 3));
  assert(!st.wave_active && st.waves_triggered == 1);

  /* After cooldown (t = 846000): owner change triggers Wave 2! */
  objs[0].owner = 1;
  assert(director_update_objectives(&st, 1, 846000, objs, 2, 240, 600, 3));
  assert(st.wave_active && st.waves_triggered == 2);

  /* Generation change (new map) cleanly resets wave count & active state. */
  assert(!director_update_objectives(&st, 2, 900000, objs, 2, 240, 600, 3));
  assert(!st.wave_active && st.waves_triggered == 0 && st.generation == 2);

  /* Pacing: attacker outside wave under contact/casualty slows down and holds sprint. */
  BotInputCmd cmd = { .move_forward = 1.0f, .move_strafe = 0.0f, .fire = 0, .reload = 0, .sprint = 1 };
  director_apply_input_pacing(&cmd, true, false, true, false, true);
  assert(cmd.move_forward < 0.5f && cmd.sprint == 0u);

  /* Pacing: inside charge wave -> sprint engaged, forward speed untouched. */
  BotInputCmd wave_cmd = { .move_forward = 0.9f, .fire = 0, .reload = 0, .sprint = 0 };
  director_apply_input_pacing(&wave_cmd, true, true, true, false, true);
  assert(wave_cmd.move_forward > 0.85f && wave_cmd.sprint == 1u);

  /* Aim error scaling: defender < 1.0 < attacker outside wave. */
  assert(director_aim_error_scale(false, true, false, true) < 1.0f);
  assert(director_aim_error_scale(true, false, false, true) > 1.0f);

  printf("  [PASS] test_director_waves_and_pacing\n");
}

static void test_director_tweaks_ini(void) {
  WCHAR tmpdir[MAX_PATH], inipath[MAX_PATH];
  assert(GetTempPathW(MAX_PATH, tmpdir) > 0);
  swprintf(inipath, MAX_PATH, L"%sbf1bot_dir_test_%lu.ini", tmpdir, GetCurrentProcessId());
  FILE *f = _wfopen(inipath, L"wb");
  assert(f != NULL);
  const char *body =
    "[director]\r\n"
    "enable_kit_balance=0\r\n"
    "enable_two_stage_revive=1\r\n"
    "enable_squad_revive_priority=0\r\n"
    "enable_at_grenade_priority=1\r\n"
    "enable_defender_balance=0\r\n"
    "enable_charge_waves=1\r\n"
    "charge_wave_duration_s=999\r\n"
    "charge_wave_cooldown_s=100\r\n";
  fwrite(body, 1, strlen(body), f);
  fclose(f);

  TweaksConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  tweaks_load(inipath, &cfg);
  DeleteFileW(inipath);

  assert(!cfg.enable_kit_balance);
  assert(cfg.enable_two_stage_revive);
  assert(!cfg.enable_squad_revive_priority);
  assert(cfg.enable_at_grenade_priority);
  assert(!cfg.enable_defender_balance);
  assert(cfg.enable_charge_waves);
  assert(cfg.charge_wave_duration_s == 360u); /* clamped max */
  assert(cfg.charge_wave_cooldown_s == 120u); /* clamped min */

  printf("  [PASS] test_director_tweaks_ini\n");
}

int main(void) {
  test_callhook_live_dispatch();
  test_kit_balance();
  test_two_stage_revive();
  test_grenade_at_priority();
  test_director_waves_and_pacing();
  test_director_tweaks_ini();
  printf("test_director_batch1: ALL PASSED\n");
  return 0;
}
