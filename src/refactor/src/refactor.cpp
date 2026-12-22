#include "vsl/refactor/refactor.hpp"
#include "field_refs.hpp"

#include "vsl/model/hash.hpp"
#include "vsl/sema/uid.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <system_error>
#include <unordered_map>
#include <unordered_set>

namespace vsl::refactor {

namespace {

bool valid_identifier(std::string_view s) {
    if (s.empty()) return false;
    for (size_t i = 0; i < s.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        const bool ok = (i == 0) ? (std::isalpha(c) || c == '_') : (std::isalnum(c) || c == '_');
        if (!ok) return false;
    }
    return true;
}

/// `dot_separated` selects the idiomatic separator for a bare relative
/// reference (`A.B.C`); absolute references always use slashes.
u32 make_ref(Model& m, RefScope scope, u32 up_levels, const std::vector<std::string>& segments,
             bool dot_separated = false) {
    std::vector<u32> pids;
    pids.reserve(segments.size());
    for (size_t i = 0; i < segments.size(); ++i) {
        PartRec p;
        p.sep = (i == 0) ? PartSep::First : (dot_separated ? PartSep::Dot : PartSep::Slash);
        const std::string_view part = segments[i];
        if (part.starts_with('#')) {
            const auto* end = part.data() + part.size();
            const auto result = std::from_chars(part.data() + 1, end, p.ordinal);
            if (result.ec != std::errc{} || result.ptr != end) p.ordinal = kNoOrdinal;
        }
        if (p.ordinal == kNoOrdinal) {
            p.quoted = part.size() >= 2 && part.front() == '`' && part.back() == '`';
            if (p.quoted) {
                std::string raw;
                for (size_t k = 1; k + 1 < part.size(); ++k) {
                    raw.push_back(part[k]);
                    if (part[k] == '`' && part[k + 1] == '`') ++k;
                }
                p.name = m.intern_string(raw);
            } else p.name = m.intern_string(part);
        }
        pids.push_back(m.add_part(p));
    }
    auto [off, cnt] = m.push_chld(pids);
    RefRec r;
    r.scope = scope;
    r.up_levels = up_levels;
    r.parts_off = off;
    r.parts_cnt = cnt;
    return m.add_ref(r);
}

/// Every (from_path, ref_id) pair reachable in the document.
struct RefSite {
    std::string from_path;
    u32 ref_id = kNullId;
    RefRole role = RefRole::Value;
};


/// Collect every reference site, dropping an Entry's own declaration name.
///
/// A head reference that resolves back to its own Entry is the declaration's
/// NAME, not a reference to the entity. Rewriting it would corrupt the
/// declaration (turning `Target : int32 = 2` into `/g/Outer/Target : int32 = 2`).
std::vector<RefSite> collect_all_sites(const Model& m, const sema::LocalResolver& resolver) {
    std::vector<RefSite> out;
    const std::string frame_path = (m.package_ref ? m.format_ref(m.package_ref) : std::string()) + "/";
    for (const auto& site : m.entry_references(kNullId)) {
        if (site.role != RefRole::Decorator && site.role != RefRole::Metadata)
            out.push_back({frame_path, site.ref_id, site.role});
    }
    for (const auto& w : sema::walk_entries(m)) {
        for (const auto& site : m.entry_references(w.entry_id)) {
            if (site.role == RefRole::Decorator || site.role == RefRole::Metadata) continue;
            if (site.role == RefRole::Head && site.ref_id == m.entries[w.entry_id].head) {
                if (w.canonical_path.substr(w.canonical_path.rfind('/') + 1).starts_with('#')) continue;
                std::string resolved;
                if (resolver.resolve(w.canonical_path, site.ref_id, resolved) && resolved == w.canonical_path)
                    continue;
            }
            out.push_back({w.canonical_path, site.ref_id, site.role});
        }
    }
    return out;
}

std::string last_segment_of(const std::string& path) {
    const size_t slash = path.rfind('/');
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

std::vector<std::string> path_segments(const std::string& path) {
    std::vector<std::string> out;
    size_t start = 0;
    while (start < path.size()) {
        if (path[start] == '/') { ++start; continue; }
        size_t next = start;
        bool quoted = false;
        for (; next < path.size(); ++next) {
            if (path[next] == '`') quoted = !quoted;
            if (!quoted && path[next] == '/') break;
        }
        out.push_back(path.substr(start, next - start));
        if (next == path.size()) break;
        start = next + 1;
    }
    return out;
}

std::string metadata_prefix(const Model& m) {
    return m.package_ref ? m.format_ref(m.package_ref) + "/" : std::string();
}

bool rename_metadata(const RefactorRequest& req, RefactorPlan& out, bool workspace) {
    const auto old_name = last_segment_of(req.target_path.substr(1));
    std::vector<std::string> docs;
    if (workspace) {
        for (const auto& [doc, _] : req.workspace->documents()) docs.push_back(doc);
        std::sort(docs.begin(), docs.end());
    } else docs.emplace_back();
    auto model_for = [&](const std::string& doc) -> const Model& {
        return workspace ? *req.workspace->find_document(doc) : req.model;
    };
    const Model* owner = nullptr;
    u32 declaration = kNullId;
    for (const auto& doc : docs) {
        const auto& m = model_for(doc);
        if (req.target_path != "!" + old_name && req.target_path != "!" + metadata_prefix(m) + old_name) continue;
        for (auto eid : m.metadata_decls) {
            if (m.format_ref(m.entries[eid].head) != old_name) continue;
            if (owner) { out.error = "ambiguous metadata declaration: " + req.target_path; return false; }
            owner = &m;
            declaration = eid;
            out.target_doc = doc;
        }
    }
    if (!owner) { out.error = "unknown metadata declaration: " + req.target_path; return false; }
    for (auto eid : owner->metadata_decls) {
        if (owner->format_ref(owner->entries[eid].head) == req.new_name) {
            out.error = "metadata name already in use: !" + req.new_name;
            return false;
        }
    }
    const auto prefix = metadata_prefix(*owner);
    const bool exported = !prefix.empty() && valid_identifier(old_name);
    out.new_path = "!" + prefix + req.new_name;
    for (const auto& doc : docs) {
        const auto& before = model_for(doc);
        const bool local = &before == owner;
        if (!local && !exported) continue;
        std::vector<u32> sites;
        for (u32 mid = 1; mid < before.mounts.size(); ++mid) {
            const auto& mount = before.mounts[mid];
            if (!mount.is_ref) continue;
            const auto name = before.format_ref(mount.path);
            if ((local && name == old_name) || (exported && name == prefix + old_name)) sites.push_back(mid);
        }
        if (!local && sites.empty()) continue;
        Model after = before;
        std::vector<std::string> touched;
        auto record_sites = [&](u32 off, u32 count, const std::string& path) {
            for (u32 i = 0; i < count; ++i) {
                if (!std::binary_search(sites.begin(), sites.end(), before.chld[off + i])) continue;
                touched.push_back(path);
                return;
            }
        };
        if (!sites.empty()) {
            if (before.package_ref) record_sites(before.package_mounts_off, before.package_mounts_cnt,
                                                 before.format_ref(before.package_ref));
            for (const auto& u : before.usings) record_sites(u.mounts_off, u.mounts_cnt, before.format_ref(u.ref));
            for (const auto& w : sema::walk_entries(before)) {
                const auto& e = before.entries[w.entry_id];
                record_sites(e.mounts_off, e.mounts_cnt, w.canonical_path);
            }
            for (u32 id : before.metadata_decls) {
                const auto& e = before.entries[id];
                record_sites(e.mounts_off, e.mounts_cnt, "!" + before.format_ref(e.head));
            }
        }
        if (local) after.entries[declaration].head = make_ref(after, RefScope::None, 0, {req.new_name});
        for (auto mid : sites) {
            auto& mount = after.mounts[mid];
            auto segments = sema::LocalResolver::ref_segments(before, mount.path);
            if (segments.empty()) { out.error = "invalid metadata reference"; return false; }
            segments.back() = req.new_name;
            mount.path = make_ref(after, before.refs[mount.path].scope, 0, segments);
        }
        if (local) {
            out.before_hash = hash_model(before);
            out.after_hash = hash_model(after);
            out.abi = sema::classify_change(before, after);
        }
        if (workspace) {
            DocumentPlan change;
            change.doc = doc;
            change.before_hash = hash_model(before);
            change.after_hash = hash_model(after);
            if (change.before_hash == change.after_hash) continue;
            change.patch = diff_models(before, after);
            change.rewritten_refs = std::move(touched);
            out.documents.push_back(std::move(change));
        } else {
            out.patch = diff_models(before, after);
            out.rewritten_refs = std::move(touched);
        }
    }
    out.ok = true;
    return true;
}


/// Container id whose entries are the children of `parent_path`.
/// `parent_path.empty()` means the document root.
u32 container_for_parent(const Model& m, const std::string& parent_path) {
    if (parent_path.empty()) return kNullId;  // caller treats kNullId as root
    for (const auto& w : sema::walk_entries(m)) {
        if (w.canonical_path == parent_path) return m.body_container_of(w.entry_id);
    }
    return kNullId;
}

}  // namespace

// ---------------------------------------------------------------------------
// Registry
// ---------------------------------------------------------------------------

void RefactorRegistry::register_refactor(std::shared_ptr<IRefactor> r) {
    if (!r) return;
    for (const auto& existing : refactors_) {
        if (existing->id() == r->id()) return;  // ids are stable; ignore duplicates
    }
    refactors_.push_back(std::move(r));
    std::stable_sort(refactors_.begin(), refactors_.end(),
                     [](const std::shared_ptr<IRefactor>& a, const std::shared_ptr<IRefactor>& b) {
                         if (a->priority() != b->priority()) return a->priority() < b->priority();
                         return a->id() < b->id();
                     });
    ++generation_;
}

bool RefactorRegistry::unregister_refactor(std::string_view id) {
    auto it = std::find_if(refactors_.begin(), refactors_.end(),
                           [&](const std::shared_ptr<IRefactor>& r) { return r->id() == id; });
    if (it == refactors_.end()) return false;
    refactors_.erase(it);
    ++generation_;
    return true;
}

const IRefactor* RefactorRegistry::find(std::string_view id) const {
    for (const auto& r : refactors_) {
        if (r->id() == id) return r.get();
    }
    return nullptr;
}

RefactorRegistry builtin_registry() {
    RefactorRegistry reg;
    reg.register_refactor(std::make_shared<RenameRefactor>());
    reg.register_refactor(std::make_shared<WorkspaceRenameRefactor>());
    reg.register_refactor(std::make_shared<WorkspaceMoveRefactor>());
    reg.register_refactor(std::make_shared<ChangeTypeRefactor>());
    reg.register_refactor(std::make_shared<ExtractRefactor>());
    reg.register_refactor(std::make_shared<InlineRefactor>());
    reg.register_refactor(std::make_shared<WorkspaceChangeTypeRefactor>());
    reg.register_refactor(std::make_shared<WorkspaceExtractRefactor>());
    reg.register_refactor(std::make_shared<WorkspaceInlineRefactor>());
    reg.register_refactor(std::make_shared<MoveRefactor>());
    return reg;
}

// ---------------------------------------------------------------------------
// Engine
// ---------------------------------------------------------------------------

RefactorPlan RefactorEngine::plan(const RefactorRequest& req) const {
    RefactorPlan out;
    out.kind = req.kind;
    out.target_path = req.target_path;
    if ((req.kind == "move" || req.kind == "move.workspace" || req.kind == "extract" ||
         req.kind == "extract.workspace" || req.kind == "inline" || req.kind == "inline.workspace") &&
        last_segment_of(req.target_path).starts_with('#')) {
        out.error = "structural refactoring requires an object member, not a list position: " + req.target_path;
        return out;
    }
    if (!reg_) {
        out.error = "no refactor registry";
        return out;
    }
    const IRefactor* r = reg_->find(req.kind);
    if (!r) {
        out.error = "unknown refactor kind: " + req.kind;
        return out;
    }
    if (!r->plan(req, out)) {
        if (out.error.empty()) out.error = "refactor " + req.kind + " produced no plan";
        return out;
    }
    return out;
}

bool RefactorEngine::apply(const RefactorPlan& p, const Model& base, Model& out, std::string& err) {
    if (!p.ok) {
        err = "plan is not ok: " + p.error;
        return false;
    }
    if (!p.documents.empty()) {
        err = "this is a workspace plan (" + std::to_string(p.documents.size()) +
              " document(s)); use apply_workspace";
        return false;
    }
    if (p.before_hash != 0 && hash_model(base) != p.before_hash) {
        err = "base model hash mismatch";
        return false;
    }
    try {
        out = apply_patch(base, p.patch);
    } catch (const std::exception& ex) {
        err = ex.what();
        return false;
    }
    return true;
}

bool RefactorEngine::apply_workspace(const RefactorPlan& p, RefactorWorkspace& ws,
                                     std::string& err) {
    if (!p.ok) {
        err = "plan is not ok: " + p.error;
        return false;
    }
    if (p.documents.empty()) {
        err = "plan has no per-document patches";
        return false;
    }
    // Stage ONLY the documents the plan touches. Copying the whole workspace
    // costs O(documents x model size); a refactor that changes two files in a
    // large project should not pay for every other file.
    std::unordered_map<std::string, Model> staged;
    for (const auto& dp : p.documents) {
        const Model* m = ws.find_document(dp.doc);
        if (!m) {
            err = "plan references a document that is not in the workspace: " + dp.doc;
            return false;
        }
        if (dp.before_hash != 0 && hash_model(*m) != dp.before_hash) {
            err = dp.doc + ": base model hash mismatch";
            return false;
        }
        staged.emplace(dp.doc, *m);
    }
    for (const auto& dp : p.documents) {
        Model& m = staged.at(dp.doc);
        try {
            m = apply_patch(m, dp.patch);
        } catch (const std::exception& ex) {
            err = dp.doc + ": " + ex.what();
            return false;
        }
    }
    // Nothing has been written to `ws` yet, so a failure above leaves it intact.
    for (auto& [doc, model] : staged) ws.add_document(doc, std::move(model));
    return true;
}

bool RefactorEngine::undo_workspace(const RefactorPlan& p, const RefactorWorkspace& original,
                                    const RefactorWorkspace& refactored, RefactorWorkspace& out,
                                    std::string& err) {
    if (!p.ok) {
        err = "plan is not ok: " + p.error;
        return false;
    }
    if (p.documents.empty()) {
        err = "plan has no per-document patches";
        return false;
    }
    // Same staging discipline as apply_workspace: only touched documents.
    std::unordered_map<std::string, Model> staged;
    for (const auto& dp : p.documents) {
        const Model* after = refactored.find_document(dp.doc);
        if (!after || !original.find_document(dp.doc)) {
            err = "plan references a document missing from the workspace: " + dp.doc;
            return false;
        }
        staged.emplace(dp.doc, *after);
    }
    for (const auto& dp : p.documents) {
        const Model* before = original.find_document(dp.doc);
        Model& after = staged.at(dp.doc);
        try {
            const Patch inv = invert_patch(*before, dp.patch);
            after = apply_patch(after, inv);
        } catch (const std::exception& ex) {
            err = dp.doc + ": " + ex.what();
            return false;
        }
    }
    out = refactored;
    for (auto& [doc, model] : staged) out.add_document(doc, std::move(model));
    return true;
}

bool RefactorEngine::undo(const RefactorPlan& p, const Model& original, const Model& refactored,
                          Model& out, std::string& err) {
    if (!p.ok) {
        err = "plan is not ok: " + p.error;
        return false;
    }
    if (!p.documents.empty()) {
        err = "this is a workspace plan (" + std::to_string(p.documents.size()) +
              " document(s)); use undo_workspace";
        return false;
    }
    try {
        // The inverse is derived from the forward simulation, which must start
        // from the document the patch was computed from.
        const Patch inv = invert_patch(original, p.patch);
        out = apply_patch(refactored, inv);
    } catch (const std::exception& ex) {
        err = ex.what();
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Built-in: rename
// ---------------------------------------------------------------------------


std::vector<ResolvedReference> find_references(const RefactorWorkspace& ws,
                                               std::string_view target_doc,
                                               std::string_view target_path,
                                               bool include_prefixes) {
    std::vector<ResolvedReference> out;
    const WorkspaceResolver wres(ws);
    for (const auto& doc : wres.documents()) {
        const Model* m = ws.find_document(doc);
        const auto* lr = wres.resolver_for(doc);
        if (!m || !lr) continue;
        for (const auto& site : collect_all_sites(*m, *lr)) {
            WorkspaceResolver::Target t;
            if (!wres.resolve(doc, site.from_path, site.ref_id, t)) continue;
            if (t.doc != target_doc) continue;
            if (t.path != target_path) {
                if (!include_prefixes || !t.path.starts_with(target_path) || t.path[target_path.size()] != '/') continue;
                const auto suffix = std::string_view(t.path).substr(target_path.size());
                size_t segs = 0;
                bool in_bt = false;
                for (char c : suffix) {
                    if (c == '`') in_bt = !in_bt;
                    else if (c == '/' && !in_bt) ++segs;
                }
                if (segs >= m->refs[site.ref_id].parts_cnt) continue;
            }
            ResolvedReference r;
            r.doc = doc;
            r.from_path = site.from_path;
            r.ref_id = site.ref_id;
            r.ref_text = m->format_ref(site.ref_id);
            r.target_doc = t.doc;
            r.target_path = t.path;
            out.push_back(std::move(r));
        }
    }
    return out;
}

bool RenameRefactor::plan(const RefactorRequest& req, RefactorPlan& out) const {
    if (!valid_identifier(req.new_name)) {
        out.error = "new name is not a valid identifier: " + req.new_name;
        return false;
    }

    if (req.target_path.starts_with('!')) return rename_metadata(req, out, false);
    if (last_segment_of(req.target_path).starts_with('#')) {
        out.error = "list positions cannot be renamed: " + req.target_path;
        return false;
    }
    const sema::LocalResolver before_resolver(req.model);
    if (!before_resolver.has(req.target_path)) {
        out.error = "target path not found: " + req.target_path;
        return false;
    }

    // A rename that would collide with an existing peer makes the resulting
    // canonical path ambiguous, and reference rewriting would have to guess.
    // Refuse rather than silently produce a path the caller did not ask for.
    const std::string parent = req.target_path.substr(0, req.target_path.rfind('/'));
    const std::string intended = parent + "/" + req.new_name;
    if (before_resolver.has(intended)) {
        out.error = "rename would collide with an existing entry at " + intended;
        return false;
    }

    auto is_path_in_subtree = [](std::string_view p, std::string_view root) {
        return p == root || (p.size() > root.size() && p.compare(0, root.size(), root) == 0 &&
                             p[root.size()] == '/');
    };
    auto remap_subtree_path = [&](const std::string& p, std::string_view old_root,
                                  const std::string& new_root) -> std::string {
        if (!is_path_in_subtree(p, old_root)) return p;
        return new_root + p.substr(old_root.size());
    };

    // Sites that currently resolve to the target or any of its descendants.
    struct RenameTarget {
        RefSite site;
        std::string new_target;
        size_t tail_depth = 0;  // 0 for target itself, >0 for descendants
    };
    std::vector<RefSite> all_sites = collect_all_sites(req.model, before_resolver);
    std::vector<RenameTarget> targets;
    for (const auto& s : all_sites) {
        std::string resolved;
        if (before_resolver.resolve(s.from_path, s.ref_id, resolved) &&
            is_path_in_subtree(resolved, req.target_path)) {
            const std::string suffix = resolved.substr(req.target_path.size());
            const size_t depth = static_cast<size_t>(std::count(suffix.begin(), suffix.end(), '/'));
            targets.push_back({s, intended + suffix, depth});
        }
    }

    Model m = req.model;
    const std::string old_last = last_segment_of(req.target_path);

    // 1. Rename the target entry's own head.
    u32 target_eid = kNullId;
    for (const auto& w : sema::walk_entries(m)) {
        if (w.canonical_path == req.target_path) {
            target_eid = w.entry_id;
            break;
        }
    }
    if (target_eid == kNullId) {
        out.error = "target entry not found: " + req.target_path;
        return false;
    }
    const u32 old_head = m.entries[target_eid].head;
    const RefScope head_scope = (old_head != kNullId) ? m.refs[old_head].scope : RefScope::None;
    const u32 head_up = (old_head != kNullId) ? m.refs[old_head].up_levels : 0;
    m.entries[target_eid].head = make_ref(m, head_scope, head_up, {req.new_name});

    // 2. Rewrite every reference that resolved to the old path or a descendant,
    //    keeping the author's scope style where that still resolves correctly.
    std::unordered_set<u32> rewritten_ids;
    for (const auto& rt : targets) {
        const auto& s = rt.site;
        if (!rewritten_ids.insert(s.ref_id).second) continue;
        const RefRec old_ref = m.refs[s.ref_id];
        std::vector<std::string> segs = sema::LocalResolver::ref_segments(req.model, s.ref_id);
        if (segs.size() <= rt.tail_depth) {
            // Internal relative reference that never named `old_last`; leave as-is
            // and let Step 3 verify from `post_from`.
            continue;
        }
        if (segs[segs.size() - 1 - rt.tail_depth] == old_last) {
            segs[segs.size() - 1 - rt.tail_depth] = req.new_name;
        } else {
            segs = path_segments(rt.new_target);
        }
        const bool dot_sep = (old_ref.scope == RefScope::None);
        const u32 nid = make_ref(m, old_ref.scope, old_ref.up_levels, segs, dot_sep);
        m.refs[s.ref_id] = m.refs[nid];
    }

    // 3. Verify each rewritten site now resolves to its intended path; fall back
    //    to an absolute reference when the original style no longer resolves.
    const sema::LocalResolver after_resolver(m);
    const std::string new_path = intended;
    for (const auto& rt : targets) {
        const auto& s = rt.site;
        const std::string post_from = remap_subtree_path(s.from_path, req.target_path, new_path);
        std::string resolved;
        const bool ok = after_resolver.resolve(post_from, s.ref_id, resolved) &&
                        resolved == rt.new_target;
        if (ok) continue;
        const u32 nid = make_ref(m, RefScope::Abs, 0, path_segments(rt.new_target));
        m.refs[s.ref_id] = m.refs[nid];
        ++out.absolute_fallbacks;
    }

    // 4. Record which entries had references rewritten.
    std::unordered_set<std::string> touched;
    for (const auto& rt : targets) touched.insert(rt.site.from_path);
    out.rewritten_refs.assign(touched.begin(), touched.end());
    std::sort(out.rewritten_refs.begin(), out.rewritten_refs.end());

    // 5. Build the plan as an invertible L0 patch.
    out.before_hash = hash_model(req.model);
    out.after_hash = hash_model(m);
    out.patch = diff_models(req.model, m);
    out.new_path = new_path;
    out.abi = sema::classify_change(req.model, m);

    if (out.absolute_fallbacks > 0) {
        out.warnings.push_back(std::to_string(out.absolute_fallbacks) +
                               " reference(s) were rewritten in absolute form");
    }
    out.ok = true;
    return true;
}



bool detail::update_field_refs(const RefactorWorkspace& before, RefactorWorkspace& after,
                               std::string& error) {
    const WorkspaceResolver old_index(before), new_index(after);
    const auto docs = old_index.documents();
    std::unordered_set<std::string> renamed;
    for (const auto& doc : docs) {
        const auto& a = *before.find_document(doc);
        const auto& b = *after.find_document(doc);
        for (const auto& entry : a.entries) {
            if (!entry.head || a.format_ref(entry.head) == b.format_ref(entry.head)) continue;
            const auto& ref = a.refs[entry.head];
            renamed.emplace(a.str(a.parts[a.chld[ref.parts_off]].name));
        }
    }
    if (renamed.empty()) return true;
    if (!old_index.duplicate_packages().empty()) {
        error = "ambiguous workspace package: " + old_index.duplicate_packages().front();
        return false;
    }
    std::unordered_map<std::string, std::unordered_map<std::string, std::string>> paths;
    for (const auto& doc : docs) {
        const auto& old = old_index.resolver_for(doc)->by_path();
        std::unordered_map<u32, std::string> by_id;
        for (const auto& [path, id] : new_index.resolver_for(doc)->by_path()) by_id[id] = path;
        for (const auto& [path, id] : old) paths[doc][path] = by_id.at(id);
    }
    for (const auto& doc : docs) {
        const auto& original = *before.find_document(doc);
        auto& m = *after.mutable_document(doc);
        for (const auto& s : collect_all_sites(original, *old_index.resolver_for(doc))) {
            // Type and decorator names have their own codemod rules. Payload
            // references are still Value/Eval sites, even under decorators.
            if (s.role == RefRole::Type || s.role == RefRole::Decorator) continue;
            WorkspaceResolver::Target target, check;
            if (!old_index.resolve(doc, s.from_path, s.ref_id, target)) {
                const auto& ref = original.refs[s.ref_id];
                for (u32 i = 0; i < ref.parts_cnt; ++i) {
                    const auto& part = original.parts[original.chld[ref.parts_off + i]];
                    if (!renamed.count(std::string(original.str(part.name)))) continue;
                    error = doc + ": cannot safely resolve " + original.format_ref(s.ref_id);
                    return false;
                }
                continue;
            }
            const auto& new_target = paths.at(target.doc).at(target.path);
            const auto from = paths[doc].find(s.from_path);
            const auto& new_from = from == paths[doc].end() ? s.from_path : from->second;
            if (target.path != new_target) {
                // Align from the end so implicit scopes, package prefixes and
                // references to descendants of a renamed field all work.
                auto prior = path_segments(target.path);
                auto next = path_segments(new_target);
                const auto& ref = m.refs[s.ref_id];
                if (prior.size() == next.size() && prior.size() >= ref.parts_cnt) {
                    for (u32 i = 0; i < ref.parts_cnt; ++i) {
                        const auto j = prior.size() - ref.parts_cnt + i;
                        if (prior[j] == next[j]) continue;
                        auto& part = m.parts[m.chld[ref.parts_off + i]];
                        if (part.ordinal != kNoOrdinal) continue;
                        part.name = m.intern_string(next[j]);
                    }
                }
            }
            if (!new_index.resolve(doc, new_from, s.ref_id, check) ||
                check.doc != target.doc || check.path != new_target) {
                error = doc + ": rename would change reference binding at " + s.from_path;
                return false;
            }
        }
    }
    return true;
}

bool WorkspaceRenameRefactor::plan(const RefactorRequest& req, RefactorPlan& out) const {
    if (!req.workspace) {
        out.error = "rename.workspace requires a RefactorWorkspace";
        return false;
    }
    if (!valid_identifier(req.new_name)) {
        out.error = "new name is not a valid identifier: " + req.new_name;
        return false;
    }

    if (req.target_path.starts_with('!')) return rename_metadata(req, out, true);
    if (last_segment_of(req.target_path).starts_with('#')) {
        out.error = "list positions cannot be renamed: " + req.target_path;
        return false;
    }
    const WorkspaceResolver wres(*req.workspace);
    {
        const auto dups = wres.duplicate_packages();
        if (!dups.empty()) {
            out.error = "workspace declares the same package in more than one document: " +
                        dups.front() + "; package-based resolution would be ambiguous";
            return false;
        }
        const auto missing = wres.missing_usings();
        if (!missing.empty()) {
            out.error = "workspace is missing the package `" + missing.front() +
                        "` imported by one of its documents; resolving through `using` "
                        "would silently fall through to the next import";
            return false;
        }
    }

    // Locate the document that declares the target.
    std::string target_doc;
    for (const auto& doc : wres.documents()) {
        if (wres.has(doc, req.target_path)) {
            target_doc = doc;
            break;
        }
    }
    if (target_doc.empty()) {
        out.error = "target path not found in any document: " + req.target_path;
        return false;
    }

    const std::string old_last = last_segment_of(req.target_path);
    const std::string parent = req.target_path.substr(0, req.target_path.rfind('/'));
    const std::string intended = parent + "/" + req.new_name;
    if (wres.has(target_doc, intended)) {
        out.error = "rename would collide with an existing entry at " + intended;
        return false;
    }

    // Work on copies so a failure leaves the caller's workspace untouched.
    RefactorWorkspace staged = *req.workspace;

    // 1. Rename the declaration in its own document.
    {
        Model& m = *staged.mutable_document(target_doc);
        u32 target_eid = kNullId;
        for (const auto& w : sema::walk_entries(m)) {
            if (w.canonical_path == req.target_path) {
                target_eid = w.entry_id;
                break;
            }
        }
        if (target_eid == kNullId) {
            out.error = "target entry not found: " + req.target_path;
            return false;
        }
        const u32 old_head = m.entries[target_eid].head;
        const RefScope hs = (old_head != kNullId) ? m.refs[old_head].scope : RefScope::None;
        const u32 hu = (old_head != kNullId) ? m.refs[old_head].up_levels : 0;
        m.entries[target_eid].head = make_ref(m, hs, hu, {req.new_name});
    }

    // 2. Rewrite every reference, in EVERY document, that resolved to the target.
    //    Resolution uses the ORIGINAL workspace, so we know which references were
    //    genuinely pointing at the target before the rename.
    struct Rewrite {
        std::string doc;
        std::string from_path;
        u32 ref_id;
        std::string new_target;
        size_t tail_depth = 0;
    };
    auto is_in_subtree = [](std::string_view p, std::string_view root) {
        return p == root || (p.size() > root.size() && p.compare(0, root.size(), root) == 0 &&
                             p[root.size()] == '/');
    };
    std::vector<Rewrite> rewrites;
    for (const auto& doc : wres.documents()) {
        const Model* orig = req.workspace->find_document(doc);
        const auto* lr = wres.resolver_for(doc);
        if (!orig || !lr) continue;
        // The shared collector already drops an Entry's own declaration name;
        // duplicating that filter here is how it drifted before.
        for (const auto& s : collect_all_sites(*orig, *lr)) {
            WorkspaceResolver::Target t;
            if (!wres.resolve(doc, s.from_path, s.ref_id, t)) continue;
            if (t.doc != target_doc || !is_in_subtree(t.path, req.target_path)) continue;
            const std::string suffix = t.path.substr(req.target_path.size());
            const size_t depth = static_cast<size_t>(std::count(suffix.begin(), suffix.end(), '/'));
            rewrites.push_back({doc, s.from_path, s.ref_id, intended + suffix, depth});
        }
    }

    // Apply the rewrites per document, preserving scope style where it still
    // resolves; verify against the staged workspace and fall back to absolute.
    std::unordered_map<std::string, std::unordered_set<u32>> done;
    for (const auto& r : rewrites) {
        auto& set = done[r.doc];
        if (!set.insert(r.ref_id).second) continue;
        Model& m = *staged.mutable_document(r.doc);
        const RefRec old_ref = m.refs[r.ref_id];
        std::vector<std::string> segs =
            sema::LocalResolver::ref_segments(*req.workspace->find_document(r.doc), r.ref_id);
        if (segs.size() <= r.tail_depth) {
            // Internal relative reference that never named `old_last`; keep as-is
            // and let verification check it from `post_from`.
            continue;
        }
        if (segs[segs.size() - 1 - r.tail_depth] == old_last) {
            segs[segs.size() - 1 - r.tail_depth] = req.new_name;
        } else {
            segs = path_segments(r.new_target);
        }
        const bool dot_sep = (old_ref.scope == RefScope::None);
        const u32 nid = make_ref(m, old_ref.scope, old_ref.up_levels, segs, dot_sep);
        m.refs[r.ref_id] = m.refs[nid];
    }

    const WorkspaceResolver after(staged);
    std::unordered_map<std::string, u32> fallbacks;
    for (const auto& r : rewrites) {
        std::string post_from = r.from_path;
        if (r.doc == target_doc && is_in_subtree(post_from, req.target_path)) {
            post_from = intended + post_from.substr(req.target_path.size());
        }
        WorkspaceResolver::Target t;
        if (after.resolve(r.doc, post_from, r.ref_id, t) && t.doc == target_doc &&
            t.path == r.new_target) {
            continue;
        }
        Model& m = *staged.mutable_document(r.doc);
        const u32 nid = make_ref(m, RefScope::Abs, 0, path_segments(r.new_target));
        m.refs[r.ref_id] = m.refs[nid];
        ++fallbacks[r.doc];
    }

    // 3. Build one patch per touched document.
    for (const auto& doc : wres.documents()) {
        const Model* before = req.workspace->find_document(doc);
        const Model* now = staged.find_document(doc);
        if (!before || !now) continue;
        if (hash_model(*before) == hash_model(*now)) continue;  // untouched

        DocumentPlan dp;
        dp.doc = doc;
        dp.before_hash = hash_model(*before);
        dp.after_hash = hash_model(*now);
        dp.patch = diff_models(*before, *now);
        dp.absolute_fallbacks = fallbacks[doc];

        std::unordered_set<std::string> touched;
        for (const auto& r : rewrites) {
            if (r.doc == doc) touched.insert(r.from_path);
        }
        dp.rewritten_refs.assign(touched.begin(), touched.end());
        std::sort(dp.rewritten_refs.begin(), dp.rewritten_refs.end());
        out.documents.push_back(std::move(dp));
    }

    out.kind = id();
    out.target_path = req.target_path;
    out.target_doc = target_doc;
    out.new_path = intended;
    out.before_hash = hash_model(*req.workspace->find_document(target_doc));
    out.after_hash = hash_model(*staged.find_document(target_doc));
    out.abi = sema::classify_change(*req.workspace->find_document(target_doc),
                                    *staged.find_document(target_doc));

    u32 total_fallbacks = 0;
    for (const auto& dp : out.documents) total_fallbacks += dp.absolute_fallbacks;
    out.absolute_fallbacks = total_fallbacks;
    if (total_fallbacks > 0) {
        out.warnings.push_back(std::to_string(total_fallbacks) +
                               " reference(s) were rewritten in absolute form");
    }
    if (out.documents.empty()) {
        out.error = "rename produced no changes";
        return false;
    }
    out.ok = true;
    return true;
}


bool WorkspaceMoveRefactor::plan(const RefactorRequest& req, RefactorPlan& out) const {
    if (!req.workspace) {
        out.error = "move.workspace requires a RefactorWorkspace";
        return false;
    }
    const WorkspaceResolver wres(*req.workspace);
    {
        const auto dups = wres.duplicate_packages();
        if (!dups.empty()) {
            out.error = "workspace declares the same package in more than one document: " +
                        dups.front() + "; package-based resolution would be ambiguous";
            return false;
        }
        const auto missing = wres.missing_usings();
        if (!missing.empty()) {
            out.error = "workspace is missing the package `" + missing.front() +
                        "` imported by one of its documents; resolving through `using` "
                        "would silently fall through to the next import";
            return false;
        }
    }

    std::string target_doc;
    for (const auto& doc : wres.documents()) {
        if (wres.has(doc, req.target_path)) {
            target_doc = doc;
            break;
        }
    }
    if (target_doc.empty()) {
        out.error = "target path not found in any document: " + req.target_path;
        return false;
    }
    const std::string dest_doc =
        req.new_parent_doc.empty() ? target_doc : req.new_parent_doc;
    if (!req.workspace->find_document(dest_doc)) {
        out.error = "destination document not found: " + dest_doc;
        return false;
    }
    if (!wres.has(dest_doc, req.new_parent_path)) {
        out.error = "destination parent not found: " + req.new_parent_path;
        return false;
    }
    // Containment cycles are only expressible within ONE document: the moved
    // entry's subtree lives entirely in target_doc, so a destination in another
    // document can never be its descendant. Applying the path-prefix test across
    // documents produced FALSE REFUSALS for nested packages — verified: /a in one
    // document and /a/Box in another made a legitimate move to /a/Box/Inner look
    // like a cycle.
    if (dest_doc == target_doc) {
        if (req.new_parent_path == req.target_path) {
            out.error = "cannot move an entry under itself";
            return false;
        }
        if (req.new_parent_path.rfind(req.target_path + "/", 0) == 0) {
            out.error = "cannot move an entry into its own subtree: " + req.new_parent_path;
            return false;
        }
    }

    const std::string moved_name = last_segment_of(req.target_path);
    const std::string intended = req.new_parent_path + "/" + moved_name;
    if (wres.has(dest_doc, intended)) {
        out.error = "move would collide with an existing entry at " + intended;
        return false;
    }

    // Every path in the moved subtree changes.
    const Model* orig_src = req.workspace->find_document(target_doc);
    if (!orig_src) {
        out.error = "source document missing";
        return false;
    }
    std::unordered_set<std::string> old_subtree;
    for (const auto& w : sema::walk_entries(*orig_src)) {
        if (w.canonical_path == req.target_path ||
            w.canonical_path.rfind(req.target_path + "/", 0) == 0) {
            old_subtree.insert(w.canonical_path);
        }
    }

    // References that resolve into the subtree, across every document.
    struct Rewrite {
        std::string doc;
        std::string from_path;
        u32 ref_id;
        std::string new_target;
    };
    std::vector<Rewrite> rewrites;
    struct InternalTarget {
        bool hits_subtree = false;
        std::string new_target;
    };
    std::vector<InternalTarget> src_internal;
    for (const auto& doc : wres.documents()) {
        const Model* orig = req.workspace->find_document(doc);
        const auto* lr = wres.resolver_for(doc);
        if (!orig || !lr) continue;
        for (const auto& s : collect_all_sites(*orig, *lr)) {
            const bool inside_moved =
                (doc == target_doc && old_subtree.find(s.from_path) != old_subtree.end());
            WorkspaceResolver::Target t;
            const bool hits = wres.resolve(doc, s.from_path, s.ref_id, t) &&
                              t.doc == target_doc &&
                              old_subtree.find(t.path) != old_subtree.end();
            if (inside_moved) {
                InternalTarget it;
                it.hits_subtree = hits;
                if (hits) it.new_target = intended + t.path.substr(req.target_path.size());
                src_internal.push_back(std::move(it));
                continue;
            }
            if (!hits) continue;
            const std::string suffix = t.path.substr(req.target_path.size());
            rewrites.push_back({doc, s.from_path, s.ref_id, intended + suffix});
        }
    }

    RefactorWorkspace staged = *req.workspace;

    // 1. Detach from the source container.
    u32 target_eid = kNullId;
    {
        Model& src = *staged.mutable_document(target_doc);
        for (const auto& w : sema::walk_entries(src)) {
            if (w.canonical_path == req.target_path) {
                target_eid = w.entry_id;
                break;
            }
        }
        if (target_eid == kNullId) {
            out.error = "target entry not found: " + req.target_path;
            return false;
        }
        const std::string old_parent =
            req.target_path.substr(0, req.target_path.rfind('/'));
        const std::string pkg = (src.package_ref != kNullId)
                                    ? src.format_ref(src.package_ref) : std::string();
        const bool src_is_root = (old_parent == pkg) || old_parent.empty();
        const u32 src_cid = src_is_root ? kNullId : container_for_parent(src, old_parent);
        std::vector<u32> src_entries;
        if (src_cid == kNullId) {
            src_entries = src.root_entries;
        } else if (src_cid < src.containers.size()) {
            const auto& c = src.containers[src_cid];
            src_entries.assign(src.chld.begin() + c.entries_off,
                               src.chld.begin() + c.entries_off + c.entries_cnt);
        }
        src_entries.erase(std::remove(src_entries.begin(), src_entries.end(), target_eid),
                          src_entries.end());
        if (src_cid == kNullId) {
            src.root_entries = src_entries;
        } else {
            auto [off, cnt] = src.push_chld(src_entries);
            src.containers[src_cid].entries_off = off;
            src.containers[src_cid].entries_cnt = cnt;
        }
    }

    // 2. Clone the subtree (from the ORIGINAL source, before detaching) into the
    //    destination and attach it.
    {
        Model& dst = *staged.mutable_document(dest_doc);
        const u32 dst_cid = container_for_parent(dst, req.new_parent_path);
        if (dst_cid == kNullId || dst_cid >= dst.containers.size()) {
            out.error = "destination is not a container-bearing entry: " + req.new_parent_path;
            return false;
        }
        if (dst.containers[dst_cid].kind == ContainerKind::Bracket) {
            out.error = "move requires an object destination: " + req.new_parent_path;
            return false;
        }
        const auto first_mount = dst.mounts.size();
        const u32 cloned = dst.clone_entry_from(*orig_src, target_eid);
        if (dest_doc != target_doc) {
            const auto prefix = metadata_prefix(*orig_src);
            for (size_t i = first_mount; i < dst.mounts.size(); ++i) {
                auto& mount = dst.mounts[i];
                if (!mount.is_ref || dst.refs[mount.path].scope == RefScope::Abs) continue;
                const auto name = dst.format_ref(mount.path);
                if (prefix.empty() || !valid_identifier(name)) {
                    out.error = "cannot move a file-local metadata reference across documents: !" + name;
                    return false;
                }
                mount.path = make_ref(dst, RefScope::Abs, 0, path_segments(prefix + name));
            }
        }
        const auto& c = dst.containers[dst_cid];
        std::vector<u32> dst_entries(dst.chld.begin() + c.entries_off,
                                     dst.chld.begin() + c.entries_off + c.entries_cnt);
        dst_entries.push_back(cloned);
        auto [off, cnt] = dst.push_chld(dst_entries);
        dst.containers[dst_cid].entries_off = off;
        dst.containers[dst_cid].entries_cnt = cnt;

        // Map internal references from the cloned subtree in `dest_doc` (1:1 order
        // with `src_internal` because `clone_entry_from` preserves subtree order).
        if (!src_internal.empty()) {
            const sema::LocalResolver dst_lr(dst);
            std::vector<RefSite> dst_internal;
            for (const auto& s : collect_all_sites(dst, dst_lr)) {
                if (s.from_path == intended ||
                    (s.from_path.size() > intended.size() &&
                     s.from_path.compare(0, intended.size(), intended) == 0 &&
                     s.from_path[intended.size()] == '/')) {
                    dst_internal.push_back(s);
                }
            }
            if (dst_internal.size() == src_internal.size()) {
                for (size_t k = 0; k < dst_internal.size(); ++k) {
                    if (src_internal[k].hits_subtree) {
                        rewrites.push_back({dest_doc, dst_internal[k].from_path,
                                            dst_internal[k].ref_id, src_internal[k].new_target});
                    }
                }
            } else {
                out.warnings.push_back("skipped internal reference rewrites in moved subtree (site count mismatch)");
            }
        }
    }

    // 3. Rewrite references; verify each lands on the intended new path.
    std::unordered_map<std::string, std::unordered_set<u32>> done;
    for (const auto& r : rewrites) {
        auto& set = done[r.doc];
        if (!set.insert(r.ref_id).second) continue;
        Model& m = *staged.mutable_document(r.doc);
        const RefRec old_ref = m.refs[r.ref_id];
        // The entry keeps its name, so the candidate keeps the original
        // segments: what changed is where they resolve from. Verification below
        // decides whether that still lands on the moved subtree.
        const std::vector<std::string> segs = sema::LocalResolver::ref_segments(m, r.ref_id);
        const bool dot_sep = (old_ref.scope == RefScope::None);
        const u32 nid = make_ref(m, old_ref.scope, old_ref.up_levels, segs, dot_sep);
        m.refs[r.ref_id] = m.refs[nid];
    }

    // Verification with an ordered candidate list. Each candidate is tried and
    // checked; only when all fail do we fall back to an absolute reference.
    //
    //   1. the original segments (best when only the prefix moved within scope)
    //   2. the target's segments minus the destination package prefix, as a bare
    //      reference — this is what keeps `Host.Box.Leaf` instead of
    //      `/app/Host/Box/Leaf` after a cross-document move
    //   3. absolute, which always resolves
    const WorkspaceResolver after(staged);
    const std::string dest_pkg = after.package_of(dest_doc);
    std::unordered_map<std::string, u32> fallbacks;
    for (const auto& r : rewrites) {
        auto lands = [&](u32 rid) {
            WorkspaceResolver::Target t;
            return after.resolve(r.doc, r.from_path, rid, t) && t.doc == dest_doc &&
                   t.path == r.new_target;
        };
        if (lands(r.ref_id)) continue;

        Model& m = *staged.mutable_document(r.doc);
        bool placed = false;

        std::vector<std::string> pkg_rel = path_segments(r.new_target);
        if (!dest_pkg.empty() && r.new_target.rfind(dest_pkg + "/", 0) == 0) {
            const std::string tail = r.new_target.substr(dest_pkg.size() + 1);
            pkg_rel = path_segments("/" + tail);
            // Bare relative references are written with dots: Host.Box.Leaf.
            const u32 nid = make_ref(m, RefScope::None, 0, pkg_rel, /*dot_separated=*/true);
            m.refs[r.ref_id] = m.refs[nid];
            if (lands(r.ref_id)) {
                placed = true;
            }
        }
        if (placed) continue;

        const u32 nid = make_ref(m, RefScope::Abs, 0, path_segments(r.new_target));
        m.refs[r.ref_id] = m.refs[nid];
        ++fallbacks[r.doc];
    }

    // 4. One patch per touched document.
    for (const auto& doc : wres.documents()) {
        const Model* before = req.workspace->find_document(doc);
        const Model* now = staged.find_document(doc);
        if (!before || !now) continue;
        if (hash_model(*before) == hash_model(*now)) continue;

        DocumentPlan dp;
        dp.doc = doc;
        dp.before_hash = hash_model(*before);
        dp.after_hash = hash_model(*now);
        dp.patch = diff_models(*before, *now);
        dp.absolute_fallbacks = fallbacks[doc];

        std::unordered_set<std::string> touched;
        for (const auto& r : rewrites) {
            if (r.doc == doc) touched.insert(r.from_path);
        }
        dp.rewritten_refs.assign(touched.begin(), touched.end());
        std::sort(dp.rewritten_refs.begin(), dp.rewritten_refs.end());
        out.documents.push_back(std::move(dp));
    }

    out.kind = id();
    out.target_path = req.target_path;
    out.target_doc = target_doc;
    out.new_path = intended;
    out.before_hash = hash_model(*req.workspace->find_document(target_doc));
    out.after_hash = hash_model(*staged.find_document(target_doc));
    out.abi = sema::classify_change(*req.workspace->find_document(target_doc),
                                    *staged.find_document(target_doc));

    u32 total = 0;
    for (const auto& dp : out.documents) total += dp.absolute_fallbacks;
    out.absolute_fallbacks = total;
    if (total > 0) {
        out.warnings.push_back(std::to_string(total) +
                               " reference(s) were rewritten in absolute form");
    }
    if (out.documents.empty()) {
        out.error = "move produced no changes";
        return false;
    }
    out.ok = true;
    return true;
}


namespace {

/// Build a `Named` type from a single bare reference.
u32 make_named_type(Model& m, std::string_view type_name) {
    PartRec p;
    p.sep = PartSep::First;
    p.name = m.intern_string(type_name);
    p.ordinal = kNoOrdinal;
    std::vector<u32> pids{m.add_part(p)};
    auto [off, cnt] = m.push_chld(pids);
    RefRec r;
    r.scope = RefScope::None;
    r.parts_off = off;
    r.parts_cnt = cnt;
    TypeRec t;
    t.kind = TypeKind::Named;
    t.a = m.add_ref(r);
    return m.add_type(t);
}

}  // namespace

bool ChangeTypeRefactor::plan(const RefactorRequest& req, RefactorPlan& out) const {
    if (!req.profile) {
        out.error = "change-type requires a Profile to validate the new type";
        return false;
    }
    if (req.new_type.empty()) {
        out.error = "new type is empty";
        return false;
    }
    // Accept either a short alias or a fully qualified name.
    const profile::TypeDef* td = req.profile->find_type(req.new_type);
    if (!td) {
        out.error = "unknown type: " + req.new_type;
        return false;
    }

    const sema::LocalResolver before_resolver(req.model);
    if (!before_resolver.has(req.target_path)) {
        out.error = "target path not found: " + req.target_path;
        return false;
    }

    Model m = req.model;
    u32 target_eid = kNullId;
    for (const auto& w : sema::walk_entries(m)) {
        if (w.canonical_path == req.target_path) {
            target_eid = w.entry_id;
            break;
        }
    }
    if (target_eid == kNullId) {
        out.error = "target entry not found: " + req.target_path;
        return false;
    }

    const u32 old_tail = m.entries[target_eid].tail;
    if (old_tail == kNullId) {
        out.error = "entry has no tail to re-type: " + req.target_path;
        return false;
    }
    // A block has two representations in the model: a Body tail, or a Container
    // VALUE reached through the tail chain (`X : Type { ... }` parses as
    // Typed -> Bare -> Value(Container)). Both must be refused, because there
    // is no scalar value to preserve.
    {
        bool is_block = false;
        u32 t = old_tail;
        for (int depth = 0; depth < 8 && t != kNullId && t < m.tails.size(); ++depth) {
            const auto& tr = m.tails[t];
            if (tr.kind == TailKind::Body) { is_block = true; break; }
            if (tr.kind == TailKind::Typed) { t = tr.b; continue; }
            if (tr.a != kNullId && tr.a < m.values.size() &&
                m.values[tr.a].kind == ValueKind::Container) {
                is_block = true;
            }
            break;
        }
        if (is_block) {
            out.error = "entry holds a block, not a value; change-type does not apply";
            return false;
        }
    }

    const TailKind old_kind = m.tails[old_tail].kind;
    const u32 new_type = make_named_type(m, req.new_type);
    if (old_kind == TailKind::Typed) {
        // Replace the declared type, keep the initializer.
        const u32 init = m.tails[old_tail].b;
        TailRec t;
        t.kind = TailKind::Typed;
        t.a = new_type;
        t.b = init;
        m.entries[target_eid].tail = m.add_tail(t);
    } else {
        // No declared type yet: wrap the existing tail as the initializer.
        TailRec t;
        t.kind = TailKind::Typed;
        t.a = new_type;
        t.b = old_tail;
        m.entries[target_eid].tail = m.add_tail(t);
    }

    out.kind = id();
    out.target_path = req.target_path;
    out.new_path = req.target_path;  // the path does not change
    out.before_hash = hash_model(req.model);
    out.after_hash = hash_model(m);
    out.patch = diff_models(req.model, m);
    out.abi = sema::classify_change(req.model, m);
    out.ok = true;
    return true;
}

bool ExtractRefactor::plan(const RefactorRequest& req, RefactorPlan& out) const {
    if (!valid_identifier(req.new_name)) {
        out.error = "wrapper name is not a valid identifier: " + req.new_name;
        return false;
    }
    const sema::LocalResolver before_resolver(req.model);
    if (!before_resolver.has(req.target_path)) {
        out.error = "target path not found: " + req.target_path;
        return false;
    }

    const std::string parent = req.target_path.substr(0, req.target_path.rfind('/'));
    const std::string intended = parent + "/" + req.new_name;
    if (before_resolver.has(intended)) {
        out.error = "extract would collide with an existing entry at " + intended;
        return false;
    }

    // References to the target or its descendants must follow it one level deeper.
    auto is_in_subtree = [](std::string_view p, std::string_view root) {
        return p == root || (p.size() > root.size() && p.compare(0, root.size(), root) == 0 &&
                             p[root.size()] == '/');
    };
    std::vector<RefSite> all_sites = collect_all_sites(req.model, before_resolver);
    struct Rewrite { std::string from_path; u32 ref_id; std::string new_target; };
    std::vector<Rewrite> rewrites;
    const std::string new_target = intended + "/" + last_segment_of(req.target_path);
    for (const auto& s : all_sites) {
        std::string resolved;
        if (!before_resolver.resolve(s.from_path, s.ref_id, resolved)) continue;
        if (!is_in_subtree(resolved, req.target_path)) continue;
        const std::string suffix = resolved.substr(req.target_path.size());
        rewrites.push_back({s.from_path, s.ref_id, new_target + suffix});
    }

    Model m = req.model;
    u32 target_eid = kNullId;
    for (const auto& w : sema::walk_entries(m)) {
        if (w.canonical_path == req.target_path) {
            target_eid = w.entry_id;
            break;
        }
    }
    if (target_eid == kNullId) {
        out.error = "target entry not found: " + req.target_path;
        return false;
    }

    // Build the wrapper: a named entry whose body block holds the target.
    const u32 wrapper = m.reserve_entry();
    {
        PartRec p;
        p.sep = PartSep::First;
        p.name = m.intern_string(req.new_name);
        p.ordinal = kNoOrdinal;
        std::vector<u32> pids{m.add_part(p)};
        auto [po, pc] = m.push_chld(pids);
        RefRec r;
        r.scope = RefScope::None;
        r.parts_off = po;
        r.parts_cnt = pc;
        m.entries[wrapper].head = m.add_ref(r);

        const u32 body = m.reserve_container();
        std::vector<u32> kids{target_eid};
        auto [bo, bc] = m.push_chld(kids);
        m.containers[body].kind = ContainerKind::Brace;
        m.containers[body].role = ContainerRole::Block;
        m.containers[body].entries_off = bo;
        m.containers[body].entries_cnt = bc;

        TailRec t;
        t.kind = TailKind::Body;
        t.a = body;
        m.entries[wrapper].tail = m.add_tail(t);
    }

    // Swap the target for the wrapper in its parent container.
    const std::string pkg = (m.package_ref != kNullId) ? m.format_ref(m.package_ref)
                                                       : std::string();
    const bool at_root = (parent == pkg) || parent.empty();
    const u32 pc_id = at_root ? kNullId : container_for_parent(m, parent);
    std::vector<u32> peers;
    if (pc_id == kNullId) {
        peers = m.root_entries;
    } else if (pc_id < m.containers.size()) {
        const auto& c = m.containers[pc_id];
        peers.assign(m.chld.begin() + c.entries_off,
                        m.chld.begin() + c.entries_off + c.entries_cnt);
    }
    for (auto& e : peers) {
        if (e == target_eid) e = wrapper;
    }
    if (pc_id == kNullId) {
        m.root_entries = peers;
    } else {
        auto [off, cnt] = m.push_chld(peers);
        m.containers[pc_id].entries_off = off;
        m.containers[pc_id].entries_cnt = cnt;
    }

    // Rewrite references; verify, else fall back to absolute.
    std::unordered_set<u32> done;
    for (const auto& r : rewrites) {
        if (!done.insert(r.ref_id).second) continue;
        const RefRec old_ref = m.refs[r.ref_id];
        std::vector<std::string> segs =
            sema::LocalResolver::ref_segments(req.model, r.ref_id);
        const bool dot_sep = (old_ref.scope == RefScope::None);
        const u32 nid = make_ref(m, old_ref.scope, old_ref.up_levels, segs, dot_sep);
        m.refs[r.ref_id] = m.refs[nid];
    }
    // Ordered candidates, each verified: original segments, then the target
    // minus the package prefix as a dot-separated bare reference, then absolute.
    // Wrapping moves the target one level deeper, so the original segments
    // usually stop resolving and the package-relative form is what keeps
    // `${Group.Target}` instead of `${/g/Group/Target}`.
    const sema::LocalResolver after(m);
    for (const auto& r : rewrites) {
        const std::string post_from =
            is_in_subtree(r.from_path, req.target_path)
                ? (new_target + r.from_path.substr(req.target_path.size()))
                : r.from_path;
        auto lands = [&](u32 rid) {
            std::string resolved;
            return after.resolve(post_from, rid, resolved) && resolved == r.new_target;
        };
        if (lands(r.ref_id)) continue;

        bool placed = false;
        if (!pkg.empty() && r.new_target.rfind(pkg + "/", 0) == 0) {
            const std::string tail = r.new_target.substr(pkg.size() + 1);
            const u32 nid = make_ref(m, RefScope::None, 0, path_segments("/" + tail),
                                     /*dot_separated=*/true);
            m.refs[r.ref_id] = m.refs[nid];
            placed = lands(r.ref_id);
        }
        if (placed) continue;

        const u32 nid = make_ref(m, RefScope::Abs, 0, path_segments(r.new_target));
        m.refs[r.ref_id] = m.refs[nid];
        ++out.absolute_fallbacks;
    }

    std::unordered_set<std::string> touched;
    for (const auto& r : rewrites) touched.insert(r.from_path);
    out.rewritten_refs.assign(touched.begin(), touched.end());
    std::sort(out.rewritten_refs.begin(), out.rewritten_refs.end());

    out.kind = id();
    out.target_path = req.target_path;
    out.new_path = new_target;
    out.before_hash = hash_model(req.model);
    out.after_hash = hash_model(m);
    out.patch = diff_models(req.model, m);
    out.abi = sema::classify_change(req.model, m);
    if (out.absolute_fallbacks > 0) {
        out.warnings.push_back(std::to_string(out.absolute_fallbacks) +
                               " reference(s) were rewritten in absolute form");
    }
    out.ok = true;
    return true;
}


namespace {

/// Declared type name of an entry, or "" when it has none.
std::string declared_type_of(const Model& m, u32 eid) {
    if (eid == kNullId || eid >= m.entries.size()) return {};
    const auto& e = m.entries[eid];
    if (e.tail == kNullId || e.tail >= m.tails.size()) return {};
    const auto& t = m.tails[e.tail];
    if (t.kind != TailKind::Typed) return {};
    if (t.a == kNullId || t.a >= m.types.size()) return {};
    if (m.types[t.a].kind != TypeKind::Named) return {};
    return m.format_ref(m.types[t.a].a);
}

/// The ValueId an entry's tail ultimately carries, or kNullId.
u32 tail_value_of(const Model& m, u32 eid) {
    if (eid == kNullId || eid >= m.entries.size()) return kNullId;
    u32 t = m.entries[eid].tail;
    for (int d = 0; d < 8 && t != kNullId && t < m.tails.size(); ++d) {
        const auto& tr = m.tails[t];
        if (tr.kind == TailKind::Typed) { t = tr.b; continue; }
        if (tr.kind == TailKind::Bind || tr.kind == TailKind::In ||
            tr.kind == TailKind::Bare) {
            return (tr.a != kNullId && tr.a < m.values.size()) ? tr.a : kNullId;
        }
        return kNullId;
    }
    return kNullId;
}

/// Where an inline substitution must land, and whether it is legal.
struct InlineSite {
    enum class Kind { TailValue, Mount, Type, TypeArg, Head };
    Kind kind = Kind::TailValue;
    std::string from_path;
    u32 entry_id = 0;
    u32 value_id = kNullId;  // TailValue only
    u32 ref_id = kNullId;
};

std::vector<InlineSite> collect_inline_sites(const Model& m, u32 eid,
                                             const std::string& from_path) {
    std::vector<InlineSite> out;
    if (eid == kNullId || eid >= m.entries.size()) return out;
    const auto& e = m.entries[eid];

    if (e.head != kNullId) {
        out.push_back({InlineSite::Kind::Head, from_path, eid, kNullId, e.head});
    }
    for (u32 i = 0; i < e.typeargs_cnt; ++i) {
        const u32 tid = m.chld[e.typeargs_off + i];
        if (tid == kNullId || tid >= m.types.size()) continue;
        if (m.types[tid].kind == TypeKind::Named && m.types[tid].a != kNullId) {
            out.push_back({InlineSite::Kind::TypeArg, from_path, eid, kNullId, m.types[tid].a});
        }
    }
    if (e.tail != kNullId && e.tail < m.tails.size()) {
        const auto& t = m.tails[e.tail];
        if (t.kind == TailKind::Typed && t.a != kNullId && t.a < m.types.size() &&
            m.types[t.a].kind == TypeKind::Named && m.types[t.a].a != kNullId) {
            out.push_back({InlineSite::Kind::Type, from_path, eid, kNullId, m.types[t.a].a});
        } else if (t.kind == TailKind::InOut && t.a != kNullId) {
            out.push_back({InlineSite::Kind::Head, from_path, eid, kNullId, t.a});
        } else if (t.kind == TailKind::Out) {
            for (u32 i = 0; i < t.b; ++i) {
                const u32 rid = m.chld[t.a + i];
                if (rid != kNullId) {
                    out.push_back({InlineSite::Kind::Head, from_path, eid, kNullId, rid});
                }
            }
        }
    }
    const u32 vid = tail_value_of(m, eid);
    if (vid != kNullId) {
        const auto& v = m.values[vid];
        if (v.kind == ValueKind::Ref || v.kind == ValueKind::Eval) {
            out.push_back({InlineSite::Kind::TailValue, from_path, eid, vid,
                           static_cast<u32>(v.payload)});
        }
    }
    for (u32 i = 0; i < e.mounts_cnt; ++i) {
        const u32 mid = m.chld[e.mounts_off + i];
        if (mid == kNullId || mid >= m.mounts.size()) continue;
        if (!m.mounts[mid].is_ref && m.mounts[mid].path != kNullId) {
            out.push_back({InlineSite::Kind::Mount, from_path, eid, kNullId, m.mounts[mid].path});
        }
    }
    if (e.params != kNullId && e.params < m.containers.size()) {
        const auto& pc = m.containers[e.params];
        for (u32 i = 0; i < pc.entries_cnt; ++i) {
            auto sub = collect_inline_sites(m, m.chld[pc.entries_off + i], from_path);
            out.insert(out.end(), sub.begin(), sub.end());
        }
    }
    return out;
}

}  // namespace

bool InlineRefactor::plan(const RefactorRequest& req, RefactorPlan& out) const {
    const sema::LocalResolver before(req.model);
    if (!before.has(req.target_path)) {
        out.error = "target path not found: " + req.target_path;
        return false;
    }

    u32 target_eid = kNullId;
    for (const auto& w : sema::walk_entries(req.model)) {
        if (w.canonical_path == req.target_path) {
            target_eid = w.entry_id;
            break;
        }
    }
    if (target_eid == kNullId) {
        out.error = "target entry not found: " + req.target_path;
        return false;
    }

    const u32 target_value = tail_value_of(req.model, target_eid);
    if (target_value == kNullId) {
        out.error = "entry holds no value to inline: " + req.target_path;
        return false;
    }
    const ValueKind vk = req.model.values[target_value].kind;
    if (vk == ValueKind::Container || vk == ValueKind::Mount ||
        vk == ValueKind::Entry) {
        out.error = "entry holds a structured value that cannot be inlined safely";
        return false;
    }

    const std::string target_type = declared_type_of(req.model, target_eid);

    // Classify every reference to the target.
    std::vector<InlineSite> value_sites;
    for (const auto& w : sema::walk_entries(req.model)) {
        for (const auto& s : collect_inline_sites(req.model, w.entry_id, w.canonical_path)) {
            const u32 ref_id = s.ref_id;
            if (ref_id == kNullId) continue;
            // The entry's own head names itself; that is not a reference to it.
            if (s.entry_id == target_eid && s.kind == InlineSite::Kind::Head) continue;

            std::string resolved;
            if (!before.resolve(s.from_path, ref_id, resolved)) continue;
            if (resolved != req.target_path) continue;

            if (s.kind != InlineSite::Kind::TailValue) {
                const char* what = s.kind == InlineSite::Kind::Mount    ? "a decorator reference"
                                   : s.kind == InlineSite::Kind::Type   ? "a declared type"
                                   : s.kind == InlineSite::Kind::TypeArg ? "a type argument"
                                                                        : "an entry head";
                out.error = std::string("cannot inline: the entry is referenced from ") + what +
                            " at " + s.from_path + ", where substituting its value has no meaning";
                return false;
            }
            const std::string site_type = declared_type_of(req.model, s.entry_id);
            if (!site_type.empty() && !target_type.empty() && site_type != target_type) {
                out.error = "cannot inline: " + s.from_path + " is declared `" + site_type +
                            "` but the entry is `" + target_type +
                            "`; substituting would change the site's type";
                return false;
            }
            value_sites.push_back(s);
        }
    }

    if (value_sites.empty()) {
        out.error = "nothing references the entry, so inlining would only delete it";
        return false;
    }

    Model m = req.model;
    // Substitute the entry's value at each site.
    for (const auto& s : value_sites) {
        const u32 cloned = m.clone_value_from(req.model, target_value);
        m.values[s.value_id].kind = m.values[cloned].kind;
        m.values[s.value_id].payload = m.values[cloned].payload;
    }

    // Remove the entry from its parent container.
    const std::string parent = req.target_path.substr(0, req.target_path.rfind('/'));
    const std::string pkg = (m.package_ref != kNullId) ? m.format_ref(m.package_ref)
                                                       : std::string();
    const bool at_root = (parent == pkg) || parent.empty();
    const u32 pc = at_root ? kNullId : container_for_parent(m, parent);
    std::vector<u32> peers;
    if (pc == kNullId) {
        peers = m.root_entries;
    } else if (pc < m.containers.size()) {
        const auto& c = m.containers[pc];
        peers.assign(m.chld.begin() + c.entries_off,
                        m.chld.begin() + c.entries_off + c.entries_cnt);
    }
    peers.erase(std::remove(peers.begin(), peers.end(), target_eid), peers.end());
    if (pc == kNullId) {
        m.root_entries = peers;
    } else {
        auto [off, cnt] = m.push_chld(peers);
        m.containers[pc].entries_off = off;
        m.containers[pc].entries_cnt = cnt;
    }

    std::unordered_set<std::string> touched;
    for (const auto& s : value_sites) touched.insert(s.from_path);
    out.rewritten_refs.assign(touched.begin(), touched.end());
    std::sort(out.rewritten_refs.begin(), out.rewritten_refs.end());

    out.kind = id();
    out.target_path = req.target_path;
    out.new_path = "";  // the entry no longer exists
    out.before_hash = hash_model(req.model);
    out.after_hash = hash_model(m);
    out.patch = diff_models(req.model, m);
    out.abi = sema::classify_change(req.model, m);
    out.ok = true;
    return true;
}


bool WorkspaceChangeTypeRefactor::plan(const RefactorRequest& req, RefactorPlan& out) const {
    if (!req.workspace) {
        out.error = "change-type.workspace requires a RefactorWorkspace";
        return false;
    }
    if (!req.profile) {
        out.error = "change-type requires a Profile to validate the new type";
        return false;
    }
    const WorkspaceResolver wres(*req.workspace);
    {
        const auto dups = wres.duplicate_packages();
        if (!dups.empty()) {
            out.error = "workspace declares the same package in more than one document: " +
                        dups.front() + "; package-based resolution would be ambiguous";
            return false;
        }
        const auto missing = wres.missing_usings();
        if (!missing.empty()) {
            out.error = "workspace is missing the package `" + missing.front() +
                        "` imported by one of its documents; resolving through `using` "
                        "would silently fall through to the next import";
            return false;
        }
    }

    std::string target_doc;
    for (const auto& doc : wres.documents()) {
        if (wres.has(doc, req.target_path)) {
            target_doc = doc;
            break;
        }
    }
    if (target_doc.empty()) {
        out.error = "target path not found in any document: " + req.target_path;
        return false;
    }

    // Delegate to the single-document refactor on the declaring document.
    RefactorRequest sub;
    sub.kind = "change-type";
    sub.model = *req.workspace->find_document(target_doc);
    sub.profile = req.profile;
    sub.target_path = req.target_path;
    sub.new_type = req.new_type;

    const ChangeTypeRefactor single;
    if (!single.plan(sub, out)) return false;

    // Re-shape the plan as a workspace plan: the path is unchanged, so only
    // this one document is touched.
    DocumentPlan dp;
    dp.doc = target_doc;
    dp.before_hash = out.before_hash;
    dp.after_hash = out.after_hash;
    dp.patch = std::move(out.patch);
    out.documents.push_back(std::move(dp));
    out.kind = id();
    out.target_doc = target_doc;
    out.patch = Patch{};
    out.ok = true;
    return true;
}

bool WorkspaceExtractRefactor::plan(const RefactorRequest& req, RefactorPlan& out) const {
    if (!req.workspace) {
        out.error = "extract.workspace requires a RefactorWorkspace";
        return false;
    }
    if (!valid_identifier(req.new_name)) {
        out.error = "wrapper name is not a valid identifier: " + req.new_name;
        return false;
    }
    const WorkspaceResolver wres(*req.workspace);
    {
        const auto dups = wres.duplicate_packages();
        if (!dups.empty()) {
            out.error = "workspace declares the same package in more than one document: " +
                        dups.front() + "; package-based resolution would be ambiguous";
            return false;
        }
        const auto missing = wres.missing_usings();
        if (!missing.empty()) {
            out.error = "workspace is missing the package `" + missing.front() +
                        "` imported by one of its documents; resolving through `using` "
                        "would silently fall through to the next import";
            return false;
        }
    }

    std::string target_doc;
    for (const auto& doc : wres.documents()) {
        if (wres.has(doc, req.target_path)) {
            target_doc = doc;
            break;
        }
    }
    if (target_doc.empty()) {
        out.error = "target path not found in any document: " + req.target_path;
        return false;
    }

    const std::string parent = req.target_path.substr(0, req.target_path.rfind('/'));
    const std::string intended = parent + "/" + req.new_name;
    if (wres.has(target_doc, intended)) {
        out.error = "extract would collide with an existing entry at " + intended;
        return false;
    }
    const std::string new_target = intended + "/" + last_segment_of(req.target_path);

    // References to the target or its descendants, in EVERY document.
    auto is_in_subtree = [](std::string_view p, std::string_view root) {
        return p == root || (p.size() > root.size() && p.compare(0, root.size(), root) == 0 &&
                             p[root.size()] == '/');
    };
    struct Rewrite {
        std::string doc;
        std::string from_path;
        u32 ref_id;
        std::string new_target;
    };
    std::vector<Rewrite> rewrites;
    for (const auto& doc : wres.documents()) {
        const Model* orig = req.workspace->find_document(doc);
        const auto* lr = wres.resolver_for(doc);
        if (!orig || !lr) continue;
        for (const auto& s : collect_all_sites(*orig, *lr)) {
            WorkspaceResolver::Target t;
            if (!wres.resolve(doc, s.from_path, s.ref_id, t)) continue;
            if (t.doc != target_doc || !is_in_subtree(t.path, req.target_path)) continue;
            const std::string suffix = t.path.substr(req.target_path.size());
            rewrites.push_back({doc, s.from_path, s.ref_id, new_target + suffix});
        }
    }

    RefactorWorkspace staged = *req.workspace;

    // Build the wrapper in the declaring document and move the target under it.
    {
        Model& m = *staged.mutable_document(target_doc);
        u32 target_eid = kNullId;
        for (const auto& w : sema::walk_entries(m)) {
            if (w.canonical_path == req.target_path) {
                target_eid = w.entry_id;
                break;
            }
        }
        if (target_eid == kNullId) {
            out.error = "target entry not found: " + req.target_path;
            return false;
        }

        const u32 wrapper = m.reserve_entry();
        {
            PartRec p;
            p.sep = PartSep::First;
            p.name = m.intern_string(req.new_name);
            p.ordinal = kNoOrdinal;
            std::vector<u32> pids{m.add_part(p)};
            auto [po, pc] = m.push_chld(pids);
            RefRec r;
            r.scope = RefScope::None;
            r.parts_off = po;
            r.parts_cnt = pc;
            m.entries[wrapper].head = m.add_ref(r);

            const u32 body = m.reserve_container();
            std::vector<u32> kids{target_eid};
            auto [bo, bc] = m.push_chld(kids);
            m.containers[body].kind = ContainerKind::Brace;
            m.containers[body].role = ContainerRole::Block;
            m.containers[body].entries_off = bo;
            m.containers[body].entries_cnt = bc;

            TailRec t;
            t.kind = TailKind::Body;
            t.a = body;
            m.entries[wrapper].tail = m.add_tail(t);
        }

        const std::string pkg = (m.package_ref != kNullId) ? m.format_ref(m.package_ref)
                                                           : std::string();
        const bool at_root = (parent == pkg) || parent.empty();
        const u32 pc_id = at_root ? kNullId : container_for_parent(m, parent);
        std::vector<u32> peers;
        if (pc_id == kNullId) {
            peers = m.root_entries;
        } else if (pc_id < m.containers.size()) {
            const auto& c = m.containers[pc_id];
            peers.assign(m.chld.begin() + c.entries_off,
                            m.chld.begin() + c.entries_off + c.entries_cnt);
        }
        for (auto& e : peers) {
            if (e == target_eid) e = wrapper;
        }
        if (pc_id == kNullId) {
            m.root_entries = peers;
        } else {
            auto [off, cnt] = m.push_chld(peers);
            m.containers[pc_id].entries_off = off;
            m.containers[pc_id].entries_cnt = cnt;
        }
    }

    // Rewrite references; ordered candidates, each verified.
    std::unordered_map<std::string, std::unordered_set<u32>> done;
    for (const auto& r : rewrites) {
        auto& set = done[r.doc];
        if (!set.insert(r.ref_id).second) continue;
        Model& m = *staged.mutable_document(r.doc);
        const RefRec old_ref = m.refs[r.ref_id];
        const std::vector<std::string> segs =
            sema::LocalResolver::ref_segments(*req.workspace->find_document(r.doc), r.ref_id);
        const bool dot_sep = (old_ref.scope == RefScope::None);
        const u32 nid = make_ref(m, old_ref.scope, old_ref.up_levels, segs, dot_sep);
        m.refs[r.ref_id] = m.refs[nid];
    }

    const WorkspaceResolver after(staged);
    const std::string dest_pkg = after.package_of(target_doc);
    std::unordered_map<std::string, u32> fallbacks;
    for (const auto& r : rewrites) {
        const std::string post_from =
            (r.doc == target_doc && is_in_subtree(r.from_path, req.target_path))
                ? (new_target + r.from_path.substr(req.target_path.size()))
                : r.from_path;
        auto lands = [&](u32 rid) {
            WorkspaceResolver::Target t;
            return after.resolve(r.doc, post_from, rid, t) && t.doc == target_doc &&
                   t.path == r.new_target;
        };
        if (lands(r.ref_id)) continue;

        Model& m = *staged.mutable_document(r.doc);
        bool placed = false;
        if (!dest_pkg.empty() && r.new_target.rfind(dest_pkg + "/", 0) == 0) {
            const std::string tail = r.new_target.substr(dest_pkg.size() + 1);
            const u32 nid = make_ref(m, RefScope::None, 0, path_segments("/" + tail),
                                     /*dot_separated=*/true);
            m.refs[r.ref_id] = m.refs[nid];
            placed = lands(r.ref_id);
        }
        if (placed) continue;

        const u32 nid = make_ref(m, RefScope::Abs, 0, path_segments(r.new_target));
        m.refs[r.ref_id] = m.refs[nid];
        ++fallbacks[r.doc];
    }

    for (const auto& doc : wres.documents()) {
        const Model* before = req.workspace->find_document(doc);
        const Model* now = staged.find_document(doc);
        if (!before || !now) continue;
        if (hash_model(*before) == hash_model(*now)) continue;

        DocumentPlan dp;
        dp.doc = doc;
        dp.before_hash = hash_model(*before);
        dp.after_hash = hash_model(*now);
        dp.patch = diff_models(*before, *now);
        dp.absolute_fallbacks = fallbacks[doc];
        std::unordered_set<std::string> touched;
        for (const auto& r : rewrites) {
            if (r.doc == doc) touched.insert(r.from_path);
        }
        dp.rewritten_refs.assign(touched.begin(), touched.end());
        std::sort(dp.rewritten_refs.begin(), dp.rewritten_refs.end());
        out.documents.push_back(std::move(dp));
    }

    out.kind = id();
    out.target_path = req.target_path;
    out.target_doc = target_doc;
    out.new_path = new_target;
    out.before_hash = hash_model(*req.workspace->find_document(target_doc));
    out.after_hash = hash_model(*staged.find_document(target_doc));
    out.abi = sema::classify_change(*req.workspace->find_document(target_doc),
                                    *staged.find_document(target_doc));

    u32 total = 0;
    for (const auto& dp : out.documents) total += dp.absolute_fallbacks;
    out.absolute_fallbacks = total;
    if (total > 0) {
        out.warnings.push_back(std::to_string(total) +
                               " reference(s) were rewritten in absolute form");
    }
    if (out.documents.empty()) {
        out.error = "extract produced no changes";
        return false;
    }
    out.ok = true;
    return true;
}


bool WorkspaceInlineRefactor::plan(const RefactorRequest& req, RefactorPlan& out) const {
    if (!req.workspace) {
        out.error = "inline.workspace requires a RefactorWorkspace";
        return false;
    }
    const WorkspaceResolver wres(*req.workspace);
    {
        const auto dups = wres.duplicate_packages();
        if (!dups.empty()) {
            out.error = "workspace declares the same package in more than one document: " +
                        dups.front() + "; package-based resolution would be ambiguous";
            return false;
        }
        const auto missing = wres.missing_usings();
        if (!missing.empty()) {
            out.error = "workspace is missing the package `" + missing.front() +
                        "` imported by one of its documents; resolving through `using` "
                        "would silently fall through to the next import";
            return false;
        }
    }

    std::string target_doc;
    for (const auto& doc : wres.documents()) {
        if (wres.has(doc, req.target_path)) {
            target_doc = doc;
            break;
        }
    }
    if (target_doc.empty()) {
        out.error = "target path not found in any document: " + req.target_path;
        return false;
    }

    const Model* orig_target = req.workspace->find_document(target_doc);
    u32 target_eid = kNullId;
    for (const auto& w : sema::walk_entries(*orig_target)) {
        if (w.canonical_path == req.target_path) {
            target_eid = w.entry_id;
            break;
        }
    }
    if (target_eid == kNullId) {
        out.error = "target entry not found: " + req.target_path;
        return false;
    }
    const u32 target_value = tail_value_of(*orig_target, target_eid);
    if (target_value == kNullId) {
        out.error = "entry holds no value to inline: " + req.target_path;
        return false;
    }
    const ValueKind vk = orig_target->values[target_value].kind;
    if (vk == ValueKind::Container || vk == ValueKind::Mount || vk == ValueKind::Entry) {
        out.error = "entry holds a structured value that cannot be inlined safely";
        return false;
    }
    const std::string target_type = declared_type_of(*orig_target, target_eid);

    // Classify every reference to the target, in every document.
    struct Site {
        std::string doc;
        std::string from_path;
        u32 entry_id = 0;
        u32 value_id = kNullId;
    };
    std::vector<Site> value_sites;
    for (const auto& doc : wres.documents()) {
        const Model* orig = req.workspace->find_document(doc);
        const auto* lr = wres.resolver_for(doc);
        if (!orig || !lr) continue;
        for (const auto& w : sema::walk_entries(*orig)) {
            for (const auto& s : collect_inline_sites(*orig, w.entry_id, w.canonical_path)) {
                // The target's own head names itself.
                if (s.entry_id == target_eid && doc == target_doc &&
                    s.kind == InlineSite::Kind::Head) {
                    continue;
                }
                const u32 ref_id = s.ref_id;
                if (ref_id == kNullId) continue;

                WorkspaceResolver::Target t;
                if (!wres.resolve(doc, s.from_path, ref_id, t)) continue;
                if (t.doc != target_doc || t.path != req.target_path) continue;

                if (s.kind != InlineSite::Kind::TailValue) {
                    const char* what = s.kind == InlineSite::Kind::Mount    ? "a decorator reference"
                                       : s.kind == InlineSite::Kind::Type   ? "a declared type"
                                       : s.kind == InlineSite::Kind::TypeArg ? "a type argument"
                                                                            : "an entry head";
                    out.error = std::string("cannot inline: the entry is referenced from ") + what +
                                " at " + doc + ":" + s.from_path +
                                ", where substituting its value has no meaning";
                    return false;
                }
                const std::string site_type = declared_type_of(*orig, s.entry_id);
                if (!site_type.empty() && !target_type.empty() && site_type != target_type) {
                    out.error = "cannot inline: " + doc + ":" + s.from_path + " is declared `" +
                                site_type + "` but the entry is `" + target_type +
                                "`; substituting would change the site's type";
                    return false;
                }
                value_sites.push_back({doc, s.from_path, s.entry_id, s.value_id});
            }
        }
    }

    if (value_sites.empty()) {
        out.error = "nothing references the entry, so inlining would only delete it";
        return false;
    }

    RefactorWorkspace staged = *req.workspace;

    // Substitute the value at each site.
    for (const auto& s : value_sites) {
        Model& m = *staged.mutable_document(s.doc);
        const u32 cloned = m.clone_value_from(*orig_target, target_value);
        m.values[s.value_id].kind = m.values[cloned].kind;
        m.values[s.value_id].payload = m.values[cloned].payload;
    }

    // Remove the entry from its parent container in the declaring document.
    {
        Model& m = *staged.mutable_document(target_doc);
        const std::string parent = req.target_path.substr(0, req.target_path.rfind('/'));
        const std::string pkg = (m.package_ref != kNullId) ? m.format_ref(m.package_ref)
                                                           : std::string();
        const bool at_root = (parent == pkg) || parent.empty();
        const u32 pc = at_root ? kNullId : container_for_parent(m, parent);
        std::vector<u32> peers;
        if (pc == kNullId) {
            peers = m.root_entries;
        } else if (pc < m.containers.size()) {
            const auto& c = m.containers[pc];
            peers.assign(m.chld.begin() + c.entries_off,
                            m.chld.begin() + c.entries_off + c.entries_cnt);
        }
        peers.erase(std::remove(peers.begin(), peers.end(), target_eid),
                       peers.end());
        if (pc == kNullId) {
            m.root_entries = peers;
        } else {
            auto [off, cnt] = m.push_chld(peers);
            m.containers[pc].entries_off = off;
            m.containers[pc].entries_cnt = cnt;
        }
    }

    for (const auto& doc : wres.documents()) {
        const Model* before = req.workspace->find_document(doc);
        const Model* now = staged.find_document(doc);
        if (!before || !now) continue;
        if (hash_model(*before) == hash_model(*now)) continue;

        DocumentPlan dp;
        dp.doc = doc;
        dp.before_hash = hash_model(*before);
        dp.after_hash = hash_model(*now);
        dp.patch = diff_models(*before, *now);
        std::unordered_set<std::string> touched;
        for (const auto& s : value_sites) {
            if (s.doc == doc) touched.insert(s.from_path);
        }
        dp.rewritten_refs.assign(touched.begin(), touched.end());
        std::sort(dp.rewritten_refs.begin(), dp.rewritten_refs.end());
        out.documents.push_back(std::move(dp));
    }

    out.kind = id();
    out.target_path = req.target_path;
    out.target_doc = target_doc;
    out.new_path = "";  // the entry no longer exists
    out.before_hash = hash_model(*req.workspace->find_document(target_doc));
    out.after_hash = hash_model(*staged.find_document(target_doc));
    out.abi = sema::classify_change(*req.workspace->find_document(target_doc),
                                    *staged.find_document(target_doc));
    if (out.documents.empty()) {
        out.error = "inline produced no changes";
        return false;
    }
    out.ok = true;
    return true;
}

bool MoveRefactor::plan(const RefactorRequest& req, RefactorPlan& out) const {
    const sema::LocalResolver before_resolver(req.model);
    if (!before_resolver.has(req.target_path)) {
        out.error = "target path not found: " + req.target_path;
        return false;
    }
    if (req.new_parent_path == req.target_path) {
        out.error = "cannot move an entry under itself";
        return false;
    }
    // Single-document move: source and destination share one path namespace, so
    // the prefix test is exactly right here. The workspace variant must not
    // apply it across documents.
    if (req.new_parent_path.rfind(req.target_path + "/", 0) == 0) {
        out.error = "cannot move an entry into its own subtree: " + req.new_parent_path;
        return false;
    }
    if (!req.new_parent_path.empty() && !before_resolver.has(req.new_parent_path)) {
        out.error = "destination parent not found: " + req.new_parent_path;
        return false;
    }

    // Root entries are named relative to the package, so the package path is
    // the "parent" of a root entry and the prefix of a root-level destination.
    const std::string pkg = (req.model.package_ref != kNullId)
                                ? req.model.format_ref(req.model.package_ref)
                                : std::string();
    const std::string old_parent =
        req.target_path.substr(0, req.target_path.rfind('/'));
    const std::string moved_name = last_segment_of(req.target_path);
    const bool src_is_root = (old_parent == pkg) || old_parent.empty();
    const bool dst_is_root =
        req.new_parent_path.empty() || req.new_parent_path == pkg;
    if (src_is_root && dst_is_root) {
        out.error = "entry is already at the document root";
        return false;
    }

    // A name collision at the destination makes the resulting path ambiguous.
    const std::string intended =
        dst_is_root ? (pkg.empty() ? ("/" + moved_name) : (pkg + "/" + moved_name))
                    : (req.new_parent_path + "/" + moved_name);
    if (before_resolver.has(intended)) {
        out.error = "move would collide with an existing entry at " + intended;
        return false;
    }

    // Every path in the moved subtree changes, so references to any of them
    // must be rewritten, not just references to the moved entry itself.
    std::vector<std::string> old_subtree;
    for (const auto& w : sema::walk_entries(req.model)) {
        if (w.canonical_path == req.target_path ||
            w.canonical_path.rfind(req.target_path + "/", 0) == 0) {
            old_subtree.push_back(w.canonical_path);
        }
    }
    std::unordered_set<std::string> old_set(old_subtree.begin(), old_subtree.end());

    std::vector<RefSite> all_sites = collect_all_sites(req.model, before_resolver);
    struct Rewrite { RefSite site; std::string new_target; };
    std::vector<Rewrite> rewrites;
    for (const auto& s : all_sites) {
        std::string resolved;
        if (!before_resolver.resolve(s.from_path, s.ref_id, resolved)) continue;
        if (old_set.find(resolved) == old_set.end()) continue;
        const std::string suffix = resolved.substr(req.target_path.size());
        rewrites.push_back({s, intended + suffix});
    }

    // Detach from the source container and attach to the destination.
    Model m = req.model;
    u32 target_eid = kNullId;
    for (const auto& w : sema::walk_entries(m)) {
        if (w.canonical_path == req.target_path) {
            target_eid = w.entry_id;
            break;
        }
    }
    if (target_eid == kNullId) {
        out.error = "target entry not found: " + req.target_path;
        return false;
    }

    const u32 src_cid = src_is_root ? kNullId : container_for_parent(m, old_parent);
    std::vector<u32> src_entries;
    if (src_cid == kNullId) {
        src_entries = m.root_entries;
    } else if (src_cid < m.containers.size()) {
        const auto& c = m.containers[src_cid];
        src_entries.assign(m.chld.begin() + c.entries_off,
                           m.chld.begin() + c.entries_off + c.entries_cnt);
    }
    src_entries.erase(std::remove(src_entries.begin(), src_entries.end(), target_eid),
                      src_entries.end());
    if (src_cid == kNullId) {
        m.root_entries = src_entries;
    } else {
        auto [off, cnt] = m.push_chld(src_entries);
        m.containers[src_cid].entries_off = off;
        m.containers[src_cid].entries_cnt = cnt;
    }

    const u32 dst_cid = dst_is_root ? kNullId : container_for_parent(m, req.new_parent_path);
    if (dst_is_root) {
        m.root_entries.push_back(target_eid);
    } else {
        if (dst_cid == kNullId || dst_cid >= m.containers.size()) {
            out.error = "destination is not a container-bearing entry: " + req.new_parent_path;
            return false;
        }
        const auto& c = m.containers[dst_cid];
        if (c.kind == ContainerKind::Bracket) {
            out.error = "move requires an object destination: " + req.new_parent_path;
            return false;
        }
        std::vector<u32> dst_entries(m.chld.begin() + c.entries_off,
                                     m.chld.begin() + c.entries_off + c.entries_cnt);
        dst_entries.push_back(target_eid);
        auto [off, cnt] = m.push_chld(dst_entries);
        m.containers[dst_cid].entries_off = off;
        m.containers[dst_cid].entries_cnt = cnt;
    }

    // Rewrite references; verify each lands on the intended new path.
    // Candidate: keep the bare form (just the moved name) when that still
    // resolves to the intended target; otherwise fall back to an absolute
    // reference. Building a candidate from the full path while keeping a bare
    // scope would produce a reference whose TEXT is a path but whose SEMANTICS
    // are name-relative, which is exactly the kind of silent corruption the
    // verification below is meant to catch.
    const sema::LocalResolver after_resolver(m);
    std::unordered_set<u32> done;
    for (const auto& r : rewrites) {
        if (!done.insert(r.site.ref_id).second) continue;
        const std::string bare = last_segment_of(r.new_target);
        const u32 nid = make_ref(m, RefScope::None, 0, {bare});
        m.refs[r.site.ref_id] = m.refs[nid];
    }
    for (const auto& r : rewrites) {
        std::string resolved;
        if (after_resolver.resolve(r.site.from_path, r.site.ref_id, resolved) &&
            resolved == r.new_target) {
            continue;
        }
        const u32 nid = make_ref(m, RefScope::Abs, 0, path_segments(r.new_target));
        m.refs[r.site.ref_id] = m.refs[nid];
        ++out.absolute_fallbacks;
    }

    std::unordered_set<std::string> touched;
    for (const auto& r : rewrites) touched.insert(r.site.from_path);
    out.rewritten_refs.assign(touched.begin(), touched.end());
    std::sort(out.rewritten_refs.begin(), out.rewritten_refs.end());

    out.before_hash = hash_model(req.model);
    out.after_hash = hash_model(m);
    out.patch = diff_models(req.model, m);
    out.new_path = intended;
    out.abi = sema::classify_change(req.model, m);

    if (out.absolute_fallbacks > 0) {
        out.warnings.push_back(std::to_string(out.absolute_fallbacks) +
                               " reference(s) were rewritten in absolute form");
    }
    out.ok = true;
    return true;
}

}  // namespace vsl::refactor
