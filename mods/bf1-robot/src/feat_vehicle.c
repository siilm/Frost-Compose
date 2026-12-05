// Feature: Vehicle passenger approach, driver seat takeover, and stuck-vehicle recovery (v3.5)
#include "proxy_internal.h"

/* ---- Passenger approach relays (AutoBoard hooks) ---- */
static Addr vehicle_mod;
static bool vehicle_hooks_on, passenger_approach;
static SRWLOCK vehicle_track_lock = SRWLOCK_INIT;
static struct {
  Addr world, vehicle, driver;
  uint64_t tick;
  SpotVec pos;
  bool slow;
} vehicle_track;

static bool vehicle_slow(Addr world, Addr vehicle, Addr driver, uint64_t tick, SpotVec pos) {
  AcquireSRWLockExclusive(&vehicle_track_lock);
  uint64_t elapsed = tick - vehicle_track.tick;
  if (vehicle_track.world != world || vehicle_track.vehicle != vehicle ||
      vehicle_track.driver != driver || elapsed > 90) {
    vehicle_track.world = world;
    vehicle_track.vehicle = vehicle;
    vehicle_track.driver = driver;
    vehicle_track.tick = tick;
    vehicle_track.pos = pos;
    vehicle_track.slow = false;
  } else if (elapsed >= 12) {
    float x = pos.x - vehicle_track.pos.x, y = pos.y - vehicle_track.pos.y;
    float z = pos.z - vehicle_track.pos.z;
    float travel = 2.5f * (float)elapsed / 60.0f;
    vehicle_track.slow = x * x + y * y + z * z <= travel * travel;
    vehicle_track.pos = pos;
    vehicle_track.tick = tick;
  }
  bool slow = vehicle_track.slow;
  ReleaseSRWLockExclusive(&vehicle_track_lock);
  return slow;
}

static bool vehicle_passenger_target(Addr driver, const CrewSnapshot *v, const BYTE *frame, bool *in_range) {
  unsigned team;
  memcpy(&team, frame + 0x54, sizeof(team));
  if (!v->entity || !v->seats || v->count < 2 || v->count > 64 ||
      (team != 1 && team != 2) || (v->team && v->team != team) ||
      !v->model[0] || !memchr(v->model, 0, sizeof(v->model))) return false;
  const SpotVec *bot;
  memcpy(&bot, frame + 0x78, sizeof(bot));
  const float dx = bot->x - v->pos.x, dz = bot->z - v->pos.z;
  const float d2 = dx * dx + dz * dz;
  if (!(d2 <= 18.0f * 18.0f && fabsf(bot->y - v->pos.y) < 3.0f)) return false;
  if (spot_ptr(driver + 0x1d38) != v->entity ||
      !((CrewPredicate)(vehicle_mod + 0xde380))(driver) ||
      ((unsigned (*)(Addr))(vehicle_mod + 0x40dd0))(driver + 0x1c34) != team ||
      ((CrewPredicate)(vehicle_mod + 0x730c0))((Addr)v->model) ||
      ((CrewClass)(vehicle_mod + 0x7d6a0))(v->model, NULL) != 2) return false;

  bool vacant = false;
  for (unsigned i = 1; i < v->count && i <= 2; ++i) {
    Addr seat = 0, occupant = 0;
    if (read_exact((const void *)(v->seats + sizeof(Addr) * i), &seat, sizeof(seat)) && seat &&
        read_exact((const void *)(seat + 0xa8), &occupant, sizeof(occupant)) && !occupant) {
      vacant = true;
      break;
    }
  }
  if (!vacant) return false;

  Addr world = spot_ptr(vehicle_mod + MOD_WORLD);
  uint64_t tick = spot_ptr(vehicle_mod + MOD_TICK);
  *in_range = d2 < 25.0f;
  return world && vehicle_slow(world, v->entity, driver, tick, v->pos);
}

