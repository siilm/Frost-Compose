// Feature: Native server-side ActiveSpot via game-thread LOS hooks (v3.3)
#include "proxy_internal.h"

typedef struct { float time; uint32_t type; Addr begin, end; } SpotNative;
typedef struct { Addr key; ULONGLONG until; } SpotRecent;
enum { SPOT_INF, SPOT_VEH, SPOT_AA, SPOT_TYPES };

static Addr spot_mod;
static SRWLOCK spot_lock = SRWLOCK_INIT;
static LONG spot_hooks_on;
static volatile LONG spot_engine;
static ULONG spot_generation;
static ULONGLONG spot_sample = ~(ULONGLONG)0, spot_summary_at;
static ULONGLONG spot_bot_until[256], spot_priority_until[SPOT_TYPES];
static unsigned spot_count[SPOT_TYPES];
static SpotRecent spot_recent[128];
static Addr spot_player[255], spot_context;
static unsigned spot_players, spot_local_team;
static int spot_enabled;
static float spot_ranges[SPOT_TYPES] = {175.0f, 425.0f, 500.0f};
static unsigned spot_bot_cooldown_ms = 6000, spot_target_cooldown_ms = 7500;

void spot_load_config(const WCHAR *ini) {
  spot_enabled = ini_read_bool(ini, L"bf1bot", L"enable_auto_spot", false) ? 1 : 0;
  spot_ranges[SPOT_INF] = (float)ini_read_uint(ini, L"bf1bot", L"spot_infantry_range_m", 175, 30, 350);
  spot_ranges[SPOT_VEH] = (float)ini_read_uint(ini, L"bf1bot", L"spot_vehicle_range_m", 425, 50, 800);
  spot_ranges[SPOT_AA] = (float)ini_read_uint(ini, L"bf1bot", L"spot_aa_range_m", 500, 50, 1000);
  spot_bot_cooldown_ms = ini_read_uint(ini, L"bf1bot", L"spot_bot_cooldown_ms", 6000, 1000, 30000);
  spot_target_cooldown_ms = ini_read_uint(ini, L"bf1bot", L"spot_target_cooldown_ms", 7500, 1000, 30000);
}

static bool spot_host_is_bf1offline(void) {
  WCHAR *slash = wcsrchr(g_exepath, L'\\');
  if (!slash) slash = wcsrchr(g_exepath, L'/');
  const WCHAR *name = slash ? slash + 1 : g_exepath;
  return name[0] && _wcsicmp(name, L"BF1OFFLINE.exe") == 0;
}

/* Stage 2 check: runs once in-game after BF1OFFLINE.exe unpacks and initializes static pointers. */
static unsigned spot_bad_signature(void) {
  static const struct { unsigned rva, len; unsigned char bytes[12]; } sites[] = {
    {ACTIVE_SPOT, 5, {0xe9,0xdb,0x4c,0x4b,0x06}},
    {FIND_COMPONENT, 5, {0xe9,0x3b,0x6c,0x63,0x05}},
    {VEHICLE_HP, 5, {0xe9,0x1b,0x32,0x5a,0x05}},
    {0x79f28e0, 10, {0x48,0x89,0x5c,0x24,0x18,0x57,0x48,0x83,0xec,0x20}},
    {0x63b67d0, 12, {0x48,0x8d,0x05,0xb9,0xf3,0xaa,0xfd,0x48,0x39,0xc2,0x75,0x08}},
    {0x62d2980, 9, {0x48,0x8b,0x49,0x78,0x48,0x85,0xc9,0x0f,0x85}}
  };
  for (unsigned i = 0; i < sizeof(sites) / sizeof(*sites); ++i) {
    Addr a = spot_game + sites[i].rva;
    if (!spot_executable(a) || !spot_bytes(a, sites[i].bytes, sites[i].len)) return sites[i].rva;
  }
  Addr ti = spot_ptr(spot_game + SPOT_TYPEINFO);
  return (ti && ti == spot_game + SPOT_TYPEDATA) ? 0 : SPOT_TYPEINFO;
}

