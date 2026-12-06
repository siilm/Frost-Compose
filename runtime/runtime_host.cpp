#include "runtime_host.hpp"

#include "core/json_mini.hpp"
#include "core/log.hpp"
#include "core/pattern_scanner.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <unordered_set>

namespace fc {

namespace {
constexpr const char* kRuntimeVersion = "0.3.0-m3";

std::string fmt_vec3(const float v[3]) {
    char buf[96]{};
    std::snprintf(buf, sizeof(buf), "[%.4f,%.4f,%.4f]", v[0], v[1], v[2]);
    return std::string(buf);
}

std::string to_lower_ascii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

void build_pose_from_yaw_pitch(const float pos[3], float yaw_rad, float pitch_rad, float fov_deg, FcCameraPose& out) {
    out.struct_size = static_cast<uint32_t>(sizeof(FcCameraPose));
    out.abi_version = FC_SDK_ABI_VERSION;
    out.pos[0] = pos[0];
    out.pos[1] = pos[1];
    out.pos[2] = pos[2];

    const float cp = std::cos(pitch_rad);
    const float sp = std::sin(pitch_rad);
    const float sy = std::sin(yaw_rad);
    const float cy = std::cos(yaw_rad);

    out.forward[0] = cp * sy;
    out.forward[1] = sp;
    out.forward[2] = -cp * cy;

    // right = normalize(cross(forward, (0, 1, 0)))
    float rx = -out.forward[2];
    float ry = 0.0f;
    float rz = out.forward[0];
    const float rlen = std::sqrt(rx * rx + ry * ry + rz * rz);
    if (rlen > 1e-6f) {
        rx /= rlen;
        rz /= rlen;
    } else {
        rx = 1.0f;
        rz = 0.0f;
    }
    out.right[0] = rx;
    out.right[1] = ry;
    out.right[2] = rz;

    // up = cross(right, forward)
    out.up[0] = out.right[1] * out.forward[2] - out.right[2] * out.forward[1];
    out.up[1] = out.right[2] * out.forward[0] - out.right[0] * out.forward[2];
    out.up[2] = out.right[0] * out.forward[1] - out.right[1] * out.forward[0];

    out.fov_deg = fov_deg;
    out.valid = 1u;
}

/* C11 ABI Host Service Table trampolines */
void host_log_info(const char* mod_name, const char* message) {
    fc::log::info(mod_name && *mod_name ? mod_name : "mod", message ? message : "");
}

bool is_supported_abi_version(uint32_t ver) noexcept {
    return ver == 0 || ver == FC_SDK_ABI_VERSION_1 || ver == FC_SDK_ABI_VERSION;
}

FcResult host_get_camera_pose(FcCameraPose* out_pose) {
    if (!out_pose) return FC_ERR_INVALID_ARG;
    if (out_pose->struct_size < sizeof(FcCameraPose)) return FC_ERR_BUFFER_TOO_SMALL;
    if (!is_supported_abi_version(out_pose->abi_version)) {
        return FC_ERR_ABI_MISMATCH;
    }
    return RuntimeHost::instance().camera_controller().get_current_camera_pose(*out_pose)
        ? FC_OK : FC_ERR_NOT_INITIALIZED;
}

FcResult host_set_camera_override(const FcCameraPose* pose) {
    if (!pose) return FC_ERR_INVALID_ARG;
    if (pose->struct_size < sizeof(FcCameraPose)) return FC_ERR_BUFFER_TOO_SMALL;
    if (!is_supported_abi_version(pose->abi_version)) {
        return FC_ERR_ABI_MISMATCH;
    }
    return RuntimeHost::instance().camera_controller().set_camera_override(*pose)
        ? FC_OK : FC_ERR_INVALID_ARG;
}

FcResult host_clear_camera_override(void) {
    RuntimeHost::instance().camera_controller().clear_camera_override();
    return FC_OK;
}

FcResult host_set_input_suppressed(uint32_t suppressed) {
    RuntimeHost::instance().camera_controller().set_input_suppressed(suppressed != 0);
    return FC_OK;
}

uint32_t host_is_camera_override_active(void) {
    return RuntimeHost::instance().camera_controller().is_override_active() ? 1u : 0u;
}

uint64_t host_register_frame_callback(FcFrameCallback fn, void* user_data) {
    return RuntimeHost::instance().camera_controller().register_frame_callback(fn, user_data);
}

FcResult host_unregister_frame_callback(uint64_t callback_id) {
    return RuntimeHost::instance().camera_controller().unregister_frame_callback(callback_id)
        ? FC_OK : FC_ERR_NOT_FOUND;
}

FcResult host_get_local_player_pos(float out_pos[3]) {
    if (!out_pos) return FC_ERR_INVALID_ARG;
    return RuntimeHost::instance().get_local_player_pos_on_engine_thread(out_pos)
        ? FC_OK : FC_ERR_NOT_FOUND;
}

FcResult host_raycast(const float from[3], const float to[3], int32_t flags, FcRayCastHit* out_hit) {
    if (!from || !to || !out_hit) return FC_ERR_INVALID_ARG;
    if (out_hit->struct_size < sizeof(FcRayCastHit)) return FC_ERR_BUFFER_TOO_SMALL;
    if (!is_supported_abi_version(out_hit->abi_version)) {
        return FC_ERR_ABI_MISMATCH;
    }
    const auto rc = RuntimeHost::instance().world_service().raycast_on_engine_thread(from, to, flags);
    out_hit->struct_size = static_cast<uint32_t>(sizeof(FcRayCastHit));
    out_hit->abi_version = FC_SDK_ABI_VERSION;
    out_hit->ok = rc.ok ? 1u : 0u;
    out_hit->hit = rc.hit ? 1u : 0u;
    for (int i = 0; i < 3; ++i) {
        out_hit->hit_pos[i] = rc.hit_pos[i];
        out_hit->hit_normal[i] = rc.hit_normal[i];
    }
    out_hit->distance = rc.distance;
    return rc.ok ? FC_OK : FC_ERR_NOT_INITIALIZED;
}

void* host_get_game_window(void) {
    return static_cast<void*>(RuntimeHost::instance().camera_controller().get_game_window());
}

/* ---- C11 ABI v2 Startup Arbitration & Centralized Inline Hook Trampolines ---- */
FcResult host_claim_resource(
    const char*     mod_id,
    const char*     resource_key,
    uint32_t        access_mode,
    int32_t         priority,
    FcConflictInfo* out_conflict) {
    if (!mod_id || !*mod_id || !resource_key || !*resource_key) return FC_ERR_INVALID_ARG;
    return RuntimeHost::instance().resource_registry().claim_resource(
        mod_id, resource_key, access_mode, priority, out_conflict);
}

FcResult host_release_resource(const char* mod_id, const char* resource_key) {
    if (!mod_id || !*mod_id || !resource_key || !*resource_key) return FC_ERR_INVALID_ARG;
    return RuntimeHost::instance().resource_registry().release_resource(mod_id, resource_key);
}

FcResult host_hook_inline(
    const char*     mod_id,
    uint64_t        target_va,
    void*           detour_fn,
    void**          out_trampoline,
    const uint8_t*  expect_bytes,
    size_t          expect_len,
    uint32_t        access_mode,
    int32_t         priority,
    uint64_t*       out_hook_id,
    FcConflictInfo* out_conflict) {
    if (!mod_id || !*mod_id || target_va == 0 || !detour_fn || !out_trampoline) return FC_ERR_INVALID_ARG;
    return RuntimeHost::instance().resource_registry().hook_inline(
        mod_id, static_cast<uintptr_t>(target_va), detour_fn, out_trampoline,
        expect_bytes, expect_len, access_mode, priority, out_hook_id, out_conflict);
}

FcResult host_unhook_inline(uint64_t hook_id) {
    return RuntimeHost::instance().resource_registry().unhook_inline(hook_id);
}

uint32_t host_is_mod_enabled(const char* mod_id) {
    if (!mod_id || !*mod_id) return 0u;
    return RuntimeHost::instance().is_mod_enabled_query(mod_id) ? 1u : 0u;
}

uint32_t host_is_resource_claimed(const char* resource_key, char* out_owner_buf, size_t out_owner_cap) {
    if (!resource_key || !*resource_key) return 0u;
    std::string owner;
    const bool claimed = RuntimeHost::instance().resource_registry().is_resource_claimed(resource_key, owner);
    if (claimed && out_owner_buf && out_owner_cap > 0) {
        const size_t n = std::min(out_owner_cap - 1u, owner.size());
        std::memcpy(out_owner_buf, owner.data(), n);
        out_owner_buf[n] = '\0';
    }
    return claimed ? 1u : 0u;
}

FcResult host_set_mod_runtime_state(const char* mod_id, uint32_t state, const char* reason) {
    if (!mod_id || !*mod_id) return FC_ERR_INVALID_ARG;
    return RuntimeHost::instance().resource_registry().set_mod_runtime_state(
        mod_id, state, reason ? reason : "");
}

using Ws2ConnectFn = int (WINAPI*)(uintptr_t s, const void* name, int namelen);
using LsxInitFn = int (__cdecl*)();

struct SockAddrInCompat {
    uint16_t sin_family;
    uint16_t sin_port;
    uint32_t sin_addr;
    uint8_t  sin_zero[8];
};

constexpr uint16_t bswap16_const(uint16_t v) noexcept {
    return static_cast<uint16_t>((v >> 8) | (v << 8));
}

std::atomic<uintptr_t> g_orig_ws2_connect{0};
std::atomic<bool>      g_lsx_redirect_ready{false};

int WINAPI lsx_connect_detour(uintptr_t s, const void* name, int namelen) {
    auto orig = reinterpret_cast<Ws2ConnectFn>(g_orig_ws2_connect.load(std::memory_order_acquire));
    if (!orig) return -1;

    if (g_lsx_redirect_ready.load(std::memory_order_acquire) &&
        name != nullptr &&
        namelen >= static_cast<int>(sizeof(SockAddrInCompat))) {
        const auto* in = static_cast<const SockAddrInCompat*>(name);
        // AF_INET == 2, 127.0.0.1 == 0x0100007F (LE), Origin LSX ports 3215 / 3216 -> 30721
        if (in->sin_family == 2u &&
            in->sin_addr == 0x0100007Fu &&
            (in->sin_port == bswap16_const(3215u) || in->sin_port == bswap16_const(3216u))) {
            SockAddrInCompat redirected = *in;
            redirected.sin_port = bswap16_const(30721u);
            return orig(s, &redirected, static_cast<int>(sizeof(SockAddrInCompat)));
        }
    }
    return orig(s, name, namelen);
}

size_t decode_prologue_insn_len(const uint8_t* p) noexcept {
    if (p[0] >= 0x50u && p[0] <= 0x57u) return 1;
    if (p[0] >= 0x40u && p[0] <= 0x4Fu) {
        const uint8_t op = p[1];
        if (op >= 0x50u && op <= 0x57u) return 2;
        if (op == 0x83u && p[2] == 0xECu) return 4; // sub rsp, imm8
        if (op == 0x81u && p[2] == 0xECu) return 7; // sub rsp, imm32
        if (op == 0x89u || op == 0x8Bu) {
            const uint8_t modrm = p[2];
            const uint8_t mod = (modrm >> 6) & 0x3u;
            const uint8_t rm = modrm & 0x7u;
            if (mod == 3u) return 3;
            if (mod == 1u) return (rm == 4u) ? 5u : 4u;
            if (mod == 2u) return (rm == 4u) ? 8u : 7u;
        }
    }
    return 0;
}

void* alloc_near_exec_page(uintptr_t anchor) noexcept {
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const uintptr_t gran = si.dwAllocationGranularity ? si.dwAllocationGranularity : 0x10000u;
    const uintptr_t min_addr = reinterpret_cast<uintptr_t>(si.lpMinimumApplicationAddress);
    const uintptr_t max_addr = reinterpret_cast<uintptr_t>(si.lpMaximumApplicationAddress);
    const uintptr_t max_delta = 0x70000000ull; // +/- 1.75 GB safe rel32 window

    const uintptr_t low = (anchor > min_addr + max_delta) ? ((anchor - max_delta) & ~(gran - 1)) : min_addr;
    const uintptr_t high = (anchor + max_delta < max_addr) ? (anchor + max_delta) : max_addr;

    for (uintptr_t cur = (anchor & ~(gran - 1)); cur >= low; ) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(cur), &mbi, sizeof(mbi)) == 0) break;
        if (mbi.State == MEM_FREE && mbi.RegionSize >= 4096u) {
            const uintptr_t cand = (reinterpret_cast<uintptr_t>(mbi.BaseAddress) + gran - 1) & ~(gran - 1);
            if (cand >= low && cand + 4096u <= reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize) {
                if (void* mem = VirtualAlloc(reinterpret_cast<LPVOID>(cand), 4096u, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE)) {
                    return mem;
                }
            }
        }
        const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        if (base < gran || base <= low) break;
        cur = base - gran;
    }

    for (uintptr_t cur = (anchor & ~(gran - 1)) + gran; cur < high; ) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(cur), &mbi, sizeof(mbi)) == 0) break;
        if (mbi.State == MEM_FREE && mbi.RegionSize >= 4096u) {
            const uintptr_t cand = (reinterpret_cast<uintptr_t>(mbi.BaseAddress) + gran - 1) & ~(gran - 1);
            if (cand < high && cand + 4096u <= reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize) {
                if (void* mem = VirtualAlloc(reinterpret_cast<LPVOID>(cand), 4096u, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE)) {
                    return mem;
                }
            }
        }
        cur = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    }
    return nullptr;
}

