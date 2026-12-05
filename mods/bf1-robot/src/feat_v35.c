// Coordinator for v3.5 veneer hooks (driver takeover, vehicle unstuck, ops frontline) and telemetry
#include "proxy_internal.h"

volatile LONG repair_counts[R2_NSTATS];

void repair_metric(unsigned field) {
  if (field < R2_NSTATS) InterlockedIncrement(repair_counts + field);
}

void v35_summary(void) {
  LONG count[R2_NSTATS];
  for (unsigned i = 0; i < R2_NSTATS; ++i) count[i] = InterlockedExchange(repair_counts + i, 0);
  plog("v35_stats takeover=%ld seat_promote=%ld veh_unstuck=%ld ops_spawn_override=%ld ops_repush=%ld",
       count[0], count[1], count[2], count[3], count[4]);
}

#define R2_DECL(s) extern const BYTE r2_##s[], r2_##s##_end[], r2_##s##_slots[]
R2_DECL(promote);
R2_DECL(wait_crew);
R2_DECL(takeover);
R2_DECL(unstick);
R2_DECL(spawn);
R2_DECL(repush);
#define R2_VENEER(s) r2_##s, r2_##s##_end, r2_##s##_slots

static VeneerHook v35_hooks[] = {
  {0x85181, 5, V35_FEAT_TAKEOVER, "\xe8\x6a\x60\x06\x00",
   R2_VENEER(promote), (Addr)repair_promote, {0x85186, 0x85548}, {0}},
  {0x6cd40, 6, V35_FEAT_TAKEOVER, "\x8b\x15\xd2\x0e\xb4\x00",
   R2_VENEER(wait_crew), (Addr)repair_wait_crew, {0xbadc18, 0x6cd46, 0x6cc5b}, {0}},
  {0x6d208, 5, V35_FEAT_TAKEOVER, "\xe8\xd3\x85\x05\x00",
   R2_VENEER(takeover), (Addr)repair_takeover_count, {0xc57e0, 0x6d20d}, {0}},
  {0x96002, 12, V35_FEAT_UNSTUCK, "\x44\x0f\x2e\xfb\x7a\x06\x0f\x84\xd7\x00\x00\x00",
   R2_VENEER(unstick), (Addr)repair_drive, {0x9600e, 0x960e5}, {0}},
  {0x128c52, 8, V35_FEAT_OPS, "\x85\xf6\x0f\x88\x84\x01\x00\x00",
   R2_VENEER(spawn), (Addr)repair_spawn, {0x128c5a, 0x128dde}, {0}},
  {0xe939a, 5, V35_FEAT_OPS, "\xe8\x81\x78\x02\x00",
   R2_VENEER(repush), (Addr)repair_repush, {0xe939f}, {0}},
};

static VeneerHookGroup v35_group = {
  .name = "v35_hooks",
  .hooks = v35_hooks,
  .count = (unsigned)(sizeof(v35_hooks) / sizeof(*v35_hooks)),
  .active_mask = 0,
  .mod = 0,
  .relay = NULL,
};

void v35_install(HMODULE mod) {
  unsigned features = (g_tweaks.enable_driver_takeover ? V35_FEAT_TAKEOVER : 0u)
                    | (g_tweaks.enable_vehicle_unstuck ? V35_FEAT_UNSTUCK : 0u)
                    | (g_tweaks.enable_ops_frontline_fix ? V35_FEAT_OPS : 0u);
  if (!features) return;
  repair_mod = (Addr)mod;
  if (!veneer_install_group(&v35_group, (Addr)mod, features)) {
    plog("v35_hooks disabled: EXPECT or relay failed");
  }
}

void v35_watchdog(void) {
  veneer_watchdog_group(&v35_group);
}

bool v35_active(void) {
  return v35_group.active_mask != 0;
}
