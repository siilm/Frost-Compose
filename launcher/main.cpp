#include "core/conflict_solver.hpp"
#include "core/datapack.hpp"
#include "core/external_asset.hpp"
#include "core/json_mini.hpp"
#include "core/mod_state.hpp"

#include <windows.h>
#include <shellapi.h>
#include <winioctl.h>
#include <tlhelp32.h>
#include <bcrypt.h>

#include <algorithm>
#include <cctype>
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

HMODULE find_remote_module(DWORD pid, const std::wstring& dll_filename) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (snap == INVALID_HANDLE_VALUE) return nullptr;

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

bool send_ipc(const std::wstring& pipe_name, const std::string& req_json, std::string& out_resp,
              uint32_t timeout_ms = 5000, HANDLE* server = nullptr, DWORD expected_pid = 0) {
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

    ULONG peer = 0;
    if (expected_pid && (!GetNamedPipeServerProcessId(hPipe, &peer) || peer != expected_pid)) {
        CloseHandle(hPipe);
        return false;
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
    if (ok && server) {
        ULONG pid = 0;
        ok = GetNamedPipeServerProcessId(hPipe, &pid) && pid != 0;
        if (ok) {
            *server = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            ok = *server != nullptr;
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
    CloseHandle(hThread);
    VirtualFreeEx(hProc, remote_mem, 0, MEM_RELEASE);
    CloseHandle(hProc);

    if (wait_rc != WAIT_OBJECT_0) {
        std::cerr << "[ERROR] Timed out waiting for remote LoadLibraryW\n";
        return 1;
    }

    HMODULE loaded = find_remote_module(pid, dll_name);
    if (!loaded) {
        std::cerr << "[ERROR] Remote LoadLibraryW returned but module is not present in PID " << pid << "\n";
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

    std::string resp;
    if (send_ipc(pipe_name, R"({"jsonrpc":"2.0","id":1,"method":"unload","params":{}})", resp, 1500, nullptr, pid) &&
        resp.find("\"unloading\":true") != std::string::npos) {
        for (int i = 0; i < 100; ++i) {
            Sleep(50);
            if (!find_remote_module(pid, dll_name)) {
                std::cout << "[OK] Cleanly unloaded " << wide_to_utf8(dll_name) << " via IPC from PID " << pid << "\n";
                return 0;
            }
        }
    }

    std::cerr << "[ERROR] Controlled unload refused or still pending; no forced unload attempted\n";
    return 7;
}

fc::conflict::ResolutionResult resolve_mods_prelaunch(
    const std::wstring& runtime_dll_path,
    const std::wstring& mods_dir_override,
    const std::wstring& shared_assets_override,
    const std::string&  host_build,
    const std::string&  host_profile,
    const std::string&  runtime_profile,
    bool force_launch) {
    std::error_code ec;
    std::filesystem::path rt = std::filesystem::weakly_canonical(std::filesystem::path(runtime_dll_path), ec);
    if (ec) rt = std::filesystem::path(runtime_dll_path);
    const std::filesystem::path rt_dir = rt.parent_path();
    std::filesystem::path mods_dir;
    if (!mods_dir_override.empty()) {
        mods_dir = std::filesystem::path(mods_dir_override);
    } else {
        mods_dir = rt_dir / L"mods";
        if (!std::filesystem::exists(mods_dir, ec)) {
            mods_dir = rt_dir / L".." / L"mods";
        }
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

    fc::conflict::SolveOptions opts{};
    opts.force_launch = force_launch;
    opts.host_build = host_build.empty() ? fc::conflict::kDefaultHostBuild : host_build;
    opts.host_profile = host_profile.empty() ? fc::conflict::kDefaultHostProfile : host_profile;
    opts.runtime_profile = runtime_profile.empty() ? fc::conflict::kDefaultRuntimeProfile : runtime_profile;
    std::filesystem::path assets_root;
    if (!shared_assets_override.empty()) {
        assets_root = std::filesystem::path(shared_assets_override);
    } else {
        std::string err;
        fc::assets::default_shared_assets_root(assets_root, err);
    }
    opts.check_external_assets = !assets_root.empty();
    opts.shared_assets_root = assets_root;
    return fc::conflict::solve_mod_graph(manifests, opts);
}

#pragma pack(push, 1)
struct ReparseMountPointBuffer {
    ULONG  ReparseTag;
    USHORT ReparseDataLength;
    USHORT Reserved;
    USHORT SubstituteNameOffset;
    USHORT SubstituteNameLength;
    USHORT PrintNameOffset;
    USHORT PrintNameLength;
    WCHAR  PathBuffer[1];
};
#pragma pack(pop)

bool create_asset_junction(
    const std::filesystem::path& link_path,
    const std::filesystem::path& target_dir,
    std::string& out_err) {
    std::error_code ec;
    if (!std::filesystem::exists(target_dir, ec) || !std::filesystem::is_directory(target_dir, ec)) {
        out_err = "Game assets subdirectory missing: " + wide_to_utf8(target_dir.wstring());
        return false;
    }

    std::filesystem::path canon_target = std::filesystem::weakly_canonical(target_dir, ec);
    if (ec) canon_target = target_dir;
    std::wstring target_w = canon_target.wstring();
    while (target_w.size() > 3 && (target_w.back() == L'\\' || target_w.back() == L'/')) {
        target_w.pop_back();
    }
    const std::wstring nt_subst = L"\\??\\" + target_w;

    const DWORD attrs = GetFileAttributesW(link_path.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES) {
        if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) == 0) {
            out_err = "Refusing to overwrite non-junction directory at " + wide_to_utf8(link_path.wstring());
            return false;
        }
        out_err = "Workspace already contains a mount";
        return false;
    }

    if (!CreateDirectoryW(link_path.c_str(), nullptr)) {
        out_err = "CreateDirectoryW failed for junction " + wide_to_utf8(link_path.wstring()) +
                  " (err=" + std::to_string(GetLastError()) + ")";
        return false;
    }

    HANDLE hDir = CreateFileW(link_path.c_str(), GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING,
                              FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (hDir == INVALID_HANDLE_VALUE) {
        RemoveDirectoryW(link_path.c_str());
        out_err = "Failed to open directory handle for junction " + wide_to_utf8(link_path.wstring()) +
                  " (err=" + std::to_string(GetLastError()) + ")";
        return false;
    }

    const USHORT subst_bytes = static_cast<USHORT>(nt_subst.size() * sizeof(wchar_t));
    const USHORT print_bytes = static_cast<USHORT>(target_w.size() * sizeof(wchar_t));
    const size_t data_bytes = 8u + subst_bytes + sizeof(wchar_t) + print_bytes + sizeof(wchar_t);
    const size_t total_bytes = 8u + data_bytes;

    std::vector<uint8_t> buf(total_bytes, 0);
    auto* rp = reinterpret_cast<ReparseMountPointBuffer*>(buf.data());
    rp->ReparseTag = IO_REPARSE_TAG_MOUNT_POINT;
    rp->ReparseDataLength = static_cast<USHORT>(data_bytes);
    rp->Reserved = 0;
    rp->SubstituteNameOffset = 0;
    rp->SubstituteNameLength = subst_bytes;
    rp->PrintNameOffset = static_cast<USHORT>(subst_bytes + sizeof(wchar_t));
    rp->PrintNameLength = print_bytes;
    std::memcpy(rp->PathBuffer, nt_subst.data(), subst_bytes);
    std::memcpy(reinterpret_cast<uint8_t*>(rp->PathBuffer) + rp->PrintNameOffset, target_w.data(), print_bytes);

    DWORD bytes_out = 0;
    const BOOL ok = DeviceIoControl(hDir, FSCTL_SET_REPARSE_POINT, buf.data(),
                                    static_cast<DWORD>(total_bytes), nullptr, 0, &bytes_out, nullptr);
    const DWORD err = ok ? 0 : GetLastError();
    CloseHandle(hDir);
    if (!ok) {
        RemoveDirectoryW(link_path.c_str());
        out_err = "FSCTL_SET_REPARSE_POINT failed for " + wide_to_utf8(link_path.wstring()) +
                  " (err=" + std::to_string(err) + ")";
        return false;
    }
    return true;
}

struct WorkspaceLease {
    HANDLE handle = INVALID_HANDLE_VALUE;
    WorkspaceLease() = default;
    WorkspaceLease(const WorkspaceLease&) = delete;
    WorkspaceLease& operator=(const WorkspaceLease&) = delete;
    ~WorkspaceLease() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }

    bool open(const std::filesystem::path& path, bool exclusive) {
        if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
        handle = CreateFileW(path.c_str(), GENERIC_READ, exclusive ? 0 : FILE_SHARE_READ,
                             nullptr, OPEN_ALWAYS, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        BY_HANDLE_FILE_INFORMATION info{};
        if (handle != INVALID_HANDLE_VALUE && GetFileInformationByHandle(handle, &info) &&
            !(info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) &&
            info.nNumberOfLinks == 1) return true;
        const DWORD err = handle == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_INVALID_DATA;
        std::cerr << "[ERROR] [Stage=PreLaunch] "
                  << (err == ERROR_SHARING_VIOLATION ? "Workspace in use; close all instances before repair or changing game directory"
                                                     : "Cannot acquire workspace lease")
                  << " (err=" << err << ")\n";
        return false;
    }
};

std::wstring build_child_env_block(const std::vector<std::pair<std::wstring, std::wstring>>& overrides) {
    std::vector<std::wstring> entries;
    LPWCH raw = GetEnvironmentStringsW();
    if (raw) {
        const wchar_t* p = raw;
        while (*p) {
            std::wstring kv(p);
            p += kv.size() + 1;
            const size_t eq = kv.find(L'=');
            if (eq == std::wstring::npos || eq == 0) {
                entries.push_back(kv);
                continue;
            }
            const std::wstring key = kv.substr(0, eq);
            bool replaced = false;
            for (const auto& ov : overrides) {
                if (iequals_w(key, ov.first)) {
                    replaced = true;
                    break;
                }
            }
            if (!replaced) entries.push_back(kv);
        }
        FreeEnvironmentStringsW(raw);
    }
    for (const auto& ov : overrides) {
        entries.push_back(ov.first + L"=" + ov.second);
    }
    std::wstring block;
    for (const auto& e : entries) {
        block += e;
        block.push_back(L'\0');
    }
    block.push_back(L'\0');
    return block;
}

void append_offline_origin_env_defaults(std::vector<std::pair<std::wstring, std::wstring>>& env_ov) {
    auto add_default = [&](const wchar_t* key, const wchar_t* val) {
        for (const auto& kv : env_ov) {
            if (iequals_w(kv.first, key)) return;
        }
        wchar_t existing[8]{};
        if (GetEnvironmentVariableW(key, existing, 8) == 0 && GetLastError() == ERROR_ENVVAR_NOT_FOUND) {
            env_ov.emplace_back(key, val);
        }
    };
    add_default(L"EAFreeTrialGame", L"false");
    add_default(L"EAAuthCode", L"NeedsAFreshAuthCode");
    add_default(L"EALaunchOfflineMode", L"false");
    add_default(L"EALaunchEnv", L"production");
    add_default(L"EAEntitlementSource", L"EA");
    add_default(L"EAUseIGOAPI", L"0");
    add_default(L"EALicenseToken", L"Origin.OFR.50.0000721");
    add_default(L"EALaunchCode", L"unavailable");
    add_default(L"EARtPLaunchCode", L"0123456789ABCDEF");
    add_default(L"EALsxPort", L"3216");
    add_default(L"EAEgsProxyIpcPort", L"1705");
    add_default(L"EASteamProxyIpcPort", L"1704");
    add_default(L"EASecureLaunchTokenTemp", L"1001006949032");
    add_default(L"EAExternalSource", L"EA");
    add_default(L"ContentId", L"1026023");
    add_default(L"EAConnectionId", L"1026023");
    add_default(L"OPENSSL_ia32cap", L"~0x200000200000000");
    add_default(L"EALaunchOwner", L"EA");
    add_default(L"OriginSessionKey", L"71020304-0506-4708-890a-0b0c0d0e0f10");
}

bool wait_for_ipc_ready(const std::wstring& pipe_name, HANDLE process, DWORD max_wait_ms) {
    const ULONGLONG deadline = GetTickCount64() + max_wait_ms;
    std::string resp;
    while (GetTickCount64() < deadline) {
        if (send_ipc(pipe_name, R"({"jsonrpc":"2.0","id":1,"method":"ping","params":{}})", resp, 150)) {
            return true;
        }
        if (WaitForSingleObject(process, 50) != WAIT_TIMEOUT) break;
    }
    return false;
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

    // Only minimal offline-backend flags (prevents hanging on EA Blaze/Sparta presence).
    // Gameplay/room rules and player caps belong strictly to mods, NOT launcher defaults.
    add_if_missing(L"-Online.ClientIsPresenceEnabled", L"-Online.ClientIsPresenceEnabled false");
    add_if_missing(L"-Online.ServerIsPresenceEnabled", L"-Online.ServerIsPresenceEnabled false");
    add_if_missing(L"-Online.Backend", L"-Online.Backend Backend_Lan");
    return out;
}

struct LaunchOptions {
    std::wstring datapack_dir;
    std::string profile = "standard";
    bool json = false;
    bool check_only = false;
    std::wstring game_assets_dir;
    std::wstring extra_args;
    std::wstring dll_path;
    std::wstring instance_id;
    std::wstring pipe_name;
    std::wstring player_name;
    std::wstring persona_id;
    std::wstring user_id;
    std::wstring language;
    std::wstring mods_dir_override;
    std::wstring shared_assets_dir_override;
    DWORD        stage0_timeout_ms = 15000;
    DWORD        observe_ms = 0;
    bool         force_launch = false;
    bool         dev_mode = false;
};

int cmd_launch(const LaunchOptions& opt) {
    std::error_code ec;
    fc::datapack::Snapshot pack;
    std::string reason;
    const auto bin = std::filesystem::path(default_runtime_dll_path()).parent_path();
    if (!fc::datapack::verify(bin, opt.datapack_dir, opt.game_assets_dir, opt.dev_mode, pack, reason)) {
        if (opt.json) std::cout << "{\"ok\":false,\"stage\":\"PreLaunch\",\"error\":" << fc::json::quote(reason) << "}\n";
        else std::cerr << "[ERROR] [Stage=PreLaunch] " << reason << "\n";
        return 4;
    }
    if (opt.check_only) {
        const auto plan = resolve_mods_prelaunch(
            opt.dll_path, opt.mods_dir_override, opt.shared_assets_dir_override,
            pack.build, pack.profile, opt.profile, opt.force_launch);
        if (plan.has_fatal_errors()) {
            if (opt.json) {
                std::cout << "{\"ok\":false,\"stage\":\"PreLaunch\",\"error\":\"mod_fatal\",\"diagnostics\":"
                          << fc::conflict::format_diagnostics_json(plan, "preflight") << "}\n";
            } else {
                for (const auto& d : plan.diagnostics) {
                    if (d.severity == fc::conflict::Severity::Fatal) {
                        std::cerr << "[ERROR] Fatal mod error (" << d.kind << "): " << d.message << "\n";
                    }
                }
            }
            return 2;
        }
        if (plan.has_semantic_conflicts() && !opt.force_launch) {
            if (opt.json) {
                std::cout << "{\"ok\":false,\"stage\":\"PreLaunch\",\"error\":\"mod_conflict\",\"diagnostics\":"
                          << fc::conflict::format_diagnostics_json(plan, "preflight") << "}\n";
            } else {
                for (const auto& d : plan.diagnostics) {
                    if (d.severity == fc::conflict::Severity::Conflict) {
                        std::cerr << "[ERROR] Mod exclusive conflict (" << d.kind << "): " << d.message << "\n";
                    }
                }
            }
            return 3;
        }
        if (opt.json) std::cout << "{\"ok\":true,\"stage\":\"PreLaunch\",\"host_profile\":" << fc::json::quote(pack.profile)
            << ",\"target_game_build\":" << fc::json::quote(pack.build) << ",\"version\":" << fc::json::quote(pack.version)
            << ",\"profile\":" << fc::json::quote(opt.profile)
            << ",\"mods_active\":" << plan.load_order.size() << "}\n";
        else std::cout << "[OK] Verified " << pack.profile << " build=" << pack.build
                       << " profile=" << opt.profile << " active_mods=" << plan.load_order.size() << "\n";
        return 0;
    }
    std::filesystem::path dll_p = std::filesystem::weakly_canonical(std::filesystem::path(opt.dll_path), ec);
    if (ec) dll_p = std::filesystem::path(opt.dll_path);
    if (!std::filesystem::exists(dll_p, ec)) {
        std::cerr << "[ERROR] Runtime DLL not found: " << wide_to_utf8(opt.dll_path) << "\n";
        return 1;
    }

    // Pre-launch deterministic conflict & dependency verification (SSOT with WPF and fc_runtime)
    const auto plan = resolve_mods_prelaunch(
        dll_p.wstring(), opt.mods_dir_override, opt.shared_assets_dir_override,
        pack.build, pack.profile, opt.profile, opt.force_launch);
    if (plan.has_fatal_errors()) {
        for (const auto& d : plan.diagnostics) {
            if (d.severity == fc::conflict::Severity::Fatal) {
                std::cerr << "[ERROR] Fatal mod dependency/order error (" << d.kind << "): " << d.message << "\n";
            }
        }
        return 2;
    }
    if (plan.has_semantic_conflicts() && !opt.force_launch) {
        for (const auto& d : plan.diagnostics) {
            if (d.severity == fc::conflict::Severity::Conflict) {
                std::cerr << "[ERROR] Mod exclusive conflict (" << d.kind << " on " << d.resource << "): " << d.message << "\n";
            }
        }
        std::cerr << "[ERROR] Launch blocked due to unwaived semantic conflicts. Pass --force-launch to override.\n";
        return 3;
    }
    if (plan.has_semantic_conflicts() && opt.force_launch) {
        std::cout << "[WARN] Force-launching despite unwaived semantic mod conflicts (--force-launch).\n";
    }

    // Instance-unique identity, Stage 0 sync event, and IPC pipe isolation.
    // When neither --instance-id nor --pipe is given, use \\.\pipe\FrostCompose if free,
    // or auto-isolate to \\.\pipe\FrostCompose_<inst_id> when another instance already owns it.
    const std::wstring inst_id = opt.instance_id.empty()
        ? (L"fc_" + std::to_wstring(GetCurrentProcessId()) + L"_" + std::to_wstring(GetTickCount64()))
        : opt.instance_id;
    const auto assets = std::filesystem::absolute(opt.game_assets_dir, ec);
    if (ec) return 4;
    // Stable per-generation runtime workspace keeps the executable path constant across launches
    // (avoiding repeated Windows Defender Firewall prompts and 61 MB per-launch copies) while
    // keeping datapacks-v3[-dev]/<generation>/ strictly immutable (zero junctions or writes).
    const auto runtime_root = pack.state / "runtime";
    std::filesystem::create_directory(runtime_root, ec);
    if (ec || (GetFileAttributesW(runtime_root.c_str()) & FILE_ATTRIBUTE_REPARSE_POINT)) return 4;
    const auto runs = pack.state / "runs";
    std::filesystem::create_directory(runs, ec);
    if (ec || (GetFileAttributesW(runs.c_str()) & FILE_ATTRIBUTE_REPARSE_POINT)) return 4;

    const auto work_dir = runtime_root / pack.generation;
    const std::wstring prep_mutex_name = L"Local\\FC_WorkspacePrep_" + utf8_to_wide(pack.generation);
    HANDLE prep_mtx = CreateMutexW(nullptr, FALSE, prep_mutex_name.c_str());
    if (!prep_mtx) return 4;
    struct MutexGuard {
        HANDLE h;
        bool locked;
        ~MutexGuard() {
            if (locked) ReleaseMutex(h);
            CloseHandle(h);
        }
    } prep_guard{prep_mtx, false};
    const DWORD mtx_wr = WaitForSingleObject(prep_mtx, 15000);
    if (mtx_wr != WAIT_OBJECT_0 && mtx_wr != WAIT_ABANDONED) {
        std::cerr << "[ERROR] [Stage=PreLaunch] Timed out waiting for workspace preparation lock\n";
        return 4;
    }
    prep_guard.locked = true;

    const auto run_id = std::to_wstring(GetCurrentProcessId()) + L"_" + std::to_wstring(GetTickCount64());
    const auto lease_path = runs / (pack.generation + ".lease");
    WorkspaceLease lease;
    if (!lease.open(lease_path, false)) return 4;
    std::string ws_check_err;
    if (!fc::datapack::verify_workspace(pack, work_dir, assets, ws_check_err)) {
        if (!lease.open(lease_path, true)) return 4;
        const DWORD wd_attrs = GetFileAttributesW(work_dir.c_str());
        if (wd_attrs != INVALID_FILE_ATTRIBUTES && (wd_attrs & FILE_ATTRIBUTE_REPARSE_POINT)) {
            std::cerr << "[ERROR] [Stage=PreLaunch] Runtime workspace path is a reparse point\n";
            return 4;
        }
        std::filesystem::create_directory(work_dir, ec);
        if (ec) {
            std::cerr << "[ERROR] [Stage=PreLaunch] Failed to create runtime workspace: " << ec.message() << "\n";
            return 4;
        }
        // Safely remove stale asset junctions only (never recurse into reparse points).
        for (auto name : {L"Core", L"Data", L"Patch"}) {
            const auto mp = work_dir / name;
            const DWORD a = GetFileAttributesW(mp.c_str());
            if (a != INVALID_FILE_ATTRIBUTES) {
                if ((a & FILE_ATTRIBUTE_REPARSE_POINT) == 0) {
                    std::cerr << "[ERROR] [Stage=PreLaunch] Non-junction directory occupies asset mount point\n";
                    return 4;
                }
                if (!RemoveDirectoryW(mp.c_str())) {
                    std::cerr << "[ERROR] [Stage=PreLaunch] Cannot detach stale asset mount\n";
                    return 4;
                }
            }
        }
        // Only unlink entries in FC's cache. Never overwrite a hard link or descend into a redirected parent.
        std::vector<std::filesystem::path> dirs{work_dir};
        for (size_t i = 0; i < dirs.size(); ++i) {
            std::filesystem::directory_iterator it(dirs[i], ec), end;
            for (; !ec && it != end; it.increment(ec)) {
                const auto& p = it->path();
                const DWORD a = GetFileAttributesW(p.c_str());
                if (a == INVALID_FILE_ATTRIBUTES || (a & FILE_ATTRIBUTE_REPARSE_POINT)) {
                    std::cerr << "[ERROR] [Stage=PreLaunch] Unsafe workspace entry; refusing repair\n";
                    return 4;
                }
                if (a & FILE_ATTRIBUTE_DIRECTORY) dirs.push_back(p);
                else if (!DeleteFileW(p.c_str())) {
                    std::cerr << "[ERROR] [Stage=PreLaunch] Cannot clear stale workspace file\n";
                    return 4;
                }
            }
            if (ec) {
                std::cerr << "[ERROR] [Stage=PreLaunch] Cannot inspect workspace: " << ec.message() << "\n";
                return 4;
            }
        }
        while (dirs.size() > 1) {
            if (!RemoveDirectoryW(dirs.back().c_str())) {
                std::cerr << "[ERROR] [Stage=PreLaunch] Cannot clear stale workspace directory\n";
                return 4;
            }
            dirs.pop_back();
        }
        // Stage declared payload files from the immutable installed generation.
        for (const auto& relative : pack.files) {
            const auto src = pack.executable.parent_path() / relative;
            const auto dest = work_dir / relative;
            std::filesystem::create_directories(dest.parent_path(), ec);
            if (ec) {
                std::cerr << "[ERROR] [Stage=PreLaunch] Failed to create workspace subdirectory: " << ec.message() << "\n";
                return 4;
            }
            if (!std::filesystem::copy_file(src, dest, ec)) {
                std::cerr << "[ERROR] [Stage=PreLaunch] Failed to stage workspace payload: " << ec.message() << "\n";
                return 4;
            }
        }
        for (auto name : {L"Core", L"Data", L"Patch"}) {
            if (!create_asset_junction(work_dir / name, assets / name, reason)) {
                std::cerr << "[ERROR] [Stage=PreLaunch] " << reason << "\n";
                return 4;
            }
        }
        if (!lease.open(lease_path, false)) return 4;
        if (!fc::datapack::verify_workspace(pack, work_dir, assets, reason)) {
            std::cerr << "[ERROR] [Stage=PreLaunch] Workspace integrity check failed: " << reason << "\n";
            return 4;
        }
    }
    ReleaseMutex(prep_mtx);
    prep_guard.locked = false;

    const auto exe_p = work_dir / pack.executable.filename();
    std::wstring pipe_name;
    if (!opt.pipe_name.empty()) {
        pipe_name = opt.pipe_name;
    } else if (!opt.instance_id.empty()) {
        pipe_name = std::wstring(kDefaultPipe) + L"_" + inst_id;
    } else {
        const BOOL default_busy = WaitNamedPipeW(kDefaultPipe, 1);
        const DWORD pipe_err = GetLastError();
        if (default_busy || pipe_err == ERROR_SEM_TIMEOUT || pipe_err == ERROR_ACCESS_DENIED) {
            pipe_name = std::wstring(kDefaultPipe) + L"_" + inst_id;
        } else {
            pipe_name = kDefaultPipe;
        }
    }
    const std::wstring ready_event_name =
        L"Local\\FC_Stage0Ready_" + inst_id + L"_" +
        std::to_wstring(GetCurrentProcessId()) + L"_" +
        std::to_wstring(GetTickCount64());

    HANDLE ready_ev = CreateEventW(nullptr, TRUE, FALSE, ready_event_name.c_str());
    if (!ready_ev) {
        std::cerr << "[ERROR] [instance=" << wide_to_utf8(inst_id)
                  << "][stage=Stage0] CreateEventW failed (err=" << GetLastError() << ")\n";
        return 1;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(ready_ev);
        std::cerr << "[ERROR] [instance=" << wide_to_utf8(inst_id)
                  << "][stage=Stage0] Stage0Ready event collision (" << wide_to_utf8(ready_event_name) << ")\n";
        return 1;
    }

    std::vector<std::pair<std::wstring, std::wstring>> env_ov = {
        {L"FC_INSTANCE_ID", inst_id},
        {L"FC_STAGE0_READY_EVENT", ready_event_name},
        {L"FC_IPC_PIPE", pipe_name},
        {L"FC_FORCE_LAUNCH", opt.force_launch ? L"1" : L"0"},
    };
    env_ov.emplace_back(L"FC_OFFLINE_MODE", L"1");
    env_ov.emplace_back(L"FC_DATAPACK_DEV", opt.dev_mode ? L"1" : L"0");
    env_ov.emplace_back(L"FC_GAME_ASSETS", assets.wstring());
    env_ov.emplace_back(L"FC_HOST_PROFILE", utf8_to_wide(pack.profile));
    env_ov.emplace_back(L"FC_HOST_BUILD", utf8_to_wide(pack.build));
    env_ov.emplace_back(L"FC_DATAPACK_VERSION", utf8_to_wide(pack.version));
    env_ov.emplace_back(L"FC_RUNTIME_PROFILE", utf8_to_wide(opt.profile));
    append_offline_origin_env_defaults(env_ov);
    if (!opt.player_name.empty())        env_ov.emplace_back(L"FC_LSX_PLAYER_NAME", opt.player_name);
    std::wstring persona = opt.persona_id;
    {
        // Resolve once before process creation so LSX and every child consumer see the same identity.
        if (persona.empty()) {
            if (const auto* inherited = _wgetenv(L"FC_LSX_PERSONA_ID")) persona = inherited;
        }
        if (persona.empty() || persona.find_first_not_of(L'0') == std::wstring::npos) {
            ULONG nonce = 0;
            if (BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&nonce), sizeof(nonce),
                                BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) {
                CloseHandle(ready_ev);
                std::cerr << "[ERROR] [stage=Stage0] Cannot generate offline persona_id\n";
                return 1;
            }
            persona = std::to_wstring(1201610000ULL + nonce % 890000ULL);
        }
    }
    if (!persona.empty()) env_ov.emplace_back(L"FC_LSX_PERSONA_ID", persona);
    if (!opt.user_id.empty())            env_ov.emplace_back(L"FC_LSX_USER_ID", opt.user_id);
    if (!opt.language.empty())           env_ov.emplace_back(L"FC_LSX_LANGUAGE", opt.language);
    if (!opt.mods_dir_override.empty())  env_ov.emplace_back(L"FC_MODS_DIR", opt.mods_dir_override);

    // Non-system helper DLLs belong in the verified manifest, not in a search path.
    wchar_t system_dir[MAX_PATH]{}, windows_dir[MAX_PATH]{};
    const UINT sys_len = GetSystemDirectoryW(system_dir, MAX_PATH);
    const UINT win_len = GetWindowsDirectoryW(windows_dir, MAX_PATH);
    if (!sys_len || sys_len >= MAX_PATH || !win_len || win_len >= MAX_PATH) {
        CloseHandle(ready_ev);
        std::cerr << "[ERROR] [Stage=PreLaunch] Cannot resolve Windows search path\n";
        return 4;
    }
    env_ov.emplace_back(L"PATH", std::wstring(system_dir) + L";" + windows_dir);
    const auto cwd = runs / (L"cwd_" + run_id);
    if (!CreateDirectoryW(cwd.c_str(), nullptr)) {
        CloseHandle(ready_ev);
        std::cerr << "[ERROR] [Stage=PreLaunch] Cannot create private working directory\n";
        return 4;
    }

    std::wstring env_block = build_child_env_block(env_ov);

    std::wstring cmdline = L"\"" + exe_p.wstring() + L"\"";
    if (!opt.extra_args.empty()) {
        cmdline += L" " + opt.extra_args;
    }
    {
        const std::wstring offline_args = build_offline_bf1_default_args(opt.extra_args);
        if (!offline_args.empty()) {
            cmdline += L" " + offline_args;
        }
    }
    std::vector<wchar_t> cmd_buf(cmdline.begin(), cmdline.end());
    cmd_buf.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};

    LARGE_INTEGER qpc_freq{}, qpc_start{}, qpc_ready{};
    QueryPerformanceFrequency(&qpc_freq);
    QueryPerformanceCounter(&qpc_start);

    if (!CreateProcessW(exe_p.c_str(), cmd_buf.data(), nullptr, nullptr, FALSE,
                        CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW,
                        env_block.data(), cwd.c_str(), &si, &pi)) {
        const DWORD err = GetLastError();
        RemoveDirectoryW(cwd.c_str());
        CloseHandle(ready_ev);
        std::cerr << "[ERROR] [instance=" << wide_to_utf8(inst_id)
                  << "][stage=Stage0] CreateProcessW(CREATE_SUSPENDED) failed (err=" << err << ")\n";
        return 1;
    }

    const auto trace_path = runs / (L"run_" + run_id + L".jsonl");
    std::ofstream trace(trace_path, std::ios::out | std::ios::app);
    auto record = [&](const char* stage, const char* event, std::string detail = {}) {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        const auto ms = (now.QuadPart - qpc_start.QuadPart) * 1000 / qpc_freq.QuadPart;
        std::string line = "{\"stage\":" + fc::json::quote(stage) + ",\"event\":" + fc::json::quote(event) +
            ",\"pid\":" + std::to_string(pi.dwProcessId) + ",\"instance_id\":" + fc::json::quote(wide_to_utf8(inst_id)) +
            ",\"elapsed_ms\":" + std::to_string(ms) + detail + "}";
        if (trace) trace << line << std::endl;
        return line;
    };
    record("Stage0", "created");
    auto early_exit = [&](const char* stage) {
        DWORD code = 0;
        const bool known = GetExitCodeProcess(pi.hProcess, &code) != FALSE;
        char hex[16]{};
        std::snprintf(hex, sizeof(hex), "0x%08lX", static_cast<unsigned long>(code));
        const auto line = record(stage, "exited", ",\"ok\":false,\"error\":\"host_early_exit\",\"exit_code\":" +
            (known ? std::to_string(code) : "null") + ",\"exit_hex\":" + fc::json::quote(known ? hex : "unknown"));
        if (opt.json) std::cout << line << "\n";
        else std::cerr << "[ERROR] " << line << "\n";
        CloseHandle(pi.hProcess);
        return 8;
    };
    auto fail_and_cleanup = [&](const char* reason, DWORD err_code) -> int {
        if (WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0) {
            CloseHandle(pi.hThread);
            CloseHandle(ready_ev);
            return early_exit("Stage0");
        }
        record("Stage0", "launcher_abort", ",\"reason\":" + fc::json::quote(reason) + ",\"code\":" + std::to_string(err_code));
        std::cerr << "[ERROR] [instance=" << wide_to_utf8(inst_id)
                  << "][pid=" << pi.dwProcessId
                  << "][stage=Stage0] " << reason << " (code=" << err_code << "); terminating suspended host\n";
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 3000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        CloseHandle(ready_ev);
        return 5;
    };

    // The suspended host takes its own non-inheritable share before handoff. Windows releases
    // it on exit, including crashes; no PID bookkeeping or runtime teardown is needed.
    HANDLE host_lease = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), lease.handle, pi.hProcess, &host_lease, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
        return fail_and_cleanup("Cannot retain workspace lease", GetLastError());
    }

    // Keep the main thread suspended until this instance signals Stage 0.
    const std::wstring dll_w = dll_p.wstring();
    const size_t bytes = (dll_w.size() + 1u) * sizeof(wchar_t);
    LPVOID remote_mem = VirtualAllocEx(pi.hProcess, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remote_mem) {
        return fail_and_cleanup("VirtualAllocEx failed", GetLastError());
    }
    SIZE_T written = 0;
    if (!WriteProcessMemory(pi.hProcess, remote_mem, dll_w.c_str(), bytes, &written) || written != bytes) {
        VirtualFreeEx(pi.hProcess, remote_mem, 0, MEM_RELEASE);
        return fail_and_cleanup("WriteProcessMemory failed", GetLastError());
    }
    HMODULE hKernel32 = GetModuleHandleW(L"kernel32.dll");
    FARPROC load_lib_w = hKernel32 ? GetProcAddress(hKernel32, "LoadLibraryW") : nullptr;
    if (!load_lib_w) {
        VirtualFreeEx(pi.hProcess, remote_mem, 0, MEM_RELEASE);
        return fail_and_cleanup("Resolve kernel32!LoadLibraryW failed", GetLastError());
    }
    HANDLE hInjThread = CreateRemoteThread(
        pi.hProcess, nullptr, 0,
        reinterpret_cast<LPTHREAD_START_ROUTINE>(reinterpret_cast<uintptr_t>(load_lib_w)),
        remote_mem, 0, nullptr);
    if (!hInjThread) {
        VirtualFreeEx(pi.hProcess, remote_mem, 0, MEM_RELEASE);
        return fail_and_cleanup("CreateRemoteThread(LoadLibraryW) failed", GetLastError());
    }

    // Wait strictly for THIS instance's Stage0Ready event (or early host crash) with explicit timeout
    HANDLE waits[2] = {ready_ev, pi.hProcess};
    const DWORD wr = WaitForMultipleObjects(2, waits, FALSE, opt.stage0_timeout_ms);
    QueryPerformanceCounter(&qpc_ready);

    WaitForSingleObject(hInjThread, 1000);
    CloseHandle(hInjThread);
    VirtualFreeEx(pi.hProcess, remote_mem, 0, MEM_RELEASE);

    if (wr == WAIT_TIMEOUT) {
        return fail_and_cleanup("Stage0Ready timed out before ResumeThread", opt.stage0_timeout_ms);
    }
    if (wr == WAIT_OBJECT_0 + 1) {
        DWORD exit_code = 0;
        GetExitCodeProcess(pi.hProcess, &exit_code);
        return fail_and_cleanup("Host process exited prematurely during Stage 0", exit_code);
    }
    if (wr != WAIT_OBJECT_0) {
        return fail_and_cleanup("WaitForMultipleObjects failed during Stage 0", GetLastError());
    }

    const double stage0_ms =
        static_cast<double>(qpc_ready.QuadPart - qpc_start.QuadPart) * 1000.0 /
        static_cast<double>(qpc_freq.QuadPart);

    // Stage 0 verified ready: release host main thread deterministically
    if (ResumeThread(pi.hThread) == static_cast<DWORD>(-1)) {
        return fail_and_cleanup("ResumeThread failed", GetLastError());
    }

    record("Stage0", "resumed");
    const DWORD pid = pi.dwProcessId;
    CloseHandle(pi.hThread);
    CloseHandle(ready_ev);

    // Fail closed if the instance's IPC pipe is unreachable after Stage0Ready.
    if (!wait_for_ipc_ready(pipe_name, pi.hProcess, 3000)) {
        if (WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0) return early_exit("IpcWait");
        record("IpcWait", "launcher_abort");
        std::cerr << "[ERROR] [instance=" << wide_to_utf8(inst_id)
                  << "][pid=" << pid
                  << "][stage=Stage0] IPC pipe not reachable after Stage0Ready ("
                  << wide_to_utf8(pipe_name) << "); terminating host\n";
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 3000);
        CloseHandle(pi.hProcess);
        return 6;
    }

    record("IpcReady", "ping_ok");
    const auto outcome = WaitForSingleObject(pi.hProcess, opt.observe_ms);
    if (outcome == WAIT_OBJECT_0) return early_exit("IpcReady");
    if (outcome != WAIT_TIMEOUT) {
        record("IpcReady", "observation_failed");
        CloseHandle(pi.hProcess);
        std::cerr << "[ERROR] Cannot confirm host liveness\n";
        return 6;
    }
    record("IpcReady", "handoff");
    CloseHandle(pi.hProcess);
    if (opt.json) {
        std::cout << "{\"ok\":true,\"stage\":\"Stage0\",\"pid\":" << pid
                  << ",\"instance_id\":" << fc::json::quote(wide_to_utf8(inst_id))
                  << ",\"pipe\":" << fc::json::quote(wide_to_utf8(pipe_name))
                  << ",\"host_profile\":" << fc::json::quote(pack.profile)
                  << ",\"profile\":" << fc::json::quote(opt.profile)
                  << ",\"stage0_ms\":" << stage0_ms << "}\n";
        return 0;
    }
    std::cout << "[OK] Launched PID " << pid
              << " instance=" << wide_to_utf8(inst_id)
              << " pipe=" << wide_to_utf8(pipe_name)
              << " stage0_ms=" << stage0_ms
              << " ipc=ready\n";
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