bool is_bf1_bootstrapped_env() {
    wchar_t buf[64]{};
    if (GetEnvironmentVariableW(L"BF1_PORT_BOOTSTRAPPED", buf, static_cast<DWORD>(std::size(buf))) > 0) {
        return true;
    }
    if (GetEnvironmentVariableW(L"OriginSessionKey", buf, static_cast<DWORD>(std::size(buf))) > 0) {
        return true;
    }
    return false;
}

void set_offline_origin_env_if_missing() {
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

} // namespace

RuntimeHost& RuntimeHost::instance() {
    // Immortal heap singleton: avoids std::terminate (0xC0000409) from joining background std::thread
    // inside static destructors when host or bootstrapper calls CRT exit(0). Dynamic unload still
    // invokes on_dll_detach() -> shutdown_internal() cleanly.
    static RuntimeHost* inst = new RuntimeHost();
    return *inst;
}

std::wstring RuntimeHost::resolve_runtime_dir() const {
    wchar_t path_buf[MAX_PATH * 4]{};
    const DWORD len = GetModuleFileNameW(self_module_, path_buf, static_cast<DWORD>(std::size(path_buf)));
    if (len > 0 && len < std::size(path_buf)) {
        std::filesystem::path p(std::wstring(path_buf, len));
        return p.parent_path().wstring();
    }
    return L".";
}

void RuntimeHost::on_dll_attach(HMODULE self_module) {
    self_module_ = self_module;
    DisableThreadLibraryCalls(self_module);

    // Never run heavy initialization inside DllMain loader lock.
    HANDLE hThread = CreateThread(nullptr, 0, &RuntimeHost::init_thread_proc, this, 0, nullptr);
    if (hThread) {
        CloseHandle(hThread);
    }
}

void RuntimeHost::on_dll_detach() {
    shutdown_internal();
}

DWORD WINAPI RuntimeHost::init_thread_proc(LPVOID param) {
    auto* self = static_cast<RuntimeHost*>(param);
    if (self) {
        self->initialize_worker();
    }
    return 0;
}

DWORD WINAPI RuntimeHost::unload_thread_proc(LPVOID param) {
    auto* self = static_cast<RuntimeHost*>(param);
    if (!self) return 0;

    // Brief yield so IPC response for "unload" flushes cleanly to client before stopping pipe.
    Sleep(50);
    self->shutdown_internal();
    HMODULE mod = self->self_module_;
    if (mod) {
        FreeLibraryAndExitThread(mod, 0);
    }
    return 0;
}

void RuntimeHost::initialize_worker() {
    if (initialized_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    runtime_dir_ = resolve_runtime_dir();
    const std::wstring log_path = (std::filesystem::path(runtime_dir_) / L"logs" / L"fc_runtime.log").wstring();
    fc::log::Logger::instance().init(log_path, true, fc::log::Level::Debug);

    fc::log::info("runtime", "fc_runtime attached", {
        {"version", kRuntimeVersion},
        {"pid", std::to_string(GetCurrentProcessId())},
        {"dir", fc::pe::wide_to_utf8(runtime_dir_)}
    });

    fc::pe::ModuleFingerprint fp{};
    if (fc::pe::inspect_module(GetModuleHandleW(nullptr), fp, true)) {
        char stamp_hex[16]{};
        std::snprintf(stamp_hex, sizeof(stamp_hex), "0x%08X", fp.time_date_stamp);
        char base_hex[32]{};
        std::snprintf(base_hex, sizeof(base_hex), "0x%llX", static_cast<unsigned long long>(fp.image_base));
        fc::log::info("runtime", "host module fingerprinted", {
            {"module", fp.module_name},
            {"size", std::to_string(fp.file_size)},
            {"sha256", fp.sha256_hex},
            {"timestamp", stamp_hex},
            {"base", base_hex},
            {"sections", std::to_string(fp.sections.size())}
        });
        std::lock_guard<std::mutex> lk(state_mu_);
        host_fingerprint_ = std::move(fp);
        resource_registry_.set_host_image_bounds(host_fingerprint_.image_base, host_fingerprint_.size_of_image);
    }

    init_host_api();

    fc::pe::ModuleFingerprint fp_copy;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        fp_copy = host_fingerprint_;
    }

    const bool is_bf1_offline = (to_lower_ascii(fp_copy.module_name) == "bf1offline.exe");
    const bool bf1_robot_enabled = is_bf1_offline && is_mod_enabled_in_manifest("bf1-robot", false);

    // If BF1OFFLINE.exe was launched fresh with bf1-robot enabled and has not yet spawned its
    // bootstrapped child process, let bf1-robot spawn the child immediately WITHOUT opening IPC
    // in this transient parent process (avoids false IPC connect->disconnect in desktop console).
    if (bf1_robot_enabled && !is_bf1_bootstrapped_env() && GetModuleHandleW(L"bf1bot.dll") == nullptr) {
        fc::log::info("runtime", "transient bootstrapper parent detected; handing off child relaunch to early mod");
        load_manifest_mods_for_stage("early");
        return;
    }

    // If BF1OFFLINE.exe is launched with bf1-robot disabled, initialize built-in offline Origin/LSX
    // bootstrap immediately so EA dbdata.dll does not crash at OriginSDK::Initialize.
    if (is_bf1_offline && !bf1_robot_enabled && GetModuleHandleW(L"bf1bot.dll") == nullptr) {
        ensure_offline_lsx_bootstrap();
    }

    // Start IPC immediately on the real game process so desktop console / CLI can query live status.
    register_ipc_methods();
    ipc_server_.start(fc::ipc::kDefaultPipeName);

    // M1/M2/M3: Wait silently until host executable code is unpacked in memory (when injected via --early).
    fc::scan::CompiledPattern unpack_probe{};
    if (fc::scan::parse_ida_pattern("48 8B 05 ? ? ? ? 48 85 C0 48 8D 48 08 75 03 49 8B CF E8", unpack_probe)) {
        for (int attempt = 0; attempt < 300 && !shutting_down_.load(std::memory_order_acquire); ++attempt) {
            if (!fc::scan::scan_module_exec(fp_copy, unpack_probe).empty()) {
                if (attempt > 0) {
                    fc::log::info("runtime", "host executable unpacked in memory", {
                        {"waited_ms", std::to_string(attempt * 100)}
                    });
                }
                break;
            }
            Sleep(100);
        }
    }

    if (shutting_down_.load(std::memory_order_acquire)) {
        return;
    }

    // Load enabled "early" mods (e.g. bf1-robot) RIGHT AFTER host unpack, BEFORE Frostbite boot completes.
    load_manifest_mods_for_stage("early");

    if (world_service_.init(fp_copy)) {
        bool rtti_ready = ensure_rtti_catalog();
        world_composer_.init(fp_copy, &world_service_);
        asset_composer_.init(fp_copy, &world_service_);

        // When injected early at process launch, _initterm TypeInfo registration and GameRenderer
        // may take several seconds to materialize.
        bool camera_ready = false;
        for (int attempt = 0; attempt < 240 && !shutting_down_.load(std::memory_order_acquire); ++attempt) {
            if (!rtti_ready && (attempt % 4) == 3) {
                rtti_ready = ensure_rtti_catalog();
            }
            if (world_service_.get_game_renderer() != 0 &&
                camera_controller_.init(fp_copy, &world_service_, &ipc_server_.engine_queue())) {
                camera_ready = true;
                break;
            }
            Sleep(250);
        }

        if (!rtti_ready && !shutting_down_.load(std::memory_order_acquire)) {
            ensure_rtti_catalog();
        }

        if (camera_ready && !shutting_down_.load(std::memory_order_acquire)) {
            composer_frame_cb_id_ = camera_controller_.register_frame_callback(
                [](float /*dt*/, void* ud) {
                    auto* self = static_cast<RuntimeHost*>(ud);
                    if (!self) return;
                    std::unique_lock<std::mutex> lk(self->state_mu_, std::try_to_lock);
                    const fc::bf1::rtti::TypeInfoCatalog* cat =
                        (lk.owns_lock() && !self->rtti_catalog_.types.empty()) ? &self->rtti_catalog_ : nullptr;
                    self->world_composer_.on_level_check_engine_thread(cat);
                    static uint32_t s_asset_lvl_div = 0;
                    if ((++s_asset_lvl_div % 60u) == 0u) {
                        const auto ws = self->world_service_.read_world_status();
                        self->asset_composer_.on_level_changed_engine_thread(ws.level_name);
                    }
                },
                this);
            load_manifest_rules_if_present();
            load_manifest_mods_for_stage("runtime");
            load_local_mods_if_present();
        }
    }
}

bool RuntimeHost::ensure_rtti_catalog() {
    fc::pe::ModuleFingerprint fp_copy;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        if (!rtti_catalog_.types.empty()) return true;
        fp_copy = host_fingerprint_;
    }
    fc::bf1::rtti::TypeInfoCatalog cat;
    if (!fc::bf1::rtti::discover_and_build_catalog(fp_copy, cat)) {
        return false;
    }
    std::lock_guard<std::mutex> lk(state_mu_);
    rtti_probed_ = true;
    rtti_catalog_ = std::move(cat);
    return true;
}

bool RuntimeHost::get_local_player_pos_on_engine_thread(float out_pos[3]) {
    std::unique_lock<std::mutex> lk(state_mu_, std::try_to_lock);
    if (!lk.owns_lock() || rtti_catalog_.types.empty()) {
        return false;
    }
    return world_service_.get_local_soldier_pos_on_engine_thread(rtti_catalog_, out_pos);
}

void RuntimeHost::init_host_api() {
    host_api_.struct_size = static_cast<uint32_t>(sizeof(FcHostApi));
    host_api_.abi_version = FC_SDK_ABI_VERSION;
    host_api_.log_info = &host_log_info;
    host_api_.get_camera_pose = &host_get_camera_pose;
    host_api_.set_camera_override = &host_set_camera_override;
    host_api_.clear_camera_override = &host_clear_camera_override;
    host_api_.set_input_suppressed = &host_set_input_suppressed;
    host_api_.is_camera_override_active = &host_is_camera_override_active;
    host_api_.register_frame_callback = &host_register_frame_callback;
    host_api_.unregister_frame_callback = &host_unregister_frame_callback;
    host_api_.get_local_player_pos = &host_get_local_player_pos;
    host_api_.raycast = &host_raycast;
    host_api_.get_game_window = &host_get_game_window;

    // ABI v2 startup arbitration & centralized inline hook APIs
    host_api_.claim_resource = &host_claim_resource;
    host_api_.release_resource = &host_release_resource;
    host_api_.hook_inline = &host_hook_inline;
    host_api_.unhook_inline = &host_unhook_inline;
    host_api_.is_mod_enabled = &host_is_mod_enabled;
    host_api_.is_resource_claimed = &host_is_resource_claimed;
    host_api_.set_mod_runtime_state = &host_set_mod_runtime_state;
}

bool RuntimeHost::is_mod_enabled_query(const std::string& mod_id) {
    ensure_mod_resolution_plan();
    const std::string needle = to_lower_ascii(mod_id);
    std::lock_guard<std::mutex> lk(mods_mu_);
    for (const auto& m : mod_resolution_.mods) {
        if (to_lower_ascii(m.id) == needle) {
            return m.state == fc::conflict::LifecycleState::Active ||
                   m.state == fc::conflict::LifecycleState::Partial;
        }
    }
    return false;
}

bool RuntimeHost::load_mod(
    const std::wstring& path,
    std::string&        out_name,
    std::string&        out_err,
    const std::string&  manifest_mod_id,
    FcResult*           out_init_rc) {
    if (out_init_rc) *out_init_rc = FC_OK;
    if (path.empty()) {
        out_err = "Empty mod DLL path";
        return false;
    }

    std::error_code ec;
    std::filesystem::path p = std::filesystem::weakly_canonical(std::filesystem::path(path), ec);
    if (ec) {
        p = std::filesystem::path(path);
    }
    if (!std::filesystem::exists(p, ec)) {
        out_err = "Mod DLL not found: " + fc::pe::wide_to_utf8(p.wstring());
        return false;
    }

    const std::string mod_name = fc::pe::wide_to_utf8(p.filename().wstring());
    const std::string mod_name_low = to_lower_ascii(mod_name);
    const std::string effective_id = manifest_mod_id.empty() ? mod_name : manifest_mod_id;

    {
        std::lock_guard<std::mutex> lk(mods_mu_);
        for (const auto& m : loaded_mods_) {
            if (to_lower_ascii(m.name) == mod_name_low) {
                out_err = "Mod already loaded: " + m.name;
                return false;
            }
        }
    }

    HMODULE hMod = LoadLibraryW(p.wstring().c_str());
    if (!hMod) {
        out_err = "LoadLibraryW failed (err=" + std::to_string(GetLastError()) + ")";
        return false;
    }

    auto init_fn = reinterpret_cast<FcModInitFn>(
        reinterpret_cast<uintptr_t>(GetProcAddress(hMod, "fc_mod_init")));
    auto shutdown_fn = reinterpret_cast<FcModShutdownFn>(
        reinterpret_cast<uintptr_t>(GetProcAddress(hMod, "fc_mod_shutdown")));

    if (!init_fn || !shutdown_fn) {
        FreeLibrary(hMod);
        out_err = "Mod DLL missing required C-ABI exports (fc_mod_init / fc_mod_shutdown)";
        return false;
    }

    const FcResult res = init_fn(&host_api_);
    if (out_init_rc) *out_init_rc = res;
    if (res != FC_OK) {
        // Automatic startup-barrier rollback: release all hooks & resources claimed during failed init
        resource_registry_.rollback_mod(effective_id);
        FreeLibrary(hMod);
        if (res == FC_ERR_CONFLICT) {
            out_err = "startup conflict detected (FC_ERR_CONFLICT); rolled back all claims and hooks";
        } else if (res == FC_ERR_YIELDED) {
            out_err = "mod self-yielded during startup (FC_ERR_YIELDED)";
        } else {
            out_err = "fc_mod_init returned error code " + std::to_string(static_cast<int>(res));
        }
        return false;
    }

    {
        std::lock_guard<std::mutex> lk(mods_mu_);
        loaded_mods_.push_back(LoadedMod{mod_name, effective_id, p.wstring(), hMod, shutdown_fn});
    }

    out_name = mod_name;
    fc::log::info("modhost", "loaded C-ABI mod", {
        {"id", effective_id},
        {"name", mod_name},
        {"path", fc::pe::wide_to_utf8(p.wstring())}
    });
    return true;
}

