// Shared logging, safe memory, INI config, near RX relay & veneer hook utilities
#include "proxy_internal.h"

HMODULE g_self = NULL;
Addr spot_game = 0;
WCHAR g_selfpath[PATH_CAP];
WCHAR g_exepath[PATH_CAP];
WCHAR g_modpath[PATH_CAP];
WCHAR g_logpath[PATH_CAP];
WCHAR g_patchpath[PATH_CAP];
WCHAR g_spotpath[PATH_CAP];
WCHAR g_tweakpath[PATH_CAP];
WCHAR g_temp_log[PATH_CAP];
TweaksConfig g_tweaks;
WritablePage g_patch_pages[2 * MAXPATCH];

static SRWLOCK g_logcs = SRWLOCK_INIT;
static ProxyClockFn g_clock_fn = NULL;

ULONGLONG proxy_now_ms(void) {
  return g_clock_fn ? g_clock_fn() : GetTickCount64();
}

void proxy_set_clock(ProxyClockFn fn) {
  g_clock_fn = fn;
}

static bool append_log(const WCHAR *path, const char *buf, DWORD length) {
  HANDLE h = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                         NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
  if (h == INVALID_HANDLE_VALUE) return false;
  DWORD written = 0;
  bool ok = WriteFile(h, buf, length, &written, NULL) && written == length;
  CloseHandle(h);
  return ok;
}

void plog(const char *fmt, ...) {
  char buf[1280];
  SYSTEMTIME st;
  GetLocalTime(&st);
  int n = snprintf(buf, sizeof(buf) - 2, "[%02u:%02u:%02u.%03u pid=%lu] ",
                   st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, GetCurrentProcessId());
  if (n < 0) n = 0;
  if ((size_t)n >= sizeof(buf) - 2) n = (int)(sizeof(buf) - 3);

  va_list ap;
  va_start(ap, fmt);
  int m = vsnprintf(buf + n, sizeof(buf) - (size_t)n - 2, fmt, ap);
  va_end(ap);

  size_t total;
  if (m < 0) {
    total = (size_t)n;
  } else if ((size_t)m >= sizeof(buf) - (size_t)n - 2) {
    total = sizeof(buf) - 3;
  } else {
    total = (size_t)n + (size_t)m;
  }
  buf[total++] = '\r';
  buf[total++] = '\n';
  buf[total] = '\0';

  AcquireSRWLockExclusive(&g_logcs);
  DWORD length = (DWORD)total;
  DWORD attr = g_logpath[0] ? GetFileAttributesW(g_logpath) : INVALID_FILE_ATTRIBUTES;
  bool readonly = attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_READONLY);
  if ((!g_logpath[0] || readonly || !append_log(g_logpath, buf, length)) &&
      (!g_temp_log[0] || !append_log(g_temp_log, buf, length))) {
    OutputDebugStringA(buf);
  }
  ReleaseSRWLockExclusive(&g_logcs);
}

bool read_exact(const void *addr, void *out, SIZE_T length) {
  SIZE_T got;
  return ReadProcessMemory(GetCurrentProcess(), addr, out, length, &got) && got == length;
}

bool mapped_pe(HMODULE m, IMAGE_NT_HEADERS64 *nt) {
  IMAGE_DOS_HEADER dos;
  return m && read_exact(m, &dos, sizeof(dos)) && dos.e_magic == IMAGE_DOS_SIGNATURE &&
    dos.e_lfanew >= (LONG)sizeof(dos) && dos.e_lfanew <= 0x10000 &&
    read_exact((const BYTE *)m + dos.e_lfanew, nt, sizeof(*nt)) && nt->Signature == IMAGE_NT_SIGNATURE &&
    nt->FileHeader.Machine == IMAGE_FILE_MACHINE_AMD64 &&
    nt->OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC;
}

bool spot_read(Addr a, void *out, SIZE_T length) {
  SIZE_T got;
  return a >= 0x10000 && ReadProcessMemory(GetCurrentProcess(), (const void *)a, out, length, &got)
         && got == length;
}