static Addr vehicle_candidate(Addr slot, const CrewSnapshot *v, const BYTE *frame) {
  Addr driver = ((CrewRead)(vehicle_mod + 0x413e0))(slot);
  observe_driver(driver, v, frame);
  if (!passenger_approach) return driver;
  bool in_range;
  if (driver && vehicle_passenger_target(driver, v, frame, &in_range) && !in_range) return 0;
  return driver;
}

/* 0 = continue native checks and route; 1 = native cancellation; 2 = hand off to the next stock scan. */
static int vehicle_follow(Addr slot, const CrewSnapshot *v, const BYTE *frame, BYTE *record) {
  Addr driver = ((CrewRead)(vehicle_mod + 0x413e0))(slot);
  if (!driver) return 0;
  if (!passenger_approach) return 1;
  bool in_range;
  if (!vehicle_passenger_target(driver, v, frame, &in_range)) return 1;
  if (!in_range) return 0;

  uint64_t start, tick = spot_ptr(vehicle_mod + MOD_TICK);
  memcpy(&start, record + 0x40, sizeof(start));
  if (tick - start > 1800) return 1;

  unsigned bot;
  const SpotVec *pos;
  Addr input;
  memcpy(&bot, frame + 0x74, sizeof(bot));
  memcpy(&pos, frame + 0x78, sizeof(pos));
  memcpy(&input, (const BYTE *)v - 0x10, sizeof(input));
  if (((BYTE (*)(unsigned, const SpotVec *, Addr))(vehicle_mod + 0xc8700))(bot, pos, input))
    return 1;

  ((void (*)(unsigned, const char *))(vehicle_mod + 0x76b40))(bot, "passenger_handoff");
  /* Only arrival skips the native 180-tick cancellation backoff; next scan still owns entry. */
  memcpy(record + 0x28, &tick, sizeof(tick));
  return 2;
}

static struct {
  unsigned rva, len;
  const char *expect;
  BYTE applied[14];
} vehicle_hooks[] = {
  {0x6cbd1, 5, "\xe8\x0a\x48\xfd\xff", {0}},
  {0x6cf55, 14, "\xe8\x86\x44\xfd\xff\x48\x85\xc0\x0f\x85\x34\x06\x00\x00", {0}},
};
#define VEHICLE_NHOOK (sizeof(vehicle_hooks) / sizeof(*vehicle_hooks))

static void vehicle_rel32(BYTE *at, Addr dest) {
  int32_t disp = (int32_t)(dest - (Addr)(at + 4));
  memcpy(at, &disp, sizeof(disp));
}