bool RuntimeHost::unload_mod(const std::string& name, std::string& out_err) {
    if (name.empty()) {
        out_err = "Empty mod name";
        return false;
    }

    const std::string needle = to_lower_ascii(name);
    LoadedMod target{};
    bool found = false;
    {
        std::lock_guard<std::mutex> lk(mods_mu_);
        for (auto it = loaded_mods_.begin(); it != loaded_mods_.end(); ++it) {
            if (to_lower_ascii(it->name) == needle ||
                to_lower_ascii(fc::pe::wide_to_utf8(it->path)) == needle) {
                target = *it;
                loaded_mods_.erase(it);
                found = true;
                break;
            }
        }
    }

    if (!found) {
        out_err = "Loaded mod not found: " + name;
        return false;
    }

    // Run fc_mod_shutdown on the engine thread if the frame hook is active so no frame callback
    // can be executing concurrently when FreeLibrary unmaps the mod DLL.
    if (target.shutdown_fn) {
        if (camera_controller_.is_hooked()) {
            auto fut = ipc_server_.engine_queue().enqueue([fn = target.shutdown_fn]() {
                fn();
                return true;
            });
            if (fut.wait_for(std::chrono::seconds(3)) != std::future_status::ready) {
                target.shutdown_fn();
            }
        } else {
            target.shutdown_fn();
        }
    }

    // Safety net: ensure any hooks or resources still held by this mod are released before FreeLibrary.
    resource_registry_.rollback_mod(target.manifest_id.empty() ? target.name : target.manifest_id);

    if (target.handle) {
        FreeLibrary(target.handle);
    }

    fc::log::info("modhost", "unloaded C-ABI mod", {{"name", target.name}});
    return true;
}

bool RuntimeHost::is_mod_enabled_in_manifest(const std::string& target_id, bool default_enabled) const {
    std::error_code ec;
    const std::filesystem::path mods_dir = std::filesystem::path(runtime_dir_) / L".." / L"mods";
    const std::filesystem::path enabled_file = mods_dir / L"enabled_mods.json";
    std::ifstream ifs(enabled_file, std::ios::binary);
    if (!ifs) {
        return default_enabled;
    }
    std::ostringstream ss;
    ss << ifs.rdbuf();
    const std::string raw = ss.str();
    const std::string needle = to_lower_ascii(target_id);

    size_t pos = 0;
    while (pos < raw.size()) {
        const size_t q1 = raw.find('"', pos);
        if (q1 == std::string::npos) break;
        const size_t q2 = raw.find('"', q1 + 1);
        if (q2 == std::string::npos) break;
        std::string tok = to_lower_ascii(raw.substr(q1 + 1, q2 - q1 - 1));
        if (tok == needle) {
            return true;
        }
        pos = q2 + 1;
    }
    return false;
}

void RuntimeHost::ensure_offline_lsx_bootstrap() {
    set_offline_origin_env_if_missing();

    if (GetModuleHandleW(L"2042LSX.dll") != nullptr || GetModuleHandleW(L"bf1bot.dll") != nullptr) {
        return;
    }

    wchar_t exe_buf[MAX_PATH * 4]{};
    const DWORD exe_len = GetModuleFileNameW(nullptr, exe_buf, static_cast<DWORD>(std::size(exe_buf)));
    if (exe_len == 0 || exe_len >= std::size(exe_buf)) {
        return;
    }
    const std::filesystem::path game_dir = std::filesystem::path(std::wstring(exe_buf, exe_len)).parent_path();
    const std::filesystem::path lsx_path = game_dir / L"2042LSX.dll";

    std::error_code ec;
    if (!std::filesystem::exists(lsx_path, ec)) {
        return;
    }

    HMODULE hWs2 = LoadLibraryW(L"ws2_32.dll");
    FARPROC real_connect = hWs2 ? GetProcAddress(hWs2, "connect") : nullptr;
    if (!real_connect) {
        return;
    }

    // Install reversible process-wide prologue hook on ws2_32!connect so BOTH dbdata.dll AND
    // BF1OFFLINE.exe's internal Frostbite LSX client (127.0.0.1:3215/3216) redirect to 2042LSX (30721).
    const uintptr_t target = reinterpret_cast<uintptr_t>(real_connect);
    const auto* code = reinterpret_cast<const uint8_t*>(target);
    size_t stolen = 0;
    while (stolen < 5u && stolen < sizeof(lsx_connect_orig_bytes_)) {
        const size_t n = decode_prologue_insn_len(code + stolen);
        if (n == 0 || stolen + n > sizeof(lsx_connect_orig_bytes_)) {
            stolen = 0;
            break;
        }
        stolen += n;
    }

    if (stolen >= 5u) {
        void* page = alloc_near_exec_page(target);
        if (page) {
            auto* tramp = static_cast<uint8_t*>(page);
            std::memcpy(lsx_connect_orig_bytes_, code, stolen);
            std::memcpy(tramp, code, stolen);

            // Jump back from trampoline[stolen] -> target + stolen
            tramp[stolen + 0] = 0xFFu;
            tramp[stolen + 1] = 0x25u;
            std::memset(tramp + stolen + 2, 0, 4);
            const uint64_t resume_va = static_cast<uint64_t>(target + stolen);
            std::memcpy(tramp + stolen + 6, &resume_va, sizeof(resume_va));

            // Relay stub at trampoline[32] -> &lsx_connect_detour
            uint8_t* relay = tramp + 32;
            relay[0] = 0xFFu;
            relay[1] = 0x25u;
            std::memset(relay + 2, 0, 4);
            const uint64_t detour_va = reinterpret_cast<uint64_t>(&lsx_connect_detour);
            std::memcpy(relay + 6, &detour_va, sizeof(detour_va));

            DWORD old_tramp_prot = 0;
            VirtualProtect(page, 4096u, PAGE_EXECUTE_READ, &old_tramp_prot);
            FlushInstructionCache(GetCurrentProcess(), page, 64u);

            g_orig_ws2_connect.store(reinterpret_cast<uintptr_t>(tramp), std::memory_order_release);

            const intptr_t disp = static_cast<intptr_t>(reinterpret_cast<uintptr_t>(relay)) -
                                  static_cast<intptr_t>(target + 5u);
            if (disp >= INT32_MIN && disp <= INT32_MAX) {
                DWORD old_code_prot = 0;
                if (VirtualProtect(reinterpret_cast<LPVOID>(target), stolen, PAGE_EXECUTE_READWRITE, &old_code_prot)) {
                    uint8_t patch[16]{};
                    patch[0] = 0xE9u;
                    const int32_t rel32 = static_cast<int32_t>(disp);
                    std::memcpy(patch + 1, &rel32, sizeof(rel32));
                    for (size_t k = 5; k < stolen; ++k) patch[k] = 0x90u;
                    std::memcpy(reinterpret_cast<void*>(target), patch, stolen);
                    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<LPCVOID>(target), stolen);
                    DWORD dummy = 0;
                    VirtualProtect(reinterpret_cast<LPVOID>(target), stolen, old_code_prot, &dummy);

                    lsx_connect_target_ = target;
                    lsx_connect_trampoline_ = page;
                    lsx_connect_stolen_len_ = stolen;
                } else {
                    VirtualFree(page, 0, MEM_RELEASE);
                }
            } else {
                VirtualFree(page, 0, MEM_RELEASE);
            }
        }
    }

    HMODULE hLsx = LoadLibraryExW(lsx_path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!hLsx) {
        restore_offline_lsx_iat();
        fc::log::warn("runtime", "failed to load 2042LSX.dll for pure offline bootstrap", {
            {"err", std::to_string(GetLastError())}
        });
        return;
    }

    auto lsx_init = reinterpret_cast<LsxInitFn>(reinterpret_cast<uintptr_t>(GetProcAddress(hLsx, "LSX_Init")));
    if (!lsx_init) {
        restore_offline_lsx_iat();
        fc::log::warn("runtime", "2042LSX.dll missing LSX_Init export");
        return;
    }

    const int rc = lsx_init();
    if (rc == 0) {
        g_lsx_redirect_ready.store(true, std::memory_order_release);
        fc::log::info("runtime", "offline Origin/LSX bootstrap active (bf1-robot disabled; pure FC offline mode)", {
            {"ws2_hooked", lsx_connect_target_ != 0 ? "true" : "false"}
        });
    } else {
        restore_offline_lsx_iat();
        fc::log::warn("runtime", "2042LSX.dll LSX_Init returned non-zero", {{"rc", std::to_string(rc)}});
    }
}

void RuntimeHost::restore_offline_lsx_iat() {
    g_lsx_redirect_ready.store(false, std::memory_order_release);
    if (lsx_connect_target_ != 0 && lsx_connect_stolen_len_ > 0) {
        DWORD old_prot = 0;
        if (VirtualProtect(reinterpret_cast<LPVOID>(lsx_connect_target_), lsx_connect_stolen_len_,
                           PAGE_EXECUTE_READWRITE, &old_prot)) {
            std::memcpy(reinterpret_cast<void*>(lsx_connect_target_),
                        lsx_connect_orig_bytes_, lsx_connect_stolen_len_);
            FlushInstructionCache(GetCurrentProcess(),
                                  reinterpret_cast<LPCVOID>(lsx_connect_target_),
                                  lsx_connect_stolen_len_);
            DWORD dummy = 0;
            VirtualProtect(reinterpret_cast<LPVOID>(lsx_connect_target_), lsx_connect_stolen_len_,
                           old_prot, &dummy);
        }
        lsx_connect_target_ = 0;
        lsx_connect_stolen_len_ = 0;
    }
}

void RuntimeHost::ensure_mod_resolution_plan() {
    {
        std::lock_guard<std::mutex> lk(mods_mu_);
        if (mod_plan_resolved_) return;
    }

    std::error_code ec;
    const std::filesystem::path mods_dir = std::filesystem::path(runtime_dir_) / L".." / L"mods";
    std::vector<fc::conflict::ModManifest> manifests;
    std::unordered_map<std::string, std::wstring> dll_paths;
    std::unordered_map<std::string, std::vector<std::wstring>> rule_paths;

    auto read_text_file = [](const std::filesystem::path& p, std::string& out) -> bool {
        std::ifstream ifs(p, std::ios::binary);
        if (!ifs) return false;
        std::ostringstream ss;
        ss << ifs.rdbuf();
        out = ss.str();
        return true;
    };

    bool has_enabled_list = false;
    std::unordered_set<std::string> enabled_ids;
    std::string enabled_raw;
    if (std::filesystem::exists(mods_dir, ec) && read_text_file(mods_dir / L"enabled_mods.json", enabled_raw)) {
        has_enabled_list = true;
        size_t pos = 0;
        while (pos < enabled_raw.size()) {
            const size_t q1 = enabled_raw.find('"', pos);
            if (q1 == std::string::npos) break;
            const size_t q2 = enabled_raw.find('"', q1 + 1);
            if (q2 == std::string::npos) break;
            std::string tok = enabled_raw.substr(q1 + 1, q2 - q1 - 1);
            if (!tok.empty() && tok != "enabled") {
                enabled_ids.insert(to_lower_ascii(tok));
            }
            pos = q2 + 1;
        }
    }

    if (std::filesystem::exists(mods_dir, ec) && std::filesystem::is_directory(mods_dir, ec)) {
        std::vector<std::filesystem::path> mod_dirs;
        for (const auto& entry : std::filesystem::directory_iterator(mods_dir, ec)) {
            if (entry.is_directory(ec)) {
                mod_dirs.push_back(entry.path());
            }
        }
        std::sort(mod_dirs.begin(), mod_dirs.end());

        for (const auto& dir : mod_dirs) {
            std::string manifest_raw;
            if (!read_text_file(dir / L"mod.json", manifest_raw)) {
                continue;
            }
            fc::conflict::ModManifest m{};
            if (!fc::conflict::parse_mod_manifest_json(manifest_raw, m)) {
                fc::log::warn("modhost", "skipping malformed mod.json", {
                    {"dir", fc::pe::wide_to_utf8(dir.wstring())}
                });
                continue;
            }
            if (m.id.empty()) {
                m.id = fc::pe::wide_to_utf8(dir.filename().wstring());
            }
            const std::string low_id = to_lower_ascii(m.id);
            m.enabled = has_enabled_list ? (enabled_ids.count(low_id) > 0) : m.enabled_by_default;
            if (!m.runtime_dll.empty()) {
                dll_paths[low_id] = (dir / fc::pe::utf8_to_wide(m.runtime_dll)).wstring();
            }
            // Automatically extract rule:* claims from declarative rules/*.json before solving
            for (const auto& rel_rule : m.rules) {
                if (rel_rule.empty()) continue;
                const std::filesystem::path rp = dir / fc::pe::utf8_to_wide(rel_rule);
                rule_paths[low_id].push_back(rp.wstring());
                std::string rule_raw;
                if (read_text_file(rp, rule_raw)) {
                    fc::conflict::extract_rule_claims_from_json(rule_raw, m.capabilities);
                }
            }
            manifests.push_back(std::move(m));
        }
    }

    bool force_launch = false;
    wchar_t fl_buf[16]{};
    if (GetEnvironmentVariableW(L"FC_FORCE_LAUNCH", fl_buf, static_cast<DWORD>(std::size(fl_buf))) > 0) {
        force_launch = (fl_buf[0] == L'1' || fl_buf[0] == L't' || fl_buf[0] == L'T');
    }

    auto plan = fc::conflict::solve_mod_graph(manifests, force_launch);
    resource_registry_.seed_manifests(manifests);
    fc::log::info("modhost", "resolved unified mod dependency & conflict plan", {
        {"mods_discovered", std::to_string(plan.mods.size())},
        {"load_order_count", std::to_string(plan.load_order.size())},
        {"fatal_errors", plan.has_fatal_errors() ? "true" : "false"},
        {"semantic_conflicts", plan.has_semantic_conflicts() ? "true" : "false"},
        {"force_launch", force_launch ? "true" : "false"}
    });

    for (const auto& d : plan.diagnostics) {
        if (d.severity == fc::conflict::Severity::Fatal || d.severity == fc::conflict::Severity::Conflict) {
            fc::log::warn("modhost", "mod conflict diagnostic", {
                {"severity", fc::conflict::severity_to_string(d.severity)},
                {"kind", d.kind},
                {"mod_a", d.mod_a},
                {"mod_b", d.mod_b},
                {"resource", d.resource},
                {"action", d.action_taken},
                {"msg", d.message}
            });
        } else {
            fc::log::info("modhost", "mod resolution note", {
                {"kind", d.kind},
                {"mod_a", d.mod_a},
                {"mod_b", d.mod_b},
                {"resource", d.resource},
                {"action", d.action_taken}
            });
        }
    }

    std::lock_guard<std::mutex> lk(mods_mu_);
    mod_resolution_ = std::move(plan);
    manifest_dll_paths_ = std::move(dll_paths);
    manifest_rule_paths_ = std::move(rule_paths);
    mod_plan_resolved_ = true;
}

