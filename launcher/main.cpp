#include "core/conflict_solver.hpp"

#include <windows.h>
#include <tlhelp32.h>
#include <bcrypt.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <unordered_set>
#include <vector>

namespace {

constexpr uint32_t kMaxIpcBytes = 4u * 1024u * 1024u;
constexpr const wchar_t* kDefaultPipe = LR"(\\.\pipe\FrostCompose)";

std::string wide_to_utf8(const std::wstring& ws) {
    if (ws.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()),
                                      nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()),
                        out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

bool iequals_w(const std::wstring& a, const std::wstring& b) {
    return _wcsicmp(a.c_str(), b.c_str()) == 0;
}

std::wstring default_runtime_dll_path() {
    wchar_t exe_path[MAX_PATH * 4]{};
    const DWORD len = GetModuleFileNameW(nullptr, exe_path, static_cast<DWORD>(std::size(exe_path)));
    if (len == 0 || len >= std::size(exe_path)) {
        return L"fc_runtime.dll";
    }
    std::filesystem::path p(std::wstring(exe_path, len));
    return (p.parent_path() / L"fc_runtime.dll").wstring();
}

DWORD find_process_by_name(const std::wstring& name_or_path) {
    const std::wstring target_name = std::filesystem::path(name_or_path).filename().wstring();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;

    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    DWORD pid = 0;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (iequals_w(pe.szExeFile, target_name)) {
                pid = pe.th32ProcessID;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return pid;
}

DWORD find_child_process_by_parent(DWORD parent_pid, const std::wstring& exe_filename) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;

    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    DWORD found = 0;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (pe.th32ParentProcessID == parent_pid &&
                pe.th32ProcessID != parent_pid &&
                iequals_w(pe.szExeFile, exe_filename)) {
                found = pe.th32ProcessID;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

bool is_process_alive(DWORD pid) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    DWORD code = 0;
    const bool alive = GetExitCodeProcess(h, &code) && code == STILL_ACTIVE;
    CloseHandle(h);
    return alive;
}

HMODULE find_remote_module(DWORD pid, const std::wstring& dll_filename, DWORD* out_last_err = nullptr) {
    if (out_last_err) *out_last_err = ERROR_SUCCESS;
    HANDLE snap = INVALID_HANDLE_VALUE;
    DWORD last_err = ERROR_SUCCESS;
    for (int attempt = 0; attempt < 25; ++attempt) {
        snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
        if (snap != INVALID_HANDLE_VALUE) {
            last_err = ERROR_SUCCESS;
            break;
        }
        last_err = GetLastError();
        if (last_err != ERROR_BAD_LENGTH && last_err != ERROR_PARTIAL_COPY) {
            break;
        }
        Sleep(10);
    }
    if (snap == INVALID_HANDLE_VALUE) {
        if (out_last_err) *out_last_err = last_err;
        return nullptr;
    }

    MODULEENTRY32W me{};
    me.dwSize = sizeof(me);
    HMODULE found = nullptr;
    if (Module32FirstW(snap, &me)) {
        do {
            if (iequals_w(me.szModule, dll_filename)) {
                found = me.hModule;
                break;
            }
        } while (Module32NextW(snap, &me));
    }
    CloseHandle(snap);
    return found;
}

bool get_process_exit_code_if_exited(DWORD pid, DWORD& out_exit_code) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    DWORD code = 0;
    const bool ok = GetExitCodeProcess(h, &code) != FALSE;
    CloseHandle(h);
    if (!ok || code == STILL_ACTIVE) return false;
    out_exit_code = code;
    return true;
}

bool read_exact(HANDLE h, void* buf, uint32_t len) {
    uint8_t* p = static_cast<uint8_t*>(buf);
    uint32_t rem = len;
    while (rem > 0) {
        DWORD got = 0;
        if (!ReadFile(h, p, rem, &got, nullptr) || got == 0) return false;
        p += got;
        rem -= got;
    }
    return true;
}

bool write_exact(HANDLE h, const void* buf, uint32_t len) {
    const uint8_t* p = static_cast<const uint8_t*>(buf);
    uint32_t rem = len;
    while (rem > 0) {
        DWORD sent = 0;
        if (!WriteFile(h, p, rem, &sent, nullptr) || sent == 0) return false;
        p += sent;
        rem -= sent;
    }
    return true;
}

bool send_ipc(const std::wstring& pipe_name, const std::string& req_json, std::string& out_resp, uint32_t timeout_ms = 5000) {
    out_resp.clear();
    if (req_json.empty() || req_json.size() > kMaxIpcBytes) return false;

    HANDLE hPipe = INVALID_HANDLE_VALUE;
    const ULONGLONG deadline = GetTickCount64() + timeout_ms;
    while (true) {
        hPipe = CreateFileW(pipe_name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (hPipe != INVALID_HANDLE_VALUE) break;
        if (GetLastError() != ERROR_PIPE_BUSY || GetTickCount64() >= deadline) {
            return false;
        }
        WaitNamedPipeW(pipe_name.c_str(), 100);
    }

    const uint32_t req_len = static_cast<uint32_t>(req_json.size());
    bool ok = write_exact(hPipe, &req_len, sizeof(req_len)) &&
              write_exact(hPipe, req_json.data(), req_len);
    if (ok) {
        uint32_t resp_len = 0;
        if (read_exact(hPipe, &resp_len, sizeof(resp_len)) && resp_len > 0 && resp_len <= kMaxIpcBytes) {
            out_resp.resize(resp_len);
            ok = read_exact(hPipe, out_resp.data(), resp_len);
        } else {
            ok = false;
        }
    }
    CloseHandle(hPipe);
    return ok;
}

int cmd_attach(DWORD pid, const std::wstring& dll_path_in) {
    std::error_code ec;
    std::filesystem::path abs_dll = std::filesystem::weakly_canonical(std::filesystem::path(dll_path_in), ec);
    if (ec || !std::filesystem::exists(abs_dll)) {
        std::cerr << "[ERROR] DLL not found: " << wide_to_utf8(dll_path_in) << "\n";
        return 1;
    }

    const std::wstring dll_path = abs_dll.wstring();
    const std::wstring dll_name = abs_dll.filename().wstring();

    if (find_remote_module(pid, dll_name) != nullptr) {
        std::cout << "[INFO] Module already loaded in PID " << pid << ": " << wide_to_utf8(dll_name) << "\n";
        return 0;
    }

    HANDLE hProc = OpenProcess(
        PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_VM_READ,
        FALSE, pid);
    if (!hProc) {
        std::cerr << "[ERROR] OpenProcess failed for PID " << pid << " (GetLastError=" << GetLastError() << ")\n";
        return 1;
    }

    const size_t bytes = (dll_path.size() + 1) * sizeof(wchar_t);
    LPVOID remote_mem = VirtualAllocEx(hProc, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remote_mem) {
        std::cerr << "[ERROR] VirtualAllocEx failed (GetLastError=" << GetLastError() << ")\n";
        CloseHandle(hProc);
        return 1;
    }

    SIZE_T written = 0;
    if (!WriteProcessMemory(hProc, remote_mem, dll_path.c_str(), bytes, &written) || written != bytes) {
        std::cerr << "[ERROR] WriteProcessMemory failed (GetLastError=" << GetLastError() << ")\n";
        VirtualFreeEx(hProc, remote_mem, 0, MEM_RELEASE);
        CloseHandle(hProc);
        return 1;
    }

    HMODULE hKernel32 = GetModuleHandleW(L"kernel32.dll");
    FARPROC load_lib_w = hKernel32 ? GetProcAddress(hKernel32, "LoadLibraryW") : nullptr;
    if (!load_lib_w) {
        std::cerr << "[ERROR] Failed to resolve kernel32!LoadLibraryW\n";
        VirtualFreeEx(hProc, remote_mem, 0, MEM_RELEASE);
        CloseHandle(hProc);
        return 1;
    }

    HMODULE loaded = nullptr;
    DWORD remote_rc = 0;
    DWORD snap_err = ERROR_SUCCESS;

    for (int attempt = 0; attempt < 2; ++attempt) {
        if (attempt > 0) {
            Sleep(50);
            loaded = find_remote_module(pid, dll_name, &snap_err);
            if (loaded) break;
        }

        HANDLE hThread = CreateRemoteThread(
            hProc, nullptr, 0,
            reinterpret_cast<LPTHREAD_START_ROUTINE>(reinterpret_cast<uintptr_t>(load_lib_w)),
            remote_mem, 0, nullptr);
        if (!hThread) {
            std::cerr << "[ERROR] CreateRemoteThread failed (GetLastError=" << GetLastError() << ")\n";
            VirtualFreeEx(hProc, remote_mem, 0, MEM_RELEASE);
            CloseHandle(hProc);
            return 1;
        }

        const DWORD wait_rc = WaitForSingleObject(hThread, 10000);
        remote_rc = 0;
        if (wait_rc == WAIT_OBJECT_0) {
            GetExitCodeThread(hThread, &remote_rc);
        }
        CloseHandle(hThread);

        if (wait_rc != WAIT_OBJECT_0) {
            VirtualFreeEx(hProc, remote_mem, 0, MEM_RELEASE);
            CloseHandle(hProc);
            std::cerr << "[ERROR] Timed out waiting for remote LoadLibraryW in PID " << pid << "\n";
            return 1;
        }

        for (int poll = 0; poll < 4; ++poll) {
            loaded = find_remote_module(pid, dll_name, &snap_err);
            if (loaded || !is_process_alive(pid)) break;
            Sleep(15);
        }
        if (loaded || !is_process_alive(pid) || remote_rc != 0) {
            break;
        }
    }

    VirtualFreeEx(hProc, remote_mem, 0, MEM_RELEASE);
    CloseHandle(hProc);

    if (!loaded) {
        DWORD proc_exit = 0;
        if (get_process_exit_code_if_exited(pid, proc_exit)) {
            std::cerr << "[ERROR] Target PID " << pid << " exited during LoadLibraryW (exit_code=0x"
                      << std::hex << proc_exit << std::dec << ")\n";
        } else if (remote_rc == 0) {
            std::cerr << "[ERROR] Remote LoadLibraryW returned NULL in PID " << pid
                      << " (blocked by antivirus/security software, loader lock, or missing dependency)\n";
        } else {
            std::cerr << "[ERROR] Remote LoadLibraryW returned 0x" << std::hex << remote_rc << std::dec
                      << " but module is not present in PID " << pid
                      << " (snapshot_err=" << snap_err << ")\n";
        }
        return 1;
    }

    std::cout << "[OK] Injected " << wide_to_utf8(dll_name)
              << " into PID " << pid
              << " (base=0x" << std::hex << reinterpret_cast<uintptr_t>(loaded) << std::dec << ")\n";
    return 0;
}

int cmd_eject(DWORD pid, const std::wstring& dll_name, const std::wstring& pipe_name) {
    HMODULE mod = find_remote_module(pid, dll_name);
    if (!mod) {
        std::cout << "[INFO] Module not loaded in PID " << pid << ": " << wide_to_utf8(dll_name) << "\n";
        return 0;
    }

    // Prefer graceful IPC unload first so runtime shuts down IPC/hooks cleanly.
    std::string resp;
    if (send_ipc(pipe_name, R"({"jsonrpc":"2.0","id":1,"method":"unload","params":{}})", resp, 1500)) {
        for (int i = 0; i < 60; ++i) {
            Sleep(50);
            if (!find_remote_module(pid, dll_name)) {
                std::cout << "[OK] Cleanly unloaded " << wide_to_utf8(dll_name) << " via IPC from PID " << pid << "\n";
                return 0;
            }
        }
    }

    // Fallback: remote FreeLibrary
    mod = find_remote_module(pid, dll_name);
    if (!mod) return 0;

    HANDLE hProc = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION, FALSE, pid);
    if (!hProc) {
        std::cerr << "[ERROR] OpenProcess failed for eject (GetLastError=" << GetLastError() << ")\n";
        return 1;
    }

    HMODULE hKernel32 = GetModuleHandleW(L"kernel32.dll");
    FARPROC free_lib = hKernel32 ? GetProcAddress(hKernel32, "FreeLibrary") : nullptr;
    HANDLE hThread = free_lib
        ? CreateRemoteThread(hProc, nullptr, 0, reinterpret_cast<LPTHREAD_START_ROUTINE>(reinterpret_cast<uintptr_t>(free_lib)), mod, 0, nullptr)
        : nullptr;
    if (hThread) {
        WaitForSingleObject(hThread, 5000);
        CloseHandle(hThread);
    }
    CloseHandle(hProc);

    for (int i = 0; i < 20; ++i) {
        if (!find_remote_module(pid, dll_name)) {
            std::cout << "[OK] Ejected " << wide_to_utf8(dll_name) << " from PID " << pid << "\n";
            return 0;
        }
        Sleep(50);
    }

    std::cerr << "[ERROR] Module still present after eject attempt\n";
    return 1;
}

fc::conflict::ResolutionResult resolve_mods_prelaunch(const std::wstring& runtime_dll_path, bool force_launch) {
    std::error_code ec;
    std::filesystem::path rt = std::filesystem::weakly_canonical(std::filesystem::path(runtime_dll_path), ec);
    if (ec) rt = std::filesystem::path(runtime_dll_path);
    const std::filesystem::path rt_dir = rt.parent_path();
    std::filesystem::path mods_dir = rt_dir / L"mods";
    if (!std::filesystem::exists(mods_dir, ec)) {
        mods_dir = rt_dir / L".." / L"mods";
    }

    auto read_text = [](const std::filesystem::path& path, std::string& out) -> bool {
        std::ifstream ifs(path, std::ios::binary);
        if (!ifs) return false;
        std::ostringstream ss;
        ss << ifs.rdbuf();
        out = ss.str();
        return true;
    };

    bool has_enabled_list = false;
    std::unordered_set<std::string> enabled_ids;
    std::string enabled_raw;
    if (std::filesystem::exists(mods_dir, ec) && read_text(mods_dir / L"enabled_mods.json", enabled_raw)) {
        has_enabled_list = true;
        size_t pos = 0;
        while (pos < enabled_raw.size()) {
            const size_t q1 = enabled_raw.find('"', pos);
            if (q1 == std::string::npos) break;
            const size_t q2 = enabled_raw.find('"', q1 + 1);
            if (q2 == std::string::npos) break;
            std::string tok = enabled_raw.substr(q1 + 1, q2 - q1 - 1);
            if (!tok.empty() && tok != "enabled") {
                enabled_ids.insert(fc::conflict::to_lower_ascii(tok));
            }
            pos = q2 + 1;
        }
    }

    std::vector<fc::conflict::ModManifest> manifests;
    if (std::filesystem::exists(mods_dir, ec) && std::filesystem::is_directory(mods_dir, ec)) {
        std::vector<std::filesystem::path> dirs;
        for (const auto& entry : std::filesystem::directory_iterator(mods_dir, ec)) {
            if (entry.is_directory(ec)) dirs.push_back(entry.path());
        }
        std::sort(dirs.begin(), dirs.end());

        for (const auto& dir : dirs) {
            std::string raw;
            if (!read_text(dir / L"mod.json", raw)) continue;
            fc::conflict::ModManifest m{};
            if (!fc::conflict::parse_mod_manifest_json(raw, m)) continue;
            if (m.id.empty()) m.id = wide_to_utf8(dir.filename().wstring());
            const std::string low_id = fc::conflict::to_lower_ascii(m.id);
            m.enabled = has_enabled_list ? (enabled_ids.count(low_id) > 0) : m.enabled_by_default;
            for (const auto& rel_rule : m.rules) {
                if (rel_rule.empty()) continue;
                std::string r_raw;
                if (read_text(dir / utf8_to_wide(rel_rule), r_raw)) {
                    fc::conflict::extract_rule_claims_from_json(r_raw, m.capabilities);
                }
            }
            manifests.push_back(std::move(m));
        }
    }

    return fc::conflict::solve_mod_graph(manifests, force_launch);
}

bool plan_has_active_capability(const fc::conflict::ResolutionResult& plan, std::string_view cap_key) {
    const std::string norm = fc::conflict::normalize_resource_key(cap_key);
    for (const auto& m : plan.mods) {
        if (m.state != fc::conflict::LifecycleState::Active && m.state != fc::conflict::LifecycleState::Partial) {
            continue;
        }
        for (const auto& c : m.claimed_resources) {
            if (fc::conflict::to_lower_ascii(c) == norm) return true;
        }
    }
    return false;
}

void ensure_offline_origin_env_defaults() {
    auto set_if_missing = [](const wchar_t* key, const wchar_t* val) {
        wchar_t buf[64]{};
        if (GetEnvironmentVariableW(key, buf, static_cast<DWORD>(std::size(buf))) == 0) {
            SetEnvironmentVariableW(key, val);
        }
    };
    set_if_missing(L"EAFreeTrialGame", L"false");
    set_if_missing(L"EAAuthCode", L"NeedsAFreshAuthCode");
    set_if_missing(L"EALaunchOfflineMode", L"false");
    set_if_missing(L"EALaunchEnv", L"production");
    set_if_missing(L"EAEntitlementSource", L"EA");
    set_if_missing(L"EAUseIGOAPI", L"0");
    set_if_missing(L"EALicenseToken", L"Origin.OFR.50.0000721");
    set_if_missing(L"EALaunchCode", L"unavailable");
    set_if_missing(L"EARtPLaunchCode", L"0123456789ABCDEF");
    set_if_missing(L"EALsxPort", L"3216");
    set_if_missing(L"EAEgsProxyIpcPort", L"1705");
    set_if_missing(L"EASteamProxyIpcPort", L"1704");
    set_if_missing(L"EASecureLaunchTokenTemp", L"1001006949032");
    set_if_missing(L"EAExternalSource", L"EA");
    set_if_missing(L"ContentId", L"1026023");
    set_if_missing(L"EAConnectionId", L"1026023");
    set_if_missing(L"OPENSSL_ia32cap", L"~0x200000200000000");
    set_if_missing(L"EALaunchOwner", L"EA");
    set_if_missing(L"OriginSessionKey", L"71020304-0506-4708-890a-0b0c0d0e0f10");
}

void wait_for_ipc_ready(const std::wstring& pipe_name, DWORD max_wait_ms) {
    const ULONGLONG deadline = GetTickCount64() + max_wait_ms;
    std::string resp;
    while (GetTickCount64() < deadline) {
        if (send_ipc(pipe_name, R"({"jsonrpc":"2.0","id":1,"method":"ping","params":{}})", resp, 150)) {
            return;
        }
        Sleep(50);
    }
}

std::wstring build_offline_bf1_default_args(const std::wstring& existing_args) {
    auto has_arg = [&](const wchar_t* flag) -> bool {
        if (existing_args.empty()) return false;
        std::wstring low_ex = existing_args;
        std::wstring low_fl = flag;
        for (auto& c : low_ex) c = static_cast<wchar_t>(towlower(c));
        for (auto& c : low_fl) c = static_cast<wchar_t>(towlower(c));
        return low_ex.find(low_fl) != std::wstring::npos;
    };

    std::wstring out;
    auto add_if_missing = [&](const wchar_t* flag, const wchar_t* full_arg) {
        if (!has_arg(flag)) {
            if (!out.empty()) out += L" ";
            out += full_arg;
        }
    };

    // Match BF1OFFLINE pure offline LAN backend & server/client limits (prevents hanging on
    // "Personalizing your experience" waiting for EA Blaze/Sparta Gateway).
    add_if_missing(L"-Online.ClientIsPresenceEnabled", L"-Online.ClientIsPresenceEnabled false");
    add_if_missing(L"-Online.ServerIsPresenceEnabled", L"-Online.ServerIsPresenceEnabled false");
    add_if_missing(L"-Online.Backend", L"-Online.Backend Backend_Lan");
    add_if_missing(L"-Server.OutgoingHighFrequencyCap", L"-Server.OutgoingHighFrequencyCap 60");
    add_if_missing(L"-Server.OutgoingHighFrequency ", L"-Server.OutgoingHighFrequency 60");
    add_if_missing(L"-Game.MaxPlayerCount", L"-Game.MaxPlayerCount 255");
    add_if_missing(L"-Game.MaxSpectatorCount", L"-Game.MaxSpectatorCount 0");
    add_if_missing(L"-Network.MaxClientCount", L"-Network.MaxClientCount 255");
    add_if_missing(L"-SyncedBFSettings.IsRanked", L"-SyncedBFSettings.IsRanked true");
    return out;
}

int cmd_launch(const std::wstring& exe_path, const std::wstring& extra_args, const std::wstring& dll_path, DWORD delay_ms, bool early, bool force_launch) {
    std::filesystem::path p(exe_path);
    if (!std::filesystem::exists(p)) {
        std::cerr << "[ERROR] Target executable not found: " << wide_to_utf8(exe_path) << "\n";
        return 1;
    }

    // Pre-launch deterministic conflict & dependency verification (SSOT with WPF and fc_runtime)
    const auto plan = resolve_mods_prelaunch(dll_path, force_launch);
    if (plan.has_fatal_errors()) {
        for (const auto& d : plan.diagnostics) {
            if (d.severity == fc::conflict::Severity::Fatal) {
                std::cerr << "[ERROR] Fatal mod dependency/order error (" << d.kind << "): " << d.message << "\n";
            }
        }
        return 2;
    }
    if (plan.has_semantic_conflicts() && !force_launch) {
        for (const auto& d : plan.diagnostics) {
            if (d.severity == fc::conflict::Severity::Conflict) {
                std::cerr << "[ERROR] Mod exclusive conflict (" << d.kind << " on " << d.resource << "): " << d.message << "\n";
            }
        }
        std::cerr << "[ERROR] Launch blocked due to unwaived semantic conflicts. Pass --force-launch to override.\n";
        return 3;
    }
    if (plan.has_semantic_conflicts() && force_launch) {
        std::cout << "[WARN] Force-launching despite unwaived semantic mod conflicts (--force-launch).\n";
    }

    SetEnvironmentVariableW(L"FC_FORCE_LAUNCH", force_launch ? L"1" : L"0");

    const std::wstring exe_name = p.filename().wstring();
    const bool is_bf1_offline = iequals_w(exe_name, L"BF1OFFLINE.exe");
    const bool has_relaunch_bootstrap = is_bf1_offline && plan_has_active_capability(plan, "bf1.bootstrap.relaunch");
    if (is_bf1_offline) {
        // Intel 10th-14th gen CPUs require OPENSSL_ia32cap workaround for BF1's legacy OpenSSL in dbdata.dll
        // regardless of whether a relaunch bootstrap mod handles Origin/LSX env setup.
        wchar_t ossl_buf[64]{};
        if (GetEnvironmentVariableW(L"OPENSSL_ia32cap", ossl_buf, static_cast<DWORD>(std::size(ossl_buf))) == 0) {
            SetEnvironmentVariableW(L"OPENSSL_ia32cap", L"~0x200000200000000");
        }
        if (!has_relaunch_bootstrap) {
            ensure_offline_origin_env_defaults();
        }
    }

    std::wstring cmdline = L"\"" + exe_path + L"\"";
    if (!extra_args.empty()) {
        cmdline += L" " + extra_args;
    }
    if (is_bf1_offline && !has_relaunch_bootstrap) {
        const std::wstring offline_args = build_offline_bf1_default_args(extra_args);
        if (!offline_args.empty()) {
            cmdline += L" " + offline_args;
        }
    }
    std::vector<wchar_t> cmd_buf(cmdline.begin(), cmdline.end());
    cmd_buf.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    const std::wstring work_dir = p.parent_path().wstring();

    if (!CreateProcessW(exe_path.c_str(), cmd_buf.data(), nullptr, nullptr, FALSE,
                        0, nullptr, work_dir.empty() ? nullptr : work_dir.c_str(), &si, &pi)) {
        std::cerr << "[ERROR] CreateProcessW failed (GetLastError=" << GetLastError() << ")\n";
        return 1;
    }

    const DWORD pid = pi.dwProcessId;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    if (early || delay_ms == 0) {
        std::cout << "[INFO] Launched PID " << pid << " (early attach mode, waiting for kernel32.dll)...\n";
        for (int i = 0; i < 2500; ++i) {
            if (find_remote_module(pid, L"kernel32.dll") != nullptr || !is_process_alive(pid)) {
                break;
            }
            Sleep(2);
        }
    } else {
        std::cout << "[INFO] Launched PID " << pid << ", waiting " << delay_ms << "ms before attach...\n";
        Sleep(delay_ms);
    }
    const int rc = cmd_attach(pid, dll_path);
    if (rc != 0 || !early) {
        if (rc == 0) wait_for_ipc_ready(kDefaultPipe, 1500);
        return rc;
    }

    if (!has_relaunch_bootstrap) {
        wait_for_ipc_ready(kDefaultPipe, 1500);
        return 0;
    }

    // Self-relaunching bootstrap mods (cap:bf1.bootstrap.relaunch) spawn a child process with
    // inherited environment variables and exit the transient parent. Follow and attach to the child.
    for (int i = 0; i < 160; ++i) {
        const DWORD child_pid = find_child_process_by_parent(pid, exe_name);
        if (child_pid != 0) {
            std::cout << "[INFO] Detected relaunched child PID " << child_pid
                      << " (parent " << pid << "), waiting for kernel32.dll...\n";
            bool k32_ready = false;
            for (int k = 0; k < 500; ++k) {
                if (find_remote_module(child_pid, L"kernel32.dll") != nullptr) {
                    k32_ready = true;
                    break;
                }
                if (!is_process_alive(child_pid)) {
                    break;
                }
                Sleep(10);
            }
            if (!k32_ready) {
                DWORD child_exit = 0;
                if (get_process_exit_code_if_exited(child_pid, child_exit)) {
                    std::cerr << "[ERROR] Relaunched child PID " << child_pid
                              << " exited before initialization (exit_code=0x"
                              << std::hex << child_exit << std::dec << ")\n";
                } else {
                    std::cerr << "[ERROR] Timed out waiting for kernel32.dll in child PID " << child_pid << "\n";
                }
                return 1;
            }
            Sleep(30);
            const int child_rc = cmd_attach(child_pid, dll_path);
            if (child_rc == 0) {
                wait_for_ipc_ready(kDefaultPipe, 1500);
            }
            return child_rc;
        }
        if (!is_process_alive(pid) && i >= 30) {
            break;
        }
        Sleep(50);
    }
    wait_for_ipc_ready(kDefaultPipe, 1500);
    return 0;
}

int cmd_fingerprint(const std::wstring& file_path) {
    HANDLE hFile = CreateFileW(file_path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        std::cerr << "[ERROR] Cannot open file: " << wide_to_utf8(file_path) << "\n";
        return 1;
    }

    LARGE_INTEGER fsize{};
    GetFileSizeEx(hFile, &fsize);

    // Read headers
    std::vector<uint8_t> hdr(64 * 1024);
    DWORD hdr_read = 0;
    ReadFile(hFile, hdr.data(), static_cast<DWORD>(hdr.size()), &hdr_read, nullptr);

    uint32_t timestamp = 0;
    uint32_t size_of_image = 0;
    uint32_t ep_rva = 0;
    uint64_t image_base = 0;
    uint16_t num_sections = 0;

    if (hdr_read >= sizeof(IMAGE_DOS_HEADER)) {
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(hdr.data());
        if (dos->e_magic == IMAGE_DOS_SIGNATURE &&
            static_cast<size_t>(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS64) <= hdr_read) {
            const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(hdr.data() + dos->e_lfanew);
            if (nt->Signature == IMAGE_NT_SIGNATURE) {
                timestamp = nt->FileHeader.TimeDateStamp;
                num_sections = nt->FileHeader.NumberOfSections;
                size_of_image = nt->OptionalHeader.SizeOfImage;
                ep_rva = nt->OptionalHeader.AddressOfEntryPoint;
                image_base = nt->OptionalHeader.ImageBase;
            }
        }
    }

    // Rewind and compute SHA-256
    LARGE_INTEGER zero{};
    SetFilePointerEx(hFile, zero, nullptr, FILE_BEGIN);

    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_HASH_HANDLE hHash = nullptr;
    std::string sha_hex;
    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0) {
        DWORD obj_size = 0, cb = 0;
        if (BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&obj_size), sizeof(obj_size), &cb, 0) == 0) {
            std::vector<UCHAR> obj(obj_size);
            if (BCryptCreateHash(hAlg, &hHash, obj.data(), obj_size, nullptr, 0, 0) == 0) {
                std::vector<UCHAR> buf(1024 * 1024);
                DWORD got = 0;
                while (ReadFile(hFile, buf.data(), static_cast<DWORD>(buf.size()), &got, nullptr) && got > 0) {
                    BCryptHashData(hHash, buf.data(), got, 0);
                }
                UCHAR digest[32]{};
                if (BCryptFinishHash(hHash, digest, sizeof(digest), 0) == 0) {
                    char hex[65]{};
                    for (size_t i = 0; i < 32; ++i) std::snprintf(hex + i * 2, 3, "%02X", digest[i]);
                    sha_hex.assign(hex, 64);
                }
            }
        }
    }
    if (hHash) BCryptDestroyHash(hHash);
    if (hAlg) BCryptCloseAlgorithmProvider(hAlg, 0);
    CloseHandle(hFile);

    std::cout << "File:           " << wide_to_utf8(file_path) << "\n"
              << "Size:           " << fsize.QuadPart << " bytes\n"
              << "SHA-256:        " << sha_hex << "\n"
              << "TimeDateStamp:  0x" << std::hex << std::uppercase << timestamp << "\n"
              << "ImageBase:      0x" << image_base << "\n"
              << "SizeOfImage:    0x" << size_of_image << "\n"
              << "EntryPointRVA:  0x" << ep_rva << std::dec << "\n"
              << "Sections:       " << num_sections << "\n";
    return 0;
}

