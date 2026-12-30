#include "vslb_read.hpp"
#include "vsl/model/validate.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <string>
#include <string_view>
#include <stdexcept>
#include <unordered_map>
#include <vector>

namespace vsl::wire {

using namespace vslb_detail;

namespace {

void write_u16(std::vector<u8>& out, size_t off, u16 v) {
    std::memcpy(out.data() + off, &v, 2);
}
void write_u32(std::vector<u8>& out, size_t off, u32 v) {
    std::memcpy(out.data() + off, &v, 4);
}
void write_u64(std::vector<u8>& out, size_t off, u64 v) {
    std::memcpy(out.data() + off, &v, 8);
}

void push_u32(std::vector<u8>& out, u32 v) {
    size_t off = out.size();
    out.resize(off + 4);
    std::memcpy(out.data() + off, &v, 4);
}
void push_u64(std::vector<u8>& out, u64 v) {
    size_t off = out.size();
    out.resize(off + 8);
    std::memcpy(out.data() + off, &v, 8);
}

// Canonicalize a Model into pre-order allocation + sorted string table so
// encoding is 100% deterministic even after in-place patches.
class CanonicalEncoder {
public:
    CanonicalEncoder(const Model& src, const EncodeOptions& options, const HashTable& hashes)
        : build_index_(options.include_index), lowered_(options.lowered_root_paths), src_(src),
          hashes_(hashes), emit_hashes_(options.include_hashes), emit_spans_(options.include_spans) {}

    void run() {
        if (build_index_) entry_remap_.resize(src_.entries.size());
        string_remap_.resize(std::max<size_t>(1, src_.strings.size()));
        sid(0);
        // Index 0 sentinels
        spans_.emplace_back();
        for (size_t i = 1; emit_spans_ && i < src_.spans.size(); ++i) {
            const auto& sp = src_.spans[i];
            spans_.push_back({sp.file, sp.offset, sp.length, sp.line});
        }
        refs_.emplace_back();
        parts_.emplace_back();
        types_.emplace_back();
        values_.emplace_back();
        tails_.emplace_back();
        mounts_.emplace_back();
        containers_.emplace_back();
        container_hashes_.push_back(0);
        entries_.emplace_back();
        entry_hashes_.push_back(0);
        entry_span_ids_.push_back(0);
        container_span_ids_.push_back(0);
        tail_span_ids_.push_back(0);
        type_span_ids_.push_back(0);
        value_span_ids_.push_back(0);
        ref_span_ids_.push_back(0);
        mount_span_ids_.push_back(0);

        u32 pkg = add_ref(src_.package_ref);
        std::vector<u32> pm;
        for (u32 i = 0; i < src_.package_mounts_cnt; ++i) {
            pm.push_back(add_mount(src_.chld[src_.package_mounts_off + i]));
        }
        auto [pm_off, pm_cnt] = seq(pm);

        std::vector<u32> u_triples;
        u_triples.reserve(src_.usings.size() * 3);
        for (const auto& u : src_.usings) {
            std::vector<u32> um;
            for (u32 j = 0; j < u.mounts_cnt; ++j) {
                um.push_back(add_mount(src_.chld[u.mounts_off + j]));
            }
            auto [um_off, um_cnt] = seq(um);
            u_triples.push_back(add_ref(u.ref));
            u_triples.push_back(um_off);
            u_triples.push_back(um_cnt);
        }
        auto [u_off, _] = seq(u_triples);
        u32 u_cnt = static_cast<u32>(src_.usings.size());

        std::vector<u32> eids;
        eids.reserve(src_.root_entries.size());
        for (u32 eid : src_.root_entries) {
            eids.push_back(add_entry(eid));
        }
        auto [e_off, e_cnt] = seq(eids);
        metadata_decls_.reserve(src_.metadata_decls.size());
        for (u32 eid : src_.metadata_decls) metadata_decls_.push_back(add_entry(eid));

        root_ = {pkg, u_off, u_cnt, e_off, e_cnt, pm_off, pm_cnt, 0};

        if (build_index_) collect_index_paths();
        finalize_strings();
    }

    std::vector<std::string_view> sorted_strings_;
    std::vector<std::array<u32, 4>> spans_;
    std::vector<std::array<u32, 4>> refs_;
    std::vector<std::array<u32, 4>> parts_;
    std::vector<std::array<u32, 8>> types_;
    std::vector<std::array<u32, 4>> values_;
    std::vector<std::array<u32, 8>> tails_;
    std::vector<std::array<u32, 4>> mounts_;
    std::vector<std::array<u32, 4>> containers_;
    std::vector<u64> container_hashes_;
    std::vector<std::array<u32, 8>> entries_;
    std::vector<u64> entry_hashes_;
    std::vector<u32> chld_;
    std::vector<u32> metadata_decls_;
    std::vector<u32> entry_span_ids_;
    std::vector<u32> container_span_ids_;
    std::vector<u32> tail_span_ids_;
    std::vector<u32> type_span_ids_;
    std::vector<u32> value_span_ids_;
    std::vector<u32> ref_span_ids_;
    std::vector<u32> mount_span_ids_;
    std::vector<u32> entry_remap_;
    struct IndexCandidate { std::string path; u32 entry = 0; };
    std::vector<IndexCandidate> index_candidates_;
    std::vector<std::pair<u32, u32>> index_pairs_;
    bool build_index_ = false;
    bool lowered_ = false;
    std::array<u32, 8> root_{};

private:
    // Index paths are opt-in: only add address strings to STRT when INDX is
    // requested, so ordinary wire/full profiles keep byte-identical output.
    void collect_index_paths() {
        std::string base;
        if (src_.package_ref != kNullId) base = src_.format_ref(src_.package_ref);
        for (u32 eid : src_.root_entries) walk_entry_index(eid, base, ContainerKind::Brace, 0, lowered_);
    }

    void walk_entry_index(u32 eid, const std::string& parent, ContainerKind kind, u32 index,
                          bool lowered_root = false, u32 depth = 0) {
        if (depth >= 256 || !eid || eid >= src_.entries.size()) return;
        const auto& e = src_.entries[eid];
        auto self = parent + "/" + src_.address_segment(eid, kind, index);
        if (lowered_root && e.head && src_.refs[e.head].parts_cnt == 1) {
            const auto& part = src_.parts[src_.chld[src_.refs[e.head].parts_off]];
            auto name = src_.str(part.name);
            if (part.quoted && name.starts_with('/')) self.assign(name);
        }
        index_candidates_.push_back({self, entry_remap_[eid]});
        const u32 cid = src_.body_container_of(e);
        if (!cid) return;
        const auto& c = src_.containers[cid];
        for (u32 i = 0; i < c.entries_cnt; ++i)
            walk_entry_index(src_.chld[c.entries_off + i], self, c.kind, i, false, depth + 1);
    }

    void finalize_strings() {
        struct Key { std::string_view text; u32 old_sid; u32 entry; };
        std::vector<Key> keys;
        keys.reserve(string_ids_.size() + index_candidates_.size());
        for (u32 id : string_ids_) keys.push_back({src_.str(id), id, 0});
        for (const auto& c : index_candidates_) keys.push_back({c.path, 0, c.entry});
        std::sort(keys.begin(), keys.end(), [](const Key& a, const Key& b) { return a.text < b.text; });
        sorted_strings_.reserve(keys.size());
        index_pairs_.reserve(index_candidates_.size());
        for (const auto& key : keys) {
            if (sorted_strings_.empty() || sorted_strings_.back() != key.text) sorted_strings_.push_back(key.text);
            const auto id = static_cast<u32>(sorted_strings_.size() - 1);
            if (key.entry) {
                if (!index_pairs_.empty() && index_pairs_.back().first == id)
                    throw std::invalid_argument("duplicate index path: " + std::string(key.text));
                index_pairs_.emplace_back(id, key.entry);
            } else {
                string_remap_[key.old_sid] = id;
            }
        }
        for (auto& part : parts_) part[1] = string_remap_[part[1]];
        for (auto& val : values_) {
            if (val[0] == static_cast<u32>(ValueKind::String)) val[1] = string_remap_[val[1]];
            if (val[0] == static_cast<u32>(ValueKind::DataRef)) {
                for (u32 i : {0u, 2u, 3u}) {
                    auto& id = chld_[val[1] + i];
                    id = string_remap_[id];
                }
            }
        }
        for (const auto& type : types_) {
            if (type[0] != static_cast<u32>(TypeKind::Columns)) continue;
            for (u32 i = 0; i < type[3]; ++i) {
                auto& name = chld_[type[2] + i];
                name = string_remap_[name];
            }
        }
    }

    std::pair<u32, u32> seq(const std::vector<u32>& ids) {
        if (ids.empty()) return {0u, 0u};
        u32 off = static_cast<u32>(chld_.size());
        chld_.insert(chld_.end(), ids.begin(), ids.end());
        return {off, static_cast<u32>(ids.size())};
    }

    u32 sid(u32 old_sid) {
        if (!string_remap_.at(old_sid)) {
            string_remap_[old_sid] = 1;
            string_ids_.push_back(old_sid);
        }
        return old_sid;
    }

    u32 add_ref(u32 old_id) {
        if (old_id == kNullId) return kNullId;
        u32 rid = static_cast<u32>(refs_.size());
        refs_.emplace_back();
        if (emit_spans_) ref_span_ids_.push_back(src_.refs[old_id].span);
        const auto& r = src_.refs[old_id];
        std::vector<u32> pids;
        pids.reserve(r.parts_cnt);
        for (u32 i = 0; i < r.parts_cnt; ++i) {
            const auto& p = src_.parts[src_.chld[r.parts_off + i]];
            u32 pid = static_cast<u32>(parts_.size());
            u32 sepq = static_cast<u32>(p.sep) | ((p.quoted ? 1u : 0u) << 8);
            parts_.push_back({sepq, sid(p.name), p.ordinal, 0});
            pids.push_back(pid);
        }
        auto [off, cnt] = seq(pids);
        refs_[rid] = {static_cast<u32>(r.scope), off, cnt, r.up_levels};
        return rid;
    }