void RuntimeHost::load_manifest_rules_if_present() {
    ensure_mod_resolution_plan();

    struct RuleJob {
        std::string               id;
        std::vector<std::wstring> files;
    };
    std::vector<RuleJob> jobs;
    {
        std::lock_guard<std::mutex> lk(mods_mu_);
        for (const auto& id : mod_resolution_.load_order) {
            const std::string low_id = to_lower_ascii(id);
            auto rit = manifest_rule_paths_.find(low_id);
            if (rit == manifest_rule_paths_.end() || rit->second.empty()) continue;
            jobs.push_back(RuleJob{id, rit->second});
        }
    }

    auto split_json_array = [](std::string_view arr) -> std::vector<std::string> {
        std::vector<std::string> out;
        size_t i = 0;
        fc::json::detail::skip_ws(arr, i);
        if (i >= arr.size() || arr[i] != '[') return out;
        ++i;
        while (i < arr.size()) {
            fc::json::detail::skip_ws(arr, i);
            if (i < arr.size() && arr[i] == ']') break;
            std::string elem;
            if (!fc::json::detail::skip_value(arr, i, elem)) break;
            out.push_back(std::move(elem));
            fc::json::detail::skip_ws(arr, i);
            if (i < arr.size() && arr[i] == ',') ++i;
            else break;
        }
        return out;
    };

    auto parse_vec3 = [&](std::string_view obj, std::string_view key, float out3[3]) -> bool {
        std::string raw;
        if (!fc::json::extract_raw_param(obj, key, raw)) return false;
        const auto elems = split_json_array(raw);
        if (elems.size() != 3u) return false;
        for (size_t k = 0; k < 3u; ++k) {
            out3[k] = static_cast<float>(std::strtod(elems[k].c_str(), nullptr));
        }
        return true;
    };

    for (const auto& job : jobs) {
        size_t world_added = 0;
        size_t asset_added = 0;
        for (const auto& file_path : job.files) {
            std::ifstream ifs(std::filesystem::path(file_path), std::ios::binary);
            if (!ifs) continue;
            std::ostringstream ss;
            ss << ifs.rdbuf();
            const std::string raw = ss.str();

            std::string w_arr;
            if (fc::json::extract_raw_param(raw, "world_rules", w_arr)) {
                for (const auto& elem : split_json_array(w_arr)) {
                    fc::bf1::factory::WorldRule wr{};
                    std::string act = "delete";
                    fc::json::extract_string_param(elem, "action", act);
                    act = to_lower_ascii(act);
                    if (act == "replace" || act == "replace_mesh") wr.action = fc::bf1::factory::RuleAction::ReplaceMesh;
                    else if (act == "move") wr.action = fc::bf1::factory::RuleAction::Move;
                    else if (act == "disable_collision") wr.action = fc::bf1::factory::RuleAction::DisableCollision;
                    else wr.action = fc::bf1::factory::RuleAction::Delete;

                    fc::json::extract_string_param(elem, "entity_class", wr.entity_class);
                    if (wr.entity_class.empty()) wr.entity_class = "*";
                    fc::json::extract_string_param(elem, "match_asset", wr.match_asset);
                    fc::json::extract_string_param(elem, "replace_asset", wr.replace_asset);

                    double rad = 0.0;
                    if (parse_vec3(elem, "center", wr.center) && fc::json::extract_double_param(elem, "radius", rad) && rad > 0.0) {
                        wr.has_bounds = true;
                        wr.radius = static_cast<float>(rad);
                    }
                    wr.has_offset = parse_vec3(elem, "offset", wr.offset);
                    wr.has_target_pos = parse_vec3(elem, "target_pos", wr.target_pos);
                    world_composer_.add_rule(std::move(wr));
                    ++world_added;
                }
            }

            std::string a_arr;
            if (fc::json::extract_raw_param(raw, "asset_rules", a_arr)) {
                for (const auto& elem : split_json_array(a_arr)) {
                    std::string kind_str = "replace_weapon";
                    fc::json::extract_string_param(elem, "kind", kind_str);
                    fc::bf1::assets::AssetRuleKind kind{};
                    if (!fc::bf1::assets::AssetComposer::parse_rule_kind(kind_str, kind)) continue;

                    fc::bf1::assets::AssetRule ar{};
                    ar.kind = kind;
                    fc::json::extract_string_param(elem, "match", ar.match);
                    fc::json::extract_string_param(elem, "view", ar.view);
                    if (ar.view.empty()) ar.view = "both";
                    fc::json::extract_string_param(elem, "target", ar.target_mesh);
                    if (ar.target_mesh.empty()) continue;
                    double idx_d = -1.0;
                    if (fc::json::extract_double_param(elem, "index", idx_d)) {
                        ar.part_index = static_cast<int32_t>(idx_d);
                    }
                    fc::json::extract_bool_param(elem, "allow_cross_type", ar.allow_cross_type);
                    asset_composer_.add_rule(std::move(ar));
                    ++asset_added;
                }
            }
        }
        if (world_added > 0 || asset_added > 0) {
            fc::log::info("modhost", "auto-loaded declarative rules from manifest mod", {
                {"id", job.id},
                {"world_rules", std::to_string(world_added)},
                {"asset_rules", std::to_string(asset_added)}
            });
        }
    }
}

void RuntimeHost::load_manifest_mods_for_stage(const std::string& target_stage) {
    ensure_mod_resolution_plan();

    const std::string stage_low = to_lower_ascii(target_stage);

    struct LoadJob {
        std::string  id;
        std::wstring dll_path;
        int32_t      load_order = -1;
    };
    std::vector<LoadJob> jobs;
    {
        std::lock_guard<std::mutex> lk(mods_mu_);
        for (const auto& id : mod_resolution_.load_order) {
            const std::string low_id = to_lower_ascii(id);
            const auto* st = static_cast<const fc::conflict::ResolvedModState*>(nullptr);
            for (const auto& m : mod_resolution_.mods) {
                if (to_lower_ascii(m.id) == low_id) {
                    st = &m;
                    break;
                }
            }
            if (!st || st->state != fc::conflict::LifecycleState::Active) continue;
            if (to_lower_ascii(st->load_stage) != stage_low) continue;
            auto pit = manifest_dll_paths_.find(low_id);
            if (pit == manifest_dll_paths_.end() || pit->second.empty()) continue;
            jobs.push_back(LoadJob{st->id, pit->second, st->load_order});
        }
    }

    for (const auto& job : jobs) {
        std::string loaded_name;
        std::string err;
        FcResult init_rc = FC_OK;
        if (!load_mod(job.dll_path, loaded_name, err, job.id, &init_rc)) {
            fc::log::warn("modhost", "failed to load manifest mod", {
                {"id", job.id},
                {"stage", stage_low},
                {"order", std::to_string(job.load_order)},
                {"rc", std::to_string(static_cast<int>(init_rc))},
                {"path", fc::pe::wide_to_utf8(job.dll_path)},
                {"error", err}
            });
            std::lock_guard<std::mutex> lk(mods_mu_);
            for (auto& m : mod_resolution_.mods) {
                if (to_lower_ascii(m.id) == to_lower_ascii(job.id)) {
                    if (init_rc == FC_ERR_CONFLICT) {
                        m.state = fc::conflict::LifecycleState::ConflictBlocked;
                    } else if (init_rc == FC_ERR_YIELDED) {
                        m.state = fc::conflict::LifecycleState::Yielded;
                    } else {
                        m.state = fc::conflict::LifecycleState::Failed;
                    }
                    m.reason = err;
                    break;
                }
            }
        } else {
            fc::log::info("modhost", "loaded manifest mod (topological order)", {
                {"id", job.id},
                {"stage", stage_low},
                {"order", std::to_string(job.load_order)},
                {"name", loaded_name}
            });
        }
    }

    // External Byte Integrity Audit after this stage finishes loading
    const auto audit_diags = resource_registry_.audit_managed_hooks();
    for (const auto& ad : audit_diags) {
        fc::log::warn("modhost", "external hook byte integrity audit failure", {
            {"stage", stage_low},
            {"owner", ad.mod_a},
            {"resource", ad.resource},
            {"detail", ad.message}
        });
    }

    {
        std::lock_guard<std::mutex> lk(mods_mu_);
        mod_stage_completed_ = stage_low;
    }
}

fc::conflict::ResolutionResult RuntimeHost::build_merged_diagnostics_snapshot() {
    ensure_mod_resolution_plan();
    fc::conflict::ResolutionResult snap;
    {
        std::lock_guard<std::mutex> lk(mods_mu_);
        snap = mod_resolution_;
    }

    for (auto& m : snap.mods) {
        fc::core::RuntimeStateOverride ov{};
        if (resource_registry_.get_mod_runtime_state(m.id, ov)) {
            m.state = ov.state;
            if (!ov.reason.empty()) m.reason = ov.reason;
        }
        const auto rt_claims = resource_registry_.claims_for_mod(m.id);
        for (const auto& c : rt_claims) {
            if (std::find(m.claimed_resources.begin(), m.claimed_resources.end(), c) == m.claimed_resources.end()) {
                m.claimed_resources.push_back(c);
            }
        }
    }

    const auto rt_diags = resource_registry_.runtime_diagnostics();
    snap.diagnostics.insert(snap.diagnostics.end(), rt_diags.begin(), rt_diags.end());
    return snap;
}

