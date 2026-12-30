#include "vsl/model/diff.hpp"
#include "vsl/model/validate.hpp"
#include "vsl/model/xxh3.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cstring>
#include <iomanip>
#include <span>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <cstdio>
#include <vector>

namespace vsl {

namespace {

std::unordered_map<std::string, u32> canonical_paths(const Model& m);
u32 container_of_tail(const Model& m, u32 tail_id);


/// Finds a base entry whose TAIL is identical to a new entry's tail.
///
/// Indexing by the tail hash directly would mean hashing every base entry, which
/// turned a 0.75 ms diff into 509 ms. The body CONTAINER hash is already in the
/// HashTable that diff_models computes, so the index is built from it in O(n);
/// only a candidate that matches is verified with a full tail hash.
class BaseTailIndex {
public:
    BaseTailIndex(const Model& base, const HashTable& h) : base_(base), h_(h) {}

    /// Path of a base entry with an identical tail, or nullptr.
    const std::string* find_for(const Model& new_m, const HashTable& hashes, u32 eid) {
        if (eid >= new_m.entries.size()) return nullptr;
        const u32 nt = new_m.entries[eid].tail;
        if (!built_) build();

        const u32 bcid = body_container_of(new_m, eid);
        if (bcid == kNullId || bcid >= new_m.containers.size()) return nullptr;
        const u64 bh = hashes.container_hashes[bcid];
        auto it = by_container_.find(bh);
        if (it == by_container_.end()) return nullptr;

        // Verify the whole tail, so an entry with the same body but a different
        // declared type is not substituted.
        const u64 want = hash_tail(new_m, nt);
        for (const auto& cand : it->second) {
            if (cand.entry >= base_.entries.size()) continue;
            if (hash_tail(base_, base_.entries[cand.entry].tail) == want) return &cand.path;
        }
        return nullptr;
    }

    /// Only share when re-encoding the tail would cost more than the reference.
    static bool worthwhile(const Model& m, u32 tail_id) {
        if (tail_id == kNullId) return false;
        return size_estimate(m, tail_id) > 64;
    }

    /// Container id of an entry's block body, or kNullId.
    static u32 body_container_of(const Model& m, u32 eid) {
        if (eid >= m.entries.size()) return kNullId;
        const u32 t = m.entries[eid].tail;
        return body_container_of_tail(m, t);
    }

    static u32 body_container_of_tail(const Model& m, u32 t) {
        return container_of_tail(m, t);
    }

private:
    struct Cand {
        u32 entry;
        std::string path;
    };

    void build() {
        built_ = true;
        // Canonical (disambiguated, package-relative) paths, so two same-named
        // blocks get distinct slots instead of colliding on the first match.
        for (const auto& [path, eid] : canonical_paths(base_)) {
            const auto& e = base_.entries[eid];
            if (e.tail == kNullId) continue;
            const u32 bc = BaseTailIndex::body_container_of(base_, eid);
            if (bc != kNullId && bc < h_.container_hashes.size() &&
                h_.container_hashes[bc] != 0) {
                by_container_[h_.container_hashes[bc]].push_back({eid, path});
            }
        }
    }

    /// Cheap proxy for "would this tail dominate the patch".
    static u64 size_estimate(const Model& m, u32 tail_id) {
        u64 n = 0;
        std::vector<u32> stack;
        if (tail_id < m.tails.size()) stack.push_back(tail_id);
        u32 guard = 0;
        while (!stack.empty() && guard < 200000) {
            ++guard;
            const u32 t = stack.back();
            stack.pop_back();
            if (t == kNullId || t >= m.tails.size()) continue;
            const auto& tr = m.tails[t];
            n += 8;
            if (n > 64) return n;
            if (tr.kind == TailKind::Typed) {
                stack.push_back(tr.b);
                continue;
            }
            const u32 cid = body_container_of_tail(m, t);
            if (cid != kNullId && cid < m.containers.size()) {
                const auto& c = m.containers[cid];
                n += 8ull * c.entries_cnt;
                if (n > 64) return n;
                for (u32 i = 0; i < c.entries_cnt; ++i) {
                    const u32 ch = m.chld[c.entries_off + i];
                    if (ch < m.entries.size()) stack.push_back(m.entries[ch].tail);
                }
            }
        }
        return n;
    }