    u32 add_type(u32 old_id) {
        if (old_id == kNullId) return kNullId;
        u32 tid = static_cast<u32>(types_.size());
        types_.emplace_back();
        if (emit_spans_) type_span_ids_.push_back(src_.types[old_id].span);
        const auto& t = src_.types[old_id];
        std::array<u32, 8> rec{};
        rec[0] = static_cast<u32>(t.kind);
        switch (t.kind) {
            case TypeKind::Named:
                rec[1] = add_ref(t.a);
                break;
            case TypeKind::Seq:
                rec[1] = add_type(t.a);
                rec[2] = t.b;
                break;
            case TypeKind::Apply: {
                rec[1] = add_type(t.a);
                std::vector<u32> args;
                for (u32 i = 0; i < t.c; ++i) args.push_back(add_type(src_.chld[t.b + i]));
                auto [off, cnt] = seq(args);
                rec[2] = off;
                rec[3] = cnt;
                break;
            }
            case TypeKind::Columns: {
                rec[1] = add_type(t.a);
                std::vector<u32> names;
                for (u32 i = 0; i < t.c; ++i) names.push_back(sid(src_.chld[t.b + i]));
                auto [off, cnt] = seq(names);
                rec[2] = off;
                rec[3] = cnt;
                break;
            }
            case TypeKind::Function: {
                std::vector<u32> params;
                for (u32 i = 0; i < t.b; ++i) params.push_back(add_type(src_.chld[t.a + i]));
                auto [off, cnt] = seq(params);
                rec[1] = off;
                rec[2] = cnt;
                rec[3] = add_type(t.c);
                break;
            }
        }
        types_[tid] = rec;
        return tid;
    }

    u32 add_value(u32 old_id) {
        if (old_id == kNullId) return kNullId;
        u32 vid = static_cast<u32>(values_.size());
        values_.emplace_back();
        if (emit_spans_) value_span_ids_.push_back(src_.values[old_id].span);
        const auto& v = src_.values[old_id];
        std::array<u32, 4> rec{};
        rec[0] = static_cast<u32>(v.kind);
        switch (v.kind) {
            case ValueKind::Null:
            case ValueKind::NaN:
            case ValueKind::Inf:
            case ValueKind::NegInf:
                break;
            case ValueKind::Int:
                rec[1] = static_cast<u32>(v.payload & 0xFFFFFFFFull);
                rec[2] = static_cast<u32>((v.payload >> 32) & 0xFFFFFFFFull);
                break;
            case ValueKind::Float: {
                double d = std::bit_cast<double>(v.payload);
                if (d == 0.0) d = 0.0;
                u64 bits = std::bit_cast<u64>(d);
                rec[1] = static_cast<u32>(bits & 0xFFFFFFFFull);
                rec[2] = static_cast<u32>((bits >> 32) & 0xFFFFFFFFull);
                break;
            }
            case ValueKind::String:
                rec[1] = sid(static_cast<u32>(v.payload));
                break;
            case ValueKind::DataRef: {
                if (!v.payload || v.payload >= src_.data_refs.size()) throw std::invalid_argument("VSLB: invalid DataRef id");
                const auto& d = src_.data_refs[v.payload];
                const u32 params = add_container(d.params);
                rec[1] = static_cast<u32>(chld_.size());
                rec[2] = 4;
                chld_.insert(chld_.end(), {sid(d.locator), params, sid(d.digest_algo), sid(d.digest_hex)});
                break;
            }
            case ValueKind::Ref:
            case ValueKind::Eval:
                rec[1] = add_ref(static_cast<u32>(v.payload));
                break;
            case ValueKind::Container:
                rec[1] = add_container(static_cast<u32>(v.payload));
                break;
            case ValueKind::Mount:
                rec[1] = add_mount(static_cast<u32>(v.payload));
                break;
            case ValueKind::Entry:
                rec[1] = add_entry(static_cast<u32>(v.payload));
                break;
        }
        values_[vid] = rec;
        return vid;
    }

    u32 add_tail(u32 old_id) {
        if (old_id == kNullId) return kNullId;
        u32 tid = static_cast<u32>(tails_.size());
        tails_.emplace_back();
        if (emit_spans_) tail_span_ids_.push_back(src_.tails[old_id].span);
        const auto& t = src_.tails[old_id];
        std::array<u32, 8> rec{};
        rec[0] = static_cast<u32>(t.kind);
        switch (t.kind) {
            case TailKind::Typed:
                rec[1] = add_type(t.a);
                rec[2] = add_tail(t.b);
                break;
            case TailKind::Bind:
            case TailKind::In:
            case TailKind::Bare:
                rec[1] = add_value(t.a);
                break;
            case TailKind::Out: {
                std::vector<u32> tgts;
                for (u32 i = 0; i < t.b; ++i) tgts.push_back(add_ref(src_.chld[t.a + i]));
                auto [off, cnt] = seq(tgts);
                rec[1] = off;
                rec[2] = cnt;
                rec[3] = add_container(t.c);
                break;
            }
            case TailKind::InOut:
                rec[1] = add_ref(t.a);
                break;
            case TailKind::Body:
                rec[1] = add_container(t.a);
                break;
        }
        tails_[tid] = rec;
        return tid;
    }

    u32 add_mount(u32 old_id) {
        if (old_id == kNullId) return kNullId;
        u32 mid = static_cast<u32>(mounts_.size());
        mounts_.emplace_back();
        if (emit_spans_) mount_span_ids_.push_back(src_.mounts[old_id].span);
        const auto& m = src_.mounts[old_id];
        u32 pid = 0;
        switch (m.payload_kind) {
            case MountPayloadKind::None: break;
            case MountPayloadKind::Value: pid = add_value(m.payload); break;
            case MountPayloadKind::Container: pid = add_container(m.payload); break;
            case MountPayloadKind::Mount: pid = add_mount(m.payload); break;
        }
        u32 flags = (m.is_ref ? 1u : 0u) | (static_cast<u32>(m.payload_kind) << 1);
        mounts_[mid] = {add_ref(m.path), flags, pid, 0};
        return mid;
    }

    u32 add_container(u32 old_id) {
        if (old_id == kNullId) return kNullId;
        u32 cid = static_cast<u32>(containers_.size());
        containers_.emplace_back();
        if (emit_hashes_) container_hashes_.push_back(hashes_.container_hashes[old_id]);
        if (emit_spans_) container_span_ids_.push_back(src_.containers[old_id].span);
        const auto& c = src_.containers[old_id];
        std::vector<u32> eids;
        eids.reserve(c.entries_cnt);
        for (u32 i = 0; i < c.entries_cnt; ++i) eids.push_back(add_entry(src_.chld[c.entries_off + i]));
        auto [off, cnt] = seq(eids);
        u32 kr = static_cast<u32>(c.kind) | (static_cast<u32>(c.role) << 8);
        containers_[cid] = {kr, off, cnt, 0};
        return cid;
    }

    u32 add_entry(u32 old_id) {
        if (old_id == kNullId) return kNullId;
        u32 eid = static_cast<u32>(entries_.size());
        entries_.emplace_back();
        if (emit_hashes_) entry_hashes_.push_back(hashes_.entry_hashes[old_id]);
        if (emit_spans_) entry_span_ids_.push_back(src_.entries[old_id].span);
        if (build_index_) entry_remap_[old_id] = eid;
        const auto& e = src_.entries[old_id];
        u32 head = add_ref(e.head);
        std::vector<u32> targs;
        for (u32 i = 0; i < e.typeargs_cnt; ++i) targs.push_back(add_type(src_.chld[e.typeargs_off + i]));
        auto [toff, tcnt] = seq(targs);
        u32 params = add_container(e.params);
        u32 tail = add_tail(e.tail);
        std::vector<u32> mids;
        for (u32 i = 0; i < e.mounts_cnt; ++i) mids.push_back(add_mount(src_.chld[e.mounts_off + i]));
        auto [moff, mcnt] = seq(mids);
        entries_[eid] = {head, toff, tcnt, params, tail, moff, mcnt, 0};
        return eid;
    }

