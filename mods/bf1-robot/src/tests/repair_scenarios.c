#include "proxy_internal.h"
#include <assert.h>

static ULONGLONG wall;
static ULONGLONG test_wall(void) { return wall; }

static unsigned discarded, reroute;
static Addr test_driver_slot, test_crew_slot;
static Addr test_vehicle;

static void absjmp(Addr at, Addr fn) {
  memcpy((void *)at, "\xff\x25\0\0\0\0", 6);
  memcpy((void *)(at + 6), &fn, 8);
}

static BYTE not_boss(Addr p) { return ((const char *)p)[0] == 'B'; }
static unsigned ground(const char *s, const char *unused) { (void)unused; return s[0] == 'G' ? 2 : 1; }
static BYTE stub_enter(Addr p, Addr v, unsigned i) {
  assert(i == 0 && test_vehicle == v && test_driver_slot == 0 && test_crew_slot == p);
  *(unsigned *)(p + 0x1d30) = 0;
  test_driver_slot = p;
  test_crew_slot = 0;
  return 1;
}
static void discard(unsigned i) { assert(i == 1); ++discarded; }
static void corridor(unsigned i, unsigned use) { assert(i == 1); reroute = use; }

static void expect_pair(uint64_t raw, float throttle, float steer) {
  float p[2];
  memcpy(p, &raw, 8);
  assert(p[0] == throttle && p[1] == steer);
}

int main(void) {
  proxy_set_clock(test_wall);
  wall = 10000;
  Addr mod = (Addr)VirtualAlloc(NULL, 0xcc0000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
  assert(mod);
  *(Addr *)(mod + MOD_WORLD) = 0x400;
  *(uint64_t *)(mod + MOD_TICK) = 1000;
  repair_delay_ms = 2500;
  repair_mod = mod;
  absjmp(mod + 0x730c0, (Addr)not_boss);
  absjmp(mod + 0x7d6a0, (Addr)ground);
  absjmp(mod + 0x110a80, (Addr)discard);
  absjmp(mod + 0x110c20, (Addr)corridor);

  BYTE player[0x1e00] = {0};
  Addr seats[] = { (Addr)&test_driver_slot - 0xa8, (Addr)&test_crew_slot - 0xa8 };
  test_vehicle = 0x45678;
  CrewSnapshot v = {.entity = test_vehicle, .seats = (Addr)seats, .count = 2, .team = 1, .model = "Ground"};
  *(Addr *)(player + 0x1d38) = test_vehicle;
  *(unsigned *)(player + 0x1c34) = 1;
  *(unsigned *)(player + 0x1d30) = 1;
  test_crew_slot = (Addr)player;
  test_driver_slot = 0x1111;
  assert(!promote_to_driver(&v, (Addr)player, wall, stub_enter));
  test_driver_slot = 0;
  assert(!promote_to_driver(&v, (Addr)player, wall += 500, stub_enter));
  assert(!promote_to_driver(&v, (Addr)player, wall += 2400, stub_enter));
  assert(!promote_to_driver(&v, (Addr)player, wall += 101, NULL));
  assert(promote_to_driver(&v, (Addr)player, wall, stub_enter) && repair_counts[R2_PROMOTE] == 1);

  test_driver_slot = 0;
  test_crew_slot = 0;
  memset(seat_grace, 0, sizeof(seat_grace));
  assert(!repair_wait_crew(&v, 1)); // never occupied
  SeatGrace *state = seat_state(&v, wall);
  state->human_at = wall;
  state->vacant_at = 0;
  assert(repair_wait_crew(&v, 1));
  wall += 2501;
  assert(!repair_wait_crew(&v, 1)); // stock search resumes after grace
  repair_takeover_count(1, 2);
  assert(repair_counts[R2_TAKEOVER] == 1);

  BYTE rec[0xf30] = {0};
  *(Addr *)rec = test_vehicle;
  *(int *)(rec + 0xc54) = 10;
  rec[0xea2] = 1;
  expect_pair(repair_drive(rec, 1, 1, .2f), 1, .2f);
  wall += 2001;
  expect_pair(repair_drive(rec, 1, 1, .2f), 1, .2f); // stationary combat, even with drive input
  rec[0xea2] = 0;
  expect_pair(repair_drive(rec, 1, 0, .2f), 0, .2f);
  wall += 2001;
  expect_pair(repair_drive(rec, 1, 0, .2f), 0, .2f); // ordinary parked
  expect_pair(repair_drive(rec, 1, 1, .2f), 1, .2f);
  wall += 2001;
  expect_pair(repair_drive(rec, 1, 1, .2f), -.9f, -.85f);
  wall += 1000;
  expect_pair(repair_drive(rec, 1, -.5f, 0), -.9f, -.85f);
  wall += 801;
  expect_pair(repair_drive(rec, 1, 1, .2f), 0, 0);
  assert(!*(int *)(rec + 0xc54) && discarded == 1);
  *(int *)(rec + 0xc54) = 11;
  expect_pair(repair_drive(rec, 1, 1, .2f), 1, .2f);
  wall += 2001;
  expect_pair(repair_drive(rec, 1, 1, .2f), -.9f, .85f);
  assert(repair_counts[R2_UNSTUCK] == 2);

  OpsPoint p[] = {
    {.team = 1, .valid = 1, .non_base = 1, .front_distance = 30},
    {.team = 1, .valid = 1, .non_base = 1, .front_distance = 15, .nearby = 35},
    {.team = 1, .valid = 1, .non_base = 0, .front_distance = 1},
    {.team = 2, .valid = 1, .non_base = 1, .front_distance = 1},
  };
  Addr pts[] = {100, 101, 102, 103};
  assert(repair_spawn(p, pts, 4, 0) == 0);
  *(unsigned *)(mod + MOD_GAME_MODE) = 2;
  assert(repair_spawn(p, pts, 4, 0) == 1 && repair_counts[R2_SPAWN] == 1);
  assert(repair_spawn(p, pts, 0, -1) == -1);
  p[1].recent = 1;
  assert(repair_spawn(p, pts, 4, 0) == 0); // preserve native non-base priority cohort
  *(Addr *)(mod + MOD_ROSTER_PTRS + 8) = (Addr)player;
  *(Addr *)(player + 0x1d18) = 0x2222;
  SpotVec pos = {1, 2, 3};
  repair_repush(1, 1, &pos, 2);
  assert(reroute == 1);
  wall += 4000;
  repair_repush(1, 1, &pos, 2);
  assert(reroute == 0 && repair_counts[R2_REPUSH] == 1);
  wall += 4000;
  repair_repush(1, 1, &pos, 2);
  assert(reroute == 1); // no repeated clears during cooldown

  VirtualFree((void *)mod, 0, MEM_RELEASE);
  puts("PASS: native seat mock with grace and confirmation, empty foot search, parked combat, reverse and mirrored retry, Ops spawn and corridor repush");
  return 0;
}