int instance_command(const std::wstring& pipe, bool stop) {
    if (!pipe.starts_with(LR"(\\.\pipe\FrostCompose)")) return 1;
    std::string raw;
    HANDLE server = nullptr;
    if (!send_ipc(pipe, R"({"jsonrpc":"2.0","id":1,"method":"status","params":{}})", raw, 5000, &server)) {
        std::cout << "{\"ok\":false,\"error\":\"ipc_unavailable\"}\n";
        return 6;
    }
    struct Guard { HANDLE process; ~Guard() { CloseHandle(process); } } guard{server};
    const DWORD pid = GetProcessId(server);
    std::string status, server_pid, server_pipe, profile;
    if (!fc::json::extract_raw_param(raw, "result", status) ||
        !fc::json::extract_raw_param(status, "pid", server_pid) || server_pid != std::to_string(pid) ||
        !fc::json::extract_string_param(status, "ipc_pipe", server_pipe) || server_pipe != wide_to_utf8(pipe) ||
        !fc::json::extract_string_param(status, "host_profile", profile) || profile.empty()) {
        std::cout << "{\"ok\":false,\"error\":\"wrong_instance\"}\n";
        return 6;
    }
    if (!stop) { std::cout << status << "\n"; return 0; }
    struct Target { DWORD pid; HWND window; } target{pid, nullptr};
    EnumWindows([](HWND window, LPARAM param) -> BOOL {
        auto& t = *reinterpret_cast<Target*>(param);
        DWORD owner = 0;
        GetWindowThreadProcessId(window, &owner);
        if (owner != t.pid || GetWindow(window, GW_OWNER)) return TRUE;
        const auto flags = GetWindowLongPtrW(window, GWL_EXSTYLE);
        if ((flags & WS_EX_TOOLWINDOW) || (!IsWindowVisible(window) && !(flags & WS_EX_APPWINDOW))) return TRUE;
        t.window = window;
        return FALSE;
    }, reinterpret_cast<LPARAM>(&target));
    DWORD owner = 0;
    if (!target.window || !GetWindowThreadProcessId(target.window, &owner) || owner != pid ||
        WaitForSingleObject(server, 0) != WAIT_TIMEOUT || !PostMessageW(target.window, WM_CLOSE, 0, 0)) {
        std::cout << "{\"ok\":false,\"error\":\"no_close_target\"}\n";
        return 7;
    }
    if (WaitForSingleObject(server, 5000) != WAIT_OBJECT_0) {
        std::cout << "{\"ok\":false,\"error\":\"stop_timeout\"}\n";
        return 7;
    }
    std::cout << "{\"ok\":true,\"pid\":" << pid << "}\n";
    return 0;
}

