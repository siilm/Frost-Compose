#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace fc::state {

enum class ModDataKind : uint32_t {
    Root      = 0,
    Config    = 1,
    Logs      = 2,
    Cache     = 3,
    Workspace = 4
};

enum class ConfigSaveStatus : uint32_t {
    Ok           = 0,
    InvalidArg   = 1,
    Conflict     = 2,
    IoError      = 3,
    ParseError   = 4
};

struct LoadedConfigState {
    bool        ok = false;
    bool        has_defaults = false;
    bool        has_override = false;
    uint64_t    revision = 0;
    std::string override_sha256;
    std::string effective_json;
    std::string override_json;
    std::string error;
};

struct SaveConfigResult {
    ConfigSaveStatus status = ConfigSaveStatus::IoError;
    uint64_t         revision = 0;
    std::string      override_sha256;
    std::string      error;
};

/* Validate safe mod / instance token (no path traversal, no reserved DOS names). */
bool is_valid_token(std::string_view token);

/* Default per-user writable root: %LOCALAPPDATA%/FrostCompose/moddata */
bool default_moddata_root(std::filesystem::path& out_root, std::string& out_error);

/*
 * Resolve (and optionally create) an externalized per-mod state directory.
 * Rejects reparse points / traversal and NEVER falls back to mods/ or game trees.
 */
bool resolve_mod_data_dir(const std::filesystem::path& moddata_root,
                          std::string_view             mod_id,
                          ModDataKind                  kind,
                          std::string_view             instance_id,
                          std::filesystem::path&       out_dir,
                          std::string&                 out_error,
                          bool                         create_if_missing = true);

/* Determine read-only default config file inside mods/<id>/ (empty path if none). */
std::filesystem::path resolve_readonly_default_config_path(const std::filesystem::path& mod_dir,
                                                           std::string_view             config_file);

/* Check whether a field name is excluded from GameplayConfigHash when sync_fields is omitted. */
bool is_non_sync_config_key(std::string_view key);

/*
 * Merge read-only default JSON object and user override JSON object deterministically.
 * Empty input strings are treated as empty JSON object "{}".
 */
bool merge_config_json(std::string_view default_json,
                       std::string_view override_json,
                       std::string&     out_merged_json,
                       std::string&     out_error);

/*
 * Extract synchronized gameplay fields and emit canonical compact UTF-8 JSON
 * (keys sorted lexicographically by raw UTF-8 code units, canonical numbers, no whitespace).
 */
bool canonicalize_sync_config_json(std::string_view                effective_json,
                                   const std::vector<std::string>& sync_fields,
                                   std::string&                    out_canonical_json,
                                   std::string&                    out_error);

/*
 * Compute GameplayConfigHash over effective (defaults + override) synchronized fields.
 * Never mutates mods/<id>/; reads defaults read-only and override from moddata/<id>/config/config.json.
 */
bool compute_effective_gameplay_config_hash(const std::filesystem::path&    mod_dir,
                                            const std::filesystem::path&    moddata_root,
                                            std::string_view                mod_id,
                                            std::string_view                config_file,
                                            const std::vector<std::string>& sync_fields,
                                            bool&                           out_has_config,
                                            uint8_t                         out_digest[32],
                                            std::string&                    out_hex,
                                            std::string&                    out_error);

/* Load defaults + override + current revision metadata from moddata/<id>/config/. */
LoadedConfigState load_mod_config_state(const std::filesystem::path& mod_dir,
                                        const std::filesystem::path& moddata_root,
                                        std::string_view             mod_id,
                                        std::string_view             config_file);

/*
 * Atomically persist user override JSON into <moddata_root>/<id>/config/config.json.
 * Checks expected_revision (and expected_override_sha256 if non-empty) to detect concurrent edits.
 * Fails closed with ConfigSaveStatus::IoError if target is read-only; never falls back to mods/.
 */
SaveConfigResult save_mod_config_override_atomic(const std::filesystem::path& moddata_root,
                                                 std::string_view             mod_id,
                                                 std::string_view             override_json,
                                                 uint64_t                     expected_revision,
                                                 std::string_view             expected_override_sha256);

} // namespace fc::state
