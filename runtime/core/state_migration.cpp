#include "core/state_migration.hpp"

#include "core/external_asset.hpp"
#include "core/install_root.hpp"
#include "core/json_mini.hpp"
#include "core/mod_audit.hpp"
#include "core/mod_state.hpp"
#include "core/mod_manager.hpp"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <map>
#include <set>
#include <sstream>

namespace fc::state {

namespace fs = std::filesystem;

namespace {

std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::string wide_to_utf8(const std::wstring& ws) {
    if (ws.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()),
                                      nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring utf8_to_wide(std::string_view s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

bool has_reparse_point(const fs::path& p) {
    const DWORD attrs = GetFileAttributesW(p.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

bool hash_file_sha256(const fs::path& p, uint64_t& out_size, std::string& out_hex) {
    out_size = 0;
    out_hex.clear();
    if (has_reparse_point(p)) return false;
    std::error_code ec;
    if (!fs::is_regular_file(p, ec)) return false;
    const auto sz = fs::file_size(p, ec);
    if (ec || sz > 64ull * 1024ull * 1024ull) return false;
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs.is_open()) return false;
    std::string data(static_cast<size_t>(sz), '\0');
    if (sz > 0) {
        ifs.read(data.data(), static_cast<std::streamsize>(sz));
        if (static_cast<uint64_t>(ifs.gcount()) != sz) return false;
    }
    uint8_t digest[32]{};
    if (!fc::audit::sha256_buffer(reinterpret_cast<const uint8_t*>(data.data()), data.size(), digest, out_hex)) {
        return false;
    }
    out_size = static_cast<uint64_t>(sz);
    return true;
}

bool is_runtime_junk_dir_name(const std::string& lower_name) {
    return lower_name == "logs" || lower_name == "cache" || lower_name == "workspaces" ||
           lower_name == "asset-verification" || lower_name.starts_with(".migration-stage-");
}

bool is_runtime_junk_file_name(const std::string& lower_name) {
    if (lower_name == "config.lock" || lower_name == ".fcasset_trust.json") return true;
    if (lower_name.ends_with(".lock") || lower_name.ends_with(".log")) return true;
    if (lower_name.find(".tmp") != std::string::npos) return true;
    return false;
}

bool copy_file_verified(const fs::path& src, const fs::path& dst, const std::string& expected_sha, std::string& err) {
    if (has_reparse_point(src) || has_reparse_point(dst)) {
        err = "refusing to copy through reparse point";
        return false;
    }
    std::error_code ec;
    fs::create_directories(dst.parent_path(), ec);
    if (ec) {
        err = "failed creating staging parent directory: " + ec.message();
        return false;
    }
    if (!fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec)) {
        err = "failed copying file to stage: " + ec.message();
        return false;
    }
    uint64_t staged_sz = 0;
    std::string staged_sha;
    if (!hash_file_sha256(dst, staged_sz, staged_sha) || staged_sha != expected_sha) {
        err = "staged file SHA-256 verification mismatch";
        return false;
    }
    return true;
}

bool write_file_atomic_simple(const fs::path& target, std::string_view bytes, std::string& err) {
    if (fc::has_link_component(target)) {
        err = "refusing to write through reparse point";
        return false;
    }
    std::error_code ec;
    fs::create_directories(target.parent_path(), ec);
    if (ec) {
        err = "failed creating parent directory: " + ec.message();
        return false;
    }
    static std::atomic<uint64_t> seq{1};
    const fs::path tmp = target.parent_path() /
                         (target.filename().wstring() + L".tmp." +
                          std::to_wstring(GetCurrentProcessId()) + L"." +
                          std::to_wstring(seq.fetch_add(1, std::memory_order_relaxed)));
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        err = "failed opening temp file for write";
        return false;
    }
    DWORD written = 0;
    const bool ok = (bytes.empty() ||
                     (WriteFile(h, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) &&
                      written == bytes.size())) &&
                    FlushFileBuffers(h);
    CloseHandle(h);
    if (!ok) {
        DeleteFileW(tmp.c_str());
        err = "failed writing temp file";
        return false;
    }
    if (!MoveFileExW(tmp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp.c_str());
        err = "failed atomically publishing file";
        return false;
    }
    return true;
}

bool publish_staged_file(const fs::path& staged, const fs::path& target, std::string& err) {
    if (fc::has_link_component(target)) {
        err = "target path is a reparse point";
        return false;
    }
    std::error_code ec;
    fs::create_directories(target.parent_path(), ec);
    if (ec) {
        err = "failed creating target directory: " + ec.message();
        return false;
    }
    if (fs::exists(target, ec)) {
        err = "refusing to overwrite existing target file during migration";
        return false;
    }
    if (!MoveFileExW(staged.c_str(), target.c_str(), MOVEFILE_WRITE_THROUGH)) {
        err = "atomic move to target failed (err=" + std::to_string(GetLastError()) + ")";
        return false;
    }
    return true;
}

bool remove_stage_tree_no_reparse(const fs::path& root) {
    std::error_code ec;
    if (!fs::exists(root, ec) || has_reparse_point(root)) return true;
    fs::remove_all(root, ec);
    return !ec;
}

bool is_mod_config_lock_held(const fs::path& dir) {
    const fs::path lock_path = dir / L"config.lock";
    std::error_code ec;
    if (!fs::exists(lock_path, ec)) return false;
    HANDLE h = CreateFileW(lock_path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                           OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD err = GetLastError();
        return err == ERROR_SHARING_VIOLATION || err == ERROR_LOCK_VIOLATION;
    }
    CloseHandle(h);
    return false;
}

void resolve_inspect_defaults(const LegacyInspectOptions& in,
                              fs::path& install_root,
                              fs::path& moddata_root,
                              fs::path& mods_dir,
                              fs::path& shared_root,
                              fs::path& src_config_dir,
                              fs::path& src_enabled_file,
                              fs::path& legacy_assets_dir,
                              std::string& out_error) {
    install_root = in.install_root;
    if (install_root.empty()) {
        if (!fc::resolve_install_root(install_root, out_error)) return;
    }
    moddata_root = in.moddata_root.empty() ? default_moddata_root_for(install_root) : in.moddata_root;
    mods_dir = in.mods_dir.empty() ? (install_root / L"mods") : in.mods_dir;
    shared_root = in.shared_assets_root.empty()
        ? fc::assets::default_shared_assets_root_for(install_root)
        : in.shared_assets_root;
    src_config_dir = in.source_config_dir.empty() ? (install_root / L"config") : in.source_config_dir;
    src_enabled_file = in.source_enabled_file.empty() ? (mods_dir / L"enabled_mods.json") : in.source_enabled_file;
    if (!in.legacy_assets_dir.empty()) {
        legacy_assets_dir = in.legacy_assets_dir;
    } else if (in.inspect_legacy_assets) {
        std::string ignore;
        fc::assets::legacy_localappdata_shared_assets_root(legacy_assets_dir, ignore);
    }
}

std::string utc_now_iso8601() {
    SYSTEMTIME st{};
    GetSystemTime(&st);
    char buf[64]{};
    std::snprintf(buf, sizeof(buf), "%04u-%02u-%02uT%02u:%02u:%02uZ",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return buf;
}

} // namespace

LegacyInspectionReport inspect_legacy_state(const LegacyInspectOptions& opts) {
    LegacyInspectionReport rep{};
    fs::path install_root, moddata_root, mods_dir, shared_root, src_cfg, src_enabled, legacy_assets;
    resolve_inspect_defaults(opts, install_root, moddata_root, mods_dir, shared_root,
                             src_cfg, src_enabled, legacy_assets, rep.error);
    if (!rep.error.empty()) return rep;

    rep.source_config_dir = src_cfg;
    rep.source_enabled_file = src_enabled;
    rep.legacy_assets_dir = legacy_assets;
    rep.target_moddata_root = moddata_root;
    rep.target_shared_assets_root = shared_root;

    std::error_code ec;

    auto classify_file = [&](const std::string& category,
                             const std::string& mod_id,
                             const std::string& rel_posix,
                             const fs::path& src_path,
                             const fs::path& dst_path) -> bool {
        MigrationFileEntry e{};
        e.category = category;
        e.mod_id = mod_id;
        e.relative_path = rel_posix;
        e.source_path = src_path;
        e.target_path = dst_path;
        if (!hash_file_sha256(src_path, e.source_size, e.source_sha256)) {
            rep.error = "Cannot hash legacy file: " + wide_to_utf8(src_path.wstring());
            return false;
        }
        if (fc::has_link_component(dst_path)) {
            rep.error = "Refusing migration through a linked state path";
            return false;
        }
        if (fs::exists(dst_path, ec)) {
            if (has_reparse_point(dst_path) || !hash_file_sha256(dst_path, e.target_size, e.target_sha256)) {
                e.status = MigrationItemStatus::Conflict;
                rep.conflict_count++;
            } else if (e.target_sha256 == e.source_sha256 && e.target_size == e.source_size) {
                e.status = MigrationItemStatus::AlreadyIdentical;
                rep.identical_count++;
            } else {
                e.status = MigrationItemStatus::Conflict;
                rep.conflict_count++;
            }
        } else {
            e.status = MigrationItemStatus::Ready;
            rep.ready_count++;
        }
        rep.files.push_back(std::move(e));
        return true;
    };

    if (fc::paths_overlap(src_cfg, moddata_root) || fc::has_link_component(src_cfg) ||
        fc::has_link_component(src_enabled) || fc::has_link_component(moddata_root)) {
        rep.error = "Legacy source and destination must be separate, unlinked paths";
        return rep;
    }
    // 1. Legacy mods/enabled_mods.json -> <moddata_root>/@fc/enabled_mods.json
    if (!src_enabled.empty() && fs::exists(src_enabled, ec) && !has_reparse_point(src_enabled) &&
        fs::is_regular_file(src_enabled, ec)) {
        std::ifstream stream(src_enabled, std::ios::binary);
        std::string raw((std::istreambuf_iterator<char>(stream)), {});
        std::vector<std::string> ids;
        if (!fc::modmgr::parse_enabled_mods(raw, ids, rep.error)) return rep;
        fs::path target_enabled;
        std::string err;
        if (!resolve_enabled_mods_path(mods_dir, moddata_root, install_root / L"mods", target_enabled, err, false)) {
            rep.error = err;
            return rep;
        }
        if (!classify_file("enabled_mods", "", "@fc/enabled_mods.json", src_enabled, target_enabled)) {
            return rep;
        }
    }

    // 2. Legacy <launcher>/config/<mod_id>/ -> <moddata_root>/<mod_id>/
    if (!src_cfg.empty() && fs::exists(src_cfg, ec) && !has_reparse_point(src_cfg) &&
        fs::is_directory(src_cfg, ec) && !fc::paths_overlap(src_cfg, moddata_root)) {
        for (const auto& mod_ent : fs::directory_iterator(src_cfg, ec)) {
            if (ec) {
                rep.error = "Failed scanning legacy config directory: " + ec.message();
                return rep;
            }
            if (!mod_ent.is_directory(ec) || has_reparse_point(mod_ent.path())) continue;
            const std::string mod_id = to_lower_ascii(wide_to_utf8(mod_ent.path().filename().wstring()));
            if (!is_valid_token(mod_id)) continue;

            const auto src_config = mod_ent.path() / L"config.json";
            const auto src_meta = mod_ent.path() / L"config.meta.json";
            const auto dst_dir = moddata_root / utf8_to_wide(mod_id);
            const bool has_config = fs::is_regular_file(src_config, ec) && !fc::has_link_component(src_config);
            const bool has_meta = fs::is_regular_file(src_meta, ec) && !fc::has_link_component(src_meta);
            if ((has_meta && !has_config) ||
                (has_config && !has_meta && !fs::exists(dst_dir / L"config.json", ec) &&
                 fs::exists(dst_dir / L"config.meta.json", ec))) {
                rep.error = "Unpaired config.meta.json for " + mod_id;
                return rep;
            }
            std::vector<fs::path> stack{mod_ent.path()};
            while (!stack.empty()) {
                const fs::path cur = stack.back();
                stack.pop_back();
                for (const auto& item : fs::directory_iterator(cur, ec)) {
                    if (ec) {
                        rep.error = "Failed scanning legacy mod state: " + ec.message();
                        return rep;
                    }
                    if (has_reparse_point(item.path())) {
                        rep.skipped_runtime_entries++;
                        continue;
                    }
                    const std::string name_lower = to_lower_ascii(wide_to_utf8(item.path().filename().wstring()));
                    if (item.is_directory(ec)) {
                        if (is_runtime_junk_dir_name(name_lower)) {
                            rep.skipped_runtime_entries++;
                            continue;
                        }
                        stack.push_back(item.path());
                    } else if (item.is_regular_file(ec)) {
                        if (is_runtime_junk_file_name(name_lower)) {
                            rep.skipped_runtime_entries++;
                            continue;
                        }
                        const fs::path rel = fs::relative(item.path(), mod_ent.path(), ec);
                        if (ec || rel.empty()) continue;
                        const std::string rel_posix = wide_to_utf8(rel.generic_wstring());
                        const fs::path dst_path = moddata_root / utf8_to_wide(mod_id) / rel;
                        if (!classify_file("mod_state", mod_id, rel_posix, item.path(), dst_path)) {
                            return rep;
                        }
                    }
                }
            }
        }
    }

    // Deterministic ordering (keep config.json and config.meta.json adjacent per mod)
    std::sort(rep.files.begin(), rep.files.end(), [](const MigrationFileEntry& a, const MigrationFileEntry& b) {
        if (a.category != b.category) return a.category < b.category;
        if (a.mod_id != b.mod_id) return a.mod_id < b.mod_id;
        return a.relative_path < b.relative_path;
    });

    // 3. Legacy %LOCALAPPDATA%/FrostCompose/shared_assets (inspect only, NEVER auto-copy)
    if (opts.inspect_legacy_assets && !legacy_assets.empty() &&
        fs::exists(legacy_assets, ec) && !has_reparse_point(legacy_assets) &&
        !fc::paths_overlap(legacy_assets, shared_root)) {
        const auto legacy_list = fc::assets::list_installed_assets(legacy_assets);
        const auto target_list = fc::assets::list_installed_assets(shared_root);
        std::set<std::pair<std::string, std::string>> in_target;
        for (const auto& t : target_list) {
            in_target.insert({t.manifest.asset_id, t.manifest.sha256});
        }
        for (const auto& it : legacy_list) {
            LegacyAssetEntry ae{};
            ae.asset_id = it.manifest.asset_id;
            ae.version = it.manifest.version;
            ae.sha256 = it.manifest.sha256;
            ae.size = it.manifest.size;
            ae.source_dir = it.installed_dir;
            ae.already_in_target = in_target.count({it.manifest.asset_id, it.manifest.sha256}) > 0;
            rep.legacy_assets_total_bytes += ae.size;
            rep.legacy_assets.push_back(std::move(ae));
        }
    }

    rep.ok = true;
    return rep;
}

LegacyMigrateResult migrate_legacy_state(const LegacyMigrateOptions& opts) {
    LegacyMigrateResult res{};
    auto rep = inspect_legacy_state(opts.inspect);
    if (!rep.ok) {
        res.error = rep.error;
        return res;
    }

    // Guard against writing into protected trees
    std::vector<fs::path> prot = opts.protected_dirs;
    if (!opts.inspect.mods_dir.empty()) prot.push_back(opts.inspect.mods_dir);
    if (!rep.target_shared_assets_root.empty()) prot.push_back(rep.target_shared_assets_root);
    if (!validate_state_dir_not_protected(rep.target_moddata_root, prot, res.error)) {
        return res;
    }

    StateLease lease;
    if (!lease.acquire(rep.target_moddata_root, true, res.error)) return res;
    // Re-check after taking the lease, including any changes during inspection.
    rep = inspect_legacy_state(opts.inspect);
    if (!rep.ok) { res.error = rep.error; return res; }
    // Refuse silent overwrite when any target file differs from source
    for (const auto& f : rep.files) {
        if (f.status == MigrationItemStatus::Conflict) {
            res.conflicts.push_back(f);
        }
    }
    if (!res.conflicts.empty()) {
        res.has_conflicts = true;
        res.error = "Target mods-data contains conflicting files; refusing silent overwrite";
        return res;
    }

    // Verify no mod config.lock is actively held in source or target
    std::set<std::string> touched_mods;
    for (const auto& f : rep.files) {
        if (f.status == MigrationItemStatus::Ready && !f.mod_id.empty()) {
            touched_mods.insert(f.mod_id);
        }
    }
    for (const auto& mid : touched_mods) {
        if (is_mod_config_lock_held(rep.source_config_dir / utf8_to_wide(mid)) ||
            is_mod_config_lock_held(rep.target_moddata_root / utf8_to_wide(mid))) {
            res.error = "Active instance holds config.lock for mod '" + mid + "'; stop all instances before migrating";
            return res;
        }
    }

    // Clean any abandoned staging dirs under @fc from earlier interrupted migrations (idempotent retry)
    const fs::path fc_dir = fc_state_dir(rep.target_moddata_root);
    std::error_code ec;
    fs::create_directories(fc_dir, ec);
    if (ec || has_reparse_point(rep.target_moddata_root) || has_reparse_point(fc_dir)) {
        res.error = "Cannot prepare target mods-data/@fc directory";
        return res;
    }
    for (const auto& ent : fs::directory_iterator(fc_dir, ec)) {
        if (ec) break;
        const std::string n = wide_to_utf8(ent.path().filename().wstring());
        if (n.starts_with(".migration-stage-")) {
            remove_stage_tree_no_reparse(ent.path());
        }
    }

    static std::atomic<uint64_t> stage_seq{1};
    const fs::path stage_root = fc_dir / (L".migration-stage-" + std::to_wstring(GetCurrentProcessId()) +
                                          L"-" + std::to_wstring(stage_seq.fetch_add(1, std::memory_order_relaxed)));
    fs::create_directories(stage_root, ec);
    if (ec) {
        res.error = "Failed creating migration staging directory on target volume";
        return res;
    }

    // Phase 1: Stage & SHA-256 verify all Ready files on target volume before publishing anything
    struct StagedOp {
        MigrationFileEntry entry;
        fs::path           staged_path;
    };
    std::vector<StagedOp> staged_ops;
    size_t staged_count = 0;

    for (const auto& f : rep.files) {
        if (f.status == MigrationItemStatus::AlreadyIdentical) {
            res.skipped_identical++;
            continue;
        }
        if (f.status != MigrationItemStatus::Ready) continue;

        if (opts.abort_after_files > 0 && staged_count >= opts.abort_after_files) {
            res.error = "migration interrupted during staging before publish";
            // Leave stage_root behind to exercise idempotent retry cleanup!
            return res;
        }

        const fs::path rel_stage = (f.category == "enabled_mods")
            ? fs::path(L"@fc") / L"enabled_mods.json"
            : fs::path(utf8_to_wide(f.mod_id)) / utf8_to_wide(f.relative_path);
        const fs::path sp = stage_root / rel_stage;
        if (!copy_file_verified(f.source_path, sp, f.source_sha256, res.error)) {
            remove_stage_tree_no_reparse(stage_root);
            return res;
        }
        staged_ops.push_back({f, sp});
        staged_count++;
    }

    // Hold the exclusive state lease through publication of all files and the receipt.
    std::vector<fs::path> published_targets;
    auto rollback_published = [&]() {
        for (auto it = published_targets.rbegin(); it != published_targets.rend(); ++it) {
            std::error_code rec;
            fs::remove(*it, rec);
        }
        res.migrated_files = 0;
        remove_stage_tree_no_reparse(stage_root);
    };

    // Import independent, immutable versions before publishing user state. Retries reuse verified versions.
    if (opts.import_legacy_assets && !rep.legacy_assets.empty()) {
        const fs::path cache_root = default_verification_cache_root(rep.target_moddata_root);
        for (const auto& la : rep.legacy_assets) {
            if (la.already_in_target) {
                const auto existing = fc::assets::verify_installed_asset(rep.target_shared_assets_root,
                    la.asset_id, la.sha256, la.size, "", true, cache_root);
                if (existing.status == fc::assets::AssetVerifyStatus::Ok) {
                    res.already_installed_assets++;
                    continue;
                }
            }
            const auto vr = fc::assets::verify_installed_asset(
                rep.legacy_assets_dir, la.asset_id, la.sha256, la.size, "", true, cache_root);
            if (vr.status != fc::assets::AssetVerifyStatus::Ok) {
                res.error = "Legacy asset failed full SHA-256 verification (" + la.asset_id + "): " + vr.error;
                rollback_published();
                return res;
            }
            const fs::path tmp_arc = stage_root / (L".import_" + utf8_to_wide(la.asset_id) + L"_" +
                                               utf8_to_wide(la.sha256.substr(0, 12)) + L".fcasset");
            if (!fc::assets::create_fcasset_archive(vr.payload_path, vr.manifest, tmp_arc, res.error)) {
                fs::remove(tmp_arc, ec);
                rollback_published();
                return res;
            }
            fc::assets::ImportAssetOptions iopt{};
            iopt.expected_asset_id = la.asset_id;
            iopt.expected_sha256 = la.sha256;
            iopt.expected_size = la.size;
            iopt.verification_cache_root = cache_root;
            iopt.consumer_mods_dir = opts.inspect.mods_dir;
            const auto imp = fc::assets::import_fcasset_archive(tmp_arc, rep.target_shared_assets_root, iopt);
            fs::remove(tmp_arc, ec);
            if (!imp.ok) {
                res.error = "Failed importing verified legacy asset (" + la.asset_id + "): " + imp.error;
                rollback_published();
                return res;
            }
            if (imp.already_installed) res.already_installed_assets++;
            else res.imported_assets++;
        }
    }

    for (const auto& op : staged_ops) {
        if (!publish_staged_file(op.staged_path, op.entry.target_path, res.error)) {
            rollback_published();
            return res;
        }
        published_targets.push_back(op.entry.target_path);
        res.migrated_files++;
    }
    remove_stage_tree_no_reparse(stage_root);

    // Record completion state under @fc/migration.json
    const fs::path rec_path = fc_dir / L"migration.json";
    std::ostringstream rec;
    rec << "{\"schema_version\":1"
        << ",\"completed_utc\":" << fc::json::quote(utc_now_iso8601())
        << ",\"source_config_dir\":" << fc::json::quote(wide_to_utf8(rep.source_config_dir.wstring()))
        << ",\"migrated_files\":" << res.migrated_files
        << ",\"skipped_identical\":" << res.skipped_identical
        << ",\"imported_assets\":" << res.imported_assets
        << ",\"source_preserved\":true}\n";
    if (!write_file_atomic_simple(rec_path, rec.str(), res.error)) {
        rollback_published();
        return res;
    }

    res.ok = true;
    res.completion_record_path = rec_path;
    return res;
}

BackupUserStateResult backup_user_state(const fs::path& moddata_root,
                                        const fs::path& out_backup_dir) {
    BackupUserStateResult res{};
    res.backup_dir = out_backup_dir;
    if (moddata_root.empty() || out_backup_dir.empty()) {
        res.error = "moddata_root and out_backup_dir must be non-empty";
        return res;
    }
    if (fc::has_link_component(moddata_root) || fc::has_link_component(out_backup_dir)) {
        res.error = "refusing to backup from or into a reparse point";
        return res;
    }
    if (fc::paths_overlap(moddata_root, out_backup_dir)) {
        res.error = "backup destination cannot overlap mods-data";
        return res;
    }
    std::error_code ec;
    if (!fs::is_directory(moddata_root, ec)) {
        res.error = "mods-data directory does not exist";
        return res;
    }
    StateLease lease;
    if (!lease.acquire(moddata_root, true, res.error)) return res;
    if (fs::exists(out_backup_dir, ec) && !fs::is_empty(out_backup_dir, ec)) {
        res.error = "Backup requires a new or empty directory";
        return res;
    }
    fs::create_directories(out_backup_dir, ec);
    if (ec) {
        res.error = "failed creating backup directory: " + ec.message();
        return res;
    }

    auto copy_persistent_tree = [&](const fs::path& src_sub, const fs::path& dst_sub, bool is_fc_ns) -> bool {
        std::vector<fs::path> stack{src_sub};
        while (!stack.empty()) {
            const fs::path cur = stack.back();
            stack.pop_back();
            for (const auto& ent : fs::directory_iterator(cur, ec)) {
                if (ec) {
                    res.error = "failed enumerating user state during backup: " + ec.message();
                    return false;
                }
                if (has_reparse_point(ent.path())) {
                    res.skipped_runtime_entries++;
                    continue;
                }
                const std::string name_lower = to_lower_ascii(wide_to_utf8(ent.path().filename().wstring()));
                if (ent.is_directory(ec)) {
                    if (is_runtime_junk_dir_name(name_lower)) {
                        res.skipped_runtime_entries++;
                        continue;
                    }
                    stack.push_back(ent.path());
                } else if (ent.is_regular_file(ec)) {
                    if (is_runtime_junk_file_name(name_lower)) {
                        res.skipped_runtime_entries++;
                        continue;
                    }
                    if (is_fc_ns && name_lower == "migration.json") {
                        res.skipped_runtime_entries++;
                        continue;
                    }
                    const fs::path rel = fs::relative(ent.path(), src_sub, ec);
                    if (ec || rel.empty()) continue;
                    const fs::path dst = dst_sub / rel;
                    fs::create_directories(dst.parent_path(), ec);
                    if (ec || !fs::copy_file(ent.path(), dst, fs::copy_options::none, ec)) {
                        res.error = "failed copying file to backup: " + ec.message();
                        return false;
                    }
                    res.copied_files++;
                    res.copied_bytes += static_cast<uint64_t>(ent.file_size(ec));
                }
            }
        }
        return true;
    };

    for (const auto& top : fs::directory_iterator(moddata_root, ec)) {
        if (ec) {
            res.error = "failed scanning mods-data: " + ec.message();
            return res;
        }
        if (!top.is_directory(ec) || has_reparse_point(top.path())) continue;
        const std::string name = wide_to_utf8(top.path().filename().wstring());
        const bool is_fc = (to_lower_ascii(name) == "@fc");
        if (!is_fc && !is_valid_token(to_lower_ascii(name))) continue;
        if (!copy_persistent_tree(top.path(), out_backup_dir / top.path().filename(), is_fc)) {
            return res;
        }
    }

    res.ok = true;
    return res;
}

} // namespace fc::state