static bool spot_check_engine(void) {
  LONG state = __atomic_load_n(&spot_engine, __ATOMIC_ACQUIRE);
  if (state) return state == 1;
  if (!spot_game || spot_ptr(spot_mod + MOD_GAME_BASE) != spot_game) return false;
  if (!spot_host_is_bf1offline()) {
    __atomic_store_n(&spot_engine, -1, __ATOMIC_RELEASE);
    plog("spot_engine disabled: host process is not BF1OFFLINE.exe");
    return false;
  }
  unsigned bad = spot_bad_signature();
  if (bad) {
    __atomic_store_n(&spot_engine, -1, __ATOMIC_RELEASE);
    plog("spot_engine disabled: signature mismatch at BF1OFFLINE.exe+0x%X", bad);
    return false;
  }
  __atomic_store_n(&spot_engine, 1, __ATOMIC_RELEASE);
  plog("spot_engine ready native_active=0x153DC00");
  return true;
}

static void spot_frame(ULONGLONG now) {
  ULONGLONG tick;
  ULONG generation = spot_int(spot_mod + MOD_GENERATION);
  Addr context = spot_ptr(spot_game + GAME_CONTEXT);
  if (generation != spot_generation || context != spot_context) {
    memset(spot_recent, 0, sizeof(spot_recent));
    memset(spot_bot_until, 0, sizeof(spot_bot_until));
    memset(spot_priority_until, 0, sizeof(spot_priority_until));
    spot_generation = generation;
    spot_context = context;
    spot_sample = ~(ULONGLONG)0;
  }
  if (!spot_summary_at) spot_summary_at = now + 30000;
  if (now >= spot_summary_at) {
    plog("spot_stats total=%u infantry=%u vehicle=%u aa=%u",
         spot_count[0] + spot_count[1] + spot_count[2], spot_count[0], spot_count[1], spot_count[2]);
    memset(spot_count, 0, sizeof(spot_count));
    spot_summary_at = now + 30000;
  }
  if (!spot_read(spot_mod + MOD_TICK, &tick, sizeof(tick)) || tick == spot_sample) return;
  spot_sample = tick;
  spot_players = spot_local_team = 0;
  Addr manager = spot_ptr(context + 104), roster = spot_ptr(manager + 0x2c0);
  unsigned n = spot_int(manager + 16);
  Addr local = spot_ptr(spot_mod + MOD_LOCAL_ID);
  if (!spot_ptr(spot_game + SERVER_WORLD) || !local || n > 255 || !n ||
      !spot_read(roster, spot_player, n * sizeof(*spot_player))) return;
  spot_players = n;
  for (unsigned i = 0; i < n; ++i) {
    Addr p = spot_player[i];
    if (p && spot_ptr(p + 0x38) == local && spot_ptr(p) == spot_game + PLAYER_VT
          && spot_int(p + 0x1d08) == i) {
      unsigned team = spot_int(p + 0x1c34);
      if (team == 1 || team == 2) spot_local_team = team;
      break;
    }
  }
}

static bool spot_player_valid(Addr player, unsigned team, unsigned *slot) {
  unsigned id = spot_int(player + 0x1d08);
  if (id >= spot_players || spot_player[id] != player || spot_ptr(player) != spot_game + PLAYER_VT
      || spot_int(player + 0x1c34) != team) return false;
  *slot = id;
  return true;
}

static bool spot_soldier_alive(Addr soldier) {
  if (spot_ptr(soldier) != spot_game + SOLDIER_VT) return false;
  Addr health = spot_ptr(soldier + 0x210);
  float hp;
  return spot_ptr(health) == spot_game + SOLDIER_HP_VT && spot_read(health + 0x20, &hp, sizeof(hp))
      && isfinite(hp) && hp > 0;
}

