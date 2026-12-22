#include "vsl/sema/uid.hpp"
#include "metadata.hpp"

#include "vsl/model/hash.hpp"
#include "vsl/model/xxh3.hpp"

#include <algorithm>
#include <cstdio>
#include <unordered_set>
#include <vector>

namespace vsl::sema {

namespace {

std::string join_path(const std::string& base, const std::string& seg) {
    if (base.empty()) return "/" + seg;
    if (base.back() == '/') return base + seg;
    return base + "/" + seg;
}

std::string read_mount_bag_field(const Model& m, const MountRec& mr, std::string_view field) {
    if (mr.payload_kind != MountPayloadKind::Container) return {};
    if (mr.payload == kNullId || mr.payload >= m.containers.size()) return {};
    const auto& c = m.containers[mr.payload];
    for (u32 k = 0; k < c.entries_cnt; ++k) {
        const u32 be_id = m.chld[c.entries_off + k];
        if (be_id == kNullId || be_id >= m.entries.size()) continue;
        const auto& be = m.entries[be_id];
        if (be.head == kNullId) continue;
        if (m.format_ref(be.head) != field) continue;
        const u32 vid = m.value_of_entry(be);
        if (vid == kNullId || vid >= m.values.size()) continue;
        if (m.values[vid].kind != ValueKind::String) continue;
        return std::string(m.str(static_cast<u32>(m.values[vid].payload)));
    }
    return {};
}

}  // namespace

std::vector<WalkEntry> walk_entries(const Model& m) {
    std::vector<WalkEntry> out;
    const std::string pkg = (m.package_ref != kNullId) ? m.format_ref(m.package_ref) : std::string();

    const auto scopes = m.scope_entries();
    out.reserve(scopes.size());
    std::vector<size_t> positions(m.entries.size());
    for (const auto& scope : scopes) {
        const auto& parent = scope.parent_id ? out[positions.at(scope.parent_id)].canonical_path : pkg;
        positions[scope.entry_id] = out.size();
        out.push_back({join_path(parent, m.scope_name(scope)), scope.entry_id});
    }
    return out;
}

void UidIndex::build(const Model& m, const UidOptions& opts) {
    entities_.clear();
    by_uid_.clear();
    by_path_.clear();

    auto explicit_uid_of = [&](u32 eid) -> std::string {
        const auto& e = m.entries[eid];
        for (const u32 mid : projected_mounts(m, e)) {
            if (mid == kNullId || mid >= m.mounts.size()) continue;
            const auto& mr = m.mounts[mid];
            if (mr.is_ref || mr.path == kNullId) continue;
            if (m.format_ref(mr.path) != opts.decorator) continue;
            std::string id = read_mount_bag_field(m, mr, opts.field);
            if (!id.empty()) return id;
        }
        return {};
    };

    for (const auto& w : walk_entries(m)) {
        EntityId ent;
        ent.canonical_path = w.canonical_path;
        ent.entry_id = w.entry_id;
        ent.uid = explicit_uid_of(w.entry_id);
        ent.explicit_uid = !ent.uid.empty();
        by_path_[ent.canonical_path] = entities_.size();
        if (ent.explicit_uid) by_uid_[ent.uid] = entities_.size();
        entities_.push_back(std::move(ent));
    }
}

const EntityId* UidIndex::find_by_uid(std::string_view uid) const {
    auto it = by_uid_.find(std::string(uid));
    return it == by_uid_.end() ? nullptr : &entities_[it->second];
}

const EntityId* UidIndex::find_by_path(std::string_view canonical_path) const {
    auto it = by_path_.find(std::string(canonical_path));
    return it == by_path_.end() ? nullptr : &entities_[it->second];
}

std::vector<const EntityId*> UidIndex::explicit_entities() const {
    std::vector<const EntityId*> out;
    for (const auto& e : entities_) {
        if (e.explicit_uid) out.push_back(&e);
    }
    return out;
}

namespace {

void add_uid_mount(Model& m, u32 eid, std::string_view decorator, std::string_view field,
                   std::string_view uid) {
    auto make_ref = [&](std::string_view name) -> u32 {
        PartRec p;
        p.sep = PartSep::First;
        p.name = m.intern_string(name);
        p.ordinal = kNoOrdinal;
        std::vector<u32> pids{m.add_part(p)};
        auto [off, cnt] = m.push_chld(pids);
        RefRec r;
        r.scope = RefScope::None;
        r.parts_off = off;
        r.parts_cnt = cnt;
        return m.add_ref(r);
    };

    const u32 field_eid = m.reserve_entry();
    m.entries[field_eid].head = make_ref(field);

    ValueRec v;
    v.kind = ValueKind::String;
    v.payload = m.intern_string(uid);
    const u32 vid = m.add_value(v);

    TailRec tail;
    tail.kind = TailKind::Bind;
    tail.a = vid;
    m.entries[field_eid].tail = m.add_tail(tail);

    const u32 bag = m.reserve_container();
    std::vector<u32> kids{field_eid};
    auto [boff, bcnt] = m.push_chld(kids);
    m.containers[bag].kind = ContainerKind::Brace;
    m.containers[bag].role = ContainerRole::Bag;
    m.containers[bag].entries_off = boff;
    m.containers[bag].entries_cnt = bcnt;

    MountRec mr;
    mr.is_ref = false;
    mr.payload_kind = MountPayloadKind::Container;
    mr.path = make_ref(decorator);
    mr.payload = bag;
    const u32 mid = m.add_mount(mr);

    const auto& e = m.entries[eid];
    std::vector<u32> ordered;
    ordered.reserve(e.mounts_cnt + 1);
    bool replaced = false;
    for (u32 i = 0; i < e.mounts_cnt; ++i) {
        const u32 existing = m.chld[e.mounts_off + i];
        if (existing != kNullId && existing < m.mounts.size()) {
            const auto& emr = m.mounts[existing];
            if (!emr.is_ref && emr.path != kNullId && m.format_ref(emr.path) == decorator) {
                if (!replaced) ordered.push_back(mid);
                replaced = true;
                continue;
            }
        }
        ordered.push_back(existing);
    }
    if (!replaced) ordered.push_back(mid);
    auto [moff, mcnt] = m.push_chld(ordered);
    m.entries[eid].mounts_off = moff;
    m.entries[eid].mounts_cnt = mcnt;
}

std::string hex16(u64 v) {
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(v));
    return std::string(buf);
}

}  // namespace

