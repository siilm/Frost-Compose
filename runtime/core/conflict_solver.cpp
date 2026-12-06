#include "core/conflict_solver.hpp"
#include "core/json_mini.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <map>
#include <set>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace fc::conflict {

namespace {

std::string trim_ascii(std::string_view s) {
    size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return std::string(s.substr(b, e - b));
}

bool iequals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

bool parse_json_array_elements(std::string_view arr_json, std::vector<std::string>& out_raw_elems) {
    out_raw_elems.clear();
    size_t i = 0;
    fc::json::detail::skip_ws(arr_json, i);
    if (i >= arr_json.size() || arr_json[i] != '[') return false;
    ++i;
    while (i < arr_json.size()) {
        fc::json::detail::skip_ws(arr_json, i);
        if (i < arr_json.size() && arr_json[i] == ']') return true;
        std::string raw;
        if (!fc::json::detail::skip_value(arr_json, i, raw)) return false;
        out_raw_elems.push_back(std::move(raw));
        fc::json::detail::skip_ws(arr_json, i);
        if (i < arr_json.size() && arr_json[i] == ',') {
            ++i;
        } else if (i < arr_json.size() && arr_json[i] == ']') {
            return true;
        } else {
            return false;
        }
    }
    return false;
}

bool parse_string_array_param(std::string_view obj_json, std::string_view key, std::vector<std::string>& out) {
    out.clear();
    std::string arr_raw;
    if (!fc::json::extract_raw_param(obj_json, key, arr_raw)) return false;
    std::vector<std::string> elems;
    if (!parse_json_array_elements(arr_raw, elems)) return false;
    for (const auto& e : elems) {
        size_t pos = 0;
        std::string s;
        if (fc::json::detail::parse_string(e, pos, s)) {
            out.push_back(std::move(s));
        }
    }
    return true;
}

struct SemVer {
    int major = 0;
    int minor = 0;
    int patch = 0;
};

SemVer parse_semver(std::string_view v) {
    std::string clean = trim_ascii(v);
    const size_t suffix = clean.find_first_of("-+");
    if (suffix != std::string::npos) {
        clean.resize(suffix);
    }
    SemVer out{};
    size_t pos = 0;
    int part_idx = 0;
    while (pos <= clean.size() && part_idx < 3) {
        const size_t dot = clean.find('.', pos);
        std::string tok = (dot == std::string::npos) ? clean.substr(pos) : clean.substr(pos, dot - pos);
        int val = tok.empty() ? 0 : std::atoi(tok.c_str());
        if (part_idx == 0) out.major = val;
        else if (part_idx == 1) out.minor = val;
        else if (part_idx == 2) out.patch = val;
        ++part_idx;
        if (dot == std::string::npos) break;
        pos = dot + 1;
    }
    return out;
}

struct ClaimPair {
    std::string key;
    AccessMode  mode = AccessMode::Layer;
};

std::vector<ClaimPair> extract_claims(const ModManifest& mod) {
    std::vector<ClaimPair> out;
    for (const auto& cap : mod.capabilities) {
        const std::string t = trim_ascii(cap.name);
        if (t.empty()) continue;
        out.push_back({normalize_resource_key(t), parse_access_mode(cap.mode)});
    }
    for (const auto& asset : mod.assets) {
        const std::string t = trim_ascii(asset.target);
        if (t.empty()) continue;
        out.push_back({"vfs:" + to_lower_ascii(t), AccessMode::Replace});
    }
    return out;
}

bool waiver_covers_key(const CompatWaiver& w, std::string_view resource_key) {
    if (w.on.empty()) return true;
    const std::string norm_target = normalize_resource_key(resource_key);
    for (const auto& raw : w.on) {
        const std::string norm = normalize_resource_key(raw);
        if (norm == "*" || iequals(norm, norm_target)) {
            return true;
        }
    }
    return false;
}

bool matches_waiver_target(const CompatWaiver& w, const ModManifest& other) {
    return iequals(trim_ascii(w.mod), other.id) &&
           matches_version_range(other.version, w.version);
}

bool has_cooperate_waiver(const ModManifest& a, const ModManifest& b, std::string_view resource_key) {
    auto check_one = [&](const ModManifest& self, const ModManifest& other) -> bool {
        for (const auto& w : self.compatible_with) {
            std::string m = to_lower_ascii(trim_ascii(w.mode));
            if (m.empty()) m = "cooperate";
            if (m != "cooperate") continue;
            if (!matches_waiver_target(w, other)) continue;
            if (waiver_covers_key(w, resource_key)) return true;
            if (to_lower_ascii(resource_key).rfind("conflict:", 0) == 0 &&
                waiver_covers_key(w, "conflict:" + to_lower_ascii(other.id))) {
                return true;
            }
        }
        return false;
    };
    return check_one(a, b) || check_one(b, a);
}

bool mod_priority_less(const ModManifest& a, const ModManifest& b) {
    if (a.priority != b.priority) return a.priority < b.priority;
    return to_lower_ascii(a.id) < to_lower_ascii(b.id);
}

} // namespace

