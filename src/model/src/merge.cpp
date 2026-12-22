#include "vsl/model/merge.hpp"
#include "vsl/model/hash.hpp"
#include "vsl/model/validate.hpp"

#include <optional>
#include <unordered_set>
#include <vector>

namespace vsl {
namespace {

/// Text of a ref, or "" when absent. Used only for the package comparison and for
/// deduplicating using clauses, so the allocation is acceptable.
std::string ref_text(const Model& m, u32 ref_id) {
    if (ref_id == kNullId || ref_id >= m.refs.size()) return {};
    return m.format_ref(ref_id);
}

/// Structural key of a UsingRec: its ref plus the structural hash of its mounts, so
/// clauses are compared by content rather than arena-local mount ids.
std::string using_key(const Model& m, const UsingRec& u) {
    std::string key = ref_text(m, u.ref);
    if (u.mounts_cnt != 0) {
        key += "\x1f";
        key += std::to_string(hash_mounts(m, u.mounts_off, u.mounts_cnt));
    }
    return key;
}

}  // namespace

MergeReport merge_from(Model& m, const Model& input, MergeOptions options) {
    MergeReport report;

    // Validate the source up front so a corrupt or cyclic model is rejected before any
    // write reaches `m`'s arenas.
    const ValidateReport vr = validate(input);
    if (!vr.ok) {
        report.ok = false;
        report.error = "merge_from: invalid source model (" + vr.error + ")";
        return report;
    }

    std::optional<Model> snapshot;
    if (&input == &m || (!input.metadata_decls.empty() && !m.metadata_decls.empty())) {
        snapshot.emplace(input);
        snapshot->disambiguate_metadata(m);
    }
    const Model& src = snapshot ? *snapshot : input;
    const std::string dst_pkg = ref_text(m, m.package_ref);
    const std::string src_pkg = ref_text(src, src.package_ref);
    if (options.require_same_package && dst_pkg != src_pkg) {
        report.ok = false;
        report.error = "merge_from: package mismatch ('" + dst_pkg + "' vs '" + src_pkg + "')";
        return report;
    }

    if (options.merge_roots) {
        std::unordered_set<std::string> names;
        for (u32 id : m.root_entries) names.insert(m.format_ref(m.entries.at(id).head));
        for (u32 id : src.root_entries) {
            const auto name = src.format_ref(src.entries[id].head);
            if (!names.insert(name).second) {
                report.ok = false;
                report.error = "merge_from: duplicate root " + name;
                return report;
            }
        }
    }

    // Clone into scratch lists before committing roots and usings.
    std::vector<u32> new_roots;
    new_roots.reserve(src.root_entries.size());
    if (options.merge_roots) {
        for (u32 id : src.root_entries) {
            new_roots.push_back(m.clone_entry_from(src, id));
        }
    }

    // Usings are copied through the string pool so the merged model owns its text.
    std::unordered_set<std::string> have;
    for (const auto& u : m.usings) have.insert(using_key(m, u));

    std::vector<UsingRec> new_usings;
    if (options.merge_usings) {
        for (const auto& u : src.usings) {
            const std::string key = using_key(src, u);
            if (!have.insert(key).second) continue;  // already present
            UsingRec copy;
            copy.ref = m.clone_ref_from(src, u.ref);
            if (u.mounts_cnt != 0) {
                std::vector<u32> ids;
                ids.reserve(u.mounts_cnt);
                for (u32 i = 0; i < u.mounts_cnt; ++i) {
                    ids.push_back(m.clone_mount_from(src, src.chld[u.mounts_off + i]));
                }
                const auto [off, cnt] = m.push_chld(ids);
                copy.mounts_off = off;
                copy.mounts_cnt = cnt;
            }
            new_usings.push_back(copy);
        }
    }

    // Commit.
    if (options.merge_roots || options.merge_usings)
        for (u32 id : src.metadata_decls) m.metadata_decls.push_back(m.clone_entry_from(src, id));
    for (u32 id : new_roots) m.root_entries.push_back(id);
    for (const auto& u : new_usings) m.usings.push_back(u);
    report.roots_added = static_cast<u32>(new_roots.size());
    report.usings_added = static_cast<u32>(new_usings.size());
    return report;
}

bool merge_from(Model& m, const Model& src, std::string* error, MergeOptions options) {
    const MergeReport r = merge_from(m, src, options);
    if (error != nullptr) *error = r.error;
    return r.ok;
}

}  // namespace vsl
