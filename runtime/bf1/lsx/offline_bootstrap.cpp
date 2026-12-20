#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include "bf1/lsx/offline_bootstrap.hpp"
#include "core/log.hpp"
#include "core/memory.hpp"
#include "core/pattern_scanner.hpp"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <string>

namespace fc::bf1::lsx {

namespace {

// Synthetic sentinel HKEY returned for virtualized SOFTWARE\...\Origin opens.
const HKEY kSyntheticOriginKey = reinterpret_cast<HKEY>(static_cast<uintptr_t>(0x50FC0001u));
constexpr wchar_t kVirtualClientPath[] = L"C:\\Windows\\System32\\sdiagnhost.exe";

std::atomic<uint16_t> g_redirect_port{0};
std::atomic<uint16_t> g_env_lsx_port{3216};
std::atomic<bool>     g_reg_virt_enabled{false};
std::atomic<int64_t>  g_first_reg_query_qpc{0};
std::atomic<int64_t>  g_first_lsx_connect_qpc{0};
wchar_t               g_instance_suffix_w[128]{};

using ConnectFn        = int(WSAAPI*)(SOCKET, const sockaddr*, int);
using RegOpenKeyExWFn  = LSTATUS(WINAPI*)(HKEY, LPCWSTR, DWORD, REGSAM, PHKEY);
using RegQueryValueWFn = LSTATUS(WINAPI*)(HKEY, LPCWSTR, LPDWORD, LPDWORD, LPBYTE, LPDWORD);
using RegCloseKeyFn    = LSTATUS(WINAPI*)(HKEY);
using CreateMutexExWFn = HANDLE(WINAPI*)(LPSECURITY_ATTRIBUTES, LPCWSTR, DWORD, DWORD);
using PlatformLaunchCheckFn = void(__fastcall*)(void*);

ConnectFn             g_orig_connect        = nullptr;
ConnectFn             g_orig_bind           = nullptr;
// Build 5161504, PE 0x6B04315C, SHA-256 9191665B7E8221E9FFD759A5474AB75F68D5E421C8AD3F7A03B574E92CEE3373.
// Return address recorded at bind() for the front-end TCP listener, with and without mods.
constexpr uintptr_t kFrontendBindReturnRva = 0x761D5B;
std::atomic<uintptr_t> g_frontend_bind_caller{0};
RegOpenKeyExWFn       g_orig_reg_open       = nullptr;
RegQueryValueWFn      g_orig_reg_query      = nullptr;
RegCloseKeyFn         g_orig_reg_close      = nullptr;
CreateMutexExWFn      g_orig_mutex_ex       = nullptr;
PlatformLaunchCheckFn g_orig_platform_check = nullptr;

void __fastcall detour_platform_launch_check(void* /*self*/) {
    // Offline launcher identity is already verified by Stage 0 datapack + process checks.
}

bool verify_platform_launch_check_body(uintptr_t fn_addr) {
    // Verify the expected distribution-platform error string reference inside the matched function.
    constexpr size_t kScanSpan = 0x274;
    uint8_t body[kScanSpan]{};
    if (!fc::mem::safe_read_bytes(fn_addr, body, sizeof(body))) return false;
    constexpr const char kExpectedPrefix[] = "Please launch the game from your distribution platform.";
    constexpr size_t kPrefixLen = sizeof(kExpectedPrefix) - 1;
    for (size_t i = 0; i + 7 <= sizeof(body); ++i) {
        if (body[i] == 0x48 && body[i + 1] == 0x8D && body[i + 2] == 0x15) {
            uintptr_t target = 0;
            if (fc::scan::resolve_rip_rel(fn_addr + i, 3, 7, target)) {
                char msg[kPrefixLen]{};
                if (fc::mem::safe_read_bytes(target, msg, sizeof(msg)) &&
                    std::memcmp(msg, kExpectedPrefix, kPrefixLen) == 0) {
                    return true;
                }
            }
        }
    }
    return false;
}

int64_t now_qpc() {
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}

std::wstring to_lower_w(const wchar_t* s) {
    if (!s) return {};
    std::wstring out(s);
    for (wchar_t& c : out) c = static_cast<wchar_t>(std::towlower(c));
    return out;
}

std::wstring get_env_w(const wchar_t* name) {
    wchar_t buf[1024]{};
    const DWORD n = GetEnvironmentVariableW(name, buf, static_cast<DWORD>(std::size(buf)));
    if (n == 0 || n >= std::size(buf)) return {};
    return std::wstring(buf, n);
}

std::string narrow_utf8(const std::wstring& ws) {
    if (ws.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), static_cast<int>(ws.size()), out.data(), n, nullptr, nullptr);
    return out;
}

bool is_origin_registry_subkey(const std::wstring& lower_subkey) {
    return lower_subkey == L"software\\wow6432node\\origin" ||
           lower_subkey == L"software\\origin" ||
           lower_subkey == L"\\software\\wow6432node\\origin" ||
           lower_subkey == L"\\software\\origin";
}

int WSAAPI bind_offline_tcp(SOCKET s, const sockaddr* name, int namelen) {
    const auto caller = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
    if (caller && caller == g_frontend_bind_caller.load(std::memory_order_acquire) && name &&
        namelen == static_cast<int>(sizeof(sockaddr_in)) && name->sa_family == AF_INET) {
        auto local = *reinterpret_cast<const sockaddr_in*>(name);
        if (!local.sin_port && (ntohl(local.sin_addr.s_addr) >> 24) != 127u) {
            int type = 0, len = sizeof(type);
            const auto saved_error = WSAGetLastError();
            const bool tcp = getsockopt(s, SOL_SOCKET, SO_TYPE, reinterpret_cast<char*>(&type), &len) == 0 && type == SOCK_STREAM;
            WSASetLastError(saved_error);
            if (tcp) {
                local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                fc::log::info("network", "Scoped offline front-end TCP endpoint to loopback");
                return g_orig_bind(s, reinterpret_cast<const sockaddr*>(&local), sizeof(local));
            }
        }
    }
    return g_orig_bind(s, name, namelen);
}

int WSAAPI detour_ws2_connect(SOCKET s, const sockaddr* name, int namelen) {
    const uint16_t target_port = g_redirect_port.load(std::memory_order_acquire);
    if (target_port != 0 && name != nullptr &&
        namelen >= static_cast<int>(sizeof(sockaddr_in)) &&
        name->sa_family == AF_INET) {
        const auto* in = reinterpret_cast<const sockaddr_in*>(name);
        if (in->sin_addr.s_addr == htonl(INADDR_LOOPBACK)) {
            const uint16_t orig_port = ntohs(in->sin_port);
            const uint16_t env_port = g_env_lsx_port.load(std::memory_order_acquire);
            if (orig_port == 3215u || orig_port == 3216u || (env_port != 0 && orig_port == env_port)) {
                int64_t expected = 0;
                g_first_lsx_connect_qpc.compare_exchange_strong(expected, now_qpc(), std::memory_order_acq_rel);
                sockaddr_in redirected = *in;
                redirected.sin_port = htons(target_port);
                return g_orig_connect(s, reinterpret_cast<const sockaddr*>(&redirected), namelen);
            }
        }
    }
    return g_orig_connect(s, name, namelen);
}

LSTATUS WINAPI detour_reg_open_key_ex_w(
    HKEY hKey, LPCWSTR lpSubKey, DWORD ulOptions, REGSAM samDesired, PHKEY phkResult) {
    if (g_reg_virt_enabled.load(std::memory_order_acquire) && lpSubKey != nullptr && phkResult != nullptr) {
        const std::wstring low = to_lower_w(lpSubKey);
        if (is_origin_registry_subkey(low)) {
            int64_t expected = 0;
            g_first_reg_query_qpc.compare_exchange_strong(expected, now_qpc(), std::memory_order_acq_rel);
            *phkResult = kSyntheticOriginKey;
            return ERROR_SUCCESS;
        }
    }
    return g_orig_reg_open(hKey, lpSubKey, ulOptions, samDesired, phkResult);
}

LSTATUS WINAPI detour_reg_query_value_ex_w(
    HKEY hKey, LPCWSTR lpValueName, LPDWORD lpReserved,
    LPDWORD lpType, LPBYTE lpData, LPDWORD lpcbData) {
    if (g_reg_virt_enabled.load(std::memory_order_acquire) && hKey == kSyntheticOriginKey) {
        int64_t expected = 0;
        g_first_reg_query_qpc.compare_exchange_strong(expected, now_qpc(), std::memory_order_acq_rel);
        const std::wstring low = to_lower_w(lpValueName);
        if (low == L"clientpath") {
            const DWORD needed = static_cast<DWORD>(sizeof(kVirtualClientPath));
            if (lpType) *lpType = REG_SZ;
            if (!lpData) {
                if (lpcbData) *lpcbData = needed;
                return ERROR_SUCCESS;
            }
            if (!lpcbData || *lpcbData < needed) {
                if (lpcbData) *lpcbData = needed;
                return ERROR_MORE_DATA;
            }
            std::memcpy(lpData, kVirtualClientPath, needed);
            *lpcbData = needed;
            return ERROR_SUCCESS;
        }
        return ERROR_FILE_NOT_FOUND;
    }
    return g_orig_reg_query(hKey, lpValueName, lpReserved, lpType, lpData, lpcbData);
}

LSTATUS WINAPI detour_reg_close_key(HKEY hKey) {
    if (hKey == kSyntheticOriginKey) {
        return ERROR_SUCCESS;
    }
    return g_orig_reg_close(hKey);
}

HANDLE WINAPI detour_create_mutex_ex_w(
    LPSECURITY_ATTRIBUTES lpMutexAttributes,
    LPCWSTR lpName,
    DWORD dwFlags,
    DWORD dwDesiredAccess) {
    if (g_reg_virt_enabled.load(std::memory_order_acquire) && lpName != nullptr && g_instance_suffix_w[0] != L'\0') {
        const std::wstring name_w(lpName);
        if (name_w.find(L"_Instance_Mutex") != std::wstring::npos) {
            const std::wstring scoped = name_w + L"_" + g_instance_suffix_w;
            return g_orig_mutex_ex(lpMutexAttributes, scoped.c_str(), dwFlags, dwDesiredAccess);
        }
    }
    return g_orig_mutex_ex(lpMutexAttributes, lpName, dwFlags, dwDesiredAccess);
}

} // namespace

