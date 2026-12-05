// Frost Compose C-ABI entry point for Battlefield-Director (bf1-robot mod)
// Replaces legacy dinput8.dll proxy hijacking with native Frost Compose mod loading.
#include "proxy_internal.h"
#include "sdk/fc_sdk.h"

static const FcHostApi *g_fc_host = NULL;
static LONG g_director_started = 0;

static void fc_log_msg(const char *msg) {
  if (g_fc_host && g_fc_host->log_info && msg) {
    g_fc_host->log_info("bf1-robot", msg);
  }
}

static bool file_exists_w(const WCHAR *path) {
  DWORD attr = GetFileAttributesW(path);
  return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

static bool join_path_w(WCHAR *out, size_t cap, const WCHAR *dir, const WCHAR *rel) {
  if (!dir || !rel || !dir[0]) return false;
  int n = swprintf(out, cap, L"%ls%ls", dir, rel);
  return n > 0 && (size_t)n < cap;
}

static void resolve_config_file(WCHAR *out, size_t cap,
                                const WCHAR *mod_dir,
                                const WCHAR *game_dir,
                                const WCHAR *filename) {
  WCHAR cand[PATH_CAP];
  if (swprintf(cand, PATH_CAP, L"%lspatches\\%ls", mod_dir, filename) > 0 && file_exists_w(cand)) {
    wcsncpy(out, cand, cap - 1);
    out[cap - 1] = 0;
    return;
  }
  if (join_path_w(cand, PATH_CAP, mod_dir, filename) && file_exists_w(cand)) {
    wcsncpy(out, cand, cap - 1);
    out[cap - 1] = 0;
    return;
  }
  if (game_dir[0] && join_path_w(cand, PATH_CAP, game_dir, filename) && file_exists_w(cand)) {
    wcsncpy(out, cand, cap - 1);
    out[cap - 1] = 0;
    return;
  }
  // Default fallback path for diagnostics
  swprintf(out, cap, L"%lspatches\\%ls", mod_dir, filename);
}

static bool init_fc_paths(WCHAR *out_mod_dir, size_t mod_cap, WCHAR *out_game_dir, size_t game_cap) {
  DWORD n = GetModuleFileNameW(g_self, g_selfpath, PATH_CAP);
  WCHAR *slash = (n && n < PATH_CAP) ? wcsrchr(g_selfpath, L'\\') : NULL;
  if (!slash) return false;
  size_t mod_len = (size_t)(slash - g_selfpath) + 1;
  if (mod_len >= mod_cap) return false;
  memcpy(out_mod_dir, g_selfpath, mod_len * sizeof(WCHAR));
  out_mod_dir[mod_len] = 0;

  out_game_dir[0] = 0;
  DWORD exe_n = GetModuleFileNameW(NULL, g_exepath, PATH_CAP);
  if (exe_n && exe_n < PATH_CAP) {
    WCHAR *exe_slash = wcsrchr(g_exepath, L'\\');
    if (exe_slash) {
      size_t game_len = (size_t)(exe_slash - g_exepath) + 1;
      if (game_len < game_cap) {
        memcpy(out_game_dir, g_exepath, game_len * sizeof(WCHAR));
        out_game_dir[game_len] = 0;
      }
    }
  } else {
    g_exepath[0] = 0;
  }

  // Resolve bf1bot.dll: prefer mod_dir\bf1bot.dll, fallback to game_dir\bf1bot.dll
  WCHAR cand[PATH_CAP];
  if (join_path_w(cand, PATH_CAP, out_mod_dir, L"bf1bot.dll") && file_exists_w(cand)) {
    wcsncpy(g_modpath, cand, PATH_CAP - 1);
    g_modpath[PATH_CAP - 1] = 0;
  } else if (out_game_dir[0] && join_path_w(cand, PATH_CAP, out_game_dir, L"bf1bot.dll") && file_exists_w(cand)) {
    wcsncpy(g_modpath, cand, PATH_CAP - 1);
    g_modpath[PATH_CAP - 1] = 0;
  } else {
    join_path_w(g_modpath, PATH_CAP, out_mod_dir, L"bf1bot.dll");
  }

  resolve_config_file(g_patchpath, PATH_CAP, out_mod_dir, out_game_dir, L"bf1bot_patches.txt");
  resolve_config_file(g_spotpath, PATH_CAP, out_mod_dir, out_game_dir, L"bf1bot_spot.ini");
  resolve_config_file(g_tweakpath, PATH_CAP, out_mod_dir, out_game_dir, L"bf1bot_tweaks.ini");
  join_path_w(g_logpath, PATH_CAP, out_mod_dir, L"bf1bot_patch.log");

  DWORD t = GetTempPathW(PATH_CAP, g_temp_log);
  if (t && t < PATH_CAP - 48) {
    if (g_temp_log[t - 1] != L'\\') {
      g_temp_log[t++] = L'\\';
      g_temp_log[t] = 0;
    }
    swprintf(g_temp_log + t, 48, L"BF1BOT-%lu-patch.log", GetCurrentProcessId());
  } else {
    g_temp_log[0] = 0;
  }
  return true;
}

static bool file_read_at(HANDLE f, LONG offset, void *out, DWORD length) {
  DWORD got = 0;
  return SetFilePointer(f, offset, NULL, FILE_BEGIN) != INVALID_SET_FILE_POINTER &&
    ReadFile(f, out, length, &got, NULL) && got == length;
}

static bool same_file(HANDLE modfile) {
  HANDLE self = CreateFileW(g_selfpath, FILE_READ_ATTRIBUTES,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            NULL, OPEN_EXISTING, 0, NULL);
  if (self == INVALID_HANDLE_VALUE) return false;
  BY_HANDLE_FILE_INFORMATION a, b;
  bool same = GetFileInformationByHandle(self, &a) && GetFileInformationByHandle(modfile, &b)
    && a.dwVolumeSerialNumber == b.dwVolumeSerialNumber
    && a.nFileIndexHigh == b.nFileIndexHigh
    && a.nFileIndexLow == b.nFileIndexLow;
  CloseHandle(self);
  return same;
}

static bool plausible_mod(HANDLE f) {
  IMAGE_DOS_HEADER dos;
  IMAGE_NT_HEADERS64 nt;
  return file_read_at(f, 0, &dos, sizeof(dos)) && dos.e_magic == IMAGE_DOS_SIGNATURE &&
    dos.e_lfanew >= (LONG)sizeof(dos) && dos.e_lfanew <= 0x10000 &&
    file_read_at(f, dos.e_lfanew, &nt, sizeof(nt)) &&
    nt.Signature == IMAGE_NT_SIGNATURE && nt.FileHeader.Machine == IMAGE_FILE_MACHINE_AMD64 &&
    (nt.FileHeader.Characteristics & IMAGE_FILE_DLL) &&
    nt.OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC &&
    nt.OptionalHeader.SizeOfImage > 0xeca368;
}

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID reserved) {
  (void)reserved;
  if (reason == DLL_PROCESS_ATTACH) {
    DisableThreadLibraryCalls(hinst);
    g_self = (HMODULE)hinst;
  }
  return TRUE;
}