void print_usage() {
    std::cout << "Frost Compose Launcher (M0)\n"
              << "Usage:\n"
              << "  fc_launcher attach (--pid <pid> | --process <name.exe>) [--dll <path>]\n"
              << "  fc_launcher launch --exe <path> [--args <args>] [--dll <path>] [--delay-ms <ms>]\n"
              << "  fc_launcher eject  (--pid <pid> | --process <name.exe>) [--dll-name <fc_runtime.dll>] [--pipe <name>]\n"
              << "  fc_launcher ipc <method> [--params <json>] [--pipe <name>]\n"
              << "  fc_launcher fingerprint <file_path>\n";
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        print_usage();
        return 1;
    }

    const std::string cmd = argv[1];
    if (cmd == "attach") {
        DWORD pid = 0;
        std::wstring proc_name;
        std::wstring dll_path = default_runtime_dll_path();

        for (int i = 2; i < argc; ++i) {
            std::string a = argv[i];
            if (a == "--pid" && i + 1 < argc) {
                pid = static_cast<DWORD>(std::stoul(argv[++i]));
            } else if (a == "--process" && i + 1 < argc) {
                proc_name = utf8_to_wide(argv[++i]);
            } else if (a == "--dll" && i + 1 < argc) {
                dll_path = utf8_to_wide(argv[++i]);
            }
        }
        if (pid == 0 && !proc_name.empty()) {
            pid = find_process_by_name(proc_name);
            if (pid == 0) {
                std::cerr << "[ERROR] Running process not found: " << wide_to_utf8(proc_name)
                          << " (start the game first, or use 'fc_launcher launch --exe <path>')\n";
                return 1;
            }
        }
        if (pid == 0) {
            std::cerr << "[ERROR] Specify --pid or --process\n";
            return 1;
        }
        return cmd_attach(pid, dll_path);
    }

    if (cmd == "launch") {
        std::wstring exe_path;
        std::wstring extra_args;
        std::wstring dll_path = default_runtime_dll_path();
        DWORD delay_ms = 2000;
        bool early = false;
        bool force_launch = false;

        for (int i = 2; i < argc; ++i) {
            std::string a = argv[i];
            if (a == "--exe" && i + 1 < argc) {
                exe_path = utf8_to_wide(argv[++i]);
            } else if (a == "--args" && i + 1 < argc) {
                extra_args = utf8_to_wide(argv[++i]);
            } else if (a == "--dll" && i + 1 < argc) {
                dll_path = utf8_to_wide(argv[++i]);
            } else if (a == "--delay-ms" && i + 1 < argc) {
                delay_ms = static_cast<DWORD>(std::stoul(argv[++i]));
            } else if (a == "--early") {
                early = true;
            } else if (a == "--force-launch") {
                force_launch = true;
            }
        }
        if (exe_path.empty()) {
            std::cerr << "[ERROR] Specify --exe\n";
            return 1;
        }
        return cmd_launch(exe_path, extra_args, dll_path, delay_ms, early, force_launch);
    }

    if (cmd == "eject") {
        DWORD pid = 0;
        std::wstring proc_name;
        std::wstring dll_name = L"fc_runtime.dll";
        std::wstring pipe_name = kDefaultPipe;

        for (int i = 2; i < argc; ++i) {
            std::string a = argv[i];
            if (a == "--pid" && i + 1 < argc) {
                pid = static_cast<DWORD>(std::stoul(argv[++i]));
            } else if (a == "--process" && i + 1 < argc) {
                proc_name = utf8_to_wide(argv[++i]);
            } else if (a == "--dll-name" && i + 1 < argc) {
                dll_name = utf8_to_wide(argv[++i]);
            } else if (a == "--pipe" && i + 1 < argc) {
                pipe_name = utf8_to_wide(argv[++i]);
            }
        }
        if (pid == 0 && !proc_name.empty()) {
            pid = find_process_by_name(proc_name);
            if (pid == 0) {
                std::cerr << "[ERROR] Running process not found: " << wide_to_utf8(proc_name)
                          << " (start the game first, or use 'fc_launcher launch --exe <path>')\n";
                return 1;
            }
        }
        if (pid == 0) {
            std::cerr << "[ERROR] Specify --pid or --process\n";
            return 1;
        }
        return cmd_eject(pid, dll_name, pipe_name);
    }

    if (cmd == "ipc") {
        if (argc < 3) {
            std::cerr << "[ERROR] Specify IPC method name (e.g. ping, status, probe_rtti, dump_typeinfo, unload)\n";
            return 1;
        }
        const std::string method = argv[2];
        std::string params = "{}";
        std::wstring pipe_name = kDefaultPipe;

        for (int i = 3; i < argc; ++i) {
            std::string a = argv[i];
            if (a == "--params" && i + 1 < argc) {
                params = argv[++i];
            } else if (a == "--pipe" && i + 1 < argc) {
                pipe_name = utf8_to_wide(argv[++i]);
            }
        }

        const std::string req = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"" + method +
                                "\",\"params\":" + params + "}";
        std::string resp;
        if (!send_ipc(pipe_name, req, resp, 5000)) {
            std::cerr << "[ERROR] IPC call failed (is fc_runtime.dll attached?)\n";
            return 1;
        }
        std::cout << resp << "\n";
        return (resp.find("\"error\"") != std::string::npos) ? 2 : 0;
    }

    if (cmd == "fingerprint") {
        if (argc < 3) {
            std::cerr << "[ERROR] Specify file path\n";
            return 1;
        }
        return cmd_fingerprint(utf8_to_wide(argv[2]));
    }

    print_usage();
    return 1;
}