bool ResolutionResult::has_fatal_errors() const noexcept {
    return std::any_of(diagnostics.begin(), diagnostics.end(),
                       [](const Diagnostic& d) { return d.severity == Severity::Fatal; });
}

bool ResolutionResult::has_semantic_conflicts() const noexcept {
    return std::any_of(diagnostics.begin(), diagnostics.end(),
                       [](const Diagnostic& d) { return d.severity == Severity::Conflict; });
}

bool ResolutionResult::can_launch_normally() const noexcept {
    return !has_fatal_errors() && !has_semantic_conflicts();
}

bool ResolutionResult::can_force_launch() const noexcept {
    return !has_fatal_errors();
}

std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

AccessMode parse_access_mode(std::string_view mode) {
    const std::string m = to_lower_ascii(trim_ascii(mode));
    if (m == "observe") return AccessMode::Observe;
    if (m == "layer") return AccessMode::Layer;
    if (m == "lease") return AccessMode::Lease;
    if (m == "replace" || m == "exclusive") return AccessMode::Replace;
    return AccessMode::Layer;
}

const char* access_mode_to_string(AccessMode mode) noexcept {
    switch (mode) {
        case AccessMode::Observe: return "observe";
        case AccessMode::Layer:   return "layer";
        case AccessMode::Lease:   return "lease";
        case AccessMode::Replace: return "replace";
    }
    return "layer";
}

const char* lifecycle_state_to_string(LifecycleState state) noexcept {
    switch (state) {
        case LifecycleState::Disabled:        return "disabled";
        case LifecycleState::Active:          return "active";
        case LifecycleState::Partial:         return "partial";
        case LifecycleState::Yielded:         return "yielded";
        case LifecycleState::ConflictBlocked: return "conflict_blocked";
        case LifecycleState::Failed:          return "failed";
    }
    return "failed";
}

const char* severity_to_string(Severity sev) noexcept {
    switch (sev) {
        case Severity::Info:     return "info";
        case Severity::Warning:  return "warning";
        case Severity::Conflict: return "conflict";
        case Severity::Fatal:    return "fatal";
    }
    return "info";
}

std::string normalize_resource_key(std::string_view raw) {
    const std::string s = to_lower_ascii(trim_ascii(raw));
    if (s.empty() || s == "*") return "*";
    if (s.find(':') != std::string::npos) return s;
    return "cap:" + s;
}

int compare_semver(std::string_view a, std::string_view b) {
    const SemVer va = parse_semver(a);
    const SemVer vb = parse_semver(b);
    if (va.major != vb.major) return va.major < vb.major ? -1 : 1;
    if (va.minor != vb.minor) return va.minor < vb.minor ? -1 : 1;
    if (va.patch != vb.patch) return va.patch < vb.patch ? -1 : 1;
    return 0;
}