    const Model& base_;
    const HashTable& h_;
    bool built_ = false;
    std::unordered_map<u64, std::vector<Cand>> by_container_;
};

}  // namespace


namespace {

std::unordered_map<std::string, u32> canonical_paths(const Model& m) {
    std::unordered_map<std::string, u32> out;
    out.reserve(m.entries.size() * 2 + 1);
    std::vector<std::pair<u32, std::string>> stack;

    const auto push_children = [&](std::span<const u32> kids, const std::string& parent, ContainerKind kind) {
        for (u32 i = 0; i < kids.size(); ++i) {
            stack.emplace_back(kids[i], parent + "/" + m.address_segment(kids[i], kind, i));
        }
    };

    push_children(m.root_entries, {}, ContainerKind::Brace);
    while (!stack.empty()) {
        auto [eid, path] = std::move(stack.back());
        stack.pop_back();
        if (eid >= m.entries.size()) continue;
        out.emplace(path, eid);
        const u32 cid = BaseTailIndex::body_container_of(m, eid);
        if (cid == kNullId || cid >= m.containers.size()) continue;
        const auto& c = m.containers[cid];
        push_children(m.container_entries(cid), path, c.kind);
    }
    return out;
}


std::vector<u32> container_entries(const Model& m, u32 cid) {
    const auto& c = m.containers[cid];
    return std::vector<u32>(m.chld.begin() + c.entries_off,
                            m.chld.begin() + c.entries_off + c.entries_cnt);
}

/// Container id a tail binds, or kNullId.
///
/// A list value (`L = [ ... ]`) parses as TailKind::Bind over a container VALUE,
/// and Bind was missing here — so a list was never recursed into and appending one
/// item to a 1,500-item list was emitted as a single op carrying the whole list
/// (246 KB). Every tail shape that can carry a container has to be covered.
u32 container_of_tail(const Model& m, u32 tail_id) {
    if (tail_id == kNullId || tail_id >= m.tails.size()) return kNullId;
    const auto& t = m.tails[tail_id];
    const auto container_of_value = [&](u32 vid) -> u32 {
        if (vid == kNullId || vid >= m.values.size()) return kNullId;
        if (m.values[vid].kind != ValueKind::Container) return kNullId;
        return static_cast<u32>(m.values[vid].payload);
    };
    switch (t.kind) {
        case TailKind::Body:
            return t.a;
        case TailKind::Bare:
        case TailKind::Bind:
        case TailKind::In:
            return container_of_value(t.a);
        case TailKind::Typed:
            return container_of_tail(m, t.b);
        case TailKind::Out:
            return t.c;
        default:
            return kNullId;
    }
}

u32 child_block(const Model& m, u32 eid) {
    const auto& e = m.entries[eid];
    if (e.tail == kNullId) return kNullId;
    return container_of_tail(m, e.tail);
}

bool same_header(const Model& a, const EntryRec& ea, const HashTable& ah,
                 const Model& b, const EntryRec& eb, const HashTable& bh) {
    if (ea.typeargs_cnt != eb.typeargs_cnt || ah.container_hashes[ea.params] != bh.container_hashes[eb.params])
        return false;
    if (ea.head || eb.head) {
        const auto left = a.ref_simple_name(ea.head);
        const auto right = b.ref_simple_name(eb.head);
        if (left && right) {
            const auto& ra = a.refs[ea.head];
            const auto& rb = b.refs[eb.head];
            if (*left != *right || ra.up_levels != rb.up_levels ||
                a.parts[a.chld[ra.parts_off]].sep != b.parts[b.chld[rb.parts_off]].sep) return false;
        } else if (hash_ref(a, ea.head) != hash_ref(b, eb.head)) return false;
    }
    for (u32 i = 0; i < ea.typeargs_cnt; ++i) {
        if (hash_type(a, a.chld[ea.typeargs_off + i]) != hash_type(b, b.chld[eb.typeargs_off + i]))
            return false;
    }
    return true;
}

bool same_body_shell(const Model& a, u32 ea_id, const Model& b, u32 eb_id) {
    const auto& ea = a.entries[ea_id];
    const auto& eb = b.entries[eb_id];
    u32 ca = child_block(a, ea_id);
    u32 cb = child_block(b, eb_id);
    if (ca == kNullId || cb == kNullId) return false;
    if (a.containers[ca].kind != b.containers[cb].kind ||
        a.containers[ca].role != b.containers[cb].role)
        return false;
    const auto& ta = a.tails[ea.tail];
    const auto& tb = b.tails[eb.tail];
    if (ta.kind != tb.kind) return false;
    if (ta.kind == TailKind::Typed) {
        if (hash_type(a, ta.a) != hash_type(b, tb.a)) return false;
        if (a.tails[ta.b].kind != b.tails[tb.b].kind) return false;
    }
    if (ta.kind == TailKind::Out) {
        if (ta.b != tb.b) return false;
        for (u32 i = 0; i < ta.b; ++i) {
            if (hash_ref(a, a.chld[ta.a + i]) != hash_ref(b, b.chld[tb.a + i]))
                return false;
        }
    }
    return true;
}

std::vector<u32> match_members(const Model& before, std::span<const u32> old_ids,
                               const Model& after, std::span<const u32> new_ids, ContainerKind kind) {
    std::unordered_map<std::string, u32> positions;
    positions.reserve(old_ids.size());
    for (u32 i = 0; i < old_ids.size(); ++i) {
        if (!positions.emplace(before.address_segment(old_ids[i], kind, i), i).second)
            throw std::invalid_argument("diff: duplicate object member");
    }
    std::vector<u32> matched(new_ids.size(), kNoOrdinal);
    for (u32 i = 0; i < new_ids.size(); ++i) {
        auto it = positions.find(after.address_segment(new_ids[i], kind, i));
        if (it != positions.end()) matched[i] = it->second;
    }
    return matched;
}

std::vector<u32> match_list(const HashTable& before, std::span<const u32> old_ids,
                            const HashTable& after, std::span<const u32> new_ids) {
    const auto old_hash = [&](size_t i) { return before.entry_hashes[old_ids[i]]; };
    const auto new_hash = [&](size_t i) { return after.entry_hashes[new_ids[i]]; };
    std::vector<u32> matched(new_ids.size(), kNoOrdinal);
    u32 begin = 0, last_old = static_cast<u32>(old_ids.size()), last_new = static_cast<u32>(new_ids.size());
    while (begin < last_old && begin < last_new && old_hash(begin) == new_hash(begin)) {
        matched[begin] = begin;
        ++begin;
    }
    while (last_old > begin && last_new > begin && old_hash(last_old - 1) == new_hash(last_new - 1)) {
        matched[--last_new] = --last_old;
    }
    if (last_new == begin || last_old == begin) return matched;

    // Equal items consume old positions in order; a self-link marks a consumed position.
    std::vector<u32> next(last_old - begin, kNoOrdinal);
    std::unordered_map<u64, u32> first;
    first.reserve(next.size());
    for (u32 i = last_old; i > begin;) {
        --i;
        auto [it, inserted] = first.emplace(old_hash(i), i);
        if (!inserted) {
            next[i - begin] = it->second;
            it->second = i;
        }
    }
    for (u32 i = begin; i < last_new; ++i) {
        auto it = first.find(new_hash(i));
        if (it == first.end() || it->second == kNoOrdinal) continue;
        const auto j = it->second;
        matched[i] = j;
        it->second = next[j - begin];
        next[j - begin] = j;
    }
    // Align edits with a neighbouring unchanged item before pairing any remaining gaps.
    for (u32 i = begin + 1; i < last_new; ++i) {
        if (matched[i] != kNoOrdinal || matched[i - 1] == kNoOrdinal) continue;
        const u32 j = matched[i - 1] + 1;
        if (j < last_old && next[j - begin] != j) matched[i] = next[j - begin] = j;
    }
    for (u32 i = last_new - 1; i > begin; --i) {
        if (matched[i - 1] != kNoOrdinal || matched[i] == kNoOrdinal || matched[i] == begin) continue;
        const u32 j = matched[i] - 1;
        if (next[j - begin] != j) matched[i - 1] = next[j - begin] = j;
    }
    u32 j = begin;
    for (u32 i = begin; i < last_new; ++i) {
        if (matched[i] != kNoOrdinal) continue;
        while (j < last_old && next[j - begin] == j) ++j;
        if (j < last_old) matched[i] = j++;
    }
    return matched;
}

void diff_entry_list(BaseTailIndex& base_index, const Model& old_m, const HashTable& old_h,
                     std::span<const u32> old_eids,
                     const Model& new_m, const HashTable& new_h,
                     std::span<const u32> new_eids,
                     const std::string& path,
                     Patch& patch, ContainerKind kind = ContainerKind::Brace) {
    const auto matched = kind == ContainerKind::Bracket
        ? match_list(old_h, old_eids, new_h, new_eids)
        : match_members(old_m, old_eids, new_m, new_eids, kind);
    std::vector<u32> positions(old_eids.size(), kNoOrdinal);
    u32 last = 0;
    bool reorder = false;
    for (const auto index : matched) {
        if (index == kNoOrdinal) continue;
        if (positions[index] != kNoOrdinal) throw std::invalid_argument("diff: duplicate object member");
        positions[index] = 0;
        reorder |= index < last;
        last = index;
    }
    for (size_t oi = positions.size(); oi-- > 0;) {
        if (positions[oi] == kNoOrdinal) {
            PatchOp op;
            op.op = PatchOpKind::DeleteEntry;
            op.path = path;
            op.entry_id = old_eids[oi];
            op.index = static_cast<u32>(oi);
            patch.ops.push_back(std::move(op));
        }
    }

    for (int pass = 0; pass < 2; ++pass) {
    for (size_t idx = 0; idx < matched.size(); ++idx) {
        u32 ne = new_eids[idx];
        const u32 old_pos_index = matched[idx];
        const bool is_insert = old_pos_index == kNoOrdinal;
        if ((pass == 0) == is_insert) continue;  // pass 0: updates only
        if (is_insert) {
            PatchOp op;
            op.op = PatchOpKind::InsertEntry;
            op.path = path;
            op.index = static_cast<u32>(idx);
            // Share the tail when the base already holds an identical one. This is
            // the copy/duplicate case: inserting a block whose body already exists
            // elsewhere in the base costs a name and a slot instead of a second
            // copy of the whole body.
            {
                const u32 nt = new_m.entries[ne].tail;
                if (nt != kNullId && BaseTailIndex::worthwhile(new_m, nt)) {
                    if (const std::string* bp = base_index.find_for(new_m, new_h, ne)) {
                        op.shared_tail = patch.add_shared_tail(*bp);
                        op.payload_id = patch.payload_arena.clone_entry_shell_from(new_m, ne);
                        patch.ops.push_back(std::move(op));
                        continue;
                    }
                }
            }
            op.payload_id = patch.payload_arena.clone_entry_from(new_m, ne);
            patch.ops.push_back(std::move(op));
            continue;
        }

        u32 oe = old_eids[old_pos_index];
        patch.stats.compared_entries++;
        if (old_h.entry_hashes[oe] == new_h.entry_hashes[ne]) {
            patch.stats.skipped_subtrees++;
            continue;
        }

        const auto& oer = old_m.entries[oe];
        const auto& ner = new_m.entries[ne];

        auto emit_mounts_if_changed = [&]() {
            if (!oer.mounts_cnt && !ner.mounts_cnt) return;
            if (hash_mounts(old_m, oer.mounts_off, oer.mounts_cnt) !=
                hash_mounts(new_m, ner.mounts_off, ner.mounts_cnt)) {
                std::vector<u32> mids;
                mids.reserve(ner.mounts_cnt);
                for (u32 i = 0; i < ner.mounts_cnt; ++i) {
                    mids.push_back(patch.payload_arena.clone_mount_from(
                        new_m, new_m.chld[ner.mounts_off + i]));
                }
                auto [moff, mcnt] = patch.payload_arena.push_chld(mids);
                PatchOp op;
                op.op = PatchOpKind::SetMounts;
                op.path = path;
                op.entry_id = old_eids[old_pos_index];
                op.payload_id = moff;
                op.payload_cnt = mcnt;
                patch.ops.push_back(std::move(op));
            }
        };

        const bool header_matches = same_header(old_m, oer, old_h, new_m, ner, new_h);
        if (header_matches && same_body_shell(old_m, oe, new_m, ne)) {
            emit_mounts_if_changed();
            u32 ca = child_block(old_m, oe);
            u32 cb = child_block(new_m, ne);
            if (old_h.container_hashes[ca] == new_h.container_hashes[cb]) {
                patch.stats.skipped_subtrees++;
            } else {
                const auto child_path = path + "/" + old_m.address_segment(oe, kind, old_pos_index);
                diff_entry_list(base_index, old_m, old_h, old_m.container_entries(ca),
                                new_m, new_h, new_m.container_entries(cb),
                                child_path, patch, old_m.containers[ca].kind);
            }
        } else if (header_matches) {
            emit_mounts_if_changed();
            // Same body but a different declared type: change just the type. The
            // generic SetTail below would carry the entire body again.
            {
                const u32 ca = child_block(old_m, oe);
                const u32 cb = child_block(new_m, ne);
                const bool same_body = ca != kNullId && cb != kNullId &&
                                       ca < old_m.containers.size() &&
                                       cb < new_m.containers.size() &&
                                       old_h.container_hashes[ca] == new_h.container_hashes[cb];
                const bool typed = oer.tail != kNullId && oer.tail < old_m.tails.size() &&
                                   ner.tail != kNullId && ner.tail < new_m.tails.size() &&
                                   old_m.tails[oer.tail].kind == TailKind::Typed &&
                                   new_m.tails[ner.tail].kind == TailKind::Typed;
                if (same_body && typed &&
                    hash_type(old_m, old_m.tails[oer.tail].a) !=
                        hash_type(new_m, new_m.tails[ner.tail].a)) {
                    PatchOp op;
                    op.op = PatchOpKind::SetType;
                    op.path = path;
                    op.entry_id = old_eids[old_pos_index];
                    op.payload_id =
                        patch.payload_arena.clone_type_from(new_m, new_m.tails[ner.tail].a);
                    patch.ops.push_back(std::move(op));
                    continue;
                }
            }
            if ((!oer.mounts_cnt && !ner.mounts_cnt) || hash_tail(old_m, oer.tail) != hash_tail(new_m, ner.tail)) {
                PatchOp op;
                op.op = PatchOpKind::SetTail;
                op.path = path;
                op.entry_id = old_eids[old_pos_index];
                op.payload_id = patch.payload_arena.clone_tail_from(new_m, ner.tail);
                patch.ops.push_back(std::move(op));
            }
        } else {
            PatchOp op;
            op.op = PatchOpKind::ReplaceEntry;
            op.path = path;
            op.entry_id = old_eids[old_pos_index];
            // If the base already holds this exact tail, reference it instead of
            // re-encoding it. Copying or moving a large block then costs a name
            // and a slot, not a second copy of the block.
            const u32 nt = ner.tail;
            if (nt != kNullId && BaseTailIndex::worthwhile(new_m, nt)) {
                if (const std::string* bp = base_index.find_for(new_m, new_h, ne)) {
                    op.shared_tail = patch.add_shared_tail(*bp);
                    op.payload_id = patch.payload_arena.clone_entry_shell_from(new_m, ne);
                    patch.ops.push_back(std::move(op));
                    continue;
                }
            }
            op.payload_id = patch.payload_arena.clone_entry_from(new_m, ne);
            patch.ops.push_back(std::move(op));
        }
    }

    }

    if (reorder) {
        u32 survivor = 0;
        for (u32 i = 0; i < matched.size(); ++i) {
            if (matched[i] == kNoOrdinal) continue;
            while (positions[survivor] == kNoOrdinal) ++survivor;
            positions[survivor++] = i;
        }

        PatchOp op;
        op.op = PatchOpKind::Reorder;
        op.path = path;
        op.perm.reserve(matched.size());
        for (u32 i = 0; i < matched.size(); ++i)
            op.perm.push_back(matched[i] == kNoOrdinal ? i : positions[matched[i]]);
        patch.ops.push_back(std::move(op));
    }
}

/// Split a canonical path into segments, respecting backtick-quoted names.
///
/// A name that is not a bare identifier is printed quoted, and can legally
/// contain `/` (`` `q/r` ``). Splitting on every `/` cut those names in half, so
/// the traversal disagreed with canonical_paths, which builds them without
/// splitting. Inside a quoted name a doubled backtick is a literal backtick.
std::vector<std::string> split_path_segments(const std::string& path) {
    std::vector<std::string> segs;
    std::string cur;
    bool quoted = false;
    for (size_t i = 0; i < path.size(); ++i) {
        const char c = path[i];
        if (c == '`') {
            if (quoted && i + 1 < path.size() && path[i + 1] == '`') {
                cur.push_back('`');
                cur.push_back('`');
                ++i;
                continue;
            }
            quoted = !quoted;
            cur.push_back(c);
            continue;
        }
        if (c == '/' && !quoted) {
            if (!cur.empty()) segs.push_back(cur);
            cur.clear();
            continue;
        }
        cur.push_back(c);
    }
    if (!cur.empty()) segs.push_back(cur);
    return segs;
}

u32 resolve_container(const Model& base, const std::string& path) {
    std::span<const u32> peers = base.root_entries;
    u32 cid = kNullId;
    for (const auto& seg : split_path_segments(path)) {
        const auto kind = cid ? base.containers[cid].kind : ContainerKind::Brace;
        u32 eid = kNullId;
        if (kind == ContainerKind::Bracket) {
            u32 index = 0;
            const auto end = seg.data() + seg.size();
            const auto pos = std::from_chars(seg.data() + 1, end, index);
            if (seg.front() == '#' && pos.ec == std::errc{} && pos.ptr == end && index < peers.size() &&
                base.address_segment(peers[index], kind, index) == seg) eid = peers[index];
        } else {
            for (u32 i = 0; i < peers.size(); ++i) {
                if (base.address_segment(peers[i], kind, i) == seg) {
                    eid = peers[i];
                    break;
                }
            }
        }
        if (!eid) throw std::runtime_error("patch path segment not found: " + seg);
        cid = child_block(base, eid);
        if (!cid) throw std::runtime_error("patch target has no child container: " + seg);
        peers = base.container_entries(cid);
    }
    return cid;
}

void write_back_entries(Model& doc, u32 target_cid, const std::vector<u32>& updated) {
    if (!target_cid) {
        doc.root_entries = updated;
        return;
    }
    auto [off, cnt] = doc.push_chld(updated);
    doc.containers[target_cid].entries_off = off;
    doc.containers[target_cid].entries_cnt = cnt;
}

std::vector<u32> read_entries_at(const Model& doc, u32 cid) {
    return cid ? container_entries(doc, cid) : doc.root_entries;
}

std::vector<u32> capture_shared_tails(const Model& base, const Patch& patch, Model& arena) {
    if (patch.shared_tails.empty()) return {};
    const auto paths = canonical_paths(base);
    std::vector<u32> ids;
    ids.reserve(patch.shared_tails.size());
    for (const auto& path : patch.shared_tails) {
        auto it = paths.find(path);
        if (it == paths.end()) throw std::runtime_error("patch: shared tail path not in base: " + path);
        ids.push_back(arena.clone_tail_from(base, base.entries[it->second].tail));
    }
    return ids;
}

}  // namespace


namespace {

void collapse_moves(Patch& patch, const HashTable& old_h) {
    bool any_delete = false, any_insert = false;
    for (const auto& op : patch.ops) {
        any_delete |= op.op == PatchOpKind::DeleteEntry;
        any_insert |= op.op == PatchOpKind::InsertEntry && op.shared_tail == kNoSharedTail;
    }
    if (!any_delete || !any_insert) return;

    // Containers whose order a Reorder rewrites; a move there cannot be modelled.
    std::unordered_set<std::string> reordered;
    for (const auto& op : patch.ops) {
        if (op.op == PatchOpKind::Reorder) reordered.insert(op.path);
    }

    struct Side {
        size_t op_index;
        std::string path;
        u64 hash;
    };
    std::vector<Side> dels, ins;
    for (size_t i = 0; i < patch.ops.size(); ++i) {
        const auto& op = patch.ops[i];
        if (op.op == PatchOpKind::DeleteEntry) {
            // The delete carries the base entry id, so the content hash needs no path
            // lookup at all.
            const u64 h = old_h.entry_hashes.at(op.entry_id);
            if (h != 0) dels.push_back({i, op.path, h});
        } else if (op.op == PatchOpKind::InsertEntry) {
            // A shell payload has no full content hash to compare.
            if (op.shared_tail != kNoSharedTail) continue;
            if (reordered.count(op.path) != 0) continue;
            const u64 h = hash_entry(patch.payload_arena, op.payload_id);
            if (h != 0) ins.push_back({i, op.path, h});
        }
    }
    if (dels.empty() || ins.empty()) return;

    // ---- phase 1: match, WITHOUT mutating yet -------------------------------
    struct Pair { size_t del; size_t ins; };
    std::vector<Pair> pairs;
    std::unordered_map<u64, size_t> heads;
    heads.reserve(dels.size());
    std::vector<size_t> next(dels.size(), dels.size());
    for (size_t d = dels.size(); d-- > 0;) {
        if (reordered.contains(dels[d].path)) continue;
        auto [it, inserted] = heads.emplace(dels[d].hash, d);
        if (!inserted) {
            next[d] = it->second;
            it->second = d;
        }
    }
    for (size_t k = 0; k < ins.size(); ++k) {
        auto it = heads.find(ins[k].hash);
        if (it == heads.end()) continue;
        auto* link = &it->second;
        while (*link < dels.size() && dels[*link].path == ins[k].path) link = &next[*link];
        if (*link == dels.size()) continue;
        pairs.push_back({*link, k});
        *link = next[*link];
    }
    if (pairs.empty()) return;

    // ---- phase 2: validate per destination container -----------------------
    //
    // An insert's index was computed with the move's source entry still present.
    // If the destination also receives a plain insert, dropping the delete leaves
    // that index wrong, so such a container keeps plain delete+insert for all of
    // its pairs. Only containers whose inserts are ALL paired are collapsed.
    std::unordered_map<std::string, int> total_ins, paired_ins;
    for (const auto& i : ins) ++total_ins[i.path];
    for (const auto& p : pairs) ++paired_ins[ins[p.ins].path];

    // A container that is both a move source and a move destination forms a cycle
    // whose two halves cannot both be satisfied by sequential index insertion.
    std::unordered_set<std::string> move_src, move_dst;
    for (const auto& p : pairs) {
        move_src.insert(dels[p.del].path);
        move_dst.insert(ins[p.ins].path);
    }
    std::unordered_set<std::string> conflicted;
    for (const auto& c : move_src) {
        if (move_dst.count(c) != 0) conflicted.insert(c);
    }

    std::vector<Pair> usable;
    usable.reserve(pairs.size());
    for (const auto& p : pairs) {
        if (conflicted.count(dels[p.del].path) != 0) continue;
        if (conflicted.count(ins[p.ins].path) != 0) continue;
        const std::string& dst = ins[p.ins].path;
        const std::string& src = dels[p.del].path;
        // A plain insert in either container has an index computed against a state
        // where the moved entry was still present (source) or absent (destination),
        // and dropping the delete changes exactly that. Leave those as delete+insert.
        if (total_ins[dst] != paired_ins[dst]) continue;
        if (total_ins[src] != paired_ins[src]) continue;
        usable.push_back(p);
    }
    if (usable.empty()) return;

    // ---- phase 3: rewrite ---------------------------------------------------
    std::vector<bool> drop_op(patch.ops.size(), false);
    for (const auto& p : usable) {
        const auto& d = dels[p.del];
        const auto& i = ins[p.ins];
        PatchOp mv;
        mv.op = PatchOpKind::MoveEntry;
        mv.src_path = d.path;
        mv.path = i.path;
        mv.index = patch.ops[i.op_index].index;
        // Identity of the moved entry, so apply/invert need no key lookup.
        mv.src_entry_id = patch.ops[d.op_index].entry_id;
        drop_op[d.op_index] = true;
        patch.ops[i.op_index] = std::move(mv);
    }

    std::vector<PatchOp> kept;
    kept.reserve(patch.ops.size());
    for (size_t i = 0; i < patch.ops.size(); ++i) {
        if (drop_op[i]) continue;
        kept.push_back(std::move(patch.ops[i]));
    }
    patch.ops.swap(kept);
}

}  // namespace

Patch diff_models(const Model& old_m, const Model& new_m) {
    HashTable old_h = compute_hashes(old_m);
    HashTable new_h = compute_hashes(new_m);
    Patch patch;
    patch.base_hash = old_h.model_hash;
    patch.target_hash = new_h.model_hash;

    if (old_h.model_hash == new_h.model_hash && old_m.structural_equals(new_m)) {
        patch.stats.skipped_subtrees++;
        return patch;
    }

    // Package frame check
    if (!old_m.metadata_equals(new_m) || hash_ref(old_m, old_m.package_ref) != hash_ref(new_m, new_m.package_ref) ||
        hash_mounts(old_m, old_m.package_mounts_off, old_m.package_mounts_cnt) !=
            hash_mounts(new_m, new_m.package_mounts_off, new_m.package_mounts_cnt)) {
        patch.payload_arena.package_ref =
            patch.payload_arena.clone_ref_from(new_m, new_m.package_ref);
        std::vector<u32> pm;
        for (u32 i = 0; i < new_m.package_mounts_cnt; ++i) {
            pm.push_back(patch.payload_arena.clone_mount_from(
                new_m, new_m.chld[new_m.package_mounts_off + i]));
        }
        auto [off, cnt] = patch.payload_arena.push_chld(pm);
        patch.payload_arena.package_mounts_off = off;
        patch.payload_arena.package_mounts_cnt = cnt;
        patch.payload_arena.replace_metadata_from(new_m);
        PatchOp op;
        op.op = PatchOpKind::SetPackage;
        patch.ops.push_back(std::move(op));
    }

    // Usings frame check
    bool usings_diff = old_m.usings.size() != new_m.usings.size();
    if (!usings_diff) {
        for (size_t i = 0; i < old_m.usings.size(); ++i) {
            if (hash_ref(old_m, old_m.usings[i].ref) != hash_ref(new_m, new_m.usings[i].ref) ||
                hash_mounts(old_m, old_m.usings[i].mounts_off, old_m.usings[i].mounts_cnt) !=
                    hash_mounts(new_m, new_m.usings[i].mounts_off, new_m.usings[i].mounts_cnt)) {
                usings_diff = true;
                break;
            }
        }
    }
    if (usings_diff) {
        for (const auto& u : new_m.usings) {
            UsingRec nu;
            nu.ref = patch.payload_arena.clone_ref_from(new_m, u.ref);
            std::vector<u32> um;
            for (u32 j = 0; j < u.mounts_cnt; ++j) {
                um.push_back(patch.payload_arena.clone_mount_from(
                    new_m, new_m.chld[u.mounts_off + j]));
            }
            auto [off, cnt] = patch.payload_arena.push_chld(um);
            nu.mounts_off = off;
            nu.mounts_cnt = cnt;
            patch.payload_arena.usings.push_back(nu);
        }
        PatchOp op;
        op.op = PatchOpKind::SetUsings;
        patch.ops.push_back(std::move(op));
    }

    // Deduplicate the payload arena while it is built: repeated types, tails and
    // values are shared instead of cloned per op.
    CloneInterner interner;
    patch.payload_arena.clone_interner = &interner;

    BaseTailIndex base_index(old_m, old_h);
    diff_entry_list(base_index, old_m, old_h, old_m.root_entries,
                    new_m, new_h, new_m.root_entries,
                    "", patch);

    // Post-pass: collapse DeleteEntry+InsertEntry pairs that move one entry
    // between containers into a single MoveEntry. Without this a block move is
    // 2N ops, and a 1,500-child block produced 3,000 ops and a delta larger than
    // the whole document.
    patch.payload_arena.clone_interner = nullptr;  // do not outlive this scope
    collapse_moves(patch, old_h);
    return patch;
}

namespace {

struct PathState {
    explicit PathState(const Model& source) : base(source) {}
    const Model& base;
    std::unordered_map<std::string, u32> containers;
    std::string path;
    bool loaded = false;
    std::vector<u32> entries;

