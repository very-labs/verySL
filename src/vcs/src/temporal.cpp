#include "vsl/vcs/temporal.hpp"

#include "vsl/sema/resolve.hpp"

#include <algorithm>
#include <unordered_map>

namespace vsl::vcs {

namespace {

void push_ref_edges(std::vector<DependencyEdge>& out, const Model& m, u32 ref_id,
                    const std::string& from_uid, const std::string& from_path,
                    const char* kind, const sema::LocalResolver* resolver) {
    if (ref_id == kNullId || ref_id >= m.refs.size()) return;
    DependencyEdge e;
    e.from_uid = from_uid;
    e.from_path = from_path;
    e.to_path = m.format_ref(ref_id);
    e.link_kind = kind;
    if (resolver) {
        std::string resolved;
        if (resolver->resolve(from_path, ref_id, resolved)) {
            e.to_path = resolved;
            e.resolved = true;
        }
    }
    if (!e.to_path.empty()) out.push_back(std::move(e));
}

}  // namespace

std::vector<DependencyEdge> extract_dependencies(const Model& m) {
    std::vector<DependencyEdge> out;
    const sema::LocalResolver resolver(m);

    // Package-level `using` edges; a using target is another package, so it is
    // never resolved inside this document.
    for (const auto& u : m.usings) {
        push_ref_edges(out, m, u.ref, {}, std::string(), "using", nullptr);
    }

    sema::UidIndex uids;
    uids.build(m);

    auto collect = [&](u32 id, const std::string& path, const std::string& uid) {
        for (const auto& site : m.entry_references(id)) {
            const char* kind = "value";
            switch (site.role) {
            case RefRole::Head: {
                std::string target;
                if (id && site.ref_id == m.entries[id].head &&
                    resolver.resolve(path, site.ref_id, target) && target == path) continue;
                kind = "head";
                break;
            }
            case RefRole::Type: kind = "type"; break;
            case RefRole::Eval: kind = "eval"; break;
            case RefRole::Decorator: kind = "decorator"; break;
            case RefRole::Metadata: {
                DependencyEdge edge;
                edge.from_uid = uid;
                edge.from_path = path;
                edge.to_path = "!" + m.format_ref(site.ref_id);
                edge.link_kind = "metadata";
                out.push_back(std::move(edge));
                continue;
            }
            case RefRole::Target:
            case RefRole::Value: break;
            }
            push_ref_edges(out, m, site.ref_id, uid, path, kind, &resolver);
        }
    };
    collect(kNullId, (m.package_ref ? m.format_ref(m.package_ref) : std::string()) + "/", {});
    for (const auto& w : sema::walk_entries(m)) {
        const auto* ent = uids.find_by_path(w.canonical_path);
        collect(w.entry_id, w.canonical_path, ent ? ent->uid : std::string());
    }
    return out;
}

bool TemporalIndex::ingest(int64_t rev_id,
                           const std::vector<std::pair<std::string, Model>>& docs) {
    if (rev_id <= 0) return false;
    RevisionRecord rec;
    rec.rev_id = rev_id;
    for (const auto& [path, model] : docs) {
        rec.docs[path] = extract_dependencies(model);
        sema::UidIndex idx;
        idx.build(model);
        rec.uids[path] = std::move(idx);
    }
    // Index the edges now, while the vectors are in their final place: the
    // pointers must stay valid, so this cannot be done after the record moves.
    for (const auto& [_, edges] : rec.docs) {
        for (const auto& e : edges) {
            rec.by_from[e.from_path].push_back(&e);
            rec.by_to[e.to_path].push_back(&e);
        }
    }
    records_[rev_id] = std::move(rec);
    return true;
}

std::vector<int64_t> TemporalIndex::revisions() const {
    std::vector<int64_t> out;
    out.reserve(records_.size());
    for (const auto& [id, _] : records_) out.push_back(id);
    std::sort(out.begin(), out.end());
    return out;
}

bool TemporalIndex::has_revision(int64_t rev_id) const {
    return records_.find(rev_id) != records_.end();
}

const RevisionRecord* TemporalIndex::find(int64_t rev_id) const {
    auto it = records_.find(rev_id);
    return it == records_.end() ? nullptr : &it->second;
}

int64_t TemporalIndex::floor_revision(int64_t rev_id) const {
    int64_t best = 0;
    for (const auto& [id, _] : records_) {
        if (id <= rev_id && id > best) best = id;
    }
    return best;
}

std::vector<DependencyEdge> TemporalIndex::dependencies_as_of(std::string_view path,
                                                              int64_t rev_id) const {
    std::vector<DependencyEdge> out;
    const int64_t r = floor_revision(rev_id);
    if (r == 0) return out;
    const RevisionRecord* rec = find(r);
    if (!rec) return out;
    if (auto it = rec->by_from.find(std::string(path)); it != rec->by_from.end()) {
        out.reserve(it->second.size());
        for (const auto* e : it->second) out.push_back(*e);
    }
    std::sort(out.begin(), out.end(), [](const DependencyEdge& a, const DependencyEdge& b) {
        if (a.from_path != b.from_path) return a.from_path < b.from_path;
        if (a.to_path != b.to_path) return a.to_path < b.to_path;
        return a.link_kind < b.link_kind;
    });
    return out;
}

std::vector<DependencyEdge> TemporalIndex::dependents_as_of(std::string_view path,
                                                            int64_t rev_id) const {
    std::vector<DependencyEdge> out;
    const int64_t r = floor_revision(rev_id);
    if (r == 0) return out;
    const RevisionRecord* rec = find(r);
    if (!rec) return out;
    if (auto it = rec->by_to.find(std::string(path)); it != rec->by_to.end()) {
        out.reserve(it->second.size());
        for (const auto* e : it->second) out.push_back(*e);
    }
    std::sort(out.begin(), out.end(), [](const DependencyEdge& a, const DependencyEdge& b) {
        if (a.from_path != b.from_path) return a.from_path < b.from_path;
        if (a.to_path != b.to_path) return a.to_path < b.to_path;
        return a.link_kind < b.link_kind;
    });
    return out;
}

std::optional<std::string> TemporalIndex::resolve_uid_as_of(std::string_view uid,
                                                            int64_t rev_id) const {
    // Newest revision at or before rev_id that still carries the UID.
    std::vector<int64_t> ids;
    for (const auto& [id, _] : records_) {
        if (id <= rev_id) ids.push_back(id);
    }
    std::sort(ids.begin(), ids.end(), [](int64_t a, int64_t b) { return a > b; });
    for (int64_t id : ids) {
        const RevisionRecord* rec = find(id);
        if (!rec) continue;
        for (const auto& [_, idx] : rec->uids) {
            if (const auto* ent = idx.find_by_uid(uid)) return ent->canonical_path;
        }
    }
    return std::nullopt;
}

std::vector<int64_t> TemporalIndex::rename_revisions(std::string_view uid) const {
    std::vector<int64_t> out;
    std::string prev;
    bool had_prev = false;
    for (int64_t id : revisions()) {
        const RevisionRecord* rec = find(id);
        if (!rec) continue;
        std::string cur;
        bool found = false;
        for (const auto& [_, idx] : rec->uids) {
            if (const auto* ent = idx.find_by_uid(uid)) {
                cur = ent->canonical_path;
                found = true;
                break;
            }
        }
        if (!found) {
            had_prev = false;
            prev.clear();
            continue;
        }
        if (had_prev && cur != prev) out.push_back(id);
        prev = cur;
        had_prev = true;
    }
    return out;
}

}  // namespace vsl::vcs
