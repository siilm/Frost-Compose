#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace fc::state {

enum class MigrationItemStatus : uint32_t {
    Ready            = 0,
    AlreadyIdentical = 1,
    Conflict         = 2,
    Skipped          = 3
};

struct MigrationFileEntry {
    std::string           category;      /* "mod_state" | "enabled_mods" */
    std::string           mod_id;        /* empty for enabled_mods */
    std::string           relative_path; /* POSIX relative path inside mod or @fc */
    std::filesystem::path source_path;
    std::filesystem::path target_path;
    uint64_t              source_size = 0;
    uint64_t              target_size = 0;
    std::string           source_sha256;
    std::string           target_sha256;
    MigrationItemStatus   status = MigrationItemStatus::Ready;
};

struct LegacyAssetEntry {
    std::string           asset_id;
    std::string           version;
    std::string           sha256;
    uint64_t              size = 0;
    std::filesystem::path source_dir;
    bool                  already_in_target = false;
};

struct LegacyInspectOptions {
    std::filesystem::path install_root;
    std::filesystem::path moddata_root;        /* defaults to <install_root>/mods-data */
    std::filesystem::path mods_dir;            /* defaults to <install_root>/mods */
    std::filesystem::path shared_assets_root;  /* defaults to <install_root>/shared_assets */
    std::filesystem::path source_config_dir;   /* defaults to <install_root>/config */
    std::filesystem::path source_enabled_file; /* defaults to <mods_dir>/enabled_mods.json */
    std::filesystem::path legacy_assets_dir;   /* defaults to %LOCALAPPDATA%/FrostCompose/shared_assets */
    bool                  inspect_legacy_assets = true;
};

struct LegacyInspectionReport {
    bool                            ok = false;
    std::filesystem::path           source_config_dir;
    std::filesystem::path           source_enabled_file;
    std::filesystem::path           legacy_assets_dir;
    std::filesystem::path           target_moddata_root;
    std::filesystem::path           target_shared_assets_root;
    std::vector<MigrationFileEntry> files;
    std::vector<LegacyAssetEntry>   legacy_assets;
    size_t                          ready_count = 0;
    size_t                          identical_count = 0;
    size_t                          conflict_count = 0;
    size_t                          skipped_runtime_entries = 0;
    uint64_t                        legacy_assets_total_bytes = 0;
    std::string                     error;
};

struct LegacyMigrateOptions {
    LegacyInspectOptions  inspect;
    bool                  import_legacy_assets = false;
    /* Optional deterministic fault injection for rollback/retry tests (0 = disabled). */
    size_t                abort_after_files = 0;
    /* Optional protected trees that target moddata_root must not overlap. */
    std::vector<std::filesystem::path> protected_dirs;
};

struct LegacyMigrateResult {
    bool                            ok = false;
    bool                            has_conflicts = false;
    size_t                          migrated_files = 0;
    size_t                          skipped_identical = 0;
    size_t                          imported_assets = 0;
    size_t                          already_installed_assets = 0;
    std::filesystem::path           completion_record_path;
    std::vector<MigrationFileEntry> conflicts;
    std::string                     error;
};

struct BackupUserStateResult {
    bool                  ok = false;
    size_t                copied_files = 0;
    uint64_t              copied_bytes = 0;
    size_t                skipped_runtime_entries = 0;
    std::filesystem::path backup_dir;
    std::string           error;
};

/* Inspect legacy <launcher>/config/<id>/, mods/enabled_mods.json, and %LOCALAPPDATA% shared_assets without writing. */
LegacyInspectionReport inspect_legacy_state(const LegacyInspectOptions& opts);

/*
 * Explicit one-time migration into <launcher>/mods-data/ (and optionally verified asset import into shared_assets/).
 * - Preserves all source files intact (zero deletion, zero dual-write).
 * - Refuses to overwrite existing conflicting target files.
 * - Stages on target volume, verifies SHA-256, publishes atomically, and records completion in @fc/migration.json.
 * - Idempotent on retry after interruption or completion.
 */
LegacyMigrateResult migrate_legacy_state(const LegacyMigrateOptions& opts);

/*
 * Copy persistent user state (@fc/enabled_mods.json, @fc/selections/, and per-mod persistent files)
 * into out_backup_dir, excluding logs/, cache/, workspaces/, @fc/asset-verification/, locks, and temp files.
 */
BackupUserStateResult backup_user_state(const std::filesystem::path& moddata_root,
                                        const std::filesystem::path& out_backup_dir);

} // namespace fc::state