    std::vector<u32> replacements;
    std::vector<u32> positions;
    unsigned probes = 0;

    u32 resolve_id(u32 id) const {
        return id < replacements.size() && replacements[id] ? replacements[id] : id;
    }

    size_t position(u32 id) {
        const u32 want = resolve_id(id);
        if (!want) throw std::runtime_error("patch: null entry id");
        if (entries.size() >= 64 && ++probes == 3) {
            if (positions.empty()) positions.resize(base.entries.size());
            for (size_t i = entries.size(); i-- > 0;)
                if (entries[i] < positions.size()) positions[entries[i]] = static_cast<u32>(i);
        }
        // Positions are hints: container edits can invalidate a cached slot.
        if (want < positions.size()) {
            const auto i = positions[want];
            if (i < entries.size() && entries[i] == want) return i;
        }
        auto it = std::find(entries.begin(), entries.end(), want);
        if (it == entries.end()) throw std::runtime_error("patch: entry id not in container");
        return static_cast<size_t>(it - entries.begin());
    }

    // A list edit shifts subsequent slots. Resolve against the immutable input, never the live order.
    u32 container(const std::string& p) {
        if (p.empty()) return kNullId;
        auto [it, inserted] = containers.try_emplace(p);
        if (inserted) it->second = resolve_container(base, p);
        return it->second;
    }

