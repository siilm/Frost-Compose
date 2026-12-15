#pragma once

#include "core/conflict_solver.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_map>

namespace fc::audit {

struct ModAuditResult {
    bool                         ok = true;
    bool                         outdated = false;
    bool                         audit_violation = false;
    fc::conflict::NetworkTier    network_tier = fc::conflict::NetworkTier::GameplayShared;
    std::string                  diagnostic_kind;
    std::string                  reason;
};

struct ModFingerprintResult {
    bool        ok = false;
    uint8_t     package_sha256[32]{};
    std::string package_sha256_hex;
    bool        has_gameplay_config = false;
    uint8_t     gameplay_config_sha256[32]{};
    std::string gameplay_config_sha256_hex;
    bool        has_shared_assets = false;
    uint8_t     shared_assets_sha256[32]{};
    std::string shared_assets_sha256_hex;
    size_t      hashed_file_count = 0;
};

struct ModPlan {
    conflict::ResolutionResult resolution;
    std::vector<conflict::ModManifest> manifests;
    std::unordered_map<std::string, ModFingerprintResult> fingerprints;
    std::unordered_map<std::string, std::wstring> dirs;
    std::filesystem::path data_root;
};

ModPlan resolve_installed_mods(const std::filesystem::path& mods_dir, const conflict::SolveOptions& options);

/* Pure, deterministic helpers (mirrored verbatim in C# ModAuditService.cs). */
bool is_valid_network_side(std::string_view side);
bool is_valid_network_scope(std::string_view scope);
bool is_visual_safe_domain(std::string_view domain);
bool is_visual_safe_capability(const fc::conflict::CapabilityClaim& claim);

/*
 * Objective payload auditor & Fail-Fast cross-checker (schema_version == 4):
 * - Enforces schema_version == 4, target_host_build, native target_host_profiles, runtime_profiles.
 * - Validates required manifest.network fields (side / scope) and external_assets declarations.
 * - Derives objective NetworkTier from actual payloads and rejects contradictory declarations.
 */
ModAuditResult audit_mod_manifest(const fc::conflict::ModManifest& mod);

// Deterministic SHA-256 package fingerprint + effective GameplayConfigHash + SharedAssetsHash:
// - PackageHash covers immutable payloads: mod.json, defaults/*, runtime/*, rules/*, assets/*, ui/*
//   plus any explicitly referenced runtime_dll / rules[] / assets[].path / read-only config_file inside mod_dir.
// - Excludes *.pdb, *.log, *.tmp and NEVER includes writable moddata/<id>/ state.
// - GameplayConfigHash (when network.sync_config == true) hashes canonicalized effective synchronized
//   fields merged from read-only defaults and externalized moddata/<id>/config/config.json.
// - SharedAssetsHash hashes declared external_assets with sync_policy == "shared".
bool compute_mod_fingerprint(const std::wstring&              mod_dir,
                             const fc::conflict::ModManifest& mod,
                             const std::filesystem::path&     moddata_root,
                             ModFingerprintResult&            out_result);

bool compute_mod_fingerprint(const std::wstring&              mod_dir,
                             const fc::conflict::ModManifest& mod,
                             ModFingerprintResult&            out_result);

bool sha256_buffer(const uint8_t* data, size_t len, uint8_t out_digest[32], std::string& out_hex);

} // namespace fc::audit