OfflineBootstrap::~OfflineBootstrap() {
    // Hooks must be detached explicitly via shutdown(hook_mgr); stop server defensively.
    g_redirect_port.store(0, std::memory_order_release);
    g_reg_virt_enabled.store(false, std::memory_order_release);
    lsx_server_.stop();
}

void OfflineBootstrap::seed_origin_env_defaults() {
    auto set_if_missing = [](const wchar_t* name, const wchar_t* value) {
        wchar_t existing[8]{};
        if (GetEnvironmentVariableW(name, existing, 8) == 0 && GetLastError() == ERROR_ENVVAR_NOT_FOUND) {
            SetEnvironmentVariableW(name, value);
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

NativeLsxConfig OfflineBootstrap::load_config_from_env(std::string& out_instance_id) {
    NativeLsxConfig cfg{};
    out_instance_id = narrow_utf8(get_env_w(L"FC_INSTANCE_ID"));
    if (out_instance_id.empty()) {
        out_instance_id = "pid-" + std::to_string(GetCurrentProcessId());
    }

    const std::string pname = narrow_utf8(get_env_w(L"FC_LSX_PLAYER_NAME"));
    if (!pname.empty()) {
        cfg.player_name = pname;
    } else {
        cfg.player_name = "FC_" + std::to_string(GetCurrentProcessId());
    }

    const std::wstring pid_s = get_env_w(L"FC_LSX_PERSONA_ID");
    if (!pid_s.empty()) {
        cfg.persona_id = std::wcstoull(pid_s.c_str(), nullptr, 10);
    }

    const std::wstring uid_s = get_env_w(L"FC_LSX_USER_ID");
    if (!uid_s.empty()) {
        cfg.user_id = std::wcstoull(uid_s.c_str(), nullptr, 10);
    }

    const std::string lang = narrow_utf8(get_env_w(L"FC_LSX_LANGUAGE"));
    if (!lang.empty()) cfg.language = lang;

    const std::string cid = narrow_utf8(get_env_w(L"ContentId"));
    if (!cid.empty()) cfg.content_id = cid;
    return cfg;
}

bool OfflineBootstrap::start_stage0(
    fc::core::InlineHookManager& hook_mgr,
    const NativeLsxConfig& cfg,
    const std::string& instance_id,
    std::string& out_error,
    const fc::pe::ModuleFingerprint* host_fp) {
    if (active_.load(std::memory_order_acquire)) return true;

    instance_id_ = instance_id;
    {
        std::wstring ws;
        ws.reserve(instance_id_.size());
        for (char c : instance_id_) {
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-') {
                ws.push_back(static_cast<wchar_t>(c));
            }
        }
        if (ws.empty()) ws = std::to_wstring(GetCurrentProcessId());
        const size_t n = (ws.size() < 120u) ? ws.size() : 120u;
        std::wmemcpy(g_instance_suffix_w, ws.data(), n);
        g_instance_suffix_w[n] = L'\0';
    }
    seed_origin_env_defaults();

    const std::wstring env_port_s = get_env_w(L"EALsxPort");
    uint16_t env_port = 3216u;
    if (!env_port_s.empty()) {
        const long v = std::wcstol(env_port_s.c_str(), nullptr, 10);
        if (v > 0 && v <= 65535) env_port = static_cast<uint16_t>(v);
    }
    g_env_lsx_port.store(env_port, std::memory_order_release);
    g_first_reg_query_qpc.store(0, std::memory_order_release);
    g_first_lsx_connect_qpc.store(0, std::memory_order_release);

    // 1. Start white-box NativeLsxServer on exclusive 127.0.0.1:0 port
    if (!lsx_server_.start(cfg, out_error)) {
        return false;
    }
    g_redirect_port.store(lsx_server_.port(), std::memory_order_release);

    // 2. Install ws2_32!connect hook to redirect Origin LSX loopback connections
    auto install_sys_hook = [&](const wchar_t* dll_name, const char* fn_name,
                                void* detour, void** orig, uint64_t& out_hid, std::string& err) -> bool {
        HMODULE mod = GetModuleHandleW(dll_name);
        if (!mod) mod = LoadLibraryW(dll_name);
        if (!mod) {
            err = "LoadLibraryW failed for " + narrow_utf8(dll_name);
            return false;
        }
        FARPROC proc = GetProcAddress(mod, fn_name);
        if (!proc) {
            err = "GetProcAddress failed for " + narrow_utf8(dll_name) + "!" + fn_name;
            return false;
        }
        return hook_mgr.install("fc_core_lsx", reinterpret_cast<uintptr_t>(proc),
                                detour, orig, nullptr, 0, -1000, out_hid, err);
    };

    std::string hook_err;
    if (!install_sys_hook(L"ws2_32.dll", "connect",
                          reinterpret_cast<void*>(&detour_ws2_connect),
                          reinterpret_cast<void**>(&g_orig_connect),
                          hook_connect_, hook_err)) {
        out_error = "ws2_32!connect hook failed: " + hook_err;
        shutdown(hook_mgr);
        return false;
    }

    if (host_fp && host_fp->image_base && host_fp->time_date_stamp == 0x6B04315Cu &&
        host_fp->size_of_image > kFrontendBindReturnRva && get_env_w(L"FC_RUNTIME_PROFILE") == L"standard") {
        std::string hash;
        if (!fc::pe::compute_file_sha256(fc::pe::utf8_to_wide(host_fp->file_path_utf8), hash) ||
            _stricmp(hash.c_str(), "9191665B7E8221E9FFD759A5474AB75F68D5E421C8AD3F7A03B574E92CEE3373") != 0) {
            out_error = "Unverified offline front-end TCP binding profile";
            shutdown(hook_mgr);
            return false;
        }
        g_frontend_bind_caller.store(host_fp->image_base + kFrontendBindReturnRva, std::memory_order_release);
        if (!install_sys_hook(L"ws2_32.dll", "bind", reinterpret_cast<void*>(&bind_offline_tcp),
                              reinterpret_cast<void**>(&g_orig_bind), hook_local_tcp_, hook_err)) {
            out_error = "Offline TCP isolation unavailable: " + hook_err;
            shutdown(hook_mgr);
            return false;
        }
    }

    // 3. Install OriginRegistryVirtualizer (in-process HKLM\SOFTWARE\Wow6432Node\Origin\ClientPath)
    // Hook kernelbase.dll directly because advapi32 stubs forward there on Windows 10/11.
    if (!install_sys_hook(L"kernelbase.dll", "RegOpenKeyExW",
                          reinterpret_cast<void*>(&detour_reg_open_key_ex_w),
                          reinterpret_cast<void**>(&g_orig_reg_open),
                          hook_reg_open_, hook_err) ||
        !install_sys_hook(L"kernelbase.dll", "RegQueryValueExW",
                          reinterpret_cast<void*>(&detour_reg_query_value_ex_w),
                          reinterpret_cast<void**>(&g_orig_reg_query),
                          hook_reg_query_, hook_err) ||
        !install_sys_hook(L"kernelbase.dll", "RegCloseKey",
                          reinterpret_cast<void*>(&detour_reg_close_key),
                          reinterpret_cast<void**>(&g_orig_reg_close),
                          hook_reg_close_, hook_err)) {
        out_error = "OriginRegistryVirtualizer hook failed: " + hook_err;
        shutdown(hook_mgr);
        return false;
    }

    // 4. Scope BF1 single-instance mutex ({5C009BF0-...}_Instance_Mutex) per instance for dual-open LAN
    if (!install_sys_hook(L"kernelbase.dll", "CreateMutexExW",
                          reinterpret_cast<void*>(&detour_create_mutex_ex_w),
                          reinterpret_cast<void**>(&g_orig_mutex_ex),
                          hook_mutex_ex_, hook_err)) {
        fc::log::warn("lsx", "CreateMutexExW hook unavailable (single-instance mutex not scoped)", {
            {"error", hook_err}
        });
    }

    // 5. BF1 5161504 parent-process distribution-platform check (reversible unique AOB + string xref verification).
    // BF1 5161504 verifies that its parent process is signed by "Electronic Arts, Inc." (EA App/Origin),
    // which rejects fc_launcher.exe with a MessageBox + TerminateProcess(0x32).
    if (host_fp != nullptr && host_fp->image_base != 0) {
        constexpr std::string_view kPlatformCheckSig =
            "48 8B C4 55 41 54 41 55 41 56 41 57 "
            "48 8D 68 A1 48 81 EC 90 00 00 00 "
            "48 C7 45 C7 FE FF FF FF "
            "48 89 58 08 48 89 70 18 48 89 78 20 "
            "45 33 E4 44 89 65 6F "
            "8B 05 ? ? ? ? 85 C0 75 0D E8 ? ? ? ? 85 C0 0F 84";
        fc::scan::CompiledPattern pat{};
        if (fc::scan::parse_ida_pattern(kPlatformCheckSig, pat)) {
            const auto hits = fc::scan::scan_module_exec(*host_fp, pat);
            if (hits.size() == 1) {
                const uintptr_t fn_addr = hits[0];
                if (verify_platform_launch_check_body(fn_addr)) {
                    static constexpr uint8_t kExpectedPrologue[12] = {
                        0x48, 0x8B, 0xC4, 0x55, 0x41, 0x54,
                        0x41, 0x55, 0x41, 0x56, 0x41, 0x57
                    };
                    std::string p_err;
                    if (hook_mgr.install("fc_core_lsx", fn_addr,
                                         reinterpret_cast<void*>(&detour_platform_launch_check),
                                         reinterpret_cast<void**>(&g_orig_platform_check),
                                         kExpectedPrologue, sizeof(kExpectedPrologue), -1000,
                                         hook_platform_check_, p_err)) {
                        char rva_hex[32]{};
                        std::snprintf(rva_hex, sizeof(rva_hex), "0x%llX",
                                      static_cast<unsigned long long>(fn_addr - host_fp->image_base));
                        fc::log::info("lsx", "installed offline distribution-platform launch hook", {
                            {"rva", rva_hex}
                        });
                    } else {
                        out_error = "distribution-platform launch hook failed: " + p_err;
                        shutdown(hook_mgr);
                        return false;
                    }
                } else {
                    fc::log::warn("lsx", "distribution-platform check signature matched but string xref verification failed");
                }
            } else if (hits.size() > 1) {
                fc::log::warn("lsx", "distribution-platform check signature non-unique; skipping hook", {
                    {"matches", std::to_string(hits.size())}
                });
            }
        }
    }

    g_reg_virt_enabled.store(true, std::memory_order_release);
    stage0_ready_qpc_ = now_qpc();
    active_.store(true, std::memory_order_release);

    fc::log::info("lsx", "Stage 0 offline platform ready", {
        {"instance_id", instance_id_},
        {"lsx_port", std::to_string(lsx_server_.port())},
        {"reg_virtualized", "true"}
    });
    return true;
}

void OfflineBootstrap::shutdown(fc::core::InlineHookManager& hook_mgr) {
    active_.store(false, std::memory_order_release);
    g_reg_virt_enabled.store(false, std::memory_order_release);
    g_redirect_port.store(0, std::memory_order_release);

    if (hook_platform_check_ != 0) { hook_mgr.uninstall(hook_platform_check_); hook_platform_check_ = 0; }
    if (hook_mutex_ex_       != 0) { hook_mgr.uninstall(hook_mutex_ex_);       hook_mutex_ex_       = 0; }
    if (hook_reg_close_ != 0) { hook_mgr.uninstall(hook_reg_close_); hook_reg_close_ = 0; }
    if (hook_reg_query_ != 0) { hook_mgr.uninstall(hook_reg_query_); hook_reg_query_ = 0; }
    if (hook_reg_open_  != 0) { hook_mgr.uninstall(hook_reg_open_);  hook_reg_open_  = 0; }
    g_frontend_bind_caller.store(0, std::memory_order_release);
    if (hook_local_tcp_ != 0) { hook_mgr.uninstall(hook_local_tcp_); hook_local_tcp_ = 0; }
    if (hook_connect_   != 0) { hook_mgr.uninstall(hook_connect_);   hook_connect_   = 0; }

    lsx_server_.stop();
}

OfflineBootstrapTelemetry OfflineBootstrap::telemetry() const {
    OfflineBootstrapTelemetry t{};
    const NativeLsxStats s = lsx_server_.stats();
    t.active = active_.load(std::memory_order_acquire);
    t.lsx_port = s.listen_port;
    t.ws2_hooked = (hook_connect_ != 0);
    t.reg_virtualizer_ready = (hook_reg_open_ != 0 && hook_reg_query_ != 0);
    t.platform_check_hooked = (hook_platform_check_ != 0);
    t.stage0_ready_qpc = stage0_ready_qpc_;
    t.first_reg_query_qpc = g_first_reg_query_qpc.load(std::memory_order_acquire);
    t.first_lsx_connect_qpc = g_first_lsx_connect_qpc.load(std::memory_order_acquire);
    t.lsx_connections = s.connections_accepted;
    t.lsx_requests = s.requests_handled;
    t.persona_id = s.persona_id;
    t.user_id = s.user_id;
    t.player_name = s.player_name;
    t.instance_id = instance_id_;
    return t;
}

} // namespace fc::bf1::lsx