    void load(const Model& doc, const std::string& p) {
        path = p;
        probes = 0;
        entries = read_entries_at(doc, container(p));
        loaded = true;
    }

    void flush(Model& doc) {
        if (!loaded) return;
        write_back_entries(doc, container(path), entries);
        loaded = false;
    }

};

void apply_op(Model& doc, const Model& payload, const PatchOp& op, PathState& st,
              const Model& shared_arena, const std::vector<u32>& shared_tail_ids) {
    if (op.op == PatchOpKind::SetPackage) {
        doc.package_ref = doc.clone_ref_from(payload, payload.package_ref);
        std::vector<u32> pm;
        for (u32 i = 0; i < payload.package_mounts_cnt; ++i) {
            pm.push_back(doc.clone_mount_from(payload, payload.chld[payload.package_mounts_off + i]));
        }
        auto [off, cnt] = doc.push_chld(pm);
        doc.package_mounts_off = off;
        doc.package_mounts_cnt = cnt;
        doc.replace_metadata_from(payload);
        return;
    }
    if (op.op == PatchOpKind::SetUsings) {
        doc.usings.clear();
        for (const auto& u : payload.usings) {
            UsingRec nu;
            nu.ref = doc.clone_ref_from(payload, u.ref);
            std::vector<u32> um;
            for (u32 j = 0; j < u.mounts_cnt; ++j) {
                um.push_back(doc.clone_mount_from(payload, payload.chld[u.mounts_off + j]));
            }
            auto [off, cnt] = doc.push_chld(um);
            nu.mounts_off = off;
            nu.mounts_cnt = cnt;
            doc.usings.push_back(nu);
        }
        return;
    }

    // Path-based op: reuse the cached container when the path is unchanged.
    if (!st.loaded || st.path != op.path) {
        if (st.loaded) st.flush(doc);
        st.load(doc, op.path);
    }
    auto& entries = st.entries;

    switch (op.op) {
        case PatchOpKind::DeleteEntry: {
            const auto pos = st.position(op.entry_id);
            entries.erase(entries.begin() + static_cast<std::ptrdiff_t>(pos));
            break;
        }
        case PatchOpKind::InsertEntry: {
            u32 ne = doc.clone_entry_from(payload, op.payload_id);
            if (op.shared_tail != kNoSharedTail) {
                if (op.shared_tail >= shared_tail_ids.size() ||
                    shared_tail_ids[op.shared_tail] == kNullId) {
                    throw std::runtime_error("apply_patch: shared tail index out of range");
                }
                doc.entries[ne].tail =
                    doc.clone_tail_from(shared_arena, shared_tail_ids[op.shared_tail]);
            }
            size_t idx = std::min<size_t>(op.index, entries.size());
            entries.insert(entries.begin() + static_cast<std::ptrdiff_t>(idx), ne);
            break;
        }
        case PatchOpKind::SetType: {
            const u32 eid = entries[st.position(op.entry_id)];
            const u32 old_tail = doc.entries[eid].tail;
            if (old_tail == kNullId || old_tail >= doc.tails.size()) {
                throw std::runtime_error("apply_patch: SetType on a tailless entry");
            }
            // `.a` is a TypeId only on a Typed tail; on Bind/Bare it is a value id,
            // so writing a type there made hash_value index values[] out of range.
            if (doc.tails[old_tail].kind != TailKind::Typed) {
                throw std::runtime_error("apply_patch: SetType on a non-typed entry");
            }
            TailRec nt = doc.tails[old_tail];
            nt.a = doc.clone_type_from(payload, op.payload_id);
            doc.entries[eid].tail = doc.add_tail(nt);
            break;
        }
        case PatchOpKind::ReplaceEntry: {
            const auto pos = st.position(op.entry_id);
            {
                const u32 ne = doc.clone_entry_from(payload, op.payload_id);
                // A shared-tail payload is only a shell: its body is supplied by the
                // base at apply time. InsertEntry already did this; without it here a
                // shared replace loses the body and the result misses target_hash.
                if (op.shared_tail != kNoSharedTail) {
                    if (op.shared_tail >= shared_tail_ids.size() ||
                        shared_tail_ids[op.shared_tail] == kNullId) {
                        throw std::runtime_error("apply_patch: shared tail index out of range");
                    }
                    doc.entries[ne].tail =
                        doc.clone_tail_from(shared_arena, shared_tail_ids[op.shared_tail]);
                }
                if (op.entry_id >= st.replacements.size()) st.replacements.resize(doc.entries.size());
                st.replacements.at(op.entry_id) = ne;
                entries[pos] = ne;
            }
            break;
        }
        case PatchOpKind::SetMounts: {
            u32 eid = entries[st.position(op.entry_id)];
            std::vector<u32> mids;
            mids.reserve(op.payload_cnt);
            for (u32 i = 0; i < op.payload_cnt; ++i) {
                mids.push_back(doc.clone_mount_from(payload, payload.chld[op.payload_id + i]));
            }
            auto [moff, mcnt] = doc.push_chld(mids);
            doc.entries[eid].mounts_off = moff;
            doc.entries[eid].mounts_cnt = mcnt;
            break;
        }
        case PatchOpKind::SetTail: {
            u32 eid = entries[st.position(op.entry_id)];
            doc.entries[eid].tail = doc.clone_tail_from(payload, op.payload_id);
            break;
        }
        case PatchOpKind::Reorder: {
            std::vector<u32> reordered;
            reordered.reserve(op.perm.size());
            for (u32 idx : op.perm) {
                if (idx >= entries.size()) {
                    throw std::runtime_error("apply_patch: reorder index out of range");
                }
                reordered.push_back(entries[idx]);
            }
            entries = std::move(reordered);
            break;
        }
        default:
            break;
    }
}

}  // namespace


namespace {

/// Reject an op whose payload references fall outside the patch's arena.
///
/// The clone_* helpers only treat `kNullId` as absent; every other id is indexed
/// unchecked. A corrupted or hostile patch therefore read out of bounds and the
/// process died with SIGBUS instead of reporting a bad patch. Validating here
/// turns that into an exception.
void validate_op(const Patch& patch, const PatchOp& op) {
    const Model& a = patch.payload_arena;
    switch (op.op) {
        case PatchOpKind::InsertEntry:
        case PatchOpKind::ReplaceEntry:
            if (op.payload_id >= a.entries.size()) {
                throw std::runtime_error("apply_patch: entry payload id out of range");
            }
            break;
        case PatchOpKind::SetType:
            if (op.payload_id >= a.types.size()) {
                throw std::runtime_error("apply_patch: type payload id out of range");
            }
            break;
        case PatchOpKind::SetTail:
            if (op.payload_id >= a.tails.size()) {
                throw std::runtime_error("apply_patch: tail payload id out of range");
            }
            break;
        case PatchOpKind::SetMounts:
            if (op.payload_cnt > 0) {
                if (op.payload_id > a.chld.size() ||
                    op.payload_cnt > a.chld.size() - op.payload_id) {
                    throw std::runtime_error("apply_patch: mounts payload range out of range");
                }
            }
            break;
        case PatchOpKind::MoveEntry:
            break;
        default:
            break;
    }
    if (op.shared_tail != kNoSharedTail && op.shared_tail >= patch.shared_tails.size()) {
        throw std::runtime_error("apply_patch: shared tail index out of range");
    }
}

}  // namespace


namespace {

/// Check that every intra-arena reference is in bounds.
///
/// Validating only an op's payload id is not enough: a tail's `a`/`b`/`c`, a
/// value's payload, a container's entry range and so on are all indexed without
/// checks, so one corrupted field anywhere in the arena leads to an out-of-bounds
/// read later during apply. A single O(n) pass up front turns any corrupt patch
/// into an exception.
void validate_arena(const Model& a, bool fragment_roots = false) {
    ValidateLimits limits;
    limits.check_all_records = true;
    limits.fragment_roots = fragment_roots;
    const ValidateReport r = validate(a, limits);
    if (!r.ok) {
        throw std::runtime_error(std::string("apply_patch: corrupt payload arena (") + r.error + ")");
    }
}

}  // namespace

Model apply_patch(const Model& base, const Patch& patch) {
    if (hash_model(base) != patch.base_hash) {
        throw std::runtime_error("apply_patch: base_hash mismatch");
    }
    // Resolve shared tails BEFORE mutating anything: an op may reference a
    // subtree that a later op in the same patch deletes (a move does exactly
    // that), so resolving lazily against the changing document fails.
    Model shared_arena;
    const auto shared_tail_ids = capture_shared_tails(base, patch, shared_arena);

    validate_arena(patch.payload_arena);

    Model doc = base;

    PathState st(base);

    // Moves are applied through a small two-container cache. Reading and
    // rewriting the whole container per move is O(n^2): 2,000 moves took 149 ms.
    // Consecutive moves almost always share their source and destination, so the
    // containers are read once, mutated in place, and written back when a
    // different op arrives.
    std::string mv_src_path, mv_dst_path;
    std::vector<u32> mv_src, mv_dst;
    bool mv_dirty = false;
    auto mv_flush = [&]() {
        if (!mv_dirty) return;
        write_back_entries(doc, st.container(mv_src_path), mv_src);
        if (mv_dst_path != mv_src_path) write_back_entries(doc, st.container(mv_dst_path), mv_dst);
        mv_dirty = false;
    };

    for (const auto& op : patch.ops) {
        if (op.op == PatchOpKind::MoveEntry) {
            st.flush(doc);
            if (!mv_dirty || op.src_path != mv_src_path || op.path != mv_dst_path) {
                mv_flush();
                mv_src_path = op.src_path;
                mv_src = read_entries_at(doc, st.container(op.src_path));
                mv_dst_path = op.path;
                if (mv_dst_path != mv_src_path) {
                    mv_dst = read_entries_at(doc, st.container(op.path));
                }
            }
            size_t si = mv_src.size();
            if (op.src_entry_id != kNullId) {
                const u32 want = st.resolve_id(op.src_entry_id);
                for (size_t i = 0; i < mv_src.size(); ++i) {
                    if (mv_src[i] == want) { si = i; break; }
                }
            }
            if (si >= mv_src.size()) {
                throw std::runtime_error("apply_patch: move source not in container");
            }
            const u32 eid = mv_src[si];
            mv_src.erase(mv_src.begin() + static_cast<std::ptrdiff_t>(si));

            if (mv_dst_path == mv_src_path) {
                const size_t idx = std::min<size_t>(op.index, mv_src.size());
                mv_src.insert(mv_src.begin() + static_cast<std::ptrdiff_t>(idx), eid);
            } else {
                const size_t idx = std::min<size_t>(op.index, mv_dst.size());
                mv_dst.insert(mv_dst.begin() + static_cast<std::ptrdiff_t>(idx), eid);
            }
            mv_dirty = true;
            continue;
        }
        mv_flush();
        validate_op(patch, op);
        apply_op(doc, patch.payload_arena, op, st, shared_arena, shared_tail_ids);
    }
    mv_flush();
    st.flush(doc);
    if (hash_model(doc) != patch.target_hash) {
        throw std::runtime_error("apply_patch: resulting hash does not match target_hash");
    }
    return doc;
}

Patch invert_patch(const Model& base, const Patch& patch) {
    if (hash_model(base) != patch.base_hash) {
        throw std::runtime_error("invert_patch: base_hash mismatch");
    }
    // Same guard as apply_patch: inversion walks the payload arena too, so a
    // corrupt one must be rejected here rather than read out of bounds.
    validate_arena(patch.payload_arena);

    Model shared_arena;
    const auto shared_tail_ids = capture_shared_tails(base, patch, shared_arena);

    Patch inv;
    inv.base_hash = patch.target_hash;
    inv.target_hash = patch.base_hash;
    inv.stats = patch.stats;

    // Walk the forward ops, capturing the exact pre-state of each one, then emit
    // the inverse ops in reverse order. Capturing from a live forward simulation
    // (rather than reading `base` directly) is what makes Reorder and Delete
    // inverses correct when earlier ops in the same patch changed the key set.
    std::vector<PatchOp> inverse_ops;
    inverse_ops.reserve(patch.ops.size());

    Model work = base;
    // One PathState for the whole simulation: the pre-state reads below and the
    // forward application both go through it, so a run of ops on one container
    // resolves that container once. Flushing per op (the previous behaviour)
    // made invert_patch O(ops x container size): 80 seconds for 20000 ops.
    PathState st(base);
    for (const auto& op : patch.ops) {
        if (op.op == PatchOpKind::MoveEntry) {
            // A move has no generic inverse shape, so build its inverse directly
            // and apply the forward move here. Leaving it to the generic path
            // produced a bogus default-constructed op first.
            st.flush(work);

            const std::vector<u32> from = read_entries_at(work, st.container(op.src_path));
            size_t src_index = from.size();
            if (op.src_entry_id != kNullId) {
                const u32 want = st.resolve_id(op.src_entry_id);
                for (size_t i = 0; i < from.size(); ++i) {
                    if (from[i] == want) { src_index = i; break; }
                }
            }
            if (src_index >= from.size()) {
                throw std::runtime_error("invert_patch: move source not in container");
            }
            const u32 eid = from[src_index];

            PatchOp back;
            back.op = PatchOpKind::MoveEntry;
            back.src_path = op.path;
            back.src_entry_id = op.src_entry_id;
            back.path = op.src_path;
            back.index = static_cast<u32>(src_index);
            inverse_ops.push_back(std::move(back));

            std::vector<u32> src_now = from;
            src_now.erase(src_now.begin() + static_cast<std::ptrdiff_t>(src_index));
            write_back_entries(work, st.container(op.src_path), src_now);
            std::vector<u32> dst = read_entries_at(work, st.container(op.path));
            dst.insert(dst.begin() + static_cast<std::ptrdiff_t>(std::min<size_t>(op.index, dst.size())), eid);
            write_back_entries(work, st.container(op.path), dst);
            continue;
        }

        PatchOp iop;
        iop.path = op.path;
        iop.entry_id = op.entry_id;

        const bool path_based = op.op != PatchOpKind::SetPackage &&
                                op.op != PatchOpKind::SetUsings;
        if (path_based && (!st.loaded || st.path != op.path)) {
            if (st.loaded) st.flush(work);
            st.load(work, op.path);
        }

        switch (op.op) {
            case PatchOpKind::MoveEntry:
                // Handled above with `continue`; a move has no generic inverse.
                throw std::runtime_error("invert_patch: unhandled move");

            case PatchOpKind::SetType: {
                // Restore the previous declared type, captured from the live
                // forward state so nested type changes invert correctly.
                const u32 eid = st.entries[st.position(op.entry_id)];
                const u32 t = work.entries[eid].tail;
                if (t == kNullId || t >= work.tails.size() ||
                    work.tails[t].kind != TailKind::Typed) {
                    throw std::runtime_error("invert_patch: SetType on a non-Typed entry");
                }
                iop.op = PatchOpKind::SetType;
                iop.payload_id = inv.payload_arena.clone_type_from(work, work.tails[t].a);
                break;
            }

            case PatchOpKind::InsertEntry:
                // The inserted entry exists in the post-state; undo by deleting it.
                iop.op = PatchOpKind::DeleteEntry;
                break;

            case PatchOpKind::DeleteEntry: {
                // Locate by id, NOT by op.index: an earlier move-out may have removed a
                // peer, so the base position can address a different entry (or, with
                // an empty container, underflow size()-1 and read out of bounds).
                // idx_of_id throws when the entry is genuinely absent.
                const size_t idx = st.position(op.entry_id);
                iop.op = PatchOpKind::InsertEntry;
                iop.index = static_cast<u32>(idx);
                iop.payload_id = inv.payload_arena.clone_entry_from(work, st.entries[idx]);
                break;
            }

            case PatchOpKind::ReplaceEntry: {
                const u32 eid = st.entries[st.position(op.entry_id)];
                iop.op = PatchOpKind::ReplaceEntry;
                iop.payload_id = inv.payload_arena.clone_entry_from(work, eid);
                break;
            }

            case PatchOpKind::SetMounts: {
                const auto& e = work.entries[st.entries[st.position(op.entry_id)]];
                std::vector<u32> mids;
                mids.reserve(e.mounts_cnt);
                for (u32 i = 0; i < e.mounts_cnt; ++i) {
                    mids.push_back(inv.payload_arena.clone_mount_from(
                        work, work.chld[e.mounts_off + i]));
                }
                auto [moff, mcnt] = inv.payload_arena.push_chld(mids);
                iop.op = PatchOpKind::SetMounts;
                iop.payload_id = moff;
                iop.payload_cnt = mcnt;
                break;
            }

            case PatchOpKind::SetTail: {
                const u32 eid = st.entries[st.position(op.entry_id)];
                iop.op = PatchOpKind::SetTail;
                iop.payload_id = inv.payload_arena.clone_tail_from(work, work.entries[eid].tail);
                break;
            }

            case PatchOpKind::Reorder: {
                iop.op = PatchOpKind::Reorder;
                iop.perm.assign(op.perm.size(), 0);
                for (u32 i = 0; i < op.perm.size(); ++i) {
                    if (op.perm[i] < iop.perm.size()) iop.perm[op.perm[i]] = i;
                }
                break;
            }

            case PatchOpKind::SetPackage: {
                inv.payload_arena.package_ref =
                    inv.payload_arena.clone_ref_from(work, work.package_ref);
                std::vector<u32> pm;
                for (u32 i = 0; i < work.package_mounts_cnt; ++i) {
                    pm.push_back(inv.payload_arena.clone_mount_from(
                        work, work.chld[work.package_mounts_off + i]));
                }
                auto [off, cnt] = inv.payload_arena.push_chld(pm);
                inv.payload_arena.package_mounts_off = off;
                inv.payload_arena.package_mounts_cnt = cnt;
                inv.payload_arena.replace_metadata_from(work);
                iop.op = PatchOpKind::SetPackage;
                break;
            }

            case PatchOpKind::SetUsings: {
                for (const auto& u : work.usings) {
                    UsingRec nu;
                    nu.ref = inv.payload_arena.clone_ref_from(work, u.ref);
                    std::vector<u32> um;
                    for (u32 j = 0; j < u.mounts_cnt; ++j) {
                        um.push_back(inv.payload_arena.clone_mount_from(
                            work, work.chld[u.mounts_off + j]));
                    }
                    auto [off, cnt] = inv.payload_arena.push_chld(um);
                    nu.mounts_off = off;
                    nu.mounts_cnt = cnt;
                    inv.payload_arena.usings.push_back(nu);
                }
                iop.op = PatchOpKind::SetUsings;
                break;
            }
        }

        inverse_ops.push_back(std::move(iop));
        validate_op(patch, op);
        apply_op(work, patch.payload_arena, op, st, shared_arena, shared_tail_ids);
        if (op.op == PatchOpKind::InsertEntry) {
            inverse_ops.back().entry_id = st.entries[std::min<size_t>(op.index, st.entries.size() - 1)];
        }
    }
    st.flush(work);

    const auto indexed = [](const std::string& p) { return p.find("/#") != std::string::npos; };
    if (std::any_of(st.containers.begin(), st.containers.end(), [&](const auto& x) { return indexed(x.first); })) {
        std::vector<u32> slot(work.containers.size(), kNoOrdinal);
        std::vector<std::string> paths;
        for (const auto& [path, cid] : st.containers) {
            if (!indexed(path) || slot.at(cid) != kNoOrdinal) continue;
            slot[cid] = static_cast<u32>(paths.size());
            paths.emplace_back();
        }
        std::vector<std::pair<u32, std::string>> pending{{0, {}}};
        size_t missing = paths.size();
        while (missing && !pending.empty()) {
            auto [parent, prefix] = std::move(pending.back());
            pending.pop_back();
            const auto ids = parent ? work.container_entries(parent) : std::span<const u32>(work.root_entries);
            const auto kind = parent ? work.containers[parent].kind : ContainerKind::Brace;
            for (u32 i = 0; i < ids.size(); ++i) {
                const auto cid = child_block(work, ids[i]);
                if (!cid) continue;
                auto path = prefix + "/" + work.address_segment(ids[i], kind, i);
                if (slot.at(cid) != kNoOrdinal && paths[slot[cid]].empty()) {
                    paths[slot[cid]] = path;
                    if (!--missing) break;
                }
                pending.emplace_back(cid, std::move(path));
            }
        }
        auto redirect = [&](std::string& path) {
            if (!indexed(path)) return;
            const auto& result = paths.at(slot.at(st.containers.at(path)));
            if (result.empty()) throw std::runtime_error("invert_patch: missing target container");
            path = result;
        };
        for (auto& op : inverse_ops) {
            redirect(op.path);
            redirect(op.src_path);
        }
    }

    for (auto& iop : inverse_ops) {
        iop.entry_id = st.resolve_id(iop.entry_id);
        iop.src_entry_id = st.resolve_id(iop.src_entry_id);
    }

    inv.ops.assign(inverse_ops.rbegin(), inverse_ops.rend());
    return inv;
}

std::string format_patch(const Patch& patch) {
    auto op_name = [](PatchOpKind k) -> const char* {
        switch (k) {
            case PatchOpKind::SetPackage: return "set_package";
            case PatchOpKind::SetUsings: return "set_usings";
            case PatchOpKind::InsertEntry: return "insert_entry";
            case PatchOpKind::DeleteEntry: return "delete_entry";
            case PatchOpKind::ReplaceEntry: return "replace_entry";
            case PatchOpKind::SetMounts: return "set_mounts";
            case PatchOpKind::SetTail: return "set_tail";
            case PatchOpKind::Reorder: return "reorder";
            case PatchOpKind::MoveEntry: return "move_entry";
            case PatchOpKind::SetType: return "set_type";
        }
        return "?";
    };
    std::ostringstream oss;
    oss << "base:   " << std::hex << std::setw(16) << std::setfill('0') << patch.base_hash << "\n"
        << "target: " << std::hex << std::setw(16) << std::setfill('0') << patch.target_hash << "\n"
        << std::dec << "ops:    " << patch.ops.size()
        << " (skipped_subtrees=" << patch.stats.skipped_subtrees << ")\n";
    for (const auto& op : patch.ops) {
        const std::string loc = op.path.empty() ? "/" : op.path;
        oss << "  " << std::left << std::setw(14) << std::setfill(' ') << op_name(op.op)
            << " " << loc;
        if (op.op == PatchOpKind::MoveEntry) {
            oss << "  <- " << (op.src_path.empty() ? "/" : op.src_path);
        }
        if (op.shared_tail != kNoSharedTail) {
            oss << "  [shared#" << op.shared_tail << "]";
        }
        oss << "\n";
    }
    return oss.str();
}

// ---------------------------------------------------------------------------
// Zero-Redundancy Structure-Shared Value Delta (`DLT3`)
// ---------------------------------------------------------------------------

namespace {

inline bool is_leaf_value_kind(ValueKind k) {
    return k != ValueKind::Container && k != ValueKind::Mount && k != ValueKind::Entry;
}

class StructWalker {
public:
    explicit StructWalker(const Model& m, std::vector<u32>* out_slots,
                          std::vector<u32>* out_containers = nullptr)
        : m_(m), slots_(out_slots), containers_(out_containers) {
        buf_.reserve(m.entries.size() * 24 + 64);
    }