static bool vehicle_install_hooks(Addr mod) {
  for (unsigned i = 0; i < VEHICLE_NHOOK; ++i)
    if (!spot_bytes(mod + vehicle_hooks[i].rva, vehicle_hooks[i].expect, vehicle_hooks[i].len))
      return false;

  SYSTEM_INFO si;
  GetSystemInfo(&si);
  BYTE *relay = alloc_near_relay(mod);
  if (!relay) return false;
  /* Scan keeps the original CALL frame. Follow replaces CALL/test/jnz, so its entry RSP is pre-CALL. */
  static const BYTE scan[] =
    "\x48\x8d\x55\xf0" "\x4c\x8d\x44\x24\x08" "\xff\x25\0\0\0\0";
  static const BYTE follow[] =
    "\x48\x8d\x55\xf0" "\x49\x89\xe0" "\x4d\x89\xe9"
    "\xff\x15\x16\0\0\0" "\x83\xf8\x02" "\x0f\x84\0\0\0\0"
    "\x85\xc0" "\x0f\x85\0\0\0\0" "\xe9\0\0\0\0";
  BYTE *p = relay + 32;
  Addr scan_fn = (Addr)vehicle_candidate, follow_fn = (Addr)vehicle_follow;
  memcpy(relay, scan, sizeof(scan) - 1);
  memcpy(relay + sizeof(scan) - 1, &scan_fn, sizeof(scan_fn));
  memcpy(p, follow, sizeof(follow) - 1);
  memcpy(p + sizeof(follow) - 1, &follow_fn, sizeof(follow_fn));
  vehicle_rel32(p + 21, mod + 0x6d5a6);
  vehicle_rel32(p + 29, mod + 0x6d597);
  vehicle_rel32(p + 34, mod + 0x6cf63);

  DWORD old;
  if (!VirtualProtect(relay, si.dwPageSize, PAGE_EXECUTE_READ, &old) ||
      !FlushInstructionCache(GetCurrentProcess(), relay, si.dwPageSize)) {
    VirtualFree(relay, 0, MEM_RELEASE);
    return false;
  }
  unsigned pages = 0;
  for (unsigned i = 0; i < VEHICLE_NHOOK; ++i) {
    BYTE *at = (BYTE *)mod + vehicle_hooks[i].rva;
    size_t len = vehicle_hooks[i].len;
    Addr mask = ~((Addr)si.dwPageSize - 1);
    if (!allow_page(g_patch_pages, &pages, (BYTE *)((Addr)at & mask), si.dwPageSize) ||
        !allow_page(g_patch_pages, &pages, (BYTE *)((Addr)(at + len - 1) & mask), si.dwPageSize)) {
      restore_pages(g_patch_pages, pages, si.dwPageSize);
      VirtualFree(relay, 0, MEM_RELEASE);
      return false;
    }
    BYTE *bytes = vehicle_hooks[i].applied;
    memset(bytes, 0x90, len);
    bytes[0] = i ? 0xe9 : 0xe8;
    int32_t d = (int32_t)((Addr)(i ? p : relay) - (Addr)(at + 5));
    memcpy(bytes + 1, &d, sizeof(d));
  }
  vehicle_mod = mod;
  for (unsigned i = 0; i < VEHICLE_NHOOK; ++i) {
    BYTE *at = (BYTE *)mod + vehicle_hooks[i].rva;
    memcpy(at, vehicle_hooks[i].applied, vehicle_hooks[i].len);
    FlushInstructionCache(GetCurrentProcess(), at, vehicle_hooks[i].len);
  }
  restore_pages(g_patch_pages, pages, si.dwPageSize);
  return true;
}

void vehicle_install(HMODULE mod) {
  passenger_approach = g_tweaks.enable_passenger_approach;
  if (!passenger_approach && !repair_takeover) {
    plog("vehicle_hooks disabled: enable_passenger_approach is off");
    return;
  }
  vehicle_hooks_on = vehicle_install_hooks((Addr)mod);
  plog(vehicle_hooks_on ? "vehicle_hooks installed=2" : "vehicle_hooks disabled: EXPECT or relay failed");
}

void vehicle_watchdog(void) {
  if (!vehicle_hooks_on) return;
  unsigned ok = 0;
  for (unsigned i = 0; i < VEHICLE_NHOOK; ++i)
    ok += spot_bytes(vehicle_mod + vehicle_hooks[i].rva, vehicle_hooks[i].applied, vehicle_hooks[i].len);
  plog("vehicle_hooks watchdog intact=%u total=%u%s", ok, (unsigned)VEHICLE_NHOOK,
       ok == VEHICLE_NHOOK ? "" : " REVERTED detected; live code left untouched");
}

/* ---- Driver takeover & stuck vehicle recovery (v3.5 veneers) ---- */
Addr repair_mod = 0;
unsigned repair_delay_ms = 2500;
bool repair_takeover = false;
SeatGrace seat_grace[64];

SeatGrace *seat_state(const CrewSnapshot *v, ULONGLONG now) {
  Addr world = spot_ptr(repair_mod + MOD_WORLD);
  SeatGrace *s = seat_grace + (((v->entity >> 4) ^ (v->entity >> 13)) & 63);
  if (!world || s->world != world || s->vehicle != v->entity || s->seats != v->seats ||
      now - s->seen > 12000)
    *s = (SeatGrace){.world = world, .vehicle = v->entity, .seats = v->seats};
  s->seen = now;
  return s;
}

