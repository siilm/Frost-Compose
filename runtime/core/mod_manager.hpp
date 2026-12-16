#pragma once

#include "core/conflict_solver.hpp"

#include <filesystem>
#include <set>
#include <string>
#include <vector>

namespace fc::modmgr {

struct InstallModResult {
    bool        ok = false;
    bool        updated_existing = false;
    bool        enabled = false;
    std::string mod_id;
    std::string version;
    std::string package_sha256;
    std::filesystem::path installed_dir;
    std::string error;
};

// Reads mods/enabled_mods.json. If absent, out_explicit = false and out_enabled is empty.
bool read_enabled_mods(const std::filesystem::path& mods_dir,
                       std::vector<std::string>&    out_enabled,
                       bool&                        out_explicit,
                       std::string&                 out_error);

// Atomically writes mods/enabled_mods.json (UTF-8 without BOM, sorted & deduplicated lowercase tokens).
bool write_enabled_mods_atomic(const std::filesystem::path&    mods_dir,
                               const std::vector<std::string>& enabled_ids,
                               std::string&                    out_error);

// Materializes effective enabled set (respecting enabled_by_default when enabled_mods.json does not yet exist)
// and toggles the target installed mod_id.
bool set_mod_enabled(const std::filesystem::path& mods_dir,
                     const std::string&           mod_id,
                     bool                         enable,
                     bool&                        out_changed,
                     std::string&                 out_error);

// Installs or atomically updates a mod from an unpacked source directory (containing mod.json at root or one nested level).
// enable_override: -1 = preserve existing enabled state (or enabled_by_default on fresh install), 0 = disable, 1 = enable.
// Never touches externalized moddata/<id>/ state; rolls back to previous installation on failure.
InstallModResult install_mod_from_directory(const std::filesystem::path& src_dir,
                                            const std::filesystem::path& mods_dir,
                                            int                          enable_override = -1);

// Installs or atomically updates a mod from a .fcmod (ZIP) archive using staged extraction + v4 manifest audit.
InstallModResult install_mod_from_archive(const std::filesystem::path& archive_path,
                                          const std::filesystem::path& mods_dir,
                                          int                          enable_override = -1);

// Removes an installed mod directory from mods_dir (rejecting reparse points) and removes it from enabled_mods.json.
// Preserves externalized moddata/<id>/ user state.
bool remove_installed_mod(const std::filesystem::path& mods_dir,
                          const std::string&           mod_id,
                          std::string&                 out_error);

} // namespace fc::modmgr