    u64 run() {
        put_u8(0x53);  // domain tag 'S'
        put_u64(hash_ref(m_, m_.package_ref));
        put_u32(static_cast<u32>(m_.usings.size()));
        for (const auto& u : m_.usings) {
            put_u64(hash_ref(m_, u.ref));
            walk_mounts(u.mounts_off, u.mounts_cnt);
        }
        walk_mounts(m_.package_mounts_off, m_.package_mounts_cnt);
        for (u32 id : m_.metadata_decls) put_u64(hash_entry(m_, id));

        put_u32(static_cast<u32>(m_.root_entries.size()));
        for (u32 eid : m_.root_entries) walk_entry(eid);

        return xxh3_64(buf_.data(), buf_.size());
    }

private:
    void put_u8(u8 v) { buf_.push_back(v); }
    void put_u32(u32 v) {
        size_t o = buf_.size();
        buf_.resize(o + 4);
        std::memcpy(buf_.data() + o, &v, 4);
    }
    void put_u64(u64 v) {
        size_t o = buf_.size();
        buf_.resize(o + 8);
        std::memcpy(buf_.data() + o, &v, 8);
    }

    void walk_mounts(u32 off, u32 cnt) {
        put_u32(cnt);
        for (u32 i = 0; i < cnt; ++i) {
            walk_mount(m_.chld[off + i]);
        }
    }

