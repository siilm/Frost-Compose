#include "core/mod_audit.hpp"
#include "core/external_asset.hpp"
#include "core/mod_manager.hpp"
#include "core/mod_state.hpp"
#include "core/json_mini.hpp"

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <vector>

namespace fc::audit {

namespace {

std::string trim_ascii(std::string_view s) {
    size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return std::string(s.substr(b, e - b));
}

bool starts_with(std::string_view s, std::string_view prefix) {
    return s.size() >= prefix.size() && s.substr(0, prefix.size()) == prefix;
}

bool ends_with(std::string_view s, std::string_view suffix) {
    return s.size() >= suffix.size() && s.substr(s.size() - suffix.size()) == suffix;
}

std::string digest_to_hex(const uint8_t digest[32]) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(64, '0');
    for (int i = 0; i < 32; ++i) {
        out[i * 2]     = kHex[(digest[i] >> 4) & 0x0Fu];
        out[i * 2 + 1] = kHex[digest[i] & 0x0Fu];
    }
    return out;
}

std::string wide_to_utf8_local(const std::wstring& ws) {
    if (ws.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()),
                                      nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring utf8_to_wide_local(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string normalize_rel_posix_lower(const std::filesystem::path& rel) {
    std::string u8 = wide_to_utf8_local(rel.generic_wstring());
    for (char& c : u8) {
        if (c == '\\') c = '/';
        else if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    while (starts_with(u8, "./")) {
        u8.erase(0, 2);
    }
    return u8;
}

bool should_ignore_payload_file(std::string_view rel_lower) {
    return ends_with(rel_lower, ".pdb") ||
           ends_with(rel_lower, ".log") ||
           ends_with(rel_lower, ".tmp");
}

bool is_inside_dir(const std::filesystem::path& root, const std::filesystem::path& candidate) {
    std::error_code ec;
    const auto rel = std::filesystem::relative(candidate, root, ec);
    if (ec || rel.empty()) return false;
    const std::string r = normalize_rel_posix_lower(rel);
    return !r.empty() && r != ".." && !starts_with(r, "../");
}

class Sha256Hasher {
public:
    Sha256Hasher() = default;
    ~Sha256Hasher() { cleanup(); }

    bool init() {
        if (BCryptOpenAlgorithmProvider(&alg_, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) {
            return false;
        }
        DWORD obj_len = 0;
        DWORD got = 0;
        if (BCryptGetProperty(alg_, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&obj_len),
                              sizeof(obj_len), &got, 0) < 0) {
            cleanup();
            return false;
        }
        hash_obj_.resize(obj_len);
        if (BCryptCreateHash(alg_, &hash_, hash_obj_.data(), obj_len, nullptr, 0, 0) < 0) {
            cleanup();
            return false;
        }
        return true;
    }

    bool update(const void* data, size_t len) {
        if (len == 0) return true;
        if (!hash_) return false;
        const auto* p = static_cast<const uint8_t*>(data);
        size_t rem = len;
        while (rem > 0) {
            const ULONG chunk = static_cast<ULONG>((std::min)(rem, static_cast<size_t>(1u << 24)));
            if (BCryptHashData(hash_, const_cast<PUCHAR>(p), chunk, 0) < 0) {
                return false;
            }
            p += chunk;
            rem -= chunk;
        }
        return true;
    }

    bool finish(uint8_t out_digest[32]) {
        if (!hash_) return false;
        const NTSTATUS st = BCryptFinishHash(hash_, out_digest, 32, 0);
        cleanup();
        return st >= 0;
    }

private:
    void cleanup() {
        if (hash_) { BCryptDestroyHash(hash_); hash_ = nullptr; }
        if (alg_) { BCryptCloseAlgorithmProvider(alg_, 0); alg_ = nullptr; }
    }

    BCRYPT_ALG_HANDLE    alg_ = nullptr;
    BCRYPT_HASH_HANDLE   hash_ = nullptr;
    std::vector<uint8_t> hash_obj_;
};

} // namespace

bool is_valid_network_side(std::string_view side) {
    const std::string s = fc::conflict::to_lower_ascii(trim_ascii(side));
    return s == "both" || s == "client_only" || s == "server_only";
}

bool is_valid_network_scope(std::string_view scope) {
    const std::string s = fc::conflict::to_lower_ascii(trim_ascii(scope));
    return s == "visual_only" || s == "gameplay_shared" ||
           s == "server_logic" || s == "client_tool";
}

bool is_visual_safe_domain(std::string_view domain) {
    const std::string d = fc::conflict::to_lower_ascii(trim_ascii(domain));
    if (d.empty()) return false;
    return d == "asset.material" || starts_with(d, "asset.material.") ||
           d == "asset.texture"  || starts_with(d, "asset.texture.") ||
           d == "asset.mesh"     || starts_with(d, "asset.mesh.") ||
           d == "asset.audio"    || starts_with(d, "asset.audio.") ||
           d == "ui"             || starts_with(d, "ui.") ||
           d == "locale"         || starts_with(d, "locale.");
}

bool is_visual_safe_capability(const fc::conflict::CapabilityClaim& claim) {
    const std::string key = fc::conflict::normalize_resource_key(claim.name);
    const auto mode = fc::conflict::parse_access_mode(claim.mode);
    if (mode == fc::conflict::AccessMode::Observe) {
        return true;
    }
    if (starts_with(key, "rule:asset:")) {
        return true;
    }
    if (starts_with(key, "cap:bf1.asset.visual") ||
        starts_with(key, "cap:bf1.ui.") || key == "cap:bf1.ui" ||
        starts_with(key, "cap:bf1.locale.") || key == "cap:bf1.locale") {
        return true;
    }
    return false;
}

ModAuditResult audit_mod_manifest(const fc::conflict::ModManifest& mod) {
    ModAuditResult out{};

    // 1. Strict schema_version gate (no legacy fallback)
    if (mod.schema_version != fc::conflict::kRequiredManifestSchemaVersion) {
        out.ok = false;
        out.outdated = true;
        out.network_tier = fc::conflict::NetworkTier::GameplayShared;
        out.diagnostic_kind = "outdated_mod";
        out.reason = "mod.json schema_version=" + std::to_string(mod.schema_version) +
                     " is unsupported; current Frost Compose requires schema_version=" +
                     std::to_string(fc::conflict::kRequiredManifestSchemaVersion);
        return out;
    }

    if (!fc::state::is_valid_token(mod.id) || mod.id.size() > 63 || mod.version.size() > 31 ||
        (mod.load_stage != "early" && mod.load_stage != "runtime")) {
        out.ok = false;
        out.audit_violation = true;
        out.diagnostic_kind = "manifest_audit_violation";
        out.reason = "Invalid mod id, version length or load_stage";
        return out;
    }

    // 2. Validate host compatibility declarations (v4)
    const std::string target_build = trim_ascii(mod.target_host_build);
    if (!fc::assets::is_valid_asset_token(target_build)) {
        out.ok = false;
        out.audit_violation = true;
        out.network_tier = fc::conflict::NetworkTier::GameplayShared;
        out.diagnostic_kind = "manifest_audit_violation";
        out.reason = "mod.json v4 requires a valid target_host_build (e.g. \"5161504\")";
        return out;
    }

    const bool has_code = !trim_ascii(mod.runtime_dll).empty();
    if (has_code) {
        bool has_valid_profile = false;
        for (const auto& hp : mod.target_host_profiles) {
            if (fc::assets::is_valid_asset_token(trim_ascii(hp))) {
                has_valid_profile = true;
            } else {
                out.ok = false;
                out.audit_violation = true;
                out.network_tier = fc::conflict::NetworkTier::OpaqueCode;
                out.diagnostic_kind = "manifest_audit_violation";
                out.reason = "mod.json v4 target_host_profiles contains an invalid profile token";
                return out;
            }
        }
        if (!has_valid_profile) {
            out.ok = false;
            out.audit_violation = true;
            out.network_tier = fc::conflict::NetworkTier::OpaqueCode;
            out.diagnostic_kind = "manifest_audit_violation";
            out.reason = "native mods with runtime_dll must declare non-empty target_host_profiles[]";
            return out;
        }
    }

    // 3. Validate runtime_profiles
    if (mod.runtime_profiles.empty()) {
        out.ok = false;
        out.audit_violation = true;
        out.network_tier = fc::conflict::NetworkTier::GameplayShared;
        out.diagnostic_kind = "manifest_audit_violation";
        out.reason = "mod.json v4 runtime_profiles cannot be empty (allowed: standard, server)";
        return out;
    }
    for (const auto& rp : mod.runtime_profiles) {
        if (!fc::conflict::is_valid_runtime_profile(rp)) {
            out.ok = false;
            out.audit_violation = true;
            out.network_tier = fc::conflict::NetworkTier::GameplayShared;
            out.diagnostic_kind = "manifest_audit_violation";
            out.reason = "mod.json v4 runtime_profiles contains unsupported profile: " + rp;
            return out;
        }
    }

    // 4. Validate required network declaration
    const std::string side  = fc::conflict::to_lower_ascii(trim_ascii(mod.network.side));
    const std::string scope = fc::conflict::to_lower_ascii(trim_ascii(mod.network.scope));
    if (!mod.network.present || !is_valid_network_side(side) || !is_valid_network_scope(scope)) {
        out.ok = false;
        out.audit_violation = true;
        out.network_tier = fc::conflict::NetworkTier::GameplayShared;
        out.diagnostic_kind = "manifest_audit_violation";
        out.reason = "mod.json v4 requires a valid network object (side: both|client_only|server_only, "
                     "scope: visual_only|gameplay_shared|server_logic|client_tool)";
        return out;
    }

    // Expose an atomic BF1 allocation profile, never a mod-provided command line.
    const auto& settings = mod.startup_settings;
    if (!settings.empty() &&
        (!has_code || side != "both" || scope != "gameplay_shared" || settings.size() != 1 ||
         (settings.front() != "network_slots=70" && settings.front() != "network_slots=256"))) {
        out.ok = false;
        out.audit_violation = true;
        out.network_tier = fc::conflict::NetworkTier::GameplayShared;
        out.diagnostic_kind = "manifest_audit_violation";
        out.reason = "Invalid startup_settings or incompatible network declaration";
        return out;
    }

    // 5. Validate external_assets declarations
    std::set<std::string> seen_asset_ids;
    bool has_shared_external_asset = false;
    bool has_host_only_external_asset = false;
    for (const auto& ea : mod.external_assets) {
        const std::string aid = fc::conflict::to_lower_ascii(trim_ascii(ea.asset_id));
        const std::string sha = fc::conflict::to_lower_ascii(trim_ascii(ea.sha256));
        const std::string req_scope = fc::conflict::to_lower_ascii(trim_ascii(ea.required_scope));
        const std::string sync_pol = fc::conflict::to_lower_ascii(trim_ascii(ea.sync_policy));
        const std::string host_b = trim_ascii(ea.target_host_build);

        if (!fc::assets::is_valid_asset_token(aid) || !seen_asset_ids.insert(aid).second) {
            out.ok = false;
            out.audit_violation = true;
            out.diagnostic_kind = "manifest_audit_violation";
            out.reason = "external_assets contains invalid or duplicate asset_id";
            return out;
        }
        if (!fc::assets::is_valid_semver(ea.version) || ea.size == 0 ||
            !fc::assets::is_valid_sha256_hex(sha) ||
            !fc::assets::is_valid_asset_token(host_b) ||
            !fc::assets::is_valid_required_scope(req_scope) ||
            !fc::assets::is_valid_sync_policy(sync_pol) ||
            (sync_pol == "shared" && req_scope != "both")) {
            out.ok = false;
            out.audit_violation = true;
            out.diagnostic_kind = "manifest_audit_violation";
            out.reason = "external_assets[" + aid + "] has invalid version, 64-bit size, sha256, host build, required_scope, or sync_policy";
            return out;
        }
        if (sync_pol == "host_only") {
            if (req_scope != "server_only" || trim_ascii(ea.host_only_justification).empty()) {
                out.ok = false;
                out.audit_violation = true;
                out.diagnostic_kind = "manifest_audit_violation";
                out.reason = "external_assets[" + aid + "] with sync_policy=host_only requires required_scope=server_only and non-empty host_only_justification";
                return out;
            }
            has_host_only_external_asset = true;
        } else if (sync_pol == "shared") {
            has_shared_external_asset = true;
        }
    }

    // 6. Inspect objective payloads
    bool has_world_rule = false;
    bool has_non_visual_domain = false;
    bool has_gameplay_cap = false;
    bool has_missing_asset_domain = false;

    for (const auto& cap : mod.capabilities) {
        const std::string key = fc::conflict::normalize_resource_key(cap.name);
        if (starts_with(key, "rule:world:")) {
            has_world_rule = true;
        }
        if (!is_visual_safe_capability(cap)) {
            has_gameplay_cap = true;
        }
    }

    for (const auto& asset : mod.assets) {
        const std::string dom = fc::conflict::to_lower_ascii(trim_ascii(asset.domain));
        if (dom.empty()) {
            has_missing_asset_domain = true;
            has_non_visual_domain = true;
        } else if (!is_visual_safe_domain(dom)) {
            has_non_visual_domain = true;
            if (starts_with(dom, "world.")) {
                has_world_rule = true;
            }
        }
    }

    if (has_missing_asset_domain) {
        out.ok = false;
        out.audit_violation = true;
        out.network_tier = fc::conflict::NetworkTier::GameplayShared;
        out.diagnostic_kind = "manifest_audit_violation";
        out.reason = "mod.json v4 requires explicit assets[].domain (e.g. asset.material.1p, ui.locale, gameplay.data)";
        return out;
    }

    // 7. Fail-Fast cross-validation between declared scope/side and actual payloads
    if (scope == "visual_only") {
        if (has_code) {
            out.ok = false;
            out.audit_violation = true;
            out.network_tier = fc::conflict::NetworkTier::OpaqueCode;
            out.diagnostic_kind = "manifest_audit_violation";
            out.reason = "declared network.scope=visual_only but mod contains native runtime_dll";
            return out;
        }
        if (has_world_rule || has_non_visual_domain || has_gameplay_cap ||
            has_shared_external_asset || has_host_only_external_asset) {
            out.ok = false;
            out.audit_violation = true;
            out.network_tier = fc::conflict::NetworkTier::GameplayShared;
            out.diagnostic_kind = "manifest_audit_violation";
            out.reason = "declared network.scope=visual_only but payload touches world/physics/gameplay domain, capability, or synced external asset";
            return out;
        }
        if (side == "server_only") {
            out.ok = false;
            out.audit_violation = true;
            out.network_tier = fc::conflict::NetworkTier::ServerOnly;
            out.diagnostic_kind = "manifest_audit_violation";
            out.reason = "network.scope=visual_only cannot be combined with network.side=server_only";
            return out;
        }
        out.ok = true;
        out.network_tier = fc::conflict::NetworkTier::VerifiedVisual;
        return out;
    }

    if (side == "server_only") {
        if (has_world_rule || has_non_visual_domain || has_shared_external_asset) {
            out.ok = false;
            out.audit_violation = true;
            out.network_tier = fc::conflict::NetworkTier::GameplayShared;
            out.diagnostic_kind = "manifest_audit_violation";
            out.reason = "declared network.side=server_only but payload includes world/asset overlays or shared external assets requiring client sync";
            return out;
        }
        out.ok = true;
        out.network_tier = fc::conflict::NetworkTier::ServerOnly;
        return out;
    }

    if (scope == "client_tool") {
        if (has_world_rule || has_non_visual_domain || has_shared_external_asset || has_host_only_external_asset) {
            out.ok = false;
            out.audit_violation = true;
            out.network_tier = fc::conflict::NetworkTier::GameplayShared;
            out.diagnostic_kind = "manifest_audit_violation";
            out.reason = "declared network.scope=client_tool but payload touches world/gameplay assets";
            return out;
        }
        out.ok = true;
        out.network_tier = has_code
            ? fc::conflict::NetworkTier::OpaqueCode
            : fc::conflict::NetworkTier::VerifiedVisual;
        return out;
    }

    out.ok = true;
    if (scope == "server_logic" && side == "server_only") {
        out.network_tier = fc::conflict::NetworkTier::ServerOnly;
    } else if (scope == "gameplay_shared" || has_world_rule || has_non_visual_domain ||
               has_gameplay_cap || has_shared_external_asset) {
        out.network_tier = fc::conflict::NetworkTier::GameplayShared;
    } else if (has_code) {
        out.network_tier = fc::conflict::NetworkTier::OpaqueCode;
    } else {
        out.network_tier = fc::conflict::NetworkTier::GameplayShared;
    }
    return out;
}

bool sha256_buffer(const uint8_t* data, size_t len, uint8_t out_digest[32], std::string& out_hex) {
    Sha256Hasher hasher;
    if (!hasher.init()) return false;
    if (data && len > 0 && !hasher.update(data, len)) return false;
    if (!hasher.finish(out_digest)) return false;
    out_hex = digest_to_hex(out_digest);
    return true;
}

bool compute_mod_fingerprint(const std::wstring&              mod_dir_w,
                             const fc::conflict::ModManifest& mod,
                             const std::filesystem::path&     moddata_root,
                             ModFingerprintResult&            out) {
    out = ModFingerprintResult{};
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path root = fs::weakly_canonical(fs::path(mod_dir_w), ec);
    if (ec || !fs::exists(root, ec) || !fs::is_directory(root, ec)) {
        return false;
    }

    // Sorted map: normalized lowercase POSIX relative path -> absolute filesystem path
    std::map<std::string, fs::path> files;

    bool complete = true;
    auto add_file = [&](const fs::path& candidate) {
        std::error_code lec;
        const fs::path canon = fs::weakly_canonical(candidate, lec);
        if (lec || !fs::is_regular_file(canon, lec) || !is_inside_dir(root, canon)) {
            complete = false;
            return;
        }
        const fs::path rel = fs::relative(canon, root, lec);
        if (lec) { complete = false; return; }
        const std::string key = normalize_rel_posix_lower(rel);
        if (key.empty() || should_ignore_payload_file(key)) return;
        files[key] = canon;
    };

    // 1. Top-level immutable mod.json
    add_file(root / L"mod.json");

    // 2. Standard immutable payload subdirectories (including read-only defaults/)
    for (const wchar_t* sub : {L"defaults", L"runtime", L"rules", L"assets", L"ui"}) {
        const fs::path sub_dir = root / sub;
        if (!fs::exists(sub_dir, ec)) {
            if (ec) return false;
            continue;
        }
        if (!fs::is_directory(sub_dir, ec) || (GetFileAttributesW(sub_dir.c_str()) & FILE_ATTRIBUTE_REPARSE_POINT)) return false;
        for (fs::recursive_directory_iterator it(sub_dir, ec), end; it != end; it.increment(ec)) {
            if (ec || (GetFileAttributesW(it->path().c_str()) & FILE_ATTRIBUTE_REPARSE_POINT)) return false;
            if (it->is_regular_file(ec)) add_file(it->path());
            if (ec) return false;
        }
        if (ec) return false;
    }

    // 3. Explicitly referenced immutable payload files (runtime_dll, rules, assets, read-only config_file defaults)
    if (!trim_ascii(mod.runtime_dll).empty()) {
        add_file(root / utf8_to_wide_local(trim_ascii(mod.runtime_dll)));
    }
    for (const auto& r : mod.rules) {
        if (!trim_ascii(r).empty()) {
            add_file(root / utf8_to_wide_local(trim_ascii(r)));
        }
    }
    for (const auto& a : mod.assets) {
        if (!trim_ascii(a.path).empty()) {
            add_file(root / utf8_to_wide_local(trim_ascii(a.path)));
        }
    }
    if (!trim_ascii(mod.config_file).empty()) {
        add_file(root / utf8_to_wide_local(trim_ascii(mod.config_file)));
    }

    if (!complete || files.empty()) {
        return false;
    }

    Sha256Hasher hasher;
    if (!hasher.init()) return false;

    std::vector<uint8_t> buf(65536);
    for (const auto& kv : files) {
        const std::string& rel_key = kv.first;
        const fs::path& abs_path = kv.second;

        std::error_code sec;
        const uint64_t fsize = static_cast<uint64_t>(fs::file_size(abs_path, sec));
        if (sec) return false;

        if (!hasher.update(rel_key.data(), rel_key.size())) return false;
        const uint8_t nul = 0;
        if (!hasher.update(&nul, 1)) return false;

        uint8_t le_size[8]{};
        for (int b = 0; b < 8; ++b) {
            le_size[b] = static_cast<uint8_t>((fsize >> (b * 8)) & 0xFFu);
        }
        if (!hasher.update(le_size, 8)) return false;

        std::ifstream ifs(abs_path, std::ios::binary);
        if (!ifs.is_open()) return false;
        uint64_t total = 0;
        while (ifs) {
            ifs.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
            const std::streamsize n = ifs.gcount();
            total += static_cast<uint64_t>(n);
            if (n > 0 && !hasher.update(buf.data(), static_cast<size_t>(n))) {
                return false;
            }
        }
        if (ifs.bad() || total != fsize) return false;
    }

    if (!hasher.finish(out.package_sha256)) return false;
    out.package_sha256_hex = digest_to_hex(out.package_sha256);
    out.hashed_file_count = files.size();

    // 4. Effective GameplayConfigHash (canonicalized synced fields merged from defaults + moddata override)
    if (mod.network.sync_config) {
        std::string cfg_err;
        if (!fc::state::compute_effective_gameplay_config_hash(
                root, moddata_root, mod.id, mod.config_file, mod.network.sync_fields,
                out.has_gameplay_config, out.gameplay_config_sha256, out.gameplay_config_sha256_hex, cfg_err)) {
            return false;
        }
    }

    // Declaration digest; the solver separately requires successful content verification.
    if (!fc::assets::compute_shared_assets_snapshot_hash(
            mod.external_assets, out.has_shared_assets, out.shared_assets_sha256, out.shared_assets_sha256_hex)) {
        return false;
    }

    out.ok = true;
    return true;
}

bool compute_mod_fingerprint(const std::wstring&              mod_dir,
                             const fc::conflict::ModManifest& mod,
                             ModFingerprintResult&            out) {
    std::filesystem::path root;
    std::string err;
    if (!fc::state::default_moddata_root(root, err)) {
        return false;
    }
    return compute_mod_fingerprint(mod_dir, mod, root, out);
}

ModPlan resolve_installed_mods(const std::filesystem::path& mods_dir, const conflict::SolveOptions& options) {
    namespace fs = std::filesystem;
    ModPlan plan;
    auto fail = [&](const std::string& id, const std::string& reason) {
        plan.resolution.diagnostics.push_back({conflict::Severity::Fatal, "manifest_audit_violation", id,
                                               "", "", "blocked", reason});
    };
    auto read = [](const fs::path& path, std::string& text) {
        std::ifstream file(path, std::ios::binary);
        if (!file) return false;
        text.assign(std::istreambuf_iterator<char>(file), {});
        if (text.starts_with("\xef\xbb\xbf")) text.erase(0, 3);
        return !file.bad();
    };
    try {
        std::string error;
        if (!options.moddata_root.empty()) {
            plan.data_root = options.moddata_root;
        } else if (!state::default_moddata_root(plan.data_root, error)) {
            fail("", error);
            return plan;
        }
        std::vector<std::string> enabled_vec;
        bool explicit_list = false;
        if (!fc::modmgr::read_enabled_mods(mods_dir, enabled_vec, explicit_list, error,
                                           plan.data_root, options.default_mods_dir)) {
            fail("", error.empty() ? "Invalid enabled_mods.json" : error);
            return plan;
        }
        std::set<std::string> enabled(enabled_vec.begin(), enabled_vec.end());
        conflict::SolveOptions effective_options = options;
        effective_options.moddata_root = plan.data_root;
        if (effective_options.verification_cache_root.empty()) {
            effective_options.verification_cache_root = state::default_verification_cache_root(plan.data_root);
        }
        if (!fs::exists(mods_dir)) {
            plan.resolution = conflict::solve_mod_graph({}, effective_options);
            return plan;
        }
        for (const auto& entry : fs::directory_iterator(mods_dir)) {
            const auto& dir = entry.path();
            if (!entry.is_directory() || !fs::exists(dir / L"mod.json")) continue;
            const auto key = conflict::to_lower_ascii(wide_to_utf8_local(dir.filename().wstring()));
            std::string raw;
            conflict::ModManifest m;
            if ((GetFileAttributesW(dir.c_str()) & FILE_ATTRIBUTE_REPARSE_POINT) ||
                !read(dir / L"mod.json", raw) || !conflict::parse_mod_manifest_json(raw, m) ||
                !state::is_valid_token(m.id) || conflict::to_lower_ascii(m.id) != key ||
                !plan.dirs.emplace(key, dir.wstring()).second) {
                fail(key, "Invalid, duplicate or misplaced manifest: " + key);
                return plan;
            }
            m.enabled = explicit_list ? enabled.contains(key) : m.enabled_by_default;
            for (const auto& rel : m.rules) {
                const auto path = dir / utf8_to_wide_local(rel);
                if (!is_inside_dir(dir, path)) { fail(key, "Invalid rule path"); return plan; }
                if (read(path, raw)) conflict::extract_rule_claims_from_json(raw, m.capabilities);
            }
            plan.manifests.push_back(std::move(m));
        }
        plan.resolution = conflict::solve_mod_graph(plan.manifests, effective_options);
        for (auto& st : plan.resolution.mods) {
            if (st.state != conflict::LifecycleState::Active) continue;
            const auto key = conflict::to_lower_ascii(st.id);
            const auto it = std::find_if(plan.manifests.begin(), plan.manifests.end(), [&](const auto& m) {
                return conflict::to_lower_ascii(m.id) == key;
            });
            ModFingerprintResult fp;
            if (it == plan.manifests.end() || plan.data_root.empty() ||
                !compute_mod_fingerprint(plan.dirs.at(key), *it, plan.data_root, fp)) {
                st.state = conflict::LifecycleState::AuditBlocked;
                st.reason = "Cannot fingerprint installed payload or configuration: " + st.id;
                fail(st.id, st.reason);
                continue;
            }
            st.package_sha256 = fp.package_sha256_hex;
            st.has_gameplay_config = fp.has_gameplay_config;
            st.gameplay_config_sha256 = fp.gameplay_config_sha256_hex;
            plan.fingerprints.emplace(key, std::move(fp));
        }
    } catch (const std::exception& ex) {
        fail("", std::string("Mod discovery failed: ") + ex.what());
    }
    return plan;
}

} // namespace fc::audit