bool matches_version_range(std::string_view actual_version, std::string_view constraint) {
    const std::string trimmed = trim_ascii(constraint);
    if (trimmed.empty() || trimmed == "*") return true;

    size_t pos = 0;
    while (pos < trimmed.size()) {
        while (pos < trimmed.size() &&
               (std::isspace(static_cast<unsigned char>(trimmed[pos])) || trimmed[pos] == ',')) {
            ++pos;
        }
        if (pos >= trimmed.size()) break;
        const size_t start = pos;
        while (pos < trimmed.size() &&
               !std::isspace(static_cast<unsigned char>(trimmed[pos])) && trimmed[pos] != ',') {
            ++pos;
        }
        const std::string tok = trimmed.substr(start, pos - start);
        if (tok == "*") continue;

        std::string op = "==";
        std::string ver = tok;
        if (tok.rfind(">=", 0) == 0) { op = ">="; ver = tok.substr(2); }
        else if (tok.rfind("<=", 0) == 0) { op = "<="; ver = tok.substr(2); }
        else if (tok.rfind("!=", 0) == 0) { op = "!="; ver = tok.substr(2); }
        else if (tok.rfind("==", 0) == 0) { op = "=="; ver = tok.substr(2); }
        else if (!tok.empty() && tok[0] == '>') { op = ">"; ver = tok.substr(1); }
        else if (!tok.empty() && tok[0] == '<') { op = "<"; ver = tok.substr(1); }
        else if (!tok.empty() && tok[0] == '=') { op = "=="; ver = tok.substr(1); }

        const int cmp = compare_semver(actual_version, ver);
        bool ok = false;
        if (op == ">=") ok = (cmp >= 0);
        else if (op == "<=") ok = (cmp <= 0);
        else if (op == ">") ok = (cmp > 0);
        else if (op == "<") ok = (cmp < 0);
        else if (op == "!=") ok = (cmp != 0);
        else ok = (cmp == 0);

        if (!ok) return false;
    }
    return true;
}

bool parse_mod_manifest_json(std::string_view json_text, ModManifest& out) {
    out = ModManifest{};
    size_t i = 0;
    fc::json::detail::skip_ws(json_text, i);
    if (i >= json_text.size() || json_text[i] != '{') return false;

    double num = 0.0;
    if (fc::json::extract_double_param(json_text, "schema_version", num)) {
        out.schema_version = static_cast<int>(num);
    }
    fc::json::extract_string_param(json_text, "id", out.id);
    fc::json::extract_string_param(json_text, "name", out.name);
    fc::json::extract_string_param(json_text, "version", out.version);
    if (trim_ascii(out.version).empty()) out.version = "1.0.0";
    fc::json::extract_string_param(json_text, "runtime_dll", out.runtime_dll);
    fc::json::extract_string_param(json_text, "load_stage", out.load_stage);
    out.load_stage = to_lower_ascii(trim_ascii(out.load_stage));
    if (out.load_stage.empty()) out.load_stage = "runtime";

    if (fc::json::extract_double_param(json_text, "priority", num)) {
        out.priority = static_cast<int32_t>(num);
    }
    fc::json::extract_bool_param(json_text, "enabled_by_default", out.enabled_by_default);
    fc::json::extract_bool_param(json_text, "enabled", out.enabled);

    parse_string_array_param(json_text, "rules", out.rules);
    parse_string_array_param(json_text, "load_after", out.load_after);

    // capabilities
    std::string arr_raw;
    if (fc::json::extract_raw_param(json_text, "capabilities", arr_raw)) {
        std::vector<std::string> elems;
        if (parse_json_array_elements(arr_raw, elems)) {
            for (const auto& elem : elems) {
                CapabilityClaim c{};
                fc::json::extract_string_param(elem, "name", c.name);
                fc::json::extract_string_param(elem, "mode", c.mode);
                if (c.mode.empty()) c.mode = "layer";
                fc::json::extract_string_param(elem, "note", c.note);
                if (!trim_ascii(c.name).empty()) {
                    out.capabilities.push_back(std::move(c));
                }
            }
        }
    }

    // assets
    if (fc::json::extract_raw_param(json_text, "assets", arr_raw)) {
        std::vector<std::string> elems;
        if (parse_json_array_elements(arr_raw, elems)) {
            for (const auto& elem : elems) {
                AssetEntry a{};
                fc::json::extract_string_param(elem, "path", a.path);
                fc::json::extract_string_param(elem, "kind", a.kind);
                if (a.kind.empty()) a.kind = "overlay";
                fc::json::extract_string_param(elem, "target", a.target);
                out.assets.push_back(std::move(a));
            }
        }
    }

    // depends / conflicts
    auto parse_constraints = [&](std::string_view key, std::vector<ModConstraint>& dest) {
        std::string raw;
        if (!fc::json::extract_raw_param(json_text, key, raw)) return;
        std::vector<std::string> elems;
        if (!parse_json_array_elements(raw, elems)) return;
        for (const auto& elem : elems) {
            ModConstraint c{};
            fc::json::extract_string_param(elem, "mod", c.mod);
            fc::json::extract_string_param(elem, "version", c.version);
            if (trim_ascii(c.version).empty()) c.version = "*";
            fc::json::extract_string_param(elem, "reason", c.reason);
            if (!trim_ascii(c.mod).empty()) {
                dest.push_back(std::move(c));
            }
        }
    };
    parse_constraints("depends", out.depends);
    parse_constraints("conflicts", out.conflicts);

    // compatible_with
    if (fc::json::extract_raw_param(json_text, "compatible_with", arr_raw)) {
        std::vector<std::string> elems;
        if (parse_json_array_elements(arr_raw, elems)) {
            for (const auto& elem : elems) {
                CompatWaiver w{};
                fc::json::extract_string_param(elem, "mod", w.mod);
                fc::json::extract_string_param(elem, "version", w.version);
                if (trim_ascii(w.version).empty()) w.version = "*";
                parse_string_array_param(elem, "on", w.on);
                fc::json::extract_bool_param(elem, "load_after", w.load_after);
                fc::json::extract_string_param(elem, "mode", w.mode);
                if (trim_ascii(w.mode).empty()) w.mode = "cooperate";
                fc::json::extract_string_param(elem, "note", w.note);
                if (!trim_ascii(w.mod).empty()) {
                    out.compatible_with.push_back(std::move(w));
                }
            }
        }
    }

    return true;
}