    void walk_mount(u32 mid) {
        if (mid == kNullId) { put_u8(0); return; }
        const auto& mr = m_.mounts[mid];
        put_u8(1);
        put_u8(mr.is_ref ? 1 : 0);
        put_u8(static_cast<u8>(mr.payload_kind));
        put_u64(hash_ref(m_, mr.path));
        switch (mr.payload_kind) {
            case MountPayloadKind::None:
                break;
            case MountPayloadKind::Value:
                walk_value(mr.payload);
                break;
            case MountPayloadKind::Container:
                walk_container(mr.payload);
                break;
            case MountPayloadKind::Mount:
                walk_mount(mr.payload);
                break;
        }
    }

    void walk_container(u32 cid) {
        if (cid == kNullId) { put_u8(0); return; }
        if (containers_) containers_->push_back(cid);
        const auto& c = m_.containers[cid];
        put_u8(1);
        put_u8(static_cast<u8>(c.kind));
        put_u8(static_cast<u8>(c.role));
        put_u32(c.entries_cnt);
        for (u32 i = 0; i < c.entries_cnt; ++i) {
            walk_entry(m_.chld[c.entries_off + i]);
        }
    }

    void walk_value(u32 vid) {
        if (vid == kNullId) { put_u8(0); return; }
        const auto& vr = m_.values[vid];
        if (is_leaf_value_kind(vr.kind)) {
            put_u8(0xFE);  // leaf value placeholder (independent of value kind/payload!)
            if (slots_) slots_->push_back(vid);
            return;
        }
        put_u8(static_cast<u8>(vr.kind));
        if (vr.kind == ValueKind::Container) {
            walk_container(static_cast<u32>(vr.payload));
        } else if (vr.kind == ValueKind::Mount) {
            walk_mount(static_cast<u32>(vr.payload));
        } else if (vr.kind == ValueKind::Entry) {
            walk_entry(static_cast<u32>(vr.payload));
        }
    }

    void walk_tail(u32 tid) {
        if (tid == kNullId) { put_u8(0); return; }
        const auto& tr = m_.tails[tid];
        put_u8(1);
        put_u8(static_cast<u8>(tr.kind));
        switch (tr.kind) {
            case TailKind::Typed:
                put_u64(hash_type(m_, tr.a));
                walk_tail(tr.b);
                break;
            case TailKind::Bind:
            case TailKind::In:
            case TailKind::Bare:
                walk_value(tr.a);
                break;
            case TailKind::Out:
                put_u32(tr.b);
                for (u32 i = 0; i < tr.b; ++i) {
                    put_u64(hash_ref(m_, m_.chld[tr.a + i]));
                }
                walk_container(tr.c);
                break;
            case TailKind::InOut:
                put_u64(hash_ref(m_, tr.a));
                break;
            case TailKind::Body:
                walk_container(tr.a);
                break;
        }
    }

    void walk_entry(u32 eid) {
        if (eid == kNullId) { put_u8(0); return; }
        const auto& e = m_.entries[eid];
        put_u8(1);
        put_u64(hash_ref(m_, e.head));
        put_u32(e.typeargs_cnt);
        for (u32 i = 0; i < e.typeargs_cnt; ++i) {
            put_u64(hash_type(m_, m_.chld[e.typeargs_off + i]));
        }
        walk_container(e.params);
        walk_mounts(e.mounts_off, e.mounts_cnt);
        walk_tail(e.tail);
    }

    const Model& m_;
    std::vector<u32>* slots_;
    std::vector<u32>* containers_;
    std::vector<u8> buf_;
};

bool leaf_values_equal(const Model& a, u32 va, const Model& b, u32 vb) {
    const auto& ra = a.values[va];
    const auto& rb = b.values[vb];
    if (ra.kind != rb.kind) return false;
    switch (ra.kind) {
        case ValueKind::Null:
        case ValueKind::NaN:
        case ValueKind::Inf:
        case ValueKind::NegInf:
            return true;
        case ValueKind::Int:
            return ra.payload == rb.payload;
        case ValueKind::Float: {
            double da = std::bit_cast<double>(ra.payload);
            double db = std::bit_cast<double>(rb.payload);
            if (da == 0.0) da = 0.0;
            if (db == 0.0) db = 0.0;
            return std::bit_cast<u64>(da) == std::bit_cast<u64>(db);
        }
        case ValueKind::String:
            return a.str(static_cast<u32>(ra.payload)) == b.str(static_cast<u32>(rb.payload));
        case ValueKind::DataRef: {
            const u32 da_id = static_cast<u32>(ra.payload);
            const u32 db_id = static_cast<u32>(rb.payload);
            if (da_id == kNullId || db_id == kNullId) return da_id == db_id;
            if (da_id >= a.data_refs.size() || db_id >= b.data_refs.size()) return false;
            const auto& da = a.data_refs[da_id];
            const auto& db = b.data_refs[db_id];
            if (a.str(da.locator) != b.str(db.locator) ||
                a.str(da.digest_algo) != b.str(db.digest_algo) ||
                a.str(da.digest_hex) != b.str(db.digest_hex)) {
                return false;
            }
            if ((da.params == 0) != (db.params == 0)) return false;
            return !da.params || hash_container(a, da.params) == hash_container(b, db.params);
        }
        case ValueKind::Ref:
        case ValueKind::Eval: {
            u32 ria = static_cast<u32>(ra.payload);
            u32 rib = static_cast<u32>(rb.payload);
            if (ria == kNullId || rib == kNullId) return ria == rib;
            const auto& rra = a.refs[ria];
            const auto& rrb = b.refs[rib];
            if (rra.scope != rrb.scope || rra.up_levels != rrb.up_levels ||
                rra.parts_cnt != rrb.parts_cnt) {
                return false;
            }
            for (u32 i = 0; i < rra.parts_cnt; ++i) {
                const auto& pa = a.parts[a.chld[rra.parts_off + i]];
                const auto& pb = b.parts[b.chld[rrb.parts_off + i]];
                if (pa.sep != pb.sep || pa.quoted != pb.quoted || pa.ordinal != pb.ordinal ||
                    a.str(pa.name) != b.str(pb.name)) {
                    return false;
                }
            }
            return true;
        }
        default:
            return false;
    }
}

bool is_bare_leaf_entry(const Model& m, u32 eid, u32& out_vid) {
    if (eid == kNullId) return false;
    const auto& e = m.entries[eid];
    if (e.head != kNullId || e.typeargs_cnt != 0 || e.params != kNullId ||
        e.mounts_cnt != 0 || e.tail == kNullId) {
        return false;
    }
    const auto& t = m.tails[e.tail];
    if (t.kind != TailKind::Bare || t.a == kNullId) return false;
    if (!is_leaf_value_kind(m.values[t.a].kind) || m.values[t.a].kind == ValueKind::DataRef) return false;
    out_vid = t.a;
    return true;
}

ValueDeltaEntry extract_leaf_entry(const Model& m, u32 slot_id, u32 vid);
void write_leaf_entry(Model& m, u32 vid, const ValueDeltaEntry& entry);

u32 make_bare_leaf_entry(Model& m, const ValueDeltaEntry& val) {
    ValueRec vr;
    u32 vid = m.add_value(vr);
    write_leaf_entry(m, vid, val);
    TailRec tr;
    tr.kind = TailKind::Bare;
    tr.a = vid;
    u32 tid = m.add_tail(tr);
    EntryRec er;
    er.tail = tid;
    return m.add_entry(er);
}

class CompactDiffer {
public:
    CompactDiffer(const Model& old_m, const Model& new_m, ValueDelta& out)
        : a_(old_m), b_(new_m), out_(out) {}