void RuntimeHost::load_local_mods_if_present() {
    std::error_code ec;
    const std::filesystem::path local_dir =
        std::filesystem::path(runtime_dir_) / L".." / L"tools" / L"local" / L"local_mods";
    if (!std::filesystem::exists(local_dir, ec) || !std::filesystem::is_directory(local_dir, ec)) {
        return;
    }

    std::vector<std::filesystem::path> dlls;
    for (const auto& entry : std::filesystem::directory_iterator(local_dir, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        const std::string ext = to_lower_ascii(fc::pe::wide_to_utf8(entry.path().extension().wstring()));
        if (ext == ".dll") {
            dlls.push_back(entry.path());
        }
    }
    std::sort(dlls.begin(), dlls.end());

    for (const auto& dll : dlls) {
        std::string loaded_name;
        std::string err;
        if (!load_mod(dll.wstring(), loaded_name, err)) {
            fc::log::warn("modhost", "failed to auto-load local mod", {
                {"path", fc::pe::wide_to_utf8(dll.wstring())},
                {"error", err}
            });
        }
    }
}

void RuntimeHost::register_ipc_methods() {
    ipc_server_.register_method("ping", [](const std::string&, std::string& out_res, std::string&) {
        out_res = "{\"pong\":true,\"version\":" + fc::json::quote(kRuntimeVersion) +
                  ",\"pid\":" + std::to_string(GetCurrentProcessId()) + "}";
        return true;
    });

    ipc_server_.register_method("get_mod_diagnostics", [this](const std::string&, std::string& out_res, std::string&) {
        const auto snap = build_merged_diagnostics_snapshot();
        std::string stage;
        {
            std::lock_guard<std::mutex> lk(mods_mu_);
            stage = mod_stage_completed_;
        }
        out_res = fc::conflict::format_diagnostics_json(snap, stage);
        return true;
    });

    ipc_server_.register_method("status", [this](const std::string&, std::string& out_res, std::string&) {
        size_t mod_count = 0;
        {
            std::lock_guard<std::mutex> mlk(mods_mu_);
            mod_count = loaded_mods_.size();
        }
        std::lock_guard<std::mutex> lk(state_mu_);
        out_res = "{"
            "\"version\":" + fc::json::quote(kRuntimeVersion) + ","
            "\"pid\":" + std::to_string(GetCurrentProcessId()) + ","
            "\"module\":" + fc::json::quote(host_fingerprint_.module_name) + ","
            "\"module_path\":" + fc::json::quote(host_fingerprint_.file_path_utf8) + ","
            "\"file_size\":" + std::to_string(host_fingerprint_.file_size) + ","
            "\"sha256\":" + fc::json::quote(host_fingerprint_.sha256_hex) + ","
            "\"time_date_stamp\":" + fc::json::hex_u64(host_fingerprint_.time_date_stamp) + ","
            "\"image_base\":" + fc::json::hex_u64(host_fingerprint_.image_base) + ","
            "\"size_of_image\":" + fc::json::hex_u64(host_fingerprint_.size_of_image) + ","
            "\"active_hooks\":" + std::to_string(hook_hub_.active_target_count()) + ","
            "\"loaded_mods\":" + std::to_string(mod_count) + ","
            "\"rtti_probed\":" + std::string(rtti_probed_ ? "true" : "false") + ","
            "\"rtti_type_count\":" + std::to_string(rtti_catalog_.types.size()) + ","
            "\"first_type_info_ptr_rva\":" + fc::json::hex_u64(rtti_catalog_.discovery.first_type_info_ptr_rva) + ","
            "\"log_path\":" + fc::json::quote(fc::pe::wide_to_utf8(fc::log::Logger::instance().log_path())) +
            "}";
        return true;
    });

    ipc_server_.register_method("probe_rtti", [this](const std::string&, std::string& out_res, std::string& err) {
        fc::pe::ModuleFingerprint fp_copy;
        {
            std::lock_guard<std::mutex> lk(state_mu_);
            fp_copy = host_fingerprint_;
        }

        fc::bf1::rtti::TypeInfoCatalog cat;
        const bool ok = fc::bf1::rtti::discover_and_build_catalog(fp_copy, cat);
        {
            std::lock_guard<std::mutex> lk(state_mu_);
            rtti_probed_ = true;
            if (ok) {
                rtti_catalog_ = std::move(cat);
            }
        }

        if (!ok) {
            err = "FirstTypeInfo discovery failed (host process may not be unpacked BF1)";
            return false;
        }

        std::lock_guard<std::mutex> lk(state_mu_);
        const bool has_soldier = rtti_catalog_.find_by_name("ClientSoldierEntity") != nullptr;
        const bool has_vehicle = rtti_catalog_.find_by_name("ClientVehicleEntity") != nullptr;
        const bool has_static  = rtti_catalog_.find_by_name("StaticModelGroupEntityData") != nullptr;
        const bool has_weapon  = rtti_catalog_.find_by_name("SoldierWeaponUnlockAsset") != nullptr;

        out_res = "{"
            "\"found\":true,"
            "\"method\":" + fc::json::quote(rtti_catalog_.discovery.method) + ","
            "\"type_count\":" + std::to_string(rtti_catalog_.types.size()) + ","
            "\"first_type_info_va\":" + fc::json::hex_u64(rtti_catalog_.discovery.first_type_info_va) + ","
            "\"first_type_info_ptr_rva\":" + fc::json::hex_u64(rtti_catalog_.discovery.first_type_info_ptr_rva) + ","
            "\"code_ref_count\":" + std::to_string(rtti_catalog_.discovery.code_refs.size()) + ","
            "\"key_classes\":{"
                "\"ClientSoldierEntity\":" + std::string(has_soldier ? "true" : "false") + ","
                "\"ClientVehicleEntity\":" + std::string(has_vehicle ? "true" : "false") + ","
                "\"StaticModelGroupEntityData\":" + std::string(has_static ? "true" : "false") + ","
                "\"SoldierWeaponUnlockAsset\":" + std::string(has_weapon ? "true" : "false") +
            "}"
            "}";
        return true;
    });

    ipc_server_.register_method("dump_typeinfo", [this](const std::string& params, std::string& out_res, std::string& err) {
        std::string custom_path;
        fc::json::extract_string_param(params, "output", custom_path);

        std::wstring out_wpath = custom_path.empty()
            ? (std::filesystem::path(runtime_dir_) / L"dumps" / L"bf1_typeinfo.json").wstring()
            : fc::pe::utf8_to_wide(custom_path);

        bool need_probe = false;
        fc::pe::ModuleFingerprint fp_copy;
        {
            std::lock_guard<std::mutex> lk(state_mu_);
            fp_copy = host_fingerprint_;
            need_probe = rtti_catalog_.types.empty();
        }

        if (need_probe) {
            fc::bf1::rtti::TypeInfoCatalog cat;
            if (!fc::bf1::rtti::discover_and_build_catalog(fp_copy, cat)) {
                err = "FirstTypeInfo discovery failed; nothing to dump";
                return false;
            }
            std::lock_guard<std::mutex> lk(state_mu_);
            rtti_probed_ = true;
            rtti_catalog_ = std::move(cat);
        }

        bool dumped = false;
        size_t count = 0;
        {
            std::lock_guard<std::mutex> lk(state_mu_);
            dumped = fc::bf1::rtti::dump_catalog_to_json(rtti_catalog_, &host_fingerprint_, out_wpath);
            count = rtti_catalog_.types.size();
        }

        if (!dumped) {
            err = "Failed to write JSON dump file";
            return false;
        }

        const std::string path_utf8 = fc::pe::wide_to_utf8(out_wpath);
        fc::log::info("typeinfo", "dumped TypeInfo catalog to JSON", {
            {"path", path_utf8},
            {"count", std::to_string(count)}
        });

        out_res = "{\"dumped\":true,\"type_count\":" + std::to_string(count) +
                  ",\"path\":" + fc::json::quote(path_utf8) + "}";
        return true;
    });

    ipc_server_.register_method("world_status", [this](const std::string&, std::string& out_res, std::string&) {
        const auto ws = world_service_.read_world_status();
        const auto cam_st = camera_controller_.get_status();
        char fov_buf[32]{};
        std::snprintf(fov_buf, sizeof(fov_buf), "%.4f", ws.camera.fov_y_rad * 57.2957795f);

        out_res = "{"
            "\"ready\":" + std::string(ws.singletons_resolved ? "true" : "false") + ","
            "\"camera_hooked\":" + std::string(cam_st.render_hooked ? "true" : "false") + ","
            "\"world_view_hooked\":" + std::string(cam_st.world_view_hooked ? "true" : "false") + ","
            "\"hooked_frames\":" + std::to_string(cam_st.hooked_frames) + ","
            "\"level_name\":" + fc::json::quote(ws.level_name) + ","
            "\"screen\":[" + std::to_string(ws.screen_width) + "," + std::to_string(ws.screen_height) + "],"
            "\"client_game_context\":" + fc::json::hex_u64(ws.client_game_context_va) + ","
            "\"client_level\":" + fc::json::hex_u64(ws.client_level_va) + ","
            "\"client_game_world\":" + fc::json::hex_u64(ws.client_game_world_va) + ","
            "\"client_player_manager\":" + fc::json::hex_u64(ws.client_player_manager_va) + ","
            "\"game_renderer\":" + fc::json::hex_u64(ws.game_renderer_va) + ","
            "\"dx_renderer\":" + fc::json::hex_u64(ws.dx_renderer_va) + ","
            "\"ray_caster\":" + fc::json::hex_u64(ws.ray_caster_va) + ","
            "\"camera\":{"
                "\"valid\":" + std::string(ws.camera.valid ? "true" : "false") + ","
                "\"pos\":" + fmt_vec3(ws.camera.pos) + ","
                "\"forward\":" + fmt_vec3(ws.camera.forward) + ","
                "\"fov_deg\":" + std::string(fov_buf) +
            "}"
            "}";
        return true;
    });

    ipc_server_.register_method("list_entities", [this](const std::string& params, std::string& out_res, std::string& err) {
        if (!world_service_.is_ready() || !camera_controller_.is_hooked()) {
            err = "WorldService or engine frame hook is not active";
            return false;
        }

        std::string class_name = "ClientSoldierEntity";
        fc::json::extract_string_param(params, "class", class_name);
        double max_d = 128.0;
        fc::json::extract_double_param(params, "max", max_d);
        const size_t max_n = static_cast<size_t>(max_d < 1.0 ? 1.0 : (max_d > 1024.0 ? 1024.0 : max_d));

        // Ensure RTTI catalog is built so we can look up ClassInfo* by name.
        {
            bool need_rtti = false;
            fc::pe::ModuleFingerprint fp_copy;
            {
                std::lock_guard<std::mutex> lk(state_mu_);
                need_rtti = rtti_catalog_.types.empty();
                fp_copy = host_fingerprint_;
            }
            if (need_rtti) {
                fc::bf1::rtti::TypeInfoCatalog cat;
                if (fc::bf1::rtti::discover_and_build_catalog(fp_copy, cat)) {
                    std::lock_guard<std::mutex> lk(state_mu_);
                    rtti_probed_ = true;
                    rtti_catalog_ = std::move(cat);
                }
            }
        }

        // Enqueue strictly on engine thread!
        auto fut = ipc_server_.engine_queue().enqueue([this, class_name, max_n]() {
            std::lock_guard<std::mutex> lk(state_mu_);
            return world_service_.enumerate_entities_on_engine_thread(rtti_catalog_, class_name, max_n);
        });

        if (fut.wait_for(std::chrono::seconds(3)) != std::future_status::ready) {
            err = "Timed out waiting for engine frame tick to drain entity query";
            return false;
        }

        const auto entities = fut.get();
        std::ostringstream oss;
        oss << "{\"class\":" << fc::json::quote(class_name)
            << ",\"count\":" << entities.size() << ",\"entities\":[";
        for (size_t i = 0; i < entities.size(); ++i) {
            const auto& e = entities[i];
            char hbuf[64]{};
            std::snprintf(hbuf, sizeof(hbuf), "\"health\":%.1f,\"max_health\":%.1f,\"alive\":%s",
                          e.health, e.max_health, e.alive ? "true" : "false");
            oss << (i == 0 ? "" : ",")
                << "{\"va\":" << fc::json::hex_u64(e.entity_va)
                << ",\"type\":" << fc::json::quote(e.type_name)
                << ",\"data_va\":" << fc::json::hex_u64(e.entity_data_va)
                << ",\"data_type\":" << fc::json::quote(e.data_type_name)
                << ",\"asset\":" << fc::json::quote(e.asset_name)
                << ",\"has_pos\":" << (e.has_transform ? "true" : "false")
                << ",\"pos\":" << fmt_vec3(e.position)
                << "," << hbuf
                << "}";
        }
        oss << "]}";
        out_res = oss.str();
        return true;
    });

    ipc_server_.register_method("raycast", [this](const std::string& params, std::string& out_res, std::string& err) {
        if (!world_service_.is_ready() || !camera_controller_.is_hooked()) {
            err = "WorldService or engine frame hook is not active";
            return false;
        }

        double max_dist = 500.0;
        double flags_d = 16.0;
        fc::json::extract_double_param(params, "max_distance", max_dist);
        fc::json::extract_double_param(params, "flags", flags_d);

        double fx = 0.0, fy = 0.0, fz = 0.0, tx = 0.0, ty = 0.0, tz = 0.0;
        const bool has_explicit =
            fc::json::extract_double_param(params, "from_x", fx) &&
            fc::json::extract_double_param(params, "from_y", fy) &&
            fc::json::extract_double_param(params, "from_z", fz) &&
            fc::json::extract_double_param(params, "to_x", tx) &&
            fc::json::extract_double_param(params, "to_y", ty) &&
            fc::json::extract_double_param(params, "to_z", tz);

        auto fut = ipc_server_.engine_queue().enqueue([this, has_explicit, fx, fy, fz, tx, ty, tz, max_dist, flags_d]() {
            if (has_explicit) {
                float f[3] = {static_cast<float>(fx), static_cast<float>(fy), static_cast<float>(fz)};
                float t[3] = {static_cast<float>(tx), static_cast<float>(ty), static_cast<float>(tz)};
                return world_service_.raycast_on_engine_thread(f, t, static_cast<int32_t>(flags_d));
            }
            return world_service_.raycast_from_camera_on_engine_thread(
                static_cast<float>(max_dist), static_cast<int32_t>(flags_d));
        });

        if (fut.wait_for(std::chrono::seconds(3)) != std::future_status::ready) {
            err = "Timed out waiting for engine frame tick to execute PhysicsRayQuery";
            return false;
        }

        const auto rc = fut.get();
        char dist_buf[32]{};
        std::snprintf(dist_buf, sizeof(dist_buf), "%.4f", rc.distance);
        out_res = "{"
            "\"ok\":" + std::string(rc.ok ? "true" : "false") + ","
            "\"hit\":" + std::string(rc.hit ? "true" : "false") + ","
            "\"from\":" + fmt_vec3(rc.from) + ","
            "\"to\":" + fmt_vec3(rc.to) + ","
            "\"hit_pos\":" + fmt_vec3(rc.hit_pos) + ","
            "\"hit_normal\":" + fmt_vec3(rc.hit_normal) + ","
            "\"distance\":" + std::string(dist_buf) + ","
            "\"rigid_body\":" + fc::json::hex_u64(rc.rigid_body_va) + ","
            "\"entity\":" + fc::json::hex_u64(rc.entity_va) + ","
            "\"entity_type\":" + fc::json::quote(rc.entity_type_name) + ","
            "\"entity_data\":" + fc::json::quote(rc.entity_data_name) +
            "}";
        return true;
    });

    ipc_server_.register_method("inspect_nearby", [this](const std::string& params, std::string& out_res, std::string& err) {
        if (!world_service_.is_ready() || !camera_controller_.is_hooked()) {
            err = "WorldService or engine frame hook is not active";
            return false;
        }
        if (!ensure_rtti_catalog()) {
            err = "Failed to initialize RTTI catalog";
            return false;
        }

        double radius = 25.0;
        double max_d = 48.0;
        bool include_smg = true;
        fc::json::extract_double_param(params, "radius", radius);
        fc::json::extract_double_param(params, "max", max_d);
        fc::json::extract_bool_param(params, "include_smg", include_smg);

        double ox = 0.0, oy = 0.0, oz = 0.0;
        bool has_origin =
            fc::json::extract_double_param(params, "x", ox) &&
            fc::json::extract_double_param(params, "y", oy) &&
            fc::json::extract_double_param(params, "z", oz);
        if (!has_origin) {
            const auto cam = world_service_.read_camera_snapshot();
            ox = cam.pos[0]; oy = cam.pos[1]; oz = cam.pos[2];
        }

        const size_t max_n = static_cast<size_t>(std::clamp(max_d, 1.0, 256.0));
        auto fut = ipc_server_.engine_queue().enqueue([this, ox, oy, oz, radius, include_smg, max_n]() {
            float origin[3] = {static_cast<float>(ox), static_cast<float>(oy), static_cast<float>(oz)};
            std::lock_guard<std::mutex> lk(state_mu_);
            return world_composer_.inspect_nearby_on_engine_thread(
                rtti_catalog_, origin, static_cast<float>(radius), include_smg, max_n);
        });

        if (fut.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
            err = "Timed out waiting for engine frame tick to inspect nearby objects";
            return false;
        }

        const auto items = fut.get();
        std::ostringstream oss;
        oss << "{\"count\":" << items.size() << ",\"objects\":[";
        for (size_t i = 0; i < items.size(); ++i) {
            const auto& o = items[i];
            char dbuf[32]{};
            std::snprintf(dbuf, sizeof(dbuf), "%.2f", o.distance);
            oss << (i == 0 ? "" : ",")
                << "{\"va\":" << fc::json::hex_u64(o.entity_va)
                << ",\"class\":" << fc::json::quote(o.entity_class)
                << ",\"asset\":" << fc::json::quote(o.asset_name)
                << ",\"pos\":" << fmt_vec3(o.pos)
                << ",\"distance\":" << dbuf
                << ",\"active\":" << (o.active ? "true" : "false")
                << ",\"has_physics\":" << (o.has_physics ? "true" : "false")
                << ",\"physics_in_world\":" << (o.physics_in_world ? "true" : "false")
                << ",\"mesh_model\":" << fc::json::hex_u64(o.mesh_model_va)
                << ",\"group_index\":" << o.group_index
                << "}";
        }
        oss << "]}";
        out_res = oss.str();
        return true;
    });

    ipc_server_.register_method("list_loaded_meshes", [this](const std::string& params, std::string& out_res, std::string& err) {
        if (!world_service_.is_ready() || !camera_controller_.is_hooked()) {
            err = "WorldService or engine frame hook is not active";
            return false;
        }
        if (!ensure_rtti_catalog()) {
            err = "Failed to initialize RTTI catalog";
            return false;
        }

        std::string filter;
        double max_d = 128.0;
        fc::json::extract_string_param(params, "filter", filter);
        fc::json::extract_double_param(params, "max", max_d);
        const size_t max_n = static_cast<size_t>(std::clamp(max_d, 1.0, 512.0));

        auto fut = ipc_server_.engine_queue().enqueue([this, filter, max_n]() {
            std::lock_guard<std::mutex> lk(state_mu_);
            return world_composer_.list_loaded_meshes_on_engine_thread(rtti_catalog_, filter, max_n);
        });

        if (fut.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
            err = "Timed out listing loaded meshes";
            return false;
        }

        const auto list = fut.get();
        std::ostringstream oss;
        oss << "{\"count\":" << list.size() << ",\"meshes\":[";
        for (size_t i = 0; i < list.size(); ++i) {
            const auto& m = list[i];
            oss << (i == 0 ? "" : ",")
                << "{\"asset\":" << fc::json::quote(m.asset_name)
                << ",\"class\":" << fc::json::quote(m.entity_class)
                << ",\"mesh_model\":" << fc::json::hex_u64(m.mesh_model_va)
                << ",\"mesh_asset\":" << fc::json::hex_u64(m.mesh_asset_va)
                << ",\"instances\":" << m.instance_count
                << "}";
        }
        oss << "]}";
        out_res = oss.str();
        return true;
    });

    ipc_server_.register_method("world_rule_add", [this](const std::string& params, std::string& out_res, std::string& err) {
        std::string action_str = "delete";
        fc::json::extract_string_param(params, "action", action_str);
        fc::bf1::factory::RuleAction act{};
        if (!fc::bf1::factory::WorldComposer::parse_action(action_str, act)) {
            err = "Invalid action (expected: delete | replace_mesh | move | disable_collision)";
            return false;
        }

        fc::bf1::factory::WorldRule rule{};
        rule.action = act;
        fc::json::extract_string_param(params, "class", rule.entity_class);
        if (rule.entity_class.empty()) rule.entity_class = "*";
        fc::json::extract_string_param(params, "match_asset", rule.match_asset);
        fc::json::extract_string_param(params, "replace_asset", rule.replace_asset);

        if (rule.action == fc::bf1::factory::RuleAction::ReplaceMesh && rule.replace_asset.empty()) {
            err = "replace_mesh rule requires non-empty replace_asset";
            return false;
        }

        double cx = 0.0, cy = 0.0, cz = 0.0, rad = 0.0;
        if (fc::json::extract_double_param(params, "x", cx) &&
            fc::json::extract_double_param(params, "y", cy) &&
            fc::json::extract_double_param(params, "z", cz) &&
            fc::json::extract_double_param(params, "radius", rad) && rad > 0.0) {
            rule.has_bounds = true;
            rule.center[0] = static_cast<float>(cx);
            rule.center[1] = static_cast<float>(cy);
            rule.center[2] = static_cast<float>(cz);
            rule.radius = static_cast<float>(rad);
        }

        double dx = 0.0, dy = 0.0, dz = 0.0;
        if (fc::json::extract_double_param(params, "dx", dx) |
            fc::json::extract_double_param(params, "dy", dy) |
            fc::json::extract_double_param(params, "dz", dz)) {
            rule.has_offset = true;
            rule.offset[0] = static_cast<float>(dx);
            rule.offset[1] = static_cast<float>(dy);
            rule.offset[2] = static_cast<float>(dz);
        }

        double tx = 0.0, ty = 0.0, tz = 0.0;
        if (fc::json::extract_double_param(params, "to_x", tx) &&
            fc::json::extract_double_param(params, "to_y", ty) &&
            fc::json::extract_double_param(params, "to_z", tz)) {
            rule.has_target_pos = true;
            rule.target_pos[0] = static_cast<float>(tx);
            rule.target_pos[1] = static_cast<float>(ty);
            rule.target_pos[2] = static_cast<float>(tz);
        }

        const uint64_t rule_id = world_composer_.add_rule(std::move(rule));

        bool apply_now = true;
        fc::json::extract_bool_param(params, "apply_now", apply_now);

        fc::bf1::factory::ApplyRulesSummary sum{};
        if (apply_now && world_service_.is_ready() && camera_controller_.is_hooked() && ensure_rtti_catalog()) {
            auto fut = ipc_server_.engine_queue().enqueue([this]() {
                std::lock_guard<std::mutex> lk(state_mu_);
                return world_composer_.apply_rules_on_engine_thread(rtti_catalog_);
            });
            if (fut.wait_for(std::chrono::seconds(5)) == std::future_status::ready) {
                sum = fut.get();
            }
        }

        out_res = "{"
            "\"rule_id\":" + std::to_string(rule_id) + ","
            "\"matched\":" + std::to_string(sum.entities_matched) + ","
            "\"deleted\":" + std::to_string(sum.entities_deleted) + ","
            "\"replaced\":" + std::to_string(sum.entities_replaced) + ","
            "\"moved\":" + std::to_string(sum.entities_moved) + ","
            "\"collision_disabled\":" + std::to_string(sum.entities_collision_disabled) + ","
            "\"bundle_misses\":" + std::to_string(sum.bundle_misses) +
            "}";
        return true;
    });

    ipc_server_.register_method("world_rule_list", [this](const std::string&, std::string& out_res, std::string&) {
        const auto rules = world_composer_.list_rules();
        std::ostringstream oss;
        oss << "{\"count\":" << rules.size()
            << ",\"mutated_entities\":" << world_composer_.mutated_count()
            << ",\"rules\":[";
        for (size_t i = 0; i < rules.size(); ++i) {
            const auto& r = rules[i];
            oss << (i == 0 ? "" : ",")
                << "{\"id\":" << r.id
                << ",\"action\":" << fc::json::quote(fc::bf1::factory::WorldComposer::action_to_string(r.action))
                << ",\"class\":" << fc::json::quote(r.entity_class)
                << ",\"match_asset\":" << fc::json::quote(r.match_asset)
                << ",\"replace_asset\":" << fc::json::quote(r.replace_asset)
                << ",\"has_bounds\":" << (r.has_bounds ? "true" : "false")
                << "}";
        }
        oss << "]}";
        out_res = oss.str();
        return true;
    });

    ipc_server_.register_method("world_apply_rules", [this](const std::string&, std::string& out_res, std::string& err) {
        if (!world_service_.is_ready() || !camera_controller_.is_hooked()) {
            err = "WorldService or engine frame hook is not active";
            return false;
        }
        if (!ensure_rtti_catalog()) {
            err = "Failed to initialize RTTI catalog";
            return false;
        }
        auto fut = ipc_server_.engine_queue().enqueue([this]() {
            std::lock_guard<std::mutex> lk(state_mu_);
            return world_composer_.apply_rules_on_engine_thread(rtti_catalog_);
        });
        if (fut.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
            err = "Timed out applying WorldComposer rules";
            return false;
        }
        const auto sum = fut.get();
        out_res = "{"
            "\"rules\":" + std::to_string(sum.rules_evaluated) + ","
            "\"matched\":" + std::to_string(sum.entities_matched) + ","
            "\"deleted\":" + std::to_string(sum.entities_deleted) + ","
            "\"replaced\":" + std::to_string(sum.entities_replaced) + ","
            "\"moved\":" + std::to_string(sum.entities_moved) + ","
            "\"collision_disabled\":" + std::to_string(sum.entities_collision_disabled) + ","
            "\"bundle_misses\":" + std::to_string(sum.bundle_misses) +
            "}";
        return true;
    });

    ipc_server_.register_method("world_restore", [this](const std::string& params, std::string& out_res, std::string& err) {
        bool clear_rules = false;
        fc::json::extract_bool_param(params, "clear_rules", clear_rules);
        if (clear_rules) {
            world_composer_.clear_rules();
        }
        uint32_t restored = 0;
        if (world_service_.is_ready() && camera_controller_.is_hooked()) {
            auto fut = ipc_server_.engine_queue().enqueue([this]() {
                return world_composer_.restore_all_on_engine_thread();
            });
            if (fut.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
                err = "Timed out restoring mutated entities";
                return false;
            }
            restored = fut.get();
        }
        out_res = "{\"restored\":" + std::to_string(restored) +
                  ",\"rules_cleared\":" + std::string(clear_rules ? "true" : "false") + "}";
        return true;
    });

    ipc_server_.register_method("camera_status", [this](const std::string&, std::string& out_res, std::string&) {
        const auto st = camera_controller_.get_status();
        char fov_buf[32]{};
        std::snprintf(fov_buf, sizeof(fov_buf), "%.2f", st.override_pose.fov_deg);
        out_res = "{"
            "\"render_hooked\":" + std::string(st.render_hooked ? "true" : "false") + ","
            "\"world_view_hooked\":" + std::string(st.world_view_hooked ? "true" : "false") + ","
            "\"override_active\":" + std::string(st.override_active ? "true" : "false") + ","
            "\"input_suppressed\":" + std::string(st.input_suppressed ? "true" : "false") + ","
            "\"hooked_frames\":" + std::to_string(st.hooked_frames) + ","
            "\"override_pos\":" + fmt_vec3(st.override_pose.pos) + ","
            "\"override_forward\":" + fmt_vec3(st.override_pose.forward) + ","
            "\"override_fov_deg\":" + std::string(fov_buf) +
            "}";
        return true;
    });

    ipc_server_.register_method("camera_override", [this](const std::string& params, std::string& out_res, std::string& err) {
        if (!camera_controller_.is_hooked()) {
            err = "GameRenderer frame hook is not active";
            return false;
        }

        FcCameraPose cur{};
        cur.struct_size = static_cast<uint32_t>(sizeof(FcCameraPose));
        cur.abi_version = FC_SDK_ABI_VERSION;
        camera_controller_.get_current_camera_pose(cur);

        double x = cur.pos[0], y = cur.pos[1], z = cur.pos[2];
        double yaw = std::atan2(static_cast<double>(cur.forward[0]), static_cast<double>(-cur.forward[2]));
        double pitch = std::asin(std::clamp(static_cast<double>(cur.forward[1]), -0.999, 0.999));
        double fov = cur.fov_deg > 1.0f ? cur.fov_deg : 70.0;
        fc::json::extract_double_param(params, "x", x);
        fc::json::extract_double_param(params, "y", y);
        fc::json::extract_double_param(params, "z", z);
        fc::json::extract_double_param(params, "yaw", yaw);
        fc::json::extract_double_param(params, "pitch", pitch);
        fc::json::extract_double_param(params, "fov", fov);

        float pos[3] = {static_cast<float>(x), static_cast<float>(y), static_cast<float>(z)};
        FcCameraPose pose{};
        build_pose_from_yaw_pitch(pos, static_cast<float>(yaw), static_cast<float>(pitch), static_cast<float>(fov), pose);
        camera_controller_.set_camera_override(pose);

        bool suppress = false;
        if (fc::json::extract_bool_param(params, "suppress_input", suppress)) {
            camera_controller_.set_input_suppressed(suppress);
        }

        out_res = "{\"override_active\":true,\"pos\":" + fmt_vec3(pose.pos) + "}";
        return true;
    });

    ipc_server_.register_method("camera_clear", [this](const std::string&, std::string& out_res, std::string&) {
        camera_controller_.clear_camera_override();
        camera_controller_.set_input_suppressed(false);
        out_res = "{\"override_active\":false}";
        return true;
    });

    ipc_server_.register_method("list_mods", [this](const std::string&, std::string& out_res, std::string&) {
        std::lock_guard<std::mutex> lk(mods_mu_);
        std::ostringstream oss;
        oss << "{\"count\":" << loaded_mods_.size() << ",\"mods\":[";
        for (size_t i = 0; i < loaded_mods_.size(); ++i) {
            oss << (i == 0 ? "" : ",")
                << "{\"name\":" << fc::json::quote(loaded_mods_[i].name)
                << ",\"path\":" << fc::json::quote(fc::pe::wide_to_utf8(loaded_mods_[i].path))
                << "}";
        }
        oss << "]}";
        out_res = oss.str();
        return true;
    });

    ipc_server_.register_method("load_mod", [this](const std::string& params, std::string& out_res, std::string& err) {
        std::string path_utf8;
        if (!fc::json::extract_string_param(params, "path", path_utf8) || path_utf8.empty()) {
            err = "Missing required string param: path";
            return false;
        }
        std::string loaded_name;
        if (!load_mod(fc::pe::utf8_to_wide(path_utf8), loaded_name, err)) {
            return false;
        }
        out_res = "{\"loaded\":true,\"name\":" + fc::json::quote(loaded_name) + "}";
        return true;
    });

    ipc_server_.register_method("unload_mod", [this](const std::string& params, std::string& out_res, std::string& err) {
        std::string name;
        if (!fc::json::extract_string_param(params, "name", name) || name.empty()) {
            err = "Missing required string param: name";
            return false;
        }
        if (!unload_mod(name, err)) {
            return false;
        }
        out_res = "{\"unloaded\":true,\"name\":" + fc::json::quote(name) + "}";
        return true;
    });

    // ---- M3 AssetComposer IPC commands ----
    ipc_server_.register_method("asset_list_meshes", [this](const std::string& params, std::string& out_res, std::string& err) {
        if (!asset_composer_.is_ready() || !camera_controller_.is_hooked()) {
            err = "AssetComposer or GameRenderer hook not ready";
            return false;
        }
        std::string filter;
        fc::json::extract_string_param(params, "filter", filter);
        double max_d = 100.0;
        fc::json::extract_double_param(params, "max", max_d);
        int64_t max_n = static_cast<int64_t>(max_d);
        if (max_n <= 0 || max_n > 2000) max_n = 100;

        auto fut = ipc_server_.engine_queue().enqueue([this, filter, max_n]() {
            return asset_composer_.list_loaded_meshes_on_engine_thread(filter, static_cast<size_t>(max_n));
        });
        if (fut.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
            err = "Engine thread timeout";
            return false;
        }
        const auto meshes = fut.get();
        std::ostringstream oss;
        oss << "{\"count\":" << meshes.size() << ",\"meshes\":[";
        for (size_t i = 0; i < meshes.size(); ++i) {
            const auto& m = meshes[i];
            char ms_hex[32]{}, var_hex[32]{}, hash_hex[16]{};
            std::snprintf(ms_hex, sizeof(ms_hex), "0x%llX", static_cast<unsigned long long>(m.mesh_set_va));
            std::snprintf(var_hex, sizeof(var_hex), "0x%llX", static_cast<unsigned long long>(m.variation_va));
            std::snprintf(hash_hex, sizeof(hash_hex), "0x%08X", m.name_hash);
            oss << (i == 0 ? "" : ",")
                << "{\"name\":" << fc::json::quote(m.name)
                << ",\"mesh_set\":" << fc::json::quote(ms_hex)
                << ",\"variation\":" << fc::json::quote(var_hex)
                << ",\"hash\":" << fc::json::quote(hash_hex)
                << ",\"mesh_type\":" << fc::json::quote(fc::bf1::assets::AssetComposer::mesh_type_to_string(m.mesh_type))
                << ",\"bones\":" << m.bone_count
                << ",\"lods\":" << m.lod_count
                << "}";
        }
        oss << "]}";
        out_res = oss.str();
        return true;
    });

    ipc_server_.register_method("asset_inspect_soldier", [this](const std::string&, std::string& out_res, std::string& err) {
        if (!asset_composer_.is_ready() || !camera_controller_.is_hooked() || !ensure_rtti_catalog()) {
            err = "AssetComposer/RTTI/hook not ready";
            return false;
        }
        auto fut = ipc_server_.engine_queue().enqueue([this]() {
            fc::bf1::assets::SoldierAssetsSnapshot snap{};
            std::lock_guard<std::mutex> lk(state_mu_);
            const bool ok = asset_composer_.inspect_soldier_on_engine_thread(rtti_catalog_, snap);
            return std::make_pair(ok, std::move(snap));
        });
        if (fut.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
            err = "Engine thread timeout";
            return false;
        }
        auto [ok, snap] = fut.get();
        if (!ok) {
            err = "No deployed ClientSoldierEntity found";
            return false;
        }
        auto hex = [](uintptr_t v) {
            char b[32]{};
            std::snprintf(b, sizeof(b), "0x%llX", static_cast<unsigned long long>(v));
            return std::string(b);
        };
        std::ostringstream oss;
        oss << "{\"soldier\":" << fc::json::quote(hex(snap.soldier_va))
            << ",\"active_weapon\":" << fc::json::quote(hex(snap.active_weapon_va))
            << ",\"customization\":" << fc::json::quote(hex(snap.customization_va))
            << ",\"part_count\":" << snap.part_count
            << ",\"part_capacity\":" << snap.part_capacity
            << ",\"parts\":[";
        for (size_t i = 0; i < snap.parts.size(); ++i) {
            const auto& p = snap.parts[i];
            oss << (i == 0 ? "" : ",")
                << "{\"index\":" << p.index
                << ",\"asset\":" << fc::json::quote(p.asset_name)
                << ",\"mesh\":" << fc::json::quote(p.mesh_name)
                << ",\"mesh_set\":" << fc::json::quote(hex(p.mesh_set_va))
                << ",\"variation\":" << fc::json::quote(hex(p.variation_va))
                << ",\"mesh_type\":" << fc::json::quote(fc::bf1::assets::AssetComposer::mesh_type_to_string(p.mesh_type))
                << ",\"bones\":" << p.bone_count
                << ",\"handle\":" << p.mesh_handle
                << "}";
        }
        oss << "],\"weapons\":[";
        for (size_t i = 0; i < snap.weapons.size(); ++i) {
            const auto& w = snap.weapons[i];
            oss << (i == 0 ? "" : ",")
                << "{\"va\":" << fc::json::quote(hex(w.weapon_va))
                << ",\"active\":" << (w.is_active ? "true" : "false")
                << ",\"name\":" << fc::json::quote(w.name)
                << ",\"blueprint\":" << fc::json::quote(w.blueprint)
                << ",\"slots_1p\":[";
            for (size_t j = 0; j < w.entries_1p.size(); ++j) {
                const auto& s = w.entries_1p[j];
                oss << (j == 0 ? "" : ",")
                    << "{\"mesh\":" << fc::json::quote(s.mesh_name)
                    << ",\"mesh_set\":" << fc::json::quote(hex(s.mesh_set_0))
                    << ",\"variation\":" << fc::json::quote(hex(s.variation_0))
                    << ",\"bones\":" << s.bone_count
                    << "}";
            }
            oss << "],\"slots_3p\":[";
            for (size_t j = 0; j < w.entries_3p.size(); ++j) {
                const auto& s = w.entries_3p[j];
                oss << (j == 0 ? "" : ",")
                    << "{\"mesh\":" << fc::json::quote(s.mesh_name)
                    << ",\"mesh_set\":" << fc::json::quote(hex(s.mesh_set_0))
                    << ",\"variation\":" << fc::json::quote(hex(s.variation_0))
                    << ",\"bones\":" << s.bone_count
                    << "}";
            }
            oss << "]}";
        }
        oss << "]}";
        out_res = oss.str();
        return true;
    });

    ipc_server_.register_method("asset_replace_weapon", [this](const std::string& params, std::string& out_res, std::string& err) {
        if (!asset_composer_.is_ready() || !camera_controller_.is_hooked() || !ensure_rtti_catalog()) {
            err = "AssetComposer/RTTI/hook not ready";
            return false;
        }
        std::string weapon = "active";
        std::string view = "both";
        std::string target;
        bool allow_cross_type = false;
        fc::json::extract_string_param(params, "weapon", weapon);
        fc::json::extract_string_param(params, "view", view);
        if (!fc::json::extract_string_param(params, "target", target) || target.empty()) {
            err = "Missing required string param: target";
            return false;
        }
        fc::json::extract_bool_param(params, "allow_cross_type", allow_cross_type);

        auto fut = ipc_server_.engine_queue().enqueue([this, weapon, view, target, allow_cross_type]() {
            struct Res { bool ok = false; uint32_t mutated = 0; std::string resolved; std::string err; } r;
            std::lock_guard<std::mutex> lk(state_mu_);
            r.ok = asset_composer_.replace_weapon_on_engine_thread(
                rtti_catalog_, weapon, view, target, allow_cross_type, r.mutated, r.resolved, r.err);
            return r;
        });
        if (fut.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
            err = "Engine thread timeout";
            return false;
        }
        auto r = fut.get();
        if (!r.ok) {
            err = r.err;
            return false;
        }
        out_res = "{\"replaced\":true,\"slots_mutated\":" + std::to_string(r.mutated) +
                  ",\"resolved_mesh\":" + fc::json::quote(r.resolved) + "}";
        return true;
    });

    ipc_server_.register_method("asset_replace_soldier_part", [this](const std::string& params, std::string& out_res, std::string& err) {
        if (!asset_composer_.is_ready() || !camera_controller_.is_hooked() || !ensure_rtti_catalog()) {
            err = "AssetComposer/RTTI/hook not ready";
            return false;
        }
        std::string match;
        std::string target;
        int64_t idx64 = -1;
        bool allow_cross_type = false;
        fc::json::extract_string_param(params, "match", match);
        double idx_d = -1.0;
        if (fc::json::extract_double_param(params, "index", idx_d)) {
            idx64 = static_cast<int64_t>(idx_d);
        }
        if (!fc::json::extract_string_param(params, "target", target) || target.empty()) {
            err = "Missing required string param: target";
            return false;
        }
        if (match.empty() && idx64 < 0) {
            err = "Requires match substring or non-negative index";
            return false;
        }
        fc::json::extract_bool_param(params, "allow_cross_type", allow_cross_type);

        auto fut = ipc_server_.engine_queue().enqueue([this, match, idx64, target, allow_cross_type]() {
            struct Res { bool ok = false; uint32_t mutated = 0; std::string resolved; std::string err; } r;
            std::lock_guard<std::mutex> lk(state_mu_);
            r.ok = asset_composer_.replace_soldier_part_on_engine_thread(
                rtti_catalog_, match, static_cast<int32_t>(idx64), target, allow_cross_type, r.mutated, r.resolved, r.err);
            return r;
        });
        if (fut.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
            err = "Engine thread timeout";
            return false;
        }
        auto r = fut.get();
        if (!r.ok) {
            err = r.err;
            return false;
        }
        out_res = "{\"replaced\":true,\"parts_mutated\":" + std::to_string(r.mutated) +
                  ",\"resolved_mesh\":" + fc::json::quote(r.resolved) + "}";
        return true;
    });

    ipc_server_.register_method("asset_add_soldier_part", [this](const std::string& params, std::string& out_res, std::string& err) {
        if (!asset_composer_.is_ready() || !camera_controller_.is_hooked() || !ensure_rtti_catalog()) {
            err = "AssetComposer/RTTI/hook not ready";
            return false;
        }
        std::string target;
        bool allow_cross_type = false;
        if (!fc::json::extract_string_param(params, "target", target) || target.empty()) {
            err = "Missing required string param: target";
            return false;
        }
        fc::json::extract_bool_param(params, "allow_cross_type", allow_cross_type);

        auto fut = ipc_server_.engine_queue().enqueue([this, target, allow_cross_type]() {
            struct Res { bool ok = false; uint32_t idx = 0; std::string resolved; std::string err; } r;
            std::lock_guard<std::mutex> lk(state_mu_);
            r.ok = asset_composer_.add_soldier_part_on_engine_thread(
                rtti_catalog_, target, allow_cross_type, r.idx, r.resolved, r.err);
            return r;
        });
        if (fut.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
            err = "Engine thread timeout";
            return false;
        }
        auto r = fut.get();
        if (!r.ok) {
            err = r.err;
            return false;
        }
        out_res = "{\"added\":true,\"new_index\":" + std::to_string(r.idx) +
                  ",\"resolved_mesh\":" + fc::json::quote(r.resolved) + "}";
        return true;
    });

    ipc_server_.register_method("asset_restore", [this](const std::string&, std::string& out_res, std::string& err) {
        if (!camera_controller_.is_hooked()) {
            err = "GameRenderer hook not ready";
            return false;
        }
        auto fut = ipc_server_.engine_queue().enqueue([this]() {
            return asset_composer_.restore_all_on_engine_thread();
        });
        if (fut.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
            err = "Engine thread timeout";
            return false;
        }
        out_res = "{\"restored\":" + std::to_string(fut.get()) + "}";
        return true;
    });

    // ---- M3-L2 SuperBundle & On-Demand Bundle Loading IPC commands ----
    ipc_server_.register_method("asset_list_superbundles", [this](const std::string& params, std::string& out_res, std::string& err) {
        if (!asset_composer_.is_bundle_loader_ready()) {
            err = "ResourceManager bundle loader not resolved";
            return false;
        }
        std::string filter;
        fc::json::extract_string_param(params, "filter", filter);
        const auto sbs = asset_composer_.list_registered_superbundles(filter);
        std::ostringstream oss;
        oss << "{\"count\":" << sbs.size() << ",\"superbundles\":[";
        for (size_t i = 0; i < sbs.size(); ++i) {
            oss << (i == 0 ? "" : ",") << fc::json::quote(sbs[i]);
        }
        oss << "]}";
        out_res = oss.str();
        return true;
    });

    ipc_server_.register_method("asset_list_mounted_superbundles", [this](const std::string&, std::string& out_res, std::string& err) {
        if (!asset_composer_.is_bundle_loader_ready()) {
            err = "ResourceManager bundle loader not resolved";
            return false;
        }
        const auto sbs = asset_composer_.list_mounted_superbundles();
        std::ostringstream oss;
        oss << "{\"count\":" << sbs.size() << ",\"mounted\":[";
        for (size_t i = 0; i < sbs.size(); ++i) {
            oss << (i == 0 ? "" : ",") << fc::json::quote(sbs[i]);
        }
        oss << "]}";
        out_res = oss.str();
        return true;
    });

    ipc_server_.register_method("asset_mount_superbundle", [this](const std::string& params, std::string& out_res, std::string& err) {
        if (!asset_composer_.is_bundle_loader_ready()) {
            err = "ResourceManager bundle loader not resolved";
            return false;
        }
        std::string name;
        if (!fc::json::extract_string_param(params, "name", name) || name.empty()) {
            err = "Missing required string param: name";
            return false;
        }
        if (!asset_composer_.mount_superbundle(name, err)) {
            return false;
        }
        out_res = "{\"mounted\":true,\"name\":" + fc::json::quote(name) + "}";
        return true;
    });

    ipc_server_.register_method("asset_load_bundle", [this](const std::string& params, std::string& out_res, std::string& err) {
        if (!asset_composer_.is_bundle_loader_ready()) {
            err = "ResourceManager bundle loader not resolved";
            return false;
        }
        std::string bundle;
        if (!fc::json::extract_string_param(params, "bundle", bundle) || bundle.empty()) {
            err = "Missing required string param: bundle";
            return false;
        }
        double comp_d = 3.0; // Default to Comp[3] ("Game") which owns the level heap allocator
        fc::json::extract_double_param(params, "compartment", comp_d);
        double timeout_d = 15000.0;
        fc::json::extract_double_param(params, "timeout_ms", timeout_d);
        if (timeout_d < 500.0 || timeout_d > 60000.0) timeout_d = 15000.0;
        bool allow_level_bundle = false;
        fc::json::extract_bool_param(params, "allow_level_bundle", allow_level_bundle);

        uint32_t ticket = 0;
        bool completed = false;
        if (!asset_composer_.load_bundle_blocking(
                bundle,
                static_cast<uint16_t>(comp_d),
                static_cast<uint32_t>(timeout_d),
                allow_level_bundle,
                ticket,
                completed,
                err)) {
            return false;
        }
        out_res = "{\"loaded\":true,\"completed\":" + std::string(completed ? "true" : "false") +
                  ",\"ticket\":" + std::to_string(ticket) +
                  ",\"bundle\":" + fc::json::quote(bundle) + "}";
        return true;
    });

    ipc_server_.register_method("asset_rule_add", [this](const std::string& params, std::string& out_res, std::string& err) {
        std::string kind_str;
        fc::bf1::assets::AssetRuleKind kind{};
        if (!fc::json::extract_string_param(params, "kind", kind_str) ||
            !fc::bf1::assets::AssetComposer::parse_rule_kind(kind_str, kind)) {
            err = "Invalid kind (expected: replace_weapon | replace_soldier_part | add_soldier_part)";
            return false;
        }
        fc::bf1::assets::AssetRule rule{};
        rule.kind = kind;
        fc::json::extract_string_param(params, "match", rule.match);
        fc::json::extract_string_param(params, "view", rule.view);
        if (rule.view.empty()) rule.view = "both";
        if (!fc::json::extract_string_param(params, "target", rule.target_mesh) || rule.target_mesh.empty()) {
            err = "Missing required string param: target";
            return false;
        }
        double idx_d = -1.0;
        if (fc::json::extract_double_param(params, "index", idx_d)) {
            rule.part_index = static_cast<int32_t>(idx_d);
        }
        fc::json::extract_bool_param(params, "allow_cross_type", rule.allow_cross_type);
        const uint64_t rule_id = asset_composer_.add_rule(std::move(rule));

        bool apply_now = true;
        fc::json::extract_bool_param(params, "apply_now", apply_now);
        fc::bf1::assets::AssetApplySummary sum{};
        if (apply_now && asset_composer_.is_ready() && camera_controller_.is_hooked() && ensure_rtti_catalog()) {
            auto fut = ipc_server_.engine_queue().enqueue([this]() {
                std::lock_guard<std::mutex> lk(state_mu_);
                return asset_composer_.apply_rules_on_engine_thread(rtti_catalog_);
            });
            if (fut.wait_for(std::chrono::seconds(5)) == std::future_status::ready) {
                sum = fut.get();
            }
        }
        out_res = "{\"rule_id\":" + std::to_string(rule_id) +
                  ",\"weapons_replaced\":" + std::to_string(sum.weapons_replaced) +
                  ",\"parts_replaced\":" + std::to_string(sum.parts_replaced) +
                  ",\"parts_added\":" + std::to_string(sum.parts_added) +
                  ",\"target_misses\":" + std::to_string(sum.target_misses) + "}";
        return true;
    });

    ipc_server_.register_method("asset_rule_list", [this](const std::string&, std::string& out_res, std::string&) {
        const auto rules = asset_composer_.list_rules();
        std::ostringstream oss;
        oss << "{\"count\":" << rules.size()
            << ",\"mutated\":" << asset_composer_.mutated_count()
            << ",\"rules\":[";
        for (size_t i = 0; i < rules.size(); ++i) {
            const auto& r = rules[i];
            oss << (i == 0 ? "" : ",")
                << "{\"id\":" << r.id
                << ",\"kind\":" << fc::json::quote(fc::bf1::assets::AssetComposer::rule_kind_to_string(r.kind))
                << ",\"match\":" << fc::json::quote(r.match)
                << ",\"view\":" << fc::json::quote(r.view)
                << ",\"target\":" << fc::json::quote(r.target_mesh)
                << "}";
        }
        oss << "]}";
        out_res = oss.str();
        return true;
    });

    ipc_server_.register_method("asset_rule_clear", [this](const std::string&, std::string& out_res, std::string&) {
        asset_composer_.clear_rules();
        out_res = "{\"cleared\":true}";
        return true;
    });

    ipc_server_.register_method("asset_apply_rules", [this](const std::string&, std::string& out_res, std::string& err) {
        if (!asset_composer_.is_ready() || !camera_controller_.is_hooked() || !ensure_rtti_catalog()) {
            err = "AssetComposer/RTTI/hook not ready";
            return false;
        }
        auto fut = ipc_server_.engine_queue().enqueue([this]() {
            std::lock_guard<std::mutex> lk(state_mu_);
            return asset_composer_.apply_rules_on_engine_thread(rtti_catalog_);
        });
        if (fut.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
            err = "Engine thread timeout";
            return false;
        }
        const auto sum = fut.get();
        out_res = "{\"weapons_replaced\":" + std::to_string(sum.weapons_replaced) +
                  ",\"parts_replaced\":" + std::to_string(sum.parts_replaced) +
                  ",\"parts_added\":" + std::to_string(sum.parts_added) +
                  ",\"target_misses\":" + std::to_string(sum.target_misses) + "}";
        return true;
    });

    ipc_server_.register_method("unload", [this](const std::string&, std::string& out_res, std::string&) {
        request_async_unload();
        out_res = "{\"unloading\":true}";
        return true;
    });
}

void RuntimeHost::shutdown_internal() {
    if (shutting_down_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    fc::log::info("runtime", "shutting down fc_runtime");
    ipc_server_.stop();

    // 0. Restore any live WorldComposer scene mutations on the engine thread while hooks are still ticking.
    if (composer_frame_cb_id_ != 0) {
        camera_controller_.unregister_frame_callback(composer_frame_cb_id_);
        composer_frame_cb_id_ = 0;
    }
    if ((world_composer_.mutated_count() > 0 || asset_composer_.mutated_count() > 0) && camera_controller_.is_hooked()) {
        auto fut = ipc_server_.engine_queue().enqueue([this]() {
            asset_composer_.restore_all_on_engine_thread();
            return world_composer_.restore_all_on_engine_thread();
        });
        fut.wait_for(std::chrono::seconds(2));
    }

    // 1. Notify all loaded C-ABI mods to clean up callbacks/overrides in reverse load order.
    std::vector<LoadedMod> mods_to_free;
    {
        std::lock_guard<std::mutex> lk(mods_mu_);
        mods_to_free.swap(loaded_mods_);
    }
    for (auto it = mods_to_free.rbegin(); it != mods_to_free.rend(); ++it) {
        if (it->shutdown_fn) {
            it->shutdown_fn();
        }
        resource_registry_.rollback_mod(it->manifest_id.empty() ? it->name : it->manifest_id);
    }

    // 2. Unhook engine hooks & centralized mod inline hooks before FreeLibrary.
    camera_controller_.shutdown();
    inline_hooks_.shutdown();
    resource_registry_.clear();

    // 3. Unmap mod DLLs in reverse order now that zero engine hooks can call into them.
    for (auto it = mods_to_free.rbegin(); it != mods_to_free.rend(); ++it) {
        if (it->handle) {
            FreeLibrary(it->handle);
            fc::log::info("modhost", "unloaded C-ABI mod on shutdown", {{"name", it->name}});
        }
    }

    restore_offline_lsx_iat();
    asset_composer_.shutdown();
    world_composer_.shutdown();
    world_service_.shutdown();
    hook_hub_.shutdown();
    fc::log::info("runtime", "fc_runtime shutdown complete");
    fc::log::Logger::instance().shutdown();
}

FcResult RuntimeHost::get_runtime_info(FcRuntimeInfo* out_info) {
    if (!out_info) return FC_ERR_INVALID_ARG;
    if (out_info->struct_size < sizeof(FcRuntimeInfo)) return FC_ERR_BUFFER_TOO_SMALL;
    if (!is_supported_abi_version(out_info->abi_version)) {
        return FC_ERR_ABI_MISMATCH;
    }

    std::lock_guard<std::mutex> lk(state_mu_);
    out_info->struct_size = static_cast<uint32_t>(sizeof(FcRuntimeInfo));
    out_info->abi_version = FC_SDK_ABI_VERSION;
    out_info->pid = GetCurrentProcessId();
    out_info->rtti_type_count = static_cast<uint32_t>(rtti_catalog_.types.size());
    out_info->module_base = host_fingerprint_.image_base;
    out_info->module_size = host_fingerprint_.size_of_image;
    out_info->ipc_running = ipc_server_.is_running() ? 1u : 0u;
    std::snprintf(out_info->version, sizeof(out_info->version), "%s", kRuntimeVersion);
    return FC_OK;
}

FcResult RuntimeHost::request_async_unload() {
    if (unload_requested_.exchange(true, std::memory_order_acq_rel)) {
        return FC_OK;
    }
    HANDLE hThread = CreateThread(nullptr, 0, &RuntimeHost::unload_thread_proc, this, 0, nullptr);
    if (!hThread) {
        return FC_ERR_INTERNAL;
    }
    CloseHandle(hThread);
    return FC_OK;
}

} // namespace fc

extern "C" {

FC_API FcResult fc_runtime_get_info(FcRuntimeInfo* out_info) {
    return fc::RuntimeHost::instance().get_runtime_info(out_info);
}

FC_API FcResult fc_runtime_request_unload(void) {
    return fc::RuntimeHost::instance().request_async_unload();
}

} // extern "C"