bool extract_rule_claims_from_json(std::string_view rule_json, std::vector<CapabilityClaim>& out_claims) {
    size_t i = 0;
    fc::json::detail::skip_ws(rule_json, i);
    if (i >= rule_json.size() || rule_json[i] != '{') return false;

    std::string arr_raw;
    if (fc::json::extract_raw_param(rule_json, "world_rules", arr_raw)) {
        std::vector<std::string> elems;
        if (parse_json_array_elements(arr_raw, elems)) {
            for (const auto& elem : elems) {
                std::string cls = "*";
                std::string mat = "*";
                fc::json::extract_string_param(elem, "entity_class", cls);
                fc::json::extract_string_param(elem, "match_asset", mat);
                cls = to_lower_ascii(trim_ascii(cls));
                mat = to_lower_ascii(trim_ascii(mat));
                if (cls.empty()) cls = "*";
                if (mat.empty()) mat = "*";
                out_claims.push_back(CapabilityClaim{
                    "rule:world:" + cls + ":" + mat,
                    "replace",
                    "auto-extracted world rule"
                });
            }
        }
    }

    if (fc::json::extract_raw_param(rule_json, "asset_rules", arr_raw)) {
        std::vector<std::string> elems;
        if (parse_json_array_elements(arr_raw, elems)) {
            for (const auto& elem : elems) {
                std::string kind = "replace_weapon";
                std::string match;
                std::string view = "both";
                std::string target;
                double idx_d = -1.0;
                fc::json::extract_string_param(elem, "kind", kind);
                fc::json::extract_string_param(elem, "match", match);
                fc::json::extract_string_param(elem, "view", view);
                fc::json::extract_string_param(elem, "target", target);
                const bool has_idx = fc::json::extract_double_param(elem, "index", idx_d);
                const int32_t idx = has_idx ? static_cast<int32_t>(idx_d) : -1;

                kind = to_lower_ascii(trim_ascii(kind));
                match = to_lower_ascii(trim_ascii(match));
                view = to_lower_ascii(trim_ascii(view));
                target = to_lower_ascii(trim_ascii(target));
                if (view.empty()) view = "both";

                if (kind == "replace_weapon") {
                    if (match.empty()) match = "active";
                    out_claims.push_back(CapabilityClaim{
                        "rule:asset:weapon:" + match + ":" + view,
                        "replace",
                        "auto-extracted weapon rule"
                    });
                } else if (kind == "replace_soldier_part") {
                    const std::string key = (idx >= 0)
                        ? ("rule:asset:soldier_part:idx:" + std::to_string(idx))
                        : ("rule:asset:soldier_part:" + (match.empty() ? "*" : match));
                    out_claims.push_back(CapabilityClaim{
                        key,
                        "replace",
                        "auto-extracted soldier part replace rule"
                    });
                } else if (kind == "add_soldier_part" || kind == "add_part") {
                    out_claims.push_back(CapabilityClaim{
                        "rule:asset:soldier_part_add:" + (target.empty() ? "*" : target),
                        "layer",
                        "auto-extracted soldier part add rule"
                    });
                }
            }
        }
    }

    return true;
}

