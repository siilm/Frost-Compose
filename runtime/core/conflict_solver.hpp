#pragma once

#include "core/external_asset.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace fc::conflict {

constexpr int kRequiredManifestSchemaVersion = 4;
constexpr const char* kDefaultHostBuild      = "5161504";
constexpr const char* kDefaultHostProfile    = "bf1_no_drm_5161504";
constexpr const char* kDefaultRuntimeProfile = "standard";

enum class NetworkTier : uint32_t {
    VerifiedVisual = 0,
    ServerOnly     = 1,
    GameplayShared = 2,
    OpaqueCode     = 3
};

enum class AccessMode : uint32_t {
    Observe = 0,
    Layer   = 1,
    Lease   = 2,
    Replace = 3
};

enum class LifecycleState : uint32_t {
    Disabled         = 0,
    Active           = 1,
    Partial          = 2,
    Yielded          = 3,
    ConflictBlocked  = 4,
    Failed           = 5,
    OutdatedMod      = 6,
    AuditBlocked     = 7,
    IncompatibleHost = 8,
    ProfileSkipped   = 9,
    AssetMissing     = 10
};

enum class Severity : uint32_t {
    Info     = 0,
    Warning  = 1,
    Conflict = 2,
    Fatal    = 3
};

struct CapabilityClaim {
    std::string name;
    std::string mode = "layer";
    std::string note;
};

struct AssetEntry {
    std::string path;
    std::string kind = "overlay";
    std::string domain;
    std::string target;
};

struct NetworkManifest {
    bool                     present = false;
    std::string              side;
    std::string              scope;
    bool                     sync_config = false;
    std::vector<std::string> sync_fields;
};

struct ModConstraint {
    std::string mod;
    std::string version = "*";
    std::string reason;
};

struct CompatWaiver {
    std::string              mod;
    std::string              version = "*";
    std::vector<std::string> on;
    bool                     load_after = false;
    std::string              mode = "cooperate";
    std::string              note;
};

struct ModManifest {
    std::vector<std::string>                     startup_settings;
    int                                          schema_version = 1;
    std::string                                  id;
    std::string                                  name;
    std::string                                  version = "1.0.0";
    std::string                                  target_host_build;
    std::vector<std::string>                     target_host_profiles;
    std::vector<std::string>                     runtime_profiles = {"standard"};
    std::string                                  runtime_dll;
    std::string                                  config_file; /* Read-only defaults path inside mods/<id>/ */
    std::string                                  load_stage = "runtime";
    int32_t                                      priority = 0;
    bool                                         enabled_by_default = false;
    bool                                         enabled = false;
    NetworkManifest                              network;
    std::vector<std::string>                     rules;
    std::vector<AssetEntry>                      assets;
    std::vector<fc::assets::ExternalAssetDeclaration> external_assets;
    std::vector<CapabilityClaim>                 capabilities;
    std::vector<ModConstraint>                   depends;
    std::vector<ModConstraint>                   conflicts;
    std::vector<CompatWaiver>                    compatible_with;
    std::vector<std::string>                     load_after;
};

struct SolveOptions {
    bool                  force_launch = false;
    std::string           host_build = kDefaultHostBuild;
    std::string           host_profile = kDefaultHostProfile;
    std::string           runtime_profile = kDefaultRuntimeProfile;
    bool                  check_external_assets = false;
    std::filesystem::path shared_assets_root;
    std::filesystem::path moddata_root;
    std::filesystem::path default_mods_dir;
    std::filesystem::path verification_cache_root;
    fc::assets::AssetStoreReadLease* asset_lease = nullptr;
};

struct ResolvedModState {
    std::vector<std::pair<std::string, std::filesystem::path>> pinned_assets;
    std::string              id;
    std::string              version;
    std::string              load_stage = "runtime";
    int32_t                  priority = 0;
    int32_t                  load_order = -1;
    LifecycleState           state = LifecycleState::Disabled;
    NetworkTier              network_tier = NetworkTier::GameplayShared;
    std::string              package_sha256;
    bool                     has_gameplay_config = false;
    std::string              gameplay_config_sha256;
    bool                     has_shared_assets = false;
    std::string              shared_assets_sha256;
    std::string              yielded_to;
    std::string              reason;
    std::vector<std::string> claimed_resources;
};

struct Diagnostic {
    Severity    severity = Severity::Info;
    std::string kind;
    std::string mod_a;
    std::string mod_b;
    std::string resource;
    std::string action_taken;
    std::string message;
};

struct ResolutionResult {
    std::string                   network_slots; // Empty leaves process defaults intact.
    bool                          force_launched = false;
    std::string                   runtime_profile = kDefaultRuntimeProfile;
    std::vector<ResolvedModState> mods;
    std::vector<std::string>      load_order;
    std::vector<Diagnostic>       diagnostics;

    bool has_fatal_errors() const noexcept;
    bool has_semantic_conflicts() const noexcept;
    bool can_launch_normally() const noexcept;
    bool can_force_launch() const noexcept;
};

/* Helpers */
std::string to_lower_ascii(std::string_view s);
AccessMode  parse_access_mode(std::string_view mode);
const char* access_mode_to_string(AccessMode mode) noexcept;
const char* network_tier_to_string(NetworkTier tier) noexcept;
const char* lifecycle_state_to_string(LifecycleState state) noexcept;
const char* severity_to_string(Severity sev) noexcept;
bool        is_valid_runtime_profile(std::string_view profile);

std::string normalize_resource_key(std::string_view raw);
std::string build_asset_resource_key(std::string_view domain, std::string_view target);
int         compare_semver(std::string_view a, std::string_view b);
bool        matches_version_range(std::string_view actual_version, std::string_view constraint);

/* Parse mod.json (schema v4) into ModManifest. */
bool parse_mod_manifest_json(std::string_view json_text, ModManifest& out_manifest);

/* Extract automatic rule:* ResourceClaims from a declarative rules JSON file (World + Asset rules). */
bool extract_rule_claims_from_json(std::string_view rule_json, std::vector<CapabilityClaim>& out_claims);

/* Isomorphic static solver + Kahn topological sorter (mirrors ModConflictSolver.cs). */
ResolutionResult solve_mod_graph(const std::vector<ModManifest>& inputs, const SolveOptions& options);
ResolutionResult solve_mod_graph(const std::vector<ModManifest>& inputs, bool force_launch = false);

/* Serialize ResolutionResult into JSON suitable for IPC get_mod_diagnostics. */
std::string format_diagnostics_json(const ResolutionResult& res, std::string_view stage_completed);

} // namespace fc::conflict
