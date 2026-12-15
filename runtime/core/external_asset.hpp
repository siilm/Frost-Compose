#pragma once

#include <cstdint>
#include <filesystem>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fc::assets {

struct ExternalAssetManifest {
    int         schema_version = 0;
    std::string format;
    std::string asset_id;
    std::string version;
    std::string target_host_build;
    std::string payload_file;
    uint64_t    size = 0;
    std::string sha256;
};

struct ExternalAssetDeclaration {
    std::string asset_id;
    std::string version;
    uint64_t    size = 0;
    std::string sha256;
    std::string target_host_build;
    std::string required_scope = "both";   /* both | server_only | client_only | optional */
    std::string sync_policy = "shared";    /* shared | host_only | local_only */
    std::string host_only_justification;
};

struct ImportAssetOptions {
    std::string expected_asset_id;
    std::string expected_sha256;
    uint64_t    expected_size = 0;
    std::string expected_host_build;
    /* Optional deterministic fault-injection limit for recovery tests (0 = disabled). */
    uint64_t    abort_after_bytes = 0;
};

struct ImportAssetResult {
    bool                  ok = false;
    bool                  already_installed = false;
    uint64_t              payload_bytes_read = 0;
    std::filesystem::path installed_dir;
    std::filesystem::path payload_path;
    ExternalAssetManifest manifest;
    std::string           error;
};

enum class AssetVerifyStatus : uint32_t {
    Ok              = 0,
    Missing         = 1,
    IntegrityFailed = 2,
    InvalidMetadata = 3,
    IoError         = 4
};

struct VerifyAssetResult {
    AssetVerifyStatus     status = AssetVerifyStatus::Missing;
    bool                  reused_trust_record = false;
    bool                  rehashed = false;
    bool                  tampered = false;
    uint64_t              payload_bytes_read = 0;
    std::filesystem::path installed_dir;
    std::filesystem::path payload_path;
    ExternalAssetManifest manifest;
    std::string           error;
};

struct InstalledAssetSummary {
    ExternalAssetManifest manifest;
    std::filesystem::path installed_dir;
    std::filesystem::path payload_path;
    bool                  trust_record_present = false;
};

struct GcAssetsResult {
    bool                     ok = false;
    size_t                   removed_versions = 0;
    size_t                   removed_staging_dirs = 0;
    uint64_t                 reclaimed_bytes = 0;
    std::vector<std::string> removed_entries;
    std::string              error;
};

bool is_valid_asset_token(std::string_view token);
bool is_valid_sha256_hex(std::string_view hex);
bool is_valid_semver(std::string_view ver);
bool is_valid_required_scope(std::string_view scope);
bool is_valid_sync_policy(std::string_view policy);

/* Default per-user external asset store: %LOCALAPPDATA%/FrostCompose/shared_assets */
bool default_shared_assets_root(std::filesystem::path& out_root, std::string& out_error);

/*
 * Streaming ZIP/ZIP64 Store import into shared_assets/<asset_id>/<sha256>/.
 * Stages in .staging/<id>/, verifies full 64-bit size & SHA-256 on the fly,
 * records NTFS FileId + USN trust metadata, and atomically publishes without
 * overwriting an already-active verified version in place.
 */
ImportAssetResult import_fcasset_archive(const std::filesystem::path& archive_path,
                                         const std::filesystem::path& shared_assets_root,
                                         const ImportAssetOptions&    opts = {});

/*
 * Verify an installed asset at shared_assets/<asset_id>/<sha256>/.
 * Reuses trust record with zero payload disk reads ONLY when trust record self-check,
 * reparse-point check, VolumeSerial/FileId/Size/LastWriteTime, and NTFS USN all match.
 * Falls back to full streaming SHA-256 rehash whenever uncertain or changed.
 */
VerifyAssetResult verify_installed_asset(const std::filesystem::path& shared_assets_root,
                                         std::string_view             asset_id,
                                         std::string_view             expected_sha256,
                                         uint64_t                     expected_size = 0,
                                         std::string_view             expected_host_build = "",
                                         bool                         force_rehash = false);

/* List installed asset versions under shared_assets/. */
std::vector<InstalledAssetSummary> list_installed_assets(const std::filesystem::path& shared_assets_root);

/*
 * Safely garbage-collect unreferenced <asset_id>/<sha256>/ directories and stale .staging/ entries.
 * referenced_pairs contains lowercase (asset_id, sha256) pairs still required by installed mods.
 */
GcAssetsResult gc_unreferenced_assets(const std::filesystem::path&                  shared_assets_root,
                                      const std::set<std::pair<std::string, std::string>>& referenced_pairs,
                                      bool                                          dry_run = false);

/*
 * Deterministic shared external asset consistency snapshot hash for a mod.
 * Covers all external_assets with sync_policy == "shared", sorted by lowercase asset_id:
 *   asset_id_lower + '\0' + version + '\0' + uint64_le(size) + sha256_raw_32bytes.
 */
bool compute_shared_assets_snapshot_hash(const std::vector<ExternalAssetDeclaration>& declarations,
                                         bool&                                        out_has_shared,
                                         uint8_t                                      out_digest[32],
                                         std::string&                                 out_hex);

/*
 * Create a standard ZIP/ZIP64 Store .fcasset archive from a payload file (used by tests/CLI tools).
 * Streams with a fixed buffer so > 2 GiB payloads require constant memory.
 */
bool create_fcasset_archive(const std::filesystem::path& payload_source_path,
                            const ExternalAssetManifest& manifest,
                            const std::filesystem::path& out_archive_path,
                            std::string&                 out_error);

} // namespace fc::assets