    bool run() {
        if (!a_.metadata_equals(b_) || hash_ref(a_, a_.package_ref) != hash_ref(b_, b_.package_ref)) return false;
        if (a_.usings.size() != b_.usings.size()) return false;
        for (size_t i = 0; i < a_.usings.size(); ++i) {
            if (hash_ref(a_, a_.usings[i].ref) != hash_ref(b_, b_.usings[i].ref)) return false;
            if (!diff_mounts(a_.usings[i].mounts_off, a_.usings[i].mounts_cnt,
                             b_.usings[i].mounts_off, b_.usings[i].mounts_cnt)) {
                return false;
            }
        }
        if (!diff_mounts(a_.package_mounts_off, a_.package_mounts_cnt,
                         b_.package_mounts_off, b_.package_mounts_cnt)) {
            return false;
        }
        if (a_.root_entries.size() != b_.root_entries.size()) return false;
        for (size_t i = 0; i < a_.root_entries.size(); ++i) {
            if (!diff_entry(a_.root_entries[i], b_.root_entries[i])) return false;
        }
        return true;
    }

private:
    void skip_old_mounts(u32 off, u32 cnt) {
        for (u32 i = 0; i < cnt; ++i) skip_old_mount(a_.chld[off + i]);
    }
    void skip_old_mount(u32 mid) {
        if (mid == kNullId) return;
        const auto& mr = a_.mounts[mid];
        if (mr.payload_kind == MountPayloadKind::Value) skip_old_value(mr.payload);
        else if (mr.payload_kind == MountPayloadKind::Container) skip_old_container(mr.payload);
        else if (mr.payload_kind == MountPayloadKind::Mount) skip_old_mount(mr.payload);
    }
    void skip_old_container(u32 cid) {
        if (cid == kNullId) return;
        ++cur_container_;
        const auto& c = a_.containers[cid];
        for (u32 i = 0; i < c.entries_cnt; ++i) skip_old_entry(a_.chld[c.entries_off + i]);
    }
    void skip_old_value(u32 vid) {
        if (vid == kNullId) return;
        const auto& vr = a_.values[vid];
        if (is_leaf_value_kind(vr.kind)) { ++cur_slot_; return; }
        if (vr.kind == ValueKind::Container) skip_old_container(static_cast<u32>(vr.payload));
        else if (vr.kind == ValueKind::Mount) skip_old_mount(static_cast<u32>(vr.payload));
        else if (vr.kind == ValueKind::Entry) skip_old_entry(static_cast<u32>(vr.payload));
    }
    void skip_old_tail(u32 tid) {
        if (tid == kNullId) return;
        const auto& tr = a_.tails[tid];
        if (tr.kind == TailKind::Typed) skip_old_tail(tr.b);
        else if (tr.kind == TailKind::Bind || tr.kind == TailKind::In || tr.kind == TailKind::Bare) skip_old_value(tr.a);
        else if (tr.kind == TailKind::Out) skip_old_container(tr.c);
        else if (tr.kind == TailKind::Body) skip_old_container(tr.a);
    }
    void skip_old_entry(u32 eid) {
        if (eid == kNullId) return;
        const auto& e = a_.entries[eid];
        skip_old_container(e.params);
        skip_old_mounts(e.mounts_off, e.mounts_cnt);
        skip_old_tail(e.tail);
    }

    bool diff_mounts(u32 aoff, u32 acnt, u32 boff, u32 bcnt) {
        if (acnt != bcnt) return false;
        for (u32 i = 0; i < acnt; ++i) {
            if (!diff_mount(a_.chld[aoff + i], b_.chld[boff + i])) return false;
        }
        return true;
    }

    bool diff_mount(u32 ma, u32 mb) {
        if (ma == kNullId || mb == kNullId) return ma == mb;
        const auto& ra = a_.mounts[ma];
        const auto& rb = b_.mounts[mb];
        if (ra.is_ref != rb.is_ref || ra.payload_kind != rb.payload_kind ||
            hash_ref(a_, ra.path) != hash_ref(b_, rb.path)) {
            return false;
        }
        switch (ra.payload_kind) {
            case MountPayloadKind::None: return true;
            case MountPayloadKind::Value: return diff_value(ra.payload, rb.payload);
            case MountPayloadKind::Container: return diff_container(ra.payload, rb.payload);
            case MountPayloadKind::Mount: return diff_mount(ra.payload, rb.payload);
        }
        return false;
    }

    bool diff_value(u32 va, u32 vb) {
        if (va == kNullId || vb == kNullId) return va == vb;
        const auto& ra = a_.values[va];
        const auto& rb = b_.values[vb];
        const bool la = is_leaf_value_kind(ra.kind);
        const bool lb = is_leaf_value_kind(rb.kind);
        if (la != lb) return false;
        if (la) {
            u32 sid = cur_slot_++;
            if (!leaf_values_equal(a_, va, b_, vb)) {
                if (ra.kind == ValueKind::DataRef || rb.kind == ValueKind::DataRef) return false;
                out_.changes.push_back(extract_leaf_entry(b_, sid, vb));
            }
            return true;
        }
        if (ra.kind != rb.kind) return false;
        if (ra.kind == ValueKind::Container) {
            return diff_container(static_cast<u32>(ra.payload), static_cast<u32>(rb.payload));
        }
        if (ra.kind == ValueKind::Mount) {
            return diff_mount(static_cast<u32>(ra.payload), static_cast<u32>(rb.payload));
        }
        if (ra.kind == ValueKind::Entry) {
            return diff_entry(static_cast<u32>(ra.payload), static_cast<u32>(rb.payload));
        }
        return false;
    }

    bool diff_tail(u32 ta, u32 tb) {
        if (ta == kNullId || tb == kNullId) return ta == tb;
        const auto& ra = a_.tails[ta];
        const auto& rb = b_.tails[tb];
        if (ra.kind != rb.kind) return false;
        switch (ra.kind) {
            case TailKind::Typed:
                if (hash_type(a_, ra.a) != hash_type(b_, rb.a)) return false;
                return diff_tail(ra.b, rb.b);
            case TailKind::Bind:
            case TailKind::In:
            case TailKind::Bare:
                return diff_value(ra.a, rb.a);
            case TailKind::Out:
                if (ra.b != rb.b) return false;
                for (u32 i = 0; i < ra.b; ++i) {
                    if (hash_ref(a_, a_.chld[ra.a + i]) != hash_ref(b_, b_.chld[rb.a + i])) return false;
                }
                return diff_container(ra.c, rb.c);
            case TailKind::InOut:
                return hash_ref(a_, ra.a) == hash_ref(b_, rb.a);
            case TailKind::Body:
                return diff_container(ra.a, rb.a);
        }
        return false;
    }

    bool diff_entry(u32 ea, u32 eb) {
        if (ea == kNullId || eb == kNullId) return ea == eb;
        const auto& ra = a_.entries[ea];
        const auto& rb = b_.entries[eb];
        if (hash_ref(a_, ra.head) != hash_ref(b_, rb.head)) return false;
        if (ra.typeargs_cnt != rb.typeargs_cnt) return false;
        for (u32 i = 0; i < ra.typeargs_cnt; ++i) {
            if (hash_type(a_, a_.chld[ra.typeargs_off + i]) !=
                hash_type(b_, b_.chld[rb.typeargs_off + i])) {
                return false;
            }
        }
        if (!diff_container(ra.params, rb.params)) return false;
        if (!diff_mounts(ra.mounts_off, ra.mounts_cnt, rb.mounts_off, rb.mounts_cnt)) return false;
        return diff_tail(ra.tail, rb.tail);
    }

