#pragma once

#include <cstdint>
#include <filesystem>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fc::assets {

struct ExternalAssetFileEntry {
    std::string file;
    uint64_t    size = 0;
    std::string sha256;
};

struct ExternalAssetManifest {
    int                                   schema_version = 0;
    std::string                           format;
    std::string                           asset_id;
    std::string                           version;
    std::string                           target_host_build;
    std::string                           payload_file;
    uint64_t                              size = 0;
    std::string                           sha256;
    /* Optional multi-file bundle entries (empty for single-file .fcasset).
       When non-empty, payload_file is the primary entry, size == sum(files[i].size),
       and sha256 == compute_bundle_sha256(files). */
    std::vector<ExternalAssetFileEntry>   files;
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
    /* Optional out-of-tree verification cache root (default: <mods-data>/@fc/asset-verification). */
    std::filesystem::path verification_cache_root;
    /* Optional consumer mods_dir to register in store maintenance metadata for cross-install GC safety. */
    std::filesystem::path consumer_mods_dir;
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

class AssetStoreReadLease;

struct VerifyAssetOptions {
    uint64_t              expected_size = 0;
    std::string           expected_host_build;
    bool                  force_rehash = false;
    /* Optional out-of-tree verification cache root (default: <mods-data>/@fc/asset-verification). */
    std::filesystem::path verification_cache_root;
    /* Test hook: simulate non-USN volume (disables USN fast path and forces full streaming SHA-256). */
    bool                  disable_usn_fast_path = false;
    AssetStoreReadLease*  lease = nullptr;
};

struct VerifyAssetResult {
    AssetVerifyStatus     status = AssetVerifyStatus::Missing;
    bool                  reused_trust_record = false;
    bool                  rehashed = false;
    bool                  tampered = false;
    bool                  trust_cache_written = false;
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
    size_t                   retained_unproven_versions = 0;
    uint64_t                 reclaimed_bytes = 0;
    std::vector<std::string> removed_entries;
    std::vector<std::string> warnings;
    std::string              error;
};

/*
 * Read-only runtime lease on a shared_assets store (never creates or modifies files in shared_assets).
 * Holds a shared-read handle on existing .maintenance.lock (if present) and pins active asset files
 * so concurrent maintenance (import/gc) from this or another installation cannot delete or mutate them.
 */
class AssetStoreReadLease {
public:
    AssetStoreReadLease() = default;
    ~AssetStoreReadLease();
    AssetStoreReadLease(const AssetStoreReadLease&) = delete;
    AssetStoreReadLease& operator=(const AssetStoreReadLease&) = delete;
    AssetStoreReadLease(AssetStoreReadLease&& other) noexcept;
    AssetStoreReadLease& operator=(AssetStoreReadLease&& other) noexcept;