static bool is_legacy_dinput8_proxy_loaded(void) {
  HMODULE di = GetModuleHandleW(L"dinput8.dll");
  if (!di) return false;
  WCHAR di_path[PATH_CAP];
  WCHAR sys_dir[MAX_PATH];
  DWORD n = GetModuleFileNameW(di, di_path, PATH_CAP);
  UINT sn = GetSystemDirectoryW(sys_dir, MAX_PATH);
  if (!n || n >= PATH_CAP || !sn) return false;
  return _wcsnicmp(di_path, sys_dir, sn) != 0;
}

static bool is_process_bootstrapped(void) {
  WCHAR buf[64];
  if (GetEnvironmentVariableW(L"BF1_PORT_BOOTSTRAPPED", buf, 64) > 0) return true;
  if (GetEnvironmentVariableW(L"OriginSessionKey", buf, 64) > 0) return true;
  return false;
}

static void suppress_bf1bot_console(HMODULE m) {
  if (!m) return;
  IMAGE_NT_HEADERS64 nt;
  if (mapped_pe(m, &nt) && nt.OptionalHeader.SizeOfImage >= 0x71B1720u) {
    // Arm bf1bot.dll's internal console_once atomic guard (RVA 0x71B171C) verified by EXPECT bytes
    // at RVA 0x14E589 (`lock cmpxchg [rip+0x706318a], r12d; jne 0x14e701`) so AllocConsole is skipped.
    static const unsigned char kExpectConsoleGuard[15] = {
      0xF0, 0x44, 0x0F, 0xB1, 0x25, 0x8A, 0x31, 0x06, 0x07,
      0x0F, 0x85, 0x69, 0x01, 0x00, 0x00
    };
    unsigned char cur[15];
    if (read_exact((BYTE *)m + 0x14E589u, cur, sizeof(cur)) &&
        memcmp(cur, kExpectConsoleGuard, sizeof(cur)) == 0) {
      InterlockedExchange((volatile LONG *)((BYTE *)m + 0x71B171Cu), 1);
      plog("suppressed bf1bot.dll AllocConsole banner window (console_once guard armed)");
    }
  }
  IMAGE_NT_HEADERS64 host_nt;
  HMODULE host_exe = GetModuleHandleW(NULL);
  if (host_exe && mapped_pe(host_exe, &host_nt) &&
      host_nt.OptionalHeader.Subsystem == IMAGE_SUBSYSTEM_WINDOWS_GUI &&
      GetConsoleWindow() != NULL) {
    FreeConsole();
  }
}