ResolutionResult solve_mod_graph(const std::vector<ModManifest>& inputs, bool force_launch) {
    ResolutionResult res{};
    res.force_launched = force_launch;

    std::vector<ModManifest> sorted_inputs;
    sorted_inputs.reserve(inputs.size());
    for (const auto& m : inputs) {
        if (!trim_ascii(m.id).empty()) {
            ModManifest copy = m;
            copy.id = trim_ascii(copy.id);
            copy.version = trim_ascii(copy.version).empty() ? "1.0.0" : trim_ascii(copy.version);
            copy.load_stage = to_lower_ascii(trim_ascii(copy.load_stage));
            if (copy.load_stage.empty()) copy.load_stage = "runtime";
            sorted_inputs.push_back(std::move(copy));
        }
    }
    std::sort(sorted_inputs.begin(), sorted_inputs.end(), [](const ModManifest& a, const ModManifest& b) {
        return to_lower_ascii(a.id) < to_lower_ascii(b.id);
    });

    std::unordered_map<std::string, size_t> index_by_lower;
    std::vector<ModManifest> unique_inputs;
    for (auto& m : sorted_inputs) {
        const std::string key = to_lower_ascii(m.id);
        if (index_by_lower.count(key) > 0) continue;
        index_by_lower[key] = unique_inputs.size();

        ResolvedModState st{};
        st.id = m.id;
        st.load_stage = m.load_stage;
        st.priority = m.priority;
        st.load_order = -1;
        st.state = m.enabled ? LifecycleState::Active : LifecycleState::Disabled;

        std::set<std::string> claim_set;
        for (const auto& c : extract_claims(m)) {
            claim_set.insert(c.key);
        }
        st.claimed_resources.assign(claim_set.begin(), claim_set.end());

        res.mods.push_back(std::move(st));
        unique_inputs.push_back(std::move(m));
    }

    // Pass 1: Yield resolution (compatible_with mode == "yield")
    struct YieldCandidate {
        size_t              target_idx = 0;
        const CompatWaiver* waiver = nullptr;
    };
    std::unordered_map<size_t, YieldCandidate> yield_targets;

    std::vector<size_t> enabled_by_prio;
    for (size_t i = 0; i < unique_inputs.size(); ++i) {
        if (unique_inputs[i].enabled) enabled_by_prio.push_back(i);
    }
    std::sort(enabled_by_prio.begin(), enabled_by_prio.end(), [&](size_t a, size_t b) {
        return mod_priority_less(unique_inputs[a], unique_inputs[b]);
    });

    for (size_t idx : enabled_by_prio) {
        const auto& mod = unique_inputs[idx];
        std::set<std::string> replace_keys;
        for (const auto& c : extract_claims(mod)) {
            if (c.mode == AccessMode::Replace) replace_keys.insert(c.key);
        }

        for (const auto& w : mod.compatible_with) {
            if (!iequals(trim_ascii(w.mode), "yield")) continue;
            const std::string target_key = to_lower_ascii(trim_ascii(w.mod));
            auto it = index_by_lower.find(target_key);
            if (it == index_by_lower.end()) continue;
            const size_t tidx = it->second;
            if (tidx == idx || !unique_inputs[tidx].enabled) continue;
            if (!matches_version_range(unique_inputs[tidx].version, w.version)) continue;

            bool covers_all = true;
            for (const auto& rk : replace_keys) {
                if (!waiver_covers_key(w, rk)) {
                    covers_all = false;
                    break;
                }
            }
            if (!covers_all) continue;

            yield_targets[idx] = YieldCandidate{tidx, &w};
            break;
        }
    }

    // Apply yields descending by (priority, id) so lower (priority, id) wins mutual yield ties
    std::vector<size_t> enabled_desc = enabled_by_prio;
    std::reverse(enabled_desc.begin(), enabled_desc.end());
    for (size_t idx : enabled_desc) {
        auto it = yield_targets.find(idx);
        if (it == yield_targets.end()) continue;
        const size_t tidx = it->second.target_idx;
        if (res.mods[tidx].state != LifecycleState::Active) continue;

        const auto& mod = unique_inputs[idx];
        const auto& target = unique_inputs[tidx];
        const auto& w = *it->second.waiver;

        auto& st = res.mods[idx];
        st.state = LifecycleState::Yielded;
        st.yielded_to = target.id;

        std::string res_str = "*";
        if (!w.on.empty()) {
            res_str.clear();
            for (size_t k = 0; k < w.on.size(); ++k) {
                if (k > 0) res_str += ", ";
                res_str += normalize_resource_key(w.on[k]);
            }
        }
        const std::string note_trimmed = trim_ascii(w.note);
        st.reason = !note_trimmed.empty() ? note_trimmed : ("yielded to " + target.id + " on " + res_str);
        st.claimed_resources.clear();

        res.diagnostics.push_back(Diagnostic{
            Severity::Info,
            "yielded",
            mod.id,
            target.id,
            res_str,
            "skipped_loading",
            mod.id + " yielded to " + target.id + ": " + st.reason
        });
    }

    // Pass 2: Hard dependencies (transitive fixed point)
    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t idx = 0; idx < unique_inputs.size(); ++idx) {
            auto& st = res.mods[idx];
            if (st.state != LifecycleState::Active) continue;

            const auto& mod = unique_inputs[idx];
            for (const auto& dep : mod.depends) {
                const std::string dep_id = trim_ascii(dep.mod);
                if (dep_id.empty()) continue;
                const std::string dep_key = to_lower_ascii(dep_id);
                auto it = index_by_lower.find(dep_key);

                if (it == index_by_lower.end() || res.mods[it->second].state != LifecycleState::Active) {
                    st.state = LifecycleState::ConflictBlocked;
                    const std::string reason_t = trim_ascii(dep.reason);
                    st.reason = !reason_t.empty() ? reason_t : ("missing dependency: " + dep_id);
                    res.diagnostics.push_back(Diagnostic{
                        Severity::Fatal,
                        "missing_dependency",
                        mod.id,
                        dep_id,
                        "dep:" + dep_key,
                        "blocked",
                        mod.id + " requires active mod " + dep_id + " (" + dep.version + ")"
                    });
                    changed = true;
                    break;
                }

                const auto& dep_mod = unique_inputs[it->second];
                if (!matches_version_range(dep_mod.version, dep.version)) {
                    st.state = LifecycleState::ConflictBlocked;
                    st.reason = "dependency version mismatch: " + dep_mod.id + " " + dep_mod.version +
                                " (requires " + dep.version + ")";
                    res.diagnostics.push_back(Diagnostic{
                        Severity::Fatal,
                        "dependency_version_mismatch",
                        mod.id,
                        dep_mod.id,
                        "dep:" + dep_key,
                        "blocked",
                        mod.id + " requires " + dep_mod.id + " " + dep.version + ", found " + dep_mod.version
                    });
                    changed = true;
                    break;
                }
            }
        }
    }

    std::vector<size_t> active_indices;
    for (size_t i = 0; i < unique_inputs.size(); ++i) {
        if (res.mods[i].state == LifecycleState::Active) active_indices.push_back(i);
    }

    // Pass 3: Explicit conflicts
    for (size_t i = 0; i < active_indices.size(); ++i) {
        for (size_t j = i + 1; j < active_indices.size(); ++j) {
            const auto& a = unique_inputs[active_indices[i]];
            const auto& b = unique_inputs[active_indices[j]];

            const ModConstraint* hit = nullptr;
            for (const auto& c : a.conflicts) {
                if (iequals(trim_ascii(c.mod), b.id) && matches_version_range(b.version, c.version)) {
                    hit = &c;
                    break;
                }
            }
            if (!hit) {
                for (const auto& c : b.conflicts) {
                    if (iequals(trim_ascii(c.mod), a.id) && matches_version_range(a.version, c.version)) {
                        hit = &c;
                        break;
                    }
                }
            }
            if (!hit) continue;

            const std::string res_key = "conflict:" + to_lower_ascii(a.id) + ":" + to_lower_ascii(b.id);
            if (has_cooperate_waiver(a, b, res_key)) {
                res.diagnostics.push_back(Diagnostic{
                    Severity::Info,
                    "cooperating",
                    a.id,
                    b.id,
                    res_key,
                    "waived",
                    a.id + " and " + b.id + " waived explicit conflict via compatible_with"
                });
            } else {
                const std::string reason_t = trim_ascii(hit->reason);
                res.diagnostics.push_back(Diagnostic{
                    Severity::Conflict,
                    "explicit_conflict",
                    a.id,
                    b.id,
                    res_key,
                    force_launch ? "force_launched" : "requires_force_launch",
                    !reason_t.empty() ? (a.id + " conflicts with " + b.id + ": " + reason_t)
                                      : (a.id + " declares conflict with " + b.id)
                });
            }
        }
    }

    // Pass 4: 4-in-1 ResourceClaim collision matrix
    std::map<std::string, std::map<std::string, AccessMode>> claims_by_resource;
    for (size_t idx : active_indices) {
        const auto& mod = unique_inputs[idx];
        const std::string mod_key = to_lower_ascii(mod.id);
        for (const auto& c : extract_claims(mod)) {
            auto& owners = claims_by_resource[c.key];
            auto it = owners.find(mod_key);
            if (it == owners.end() || static_cast<uint32_t>(c.mode) > static_cast<uint32_t>(it->second)) {
                owners[mod_key] = c.mode;
            }
        }
    }

    for (const auto& [res_key, owners] : claims_by_resource) {
        if (owners.size() < 2) continue;
        std::vector<std::string> owner_keys;
        owner_keys.reserve(owners.size());
        for (const auto& [k, _] : owners) owner_keys.push_back(k);

        for (size_t i = 0; i < owner_keys.size(); ++i) {
            for (size_t j = i + 1; j < owner_keys.size(); ++j) {
                const auto& a = unique_inputs[index_by_lower[owner_keys[i]]];
                const auto& b = unique_inputs[index_by_lower[owner_keys[j]]];
                const AccessMode mode_a = owners.at(owner_keys[i]);
                const AccessMode mode_b = owners.at(owner_keys[j]);

                if (mode_a == AccessMode::Observe || mode_b == AccessMode::Observe) {
                    continue;
                }

                if (mode_a != AccessMode::Replace && mode_b != AccessMode::Replace) {
                    res.diagnostics.push_back(Diagnostic{
                        Severity::Info,
                        "shared_resource",
                        a.id,
                        b.id,
                        res_key,
                        "coexisting",
                        a.id + " and " + b.id + " share " + res_key + " (" +
                            access_mode_to_string(mode_a) + "/" + access_mode_to_string(mode_b) + ")"
                    });
                    continue;
                }

                if (mode_a == AccessMode::Replace && mode_b == AccessMode::Replace) {
                    if (has_cooperate_waiver(a, b, res_key)) {
                        res.diagnostics.push_back(Diagnostic{
                            Severity::Info,
                            "cooperating",
                            a.id,
                            b.id,
                            res_key,
                            "waived",
                            a.id + " and " + b.id + " cooperate on " + res_key + " via compatible_with"
                        });
                    } else {
                        res.diagnostics.push_back(Diagnostic{
                            Severity::Conflict,
                            "semantic_replace_conflict",
                            a.id,
                            b.id,
                            res_key,
                            force_launch ? "force_launched" : "requires_force_launch",
                            a.id + " and " + b.id + " both claim exclusive replace on " + res_key
                        });
                    }
                    continue;
                }

                if (has_cooperate_waiver(a, b, res_key)) {
                    res.diagnostics.push_back(Diagnostic{
                        Severity::Info,
                        "cooperating",
                        a.id,
                        b.id,
                        res_key,
                        "waived",
                        a.id + " and " + b.id + " cooperate on " + res_key + " via compatible_with"
                    });
                } else {
                    res.diagnostics.push_back(Diagnostic{
                        Severity::Warning,
                        "layer_on_replace",
                        a.id,
                        b.id,
                        res_key,
                        "warned",
                        a.id + " (" + access_mode_to_string(mode_a) + ") overlaps with " +
                            b.id + " (" + access_mode_to_string(mode_b) + ") on " + res_key
                    });
                }
            }
        }
    }

    // Pass 5: Deterministic Topological Sort (Kahn's algorithm + (priority, id) selection)
    std::unordered_set<size_t> active_set(active_indices.begin(), active_indices.end());
    std::unordered_map<size_t, std::set<size_t>> adj;
    std::unordered_map<size_t, int> in_degree;
    for (size_t idx : active_indices) {
        adj[idx];
        in_degree[idx] = 0;
    }

    auto add_edge = [&](const std::string& from_raw, size_t to_idx) {
        const std::string fk = to_lower_ascii(trim_ascii(from_raw));
        auto it = index_by_lower.find(fk);
        if (it == index_by_lower.end()) return;
        const size_t from_idx = it->second;
        if (from_idx == to_idx || !active_set.count(from_idx) || !active_set.count(to_idx)) return;
        if (adj[from_idx].insert(to_idx).second) {
            in_degree[to_idx]++;
        }
    };

    for (size_t idx : active_indices) {
        const auto& mod = unique_inputs[idx];
        for (const auto& dep : mod.depends) add_edge(dep.mod, idx);
        for (const auto& after : mod.load_after) add_edge(after, idx);
        for (const auto& w : mod.compatible_with) {
            if (!w.load_after) continue;
            const std::string tk = to_lower_ascii(trim_ascii(w.mod));
            auto it = index_by_lower.find(tk);
            if (it != index_by_lower.end() && matches_version_range(unique_inputs[it->second].version, w.version)) {
                add_edge(w.mod, idx);
            }
        }
    }

    std::vector<size_t> ready;
    for (size_t idx : active_indices) {
        if (in_degree[idx] == 0) ready.push_back(idx);
    }

    int32_t order_idx = 0;
    while (!ready.empty()) {
        std::sort(ready.begin(), ready.end(), [&](size_t a, size_t b) {
            return mod_priority_less(unique_inputs[a], unique_inputs[b]);
        });
        const size_t cur = ready.front();
        ready.erase(ready.begin());

        res.mods[cur].load_order = order_idx++;
        res.load_order.push_back(unique_inputs[cur].id);

        for (size_t next : adj[cur]) {
            if (--in_degree[next] == 0) {
                ready.push_back(next);
            }
        }
    }

    for (size_t idx : active_indices) {
        if (in_degree[idx] > 0) {
            auto& st = res.mods[idx];
            st.state = LifecycleState::Failed;
            st.load_order = -1;
            st.reason = "cyclic load order dependency";
            res.diagnostics.push_back(Diagnostic{
                Severity::Fatal,
                "cyclic_dependency",
                unique_inputs[idx].id,
                "",
                "order:cycle",
                "blocked",
                unique_inputs[idx].id + " is involved in a cyclic depends/load_after graph"
            });
        }
    }

    return res;
}

