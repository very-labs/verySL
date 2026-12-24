#include "vsl/model/hash.hpp"
#include "vsl/model/xxh3.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <vector>

namespace vsl {

namespace {

// Deterministic XXH3-64 domain-separated structured hasher (inline 256B stack buffer).
class Hasher {
public:
    explicit Hasher(u64 domain) : domain_(domain) {}

    void put_u8(u8 v) { append(&v, 1); }
    void put_u32(u32 v) { append(&v, 4); }
    void put_u64(u64 v) { append(&v, 8); }

    void put_str(std::string_view s) {
        put_u32(static_cast<u32>(s.size()));
        if (!s.empty()) append(s.data(), s.size());
    }

    u64 finish() const {
        if (!heap_.empty()) {
            return xxh3_64(heap_.data(), heap_.size(), domain_);
        }
        return xxh3_64(stack_, len_, domain_);
    }

private:
    void append(const void* data, size_t n) {
        if (heap_.empty() && len_ + n <= sizeof(stack_)) {
            std::memcpy(stack_ + len_, data, n);
            len_ += n;
            return;
        }
        if (heap_.empty()) {
            heap_.reserve(std::max<size_t>(512, len_ + n));
            heap_.insert(heap_.end(), stack_, stack_ + len_);
        }
        const auto* p = static_cast<const u8*>(data);
        heap_.insert(heap_.end(), p, p + n);
    }