static bool spot_bot_valid(Addr player, Addr mount, unsigned *slot) {
  if (!spot_local_team || !spot_player_valid(player, spot_local_team, slot)) return false;
  uint64_t id = spot_ptr(player + 0x38);
  if ((id & UINT64_C(0xffffffffffffff00)) != UINT64_C(0x4246314400000000)) return false;
  return (!mount || spot_ptr(player + 0x1d58) == mount) && spot_soldier_alive(spot_ptr(player + 0x1d18));
}

static int spot_vehicle_kind(Addr target, unsigned team) {
  if (spot_ptr(target) != spot_game + VEHICLE_VT) return -1;
  Addr health = spot_ptr(target + 0x210);
  Addr vt = spot_ptr(health);
  if (vt != spot_game + VEHICLE_HP_VT || spot_ptr(vt + 0xf0) != spot_game + VEHICLE_HP) return -1;
  float hp = ((float (*)(Addr))(spot_game + VEHICLE_HP))(health);
  if (!(isfinite(hp) && hp > 0)) return -1;
  _Alignas(16) unsigned char info[352] = {0};
  if (!((unsigned char (*)(Addr, void *))(spot_mod + MOD_VEHICLE))(target, info)) return -1;
  unsigned owner;
  memcpy(&owner, info + 20, sizeof(owner));
  if (owner != 3 - team) return -1;
  info[sizeof(info) - 1] = 0;
  return ((unsigned (*)(const char *))(spot_mod + MOD_FIXED_KIND))((const char *)info + 0x80) == 1 ? SPOT_AA : SPOT_VEH;
}

static SpotRecent *spot_cooldown(Addr target, unsigned slot, unsigned kind, ULONGLONG now) {
  if (now < spot_bot_until[slot] || now < spot_priority_until[kind]) return NULL;
  SpotRecent *free_slot = NULL;
  for (unsigned i = 0; i < sizeof(spot_recent) / sizeof(*spot_recent); ++i) {
    SpotRecent *p = spot_recent + i;
    if (p->key == target && p->until > now) return NULL;
    if (!free_slot && p->until <= now) free_slot = p;
  }
  return free_slot;
}

static bool spot_within(SpotVec a, SpotVec b, float range) {
  float x = a.x - b.x, y = a.y - b.y, z = a.z - b.z;
  return x * x + y * y + z * z <= range * range;
}

static bool spot_near(SpotVec a, SpotVec b, unsigned kind) {
  return spot_within(a, b, spot_ranges[kind]);
}

static void spot_apply(Addr player, unsigned slot, Addr target, unsigned kind,
                       SpotVec src, SpotVec dst, ULONGLONG now) {
  if (!spot_near(src, dst, kind)) return;
  SpotRecent *recent = spot_cooldown(target, slot, kind, now);
  if (!recent) return;
  Addr list = spot_ptr(target + 0x38), vt = spot_ptr(target);
  if (!list || spot_ptr(vt + 0x118) != spot_game + FIND_COMPONENT) return;
  Addr comp = ((Addr (*)(Addr, Addr))(spot_game + FIND_COMPONENT))(target, spot_game + SPOT_TYPEINFO);
  if (spot_ptr(comp) != spot_game + SPOT_COMPONENT_VT || spot_ptr(comp + 8) != list) return;
  SpotNative before, after;
  float duration;
  Addr data = spot_ptr(comp + 0x10);
  if (!spot_read(data + 0x84, &duration, sizeof(duration)) || !isfinite(duration) || duration <= 0
      || !spot_read(comp + 0x70, &before, sizeof(before)) || !isfinite(before.time)
      || before.type >= 5 || before.type == 2 || before.begin != comp + 0x98
      || before.end < before.begin || before.end > before.begin + 64 || ((before.end - before.begin) & 7)) return;
  /* The native setter owns weak references, the Active timer and the replicated dirty state. */
  ((void (*)(Addr, Addr))(spot_game + ACTIVE_SPOT))(comp, player);
  if (!spot_read(comp + 0x70, &after, sizeof(after)) || after.type != 1 || !(after.time > before.time)) return;
  *recent = (SpotRecent){target, now + spot_target_cooldown_ms};
  spot_bot_until[slot] = now + spot_bot_cooldown_ms;
  spot_priority_until[kind] = now + (kind == SPOT_INF ? 500 : 250);
  if (kind == SPOT_AA) {
    spot_priority_until[SPOT_INF] = now + 1000;
    spot_priority_until[SPOT_VEH] = now + 500;
  }
  ++spot_count[kind];
}