    bool diff_container(u32 ca, u32 cb) {
        if (ca == kNullId || cb == kNullId) return ca == cb;
        const auto& ra = a_.containers[ca];
        const auto& rb = b_.containers[cb];
        if (ra.kind != rb.kind || ra.role != rb.role) return false;

        const u32 cid = cur_container_++;
        const u32 saved_slot = cur_slot_;
        const u32 saved_cont = cur_container_;
        const size_t saved_changes = out_.changes.size();
        const size_t saved_cops = out_.container_ops.size();

        auto emit_replace = [&]() {
            out_.changes.resize(saved_changes);
            out_.container_ops.resize(saved_cops);
            cur_slot_ = saved_slot;
            cur_container_ = saved_cont;
            for (u32 i = 0; i < ra.entries_cnt; ++i) {
                skip_old_entry(a_.chld[ra.entries_off + i]);
            }
            ContainerDeltaOp op;
            op.container_id = cid;
            op.kind = ContainerDeltaKind::ReplaceEntries;
            for (u32 i = 0; i < rb.entries_cnt; ++i) {
                u32 cloned = op.replacement_entries.clone_entry_from(b_, b_.chld[rb.entries_off + i]);
                op.replacement_entries.root_entries.push_back(cloned);
            }
            out_.container_ops.push_back(std::move(op));
        };

        const u32 common = std::min(ra.entries_cnt, rb.entries_cnt);
        bool prefix_ok = true;
        for (u32 i = 0; i < common; ++i) {
            if (!diff_entry(a_.chld[ra.entries_off + i], b_.chld[rb.entries_off + i])) {
                prefix_ok = false;
                break;
            }
        }
        if (!prefix_ok) {
            emit_replace();
            return true;
        }
        if (ra.entries_cnt == rb.entries_cnt) {
            return true;
        }
        if (ra.entries_cnt > rb.entries_cnt) {
            // Shrink: skip old tail ordinals + emit 2-varint Truncate!
            for (u32 i = common; i < ra.entries_cnt; ++i) {
                skip_old_entry(a_.chld[ra.entries_off + i]);
            }
            ContainerDeltaOp op;
            op.container_id = cid;
            op.kind = ContainerDeltaKind::Truncate;
            op.new_count = rb.entries_cnt;
            out_.container_ops.push_back(std::move(op));
            return true;
        }
        // Grow: check if appended items are all bare leaves (zero-arena AppendBareLeaves!)
        ContainerDeltaOp app;
        app.container_id = cid;
        app.kind = ContainerDeltaKind::AppendBareLeaves;
        bool all_bare = true;
        for (u32 i = common; i < rb.entries_cnt; ++i) {
            u32 vid = kNullId;
            if (!is_bare_leaf_entry(b_, b_.chld[rb.entries_off + i], vid)) {
                all_bare = false;
                break;
            }
            app.bare_items.push_back(extract_leaf_entry(b_, 0, vid));
        }
        if (all_bare) {
            out_.container_ops.push_back(std::move(app));
            return true;
        }
        emit_replace();
        return true;
    }

    const Model& a_;
    const Model& b_;
    ValueDelta& out_;
    u32 cur_slot_ = 0;
    u32 cur_container_ = 0;
};

ValueDeltaEntry extract_leaf_entry(const Model& m, u32 slot_id, u32 vid) {
    ValueDeltaEntry out;
    out.slot_id = slot_id;
    const auto& vr = m.values[vid];
    out.kind = vr.kind;
    switch (vr.kind) {
        case ValueKind::Int:
            out.int_val = static_cast<i64>(vr.payload);
            break;
        case ValueKind::Float:
            out.float_val = std::bit_cast<double>(vr.payload);
            break;
        case ValueKind::String:
            out.str_val = std::string(m.str(static_cast<u32>(vr.payload)));
            break;
        case ValueKind::DataRef:
            throw std::runtime_error("value delta requires a structural replacement for a data reference");
        case ValueKind::Ref:
        case ValueKind::Eval: {
            u32 rid = static_cast<u32>(vr.payload);
            if (rid != kNullId && rid < m.refs.size()) {
                const auto& rr = m.refs[rid];
                out.ref_scope = rr.scope;
                out.ref_up_levels = rr.up_levels;
                out.ref_parts.reserve(rr.parts_cnt);
                for (u32 i = 0; i < rr.parts_cnt; ++i) {
                    const auto& pr = m.parts[m.chld[rr.parts_off + i]];
                    out.ref_parts.push_back(ValueDeltaEntry::RefPartData{
                        pr.sep, pr.quoted, pr.ordinal, std::string(m.str(pr.name))});
                }
            }
            break;
        }
        default:
            break;
    }
    return out;
}

void write_leaf_entry(Model& m, u32 vid, const ValueDeltaEntry& entry) {
    auto& vr = m.values[vid];
    vr.kind = entry.kind;
    switch (entry.kind) {
        case ValueKind::Null:
        case ValueKind::NaN:
        case ValueKind::Inf:
        case ValueKind::NegInf:
            vr.payload = 0;
            break;
        case ValueKind::Int:
            vr.payload = static_cast<u64>(entry.int_val);
            break;
        case ValueKind::Float:
            vr.payload = std::bit_cast<u64>(entry.float_val);
            break;
        case ValueKind::String:
            vr.payload = m.intern_string(entry.str_val);
            break;
        case ValueKind::Ref:
        case ValueKind::Eval: {
            std::vector<u32> pids;
            pids.reserve(entry.ref_parts.size());
            for (const auto& pd : entry.ref_parts) {
                if (pd.ordinal != kNoOrdinal && (pd.quoted || !pd.text.empty()))
                    throw std::runtime_error("apply_value_delta: invalid list position");
                PartRec pr;
                pr.sep = pd.sep;
                pr.quoted = pd.quoted;
                pr.ordinal = pd.ordinal;
                pr.name = pd.text.empty() ? 0 : m.intern_string(pd.text);
                pids.push_back(m.add_part(pr));
            }
            auto [poff, pcnt] = m.push_chld(pids);
            RefRec rr;
            rr.scope = entry.ref_scope;
            rr.parts_off = poff;
            rr.parts_cnt = pcnt;
            rr.up_levels = entry.ref_up_levels;
            vr.payload = m.add_ref(rr);
            break;
        }
        default:
            throw std::runtime_error("apply_value_delta: non-leaf ValueKind in ValueDeltaEntry");
    }
}

}  // namespace

u64 hash_structure(const Model& m) {
    return StructWalker(m, nullptr).run();
}

std::optional<ValueDelta> try_diff_values(const Model& old_m, const Model& new_m) {
    std::vector<u32> old_slots, new_slots;
    old_slots.reserve(old_m.values.size());
    new_slots.reserve(new_m.values.size());
    u64 old_sh = StructWalker(old_m, &old_slots).run();
    u64 new_sh = StructWalker(new_m, &new_slots).run();
    if (old_sh != new_sh || old_slots.size() != new_slots.size()) {
        return std::nullopt;
    }

    ValueDelta delta;
    delta.struct_hash = old_sh;
    delta.base_hash = hash_model(old_m);
    delta.target_hash = hash_model(new_m);
    if (delta.base_hash == delta.target_hash) {
        return delta;  // fast path: zero changes
    }
    for (size_t i = 0; i < old_slots.size(); ++i) {
        if (!leaf_values_equal(old_m, old_slots[i], new_m, new_slots[i])) {
            if (old_m.values[old_slots[i]].kind == ValueKind::DataRef ||
                new_m.values[new_slots[i]].kind == ValueKind::DataRef) return std::nullopt;
            delta.changes.push_back(extract_leaf_entry(new_m, static_cast<u32>(i), new_slots[i]));
        }
    }
    return delta;
}

std::optional<ValueDelta> try_diff_compact(const Model& old_m, const Model& new_m) {
    if (auto pure = try_diff_values(old_m, new_m)) return pure;

    ValueDelta delta;
    delta.struct_hash = hash_structure(old_m);
    delta.base_hash = hash_model(old_m);
    delta.target_hash = hash_model(new_m);

    CompactDiffer differ(old_m, new_m, delta);
    if (!differ.run()) return std::nullopt;
    return delta;
}

Model apply_value_delta(const Model& base, const ValueDelta& delta) {
    std::vector<u32> slots;
    std::vector<u32> containers;
    slots.reserve(base.values.size());
    containers.reserve(base.containers.size());
    u64 base_sh = StructWalker(base, &slots, &containers).run();
    if (base_sh != delta.struct_hash) {
        throw std::runtime_error("apply_value_delta: structure hash mismatch");
    }
    if (delta.base_hash != 0 && hash_model(base) != delta.base_hash) {
        throw std::runtime_error("apply_value_delta: base_hash mismatch");
    }

    Model out = base;
    for (const auto& ch : delta.changes) {
        if (ch.slot_id >= slots.size()) {
            throw std::runtime_error("apply_value_delta: slot_id out of range");
        }
        write_leaf_entry(out, slots[ch.slot_id], ch);
    }

    for (const auto& cop : delta.container_ops) {
        if (cop.container_id >= containers.size()) {
            throw std::runtime_error("apply_value_delta: container_id out of range");
        }
        u32 cid = containers[cop.container_id];
        if (cop.kind == ContainerDeltaKind::Truncate) {
            if (cop.new_count > out.containers[cid].entries_cnt) {
                throw std::runtime_error("apply_value_delta: truncate count exceeds container size");
            }
            out.containers[cid].entries_cnt = cop.new_count;
        } else if (cop.kind == ContainerDeltaKind::AppendBareLeaves) {
            std::vector<u32> eids;
            const auto& c = out.containers[cid];
            if (c.kind == ContainerKind::Brace)
                throw std::runtime_error("apply_value_delta: cannot append bare values to an object");
            eids.reserve(c.entries_cnt + cop.bare_items.size());
            for (u32 i = 0; i < c.entries_cnt; ++i) {
                eids.push_back(out.chld[c.entries_off + i]);
            }
            for (const auto& item : cop.bare_items) {
                eids.push_back(make_bare_leaf_entry(out, item));
            }
            auto [noff, ncnt] = out.push_chld(eids);
            out.containers[cid].entries_off = noff;
            out.containers[cid].entries_cnt = ncnt;
        } else if (cop.kind == ContainerDeltaKind::ReplaceEntries) {
            validate_arena(cop.replacement_entries, out.containers[cid].kind != ContainerKind::Brace);
            std::vector<u32> eids;
            eids.reserve(cop.replacement_entries.root_entries.size());
            for (u32 reid : cop.replacement_entries.root_entries) {
                eids.push_back(out.clone_entry_from(cop.replacement_entries, reid));
            }
            auto [noff, ncnt] = out.push_chld(eids);
            out.containers[cid].entries_off = noff;
            out.containers[cid].entries_cnt = ncnt;
        }
    }

    if (delta.target_hash != 0 && hash_model(out) != delta.target_hash) {
        throw std::runtime_error("apply_value_delta: target_hash mismatch after apply");
    }
    return out;
}

ValueDelta invert_value_delta(const Model& base, const ValueDelta& delta) {
    std::vector<u32> slots;
    slots.reserve(base.values.size());
    u64 base_sh = StructWalker(base, &slots).run();
    if (base_sh != delta.struct_hash) {
        throw std::runtime_error("invert_value_delta: structure hash mismatch");
    }
    if (delta.base_hash != 0 && hash_model(base) != delta.base_hash) {
        throw std::runtime_error("invert_value_delta: base_hash mismatch");
    }

    ValueDelta inv;
    inv.struct_hash = delta.struct_hash;
    inv.base_hash = delta.target_hash;
    inv.target_hash = delta.base_hash;
    inv.changes.reserve(delta.changes.size());
    for (const auto& ch : delta.changes) {
        if (ch.slot_id >= slots.size()) {
            throw std::runtime_error("invert_value_delta: slot_id out of range");
        }
        inv.changes.push_back(extract_leaf_entry(base, ch.slot_id, slots[ch.slot_id]));
    }
    return inv;
}

}  // namespace vsl