int cmd_asset(const std::vector<std::string>& args) {
    if (args.size() < 2) {
        std::cerr << "[ERROR] Specify asset subcommand: import | verify | list | gc\n";
        return 1;
    }
    const std::string sub = args[1];
    bool json_out = false;
    std::wstring shared_root_override;
    std::wstring mods_dir_override;
    std::wstring file_path;
    std::string asset_id;
    std::string sha256;
    std::string expected_host_build;
    uint64_t expected_size = 0;
    bool verify_all = false;
    bool force_rehash = false;
    bool dry_run = false;

    for (size_t i = 2; i < args.size(); ++i) {
        const std::string& a = args[i];
        if (a == "--json") json_out = true;
        else if (a == "--all") verify_all = true;
        else if (a == "--force-rehash") force_rehash = true;
        else if (a == "--dry-run") dry_run = true;
        else if (a == "--shared-assets-dir" && i + 1 < args.size()) shared_root_override = utf8_to_wide(args[++i]);
        else if (a == "--mods-dir" && i + 1 < args.size()) mods_dir_override = utf8_to_wide(args[++i]);
        else if (a == "--file" && i + 1 < args.size()) file_path = utf8_to_wide(args[++i]);
        else if ((a == "--asset-id" || a == "--expected-id") && i + 1 < args.size()) asset_id = args[++i];
        else if ((a == "--sha256" || a == "--expected-sha256") && i + 1 < args.size()) sha256 = args[++i];
        else if (a == "--expected-host-build" && i + 1 < args.size()) expected_host_build = args[++i];
        else if (a == "--expected-size" && i + 1 < args.size()) {
            expected_size = std::strtoull(args[++i].c_str(), nullptr, 10);
        } else {
            std::cerr << "[ERROR] Unsupported asset argument: " << a << "\n";
            return 1;
        }
    }

    std::filesystem::path shared_root;
    if (!shared_root_override.empty()) {
        shared_root = std::filesystem::path(shared_root_override);
    } else {
        std::string err;
        if (!fc::assets::default_shared_assets_root(shared_root, err)) {
            if (json_out) std::cout << "{\"ok\":false,\"error\":" << fc::json::quote(err) << "}\n";
            else std::cerr << "[ERROR] " << err << "\n";
            return 1;
        }
    }

    if (sub == "import") {
        if (file_path.empty()) {
            std::cerr << "[ERROR] asset import requires --file <path.fcasset>\n";
            return 1;
        }
        fc::assets::ImportAssetOptions iopt{};
        iopt.expected_asset_id = asset_id;
        iopt.expected_sha256 = sha256;
        iopt.expected_size = expected_size;
        iopt.expected_host_build = expected_host_build;
        const auto r = fc::assets::import_fcasset_archive(file_path, shared_root, iopt);
        if (json_out) {
            std::cout << "{\"ok\":" << (r.ok ? "true" : "false")
                      << ",\"already_installed\":" << (r.already_installed ? "true" : "false")
                      << ",\"asset_id\":" << fc::json::quote(r.manifest.asset_id)
                      << ",\"version\":" << fc::json::quote(r.manifest.version)
                      << ",\"size\":" << r.manifest.size
                      << ",\"sha256\":" << fc::json::quote(r.manifest.sha256)
                      << ",\"payload_bytes_read\":" << r.payload_bytes_read
                      << ",\"payload_path\":" << fc::json::quote(wide_to_utf8(r.payload_path.wstring()))
                      << ",\"error\":" << fc::json::quote(r.error) << "}\n";
        } else if (r.ok) {
            std::cout << "[OK] Imported asset " << r.manifest.asset_id << "@" << r.manifest.version
                      << " sha256=" << r.manifest.sha256
                      << (r.already_installed ? " (already installed)" : "") << "\n";
        } else {
            std::cerr << "[ERROR] Asset import failed: " << r.error << "\n";
        }
        return r.ok ? 0 : 1;
    }

    if (sub == "list") {
        const auto items = fc::assets::list_installed_assets(shared_root);
        if (json_out) {
            std::cout << "{\"ok\":true,\"assets\":[";
            for (size_t i = 0; i < items.size(); ++i) {
                const auto& it = items[i];
                std::cout << (i == 0 ? "" : ",")
                          << "{\"asset_id\":" << fc::json::quote(it.manifest.asset_id)
                          << ",\"version\":" << fc::json::quote(it.manifest.version)
                          << ",\"target_host_build\":" << fc::json::quote(it.manifest.target_host_build)
                          << ",\"size\":" << it.manifest.size
                          << ",\"sha256\":" << fc::json::quote(it.manifest.sha256)
                          << ",\"payload_path\":" << fc::json::quote(wide_to_utf8(it.payload_path.wstring()))
                          << ",\"trust_record_present\":" << (it.trust_record_present ? "true" : "false") << "}";
            }
            std::cout << "]}\n";
        } else {
            for (const auto& it : items) {
                std::cout << it.manifest.asset_id << " v" << it.manifest.version
                          << " size=" << it.manifest.size << " sha256=" << it.manifest.sha256 << "\n";
            }
        }
        return 0;
    }

    if (sub == "verify") {
        if (verify_all) {
            const auto items = fc::assets::list_installed_assets(shared_root);
            bool all_ok = true;
            std::ostringstream arr;
            arr << "[";
            for (size_t i = 0; i < items.size(); ++i) {
                const auto vr = fc::assets::verify_installed_asset(
                    shared_root, items[i].manifest.asset_id, items[i].manifest.sha256,
                    items[i].manifest.size, expected_host_build, force_rehash);
                const bool ok = vr.status == fc::assets::AssetVerifyStatus::Ok;
                if (!ok) all_ok = false;
                arr << (i == 0 ? "" : ",")
                    << "{\"asset_id\":" << fc::json::quote(items[i].manifest.asset_id)
                    << ",\"sha256\":" << fc::json::quote(items[i].manifest.sha256)
                    << ",\"ok\":" << (ok ? "true" : "false")
                    << ",\"reused_trust_record\":" << (vr.reused_trust_record ? "true" : "false")
                    << ",\"rehashed\":" << (vr.rehashed ? "true" : "false")
                    << ",\"tampered\":" << (vr.tampered ? "true" : "false")
                    << ",\"payload_bytes_read\":" << vr.payload_bytes_read
                    << ",\"error\":" << fc::json::quote(vr.error) << "}";
            }
            arr << "]";
            if (json_out) std::cout << "{\"ok\":" << (all_ok ? "true" : "false") << ",\"results\":" << arr.str() << "}\n";
            else std::cout << (all_ok ? "[OK]" : "[FAIL]") << " Verified " << items.size() << " installed external assets\n";
            return all_ok ? 0 : 1;
        }
        if (asset_id.empty() || sha256.empty()) {
            std::cerr << "[ERROR] asset verify requires --all or (--asset-id <id> --sha256 <hex>)\n";
            return 1;
        }
        const auto vr = fc::assets::verify_installed_asset(
            shared_root, asset_id, sha256, expected_size, expected_host_build, force_rehash);
        const bool ok = vr.status == fc::assets::AssetVerifyStatus::Ok;
        if (json_out) {
            std::cout << "{\"ok\":" << (ok ? "true" : "false")
                      << ",\"reused_trust_record\":" << (vr.reused_trust_record ? "true" : "false")
                      << ",\"rehashed\":" << (vr.rehashed ? "true" : "false")
                      << ",\"tampered\":" << (vr.tampered ? "true" : "false")
                      << ",\"payload_bytes_read\":" << vr.payload_bytes_read
                      << ",\"payload_path\":" << fc::json::quote(wide_to_utf8(vr.payload_path.wstring()))
                      << ",\"error\":" << fc::json::quote(vr.error) << "}\n";
        } else if (ok) {
            std::cout << "[OK] Verified " << asset_id << " (reused_trust=" << (vr.reused_trust_record ? "true" : "false")
                      << ", bytes_read=" << vr.payload_bytes_read << ")\n";
        } else {
            std::cerr << "[ERROR] Verify failed: " << vr.error << "\n";
        }
        return ok ? 0 : 1;
    }

    if (sub == "gc") {
        std::set<std::pair<std::string, std::string>> refs;
        std::error_code ec;
        std::filesystem::path mods_dir;
        if (!mods_dir_override.empty()) {
            mods_dir = std::filesystem::path(mods_dir_override);
        } else {
            const auto rt_dir = std::filesystem::path(default_runtime_dll_path()).parent_path();
            mods_dir = rt_dir / L"mods";
            if (!std::filesystem::exists(mods_dir, ec)) mods_dir = rt_dir / L".." / L"mods";
        }
        if (std::filesystem::exists(mods_dir, ec) && std::filesystem::is_directory(mods_dir, ec)) {
            for (const auto& ent : std::filesystem::directory_iterator(mods_dir, ec)) {
                if (!ent.is_directory(ec)) continue;
                std::ifstream ifs(ent.path() / L"mod.json", std::ios::binary);
                if (!ifs.is_open()) continue;
                std::ostringstream ss;
                ss << ifs.rdbuf();
                fc::conflict::ModManifest m{};
                if (!fc::conflict::parse_mod_manifest_json(ss.str(), m)) continue;
                for (const auto& ea : m.external_assets) {
                    refs.insert({fc::conflict::to_lower_ascii(ea.asset_id), fc::conflict::to_lower_ascii(ea.sha256)});
                }
            }
        }
        const auto gr = fc::assets::gc_unreferenced_assets(shared_root, refs, dry_run);
        if (json_out) {
            std::cout << "{\"ok\":" << (gr.ok ? "true" : "false")
                      << ",\"dry_run\":" << (dry_run ? "true" : "false")
                      << ",\"removed_versions\":" << gr.removed_versions
                      << ",\"removed_staging_dirs\":" << gr.removed_staging_dirs
                      << ",\"reclaimed_bytes\":" << gr.reclaimed_bytes
                      << ",\"error\":" << fc::json::quote(gr.error) << "}\n";
        } else if (gr.ok) {
            std::cout << "[OK] Asset GC removed " << gr.removed_versions << " versions, "
                      << gr.removed_staging_dirs << " staging dirs (" << gr.reclaimed_bytes << " bytes)\n";
        } else {
            std::cerr << "[ERROR] Asset GC failed: " << gr.error << "\n";
        }
        return gr.ok ? 0 : 1;
    }

    std::cerr << "[ERROR] Unknown asset subcommand: " << sub << "\n";
    return 1;
}