static Addr spot_mounted_bot(Addr mount, unsigned *slot, ULONGLONG now) {
  if (spot_ptr(mount) != spot_game + VEHICLE_VT || !spot_local_team) return 0;
  Addr begin = spot_ptr(mount + 0x1c0), end = spot_ptr(mount + 0x1c8);
  if (!begin || end <= begin || end - begin > 0x200 || ((end - begin) & 7)) return 0;
  for (Addr it = begin; it < end; it += 8) {
    Addr player = spot_ptr(spot_ptr(it) + 0xa8);
    if (player && spot_bot_valid(player, mount, slot) && now >= spot_bot_until[*slot]) return player;
  }
  return 0;
}

static uintptr_t spot_after_scan(Addr player, unsigned idx, const SpotVec *origin, const SpotVec *eye, float heading) {
  typedef uintptr_t (*Scan)(Addr, unsigned, const SpotVec *, const SpotVec *, float);
  uintptr_t result = ((Scan)(spot_mod + MOD_SCAN))(player, idx, origin, eye, heading);
  if (__atomic_load_n(&spot_engine, __ATOMIC_ACQUIRE) < 0 || idx >= 255 ||
      !TryAcquireSRWLockExclusive(&spot_lock)) {
    return result;
  }
  if (spot_check_engine()) {
    ULONGLONG now = proxy_now_ms();
    spot_frame(now);
    Addr r = spot_mod + MOD_COMBAT + 504u * idx;
    unsigned gate = spot_int(r + 0x5c), slot, enemy_slot;
    Addr enemy = spot_ptr(r), body = spot_ptr(r + 8);
    SpotVec dst;
    if ((gate & 0xffff) == 1 && spot_ptr(r + 0x50) == spot_sample &&
        spot_bot_valid(player, 0, &slot) && now >= spot_bot_until[slot] &&
        spot_player_valid(enemy, 3 - spot_local_team, &enemy_slot) &&
        spot_ptr(enemy + 0x1d18) == body && spot_soldier_alive(body) &&
        spot_read(r + 384, &dst, sizeof(dst))) {
      Addr mount = spot_ptr(enemy + 0x1d58);
      int kind = mount && mount != body ? spot_vehicle_kind(mount, spot_local_team) : SPOT_INF;
      if (kind >= 0) spot_apply(player, slot, kind == SPOT_INF ? body : mount, (unsigned)kind, *origin, dst, now);
    }
  }
  ReleaseSRWLockExclusive(&spot_lock);
  return result;
}

static bool spot_mounted_enemy_soldier(Addr target) {
  struct { Addr player, body; unsigned char rest[48]; } rows[255];
  unsigned n = spot_int(spot_mod + MOD_SOLDIER_COUNT);
  if (n > 255 || !n || !spot_read(spot_mod + MOD_SOLDIER_ROWS, rows, n * sizeof(*rows))) return false;
  for (unsigned i = 0; i < n; ++i) if (rows[i].body == target) {
    Addr p = rows[i].player;
    unsigned slot;
    return spot_player_valid(p, 3 - spot_local_team, &slot)
      && spot_ptr(p + 0x1d18) == target && spot_soldier_alive(target);
  }
  return false;
}