Addr spot_ptr(Addr a) {
  Addr v = 0;
  return spot_read(a, &v, sizeof(v)) ? v : 0;
}

uint32_t spot_int(Addr a) {
  uint32_t v;
  return spot_read(a, &v, sizeof(v)) ? v : UINT32_MAX;
}

bool spot_bytes(Addr a, const void *expected, size_t n) {
  unsigned char b[32];
  return n <= sizeof(b) && spot_read(a, b, n) && !memcmp(b, expected, n);
}

bool spot_executable(Addr address) {
  MEMORY_BASIC_INFORMATION b;
  return VirtualQuery((void *)address, &b, sizeof(b)) && b.State == MEM_COMMIT
    && (Addr)b.AllocationBase == spot_game && b.Type == MEM_IMAGE
    && !(b.Protect & PAGE_GUARD) && (b.Protect & (PAGE_EXECUTE|PAGE_EXECUTE_READ|PAGE_EXECUTE_READWRITE|PAGE_EXECUTE_WRITECOPY));
}

float distance_xz2(SpotVec a, SpotVec b) {
  float x = a.x - b.x, z = a.z - b.z;
  return x * x + z * z;
}

unsigned ini_read_uint(const WCHAR *ini, const WCHAR *section, const WCHAR *key,
                       unsigned fallback, long minimum, long maximum) {
  WCHAR value[64], *end;
  DWORD n = GetPrivateProfileStringW(section, key, L"", value,
                                     (DWORD)(sizeof(value) / sizeof(value[0])), ini);
  if (!n || n == (DWORD)(sizeof(value) / sizeof(value[0])) - 1) return fallback;
  errno = 0;
  long number = wcstol(value, &end, 10);
  if (end == value) return fallback;
  while (*end == L' ' || *end == L'\t') ++end;
  if (*end && *end != L';' && *end != L'#') return fallback;
  if (errno == ERANGE) return number < 0 ? (unsigned)minimum : (unsigned)maximum;
  if (number < minimum) return (unsigned)minimum;
  if (number > maximum) return (unsigned)maximum;
  return (unsigned)number;
}

bool ini_read_bool(const WCHAR *ini, const WCHAR *section, const WCHAR *key, bool fallback) {
  return GetPrivateProfileIntW(section, key, fallback ? 1 : 0, ini) == 1;
}