    u64 domain_;
    u8 stack_[256];
    size_t len_ = 0;
    std::vector<u8> heap_;
};

constexpr u64 tag4(const char (&s)[5]) {
    return (static_cast<u64>(static_cast<u8>(s[0])) << 0) |
           (static_cast<u64>(static_cast<u8>(s[1])) << 8) |
           (static_cast<u64>(static_cast<u8>(s[2])) << 16) |
           (static_cast<u64>(static_cast<u8>(s[3])) << 24);
}

template<u64 Domain>
u64 null_hash() {
    static const u64 value = Hasher(Domain).finish();
    return value;
}

u64 hash_entry_memo(const Model& m, u32 eid, std::vector<u64>& eh, std::vector<u64>& ch);
u64 hash_container_memo(const Model& m, u32 cid, std::vector<u64>& eh, std::vector<u64>& ch);
u64 hash_mount_memo(const Model& m, u32 mid, std::vector<u64>& eh, std::vector<u64>& ch);

u64 hash_value_memo(const Model& m, u32 vid, std::vector<u64>& eh, std::vector<u64>& ch) {
    if (vid == kNullId) return null_hash<tag4("VAL0")>();
    const auto& v = m.values[vid];
    u8 bytes[1 + sizeof(u64)];
    bytes[0] = static_cast<u8>(v.kind);
    u64 bits = v.payload;
    switch (v.kind) {
        case ValueKind::Null:
        case ValueKind::NaN:
        case ValueKind::Inf:
        case ValueKind::NegInf:
            return xxh3_64(bytes, 1, tag4("VAL1"));
        case ValueKind::Int:
            break;
        case ValueKind::Float:
            if (std::bit_cast<double>(bits) == 0.0) bits = 0;
            break;
        case ValueKind::String: {
            Hasher h(tag4("VAL1"));
            h.put_u8(bytes[0]);
            h.put_str(m.str(static_cast<u32>(v.payload)));
            return h.finish();
        }
        case ValueKind::DataRef: {
            Hasher h(tag4("VAL1"));
            h.put_u8(bytes[0]);
            const u32 dr_id = static_cast<u32>(v.payload);
            if (dr_id != kNullId && dr_id < m.data_refs.size()) {
                const auto& d = m.data_refs[dr_id];
                h.put_str(m.str(d.locator));
                h.put_str(m.str(d.digest_algo));
                h.put_str(m.str(d.digest_hex));
                if (d.params) h.put_u64(hash_container_memo(m, d.params, eh, ch));
            }
            return h.finish();
        }
        case ValueKind::Ref:
        case ValueKind::Eval:
            bits = hash_ref(m, static_cast<u32>(v.payload));
            break;
        case ValueKind::Container:
            bits = hash_container_memo(m, static_cast<u32>(v.payload), eh, ch);
            break;
        case ValueKind::Mount:
            bits = hash_mount_memo(m, static_cast<u32>(v.payload), eh, ch);
            break;
        case ValueKind::Entry:
            bits = hash_entry_memo(m, static_cast<u32>(v.payload), eh, ch);
            break;
    }
    std::memcpy(bytes + 1, &bits, sizeof(bits));
    return xxh3_64(bytes, sizeof(bytes), tag4("VAL1"));
}

u64 hash_mount_memo(const Model& m, u32 mid, std::vector<u64>& eh, std::vector<u64>& ch) {
    if (mid == kNullId) return null_hash<tag4("MNT0")>();
    const auto& mr = m.mounts[mid];
    Hasher h(tag4("MNT1"));
    h.put_u8(mr.is_ref ? 1 : 0);
    h.put_u8(static_cast<u8>(mr.payload_kind));
    h.put_u64(hash_ref(m, mr.path));
    switch (mr.payload_kind) {
        case MountPayloadKind::None: break;
        case MountPayloadKind::Value: h.put_u64(hash_value_memo(m, mr.payload, eh, ch)); break;
        case MountPayloadKind::Container: h.put_u64(hash_container_memo(m, mr.payload, eh, ch)); break;
        case MountPayloadKind::Mount: h.put_u64(hash_mount_memo(m, mr.payload, eh, ch)); break;
    }
    return h.finish();
}

u64 hash_tail_memo(const Model& m, u32 tid, std::vector<u64>& eh, std::vector<u64>& ch) {
    if (tid == kNullId) return null_hash<tag4("TAL0")>();
    const auto& t = m.tails[tid];
    Hasher h(tag4("TAL1"));
    h.put_u8(static_cast<u8>(t.kind));
    switch (t.kind) {
        case TailKind::Typed:
            h.put_u64(hash_type(m, t.a));
            h.put_u64(hash_tail_memo(m, t.b, eh, ch));
            break;
        case TailKind::Bind:
        case TailKind::In:
        case TailKind::Bare:
            h.put_u64(hash_value_memo(m, t.a, eh, ch));
            break;
        case TailKind::Out:
            h.put_u32(t.b);
            for (u32 i = 0; i < t.b; ++i) {
                h.put_u64(hash_ref(m, m.chld[t.a + i]));
            }
            h.put_u64(hash_container_memo(m, t.c, eh, ch));
            break;
        case TailKind::InOut:
            h.put_u64(hash_ref(m, t.a));
            break;
        case TailKind::Body:
            h.put_u64(hash_container_memo(m, t.a, eh, ch));
            break;
    }
    return h.finish();
}

u64 hash_container_memo(const Model& m, u32 cid, std::vector<u64>& eh, std::vector<u64>& ch) {
    if (cid == kNullId) return null_hash<tag4("CNT0")>();
    if (cid < ch.size() && ch[cid] != 0) return ch[cid];
    const auto& c = m.containers[cid];
    Hasher h(tag4("CNT1"));
    h.put_u8(static_cast<u8>(c.kind));
    h.put_u8(static_cast<u8>(c.role));
    h.put_u32(c.entries_cnt);
    for (u32 i = 0; i < c.entries_cnt; ++i) {
        h.put_u64(hash_entry_memo(m, m.chld[c.entries_off + i], eh, ch));
    }
    u64 res = h.finish();
    if (res == 0) res = 1;
    if (cid < ch.size()) ch[cid] = res;
    return res;
}

u64 hash_entry_memo(const Model& m, u32 eid, std::vector<u64>& eh, std::vector<u64>& ch) {
    if (eid == kNullId) return null_hash<tag4("ENT0")>();
    if (eid < eh.size() && eh[eid] != 0) return eh[eid];
    const auto& e = m.entries[eid];
    Hasher h(tag4("ENT1"));
    h.put_u64(hash_ref(m, e.head));
    h.put_u32(e.typeargs_cnt);
    for (u32 i = 0; i < e.typeargs_cnt; ++i) {
        h.put_u64(hash_type(m, m.chld[e.typeargs_off + i]));
    }
    h.put_u64(hash_container_memo(m, e.params, eh, ch));
    h.put_u64(hash_tail_memo(m, e.tail, eh, ch));
    h.put_u32(e.mounts_cnt);
    for (u32 i = 0; i < e.mounts_cnt; ++i) {
        h.put_u64(hash_mount_memo(m, m.chld[e.mounts_off + i], eh, ch));
    }
    u64 res = h.finish();
    if (res == 0) res = 1;
    if (eid < eh.size()) eh[eid] = res;
    return res;
}

}  // namespace

u64 hash_ref(const Model& m, u32 ref_id) {
    if (ref_id == kNullId) return null_hash<tag4("REF0")>();
    const auto& r = m.refs[ref_id];
    Hasher h(tag4("REF1"));
    h.put_u8(static_cast<u8>(r.scope));
    h.put_u32(r.up_levels);
    h.put_u32(r.parts_cnt);
    for (u32 i = 0; i < r.parts_cnt; ++i) {
        const auto& p = m.parts[m.chld[r.parts_off + i]];
        h.put_u8(static_cast<u8>(p.sep));
        h.put_u8(p.quoted ? 1 : 0);
        h.put_str(m.str(p.name));
        h.put_u32(p.ordinal);
    }
    return h.finish();
}

u64 hash_type(const Model& m, u32 type_id) {
    if (type_id == kNullId) return null_hash<tag4("TYP0")>();
    const auto& t = m.types[type_id];
    Hasher h(tag4("TYP1"));
    h.put_u8(static_cast<u8>(t.kind));
    switch (t.kind) {
        case TypeKind::Named:
            h.put_u64(hash_ref(m, t.a));
            break;
        case TypeKind::Seq:
            h.put_u64(hash_type(m, t.a));
            h.put_u32(t.b);
            break;
        case TypeKind::Apply:
            h.put_u64(hash_type(m, t.a));
            h.put_u32(t.c);
            for (u32 i = 0; i < t.c; ++i) h.put_u64(hash_type(m, m.chld[t.b + i]));
            break;
        case TypeKind::Columns:
            h.put_u64(hash_type(m, t.a));
            h.put_u32(t.c);
            for (u32 i = 0; i < t.c; ++i) h.put_str(m.str(m.chld[t.b + i]));
            break;
        case TypeKind::Function:
            h.put_u32(t.b);
            for (u32 i = 0; i < t.b; ++i) h.put_u64(hash_type(m, m.chld[t.a + i]));
            h.put_u64(hash_type(m, t.c));
            break;
    }
    return h.finish();
}

u64 hash_value(const Model& m, u32 val_id) {
    std::vector<u64> eh, ch;
    return hash_value_memo(m, val_id, eh, ch);
}

u64 hash_mount(const Model& m, u32 mount_id) {
    std::vector<u64> eh, ch;
    return hash_mount_memo(m, mount_id, eh, ch);
}

u64 hash_mounts(const Model& m, u32 off, u32 cnt) {
    std::vector<u64> eh, ch;
    Hasher h(tag4("MNTS"));
    h.put_u32(cnt);
    for (u32 i = 0; i < cnt; ++i) {
        h.put_u64(hash_mount_memo(m, m.chld[off + i], eh, ch));
    }
    return h.finish();
}

u64 hash_tail(const Model& m, u32 tail_id) {
    std::vector<u64> eh, ch;
    return hash_tail_memo(m, tail_id, eh, ch);
}

u64 hash_container(const Model& m, u32 cont_id) {
    std::vector<u64> eh, ch;
    return hash_container_memo(m, cont_id, eh, ch);
}

u64 hash_entry(const Model& m, u32 entry_id) {
    std::vector<u64> eh, ch;
    return hash_entry_memo(m, entry_id, eh, ch);
}

HashTable compute_hashes(const Model& m) {
    HashTable tbl;
    tbl.entry_hashes.assign(m.entries.size(), 0);
    tbl.container_hashes.assign(m.containers.size(), 0);

    Hasher h(tag4("DOC1"));
    h.put_u64(hash_ref(m, m.package_ref));
    h.put_u32(m.package_mounts_cnt);
    for (u32 i = 0; i < m.package_mounts_cnt; ++i) {
        h.put_u64(hash_mount_memo(m, m.chld[m.package_mounts_off + i],
                                  tbl.entry_hashes, tbl.container_hashes));
    }
    h.put_u32(static_cast<u32>(m.usings.size()));
    for (const auto& u : m.usings) {
        h.put_u64(hash_ref(m, u.ref));
        h.put_u32(u.mounts_cnt);
        for (u32 j = 0; j < u.mounts_cnt; ++j) {
            h.put_u64(hash_mount_memo(m, m.chld[u.mounts_off + j],
                                      tbl.entry_hashes, tbl.container_hashes));
        }
    }
    h.put_u32(static_cast<u32>(m.root_entries.size()));
    for (u32 eid : m.root_entries) {
        h.put_u64(hash_entry_memo(m, eid, tbl.entry_hashes, tbl.container_hashes));
    }
    if (!m.metadata_decls.empty()) {
        h.put_u32(tag4("META"));
        h.put_u32(static_cast<u32>(m.metadata_decls.size()));
        for (u32 id : m.metadata_decls) h.put_u64(hash_entry_memo(m, id, tbl.entry_hashes, tbl.container_hashes));
    }
    tbl.model_hash = h.finish();
    return tbl;
}

u64 hash_model(const Model& m) {
    return compute_hashes(m).model_hash;
}

bool hash_model_with_roots(const Model& m, const std::vector<u64>& root_hashes, u64& out_hash) {
    if (root_hashes.size() != m.root_entries.size()) return false;
    std::vector<u64> eh(m.entries.size(), 0);
    std::vector<u64> ch(m.containers.size(), 0);
    Hasher h(tag4("DOC1"));
    h.put_u64(hash_ref(m, m.package_ref));
    h.put_u32(m.package_mounts_cnt);
    for (u32 i = 0; i < m.package_mounts_cnt; ++i) {
        h.put_u64(hash_mount_memo(m, m.chld[m.package_mounts_off + i], eh, ch));
    }
    h.put_u32(static_cast<u32>(m.usings.size()));
    for (const auto& u : m.usings) {
        h.put_u64(hash_ref(m, u.ref));
        h.put_u32(u.mounts_cnt);
        for (u32 j = 0; j < u.mounts_cnt; ++j) {
            h.put_u64(hash_mount_memo(m, m.chld[u.mounts_off + j], eh, ch));
        }
    }
    h.put_u32(static_cast<u32>(m.root_entries.size()));
    for (u64 rh : root_hashes) h.put_u64(rh);
    if (!m.metadata_decls.empty()) {
        h.put_u32(tag4("META"));
        h.put_u32(static_cast<u32>(m.metadata_decls.size()));
        for (u32 id : m.metadata_decls) h.put_u64(hash_entry_memo(m, id, eh, ch));
    }
    out_hash = h.finish();
    return true;
}

}  // namespace vsl