    bool acquire(const std::filesystem::path& shared_assets_root, std::string& out_error);
    bool pin_asset_files(const std::filesystem::path&              installed_dir,
                         const std::filesystem::path&              payload_path,
                         std::string&                              out_error);
    bool pin_asset_files(const std::filesystem::path&              installed_dir,
                         const std::vector<std::filesystem::path>& payload_paths,
                         std::string&                              out_error);
    void release() noexcept;
    bool active() const noexcept { return active_; }

private:
    bool               active_ = false;
    void*              lock_handle_ = nullptr;
    std::vector<void*> pinned_handles_;
};

bool is_valid_asset_token(std::string_view token);
bool is_valid_sha256_hex(std::string_view hex);
bool is_valid_semver(std::string_view ver);
bool is_valid_required_scope(std::string_view scope);
bool is_valid_sync_policy(std::string_view policy);

/* Deterministic bundle SHA-256 over sorted multi-file entries:
   SHA256("fcasset-bundle-v1\n" + for each sorted f: f.file + "|" + f.size + "|" + f.sha256 + "\n"). */
std::string compute_bundle_sha256(const std::vector<ExternalAssetFileEntry>& files);

/* Default portable external asset store: <launcher>/shared_assets */
bool default_shared_assets_root(std::filesystem::path& out_root, std::string& out_error);
std::filesystem::path default_shared_assets_root_for(const std::filesystem::path& install_root);

/* Legacy %LOCALAPPDATA%/FrostCompose/shared_assets path (explicit migration inspection only). */
bool legacy_localappdata_shared_assets_root(std::filesystem::path& out_root, std::string& out_error);

/* Deterministic store identity key (32-char lowercase hex SHA-256 of canonical store path). */
std::string compute_store_identity_key(const std::filesystem::path& shared_assets_root);

/* Resolve out-of-tree verification cache record path for a store + asset version. */
std::filesystem::path resolve_verification_record_path(const std::filesystem::path& verification_cache_root,
                                                       const std::filesystem::path& shared_assets_root,
                                                       std::string_view             asset_id,
                                                       std::string_view             sha256);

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
 * Verify an installed asset at shared_assets/<asset_id>/<sha256>/ without mutating shared_assets/.
 * Reads/writes verification cache records ONLY under verification_cache_root (<mods-data>/@fc/asset-verification/).
 * Reuses trust record with zero payload disk reads ONLY when store identity, trust record self-check,
 * reparse-point check, VolumeSerial/FileId/Size/LastWriteTime, and NTFS USN all match.
 * Falls back to full streaming SHA-256 rehash whenever uncertain, non-USN, moved, or changed.
 * If the verification cache is unwritable, full SHA-256 verification still succeeds without caching.
 */
VerifyAssetResult verify_installed_asset(const std::filesystem::path& shared_assets_root,
                                         std::string_view             asset_id,
                                         std::string_view             expected_sha256,
                                         const VerifyAssetOptions&    opts);

VerifyAssetResult verify_installed_asset(const std::filesystem::path& shared_assets_root,
                                         std::string_view             asset_id,
                                         std::string_view             expected_sha256,
                                         uint64_t                     expected_size = 0,
                                         std::string_view             expected_host_build = "",
                                         bool                         force_rehash = false,
                                         const std::filesystem::path& verification_cache_root = {});

/* List installed asset versions under shared_assets/. */
std::vector<InstalledAssetSummary> list_installed_assets(
    const std::filesystem::path& shared_assets_root,
    const std::filesystem::path& verification_cache_root = {});

/*
 * Collect all referenced (asset_id, sha256) pairs across caller's mods_dir(s) and any
 * store-registered consumer installations (.store_consumers.json). Any consumer whose manifests
 * cannot be verified is reported in out_unproven_consumers so GC retains versions conservatively.
 */
bool collect_store_referenced_assets(const std::filesystem::path&                        shared_assets_root,
                                     const std::vector<std::filesystem::path>&           mods_dirs,
                                     std::set<std::pair<std::string, std::string>>&      out_referenced_pairs,
                                     std::vector<std::string>&                           out_unproven_consumers,
                                     std::string&                                        out_error);

/*
 * Safely garbage-collect unreferenced <asset_id>/<sha256>/ versions and stale .staging/ entries.
 * referenced_pairs contains lowercase (asset_id, sha256) pairs still required by installed mods.
 * If retain_all_due_to_unproven is true, only cleans abandoned .staging/ and retains all versions.
 */
GcAssetsResult gc_unreferenced_assets(const std::filesystem::path&                        shared_assets_root,
                                      const std::set<std::pair<std::string, std::string>>& referenced_pairs,
                                      bool                                                dry_run = false,
                                      bool                                                retain_all_due_to_unproven = false,
                                      const std::vector<std::filesystem::path>&            consumers = {});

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

/*
 * Create a multi-file ZIP/ZIP64 Store .fcasset bundle archive from a list of (filename, source_path) pairs.
 * Computes per-file SHA-256, total size, and canonical bundle SHA-256 automatically if omitted.
 */
bool create_fcasset_bundle_archive(const std::vector<std::pair<std::string, std::filesystem::path>>& sources,
                                   const ExternalAssetManifest&                                       manifest_in,
                                   const std::filesystem::path&                                       out_archive_path,
                                   ExternalAssetManifest*                                             out_manifest,
                                   std::string&                                                       out_error);

} // namespace fc::assets