void tweaks_load(const WCHAR *ini, TweaksConfig *out) {
  UINT pct = GetPrivateProfileIntW(L"grenades", L"base_cooldown_pct", 55, ini);
  UINT ms = GetPrivateProfileIntW(L"grenades", L"dense_contact_ms", 220, ini);
  if (pct < 25 || pct > 200) { plog("grenades: invalid base_cooldown_pct, using 55"); pct = 55; }
  if (ms < 100 || ms > 1500) { plog("grenades: invalid dense_contact_ms, using 220"); ms = 220; }
  out->grenade_base_cooldown_pct = pct;
  out->grenade_dense_contact_ms = ms;

  out->enable_passenger_approach = ini_read_bool(ini, L"vehicles", L"enable_passenger_approach", true);
  out->enable_driver_takeover = ini_read_bool(ini, L"vehicles", L"enable_driver_takeover", true);
  out->enable_vehicle_unstuck = ini_read_bool(ini, L"vehicles", L"enable_vehicle_unstuck", true);
  UINT delay = GetPrivateProfileIntW(L"vehicles", L"driver_takeover_delay_ms", 2500, ini);
  if (delay < 1500 || delay > 7000) delay = 2500;
  out->driver_takeover_delay_ms = delay;

  out->enable_ops_frontline_fix = ini_read_bool(ini, L"operations", L"enable_ops_frontline_fix", true);

  out->enable_kit_balance = ini_read_bool(ini, L"director", L"enable_kit_balance", true);
  out->enable_two_stage_revive = ini_read_bool(ini, L"director", L"enable_two_stage_revive", true);
  out->enable_squad_revive_priority = ini_read_bool(ini, L"director", L"enable_squad_revive_priority", true);
  out->enable_at_grenade_priority = ini_read_bool(ini, L"director", L"enable_at_grenade_priority", true);
  out->enable_defender_balance = ini_read_bool(ini, L"director", L"enable_defender_balance", true);
  out->enable_charge_waves = ini_read_bool(ini, L"director", L"enable_charge_waves", true);
  out->charge_wave_duration_s = ini_read_uint(ini, L"director", L"charge_wave_duration_s", 240, 60, 360);
  out->charge_wave_cooldown_s = ini_read_uint(ini, L"director", L"charge_wave_cooldown_s", 600, 120, 900);
  out->enable_contextual_throwables = ini_read_bool(ini, L"director", L"enable_contextual_throwables", true);
  out->enable_squad_delayed_info = ini_read_bool(ini, L"director", L"enable_squad_delayed_info", true);
  out->squad_info_max_delay_ms = ini_read_uint(ini, L"director", L"squad_info_max_delay_ms", 5000, 1000, 15000);
  out->enable_squad_vibe = ini_read_bool(ini, L"director", L"enable_squad_vibe", true);
  out->rookie_panic_duration_s = ini_read_uint(ini, L"director", L"rookie_panic_duration_s", 10, 3, 60);
  out->rookie_panic_cooldown_s = ini_read_uint(ini, L"director", L"rookie_panic_cooldown_s", 30, 0, 180);
  out->enable_player_commands = ini_read_bool(ini, L"director", L"enable_player_commands", true);

  out->squad_rookie_pct = ini_read_uint(ini, L"director", L"squad_rookie_pct", 35, 0, 100);
  out->squad_veteran_pct = ini_read_uint(ini, L"director", L"squad_veteran_pct", 20, 0, 100);
  out->rookie_acc_factor_pct = ini_read_uint(ini, L"director", L"rookie_acc_factor_pct", 75, 20, 150);
  out->regular_acc_factor_pct = ini_read_uint(ini, L"director", L"regular_acc_factor_pct", 100, 20, 150);
  out->veteran_acc_factor_pct = ini_read_uint(ini, L"director", L"veteran_acc_factor_pct", 115, 20, 150);
  out->panic_fire_chance_pct = ini_read_uint(ini, L"director", L"panic_fire_chance_pct", 8, 0, 50);
  out->kit_assault_pct = ini_read_uint(ini, L"director", L"kit_assault_pct", 25, 0, 100);
  out->kit_medic_pct = ini_read_uint(ini, L"director", L"kit_medic_pct", 25, 0, 100);
  out->kit_support_pct = ini_read_uint(ini, L"director", L"kit_support_pct", 25, 0, 100);
  out->kit_scout_pct = ini_read_uint(ini, L"director", L"kit_scout_pct", 25, 0, 100);
  out->kit_tolerance_pct = ini_read_uint(ini, L"director", L"kit_tolerance_pct", 15, 5, 35);
  out->attacker_aggression_pct = ini_read_uint(ini, L"director", L"attacker_aggression_pct", 50, 10, 150);

  out->enable_combat_realism = ini_read_bool(ini, L"director", L"enable_combat_realism", true);
  out->enable_smoke_accuracy = ini_read_bool(ini, L"director", L"enable_smoke_accuracy", true);
  out->smoke_hold_fire_m = ini_read_uint(ini, L"director", L"smoke_hold_fire_m", 6, 1, 10);
  out->smoke_accuracy_factor_pct = ini_read_uint(ini, L"director", L"smoke_accuracy_factor_pct", 100, 20, 300);
  out->enable_lifecycle_accuracy = ini_read_bool(ini, L"director", L"enable_lifecycle_accuracy", true);
  out->acc_assault_pct = ini_read_uint(ini, L"director", L"acc_assault_pct", 20, 5, 85);
  out->acc_medic_pct = ini_read_uint(ini, L"director", L"acc_medic_pct", 35, 5, 85);
  out->acc_support_pct = ini_read_uint(ini, L"director", L"acc_support_pct", 25, 5, 85);
  out->acc_scout_pct = ini_read_uint(ini, L"director", L"acc_scout_pct", 50, 5, 85);
  out->shock_time_min_ms = ini_read_uint(ini, L"director", L"shock_time_min_ms", 400, 100, 2000);
  out->shock_time_max_ms = ini_read_uint(ini, L"director", L"shock_time_max_ms", 800, 100, 2500);
  if (out->shock_time_max_ms < out->shock_time_min_ms) {
    out->shock_time_max_ms = out->shock_time_min_ms;
  }
  out->max_turn_deg_per_tick = ini_read_uint(ini, L"director", L"max_turn_deg_per_tick", 10, 2, 60);
  weapon_pool_load(ini);
}

