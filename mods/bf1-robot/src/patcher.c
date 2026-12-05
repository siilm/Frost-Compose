// Static byte patch table loader, two-phase transactional commit, and watchdog
#include "proxy_internal.h"

static PATCH g_patches[MAXPATCH];
static int g_npatch = 0;

static int hexval(int c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

/* parse hex byte list, "??" -> wildcard, returns count or -1 */
static int parse_bytes(const char *s, unsigned char *out, unsigned char *wild, int maxlen) {
  int n = 0;
  const char *p = s;
  while (*p && n < maxlen) {
    while (*p == ' ' || *p == '\t' || *p == ',') p++;
    if (!*p) break;
    if (p[0] == '?' && p[1] == '?') { out[n] = 0; wild[n] = 1; p += 2; n++; continue; }
    int hi = hexval(p[0]);
    int lo = hi >= 0 ? hexval(p[1]) : -1;
    if (hi < 0 || lo < 0) return -1;
    out[n] = (unsigned char)((hi << 4) | lo);
    wild[n] = 0;
    p += 2;
    n++;
  }
  while (*p == ' ' || *p == '\t' || *p == ',') p++;
  return *p ? -1 : n;
}

static void trim(char *s) {
  size_t n = strlen(s);
  while (n && (s[n - 1] == '\r' || s[n - 1] == '\n' || s[n - 1] == ' ' || s[n - 1] == '\t')) s[--n] = 0;
}

static int load_patches(void) {
  g_npatch = 0;
  FILE *f = _wfopen(g_patchpath, L"r");
  if (!f) {
    plog("patches: cannot read adjacent bf1bot_patches.txt (errno=%d)", errno);
    return 0;
  }
  char line[1024];
  bool first = true;
  while (fgets(line, sizeof(line), f)) {
    if (!strchr(line, '\n') && !feof(f)) goto bad_table;
    if (first && !strncmp(line, "\xef\xbb\xbf", 3)) memmove(line, line + 3, strlen(line + 3) + 1);
    first = false;
    trim(line);
    if (!line[0] || line[0] == '#' || line[0] == ';') continue;
    char *bar1 = strchr(line, '|');
    if (!bar1) goto bad_table;
    *bar1 = 0;
    char *bar2 = strchr(bar1 + 1, '|');
    if (!bar2) goto bad_table;
    *bar2 = 0;
    char *bar3 = strchr(bar2 + 1, '|');
    char *why = "";
    if (bar3) { *bar3 = 0; why = bar3 + 1; }
    if (g_npatch >= MAXPATCH) goto bad_table;
    PATCH *p = &g_patches[g_npatch];
    memset(p, 0, sizeof(*p));
    char *end = NULL;
    errno = 0;
    unsigned long rva_val = strtoul(line, &end, 16);
    if (end == line || !rva_val || errno == ERANGE || end[strspn(end, " \t")]) goto bad_table;
    p->rva = (unsigned int)rva_val;
    unsigned char w1[MAXLEN], w2[MAXLEN];
    int ne = parse_bytes(bar1 + 1, p->expect, w1, MAXLEN);
    int nr = parse_bytes(bar2 + 1, p->repl, w2, MAXLEN);
    if (ne < 0 || nr < 0 || ne != nr || ne == 0) {
      plog("patches: bad line rva=0x%X ne=%d nr=%d", p->rva, ne, nr);
      goto bad_table;
    }
    for (int i = 0; i < ne; i++) {
      p->mask[i] = w1[i] ? 0 : 1;
      p->hasrepl[i] = w2[i] ? 0 : 1;
    }
    p->len = ne;
    snprintf(p->why, sizeof(p->why), "%s", why);
    g_npatch++;
  }
  if (ferror(f)) goto bad_table;
  fclose(f);
  plog("patches: loaded %d entries from adjacent bf1bot_patches.txt", g_npatch);
  return g_npatch != 0;
bad_table:
  fclose(f);
  plog("invalid patch table near entry %d; nothing applied", g_npatch + 1);
  return 0;
}

/* readiness probe: first 16 bytes of sub_18011CB90 in the unpacked image */
static const unsigned char g_probe[16] = {
  0x4C,0x89,0x44,0x24,0x18,0x89,0x54,0x24,0x10,0x48,0x89,0x4C,0x24,0x08,0x55,0x53
};

static bool module_ready(HMODULE m, DWORD size) {
  unsigned char p[sizeof(g_probe)];
  return size >= 0x11cb90 + sizeof(p) && read_exact((BYTE *)m + 0x11cb90, p, sizeof(p)) &&
         !memcmp(p, g_probe, sizeof(p));
}

bool patch_preflight(HMODULE m, DWORD size, PATCH *p) {
  unsigned char cur[MAXLEN];
  if ((SIZE_T)p->rva + p->len > size || !read_exact((BYTE *)m + p->rva, cur, p->len)) {
    plog("patch 0x%X: unreadable or outside BF1BOT image", p->rva);
    return false;
  }
  bool match = true, already = true;
  for (int i = 0; i < p->len; ++i) {
    if (p->mask[i] && cur[i] != p->expect[i]) match = false;
    if (p->hasrepl[i] ? cur[i] != p->repl[i] : p->mask[i] && cur[i] != p->expect[i]) already = false;
  }
  if (already) { p->applied = 2; return true; }
  if (!match) {
    char exp[80] = "", got[80] = "";
    for (int i = 0; i < p->len && i < 24; ++i) {
      snprintf(exp + 3 * i, 4, "%02X ", p->expect[i]);
      snprintf(got + 3 * i, 4, "%02X ", cur[i]);
    }
    plog("patch 0x%X: MISMATCH expect=[%s] found=[%s] (%s)", p->rva, exp, got, p->why);
  } else {
    memcpy(p->before, cur, p->len);
  }
  return match;
}

bool patch_commit(HMODULE mod) {
  SYSTEM_INFO si;
  GetSystemInfo(&si);
  SIZE_T page_size = si.dwPageSize;
  unsigned np = 0;
  for (int i = 0; i < g_npatch; ++i) {
    PATCH *p = g_patches + i;
    if (p->applied == 2) continue;
    uintptr_t start = (uintptr_t)mod + p->rva;
    BYTE *first = (BYTE *)(start & ~(page_size - 1));
    BYTE *last = (BYTE *)((start + p->len - 1) & ~(page_size - 1));
    if (!allow_page(g_patch_pages, &np, first, page_size) ||
        !allow_page(g_patch_pages, &np, last, page_size)) {
      plog("patch 0x%X: cannot make pages writable (win32=%lu); nothing written", p->rva, GetLastError());
      restore_pages(g_patch_pages, np, page_size);
      return false;
    }
  }
  bool ok = true;
  for (int i = 0; i < g_npatch; ++i) {
    PATCH *p = g_patches + i;
    if (p->applied == 2) continue;
    BYTE *at = (BYTE *)mod + p->rva, data[MAXLEN];
    SIZE_T wrote = 0;
    for (int k = 0; k < p->len; ++k) data[k] = p->hasrepl[k] ? p->repl[k] : p->before[k];
    p->applied = 1;
    if (!WriteProcessMemory(GetCurrentProcess(), at, data, p->len, &wrote) || wrote != (SIZE_T)p->len ||
        !FlushInstructionCache(GetCurrentProcess(), at, p->len)) {
      plog("patch 0x%X: write failed (win32=%lu); rolling back batch", p->rva, GetLastError());
      for (int j = i; j >= 0; --j) {
        PATCH *row = g_patches + j;
        if (row->applied != 1) continue;
        BYTE *dst = (BYTE *)mod + row->rva;
        if (!WriteProcessMemory(GetCurrentProcess(), dst, row->before, row->len, &wrote) ||
            wrote != (SIZE_T)row->len || !FlushInstructionCache(GetCurrentProcess(), dst, row->len))
          plog("patch 0x%X: rollback failed (win32=%lu)", row->rva, GetLastError());
        row->applied = 0;
      }
      ok = false;
      break;
    }
  }
  bool protections = restore_pages(g_patch_pages, np, page_size);
  if (!ok || !protections) return false;
  for (int i = 0; i < g_npatch; ++i) {
    PATCH *p = g_patches + i;
    plog("patch 0x%X: %s (%s)", p->rva, p->applied == 2 ? "already patched" : "OK", p->why);
  }
  return true;
}

static void configure_grenade_timing(void) {
  DWORD ticks = (450u * g_tweaks.grenade_base_cooldown_pct + 50u) / 100u;
  float seconds = (float)g_tweaks.grenade_dense_contact_ms / 1000.0f;
  for (int i = 0; i < g_npatch; i++) {
    PATCH *p = g_patches + i;
    if (p->rva == 0x11d6b3 && p->len == 6 && !memcmp(p->repl, "\x48\x05\xf8\0\0\0", 6))
      memcpy(p->repl + 2, &ticks, sizeof(ticks));
    if (p->rva == 0x227eb0 && p->len == 4 && !memcmp(p->repl, "\xae\x47\x61\x3e", 4))
      memcpy(p->repl, &seconds, sizeof(seconds));
  }
}

static bool apply_patches_and_features(HMODULE m, DWORD image_size) {
  if (!load_patches()) {
    plog("patch table not applied");
    return false;
  }
  tweaks_load(g_tweakpath, &g_tweaks);
  configure_grenade_timing();
  repair_takeover = g_tweaks.enable_driver_takeover;
  repair_delay_ms = g_tweaks.driver_takeover_delay_ms;
  if (!g_tweaks.enable_driver_takeover) {
    for (int i = 0; i < g_npatch; ++i) {
      PATCH *p = g_patches + i;
      if ((p->rva == 0x966f0 && p->len == 7) || (p->rva == 0x96733 && p->len == 6))
        memcpy(p->repl, p->expect, p->len);
    }
  }
  for (int i = 0; i < g_npatch; ++i) {
    if (!patch_preflight(m, image_size, g_patches + i)) {
      plog("preflight failed; nothing written");
      return false;
    }
  }
  if (!patch_commit(m)) return false;
  plog("patch summary: ok=%d fail=0 skipped=0", g_npatch);
  spot_install(m);
  vehicle_install(m);
  v35_install(m);
  director_install(m);
  return true;
}

static DWORD WINAPI watchdog(LPVOID param) {
  HMODULE m = (HMODULE)param;
  for (int round = 0; round < 30; round++) {
    Sleep(500);
    for (int i = 0; i < g_npatch; i++) {
      PATCH *p = &g_patches[i];
      if (p->applied == 1 || p->applied == 2) {
        unsigned char data[MAXLEN];
        int ok = read_exact((BYTE *)m + p->rva, data, p->len);
        for (int k = 0; ok && k < p->len; ++k)
          if (p->hasrepl[k] && data[k] != p->repl[k]) ok = 0;
        if (!ok) {
          plog("patch 0x%X: REVERTED detected; live code left untouched", p->rva);
          p->applied = 0;
        }
      }
    }
  }
  int ok = 0, fail = 0;
  for (int i = 0; i < g_npatch; i++) {
    if (g_patches[i].applied) ok++; else fail++;
  }
  spot_watchdog();
  vehicle_watchdog();
  v35_watchdog();
  director_watchdog();
  plog("watchdog end: applied=%d failed=%d total=%d", ok, fail, g_npatch);
  if (v35_active() || director_active()) {
    /* The existing worker only reads state and writes counters after the byte watchdog. */
    Sleep(15000);
    for (;;) {
      Addr mod_base = repair_mod ? repair_mod : director_mod;
      if (mod_base && spot_ptr(mod_base + MOD_WORLD)) {
        if (v35_active()) v35_summary();
        if (director_active()) director_summary();
      }
      Sleep(30000);
    }
  }
  return 0;
}

static DWORD WINAPI deferred_patch_worker(LPVOID param) {
  HMODULE m = (HMODULE)param;
  IMAGE_NT_HEADERS64 nt;
  if (!mapped_pe(m, &nt)) {
    plog("patch table not applied: invalid loaded BF1BOT image");
    return 0;
  }
  bool ready = false;
  for (int i = 0; i < 400; ++i) {
    if (module_ready(m, nt.OptionalHeader.SizeOfImage)) {
      ready = true;
      break;
    }
    Sleep(25);
  }
  plog("module=%p unpack_ready=%d", (void *)m, ready ? 1 : 0);
  if (!ready) {
    plog("patch table not applied");
    return 0;
  }
  if (!apply_patches_and_features(m, nt.OptionalHeader.SizeOfImage)) return 0;
  return watchdog(m);
}

void do_patch_work(HMODULE m) {
  if (!m) return;
  IMAGE_NT_HEADERS64 nt;
  if (!mapped_pe(m, &nt)) {
    plog("patch table not applied: invalid loaded BF1BOT image");
    return;
  }
  if (module_ready(m, nt.OptionalHeader.SizeOfImage)) {
    plog("module=%p unpack_ready=1", (void *)m);
    if (!apply_patches_and_features(m, nt.OptionalHeader.SizeOfImage)) return;
    HANDLE t = CreateThread(NULL, 0, watchdog, m, 0, NULL);
    if (t) CloseHandle(t);
    else plog("watchdog start failed (win32=%lu)", GetLastError());
  } else {
    plog("module=%p unpack_ready=0; waiting asynchronously", (void *)m);
    HANDLE t = CreateThread(NULL, 0, deferred_patch_worker, m, 0, NULL);
    if (t) CloseHandle(t);
    else plog("deferred patch worker start failed (win32=%lu)", GetLastError());
  }
}