FC_MOD_EXPORT FcResult fc_mod_init(const FcHostApi *host) {
  if (!host) return FC_ERR_INVALID_ARG;
  if (host->struct_size < sizeof(FcHostApi)) return FC_ERR_BUFFER_TOO_SMALL;
  if (host->abi_version != FC_SDK_ABI_VERSION) return FC_ERR_ABI_MISMATCH;

  g_fc_host = host;
  if (InterlockedCompareExchange(&g_director_started, 1, 0) != 0) {
    fc_log_msg("bf1-robot director already initialized in this process");
    return FC_OK;
  }

  WCHAR mod_dir[PATH_CAP];
  WCHAR game_dir[PATH_CAP];
  if (!init_fc_paths(mod_dir, PATH_CAP, game_dir, PATH_CAP)) {
    fc_log_msg("failed to resolve mod paths");
    return FC_ERR_INTERNAL;
  }

  plog("=== Frost Compose mod attach: bf1-robot (Battlefield-Director v3.5-r2) ===");
  fc_log_msg("starting Battlefield-Director (pure FC mod mode, zero dinput8 proxy)");

  const bool was_bootstrapped = is_process_bootstrapped();

  // 1. Check if bf1bot.dll is already loaded in the process
  HMODULE m = GetModuleHandleW(L"bf1bot.dll");
  if (m && m != g_self) {
    if (is_legacy_dinput8_proxy_loaded()) {
      plog("legacy non-System32 dinput8.dll proxy already loaded bf1bot.dll at %p; skipping duplicate patch install", (void *)m);
      fc_log_msg("legacy dinput8.dll proxy already active; skipping duplicate patch install (delete game-dir dinput8.dll for pure FC mode)");
      return FC_OK;
    }
    suppress_bf1bot_console(m);
    plog("detected already-loaded bf1bot.dll at %p", (void *)m);
    fc_log_msg("detected already-loaded bf1bot.dll; attaching Director patches & hooks");
  } else {
    // 2. Validate and load bf1bot.dll directly from mod directory or game directory
    HANDLE f = CreateFileW(g_modpath, GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) {
      plog("bf1bot.dll not found in mod dir or game dir (win32=%lu)", GetLastError());
      fc_log_msg("bf1bot.dll not found; place bf1bot.dll in mods/bf1-robot/ or game directory");
      return FC_ERR_NOT_FOUND;
    }

    bool same = same_file(f);
    bool ok = !same && plausible_mod(f);
    CloseHandle(f);

    if (!ok) {
      plog("bf1bot.dll failed PE sanity check (same=%d)", same ? 1 : 0);
      fc_log_msg("bf1bot.dll failed PE sanity check (expected original x64 bf1bot.dll)");
      return FC_ERR_INVALID_ARG;
    }

    m = LoadLibraryW(g_modpath);
    DWORD err = m ? 0 : GetLastError();
    plog("LoadLibraryW(bf1bot.dll) -> %p win32=%lu", (void *)m, err);
    if (!m || m == g_self) {
      fc_log_msg("LoadLibraryW(bf1bot.dll) failed");
      return FC_ERR_INTERNAL;
    }
    suppress_bf1bot_console(m);
    if (!was_bootstrapped) {
      plog("bootstrapper parent process (pid=%lu): loaded bf1bot.dll for child relaunch; deferring patches to child",
           GetCurrentProcessId());
      fc_log_msg("bootstrapper parent process: loaded bf1bot.dll to relaunch offline child process");
      return FC_OK;
    }
    fc_log_msg("loaded bf1bot.dll directly via Frost Compose mod loader (silent console)");
  }

  // Pin our DLL once we patch bf1bot.dll's code with near RX relay hooks so bf1bot.dll can never jump into unmapped pages.
  HMODULE pinned = NULL;
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                     (const WCHAR *)g_self, &pinned);

  spot_game = (Addr)GetModuleHandleW(NULL);
  do_patch_work(m);
  fc_log_msg("Battlefield-Director patches & AI hooks dispatched (see mods/bf1-robot/bf1bot_patch.log)");
  return FC_OK;
}

FC_MOD_EXPORT void fc_mod_shutdown(void) {
  fc_log_msg("fc_mod_shutdown notified (bf1bot patches remain pinned safely for process lifetime)");
  g_fc_host = NULL;
}