static void spot_mounted(Addr owner, Addr target, const SpotVec *a, const SpotVec *b) {
  float range = fmaxf(spot_ranges[SPOT_INF], fmaxf(spot_ranges[SPOT_VEH], spot_ranges[SPOT_AA]));
  if (__atomic_load_n(&spot_engine, __ATOMIC_ACQUIRE) < 0 || !spot_within(*a, *b, range) ||
      !TryAcquireSRWLockExclusive(&spot_lock)) {
    return;
  }
  if (spot_check_engine()) {
    ULONGLONG now = proxy_now_ms();
    spot_frame(now);
    unsigned slot;
    Addr vt = spot_ptr(target);
    bool inf = vt == spot_game + SOLDIER_VT;
    bool eligible = inf ? now >= spot_priority_until[SPOT_INF] && spot_near(*a, *b, SPOT_INF) :
      vt == spot_game + VEHICLE_VT && (now >= spot_priority_until[SPOT_VEH] || now >= spot_priority_until[SPOT_AA]);
    Addr player = eligible ? spot_mounted_bot(owner, &slot, now) : 0;
    if (player) {
      int kind = inf ? (spot_mounted_enemy_soldier(target) ? SPOT_INF : -1) : spot_vehicle_kind(target, spot_local_team);
      if (kind >= 0) spot_apply(player, slot, target, (unsigned)kind, *a, *b, now);
    }
  }
  ReleaseSRWLockExclusive(&spot_lock);
}

static bool spot_after_ray(const SpotVec *a, const SpotVec *b, Addr owner, Addr target, float tolerance) {
  typedef bool (*Ray)(const SpotVec *, const SpotVec *, Addr, Addr, float);
  bool clear = ((Ray)(spot_mod + MOD_RAY))(a, b, owner, target, tolerance);
  if (clear && __atomic_load_n(&spot_engine, __ATOMIC_ACQUIRE) >= 0 &&
      (spot_int(spot_mod + MOD_SIGHT_DEFERRED) & 255) == 0) {
    spot_mounted(owner, target, a, b);
  }
  return clear;
}

static unsigned char spot_after_cached_ray(Addr cache, const SpotVec *a, const SpotVec *b,
                                           Addr owner, Addr target, Addr sensor, float tolerance) {
  typedef unsigned char (*Ray)(Addr, const SpotVec *, const SpotVec *, Addr, Addr, Addr, float);
  unsigned char clear = ((Ray)(spot_mod + MOD_CACHED_RAY))(cache, a, b, owner, target, sensor, tolerance);
  /* A cached hit is valid for combat smoothing but is not sufficient for a new spot. */
  if (clear && __atomic_load_n(&spot_engine, __ATOMIC_ACQUIRE) >= 0 &&
      (spot_int(spot_mod + MOD_SIGHT_DEFERRED) & 255) == 0 &&
      spot_ptr(cache + 56) == spot_ptr(spot_mod + MOD_TICK)) {
    spot_mounted(owner, target, a, b);
  }
  return clear;
}

typedef struct { unsigned rva; unsigned char expect[5]; Addr dest; unsigned char applied[5]; } SpotHook;
static SpotHook spot_hooks[] = {
  {0x0b9c01, {0xe8,0x5a,0xd2,0xfa,0xff}, (Addr)spot_after_scan, {0}},
  {0x058dac, {0xe8,0xdf,0xe5,0x06,0x00}, (Addr)spot_after_cached_ray, {0}},
  {0x058e43, {0xe8,0x38,0x79,0x02,0x00}, (Addr)spot_after_ray, {0}}
};
#define SPOT_NHOOK (sizeof(spot_hooks) / sizeof(*spot_hooks))

