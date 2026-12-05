// Unit tests for generic veneer hook installer, tweaks INI loader, and patch preflight
#include "proxy_internal.h"
#include <assert.h>

extern const BYTE r2_repush[], r2_repush_end[], r2_repush_slots[];

static void dummy_handler(void) {}

static void test_tweaks_load(void) {
  WCHAR tmp[MAX_PATH], ini[MAX_PATH];
  DWORD n = GetTempPathW(MAX_PATH, tmp);
  assert(n && n < MAX_PATH && GetTempFileNameW(tmp, L"twk", 0, ini));

  /* Empty INI -> defaults */
  TweaksConfig cfg;
  tweaks_load(ini, &cfg);
  assert(cfg.grenade_base_cooldown_pct == 55);
  assert(cfg.grenade_dense_contact_ms == 220);
  assert(cfg.enable_passenger_approach == true);
  assert(cfg.enable_driver_takeover == true);
  assert(cfg.driver_takeover_delay_ms == 2500);
  assert(cfg.enable_vehicle_unstuck == true);
  assert(cfg.enable_ops_frontline_fix == true);

  /* Out-of-bounds values fall back to defaults */
  assert(WritePrivateProfileStringW(L"grenades", L"base_cooldown_pct", L"999", ini));
  assert(WritePrivateProfileStringW(L"grenades", L"dense_contact_ms", L"10", ini));
  assert(WritePrivateProfileStringW(L"vehicles", L"driver_takeover_delay_ms", L"99999", ini));
  assert(WritePrivateProfileStringW(L"vehicles", L"enable_passenger_approach", L"0", ini));
  assert(WritePrivateProfileStringW(L"operations", L"enable_ops_frontline_fix", L"0", ini));
  tweaks_load(ini, &cfg);
  assert(cfg.grenade_base_cooldown_pct == 55);
  assert(cfg.grenade_dense_contact_ms == 220);
  assert(cfg.driver_takeover_delay_ms == 2500);
  assert(cfg.enable_passenger_approach == false);
  assert(cfg.enable_ops_frontline_fix == false);

  /* Valid custom values */
  assert(WritePrivateProfileStringW(L"grenades", L"base_cooldown_pct", L"80", ini));
  assert(WritePrivateProfileStringW(L"grenades", L"dense_contact_ms", L"350", ini));
  assert(WritePrivateProfileStringW(L"vehicles", L"driver_takeover_delay_ms", L"4000", ini));
  tweaks_load(ini, &cfg);
  assert(cfg.grenade_base_cooldown_pct == 80);
  assert(cfg.grenade_dense_contact_ms == 350);
  assert(cfg.driver_takeover_delay_ms == 4000);

  /* Generic clamped uint reader */
  assert(WritePrivateProfileStringW(L"test", L"low", L"-5", ini));
  assert(WritePrivateProfileStringW(L"test", L"high", L"9999", ini));
  assert(WritePrivateProfileStringW(L"test", L"bad", L"abc", ini));
  assert(WritePrivateProfileStringW(L"test", L"ok", L"42 ; comment", ini));
  assert(ini_read_uint(ini, L"test", L"low", 50, 10, 100) == 10);
  assert(ini_read_uint(ini, L"test", L"high", 50, 10, 100) == 100);
  assert(ini_read_uint(ini, L"test", L"bad", 50, 10, 100) == 50);
  assert(ini_read_uint(ini, L"test", L"ok", 50, 10, 100) == 42);

  assert(DeleteFileW(ini));
  puts("PASS: tweaks_load defaults, bounds fallback, custom values, and ini_read_uint");
}