    const Model& src_;
    const HashTable& hashes_;
    bool emit_hashes_, emit_spans_;
    std::vector<u32> string_remap_, string_ids_;
};

template <size_t W>
std::vector<u8> pack_records(const std::vector<std::array<u32, W>>& recs) {
    std::vector<u8> out;
    u32 cnt = static_cast<u32>(recs.size() - 1);
    out.reserve(4 + cnt * W * 4);
    push_u32(out, cnt);
    for (size_t i = 1; i < recs.size(); ++i) {
        for (u32 v : recs[i]) push_u32(out, v);
    }
    return out;
}

std::vector<u8> pack_strt(const std::vector<std::string_view>& strings) {
    std::vector<u32> offsets;
    offsets.reserve(strings.size());
    std::string blob;
    for (const auto& s : strings) {
        offsets.push_back(static_cast<u32>(blob.size()));
        blob += s;
    }
    std::vector<u8> out;
    out.reserve(8 + offsets.size() * 4 + blob.size());
    push_u32(out, static_cast<u32>(strings.size()));
    push_u32(out, static_cast<u32>(blob.size()));
    for (u32 o : offsets) push_u32(out, o);
    out.insert(out.end(), blob.begin(), blob.end());
    return out;
}

std::vector<u8> pack_chld(const std::vector<u32>& chld) {
    std::vector<u8> out;
    out.reserve(4 + chld.size() * 4);
    push_u32(out, static_cast<u32>(chld.size()));
    for (u32 x : chld) push_u32(out, x);
    return out;
}

std::vector<u8> pack_spans(const std::vector<std::array<u32, 4>>& spans,
                           const std::vector<u32>& entries,
                           const std::vector<u32>& containers,
                           const std::vector<u32>& tails,
                           const std::vector<u32>& types,
                           const std::vector<u32>& values,
                           const std::vector<u32>& refs,
                           const std::vector<u32>& mounts) {
    std::vector<u8> out;
    out.insert(out.end(), {'S', 'P', 'N', '1'});
    push_u32(out, static_cast<u32>(spans.size()));
    push_u32(out, static_cast<u32>(entries.size() - 1));
    push_u32(out, static_cast<u32>(containers.size() - 1));
    push_u32(out, static_cast<u32>(tails.size() - 1));
    push_u32(out, static_cast<u32>(types.size() - 1));
    push_u32(out, static_cast<u32>(values.size() - 1));
    push_u32(out, static_cast<u32>(refs.size() - 1));
    push_u32(out, static_cast<u32>(mounts.size() - 1));
    push_u32(out, 0);  // reserved
    for (const auto& sp : spans) {
        for (u32 v : sp) push_u32(out, v);
    }
    auto append_ids = [&](const std::vector<u32>& ids) {
        for (size_t i = 1; i < ids.size(); ++i) push_u32(out, ids[i]);
    };
    append_ids(entries);
    append_ids(containers);
    append_ids(tails);
    append_ids(types);
    append_ids(values);
    append_ids(refs);
    append_ids(mounts);
    return out;
}

std::vector<u8> pack_index(const std::vector<std::pair<u32, u32>>& pairs,
                           IndexKind kind,
                           const std::vector<std::string_view>& strings) {
    std::vector<u8> out;
    if (kind == IndexKind::Sorted) {
        out.insert(out.end(), {'I', 'D', 'X', '1'});
        push_u32(out, static_cast<u32>(pairs.size()));
        push_u32(out, 0);
        for (const auto& [sid, eid] : pairs) {
            push_u32(out, sid);
            push_u32(out, eid);
        }
        return out;
    }

    // IDX2: open-addressed hash. Capacity is a power of two with load <= 0.7.
    size_t cap = 8;
    while (cap * 7 < pairs.size() * 10) cap <<= 1;
    struct Slot { u32 hash; u32 sid; u32 eid; };
    std::vector<Slot> slots(cap, Slot{0, 0, 0});
    for (const auto& [sid, eid] : pairs) {
        const auto path = strings.at(sid);
        u32 h = hash_address(path);
        size_t i = h & (cap - 1);
        while (slots[i].eid != 0) i = (i + 1) & (cap - 1);
        slots[i] = Slot{h, sid, eid};
    }
    out.insert(out.end(), {'I', 'D', 'X', '2'});
    push_u32(out, static_cast<u32>(cap));
    push_u32(out, static_cast<u32>(pairs.size()));
    push_u32(out, 0);
    for (const auto& sl : slots) {
        push_u32(out, sl.hash);
        push_u32(out, sl.sid);
        push_u32(out, sl.eid);
    }
    return out;
}

std::vector<u8> pack_hash(const std::vector<u64>& eh, const std::vector<u64>& ch) {
    u32 ec = static_cast<u32>(eh.size() - 1);
    u32 cc = static_cast<u32>(ch.size() - 1);
    std::vector<u8> out;
    out.reserve(16 + (ec + cc) * 8);
    out.insert(out.end(), {'H', 'S', 'H', '1'});
    push_u32(out, ec);
    push_u32(out, cc);
    push_u32(out, 0);
    for (size_t i = 1; i < eh.size(); ++i) push_u64(out, eh[i]);
    for (size_t i = 1; i < ch.size(); ++i) push_u64(out, ch[i]);
    return out;
}

}  // namespace

std::vector<u8> encode(const Model& m, const EncodeOptions& opts) {
    const auto hashes = compute_hashes(m);
    CanonicalEncoder enc(m, opts, hashes);
    enc.run();
    const u64 mhash = hashes.model_hash;

    std::vector<std::pair<std::string, std::vector<u8>>> sections;
    sections.emplace_back("STRT", pack_strt(enc.sorted_strings_));
    auto refs_bin = pack_records(enc.refs_);
    auto parts_bin = pack_records(enc.parts_);
    refs_bin.insert(refs_bin.end(), parts_bin.begin(), parts_bin.end());
    sections.emplace_back("REFS", std::move(refs_bin));
    sections.emplace_back("TYPE", pack_records(enc.types_));
    sections.emplace_back("VALU", pack_records(enc.values_));
    sections.emplace_back("TAIL", pack_records(enc.tails_));
    sections.emplace_back("MOUN", pack_records(enc.mounts_));
    sections.emplace_back("CONT", pack_records(enc.containers_));
    sections.emplace_back("ENTR", pack_records(enc.entries_));
    sections.emplace_back("CHLD", pack_chld(enc.chld_));
    std::vector<u8> root_bin;
    for (u32 v : enc.root_) push_u32(root_bin, v);
    sections.emplace_back("ROOT", std::move(root_bin));
    if (!enc.metadata_decls_.empty()) sections.emplace_back("META", pack_chld(enc.metadata_decls_));

    u32 flags = 0;
    if (opts.include_hashes) {
        flags |= kFlagHasHashes;
        sections.emplace_back("HASH", pack_hash(enc.entry_hashes_, enc.container_hashes_));
    }
    if (opts.include_spans) {
        auto any_nonzero = [](const std::vector<u32>& ids) {
            for (size_t i = 1; i < ids.size(); ++i) if (ids[i] != 0) return true;
            return false;
        };
        bool any_span = any_nonzero(enc.entry_span_ids_) ||
                        any_nonzero(enc.container_span_ids_) ||
                        any_nonzero(enc.tail_span_ids_) ||
                        any_nonzero(enc.type_span_ids_) ||
                        any_nonzero(enc.value_span_ids_) ||
                        any_nonzero(enc.ref_span_ids_) ||
                        any_nonzero(enc.mount_span_ids_);
        if (any_span) {
            flags |= kFlagHasSpans;
            sections.emplace_back("SPAN", pack_spans(
                enc.spans_, enc.entry_span_ids_, enc.container_span_ids_,
                enc.tail_span_ids_, enc.type_span_ids_, enc.value_span_ids_,
                enc.ref_span_ids_, enc.mount_span_ids_));
        }
    }
    if (opts.include_source && !m.source.empty()) {
        flags |= kFlagHasSource;
        sections.emplace_back("SRCE", std::vector<u8>(m.source.begin(), m.source.end()));
    }
    if ((opts.include_spans || opts.include_source) && m.files.size() > 1) {
        // Source file names, NUL separated, in index order. Only written when the model
        // actually spans files and spans or source are requested, so single-file wire
        // artifacts stay byte-identical.
        std::vector<u8> names;
        for (const auto& f : m.files) {
            names.insert(names.end(), f.begin(), f.end());
            names.push_back(0);
        }
        sections.emplace_back("FNAM", std::move(names));
    }
    if (opts.include_index && !enc.index_pairs_.empty()) {
        flags |= kFlagHasIndex | kFlagPositionIndex;
        sections.emplace_back("INDX", pack_index(enc.index_pairs_, opts.index_kind, enc.sorted_strings_));
    }

    if (opts.aligned_arrays) {
        flags |= kFlagAlignedArrays;
    }

    const size_t sec_align = opts.aligned_arrays ? 16u : 8u;
    size_t header_len = kHeaderSize + sections.size() * kSectionHeaderSize;
    size_t offset = (header_len + sec_align - 1u) & ~(sec_align - 1u);
    std::vector<std::pair<u32, u32>> placed;
    placed.reserve(sections.size());
    for (const auto& [tag, data] : sections) {
        placed.emplace_back(static_cast<u32>(offset), static_cast<u32>(data.size()));
        offset = (offset + data.size() + sec_align - 1u) & ~(sec_align - 1u);
    }

    std::vector<u8> out(offset, 0);
    std::memcpy(out.data(), kMagic, 4);
    write_u16(out, 4, kVersion);
    write_u16(out, 6, kHeaderSize);
    write_u32(out, 8, flags);
    write_u16(out, 12, static_cast<u16>(sections.size()));
    write_u16(out, 14, 0);
    write_u64(out, 16, static_cast<u64>(offset));
    write_u64(out, 24, mhash);

    for (size_t i = 0; i < sections.size(); ++i) {
        size_t pos = kHeaderSize + i * kSectionHeaderSize;
        std::memcpy(out.data() + pos, sections[i].first.data(), 4);
        write_u32(out, pos + 4, 0);
        write_u32(out, pos + 8, placed[i].first);
        write_u32(out, pos + 12, placed[i].second);
        const auto& data = sections[i].second;
        if (!data.empty()) {
            std::memcpy(out.data() + placed[i].first, data.data(), data.size());
        }
    }
    return out;
}

std::vector<u8> encode(const Model& m, bool include_hashes) {
    EncodeOptions opts;
    opts.include_hashes = include_hashes;
    return encode(m, opts);
}

Model decode(std::span<const u8> bytes) { return decode(bytes, DecodeOptions{}); }

Model decode(std::span<const u8> bytes, const DecodeOptions& opts) {
    auto sm = parse_sections(bytes);
    auto req_sec = [&](const char* tag) -> std::span<const u8> {
        auto it = sm.map.find(tag);
        if (it == sm.map.end()) {
            throw std::runtime_error(std::string("VSLB: missing required section ") + tag);
        }
        return it->second;
    };
    auto checked_count = [](std::span<const u8> raw, size_t off, size_t elem_bytes,
                            const char* tag) -> u32 {
        if (off > raw.size() || raw.size() - off < 4) {
            throw std::runtime_error(std::string("VSLB: truncated ") + tag + " count");
        }
        u32 cnt = read_u32(raw, off);
        if (cnt == UINT32_MAX) {
            throw std::runtime_error(std::string("VSLB: invalid ") + tag + " count");
        }
        size_t rem = raw.size() - (off + 4);
        if (elem_bytes > 0 && static_cast<size_t>(cnt) > rem / elem_bytes) {
            throw std::runtime_error(std::string("VSLB: truncated ") + tag + " section");
        }
        return cnt;
    };

    Model m;
    m.strings.clear();

    // STRT
    {
        auto raw = req_sec("STRT");
        if (raw.size() < 8) throw std::runtime_error("VSLB: truncated STRT header");
        u32 count = read_u32(raw, 0);
        u32 blob_len = read_u32(raw, 4);
        if (static_cast<size_t>(count) > (raw.size() - 8) / 4) {
            throw std::runtime_error("VSLB: truncated STRT offset table");
        }
        size_t blob_base = 8 + static_cast<size_t>(count) * 4;
        if (static_cast<size_t>(blob_len) > raw.size() - blob_base) {
            throw std::runtime_error("VSLB: truncated STRT blob");
        }
        m.strings.reserve(count);
        for (u32 i = 0; i < count; ++i) {
            u32 o = read_u32(raw, 8 + static_cast<size_t>(i) * 4);
            u32 end = (i + 1 < count) ? read_u32(raw, 8 + static_cast<size_t>(i + 1) * 4) : blob_len;
            if (o > end || end > blob_len) {
                throw std::runtime_error("VSLB: invalid STRT offset");
            }
            m.strings.emplace_back(reinterpret_cast<const char*>(raw.data() + blob_base + o), end - o);
        }
        m.rebuild_str_index();
    }
    // CHLD
    {
        auto raw = req_sec("CHLD");
        u32 count = checked_count(raw, 0, 4, "CHLD");
        m.chld.resize(count);
        for (u32 i = 0; i < count; ++i) m.chld[i] = read_u32(raw, 4 + static_cast<size_t>(i) * 4);
    }
    // REFS + PARTS
    {
        auto raw = req_sec("REFS");
        u32 rcnt = checked_count(raw, 0, 16, "REFS");
        m.refs.resize(static_cast<size_t>(rcnt) + 1);
        for (u32 i = 0; i < rcnt; ++i) {
            size_t o = 4 + static_cast<size_t>(i) * 16;
            RefRec r;
            r.scope = static_cast<RefScope>(read_u32(raw, o));
            r.parts_off = read_u32(raw, o + 4);
            r.parts_cnt = read_u32(raw, o + 8);
            r.up_levels = read_u32(raw, o + 12);
            m.refs[i + 1] = r;
        }
        size_t pbase = 4 + static_cast<size_t>(rcnt) * 16;
        u32 pcnt = checked_count(raw, pbase, 16, "PARTS");
        m.parts.resize(static_cast<size_t>(pcnt) + 1);
        for (u32 i = 0; i < pcnt; ++i) {
            size_t o = pbase + 4 + static_cast<size_t>(i) * 16;
            u32 sepq = read_u32(raw, o);
            PartRec p;
            p.sep = static_cast<PartSep>(sepq & 0xFFu);
            p.quoted = ((sepq >> 8) & 1u) != 0;
            p.name = read_u32(raw, o + 4);
            p.ordinal = read_u32(raw, o + 8);
            m.parts[i + 1] = p;
        }
    }
    // TYPE
    {
        auto raw = req_sec("TYPE");
        u32 cnt = checked_count(raw, 0, 32, "TYPE");
        m.types.resize(static_cast<size_t>(cnt) + 1);
        for (u32 i = 0; i < cnt; ++i) {
            size_t o = 4 + static_cast<size_t>(i) * 32;
            TypeRec t;
            t.kind = static_cast<TypeKind>(read_u32(raw, o));
            t.a = read_u32(raw, o + 4);
            t.b = read_u32(raw, o + 8);
            t.c = read_u32(raw, o + 12);
            m.types[i + 1] = t;
        }
    }
    // VALU
    {
        auto raw = req_sec("VALU");
        u32 cnt = checked_count(raw, 0, 16, "VALU");
        m.values.resize(static_cast<size_t>(cnt) + 1);
        for (u32 i = 0; i < cnt; ++i) {
            size_t o = 4 + static_cast<size_t>(i) * 16;
            ValueRec v;
            v.kind = static_cast<ValueKind>(read_u32(raw, o));
            u32 lo = read_u32(raw, o + 4);
            u32 hi = read_u32(raw, o + 8);
            if (v.kind == ValueKind::DataRef) {
                if (hi != 4 || lo > m.chld.size() || hi > m.chld.size() - lo)
                    throw std::runtime_error("VSLB: invalid DataRef range");
                v.payload = m.add_data_ref({m.chld[lo], m.chld[lo + 1], m.chld[lo + 2], m.chld[lo + 3]});
            } else {
                v.payload = static_cast<u64>(lo) | (static_cast<u64>(hi) << 32);
            }
            m.values[i + 1] = v;
        }
    }
    // TAIL
    {
        auto raw = req_sec("TAIL");
        u32 cnt = checked_count(raw, 0, 32, "TAIL");
        m.tails.resize(static_cast<size_t>(cnt) + 1);
        for (u32 i = 0; i < cnt; ++i) {
            size_t o = 4 + static_cast<size_t>(i) * 32;
            TailRec t;
            t.kind = static_cast<TailKind>(read_u32(raw, o));
            t.a = read_u32(raw, o + 4);
            t.b = read_u32(raw, o + 8);
            t.c = read_u32(raw, o + 12);
            m.tails[i + 1] = t;
        }
    }
    // MOUN
    {
        auto raw = req_sec("MOUN");
        u32 cnt = checked_count(raw, 0, 16, "MOUN");
        m.mounts.resize(static_cast<size_t>(cnt) + 1);
        for (u32 i = 0; i < cnt; ++i) {
            size_t o = 4 + static_cast<size_t>(i) * 16;
            MountRec mr;
            mr.path = read_u32(raw, o);
            u32 fl = read_u32(raw, o + 4);
            mr.is_ref = (fl & 1u) != 0;
            mr.payload_kind = static_cast<MountPayloadKind>((fl >> 1) & 3u);
            mr.payload = read_u32(raw, o + 8);
            m.mounts[i + 1] = mr;
        }
    }
    // CONT
    {
        auto raw = req_sec("CONT");
        u32 cnt = checked_count(raw, 0, 16, "CONT");
        m.containers.resize(static_cast<size_t>(cnt) + 1);
        for (u32 i = 0; i < cnt; ++i) {
            size_t o = 4 + static_cast<size_t>(i) * 16;
            u32 kr = read_u32(raw, o);
            ContainerRec c;
            c.kind = static_cast<ContainerKind>(kr & 0xFFu);
            c.role = static_cast<ContainerRole>((kr >> 8) & 0xFFu);
            c.entries_off = read_u32(raw, o + 4);
            c.entries_cnt = read_u32(raw, o + 8);
            m.containers[i + 1] = c;
        }
    }
    // ENTR
    {
        auto raw = req_sec("ENTR");
        u32 cnt = checked_count(raw, 0, 32, "ENTR");
        m.entries.resize(static_cast<size_t>(cnt) + 1);
        for (u32 i = 0; i < cnt; ++i) {
            size_t o = 4 + static_cast<size_t>(i) * 32;
            EntryRec e;
            e.head = read_u32(raw, o);
            e.typeargs_off = read_u32(raw, o + 4);
            e.typeargs_cnt = read_u32(raw, o + 8);
            e.params = read_u32(raw, o + 12);
            e.tail = read_u32(raw, o + 16);
            e.mounts_off = read_u32(raw, o + 20);
            e.mounts_cnt = read_u32(raw, o + 24);
            m.entries[i + 1] = e;
        }
    }
    // ROOT
    {
        auto raw = req_sec("ROOT");
        if (raw.size() < 28) throw std::runtime_error("VSLB: truncated ROOT section");
        m.package_ref = read_u32(raw, 0);
        u32 uoff = read_u32(raw, 4);
        u32 ucnt = read_u32(raw, 8);
        u32 eoff = read_u32(raw, 12);
        u32 ecnt = read_u32(raw, 16);
        m.package_mounts_off = read_u32(raw, 20);
        m.package_mounts_cnt = read_u32(raw, 24);
        if (ucnt > 0 && (uoff > m.chld.size() || static_cast<size_t>(ucnt) > (m.chld.size() - uoff) / 3)) {
            throw std::runtime_error("VSLB: ROOT usings range out of bounds");
        }
        if (ecnt > 0 && (eoff > m.chld.size() || static_cast<size_t>(ecnt) > m.chld.size() - eoff)) {
            throw std::runtime_error("VSLB: ROOT entries range out of bounds");
        }
        if (m.package_mounts_cnt > 0 &&
            (m.package_mounts_off > m.chld.size() ||
             static_cast<size_t>(m.package_mounts_cnt) > m.chld.size() - m.package_mounts_off)) {
            throw std::runtime_error("VSLB: ROOT package mounts range out of bounds");
        }
        m.usings.reserve(ucnt);
        for (u32 i = 0; i < ucnt; ++i) {
            size_t idx = static_cast<size_t>(uoff) + static_cast<size_t>(i) * 3;
            m.usings.push_back(UsingRec{
                m.chld[idx],
                m.chld[idx + 1],
                m.chld[idx + 2],
            });
        }
        if (ecnt > 0) {
            m.root_entries.assign(m.chld.begin() + static_cast<std::ptrdiff_t>(eoff),
                                  m.chld.begin() + static_cast<std::ptrdiff_t>(eoff + ecnt));
        }
    }
    if (auto it = sm.map.find("META"); it != sm.map.end()) {
        const auto raw = it->second;
        const u32 count = checked_count(raw, 0, 4, "META");
        if (count >= m.entries.size() || raw.size() != 4 + static_cast<size_t>(count) * 4)
            throw std::runtime_error("VSLB: invalid META count");
        m.metadata_decls.reserve(count);
        for (u32 i = 0; i < count; ++i) m.metadata_decls.push_back(read_u32(raw, 4 + static_cast<size_t>(i) * 4));
    }
    // Optional SPAN
    if (auto it = sm.map.find("SPAN"); opts.decode_spans && it != sm.map.end()) {
        auto raw = it->second;
        if (raw.size() < 40 || std::memcmp(raw.data(), "SPN1", 4) != 0) {
            throw std::runtime_error("VSLB: bad SPAN section");
        }
        u32 span_count = read_u32(raw, 4);
        u32 ec = read_u32(raw, 8);
        u32 cc = read_u32(raw, 12);
        u32 tc = read_u32(raw, 16);
        u32 tyc = read_u32(raw, 20);
        u32 vc = read_u32(raw, 24);
        u32 rc = read_u32(raw, 28);
        u32 mc = read_u32(raw, 32);
        size_t span_base = 40;
        if (static_cast<size_t>(span_count) > (raw.size() - span_base) / 16) {
            throw std::runtime_error("VSLB: truncated SPAN table");
        }
        size_t id_base = span_base + static_cast<size_t>(span_count) * 16;
        size_t id_total = static_cast<size_t>(ec) + static_cast<size_t>(cc) +
                          static_cast<size_t>(tc) + static_cast<size_t>(tyc) +
                          static_cast<size_t>(vc) + static_cast<size_t>(rc) +
                          static_cast<size_t>(mc);
        if (id_total > (raw.size() - id_base) / 4) {
            throw std::runtime_error("VSLB: truncated SPAN");
        }
        if (span_count > 0) {
            m.spans.resize(span_count);
            for (u32 i = 0; i < span_count; ++i) {
                size_t o = span_base + static_cast<size_t>(i) * 16;
                m.spans[i] = Span{read_u32(raw, o), read_u32(raw, o + 4),
                                  read_u32(raw, o + 8), read_u32(raw, o + 12)};
            }
        }
        size_t p = id_base;
        auto apply = [&](auto& vec, u32 count) {
            const size_t next_p = p + static_cast<size_t>(count) * 4;
            for (u32 i = 0; i < count && static_cast<size_t>(i) + 1 < vec.size(); ++i) {
                vec[i + 1].span = read_u32(raw, p + static_cast<size_t>(i) * 4);
            }
            p = next_p;
        };
        apply(m.entries, ec);
        apply(m.containers, cc);
        apply(m.tails, tc);
        apply(m.types, tyc);
        apply(m.values, vc);
        for (const auto& v : m.values)
            if (v.kind == ValueKind::DataRef) m.data_refs[v.payload].span = v.span;
        apply(m.refs, rc);
        apply(m.mounts, mc);
    }
    // Optional SRCE
    if (auto it = sm.map.find("SRCE"); opts.decode_source && it != sm.map.end()) {
        m.source.assign(reinterpret_cast<const char*>(it->second.data()), it->second.size());
    }
    // Optional FNAM: source file names in index order, NUL separated.
    // Needed whenever spans are decoded (Span::file indexes it) or source is requested.
    if (auto it = sm.map.find("FNAM"); (opts.decode_spans || opts.decode_source) && it != sm.map.end()) {
        m.files.clear();
        const auto& b = it->second;
        size_t start = 0;
        for (size_t i = 0; i <= b.size(); ++i) {
            if (i == b.size() || b[i] == 0) {
                if (i > start || i < b.size()) {
                    m.files.emplace_back(reinterpret_cast<const char*>(b.data() + start), i - start);
                }
                start = i + 1;
            }
        }
        if (m.files.empty()) m.files.emplace_back("");
    }
    std::string val_err;
    if (!vsl::validate(m, &val_err, {.max_nodes = opts.max_nodes})) {
        throw std::runtime_error("VSLB: invalid model arena: " + val_err);
    }
    return m;
}

// ---------------------------------------------------------------------------
// Binary DELT structural Patch codec (VSL-D045, Profile-independent)
// ---------------------------------------------------------------------------

namespace {

// Current layout: varint op fields, prefix-compressed paths, one interned string
// table, and an explicit base entry id per op.
// The magic moves with every incompatible layout change so a reader never has to
// guess from trailing bytes; older patches are rejected with an explicit error.
constexpr char kDeltaMagic[4] = {'D', 'L', 'T', 'A'};
constexpr char kMetadataDeltaMagic[4] = {'D', 'L', 'T', 'B'};

void push_lp_string(std::vector<u8>& out, std::string_view s) {
    push_u32(out, static_cast<u32>(s.size()));
    out.insert(out.end(), s.begin(), s.end());
}

std::string read_lp_string(std::span<const u8> s, size_t& pos) {
    if (pos + 4 > s.size()) throw std::runtime_error("DELT: truncated string length");
    u32 len = read_u32(s, pos);
    pos += 4;
    if (pos + len > s.size()) throw std::runtime_error("DELT: truncated string payload");
    std::string out(reinterpret_cast<const char*>(s.data() + pos), len);
    pos += len;
    return out;
}

// Raw arena serialization for Patch::payload_arena (preserves exact IDs referenced by PatchOp).
std::vector<u8> encode_raw_arena(const Model& m) {
    std::vector<u8> out;
    // Strings
    push_u32(out, static_cast<u32>(m.strings.size()));
    for (size_t i = 0; i < m.strings.size(); ++i) push_lp_string(out, m.strings[i]);
    // CHLD
    push_u32(out, static_cast<u32>(m.chld.size()));
    for (u32 x : m.chld) push_u32(out, x);
    // PARTS
    push_u32(out, static_cast<u32>(m.parts.size()));
    for (const auto& p : m.parts) {
        push_u32(out, static_cast<u32>(p.sep) | ((p.quoted ? 1u : 0u) << 8));
        push_u32(out, p.name);
        push_u32(out, p.ordinal);
    }
    // REFS
    push_u32(out, static_cast<u32>(m.refs.size()));
    for (const auto& r : m.refs) {
        push_u32(out, static_cast<u32>(r.scope));
        push_u32(out, r.parts_off);
        push_u32(out, r.parts_cnt);
        push_u32(out, r.up_levels);
    }
    // TYPES
    push_u32(out, static_cast<u32>(m.types.size()));
    for (const auto& t : m.types) {
        push_u32(out, static_cast<u32>(t.kind));
        push_u32(out, t.a);
        push_u32(out, t.b);
        push_u32(out, t.c);
    }
    // VALUES
    push_u32(out, static_cast<u32>(m.values.size()));
    bool has_data_refs = false;
    for (const auto& v : m.values) {
        push_u32(out, static_cast<u32>(v.kind));
        push_u64(out, v.payload);
        has_data_refs |= v.kind == ValueKind::DataRef;
    }
    // TAILS
    push_u32(out, static_cast<u32>(m.tails.size()));
    for (const auto& t : m.tails) {
        push_u32(out, static_cast<u32>(t.kind));
        push_u32(out, t.a);
        push_u32(out, t.b);
        push_u32(out, t.c);
    }
    // MOUNTS
    push_u32(out, static_cast<u32>(m.mounts.size()));
    for (const auto& mr : m.mounts) {
        push_u32(out, (mr.is_ref ? 1u : 0u) | (static_cast<u32>(mr.payload_kind) << 1));
        push_u32(out, mr.path);
        push_u32(out, mr.payload);
    }
    // CONTAINERS
    push_u32(out, static_cast<u32>(m.containers.size()));
    for (const auto& c : m.containers) {
        push_u32(out, static_cast<u32>(c.kind) | (static_cast<u32>(c.role) << 8));
        push_u32(out, c.entries_off);
        push_u32(out, c.entries_cnt);
    }
    // ENTRIES
    push_u32(out, static_cast<u32>(m.entries.size()));
    for (const auto& e : m.entries) {
        push_u32(out, e.head);
        push_u32(out, e.typeargs_off);
        push_u32(out, e.typeargs_cnt);
        push_u32(out, e.params);
        push_u32(out, e.tail);
        push_u32(out, e.mounts_off);
        push_u32(out, e.mounts_cnt);
    }
    // Package + usings
    push_u32(out, m.package_ref);
    push_u32(out, m.package_mounts_off);
    push_u32(out, m.package_mounts_cnt);
    push_u32(out, static_cast<u32>(m.usings.size()));
    for (const auto& u : m.usings) {
        push_u32(out, u.ref);
        push_u32(out, u.mounts_off);
        push_u32(out, u.mounts_cnt);
    }
    if (has_data_refs) {
        push_u32(out, static_cast<u32>(m.data_refs.size() - 1));
        for (size_t i = 1; i < m.data_refs.size(); ++i) {
            const auto& d = m.data_refs[i];
            for (u32 id : {d.locator, d.params, d.digest_algo, d.digest_hex}) push_u32(out, id);
        }
    }
    return out;
}

Model decode_raw_arena(std::span<const u8> s, size_t& pos) {
    // Every read is bounds-checked. An unchecked reader let a truncated or
    // corrupted patch walk past the buffer, which showed up as a SIGBUS rather
    // than an error.
    const auto need = [&](size_t n) {
        if (pos > s.size() || n > s.size() - pos) {
            throw std::runtime_error("VSLB: truncated arena");
        }
    };
    // A count is only ever a prefix of the remaining bytes' worth of fixed-size
    // records, so reject counts that cannot possibly fit before reserving.
    const auto count = [&](size_t min_bytes_per_item) -> u32 {
        need(4);
        const u32 n = read_u32(s, pos);
        pos += 4;
        if (min_bytes_per_item > 0 &&
            static_cast<u64>(n) * min_bytes_per_item > s.size() - pos) {
            throw std::runtime_error("VSLB: arena count exceeds remaining bytes");
        }
        return n;
    };
    auto next_u32 = [&]() -> u32 {
        need(4);
        u32 v = read_u32(s, pos); pos += 4; return v;
    };
    auto next_u64 = [&]() -> u64 {
        need(8);
        u64 v = read_u64(s, pos); pos += 8; return v;
    };
    Model m;
    u32 scnt = count(1);
    m.strings.clear();
    m.strings.reserve(scnt);
    for (u32 i = 0; i < scnt; ++i) m.strings.emplace_back(read_lp_string(s, pos));
    u32 ccnt = count(4);
    m.chld.resize(ccnt);
    for (u32 i = 0; i < ccnt; ++i) m.chld[i] = next_u32();
    u32 pcnt = count(12);
    m.parts.resize(pcnt);
    for (u32 i = 0; i < pcnt; ++i) {
        u32 sq = next_u32();
        m.parts[i].sep = static_cast<PartSep>(sq & 0xFFu);
        m.parts[i].quoted = ((sq >> 8) & 1u) != 0;
        m.parts[i].name = next_u32();
        m.parts[i].ordinal = next_u32();
    }
    u32 rcnt = count(16);
    m.refs.resize(rcnt);
    for (u32 i = 0; i < rcnt; ++i) {
        m.refs[i].scope = static_cast<RefScope>(next_u32());
        m.refs[i].parts_off = next_u32();
        m.refs[i].parts_cnt = next_u32();
        m.refs[i].up_levels = next_u32();
    }
    u32 tcnt = count(16);
    m.types.resize(tcnt);
    for (u32 i = 0; i < tcnt; ++i) {
        m.types[i].kind = static_cast<TypeKind>(next_u32());
        m.types[i].a = next_u32();
        m.types[i].b = next_u32();
        m.types[i].c = next_u32();
    }
    u32 vcnt = count(12);
    m.values.resize(vcnt);
    bool has_data_refs = false;
    for (u32 i = 0; i < vcnt; ++i) {
        m.values[i].kind = static_cast<ValueKind>(next_u32());
        m.values[i].payload = next_u64();
        has_data_refs |= m.values[i].kind == ValueKind::DataRef;
    }
    u32 tlcnt = count(16);
    m.tails.resize(tlcnt);
    for (u32 i = 0; i < tlcnt; ++i) {
        m.tails[i].kind = static_cast<TailKind>(next_u32());
        m.tails[i].a = next_u32();
        m.tails[i].b = next_u32();
        m.tails[i].c = next_u32();
    }
    u32 mcnt = count(12);
    m.mounts.resize(mcnt);
    for (u32 i = 0; i < mcnt; ++i) {
        u32 fl = next_u32();
        m.mounts[i].is_ref = (fl & 1u) != 0;
        m.mounts[i].payload_kind = static_cast<MountPayloadKind>((fl >> 1) & 3u);
        m.mounts[i].path = next_u32();
        m.mounts[i].payload = next_u32();
    }
    u32 ctcnt = count(12);
    m.containers.resize(ctcnt);
    for (u32 i = 0; i < ctcnt; ++i) {
        u32 kr = next_u32();
        m.containers[i].kind = static_cast<ContainerKind>(kr & 0xFFu);
        m.containers[i].role = static_cast<ContainerRole>((kr >> 8) & 0xFFu);
        m.containers[i].entries_off = next_u32();
        m.containers[i].entries_cnt = next_u32();
    }
    u32 ecnt = count(16);
    m.entries.resize(ecnt);
    for (u32 i = 0; i < ecnt; ++i) {
        m.entries[i].head = next_u32();
        m.entries[i].typeargs_off = next_u32();
        m.entries[i].typeargs_cnt = next_u32();
        m.entries[i].params = next_u32();
        m.entries[i].tail = next_u32();
        m.entries[i].mounts_off = next_u32();
        m.entries[i].mounts_cnt = next_u32();
    }
    m.package_ref = next_u32();
    m.package_mounts_off = next_u32();
    m.package_mounts_cnt = next_u32();
    u32 ucnt = count(12);
    m.usings.resize(ucnt);
    for (u32 i = 0; i < ucnt; ++i) {
        m.usings[i].ref = next_u32();
        m.usings[i].mounts_off = next_u32();
        m.usings[i].mounts_cnt = next_u32();
    }
    if (has_data_refs) {
        const u32 n = count(16);
        m.data_refs.reserve(static_cast<size_t>(n) + 1);
        for (u32 i = 0; i < n; ++i) m.add_data_ref({next_u32(), next_u32(), next_u32(), next_u32()});
    }
    m.rebuild_str_index();
    return m;
}

}  // namespace

bool is_vsld(std::span<const u8> bytes) {
    return bytes.size() >= 4 && (std::memcmp(bytes.data(), kDeltaMagic, 4) == 0 ||
                                std::memcmp(bytes.data(), kMetadataDeltaMagic, 4) == 0);
}

// ---------------------------------------------------------------------------
// Structure patch codec
//
// Numeric fields are variable-length, paths are prefix-compressed against the previous
// op, and keys plus shared-tail paths live in one interned string table. On a 1,200-op
// diff that was worth 28 KB of fixed fields and 19 KB of repeated strings.
// ---------------------------------------------------------------------------

namespace {

void put_varint(std::vector<u8>& out, u64 v) {
    while (v >= 0x80u) {
        out.push_back(static_cast<u8>((v & 0x7Fu) | 0x80u));
        v >>= 7;
    }
    out.push_back(static_cast<u8>(v));
}

u64 get_varint(std::span<const u8> b, size_t& pos) {
    u64 v = 0;
    int shift = 0;
    while (true) {
        if (pos >= b.size()) throw std::runtime_error("DELT: truncated varint");
        const u8 byte = b[pos++];
        if (shift == 63 && byte > 1u) throw std::runtime_error("DELT: varint overflow");
        v |= static_cast<u64>(byte & 0x7Fu) << shift;
        if ((byte & 0x80u) == 0) return v;
        shift += 7;
        if (shift > 63) throw std::runtime_error("DELT: varint overflow");
    }
}

void put_str(std::vector<u8>& out, std::string_view s) {
    put_varint(out, s.size());
    out.insert(out.end(), s.begin(), s.end());
}

std::string get_str(std::span<const u8> b, size_t& pos) {
    const u64 n = get_varint(b, pos);
    if (n > b.size() - pos) throw std::runtime_error("DELT: truncated string");
    std::string s(reinterpret_cast<const char*>(b.data() + pos), static_cast<size_t>(n));
    pos += static_cast<size_t>(n);
    return s;
}

/// Longest common prefix of two paths, capped so a huge path cannot dominate.
u32 common_prefix(std::string_view a, std::string_view b) {
    const size_t n = std::min(a.size(), b.size());
    size_t i = 0;
    while (i < n && a[i] == b[i]) ++i;
    return static_cast<u32>(i);
}

class StringTable {
public:
    u32 intern(std::string_view s) {
        auto it = index_.find(std::string(s));
        if (it != index_.end()) return it->second;
        const u32 id = static_cast<u32>(items_.size());
        items_.emplace_back(s);
        index_.emplace(std::string(s), id);
        return id;
    }
    const std::vector<std::string>& items() const { return items_; }

private:
    std::vector<std::string> items_;
    std::unordered_map<std::string, u32> index_;
};

}  // namespace

std::vector<u8> encode_patch(const Patch& patch) {
    std::vector<u8> out;
    const auto& declarations = patch.payload_arena.metadata_decls;
    const auto& magic = declarations.empty() ? kDeltaMagic : kMetadataDeltaMagic;
    out.insert(out.end(), std::begin(magic), std::end(magic));
    push_u64(out, patch.base_hash);
    push_u64(out, patch.target_hash);

    // Intern every shared-tail path once.
    StringTable table;
    for (const auto& p : patch.shared_tails) table.intern(p);

    put_varint(out, table.items().size());
    for (const auto& s : table.items()) put_str(out, s);

    put_varint(out, patch.ops.size());
    std::string prev_path;
    std::string prev_src;
    for (const auto& op : patch.ops) {
        put_varint(out, static_cast<u64>(op.op));
        // Paths prefix-compress against the previous op's path: consecutive ops
        // almost always target the same container.
        const u32 sp = common_prefix(prev_path, op.path);
        put_varint(out, sp);
        put_str(out, std::string_view(op.path).substr(sp));
        prev_path = op.path;

        const u32 ss = common_prefix(prev_src, op.src_path);
        put_varint(out, ss);
        put_str(out, std::string_view(op.src_path).substr(ss));
        prev_src = op.src_path;

        put_varint(out, op.entry_id == kNullId ? 0ull
                                               : static_cast<u64>(op.entry_id) + 1ull);
        put_varint(out, op.src_entry_id == kNullId ? 0ull
                                                   : static_cast<u64>(op.src_entry_id) + 1ull);
        put_varint(out, op.index);
        put_varint(out, op.payload_id);
        put_varint(out, op.payload_cnt);
        put_varint(out, op.perm.size());
        for (u32 idx : op.perm) put_varint(out, idx);
        // The "no shared tail" sentinel is encoded as 0.
        put_varint(out,
                   op.shared_tail == kNoSharedTail ? 0ull
                                                   : static_cast<u64>(op.shared_tail) + 1ull);
    }

    auto arena_bytes = encode_raw_arena(patch.payload_arena);
    out.insert(out.end(), arena_bytes.begin(), arena_bytes.end());
    if (!declarations.empty()) {
        push_u32(out, static_cast<u32>(declarations.size()));
        for (u32 id : declarations) push_u32(out, id);
    }

    put_varint(out, patch.shared_tails.size());
    for (const auto& t : patch.shared_tails) put_varint(out, table.intern(t));
    return out;
}

Patch decode_patch(std::span<const u8> bytes) {
    if (bytes.size() < 20 || !is_vsld(bytes)) {
        throw std::runtime_error("DELT: bad magic or truncated header");
    }
    Patch p;
    size_t pos = 4;
    p.base_hash = read_u64(bytes, pos); pos += 8;
    p.target_hash = read_u64(bytes, pos); pos += 8;

    const u64 str_cnt = get_varint(bytes, pos);
    if (str_cnt > bytes.size()) throw std::runtime_error("DELT: bad string table size");
    std::vector<std::string> table;
    table.reserve(static_cast<size_t>(str_cnt));
    for (u64 i = 0; i < str_cnt; ++i) table.push_back(get_str(bytes, pos));

    const u64 op_cnt = get_varint(bytes, pos);
    if (op_cnt > bytes.size()) throw std::runtime_error("DELT: bad op count");
    p.ops.reserve(static_cast<size_t>(op_cnt));
    std::string prev_path;
    std::string prev_src;
    for (u64 i = 0; i < op_cnt; ++i) {
        PatchOp op;
        op.op = static_cast<PatchOpKind>(get_varint(bytes, pos));

        const u64 sp = get_varint(bytes, pos);
        const std::string sfx = get_str(bytes, pos);
        if (sp > prev_path.size()) throw std::runtime_error("DELT: bad path prefix");
        op.path = prev_path.substr(0, static_cast<size_t>(sp)) + sfx;
        prev_path = op.path;

        const u64 ss = get_varint(bytes, pos);
        const std::string ssfx = get_str(bytes, pos);
        if (ss > prev_src.size()) throw std::runtime_error("DELT: bad src prefix");
        op.src_path = prev_src.substr(0, static_cast<size_t>(ss)) + ssfx;
        prev_src = op.src_path;

        {
            const u64 raw_entry = get_varint(bytes, pos);
            op.entry_id = raw_entry == 0 ? kNullId : static_cast<u32>(raw_entry - 1);
        }
        {
            const u64 raw_src = get_varint(bytes, pos);
            op.src_entry_id = raw_src == 0 ? kNullId : static_cast<u32>(raw_src - 1);
        }
        op.index = static_cast<u32>(get_varint(bytes, pos));
        op.payload_id = static_cast<u32>(get_varint(bytes, pos));
        op.payload_cnt = static_cast<u32>(get_varint(bytes, pos));
        const u64 pcnt = get_varint(bytes, pos);
        if (pcnt > bytes.size()) throw std::runtime_error("DELT: bad perm count");
        op.perm.reserve(static_cast<size_t>(pcnt));
        for (u64 j = 0; j < pcnt; ++j) {
            op.perm.push_back(static_cast<u32>(get_varint(bytes, pos)));
        }
        const u64 st = get_varint(bytes, pos);
        op.shared_tail = st == 0 ? kNoSharedTail : static_cast<u32>(st - 1);
        p.ops.push_back(std::move(op));
    }

    p.payload_arena = decode_raw_arena(bytes, pos);
    if (std::memcmp(bytes.data(), kMetadataDeltaMagic, 4) == 0) {
        if (bytes.size() - pos < 4) throw std::runtime_error("DELT: missing metadata declarations");
        const u32 count = read_u32(bytes, pos);
        pos += 4;
        if (!count || count >= p.payload_arena.entries.size() || count > (bytes.size() - pos) / 4)
            throw std::runtime_error("DELT: bad metadata declaration count");
        p.payload_arena.metadata_decls.reserve(count);
        for (u32 i = 0; i < count; ++i) {
            const u32 id = read_u32(bytes, pos);
            pos += 4;
            if (!id || id >= p.payload_arena.entries.size()) throw std::runtime_error("DELT: bad metadata declaration id");
            p.payload_arena.metadata_decls.push_back(id);
        }
        std::string error;
        if (!vsl::validate(p.payload_arena, &error)) throw std::runtime_error("DELT: invalid metadata arena: " + error);
        if (pos == bytes.size()) throw std::runtime_error("DELT: missing shared tails count");
    }
    if (pos < bytes.size()) {
        const u64 scnt = get_varint(bytes, pos);
        if (scnt > bytes.size() - pos) throw std::runtime_error("DELT: bad shared_tails count");
        p.shared_tails.reserve(static_cast<size_t>(scnt));
        for (u64 i = 0; i < scnt; ++i) {
            const u64 si = get_varint(bytes, pos);
            if (si >= table.size()) throw std::runtime_error("DELT: shared index out of range");
            p.shared_tails.push_back(table[static_cast<size_t>(si)]);
        }
    }
    return p;
}

// ---------------------------------------------------------------------------
// Zero-Redundancy Structure-Shared Value Delta ("DLT3")
// ---------------------------------------------------------------------------

namespace {

inline constexpr char kValueDeltaMagic[4] = {'D', 'L', 'T', '3'};

enum class Dlt3ValTag : u8 {
    Null = 0,
    BoolFalse = 1,
    BoolTrue = 2,
    Int = 3,
    Float = 4,
    String = 5,
    NaN = 6,
    Inf = 7,
    NegInf = 8,
    Ref = 9,
    Eval = 10,
    RunBool = 11,   // uleb128 len + ceil(len/8) bit-packed bools
    RunInt = 12,    // uleb128 len + len * zigzag uleb128 ints
    RunFloat = 13,  // uleb128 len + len * 8B IEEE754 floats
};

void push_uleb(std::vector<u8>& out, u64 v) {
    while (v >= 0x80u) {
        out.push_back(static_cast<u8>((v & 0x7Fu) | 0x80u));
        v >>= 7;
    }
    out.push_back(static_cast<u8>(v));
}

u64 read_uleb(std::span<const u8> b, size_t& pos) {
    u64 v = 0;
    unsigned shift = 0;
    while (true) {
        if (pos >= b.size()) throw std::runtime_error("DLT3: truncated varint");
        u8 byte = b[pos++];
        if (shift >= 64 || (shift == 63 && byte > 1)) {
            throw std::runtime_error("DLT3: varint overflow");
        }
        v |= static_cast<u64>(byte & 0x7Fu) << shift;
        if ((byte & 0x80u) == 0) return v;
        shift += 7;
    }
}

u64 zigzag_encode(i64 v) {
    return (static_cast<u64>(v) << 1) ^ static_cast<u64>(v >> 63);
}

i64 zigzag_decode(u64 u) {
    return static_cast<i64>((u >> 1) ^ (~(u & 1u) + 1u));
}

bool is_simple_bool_ref(const ValueDeltaEntry& e, bool& out_val) {
    if (e.kind != ValueKind::Ref || e.ref_scope != RefScope::None ||
        e.ref_up_levels != 0 || e.ref_parts.size() != 1) {
        return false;
    }
    const auto& p0 = e.ref_parts[0];
    if (p0.sep != PartSep::First || p0.quoted || p0.ordinal != kNoOrdinal) return false;
    if (p0.text == "true") { out_val = true; return true; }
    if (p0.text == "false") { out_val = false; return true; }
    return false;
}

ValueDeltaEntry make_bool_entry(u32 slot_id, bool val) {
    ValueDeltaEntry e;
    e.slot_id = slot_id;
    e.kind = ValueKind::Ref;
    e.ref_scope = RefScope::None;
    e.ref_parts.push_back(ValueDeltaEntry::RefPartData{
        PartSep::First, false, kNoOrdinal, val ? "true" : "false"});
    return e;
}

void encode_single_leaf(std::vector<u8>& out, const ValueDeltaEntry& ch) {
    bool bval = false;
    if (is_simple_bool_ref(ch, bval)) {
        out.push_back(static_cast<u8>(bval ? Dlt3ValTag::BoolTrue : Dlt3ValTag::BoolFalse));
        return;
    }
    switch (ch.kind) {
        case ValueKind::Null:
            out.push_back(static_cast<u8>(Dlt3ValTag::Null));
            break;
        case ValueKind::NaN:
            out.push_back(static_cast<u8>(Dlt3ValTag::NaN));
            break;
        case ValueKind::Inf:
            out.push_back(static_cast<u8>(Dlt3ValTag::Inf));
            break;
        case ValueKind::NegInf:
            out.push_back(static_cast<u8>(Dlt3ValTag::NegInf));
            break;
        case ValueKind::Int:
            out.push_back(static_cast<u8>(Dlt3ValTag::Int));
            push_uleb(out, zigzag_encode(ch.int_val));
            break;
        case ValueKind::Float:
            out.push_back(static_cast<u8>(Dlt3ValTag::Float));
            push_u64(out, std::bit_cast<u64>(ch.float_val));
            break;
        case ValueKind::String:
            out.push_back(static_cast<u8>(Dlt3ValTag::String));
            push_uleb(out, ch.str_val.size());
            out.insert(out.end(), ch.str_val.begin(), ch.str_val.end());
            break;
        case ValueKind::Ref:
        case ValueKind::Eval: {
            out.push_back(static_cast<u8>(ch.kind == ValueKind::Ref ? Dlt3ValTag::Ref : Dlt3ValTag::Eval));
            out.push_back(static_cast<u8>(ch.ref_scope));
            if (ch.ref_scope == RefScope::RelParent) {
                push_uleb(out, ch.ref_up_levels);
            }
            push_uleb(out, ch.ref_parts.size());
            for (const auto& pt : ch.ref_parts) {
                u8 pflags = static_cast<u8>(pt.sep) & 0x03u;
                if (pt.quoted) pflags |= 0x04u;
                if (pt.ordinal != kNoOrdinal) pflags |= 0x08u;
                out.push_back(pflags);
                if (pt.ordinal != kNoOrdinal) push_uleb(out, pt.ordinal);
                push_uleb(out, pt.text.size());
                out.insert(out.end(), pt.text.begin(), pt.text.end());
            }
            break;
        }
        default:
            throw std::runtime_error("DLT3: non-leaf ValueKind in ValueDelta");
    }
}

ValueDeltaEntry decode_single_leaf(std::span<const u8> bytes, size_t& pos, u32 slot_id, Dlt3ValTag tag) {
    ValueDeltaEntry e;
    e.slot_id = slot_id;
    switch (tag) {
        case Dlt3ValTag::Null:
            e.kind = ValueKind::Null;
            break;
        case Dlt3ValTag::NaN:
            e.kind = ValueKind::NaN;
            break;
        case Dlt3ValTag::Inf:
            e.kind = ValueKind::Inf;
            break;
        case Dlt3ValTag::NegInf:
            e.kind = ValueKind::NegInf;
            break;
        case Dlt3ValTag::BoolFalse:
        case Dlt3ValTag::BoolTrue:
            return make_bool_entry(slot_id, tag == Dlt3ValTag::BoolTrue);
        case Dlt3ValTag::Int:
            e.kind = ValueKind::Int;
            e.int_val = zigzag_decode(read_uleb(bytes, pos));
            break;
        case Dlt3ValTag::Float: {
            if (pos + 8 > bytes.size()) throw std::runtime_error("DLT3: truncated float");
            e.kind = ValueKind::Float;
            e.float_val = std::bit_cast<double>(read_u64(bytes, pos));
            pos += 8;
            break;
        }
        case Dlt3ValTag::String: {
            u64 slen = read_uleb(bytes, pos);
            if (slen > bytes.size() - pos) throw std::runtime_error("DLT3: truncated string");
            e.kind = ValueKind::String;
            e.str_val.assign(reinterpret_cast<const char*>(bytes.data() + pos),
                             static_cast<size_t>(slen));
            pos += static_cast<size_t>(slen);
            break;
        }
        case Dlt3ValTag::Ref:
        case Dlt3ValTag::Eval: {
            e.kind = (tag == Dlt3ValTag::Ref) ? ValueKind::Ref : ValueKind::Eval;
            if (pos >= bytes.size()) throw std::runtime_error("DLT3: truncated ref scope");
            e.ref_scope = static_cast<RefScope>(bytes[pos++]);
            if (e.ref_scope == RefScope::RelParent) {
                e.ref_up_levels = static_cast<u32>(read_uleb(bytes, pos));
            }
            u64 pcnt = read_uleb(bytes, pos);
            if (pcnt > (bytes.size() - pos) / 2) {
                throw std::runtime_error("DLT3: ref part count exceeds buffer");
            }
            e.ref_parts.reserve(static_cast<size_t>(pcnt));
            for (u64 j = 0; j < pcnt; ++j) {
                if (pos >= bytes.size()) throw std::runtime_error("DLT3: truncated part flags");
                u8 pflags = bytes[pos++];
                ValueDeltaEntry::RefPartData pt;
                pt.sep = static_cast<PartSep>(pflags & 0x03u);
                pt.quoted = (pflags & 0x04u) != 0;
                if (pflags & 0x08u) pt.ordinal = static_cast<u32>(read_uleb(bytes, pos));
                u64 tlen = read_uleb(bytes, pos);
                if (tlen > bytes.size() - pos) throw std::runtime_error("DLT3: truncated part text");
                pt.text.assign(reinterpret_cast<const char*>(bytes.data() + pos),
                               static_cast<size_t>(tlen));
                pos += static_cast<size_t>(tlen);
                e.ref_parts.push_back(std::move(pt));
            }
            break;
        }
        default:
            throw std::runtime_error("DLT3: unknown value tag");
    }
    return e;
}

}  // namespace

bool is_value_delta(std::span<const u8> bytes) {
    return bytes.size() >= 4 && std::memcmp(bytes.data(), kValueDeltaMagic, 4) == 0;
}

std::vector<u8> encode_value_delta(const ValueDelta& delta, ValueDeltaEncodeOptions opts) {
    std::vector<u8> out;
    out.reserve(32 + delta.changes.size() * 6 + delta.container_ops.size() * 16);
    out.insert(out.end(), {'D', 'L', 'T', '3'});

    u8 flags = 0;
    if (opts.include_hashes && delta.base_hash != 0) flags |= 0x01u;
    if (opts.include_hashes && delta.target_hash != 0) flags |= 0x02u;
    if (!delta.container_ops.empty()) flags |= 0x04u;
    out.push_back(flags);
    push_u64(out, delta.struct_hash);
    if (flags & 0x01u) push_u64(out, delta.base_hash);
    if (flags & 0x02u) push_u64(out, delta.target_hash);

    push_uleb(out, delta.changes.size());
    u32 prev_slot = 0;
    const size_t n = delta.changes.size();
    for (size_t i = 0; i < n;) {
        const auto& ch = delta.changes[i];
        if (i > 0 && ch.slot_id < prev_slot) {
            throw std::runtime_error("DLT3: changes must be sorted by slot_id ascending");
        }
        push_uleb(out, ch.slot_id - prev_slot);

        // Coalesce contiguous same-type runs (2+ consecutive slots) for nested structs/arrays:
        // RunBool (bit-packed), RunInt (zigzag varints), RunFloat (raw IEEE754 f64)
        bool b0 = false;
        if (is_simple_bool_ref(ch, b0)) {
            size_t run = 1;
            bool bt = false;
            while (i + run < n &&
                   delta.changes[i + run].slot_id == ch.slot_id + static_cast<u32>(run) &&
                   is_simple_bool_ref(delta.changes[i + run], bt)) {
                ++run;
            }
            if (run >= 2) {
                out.push_back(static_cast<u8>(Dlt3ValTag::RunBool));
                push_uleb(out, run);
                const size_t byte_cnt = (run + 7) / 8;
                const size_t base_off = out.size();
                out.resize(base_off + byte_cnt, 0);
                for (size_t k = 0; k < run; ++k) {
                    bool bv = false;
                    (void)is_simple_bool_ref(delta.changes[i + k], bv);
                    if (bv) out[base_off + (k >> 3)] |= static_cast<u8>(1u << (k & 7u));
                }
                prev_slot = ch.slot_id + static_cast<u32>(run - 1);
                i += run;
                continue;
            }
        } else if (ch.kind == ValueKind::Int) {
            size_t run = 1;
            while (i + run < n &&
                   delta.changes[i + run].slot_id == ch.slot_id + static_cast<u32>(run) &&
                   delta.changes[i + run].kind == ValueKind::Int) {
                ++run;
            }
            if (run >= 2) {
                out.push_back(static_cast<u8>(Dlt3ValTag::RunInt));
                push_uleb(out, run);
                for (size_t k = 0; k < run; ++k) {
                    push_uleb(out, zigzag_encode(delta.changes[i + k].int_val));
                }
                prev_slot = ch.slot_id + static_cast<u32>(run - 1);
                i += run;
                continue;
            }
        } else if (ch.kind == ValueKind::Float) {
            size_t run = 1;
            while (i + run < n &&
                   delta.changes[i + run].slot_id == ch.slot_id + static_cast<u32>(run) &&
                   delta.changes[i + run].kind == ValueKind::Float) {
                ++run;
            }
            if (run >= 2) {
                out.push_back(static_cast<u8>(Dlt3ValTag::RunFloat));
                push_uleb(out, run);
                for (size_t k = 0; k < run; ++k) {
                    push_u64(out, std::bit_cast<u64>(delta.changes[i + k].float_val));
                }
                prev_slot = ch.slot_id + static_cast<u32>(run - 1);
                i += run;
                continue;
            }
        }

        encode_single_leaf(out, ch);
        prev_slot = ch.slot_id;
        ++i;
    }

    if (flags & 0x04u) {
        push_uleb(out, delta.container_ops.size());
        for (const auto& cop : delta.container_ops) {
            push_uleb(out, cop.container_id);
            out.push_back(static_cast<u8>(cop.kind));
            if (cop.kind == ContainerDeltaKind::Truncate) {
                push_uleb(out, cop.new_count);
            } else if (cop.kind == ContainerDeltaKind::AppendBareLeaves) {
                push_uleb(out, cop.bare_items.size());
                for (const auto& item : cop.bare_items) {
                    encode_single_leaf(out, item);
                }
            } else if (cop.kind == ContainerDeltaKind::ReplaceEntries) {
                push_uleb(out, cop.replacement_entries.root_entries.size());
                for (u32 reid : cop.replacement_entries.root_entries) {
                    push_uleb(out, reid);
                }
                auto arena_bytes = encode_raw_arena(cop.replacement_entries);
                push_uleb(out, arena_bytes.size());
                out.insert(out.end(), arena_bytes.begin(), arena_bytes.end());
            }
        }
    }
    return out;
}

ValueDelta decode_value_delta(std::span<const u8> bytes) {
    if (bytes.size() < 13 || std::memcmp(bytes.data(), kValueDeltaMagic, 4) != 0) {
        throw std::runtime_error("DLT3: bad magic or truncated header");
    }
    size_t pos = 4;
    u8 flags = bytes[pos++];
    ValueDelta delta;
    delta.struct_hash = read_u64(bytes, pos); pos += 8;
    if (flags & 0x01u) {
        if (pos + 8 > bytes.size()) throw std::runtime_error("DLT3: truncated base_hash");
        delta.base_hash = read_u64(bytes, pos); pos += 8;
    }
    if (flags & 0x02u) {
        if (pos + 8 > bytes.size()) throw std::runtime_error("DLT3: truncated target_hash");
        delta.target_hash = read_u64(bytes, pos); pos += 8;
    }

    u64 count = read_uleb(bytes, pos);
    // Even bit-packed RunBool needs at least 1 bit per change (count <= remaining * 8)
    if (count > (bytes.size() - pos) * 8) {
        throw std::runtime_error("DLT3: change count exceeds buffer");
    }
    delta.changes.reserve(static_cast<size_t>(count));

    u32 cur_slot = 0;
    while (delta.changes.size() < count) {
        u64 sdelta = read_uleb(bytes, pos);
        if (sdelta > UINT32_MAX - cur_slot) throw std::runtime_error("DLT3: slot_id overflow");
        cur_slot += static_cast<u32>(sdelta);
        if (pos >= bytes.size()) throw std::runtime_error("DLT3: truncated value tag");
        auto tag = static_cast<Dlt3ValTag>(bytes[pos++]);

        if (tag == Dlt3ValTag::RunBool) {
            u64 run = read_uleb(bytes, pos);
            if (run == 0 || run > count - delta.changes.size() ||
                run - 1 > static_cast<u64>(UINT32_MAX - cur_slot)) {
                throw std::runtime_error("DLT3: invalid RunBool");
            }
            const u64 byte_cnt = (run + 7) / 8;
            if (byte_cnt > bytes.size() - pos) {
                throw std::runtime_error("DLT3: invalid RunBool");
            }
            for (u64 k = 0; k < run; ++k) {
                bool bv = ((bytes[pos + static_cast<size_t>(k >> 3)] >> (k & 7u)) & 1u) != 0;
                delta.changes.push_back(make_bool_entry(cur_slot + static_cast<u32>(k), bv));
            }
            pos += static_cast<size_t>(byte_cnt);
            cur_slot += static_cast<u32>(run - 1);
        } else if (tag == Dlt3ValTag::RunInt) {
            u64 run = read_uleb(bytes, pos);
            if (run == 0 || run > count - delta.changes.size() ||
                run - 1 > static_cast<u64>(UINT32_MAX - cur_slot) || run > bytes.size() - pos) {
                throw std::runtime_error("DLT3: invalid RunInt");
            }
            for (u64 k = 0; k < run; ++k) {
                ValueDeltaEntry e;
                e.slot_id = cur_slot + static_cast<u32>(k);
                e.kind = ValueKind::Int;
                e.int_val = zigzag_decode(read_uleb(bytes, pos));
                delta.changes.push_back(std::move(e));
            }
            cur_slot += static_cast<u32>(run - 1);
        } else if (tag == Dlt3ValTag::RunFloat) {
            u64 run = read_uleb(bytes, pos);
            if (run == 0 || run > count - delta.changes.size() ||
                run - 1 > static_cast<u64>(UINT32_MAX - cur_slot) ||
                run > (bytes.size() - pos) / 8) {
                throw std::runtime_error("DLT3: invalid RunFloat");
            }
            for (u64 k = 0; k < run; ++k) {
                ValueDeltaEntry e;
                e.slot_id = cur_slot + static_cast<u32>(k);
                e.kind = ValueKind::Float;
                e.float_val = std::bit_cast<double>(read_u64(bytes, pos));
                pos += 8;
                delta.changes.push_back(std::move(e));
            }
            cur_slot += static_cast<u32>(run - 1);
        } else {
            delta.changes.push_back(decode_single_leaf(bytes, pos, cur_slot, tag));
        }
    }

    if (flags & 0x04u) {
        u64 cop_cnt = read_uleb(bytes, pos);
        if (cop_cnt > (bytes.size() - pos) / 2) {
            throw std::runtime_error("DLT3: container_ops count exceeds buffer");
        }
        delta.container_ops.reserve(static_cast<size_t>(cop_cnt));
        for (u64 i = 0; i < cop_cnt; ++i) {
            ContainerDeltaOp cop;
            cop.container_id = static_cast<u32>(read_uleb(bytes, pos));
            if (pos >= bytes.size()) throw std::runtime_error("DLT3: truncated container_op kind");
            cop.kind = static_cast<ContainerDeltaKind>(bytes[pos++]);
            if (cop.kind == ContainerDeltaKind::Truncate) {
                cop.new_count = static_cast<u32>(read_uleb(bytes, pos));
            } else if (cop.kind == ContainerDeltaKind::AppendBareLeaves) {
                u64 icnt = read_uleb(bytes, pos);
                if (icnt > bytes.size() - pos) {
                    throw std::runtime_error("DLT3: append item count exceeds buffer");
                }
                cop.bare_items.reserve(static_cast<size_t>(icnt));
                for (u64 j = 0; j < icnt; ++j) {
                    if (pos >= bytes.size()) throw std::runtime_error("DLT3: truncated append item tag");
                    auto itag = static_cast<Dlt3ValTag>(bytes[pos++]);
                    cop.bare_items.push_back(decode_single_leaf(bytes, pos, 0, itag));
                }
            } else if (cop.kind == ContainerDeltaKind::ReplaceEntries) {
                u64 rcnt = read_uleb(bytes, pos);
                if (rcnt > bytes.size() - pos) {
                    throw std::runtime_error("DLT3: ReplaceEntries root count exceeds buffer");
                }
                std::vector<u32> roots;
                roots.reserve(static_cast<size_t>(rcnt));
                for (u64 j = 0; j < rcnt; ++j) {
                    roots.push_back(static_cast<u32>(read_uleb(bytes, pos)));
                }
                u64 blen = read_uleb(bytes, pos);
                if (blen > bytes.size() - pos) {
                    throw std::runtime_error("DLT3: truncated ReplaceEntries arena");
                }
                size_t sub_pos = 0;
                cop.replacement_entries = decode_raw_arena(
                    bytes.subspan(pos, static_cast<size_t>(blen)), sub_pos);
                cop.replacement_entries.root_entries = std::move(roots);
                pos += static_cast<size_t>(blen);
            } else {
                throw std::runtime_error("DLT3: unknown container_op kind");
            }
            delta.container_ops.push_back(std::move(cop));
        }
    }
    return delta;
}

}  // namespace vsl::wire
