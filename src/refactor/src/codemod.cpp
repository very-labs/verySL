#include "vsl/refactor/codemod.hpp"
#include "field_refs.hpp"

#include "vsl/model/hash.hpp"

#include <algorithm>
#include <stdexcept>
#include <unordered_map>

namespace vsl::refactor {

namespace {

std::string named_type_of_entry(const Model& m, u32 eid) {
    if (eid == kNullId || eid >= m.entries.size()) return {};
    const u32 tid = m.entries[eid].tail;
    if (tid == kNullId || tid >= m.tails.size()) return {};
    const auto& t = m.tails[tid];
    if (t.kind != TailKind::Typed || t.a == kNullId || t.a >= m.types.size()) return {};
    const auto& ty = m.types[t.a];
    if (ty.kind != TypeKind::Named || ty.a == kNullId) return {};
    return m.format_ref(ty.a);
}

bool rename_single_part_ref(Model& m, u32 ref_id, std::string_view from, std::string_view to) {
    if (ref_id == kNullId || ref_id >= m.refs.size()) return false;
    const auto& r = m.refs[ref_id];
    if (r.scope != RefScope::None || r.parts_cnt != 1 || r.parts_off >= m.chld.size()) return false;
    const u32 pid = m.chld[r.parts_off];
    if (pid == kNullId || pid >= m.parts.size()) return false;
    if (m.parts[pid].ordinal != kNoOrdinal) return false;
    if (m.str(m.parts[pid].name) != from) return false;
    m.parts[pid].name = m.intern_string(to);
    return true;
}

size_t apply_rules_to_model(Model& m, const std::vector<CodemodRule>& rules) {
    std::unordered_map<u32, std::string> owner_types;
    const auto scopes = m.scope_entries();
    auto refresh_owner_types = [&]() {
        owner_types.clear();
        for (const auto& scope : scopes) {
            if (scope.parent_id) owner_types[scope.entry_id] = named_type_of_entry(m, scope.parent_id);
        }
    };
    refresh_owner_types();

    size_t count = 0;
    for (const auto& rule : rules) {
        if (rule.match_name.empty() || rule.new_name.empty() || rule.match_name == rule.new_name) {
            continue;
        }
        if (rule.kind == CodemodOpKind::RenameField) {
            std::vector<bool> renamed(m.entries.size());
            for (const auto& scope : scopes) {
                const u32 eid = scope.entry_id;
                if (!rule.match_owner_type.empty()) {
                    auto it = owner_types.find(eid);
                    if (it == owner_types.end() || it->second != rule.match_owner_type) continue;
                }
                if (rename_single_part_ref(m, m.entries[eid].head, rule.match_name, rule.new_name)) {
                    renamed[eid] = true;
                    ++count;
                }
            }
            auto check_scope = [&](auto first, auto last) {
                bool changed = false, existing = false;
                for (; first != last; ++first) {
                    const u32 eid = *first;
                    if (renamed[eid]) changed = true;
                    else if (m.entries[eid].head && m.format_ref(m.entries[eid].head) == rule.new_name)
                        existing = true;
                }
                if (changed && existing) throw std::runtime_error("field rename conflict: " +
                    rule.match_name + " -> " + rule.new_name + " already exists in this scope");
            };
            check_scope(m.root_entries.begin(), m.root_entries.end());
            for (const auto& c : m.containers) {
                const auto first = m.chld.begin() + c.entries_off;
                check_scope(first, first + c.entries_cnt);
            }
        } else if (rule.kind == CodemodOpKind::RenameType) {
            bool renamed_any = false;
            for (u32 tid = 1; tid < m.types.size(); ++tid) {
                if (m.types[tid].kind == TypeKind::Named) {
                    if (rename_single_part_ref(m, m.types[tid].a, rule.match_name, rule.new_name)) {
                        ++count;
                        renamed_any = true;
                    }
                }
            }
            if (renamed_any) refresh_owner_types();
        } else if (rule.kind == CodemodOpKind::RenameMount) {
            for (u32 mid = 1; mid < m.mounts.size(); ++mid) {
                if (!m.mounts[mid].is_ref && rename_single_part_ref(m, m.mounts[mid].path, rule.match_name, rule.new_name)) {
                    ++count;
                }
            }
        }
    }
    return count;
}

}  // namespace

CodemodReport run_codemod(RefactorWorkspace& ws,
                          const std::vector<CodemodRule>& rules,
                          bool dry_run) {
    CodemodReport report;
    report.dry_run = dry_run;

    std::vector<std::string> doc_paths;
    doc_paths.reserve(ws.documents().size());
    for (const auto& [path, _] : ws.documents()) doc_paths.push_back(path);
    std::sort(doc_paths.begin(), doc_paths.end());

    report.docs_scanned = doc_paths.size();
    RefactorWorkspace before, staged;
    std::unordered_map<std::string, size_t> counts;
    try {
        for (const auto& path : doc_paths) {
            // Compact before indexing so both workspaces share the same entry IDs.
            before.add_document(path, ws.find_document(path)->compact());
        }
        staged = before;
        for (const auto& path : doc_paths) {
            try {
                counts[path] = apply_rules_to_model(*staged.mutable_document(path), rules);
            } catch (const std::exception& ex) {
                throw std::runtime_error(path + ": " + ex.what());
            }
        }
        if (std::any_of(rules.begin(), rules.end(), [](const auto& r) {
                return r.kind == CodemodOpKind::RenameField;
            })) {
            std::string error;
            if (!detail::update_field_refs(before, staged, error)) throw std::runtime_error(error);
        }
    } catch (const std::exception& ex) {
        report.ok = false;
        report.errors.push_back(ex.what());
        return report;
    }
    for (const auto& path : doc_paths) {
        const Model* orig = ws.find_document(path);
        if (!orig) continue;

        try {
            Model& edited = *staged.mutable_document(path);
            const size_t n = counts[path];
            if (n == 0 && hash_model(*orig) == hash_model(edited)) continue;

            CodemodDocResult dr;
            dr.doc_path = path;
            dr.replacements = n;
            dr.forward_patch = diff_models(*orig, edited);
            // Undo runs on the staged arena. Forward simulation may allocate
            // different entry IDs for a renamed declaration.
            dr.inverse_patch = diff_models(edited, *orig);
            dr.updated_model = std::move(edited);

            report.total_replacements += n;
            ++report.docs_modified;
            report.results.push_back(std::move(dr));
        } catch (const std::exception& ex) {
            report.ok = false;
            report.errors.push_back("codemod failed for " + path + ": " + ex.what());
            return report;
        }
    }

    // All-or-nothing commit to workspace once every document succeeded.
    if (!dry_run) {
        for (const auto& dr : report.results) {
            if (Model* mut = ws.mutable_document(dr.doc_path)) {
                *mut = dr.updated_model;
            }
        }
    }

    return report;
}

bool undo_codemod(RefactorWorkspace& ws, const CodemodReport& report, std::string& err) {
    if (report.dry_run) return true;
    // Stage all restored models first for all-or-nothing atomicity.
    std::vector<std::pair<std::string, Model>> restored;
    restored.reserve(report.results.size());
    for (const auto& dr : report.results) {
        const Model* cur = ws.find_document(dr.doc_path);
        if (!cur) {
            err = "cannot undo missing document: " + dr.doc_path;
            return false;
        }
        try {
            restored.emplace_back(dr.doc_path, apply_patch(*cur, dr.inverse_patch));
        } catch (const std::exception& ex) {
            err = "undo failed for " + dr.doc_path + ": " + ex.what();
            return false;
        }
    }
    for (auto& [path, m] : restored) {
        if (Model* mut = ws.mutable_document(path)) {
            *mut = std::move(m);
        }
    }
    return true;
}

}  // namespace vsl::refactor