std::string format_diagnostics_json(const ResolutionResult& res, std::string_view stage_completed) {
    std::ostringstream oss;
    oss << "{\"stage_completed\":" << fc::json::quote(stage_completed)
        << ",\"force_launched\":" << (res.force_launched ? "true" : "false")
        << ",\"has_fatal_errors\":" << (res.has_fatal_errors() ? "true" : "false")
        << ",\"has_semantic_conflicts\":" << (res.has_semantic_conflicts() ? "true" : "false")
        << ",\"mods\":[";
    for (size_t i = 0; i < res.mods.size(); ++i) {
        const auto& m = res.mods[i];
        oss << (i == 0 ? "" : ",")
            << "{\"id\":" << fc::json::quote(m.id)
            << ",\"stage\":" << fc::json::quote(m.load_stage)
            << ",\"priority\":" << m.priority
            << ",\"load_order\":" << m.load_order
            << ",\"state\":" << fc::json::quote(lifecycle_state_to_string(m.state))
            << ",\"yielded_to\":" << fc::json::quote(m.yielded_to)
            << ",\"reason\":" << fc::json::quote(m.reason)
            << ",\"claimed_resources\":[";
        for (size_t k = 0; k < m.claimed_resources.size(); ++k) {
            oss << (k == 0 ? "" : ",") << fc::json::quote(m.claimed_resources[k]);
        }
        oss << "]}";
    }
    oss << "],\"conflicts\":[";
    for (size_t i = 0; i < res.diagnostics.size(); ++i) {
        const auto& d = res.diagnostics[i];
        oss << (i == 0 ? "" : ",")
            << "{\"severity\":" << fc::json::quote(severity_to_string(d.severity))
            << ",\"kind\":" << fc::json::quote(d.kind)
            << ",\"mod_a\":" << fc::json::quote(d.mod_a)
            << ",\"mod_b\":" << fc::json::quote(d.mod_b)
            << ",\"resource\":" << fc::json::quote(d.resource)
            << ",\"action_taken\":" << fc::json::quote(d.action_taken)
            << ",\"message\":" << fc::json::quote(d.message)
            << "}";
    }
    oss << "]}";
    return oss.str();
}

} // namespace fc::conflict