static bool crew_ground(const CrewSnapshot *v, unsigned team) {
  return v->entity && v->seats && v->count && v->count <= 64 && (team == 1 || team == 2) &&
    (!v->team || v->team == team) && v->model[0] && memchr(v->model, 0, sizeof(v->model)) &&
    ((CrewClass)(repair_mod + 0x7d6a0))(v->model, NULL) == 2 &&
    !((CrewPredicate)(repair_mod + 0x730c0))((Addr)v->model);
}

/* A missing seat object is not a free seat. */
static Addr seat_occupant(const CrewSnapshot *v, unsigned seat) {
  Addr at = spot_ptr(v->seats + 8 * seat), player;
  return at && spot_read(at + 0xa8, &player, sizeof(player)) ? player : UINTPTR_MAX;
}

static bool seat_engine_ready(void) {
  static const BYTE expected[] = {0x48,0x8b,0xc4,0x41,0x56,0x48,0x83,0xec,0x70,
                                  0x48,0xc7,0x40,0xa8,0xfe,0xff,0xff,0xff};
  Addr f = spot_game + NATIVE_SEAT_ENTER;
  return spot_game && spot_ptr(repair_mod + MOD_GAME_BASE) == spot_game &&
         spot_executable(f) && spot_bytes(f, expected, sizeof(expected));
}

void observe_driver(Addr driver, const CrewSnapshot *v, const BYTE *frame) {
  if (!repair_takeover || !driver || !repair_mod) return;
  unsigned team;
  memcpy(&team, frame + 0x54, sizeof(team));
  if (!crew_ground(v, team) || spot_ptr(driver + 0x1d38) != v->entity ||
      !((CrewPredicate)(repair_mod + 0xde380))(driver)) return;
  ULONGLONG now = proxy_now_ms();
  SeatGrace *s = seat_state(v, now);
  s->human_at = now;
  s->vacant_at = 0;
}

/* Let embarked crew have first refusal; stock scans still own route and native entry. */
BYTE repair_wait_crew(const CrewSnapshot *v, unsigned team) {
  if (!crew_ground(v, team) || seat_occupant(v, 0) != 0) return 0;
  ULONGLONG now = proxy_now_ms();
  SeatGrace *s = seat_state(v, now);
  if (!s->vacant_at) s->vacant_at = now;
  if (s->human_at && s->vacant_at - s->human_at < 12000 &&
      now - s->vacant_at < repair_delay_ms) return 1;
  if (now - s->vacant_at >= repair_delay_ms + 1200 || !seat_engine_ready()) return 0;
  const unsigned roster = spot_int(repair_mod + MOD_ROSTER_COUNT);
  if (roster > 255) return 0;
  for (unsigned i = 1; i < v->count; ++i) {
    Addr p = seat_occupant(v, i);
    if (!p || p == UINTPTR_MAX) continue;
    for (unsigned j = 0; j < roster; ++j)
      if (spot_ptr(repair_mod + MOD_ROSTER_PTRS + 8 * j) == p) return 1;
  }
  return 0;
}

BYTE promote_to_driver(const CrewSnapshot *v, Addr player, ULONGLONG now,
                       NativeSeatEnter enter) {
  unsigned seat = spot_int(player + 0x1d30), team = spot_int(player + 0x1c34);
  if (!seat || seat >= v->count || !crew_ground(v, team) ||
      seat_occupant(v, seat) != player || spot_ptr(player + 0x1d38) != v->entity) return 0;
  SeatGrace *s = seat_state(v, now);
  if (seat_occupant(v, 0) != 0) { s->vacant_at = 0; return 0; }
  if (!s->vacant_at) s->vacant_at = now;
  if (now - s->vacant_at < repair_delay_ms || now < s->retry_at || !enter) return 0;
  s->retry_at = now + 600;
  BYTE ok = enter(player, v->entity, 0);
  if (!ok || spot_int(player + 0x1d30) != 0 || spot_ptr(player + 0x1d38) != v->entity ||
      seat_occupant(v, 0) != player) return 0;
  repair_metric(R2_PROMOTE);
  return 1;
}