UidAssignResult ensure_uids(Model& m, const UidAssignOptions& opts) {
    UidAssignResult res;

    // Snapshot paths and subtree hashes before mutating: adding a mount changes
    // an Entry's Merkle hash, so deriving ids afterwards would be unstable.
    struct Target {
        std::string path;
        u32 entry_id = 0;
        u64 subtree_hash = 0;
        bool has_uid = false;
    };
    const HashTable hashes = compute_hashes(m);
    std::vector<Target> targets;
    for (const auto& w : walk_entries(m)) {
        const auto& entry = m.entries[w.entry_id];
        if (!entry.head && entry.tail && m.tails[entry.tail].kind == TailKind::Bare &&
            !m.body_container_of(entry)) continue;
        Target t;
        t.path = w.canonical_path;
        t.entry_id = w.entry_id;
        t.subtree_hash = (w.entry_id < hashes.entry_hashes.size())
                             ? hashes.entry_hashes[w.entry_id]
                             : hash_entry(m, w.entry_id);
        targets.push_back(std::move(t));
    }

    UidIndex idx;
    idx.build(m, opts.uid);
    std::unordered_set<std::string> taken;
    for (const auto& e : idx.entities()) {
        if (e.explicit_uid) taken.insert(e.uid);
    }
    for (auto& t : targets) {
        if (const auto* e = idx.find_by_path(t.path)) t.has_uid = e->explicit_uid;
    }

    for (const auto& t : targets) {
        if (t.has_uid && !opts.overwrite) {
            ++res.existing;
            continue;
        }
        const std::string seed = t.path + std::string(1, '\0') + hex16(t.subtree_hash);
        std::string uid = opts.prefix + hex16(xxh3_64(seed, 0x56534C554944ull));  // "VSLUID"
        if (taken.find(uid) != taken.end()) {
            ++res.collisions;
            for (u32 n = 1;; ++n) {
                const std::string cand = uid + "#" + std::to_string(n);
                if (taken.find(cand) == taken.end()) {
                    uid = cand;
                    break;
                }
                if (n == 0xFFFF) {
                    res.error = "uid collision could not be disambiguated for " + t.path;
                    return res;
                }
            }
        }
        taken.insert(uid);
        add_uid_mount(m, t.entry_id, opts.uid.decorator, opts.uid.field, uid);
        ++res.assigned;
    }
    return res;
}

std::vector<RenameEvent> UidIndex::detect_renames(const UidIndex& before, const UidIndex& after) {
    std::vector<RenameEvent> out;

    std::unordered_set<std::string> seen_after;
    for (const auto& e : after.entities_) {
        if (!e.explicit_uid) continue;
        seen_after.insert(e.uid);
        const EntityId* prev = before.find_by_uid(e.uid);
        if (!prev) {
            out.push_back({RenameKind::Added, e.uid, {}, e.canonical_path});
        } else if (prev->canonical_path != e.canonical_path) {
            out.push_back({RenameKind::Renamed, e.uid, prev->canonical_path, e.canonical_path});
        }
    }
    for (const auto& e : before.entities_) {
        if (!e.explicit_uid) continue;
        if (seen_after.find(e.uid) == seen_after.end()) {
            out.push_back({RenameKind::Removed, e.uid, e.canonical_path, {}});
        }
    }

    std::sort(out.begin(), out.end(), [](const RenameEvent& a, const RenameEvent& b) {
        if (a.uid != b.uid) return a.uid < b.uid;
        return static_cast<int>(a.kind) < static_cast<int>(b.kind);
    });
    return out;
}

}  // namespace vsl::sema