static bool spot_install_hooks(Addr mod) {
  SYSTEM_INFO si;
  GetSystemInfo(&si);
  for (unsigned i = 0; i < SPOT_NHOOK; i++)
    if (!spot_bytes(mod + spot_hooks[i].rva, spot_hooks[i].expect, 5)) return false;
  unsigned char *relay = alloc_near_relay(mod);
  if (!relay) return false;
  Addr pages[SPOT_NHOOK];
  DWORD prot[SPOT_NHOOK], old;
  unsigned np = 0;
  for (unsigned i = 0; i < SPOT_NHOOK; i++) {
    unsigned char *p = relay + 16 * i;
    intptr_t d = (intptr_t)(Addr)p - (intptr_t)(mod + spot_hooks[i].rva + 5);
    if (d < INT32_MIN || d > INT32_MAX) {
      VirtualFree(relay, 0, MEM_RELEASE);
      return false;
    }
    memcpy(p, "\xff\x25\x00\x00\x00\x00", 6);
    memcpy(p + 6, &spot_hooks[i].dest, sizeof(Addr));
    int32_t disp = (int32_t)d;
    spot_hooks[i].applied[0] = 0xe8;
    memcpy(spot_hooks[i].applied + 1, &disp, sizeof(disp));
  }
  if (!VirtualProtect(relay, si.dwPageSize, PAGE_EXECUTE_READ, &old)) goto rollback;
  FlushInstructionCache(GetCurrentProcess(), relay, si.dwPageSize);
  for (unsigned i = 0; i < SPOT_NHOOK; i++) {
    Addr page = (mod + spot_hooks[i].rva) & ~((Addr)si.dwPageSize - 1);
    unsigned j;
    for (j = 0; j < np && pages[j] != page; j++);
    if (j == np) {
      if (!VirtualProtect((void *)page, si.dwPageSize, PAGE_EXECUTE_READWRITE, prot + np)) goto rollback;
      pages[np++] = page;
    }
  }
  spot_mod = mod;
  for (unsigned i = 0; i < SPOT_NHOOK; i++) {
    unsigned char *addr = (unsigned char *)(mod + spot_hooks[i].rva);
    memcpy(addr, spot_hooks[i].applied, 5);
    FlushInstructionCache(GetCurrentProcess(), addr, 5);
  }
  while (np) { --np; VirtualProtect((void *)pages[np], si.dwPageSize, prot[np], &old); }
  InterlockedExchange(&spot_hooks_on, 1);
  return true;
rollback:
  while (np) { --np; VirtualProtect((void *)pages[np], si.dwPageSize, prot[np], &old); }
  VirtualFree(relay, 0, MEM_RELEASE);
  return false;
}

/* Stage 1 install: check INI flag and BF1BOT's 3 CALL sites only; native EXE checks are deferred until Stage 2. */
void spot_install(HMODULE mod) {
  spot_load_config(g_spotpath);
  plog("spot_config inf=%u veh=%u aa=%u bot_cd=%u target_cd=%u",
       (unsigned)spot_ranges[SPOT_INF], (unsigned)spot_ranges[SPOT_VEH],
       (unsigned)spot_ranges[SPOT_AA], spot_bot_cooldown_ms, spot_target_cooldown_ms);
  if (!spot_enabled) {
    plog("spot_hooks disabled: enable_auto_spot is off");
    return;
  }
  if (spot_install_hooks((Addr)mod)) plog("spot_hooks installed=%u", (unsigned)SPOT_NHOOK);
  else plog("spot_hooks disabled: BF1BOT EXPECT or relay protection failed");
}

void spot_watchdog(void) {
  if (!InterlockedCompareExchange(&spot_hooks_on, 0, 0)) return;
  unsigned ok = 0;
  for (unsigned i = 0; i < SPOT_NHOOK; i++)
    ok += spot_bytes(spot_mod + spot_hooks[i].rva, spot_hooks[i].applied, 5);
  plog("spot_hooks watchdog intact=%u total=%u", ok, (unsigned)SPOT_NHOOK);
}