void print_usage() {
    std::cout << "Frost Compose Launcher\n"
              << "Usage:\n"
              << "  fc_launcher attach (--pid <pid> | --process <name.exe>) [--dll <path>]\n"
              << "  fc_launcher launch --datapack-dir <dir> --game-assets-dir <path> [--profile standard] [--args <args>] [--dll <path>]\n"
              << "                     [--instance-id <id>] [--pipe <name>] [--stage0-timeout-ms <ms>] [--observe-ms <0..60000>] [--json]\n"
              << "                     [--player-name <name>] [--persona-id <u64>] [--user-id <u64>]\n"
              << "                     [--language <locale>] [--mods-dir <path>] [--shared-assets-dir <path>]\n"
              << "                     [--force-launch] [--dev-mode]\n"
              << "  fc_launcher preflight --datapack-dir <dir> --game-assets-dir <path> [--profile standard|server]\n"
              << "                        [--mods-dir <path>] [--shared-assets-dir <path>] [--force-launch] [--json] [--dev-mode]\n"
              << "  fc_launcher asset import --file <path.fcasset> [--shared-assets-dir <path>] [--expected-id <id>] [--expected-sha256 <hex>] [--json]\n"
              << "  fc_launcher asset verify (--asset-id <id> --sha256 <hex> | --all) [--shared-assets-dir <path>] [--force-rehash] [--json]\n"
              << "  fc_launcher asset list [--shared-assets-dir <path>] [--json]\n"
              << "  fc_launcher asset gc [--mods-dir <path>] [--shared-assets-dir <path>] [--dry-run] [--json]\n"
              << "  fc_launcher status|stop --pipe <instance-pipe>\n"
              << "  fc_launcher eject  (--pid <pid> | --process <name.exe>) [--dll-name <fc_runtime.dll>] [--pipe <name>]\n"
              << "  fc_launcher ipc <method> [--params <json>] [--pipe <name>]\n"
              << "  fc_launcher fingerprint <file_path>\n";
}

} // namespace

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;
    int wargc = 0;
    LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
    if (!wargv || wargc < 2) {
        if (wargv) LocalFree(wargv);
        print_usage();
        return 1;
    }

    bool global_dev_mode = false;
    std::vector<std::string> args_vec;
    args_vec.reserve(static_cast<size_t>(wargc));
    for (int i = 1; i < wargc; ++i) {
        std::string tok = wide_to_utf8(wargv[i]);
        if (tok == "--dev-mode" && args_vec.empty()) {
            global_dev_mode = true;
            continue;
        }
        args_vec.push_back(std::move(tok));
    }
    LocalFree(wargv);
    if (args_vec.empty()) {
        print_usage();
        return 1;
    }

    const std::string cmd = args_vec[0];
    auto arg_count = [&]() -> int { return static_cast<int>(args_vec.size()); };
    if (cmd == "status" || cmd == "stop") {
        if (arg_count() != 3 || args_vec[1] != "--pipe") return 1;
        return instance_command(utf8_to_wide(args_vec[2]), cmd == "stop");
    }
    if (cmd == "attach") {
        DWORD pid = 0;
        std::wstring proc_name;
        std::wstring dll_path = default_runtime_dll_path();

        for (int i = 1; i < arg_count(); ++i) {
            const std::string& a = args_vec[static_cast<size_t>(i)];
            if (a == "--pid" && i + 1 < arg_count()) {
                pid = static_cast<DWORD>(std::stoul(args_vec[static_cast<size_t>(++i)]));
            } else if (a == "--process" && i + 1 < arg_count()) {
                proc_name = utf8_to_wide(args_vec[static_cast<size_t>(++i)]);
            } else if (a == "--dll" && i + 1 < arg_count()) {
                dll_path = utf8_to_wide(args_vec[static_cast<size_t>(++i)]);
            }
        }
        if (pid == 0 && !proc_name.empty()) {
            pid = find_process_by_name(proc_name);
            if (pid == 0) {
                std::cerr << "[ERROR] Running process not found: " << wide_to_utf8(proc_name)
                          << " (start the game first, or use 'fc_launcher launch --datapack-dir <dir> --game-assets-dir <dir>')\n";
                return 1;
            }
        }
        if (pid == 0) {
            std::cerr << "[ERROR] Specify --pid or --process\n";
            return 1;
        }
        return cmd_attach(pid, dll_path);
    }

    if (cmd == "launch" || cmd == "preflight") {
        LaunchOptions opt{};
        opt.check_only = cmd == "preflight";
        std::unordered_set<std::string> seen;
        opt.dll_path = default_runtime_dll_path();
        opt.dev_mode = global_dev_mode;

        for (int i = 1; i < arg_count(); ++i) {
            const std::string& a = args_vec[static_cast<size_t>(i)];
            if (!seen.insert(a).second) return 1;
            if (a == "--datapack-dir" && i + 1 < arg_count()) {
                opt.datapack_dir = utf8_to_wide(args_vec[static_cast<size_t>(++i)]);
            } else if (a == "--json") {
                opt.json = true;
            } else if (a == "--profile" && i + 1 < arg_count()) {
                opt.profile = args_vec[static_cast<size_t>(++i)];
            } else if (a == "--game-assets-dir" && i + 1 < arg_count()) {
                opt.game_assets_dir = utf8_to_wide(args_vec[static_cast<size_t>(++i)]);
            } else if (a == "--args" && i + 1 < arg_count()) {
                opt.extra_args = utf8_to_wide(args_vec[static_cast<size_t>(++i)]);
            } else if (a == "--dll" && i + 1 < arg_count()) {
                opt.dll_path = utf8_to_wide(args_vec[static_cast<size_t>(++i)]);
            } else if (a == "--observe-ms" && !opt.check_only && i + 1 < arg_count()) {
                const auto& value = args_vec[static_cast<size_t>(++i)];
                if (value.empty() || value.size() > 5 || value.find_first_not_of("0123456789") != std::string::npos) return 1;
                opt.observe_ms = static_cast<DWORD>(std::stoul(value));
                if (opt.observe_ms > 60000) return 1;
            } else if (a == "--stage0-timeout-ms" && i + 1 < arg_count()) {
                const auto& value = args_vec[static_cast<size_t>(++i)];
                if (value.empty() || value.size() > 6 || value.find_first_not_of("0123456789") != std::string::npos) return 1;
                opt.stage0_timeout_ms = static_cast<DWORD>(std::stoul(value));
                if (!opt.stage0_timeout_ms || opt.stage0_timeout_ms > 120000) return 1;
            } else if (a == "--instance-id" && i + 1 < arg_count()) {
                opt.instance_id = utf8_to_wide(args_vec[static_cast<size_t>(++i)]);
            } else if (a == "--pipe" && i + 1 < arg_count()) {
                opt.pipe_name = utf8_to_wide(args_vec[static_cast<size_t>(++i)]);
            } else if (a == "--player-name" && i + 1 < arg_count()) {
                opt.player_name = utf8_to_wide(args_vec[static_cast<size_t>(++i)]);
            } else if (a == "--persona-id" && i + 1 < arg_count()) {
                opt.persona_id = utf8_to_wide(args_vec[static_cast<size_t>(++i)]);
            } else if (a == "--user-id" && i + 1 < arg_count()) {
                opt.user_id = utf8_to_wide(args_vec[static_cast<size_t>(++i)]);
            } else if (a == "--language" && i + 1 < arg_count()) {
                opt.language = utf8_to_wide(args_vec[static_cast<size_t>(++i)]);
            } else if (a == "--mods-dir" && i + 1 < arg_count()) {
                opt.mods_dir_override = utf8_to_wide(args_vec[static_cast<size_t>(++i)]);
            } else if (a == "--shared-assets-dir" && i + 1 < arg_count()) {
                opt.shared_assets_dir_override = utf8_to_wide(args_vec[static_cast<size_t>(++i)]);
            } else if (a == "--force-launch") {
                opt.force_launch = true;
            } else if (a == "--dev-mode") {
                opt.dev_mode = true;
            } else {
                std::cerr << "[ERROR] Unsupported or incomplete launch argument\n";
                return 1;
            }
        }
        const bool profile_ok = opt.check_only
            ? fc::conflict::is_valid_runtime_profile(opt.profile)
            : (opt.profile == "standard");
        if (opt.datapack_dir.empty() || opt.game_assets_dir.empty() || !profile_ok) {
            std::cerr << "[ERROR] Require --datapack-dir and --game-assets-dir; invalid or unsupported runtime profile\n";
            return 1;
        }
        return cmd_launch(opt);
    }

    if (cmd == "asset") {
        return cmd_asset(args_vec);
    }

    if (cmd == "eject") {
        DWORD pid = 0;
        std::wstring proc_name;
        std::wstring dll_name = L"fc_runtime.dll";
        std::wstring pipe_name = kDefaultPipe;

        for (int i = 1; i < arg_count(); ++i) {
            const std::string& a = args_vec[static_cast<size_t>(i)];
            if (a == "--pid" && i + 1 < arg_count()) {
                pid = static_cast<DWORD>(std::stoul(args_vec[static_cast<size_t>(++i)]));
            } else if (a == "--process" && i + 1 < arg_count()) {
                proc_name = utf8_to_wide(args_vec[static_cast<size_t>(++i)]);
            } else if (a == "--dll-name" && i + 1 < arg_count()) {
                dll_name = utf8_to_wide(args_vec[static_cast<size_t>(++i)]);
            } else if (a == "--pipe" && i + 1 < arg_count()) {
                pipe_name = utf8_to_wide(args_vec[static_cast<size_t>(++i)]);
            }
        }
        if (pid == 0 && !proc_name.empty()) {
            pid = find_process_by_name(proc_name);
            if (pid == 0) {
                std::cerr << "[ERROR] Running process not found: " << wide_to_utf8(proc_name)
                          << " (start the game first, or use 'fc_launcher launch --datapack-dir <dir> --game-assets-dir <dir>')\n";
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
        if (arg_count() < 2) {
            std::cerr << "[ERROR] Specify IPC method name (e.g. ping, status, probe_rtti, dump_typeinfo, unload)\n";
            return 1;
        }
        const std::string method = args_vec[1];
        std::string params = "{}";
        std::wstring pipe_name = kDefaultPipe;

        for (int i = 2; i < arg_count(); ++i) {
            const std::string& a = args_vec[static_cast<size_t>(i)];
            if (a == "--params" && i + 1 < arg_count()) {
                params = args_vec[static_cast<size_t>(++i)];
            } else if (a == "--pipe" && i + 1 < arg_count()) {
                pipe_name = utf8_to_wide(args_vec[static_cast<size_t>(++i)]);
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
        if (arg_count() < 2) {
            std::cerr << "[ERROR] Specify file path\n";
            return 1;
        }
        return cmd_fingerprint(utf8_to_wide(args_vec[1]));
    }

    print_usage();
    return 1;
}