#define WEAPON_POOL_MAX 512
#define WEAPON_ID_CAP 64

static char g_disabled_weps[WEAPON_POOL_MAX][WEAPON_ID_CAP];
static unsigned g_disabled_wep_count = 0;

static char ascii_lower_c(char c) {
  return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

static bool ascii_eq_ci(const char *a, const char *b) {
  if (!a || !b) return false;
  while (*a && *b) {
    if (ascii_lower_c(*a) != ascii_lower_c(*b)) return false;
    ++a;
    ++b;
  }
  return *a == '\0' && *b == '\0';
}

void weapon_pool_clear(void) {
  g_disabled_wep_count = 0;
}

unsigned weapon_pool_count(void) {
  return g_disabled_wep_count;
}

static bool weapon_pool_in_list(const char *id) {
  for (unsigned i = 0; i < g_disabled_wep_count; ++i) {
    if (ascii_eq_ci(g_disabled_weps[i], id)) return true;
  }
  return false;
}

bool weapon_pool_add(const char *id) {
  if (!id) return false;
  while (*id == ' ' || *id == '\t' || *id == '\r' || *id == '\n') ++id;
  size_t len = strlen(id);
  while (len > 0 && (id[len - 1] == ' ' || id[len - 1] == '\t' ||
                     id[len - 1] == '\r' || id[len - 1] == '\n')) {
    --len;
  }
  if (len == 0 || len >= WEAPON_ID_CAP) return false;
  char clean[WEAPON_ID_CAP];
  memcpy(clean, id, len);
  clean[len] = '\0';
  if (weapon_pool_in_list(clean)) return true;
  if (g_disabled_wep_count >= WEAPON_POOL_MAX) return false;
  memcpy(g_disabled_weps[g_disabled_wep_count], clean, len + 1);
  g_disabled_wep_count++;
  return true;
}

unsigned weapon_pool_load(const WCHAR *ini) {
  weapon_pool_clear();
  if (!ini || !*ini) return 0;
  FILE *f = _wfopen(ini, L"rb");
  if (!f) return 0;

  char line[4096];
  bool first_line = true;
  bool in_weapons = false;
  while (fgets(line, sizeof(line), f)) {
    char *p = line;
    if (first_line) {
      first_line = false;
      if ((unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB && (unsigned char)p[2] == 0xBF) {
        p += 3;
      }
    }
    while (*p == ' ' || *p == '\t') ++p;
    if (*p == '\0' || *p == '\r' || *p == '\n' || *p == ';' || *p == '#') continue;

    if (*p == '[') {
      char *end = strchr(p + 1, ']');
      if (end) {
        *end = '\0';
        char *sec = p + 1;
        while (*sec == ' ' || *sec == '\t') ++sec;
        char *sec_end = sec + strlen(sec);
        while (sec_end > sec && (sec_end[-1] == ' ' || sec_end[-1] == '\t')) --sec_end;
        *sec_end = '\0';
        in_weapons = ascii_eq_ci(sec, "weapons");
      }
      continue;
    }
    if (!in_weapons) continue;

    char *eq = strchr(p, '=');
    if (!eq) continue;
    *eq = '\0';
    char *k_end = eq;
    while (k_end > p && (k_end[-1] == ' ' || k_end[-1] == '\t')) --k_end;
    *k_end = '\0';
    if (!ascii_eq_ci(p, "disabled") && !ascii_eq_ci(p, "disabled_weapons")) continue;

    char *val = eq + 1;
    /* Strip inline comments if any. */
    for (char *c = val; *c; ++c) {
      if (*c == ';' || *c == '#') {
        *c = '\0';
        break;
      }
    }
    char *tok = val;
    while (*tok) {
      char *comma = strchr(tok, ',');
      if (comma) *comma = '\0';
      weapon_pool_add(tok);
      if (!comma) break;
      tok = comma + 1;
    }
  }
  fclose(f);
  if (g_disabled_wep_count > 0) {
    plog("weapons_filter loaded disabled=%u", g_disabled_wep_count);
  }
  return g_disabled_wep_count;
}

bool weapon_pool_is_disabled(const char *asset_or_id) {
  if (!asset_or_id || !*asset_or_id || g_disabled_wep_count == 0) return false;
  const char *s1 = strrchr(asset_or_id, '/');
  const char *s2 = strrchr(asset_or_id, '\\');
  const char *base = asset_or_id;
  if (s1 && (!s2 || s1 > s2)) base = s1 + 1;
  else if (s2) base = s2 + 1;
  if (!*base) return false;

  if (weapon_pool_in_list(base)) return true;

  /* Unlisted BF1 skin/variant aliases that map to a base catalog weapon ID. */
  if (ascii_eq_ci(base, "U_M1911_A1") || ascii_eq_ci(base, "U_M1911_Preorder_Triforce")) {
    return weapon_pool_in_list("U_M1911");
  }
  if (ascii_eq_ci(base, "U_LancasterHowdah_Wep_Shotshell")) {
    return weapon_pool_in_list("U_LancasterHowdah");
  }
  if (ascii_eq_ci(base, "U_MauserC96_Wep_Export")) {
    return weapon_pool_in_list("U_MauserC96");
  }
  return false;
}

bool allow_page(WritablePage *list, unsigned *n, BYTE *page, SIZE_T page_size) {
  for (unsigned i = 0; i < *n; ++i) if (list[i].addr == page) return true;
  if (*n >= 2 * MAXPATCH) return false;
  if (!VirtualProtect(page, page_size, PAGE_EXECUTE_READWRITE, &list[*n].prior)) return false;
  list[(*n)++].addr = page;
  return true;
}

bool restore_pages(WritablePage *pages, unsigned n, SIZE_T page_size) {
  bool ok = true;
  while (n) {
    DWORD discard = 0;
    WritablePage p = pages[--n];
    if (!VirtualProtect(p.addr, page_size, p.prior, &discard)) {
      plog("restore protection failed at %p (win32=%lu)", (void *)p.addr, GetLastError());
      ok = false;
    }
  }
  return ok;
}

unsigned char *alloc_near_relay(Addr base) {
  SYSTEM_INFO si;
  GetSystemInfo(&si);
  const Addr gran = si.dwAllocationGranularity;
  Addr scan = (base + gran - 1) & ~(gran - 1);
  Addr end = (base <= UINTPTR_MAX - (Addr)0x70000000u) ? (base + (Addr)0x70000000u) : UINTPTR_MAX;
  MEMORY_BASIC_INFORMATION b;
  while (scan < end && VirtualQuery((void *)scan, &b, sizeof(b))) {
    if (b.State == MEM_FREE && (Addr)b.BaseAddress + b.RegionSize - scan >= si.dwPageSize) {
      unsigned char *p = VirtualAlloc((void *)scan, si.dwPageSize, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
      if (p) return p;
    }
    Addr next = ((Addr)b.BaseAddress + b.RegionSize + gran - 1) & ~(gran - 1);
    if (next <= scan) break;
    scan = next;
  }
  return NULL;
}

bool veneer_install_group(VeneerHookGroup *group, Addr mod, unsigned mask) {
  if (!group || !group->hooks || !group->count || !mask) return false;
  const char *name = group->name ? group->name : "veneer_hooks";
  for (unsigned i = 0; i < group->count; ++i) {
    VeneerHook *h = &group->hooks[i];
    if (!(h->feature & mask)) continue;
    if (h->len < 5 || h->len > sizeof(h->applied) ||
        !spot_bytes(mod + h->rva, h->expect, h->len)) {
      plog("%s EXPECT failed rva=0x%X", name, h->rva);
      return false;
    }
  }

  SYSTEM_INFO si;
  GetSystemInfo(&si);
  if (group->count * 256u > si.dwPageSize) {
    plog("%s exceeds single relay page capacity", name);
    return false;
  }

  BYTE *relay = alloc_near_relay(mod);
  if (!relay) return false;

  unsigned pages = 0;
  unsigned n = 0;
  for (unsigned i = 0; i < group->count; ++i) {
    VeneerHook *h = &group->hooks[i];
    if (!(h->feature & mask)) continue;
    const BYTE *code = h->code;
    BYTE *dst = relay + 256u * i;
    size_t size = (size_t)(h->end - code);
    size_t index = (size_t)(h->slots - code);
    if (size > 256 || index > size || (size - index) % 8 || size - index > 32) goto failed;

    memcpy(dst, code, size);
    Addr slots[4] = { h->fn };
    for (unsigned j = 1; j < (size - index) / 8; ++j)
      slots[j] = mod + h->continuation[j - 1];
    memcpy(dst + index, slots, size - index);

    BYTE *at = (BYTE *)mod + h->rva;
    intptr_t d = (intptr_t)(Addr)dst - (intptr_t)(Addr)(at + 5);
    if (d < INT32_MIN || d > INT32_MAX) goto failed;

    memset(h->applied, 0x90, h->len);
    h->applied[0] = 0xe9;
    int32_t disp = (int32_t)d;
    memcpy(h->applied + 1, &disp, sizeof(disp));

    Addr addr = (Addr)at, page_mask = ~((Addr)si.dwPageSize - 1);
    if (!allow_page(g_patch_pages, &pages, (BYTE *)(addr & page_mask), si.dwPageSize) ||
        !allow_page(g_patch_pages, &pages, (BYTE *)((addr + h->len - 1) & page_mask), si.dwPageSize))
      goto failed;
    ++n;
  }

  DWORD old;
  if (!VirtualProtect(relay, si.dwPageSize, PAGE_EXECUTE_READ, &old) ||
      !FlushInstructionCache(GetCurrentProcess(), relay, si.dwPageSize)) goto failed;

  group->mod = mod;
  group->relay = relay;
  group->active_mask = mask;
  for (unsigned i = 0; i < group->count; ++i) {
    VeneerHook *h = &group->hooks[i];
    if (!(h->feature & mask)) continue;
    BYTE *at = (BYTE *)mod + h->rva;
    memcpy(at, h->applied, h->len);
    FlushInstructionCache(GetCurrentProcess(), at, h->len);
  }
  restore_pages(g_patch_pages, pages, si.dwPageSize);
  plog("%s installed=%u mask=%u", name, n, mask);
  return true;

failed:
  restore_pages(g_patch_pages, pages, si.dwPageSize);
  VirtualFree(relay, 0, MEM_RELEASE);
  return false;
}

void veneer_watchdog_group(const VeneerHookGroup *group) {
  if (!group || !group->active_mask || !group->mod) return;
  const char *name = group->name ? group->name : "veneer_hooks";
  unsigned n = 0, ok = 0;
  for (unsigned i = 0; i < group->count; ++i) {
    const VeneerHook *h = &group->hooks[i];
    if (!(h->feature & group->active_mask)) continue;
    ++n;
    ok += spot_bytes(group->mod + h->rva, h->applied, h->len);
  }
  if (n) {
    plog("%s watchdog intact=%u total=%u%s", name, ok, n,
         ok == n ? "" : " REVERTED detected; live code left untouched");
  }
}

bool call_hook_install_group(CallHookGroup *group, Addr mod, unsigned mask) {
  if (!group || !group->hooks || !group->count || !mask) return false;
  const char *name = group->name ? group->name : "call_hooks";
  for (unsigned i = 0; i < group->count; ++i) {
    CallHook *h = &group->hooks[i];
    if (!(h->feature & mask)) continue;
    if (!h->expect || !h->fn || !spot_bytes(mod + h->rva, h->expect, 5)) {
      plog("%s EXPECT failed rva=0x%X", name, h->rva);
      return false;
    }
  }

  SYSTEM_INFO si;
  GetSystemInfo(&si);
  if (group->count * 16u > si.dwPageSize) {
    plog("%s exceeds single relay page capacity", name);
    return false;
  }

  BYTE *relay = alloc_near_relay(mod);
  if (!relay) return false;

  unsigned pages = 0;
  unsigned n = 0;
  for (unsigned i = 0; i < group->count; ++i) {
    CallHook *h = &group->hooks[i];
    if (!(h->feature & mask)) continue;
    BYTE *stub = relay + 16u * i;
    /* FF 25 00 00 00 00 = jmp qword ptr [rip + 0]; followed by 8-byte C fn address */
    stub[0] = 0xff; stub[1] = 0x25;
    stub[2] = 0x00; stub[3] = 0x00; stub[4] = 0x00; stub[5] = 0x00;
    uint64_t target = (uint64_t)h->fn;
    memcpy(stub + 6, &target, sizeof(target));
    stub[14] = 0xcc; stub[15] = 0xcc;

    BYTE *at = (BYTE *)mod + h->rva;
    intptr_t d = (intptr_t)(Addr)stub - (intptr_t)(Addr)(at + 5);
    if (d < INT32_MIN || d > INT32_MAX) goto failed;

    h->applied[0] = 0xe8; /* CALL rel32 */
    int32_t disp = (int32_t)d;
    memcpy(h->applied + 1, &disp, sizeof(disp));

    Addr addr = (Addr)at, page_mask = ~((Addr)si.dwPageSize - 1);
    if (!allow_page(g_patch_pages, &pages, (BYTE *)(addr & page_mask), si.dwPageSize) ||
        !allow_page(g_patch_pages, &pages, (BYTE *)((addr + 4) & page_mask), si.dwPageSize))
      goto failed;
    ++n;
  }

  DWORD old;
  if (!VirtualProtect(relay, si.dwPageSize, PAGE_EXECUTE_READ, &old) ||
      !FlushInstructionCache(GetCurrentProcess(), relay, si.dwPageSize)) goto failed;

  group->mod = mod;
  group->relay = relay;
  group->active_mask = mask;
  for (unsigned i = 0; i < group->count; ++i) {
    CallHook *h = &group->hooks[i];
    if (!(h->feature & mask)) continue;
    BYTE *at = (BYTE *)mod + h->rva;
    memcpy(at, h->applied, 5);
    FlushInstructionCache(GetCurrentProcess(), at, 5);
  }
  restore_pages(g_patch_pages, pages, si.dwPageSize);
  plog("%s installed=%u mask=%u", name, n, mask);
  return true;

failed:
  restore_pages(g_patch_pages, pages, si.dwPageSize);
  VirtualFree(relay, 0, MEM_RELEASE);
  return false;
}

void call_hook_watchdog_group(const CallHookGroup *group) {
  if (!group || !group->active_mask || !group->mod) return;
  const char *name = group->name ? group->name : "call_hooks";
  unsigned n = 0, ok = 0;
  for (unsigned i = 0; i < group->count; ++i) {
    const CallHook *h = &group->hooks[i];
    if (!(h->feature & group->active_mask)) continue;
    ++n;
    ok += spot_bytes(group->mod + h->rva, h->applied, 5);
  }
  if (n) {
    plog("%s watchdog intact=%u total=%u%s", name, ok, n,
         ok == n ? "" : " REVERTED detected; live code left untouched");
  }
}