BYTE repair_promote(unsigned bot, const CrewSnapshot *v, Addr player) {
  ((void (*)(unsigned, const CrewSnapshot *))(repair_mod + 0xeb1f0))(bot, v);
  if (!spot_int(player + 0x1d30)) return 0;
  NativeSeatEnter enter = seat_engine_ready() ? (NativeSeatEnter)(spot_game + NATIVE_SEAT_ENTER) : NULL;
  return promote_to_driver(v, player, proxy_now_ms(), enter);
}

void repair_takeover_count(unsigned confirmed, unsigned vehicle_class) {
  if (confirmed && vehicle_class == 2) repair_metric(R2_TAKEOVER);
}

typedef struct {
  Addr world, key;
  SpotVec sample, obstruction;
  ULONGLONG sample_at, until, last;
  unsigned attempt;
  float turn;
} VehicleRecovery;
static VehicleRecovery vehicle_recovery[256];

static uint64_t drive_pair(float throttle, float steer) {
  uint64_t data;
  const float pair[] = {throttle, steer};
  memcpy(&data, pair, sizeof(data));
  return data;
}

uint64_t repair_drive(BYTE *r, unsigned bot, float throttle, float steer) {
  if (bot >= 256) return drive_pair(throttle, steer);
  Addr world = spot_ptr(repair_mod + MOD_WORLD), vehicle = spot_ptr((Addr)r);
  if (!world || !vehicle) return drive_pair(throttle, steer);
  ULONGLONG now = proxy_now_ms();
  VehicleRecovery *s = vehicle_recovery + bot;
  if (s->world != world || s->key != vehicle)
    *s = (VehicleRecovery){.world = world, .key = vehicle};
  SpotVec pos;
  float speed;
  memcpy(&pos, r + 0x30, sizeof(pos));
  memcpy(&speed, r + 0xc3c, sizeof(speed));
  int routes;
  memcpy(&routes, r + 0xc54, sizeof(routes));
  /* Native combat, arrival, crew delivery and no route are not wall stalls. */
  if (r[0xea2] || r[0xc97] || r[0xdc4] || routes <= 0) {
    s->sample_at = s->until = 0;
    return drive_pair(throttle, steer);
  }
  if (s->until) {
    if (now < s->until) return drive_pair(-0.9f, s->turn);
    s->until = s->sample_at = 0;
    uint64_t retry = spot_ptr(repair_mod + MOD_TICK) + 1, zero = 0;
    ((void (*)(unsigned))(repair_mod + 0x110a80))(bot);
    memcpy(r + 0xc54, &zero, 8);
    memcpy(r + 0xc68, &retry, 8);
    r[0xd88] = 0;
    return drive_pair(0, 0);
  }
  if (!(throttle >= 0.1f && speed < 0.5f && isfinite(pos.x) && isfinite(pos.z))) {
    s->sample_at = 0;
    return drive_pair(throttle, steer);
  }
  if (!s->sample_at || now - s->sample_at > 2500 || distance_xz2(pos, s->sample) > 0.64f) {
    s->sample_at = now;
    s->sample = pos;
  }
  if (now - s->sample_at < 2000) return drive_pair(throttle, steer);
  if (now - s->last > 15000 || distance_xz2(pos, s->obstruction) > 16.0f) s->attempt = 0;
  if (s->attempt >= 2) return drive_pair(throttle, steer);
  s->turn = s->attempt ? -s->turn : (steer >= 0 ? -0.85f : 0.85f);
  s->obstruction = pos;
  s->last = now;
  s->until = now + 1800;
  ++s->attempt;
  repair_metric(R2_UNSTUCK);
  return drive_pair(-0.9f, s->turn);
}