static void test_veneer_group(void) {
  BYTE *mod = VirtualAlloc(NULL, 0x10000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
  assert(mod);

  const char *expect1 = "\xe8\x11\x22\x33\x44";
  const char *expect2 = "\x85\xf6\x0f\x88\x84\x01\x00\x00";
  memcpy(mod + 0x1000, expect1, 5);
  memcpy(mod + 0x2000, expect2, 8);

  VeneerHook hooks[2] = {
    {0x1000, 5, 1u, expect1, r2_repush, r2_repush_end, r2_repush_slots, (Addr)dummy_handler, {0x1005}, {0}},
    {0x2000, 8, 2u, expect2, r2_repush, r2_repush_end, r2_repush_slots, (Addr)dummy_handler, {0x2008}, {0}},
  };
  VeneerHookGroup group = {.name = "unit_test_hooks", .hooks = hooks, .count = 2};

  /* Corrupt second EXPECT -> whole batch fails and writes zero bytes to first */
  mod[0x2000] = 0xCC;
  assert(!veneer_install_group(&group, (Addr)mod, 3u));
  assert(!memcmp(mod + 0x1000, expect1, 5));
  assert(group.active_mask == 0 && group.relay == NULL);

  /* Feature mask selecting only hook 0 succeeds even while hook 1 is mismatched */
  assert(veneer_install_group(&group, (Addr)mod, 1u));
  assert(group.active_mask == 1u && group.relay != NULL);
  assert(mod[0x1000] == 0xE9);
  assert(mod[0x2000] == 0xCC);

  /* Verify relay page is PAGE_EXECUTE_READ and JMP target + slots match */
  MEMORY_BASIC_INFORMATION mbi;
  assert(VirtualQuery(group.relay, &mbi, sizeof(mbi)) && mbi.Protect == PAGE_EXECUTE_READ);
  int32_t disp = 0;
  memcpy(&disp, mod + 0x1001, 4);
  Addr target = (Addr)(mod + 0x1005) + (intptr_t)disp;
  assert(target == (Addr)group.relay);
  size_t slot_off = (size_t)(r2_repush_slots - r2_repush);
  Addr slot_fn = 0, slot_cont = 0;
  memcpy(&slot_fn, group.relay + slot_off, sizeof(Addr));
  memcpy(&slot_cont, group.relay + slot_off + 8, sizeof(Addr));
  assert(slot_fn == (Addr)dummy_handler);
  assert(slot_cont == (Addr)mod + 0x1005);

  /* Watchdog passes intact */
  veneer_watchdog_group(&group);

  VirtualFree(group.relay, 0, MEM_RELEASE);
  VirtualFree(mod, 0, MEM_RELEASE);
  puts("PASS: veneer_install_group EXPECT atomicity, feature mask, RX relay, slots, and watchdog");
}

static void test_patch_preflight(void) {
  BYTE *img = VirtualAlloc(NULL, 0x2000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
  assert(img);

  PATCH p;
  memset(&p, 0, sizeof(p));
  p.rva = 0x200;
  p.len = 4;
  memcpy(p.expect, "\x10\x20\x30\x40", 4);
  memcpy(p.mask, "\x01\x01\x01\x01", 4);
  memcpy(p.repl, "\x90\x90\x90\x90", 4);
  memcpy(p.hasrepl, "\x01\x01\x01\x01", 4);

  /* Expect match */
  memcpy(img + 0x200, "\x10\x20\x30\x40", 4);
  assert(patch_preflight((HMODULE)img, 0x2000, &p) && p.applied == 0);

  /* Already patched -> applied=2 */
  memcpy(img + 0x200, "\x90\x90\x90\x90", 4);
  assert(patch_preflight((HMODULE)img, 0x2000, &p) && p.applied == 2);

  /* Mismatch -> fails */
  p.applied = 0;
  memcpy(img + 0x200, "\xAA\xBB\xCC\xDD", 4);
  assert(!patch_preflight((HMODULE)img, 0x2000, &p));

  /* Out of bounds -> fails */
  p.rva = 0x1FFE;
  assert(!patch_preflight((HMODULE)img, 0x2000, &p));

  VirtualFree(img, 0, MEM_RELEASE);
  puts("PASS: patch_preflight match, idempotent already-patched, mismatch, and bounds check");
}

int main(void) {
  test_tweaks_load();
  test_veneer_group();
  test_patch_preflight();
  return 0;
}
