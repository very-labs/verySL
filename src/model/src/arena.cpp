#include "vsl/model/arena.hpp"

#include "vsl/model/hash.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <functional>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace vsl {

namespace {

// A corrupted arena can contain a cycle (an entry whose container contains the
// entry again), and the clone helpers recurse without bound — the process died
// from stack exhaustion rather than reporting a bad patch. Every recursive clone
// increments this and refuses past a depth no legitimate document reaches.
thread_local u32 g_clone_depth = 0;

struct CloneDepthGuard {
    CloneDepthGuard() {
        if (++g_clone_depth > 8192) {
            --g_clone_depth;
            throw std::runtime_error("clone: payload arena is cyclic or too deep");
        }
    }
    ~CloneDepthGuard() { --g_clone_depth; }
};

}  // namespace



namespace {

bool is_bare_ident(std::string_view s) {
    if (s.empty()) return false;
    auto is_alpha = [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
    };
    auto is_alnum = [&](char c) {
        return is_alpha(c) || (c >= '0' && c <= '9');
    };
    if (!is_alpha(s[0])) return false;
    for (size_t i = 1; i < s.size(); ++i) {
        if (!is_alnum(s[i])) return false;
    }
    return true;
}

std::string format_name(std::string_view name, bool quoted) {
    if (!quoted && is_bare_ident(name)) {
        return std::string(name);
    }
    std::string out;
    out.reserve(name.size() + 2);
    out.push_back('`');
    for (char c : name) {
        if (c == '`') out.push_back('`');
        out.push_back(c);
    }
    out.push_back('`');
    return out;
}

}  // namespace

size_t SpanTable::storage_bytes() const {
    return sizeof(Span)*(rows_.capacity()+bases_.capacity()+overflow_.capacity()) + sizeof(u32)*codes_.capacity();
}

void SpanTable::pack() {
    if (!codes_.empty()) return;
    if (rows_.size() < block) {
        rows_.shrink_to_fit();
        return;
    }
    SpanTable next;
    next.codes_.reserve(rows_.size());
    next.bases_.reserve((rows_.size()+block-1)/block);
    for (size_t i=0; i<rows_.size(); i+=block) {
        const auto end = std::min(i+block, rows_.size());
        Span base = rows_[i];
        for (size_t j=i; j<end; ++j) {
            base.offset = std::min(base.offset, rows_[j].offset);
            base.line = std::min(base.line, rows_[j].line);
        }
        next.bases_.push_back(base);
        for (size_t j=i; j<end; ++j) {
            auto s = rows_[j];
            const auto off = s.offset-base.offset, line = s.line-base.line;
            if (s.file == base.file && off < 4096 && line < 128 && s.length < 4096) {
                next.codes_.push_back(off | (line<<12) | (s.length<<19));
            } else {
                if (next.overflow_.size() >= 0x80000000u) return;
                next.codes_.push_back(0x80000000u | static_cast<u32>(next.overflow_.size()));
                next.overflow_.push_back(s);
            }
        }
    }
    if (next.storage_bytes() < rows_.size() * sizeof(Span)) *this = std::move(next);
    else rows_.shrink_to_fit();
}

Span SpanTable::operator[](size_t i) const {
    if (codes_.empty()) return rows_[i];
    const u32 code = codes_[i];
    if (code >> 31) return overflow_[code & 0x7fffffffu];
    auto s = bases_[i/block];
    s.offset += code & 4095;
    s.line += (code>>12) & 127;
    s.length = code>>19;
    return s;
}

void SpanTable::unpack() {
    if (codes_.empty()) return;
    SpanTable next;
    next.rows_.reserve(size());
    const SpanTable& packed = *this;
    for (size_t i=0; i<size(); ++i) next.rows_.push_back(packed[i]);
    *this = std::move(next);
}

void Model::trim_storage() {
    spans.pack();
    strings.shrink_to_fit();
    source.shrink_to_fit();
    files.shrink_to_fit();
    usings.shrink_to_fit();
    root_entries.shrink_to_fit();
    metadata_decls.shrink_to_fit();
    parts.shrink_to_fit();
    refs.shrink_to_fit();
    types.shrink_to_fit();
    values.shrink_to_fit();
    tails.shrink_to_fit();
    mounts.shrink_to_fit();
    containers.shrink_to_fit();
    entries.shrink_to_fit();
    chld.shrink_to_fit();
}

void StringTable::emplace_back(std::string_view s) {
    if (s.size() > UINT32_MAX-bytes_.size() || ends_.size() >= UINT32_MAX)
        throw std::length_error("string table exceeds 32-bit capacity");
    const auto start = bytes_.size();
    bytes_.append(s);
    try { ends_.push_back(static_cast<u32>(bytes_.size())); }
    catch (...) { bytes_.resize(start); throw; }
}

Model::Model() {
    strings.emplace_back("");
    files.emplace_back();  // index 0 = unnamed document
    spans.emplace_back();
    parts.emplace_back();
    refs.emplace_back();
    types.emplace_back();
    values.emplace_back();
    data_refs.emplace_back();
    tails.emplace_back();
    mounts.emplace_back();
    containers.emplace_back();
    entries.emplace_back();
}

size_t Model::string_slot(std::string_view s) const {
    const size_t mask = str_index_.size()-1;
    auto slot = std::hash<std::string_view>{}(s) & mask;
    while (str_index_[slot] && strings[str_index_[slot]] != s) slot = (slot+1) & mask;
    return slot;
}

u32 Model::intern_string(std::string_view s) {
    if (strings.empty()) {
        strings.emplace_back("");
        str_index_.clear();
    }
    if (s.empty()) return 0;
    if (strings.size()*4 > str_index_.size()*3) rebuild_str_index();
    const auto slot = string_slot(s);
    if (str_index_[slot]) return str_index_[slot];
    u32 id = static_cast<u32>(strings.size());
    strings.emplace_back(s);
    str_index_[slot] = id;
    return id;
}

void Model::rebuild_str_index() {
    str_index_.assign(std::bit_ceil(std::max<size_t>(8, (4*strings.size()+2)/3)), 0);
    for (u32 i = 1; i < strings.size(); ++i) {
        auto& slot = str_index_[string_slot(strings[i])];
        if (!slot) slot = i;
    }
}

u32 Model::intern_file(std::string_view path) {
    for (size_t i = 0; i < files.size(); ++i) {
        if (files[i] == path) return static_cast<u32>(i);
    }
    files.emplace_back(path);
    return static_cast<u32>(files.size() - 1);
}

std::string_view Model::file_name(u32 file_index) const {
    if (file_index >= files.size()) return {};
    return files[file_index];
}

std::string_view Model::str(u32 id) const {
    if (id >= strings.size()) return {};
    return strings[id];
}

u32 Model::add_span(const Span& sp) {
    u32 id = static_cast<u32>(spans.size());
    spans.push_back(sp);
    return id;
}

u32 Model::add_part(const PartRec& p) {
    u32 id = static_cast<u32>(parts.size());
    parts.push_back(p);
    return id;
}

u32 Model::add_ref(const RefRec& r) {
    u32 id = static_cast<u32>(refs.size());
    refs.push_back(r);
    return id;
}

u32 Model::add_type(const TypeRec& t) {
    u32 id = static_cast<u32>(types.size());
    types.push_back(t);
    return id;
}

u32 Model::add_data_ref(const DataRefRec& d) {
    u32 id = static_cast<u32>(data_refs.size());
    data_refs.push_back(d);
    return id;
}

u32 Model::add_value(const ValueRec& v) {
    u32 id = static_cast<u32>(values.size());
    values.push_back(v);
    return id;
}

u32 Model::add_tail(const TailRec& t) {
    u32 id = static_cast<u32>(tails.size());
    tails.push_back(t);
    return id;
}

u32 Model::add_mount(const MountRec& m) {
    u32 id = static_cast<u32>(mounts.size());
    mounts.push_back(m);
    return id;
}

u32 Model::add_container(const ContainerRec& c) {
    u32 id = static_cast<u32>(containers.size());
    containers.push_back(c);
    return id;
}

u32 Model::add_entry(const EntryRec& e) {
    u32 id = static_cast<u32>(entries.size());
    entries.push_back(e);
    return id;
}

u32 Model::reserve_entry() {
    u32 id = static_cast<u32>(entries.size());
    entries.emplace_back();
    return id;
}

u32 Model::reserve_container() {
    u32 id = static_cast<u32>(containers.size());
    containers.emplace_back();
    return id;
}

std::pair<u32, u32> Model::push_chld(const std::vector<u32>& ids) {
    if (ids.empty()) return {0u, 0u};
    u32 off = static_cast<u32>(chld.size());
    chld.insert(chld.end(), ids.begin(), ids.end());
    return {off, static_cast<u32>(ids.size())};
}

std::optional<std::string_view> Model::ref_simple_name(u32 ref_id) const {
    if (ref_id == kNullId || ref_id >= refs.size()) return std::nullopt;
    const auto& r = refs[ref_id];
    if (r.scope != RefScope::None || r.parts_cnt != 1) return std::nullopt;
    const auto& p = parts[chld[r.parts_off]];
    if (p.quoted || p.ordinal != kNoOrdinal) return std::nullopt;
    const std::string_view nm = str(p.name);
    if (nm.empty()) return std::nullopt;
    return nm;
}

std::string Model::format_part(const PartRec& part) const {
    if (part.ordinal != kNoOrdinal) return "#" + std::to_string(part.ordinal);
    return format_name(str(part.name), part.quoted);
}

std::string Model::format_ref(u32 ref_id) const {
    if (ref_id == kNullId || ref_id >= refs.size()) return {};
    const auto& r = refs[ref_id];
    std::string out;
    switch (r.scope) {
        case RefScope::None: break;
        case RefScope::Abs: out += "/"; break;
        case RefScope::Self: out += "."; break;
        case RefScope::Outer: out += ".."; break;
        case RefScope::RelSelf: out += "./"; break;
        case RefScope::RelParent:
            for (u32 i = 0; i < (r.up_levels ? r.up_levels : 1u); ++i) out += "../";
            break;
    }
    for (u32 i = 0; i < r.parts_cnt; ++i) {
        u32 pid = chld[r.parts_off + i];
        const auto& p = parts[pid];
        if (i > 0) {
            out.push_back(p.sep == PartSep::Slash ? '/' : '.');
        }
        std::string_view nm = str(p.name);
        if (!p.quoted && !nm.empty() && r.parts_cnt == 1 && r.scope == RefScope::None &&
            p.ordinal == kNoOrdinal && nm.find_first_not_of("0123456789") == std::string_view::npos) {
            out += nm;
        } else {
            out += format_part(p);
        }
    }
    return out;
}

// ---------------------------------------------------------------------------
// Deep cloning across Models (used by Patch application)
// ---------------------------------------------------------------------------

namespace {
u32 copy_span(const Model& src, Model& dst, u32 span_id) {
    if (span_id == 0 || span_id >= src.spans.size()) return 0;
    Span sp = src.spans[span_id];
    if (&src != &dst && sp.file != 0 && sp.file < src.files.size()) {
        sp.file = dst.intern_file(src.files[sp.file]);
    }
    return dst.add_span(sp);
}
}  // namespace

u32 Model::clone_ref_from(const Model& src, u32 src_id) {
    const CloneDepthGuard depth_guard;
    // Out-of-range source ids must not index the arena: a corrupted patch used to
    // read past the buffer here. Clone helpers are the single choke point, so the
    // check lives here rather than being enumerated per call site.
    if (src_id != kNullId && src_id >= src.refs.size()) {
        throw std::runtime_error("clone: refs id out of range");
    }
    if (src_id == kNullId) return kNullId;
    const RefRec r = src.refs[src_id];
    std::vector<u32> pids;
    pids.reserve(r.parts_cnt);
    for (u32 i = 0; i < r.parts_cnt; ++i) {
        const PartRec p = src.parts[src.chld[r.parts_off + i]];
        PartRec np = p;
        np.name = intern_string(src.str(p.name));
        pids.push_back(add_part(np));
    }
    auto [off, cnt] = push_chld(pids);
    RefRec nr;
    nr.scope = r.scope;
    nr.parts_off = off;
    nr.parts_cnt = cnt;
    nr.up_levels = r.up_levels;
    nr.span = copy_span(src, *this, r.span);
    return add_ref(nr);
}

u32 Model::clone_type_from(const Model& src, u32 src_id) {
    if (clone_interner && src_id != kNullId) {
        if (src_id >= src.types.size()) throw std::runtime_error("clone: types id out of range");
        const u64 h = hash_type(src, src_id);
        auto it = clone_interner->types.find(h);
        if (it != clone_interner->types.end()) return it->second;
        const u32 made = clone_type_from_raw(src, src_id);
        clone_interner->types.emplace(h, made);
        return made;
    }
    return clone_type_from_raw(src, src_id);
}

u32 Model::clone_type_from_raw(const Model& src, u32 src_id) {
    const CloneDepthGuard depth_guard;
    // Out-of-range source ids must not index the arena: a corrupted patch used to
    // read past the buffer here. Clone helpers are the single choke point, so the
    // check lives here rather than being enumerated per call site.
    if (src_id != kNullId && src_id >= src.types.size()) {
        throw std::runtime_error("clone: types id out of range");
    }
    if (src_id == kNullId) return kNullId;
    const TypeRec t = src.types[src_id];
    TypeRec nt;
    nt.kind = t.kind;
    switch (t.kind) {
        case TypeKind::Named:
            nt.a = clone_ref_from(src, t.a);
            break;
        case TypeKind::Seq:
            nt.a = clone_type_from(src, t.a);
            nt.b = t.b;
            break;
        case TypeKind::Apply: {
            nt.a = clone_type_from(src, t.a);
            std::vector<u32> args;
            args.reserve(t.c);
            for (u32 i = 0; i < t.c; ++i) {
                args.push_back(clone_type_from(src, src.chld[t.b + i]));
            }
            auto [off, cnt] = push_chld(args);
            nt.b = off;
            nt.c = cnt;
            break;
        }
        case TypeKind::Columns: {
            nt.a = clone_type_from(src, t.a);
            std::vector<u32> names;
            names.reserve(t.c);
            for (u32 i = 0; i < t.c; ++i) {
                names.push_back(intern_string(src.str(src.chld[t.b + i])));
            }
            auto [off, cnt] = push_chld(names);
            nt.b = off;
            nt.c = cnt;
            break;
        }
        case TypeKind::Function: {
            std::vector<u32> params;
            params.reserve(t.b);
            for (u32 i = 0; i < t.b; ++i) {
                params.push_back(clone_type_from(src, src.chld[t.a + i]));
            }
            auto [off, cnt] = push_chld(params);
            nt.a = off;
            nt.b = cnt;
            nt.c = clone_type_from(src, t.c);
            break;
        }
    }
    nt.span = copy_span(src, *this, t.span);
    return add_type(nt);
}

u32 Model::clone_value_from(const Model& src, u32 src_id) {
    if (clone_interner && src_id != kNullId) {
        if (src_id >= src.values.size()) throw std::runtime_error("clone: values id out of range");
        const u64 h = hash_value(src, src_id);
        auto it = clone_interner->values.find(h);
        if (it != clone_interner->values.end()) return it->second;
        const u32 made = clone_value_from_raw(src, src_id);
        clone_interner->values.emplace(h, made);
        return made;
    }
    return clone_value_from_raw(src, src_id);
}

u32 Model::clone_data_ref_from(const Model& src, u32 src_id) {
    if (src_id == kNullId || src_id >= src.data_refs.size()) return kNullId;
    const auto& d = src.data_refs[src_id];
    DataRefRec nd;
    nd.locator = d.locator ? intern_string(src.str(d.locator)) : 0;
    nd.params = d.params ? clone_container_from(src, d.params) : 0;
    nd.digest_algo = d.digest_algo ? intern_string(src.str(d.digest_algo)) : 0;
    nd.digest_hex = d.digest_hex ? intern_string(src.str(d.digest_hex)) : 0;
    nd.span = kNullId;
    return add_data_ref(nd);
}

bool Model::eq_data_ref(u32 a, const Model& o, u32 b) const {
    if (a == kNullId || b == kNullId) return a == b;
    if (a >= data_refs.size() || b >= o.data_refs.size()) return false;
    const auto& da = data_refs[a];
    const auto& db = o.data_refs[b];
    if (str(da.locator) != o.str(db.locator)) return false;
    if (str(da.digest_algo) != o.str(db.digest_algo)) return false;
    if (str(da.digest_hex) != o.str(db.digest_hex)) return false;
    if ((da.params == 0) != (db.params == 0)) return false;
    if (da.params && !eq_container(da.params, o, db.params)) return false;
    return true;
}

u32 Model::clone_value_from_raw(const Model& src, u32 src_id) {
    const CloneDepthGuard depth_guard;
    // Out-of-range source ids must not index the arena: a corrupted patch used to
    // read past the buffer here. Clone helpers are the single choke point, so the
    // check lives here rather than being enumerated per call site.
    if (src_id != kNullId && src_id >= src.values.size()) {
        throw std::runtime_error("clone: values id out of range");
    }
    if (src_id == kNullId) return kNullId;
    const ValueRec v = src.values[src_id];
    ValueRec nv;
    nv.kind = v.kind;
    switch (v.kind) {
        case ValueKind::Null:
        case ValueKind::Int:
        case ValueKind::Float:
        case ValueKind::NaN:
        case ValueKind::Inf:
        case ValueKind::NegInf:
            nv.payload = v.payload;
            break;
        case ValueKind::String:
            nv.payload = intern_string(src.str(static_cast<u32>(v.payload)));
            break;
        case ValueKind::DataRef:
            nv.payload = clone_data_ref_from(src, static_cast<u32>(v.payload));
            break;
        case ValueKind::Ref:
        case ValueKind::Eval:
            nv.payload = clone_ref_from(src, static_cast<u32>(v.payload));
            break;
        case ValueKind::Container:
            nv.payload = clone_container_from(src, static_cast<u32>(v.payload));
            break;
        case ValueKind::Mount:
            nv.payload = clone_mount_from(src, static_cast<u32>(v.payload));
            break;
        case ValueKind::Entry:
            nv.payload = clone_entry_from(src, static_cast<u32>(v.payload));
            break;
    }
    nv.span = copy_span(src, *this, v.span);
    return add_value(nv);
}

u32 Model::clone_tail_from(const Model& src, u32 src_id) {
    if (clone_interner && src_id != kNullId) {
        if (src_id >= src.tails.size()) throw std::runtime_error("clone: tails id out of range");
        const u64 h = hash_tail(src, src_id);
        auto it = clone_interner->tails.find(h);
        if (it != clone_interner->tails.end()) return it->second;
        const u32 made = clone_tail_from_raw(src, src_id);
        clone_interner->tails.emplace(h, made);
        return made;
    }
    return clone_tail_from_raw(src, src_id);
}

u32 Model::clone_tail_from_raw(const Model& src, u32 src_id) {
    const CloneDepthGuard depth_guard;
    // Out-of-range source ids must not index the arena: a corrupted patch used to
    // read past the buffer here. Clone helpers are the single choke point, so the
    // check lives here rather than being enumerated per call site.
    if (src_id != kNullId && src_id >= src.tails.size()) {
        throw std::runtime_error("clone: tails id out of range");
    }
    if (src_id == kNullId) return kNullId;
    const TailRec t = src.tails[src_id];
    TailRec nt;
    nt.kind = t.kind;
    switch (t.kind) {
        case TailKind::Typed:
            nt.a = clone_type_from(src, t.a);
            nt.b = clone_tail_from(src, t.b);
            break;
        case TailKind::Bind:
        case TailKind::In:
        case TailKind::Bare:
            nt.a = clone_value_from(src, t.a);
            break;
        case TailKind::Out: {
            std::vector<u32> tgts;
            tgts.reserve(t.b);
            for (u32 i = 0; i < t.b; ++i) {
                tgts.push_back(clone_ref_from(src, src.chld[t.a + i]));
            }
            auto [off, cnt] = push_chld(tgts);
            nt.a = off;
            nt.b = cnt;
            nt.c = clone_container_from(src, t.c);
            break;
        }
        case TailKind::InOut:
            nt.a = clone_ref_from(src, t.a);
            break;
        case TailKind::Body:
            nt.a = clone_container_from(src, t.a);
            break;
    }
    nt.span = copy_span(src, *this, t.span);
    return add_tail(nt);
}

u32 Model::clone_mount_from(const Model& src, u32 src_id) {
    const CloneDepthGuard depth_guard;
    // Out-of-range source ids must not index the arena: a corrupted patch used to
    // read past the buffer here. Clone helpers are the single choke point, so the
    // check lives here rather than being enumerated per call site.
    if (src_id != kNullId && src_id >= src.mounts.size()) {
        throw std::runtime_error("clone: mounts id out of range");
    }
    if (src_id == kNullId) return kNullId;
    const MountRec m = src.mounts[src_id];
    MountRec nm;
    nm.is_ref = m.is_ref;
    nm.payload_kind = m.payload_kind;
    nm.path = clone_ref_from(src, m.path);
    switch (m.payload_kind) {
        case MountPayloadKind::None: break;
        case MountPayloadKind::Value: nm.payload = clone_value_from(src, m.payload); break;
        case MountPayloadKind::Container: nm.payload = clone_container_from(src, m.payload); break;
        case MountPayloadKind::Mount: nm.payload = clone_mount_from(src, m.payload); break;
    }
    nm.span = copy_span(src, *this, m.span);
    return add_mount(nm);
}

u32 Model::clone_container_from(const Model& src, u32 src_id) {
    const CloneDepthGuard depth_guard;
    // Out-of-range source ids must not index the arena: a corrupted patch used to
    // read past the buffer here. Clone helpers are the single choke point, so the
    // check lives here rather than being enumerated per call site.
    if (src_id != kNullId && src_id >= src.containers.size()) {
        throw std::runtime_error("clone: containers id out of range");
    }
    if (src_id == kNullId) return kNullId;
    const ContainerRec c = src.containers[src_id];
    u32 cid = reserve_container();
    std::vector<u32> eids;
    eids.reserve(c.entries_cnt);
    for (u32 i = 0; i < c.entries_cnt; ++i) {
        eids.push_back(clone_entry_from(src, src.chld[c.entries_off + i]));
    }
    auto [off, cnt] = push_chld(eids);
    containers[cid].kind = c.kind;
    containers[cid].role = c.role;
    containers[cid].entries_off = off;
    containers[cid].entries_cnt = cnt;
    containers[cid].span = copy_span(src, *this, c.span);
    return cid;
}

u32 Model::clone_entry_from(const Model& src, u32 src_id) {
    const CloneDepthGuard depth_guard;
    // Out-of-range source ids must not index the arena: a corrupted patch used to
    // read past the buffer here. Clone helpers are the single choke point, so the
    // check lives here rather than being enumerated per call site.
    if (src_id != kNullId && src_id >= src.entries.size()) {
        throw std::runtime_error("clone: entries id out of range");
    }
    if (src_id == kNullId) return kNullId;
    const EntryRec e = src.entries[src_id];
    u32 eid = reserve_entry();
    u32 head = clone_ref_from(src, e.head);
    std::vector<u32> targs;
    targs.reserve(e.typeargs_cnt);
    for (u32 i = 0; i < e.typeargs_cnt; ++i) {
        targs.push_back(clone_type_from(src, src.chld[e.typeargs_off + i]));
    }
    auto [toff, tcnt] = push_chld(targs);
    u32 params = clone_container_from(src, e.params);
    u32 tail = clone_tail_from(src, e.tail);
    std::vector<u32> mids;
    mids.reserve(e.mounts_cnt);
    for (u32 i = 0; i < e.mounts_cnt; ++i) {
        mids.push_back(clone_mount_from(src, src.chld[e.mounts_off + i]));
    }
    auto [moff, mcnt] = push_chld(mids);
    entries[eid].head = head;
    entries[eid].typeargs_off = toff;
    entries[eid].typeargs_cnt = tcnt;
    entries[eid].params = params;
    entries[eid].tail = tail;
    entries[eid].mounts_off = moff;
    entries[eid].mounts_cnt = mcnt;
    entries[eid].span = copy_span(src, *this, e.span);
    return eid;
}

u32 Model::clone_entry_shell_from(const Model& src, u32 src_id) {
    const CloneDepthGuard depth_guard;
    // Out-of-range source ids must not index the arena: a corrupted patch used to
    // read past the buffer here. Clone helpers are the single choke point, so the
    // check lives here rather than being enumerated per call site.
    if (src_id != kNullId && src_id >= src.entries.size()) {
        throw std::runtime_error("clone: entries id out of range");
    }
    if (src_id == kNullId) return kNullId;
    const EntryRec e = src.entries[src_id];
    u32 eid = reserve_entry();
    u32 head = clone_ref_from(src, e.head);
    std::vector<u32> targs;
    targs.reserve(e.typeargs_cnt);
    for (u32 i = 0; i < e.typeargs_cnt; ++i) {
        targs.push_back(clone_type_from(src, src.chld[e.typeargs_off + i]));
    }
    auto [toff, tcnt] = push_chld(targs);
    u32 params = clone_container_from(src, e.params);
    std::vector<u32> mids;
    mids.reserve(e.mounts_cnt);
    for (u32 i = 0; i < e.mounts_cnt; ++i) {
        mids.push_back(clone_mount_from(src, src.chld[e.mounts_off + i]));
    }
    auto [moff, mcnt] = push_chld(mids);
    entries[eid].head = head;
    entries[eid].typeargs_off = toff;
    entries[eid].typeargs_cnt = tcnt;
    entries[eid].params = params;
    entries[eid].tail = kNullId;  // supplied by the base at apply time
    entries[eid].mounts_off = moff;
    entries[eid].mounts_cnt = mcnt;
    entries[eid].span = copy_span(src, *this, e.span);
    return eid;
}

Model Model::compact() const {
    Model out;
    out.source = source;
    out.files = files;
    out.package_ref = out.clone_ref_from(*this, package_ref);
    std::vector<u32> pms;
    pms.reserve(package_mounts_cnt);
    for (u32 i = 0; i < package_mounts_cnt; ++i) {
        pms.push_back(out.clone_mount_from(*this, chld[package_mounts_off + i]));
    }
    auto [poff, pcnt] = out.push_chld(pms);
    out.package_mounts_off = poff;
    out.package_mounts_cnt = pcnt;
    out.usings.reserve(usings.size());
    for (const auto& u : usings) {
        UsingRec nu;
        nu.ref = out.clone_ref_from(*this, u.ref);
        std::vector<u32> ms;
        ms.reserve(u.mounts_cnt);
        for (u32 i = 0; i < u.mounts_cnt; ++i) {
            ms.push_back(out.clone_mount_from(*this, chld[u.mounts_off + i]));
        }
        auto [mo, mc] = out.push_chld(ms);
        nu.mounts_off = mo;
        nu.mounts_cnt = mc;
        out.usings.push_back(nu);
    }
    out.root_entries.reserve(root_entries.size());
    for (u32 eid : root_entries) out.root_entries.push_back(out.clone_entry_from(*this, eid));
    out.replace_metadata_from(*this);
    return out;
}

// ---------------------------------------------------------------------------
// Structural equality (span-free)
// ---------------------------------------------------------------------------

bool Model::eq_ref(u32 a, const Model& o, u32 b) const {
    if (a == kNullId || b == kNullId) return a == b;
    const auto& ra = refs[a];
    const auto& rb = o.refs[b];
    if (ra.scope != rb.scope || ra.up_levels != rb.up_levels || ra.parts_cnt != rb.parts_cnt)
        return false;
    for (u32 i = 0; i < ra.parts_cnt; ++i) {
        const auto& pa = parts[chld[ra.parts_off + i]];
        const auto& pb = o.parts[o.chld[rb.parts_off + i]];
        if (pa.sep != pb.sep || pa.quoted != pb.quoted || pa.ordinal != pb.ordinal)
            return false;
        if (str(pa.name) != o.str(pb.name)) return false;
    }
    return true;
}

bool Model::eq_type(u32 a, const Model& o, u32 b) const {
    if (a == kNullId || b == kNullId) return a == b;
    const auto& ta = types[a];
    const auto& tb = o.types[b];
    if (ta.kind != tb.kind) return false;
    switch (ta.kind) {
        case TypeKind::Named: return eq_ref(ta.a, o, tb.a);
        case TypeKind::Seq: return ta.b == tb.b && eq_type(ta.a, o, tb.a);
        case TypeKind::Apply:
            if (ta.c != tb.c || !eq_type(ta.a, o, tb.a)) return false;
            for (u32 i = 0; i < ta.c; ++i) {
                if (!eq_type(chld[ta.b + i], o, o.chld[tb.b + i])) return false;
            }
            return true;
        case TypeKind::Columns:
            if (ta.c != tb.c || !eq_type(ta.a, o, tb.a)) return false;
            for (u32 i = 0; i < ta.c; ++i) {
                if (str(chld[ta.b + i]) != o.str(o.chld[tb.b + i])) return false;
            }
            return true;
        case TypeKind::Function:
            if (ta.b != tb.b || !eq_type(ta.c, o, tb.c)) return false;
            for (u32 i = 0; i < ta.b; ++i) {
                if (!eq_type(chld[ta.a + i], o, o.chld[tb.a + i])) return false;
            }
            return true;
    }
    return false;
}

bool Model::eq_value(u32 a, const Model& o, u32 b) const {
    if (a == kNullId || b == kNullId) return a == b;
    const auto& va = values[a];
    const auto& vb = o.values[b];
    if (va.kind != vb.kind) return false;
    switch (va.kind) {
        case ValueKind::Null:
        case ValueKind::NaN:
        case ValueKind::Inf:
        case ValueKind::NegInf:
            return true;
        case ValueKind::Int:
            return va.payload == vb.payload;
        case ValueKind::Float: {
            double da = std::bit_cast<double>(va.payload);
            double db = std::bit_cast<double>(vb.payload);
            if (da == 0.0) da = 0.0;
            if (db == 0.0) db = 0.0;
            return std::bit_cast<u64>(da) == std::bit_cast<u64>(db);
        }
        case ValueKind::String:
            return str(static_cast<u32>(va.payload)) == o.str(static_cast<u32>(vb.payload));
        case ValueKind::DataRef:
            return eq_data_ref(static_cast<u32>(va.payload), o, static_cast<u32>(vb.payload));
        case ValueKind::Ref:
        case ValueKind::Eval:
            return eq_ref(static_cast<u32>(va.payload), o, static_cast<u32>(vb.payload));
        case ValueKind::Container:
            return eq_container(static_cast<u32>(va.payload), o, static_cast<u32>(vb.payload));
        case ValueKind::Mount:
            return eq_mount(static_cast<u32>(va.payload), o, static_cast<u32>(vb.payload));
        case ValueKind::Entry:
            return eq_entry(static_cast<u32>(va.payload), o, static_cast<u32>(vb.payload));
    }
    return false;
}

bool Model::eq_tail(u32 a, const Model& o, u32 b) const {
    if (a == kNullId || b == kNullId) return a == b;
    const auto& ta = tails[a];
    const auto& tb = o.tails[b];
    if (ta.kind != tb.kind) return false;
    switch (ta.kind) {
        case TailKind::Typed:
            return eq_type(ta.a, o, tb.a) && eq_tail(ta.b, o, tb.b);
        case TailKind::Bind:
        case TailKind::In:
        case TailKind::Bare:
            return eq_value(ta.a, o, tb.a);
        case TailKind::Out:
            if (ta.b != tb.b || !eq_container(ta.c, o, tb.c)) return false;
            for (u32 i = 0; i < ta.b; ++i) {
                if (!eq_ref(chld[ta.a + i], o, o.chld[tb.a + i])) return false;
            }
            return true;
        case TailKind::InOut:
            return eq_ref(ta.a, o, tb.a);
        case TailKind::Body:
            return eq_container(ta.a, o, tb.a);
    }
    return false;
}

bool Model::eq_mount(u32 a, const Model& o, u32 b) const {
    if (a == kNullId || b == kNullId) return a == b;
    const auto& ma = mounts[a];
    const auto& mb = o.mounts[b];
    if (ma.is_ref != mb.is_ref || ma.payload_kind != mb.payload_kind) return false;
    if (!eq_ref(ma.path, o, mb.path)) return false;
    switch (ma.payload_kind) {
        case MountPayloadKind::None: return true;
        case MountPayloadKind::Value: return eq_value(ma.payload, o, mb.payload);
        case MountPayloadKind::Container: return eq_container(ma.payload, o, mb.payload);
        case MountPayloadKind::Mount: return eq_mount(ma.payload, o, mb.payload);
    }
    return false;
}

bool Model::eq_container(u32 a, const Model& o, u32 b) const {
    if (a == kNullId || b == kNullId) return a == b;
    const auto& ca = containers[a];
    const auto& cb = o.containers[b];
    if (ca.kind != cb.kind || ca.role != cb.role || ca.entries_cnt != cb.entries_cnt)
        return false;
    for (u32 i = 0; i < ca.entries_cnt; ++i) {
        if (!eq_entry(chld[ca.entries_off + i], o, o.chld[cb.entries_off + i]))
            return false;
    }
    return true;
}

bool Model::eq_entry(u32 a, const Model& o, u32 b) const {
    if (a == kNullId || b == kNullId) return a == b;
    const auto& ea = entries[a];
    const auto& eb = o.entries[b];
    if (!eq_ref(ea.head, o, eb.head)) return false;
    if (ea.typeargs_cnt != eb.typeargs_cnt) return false;
    for (u32 i = 0; i < ea.typeargs_cnt; ++i) {
        if (!eq_type(chld[ea.typeargs_off + i], o, o.chld[eb.typeargs_off + i]))
            return false;
    }
    if (!eq_container(ea.params, o, eb.params)) return false;
    if (!eq_tail(ea.tail, o, eb.tail)) return false;
    if (ea.mounts_cnt != eb.mounts_cnt) return false;
    for (u32 i = 0; i < ea.mounts_cnt; ++i) {
        if (!eq_mount(chld[ea.mounts_off + i], o, o.chld[eb.mounts_off + i]))
            return false;
    }
    return true;
}

void Model::replace_metadata_from(const Model& src) {
    if (this == &src) return;
    metadata_decls.clear();
    metadata_decls.reserve(src.metadata_decls.size());
    for (u32 id : src.metadata_decls) metadata_decls.push_back(clone_entry_from(src, id));
}

bool Model::metadata_equals(const Model& other) const {
    if (metadata_decls.size() != other.metadata_decls.size()) return false;
    for (size_t i = 0; i < metadata_decls.size(); ++i)
        if (!eq_entry(metadata_decls[i], other, other.metadata_decls[i])) return false;
    return true;
}

bool Model::frame_equals(const Model& other) const {
    if (!metadata_equals(other)) return false;
    if (!eq_ref(package_ref, other, other.package_ref)) return false;
    if (package_mounts_cnt != other.package_mounts_cnt) return false;
    for (u32 i = 0; i < package_mounts_cnt; ++i) {
        if (!eq_mount(chld[package_mounts_off + i], other,
                      other.chld[other.package_mounts_off + i]))
            return false;
    }
    if (usings.size() != other.usings.size()) return false;
    for (size_t i = 0; i < usings.size(); ++i) {
        if (!eq_ref(usings[i].ref, other, other.usings[i].ref)) return false;
        if (usings[i].mounts_cnt != other.usings[i].mounts_cnt) return false;
        for (u32 j = 0; j < usings[i].mounts_cnt; ++j) {
            if (!eq_mount(chld[usings[i].mounts_off + j], other,
                          other.chld[other.usings[i].mounts_off + j]))
                return false;
        }
    }
    return true;
}

bool Model::structural_equals(const Model& other) const {
    if (!frame_equals(other) || root_entries.size() != other.root_entries.size()) return false;
    for (size_t i = 0; i < root_entries.size(); ++i) {
        if (!eq_entry(root_entries[i], other, other.root_entries[i])) return false;
    }
    return true;
}

u32 Model::initializer_of(const EntryRec& entry) const {
    u32 tid = entry.tail;
    for (size_t remaining = tails.size(); remaining && tid && tid < tails.size(); --remaining) {
        if (tails[tid].kind != TailKind::Typed) return tid;
        tid = tails[tid].b;
    }
    return kNullId;
}

u32 Model::value_of_entry(const EntryRec& entry) const {
    const u32 tid = initializer_of(entry);
    if (!tid) return kNullId;
    const auto& t = tails[tid];
    if ((t.kind == TailKind::Bind || t.kind == TailKind::In || t.kind == TailKind::Bare) &&
        t.a < values.size()) return t.a;
    return kNullId;
}

u32 Model::value_of_entry(u32 id) const {
    return id && id < entries.size() ? value_of_entry(entries[id]) : kNullId;
}

u32 Model::body_container_of(u32 id) const {
    return id && id < entries.size() ? body_container_of(entries[id]) : kNullId;
}

u32 Model::body_container_of(const EntryRec& entry) const {
    const u32 tid = initializer_of(entry);
    if (!tid) return kNullId;
    const auto& t = tails[tid];
    if (t.kind == TailKind::Body) return t.a < containers.size() ? t.a : kNullId;
    if (t.kind == TailKind::Out) return t.c < containers.size() ? t.c : kNullId;
    if ((t.kind == TailKind::Bind || t.kind == TailKind::In || t.kind == TailKind::Bare) &&
        t.a && t.a < values.size() && values[t.a].kind == ValueKind::Container &&
        values[t.a].payload < containers.size())
        return static_cast<u32>(values[t.a].payload);
    return kNullId;
}

std::span<const u32> Model::container_entries(u32 id) const {
    if (!id || id >= containers.size()) return {};
    const auto& c = containers[id];
    if (c.entries_off > chld.size() || c.entries_cnt > chld.size() - c.entries_off) return {};
    return std::span<const u32>(chld).subspan(c.entries_off, c.entries_cnt);
}

std::string Model::address_segment(u32 entry_id, ContainerKind kind, u32 index) const {
    if (kind == ContainerKind::Bracket) return "#" + std::to_string(index);
    return format_ref(entries[entry_id].head);
}

std::string Model::scope_name(const ScopeEntry& entry) const {
    const auto kind = entry.ordinal == kNoOrdinal ? ContainerKind::Brace : ContainerKind::Bracket;
    return address_segment(entry.entry_id, kind, entry.ordinal);
}

std::vector<Model::ScopeEntry> Model::scope_children(std::span<const u32> ids, u32 parent) const {
    std::vector<ScopeEntry> result;
    result.reserve(ids.size());
    const u32 cid = body_container_of(parent);
    const bool list = cid && containers[cid].kind == ContainerKind::Bracket;
    for (u32 i = 0; i < ids.size(); ++i) {
        const auto id = ids[i];
        if (id && id < entries.size()) result.push_back({id, parent, list ? i : kNoOrdinal});
    }
    return result;
}

std::vector<Model::ScopeEntry> Model::scope_entries() const {
    std::vector<ScopeEntry> result;
    auto visit = [&](auto& self, std::span<const u32> ids, u32 parent, size_t depth) -> void {
        if (ids.empty()) return;
        if (depth > 1024) throw std::runtime_error("scope tree is cyclic or too deep");
        for (const auto& item : scope_children(ids, parent)) {
            result.push_back(item);
            self(self, container_entries(body_container_of(item.entry_id)), item.entry_id, depth + 1);
        }
    };
    visit(visit, root_entries, kNullId, 0);
    return result;
}

namespace {

// Scope boundaries matter: a body owns declarations, but argument and metadata
// labels are not declarations. Their values resolve in the enclosing scope.
struct ReferenceWalk {
    const Model& m;
    std::vector<EntryReference> out;

    std::span<const u32> children(u32 off, u32 count) const {
        if (off > m.chld.size() || count > m.chld.size() - off) return {};
        return std::span<const u32>(m.chld).subspan(off, count);
    }

    void ref(u32 id, RefRole role) {
        if (id && id < m.refs.size()) out.push_back({id, role});
    }

    void type(u32 id, unsigned depth) {
        if (!id || id >= m.types.size()) return;
        if (depth > 1024) throw std::runtime_error("type is cyclic or too deep");
        const auto& t = m.types[id];
        switch (t.kind) {
            case TypeKind::Named: ref(t.a, RefRole::Type); break;
            case TypeKind::Seq:
            case TypeKind::Columns: type(t.a, depth + 1); break;
            case TypeKind::Apply:
                type(t.a, depth + 1);
                for (u32 arg : children(t.b, t.c)) type(arg, depth + 1);
                break;
            case TypeKind::Function:
                for (u32 arg : children(t.a, t.b)) type(arg, depth + 1);
                type(t.c, depth + 1);
                break;
        }
    }

    void container(u32 id, unsigned depth) {
        for (u32 eid : m.container_entries(id)) entry(eid, false, depth + 1);
    }

    void mount(u32 id, unsigned depth) {
        if (!id || id >= m.mounts.size()) return;
        if (depth > 1024) throw std::runtime_error("mount is cyclic or too deep");
        const auto& x = m.mounts[id];
        ref(x.path, x.is_ref ? RefRole::Metadata : RefRole::Decorator);
        switch (x.payload_kind) {
            case MountPayloadKind::None: break;
            case MountPayloadKind::Value: value(x.payload, true, depth + 1); break;
            case MountPayloadKind::Container: container(x.payload, depth + 1); break;
            case MountPayloadKind::Mount: mount(x.payload, depth + 1); break;
        }
    }

    void value(u32 id, bool nested, unsigned depth) {
        if (!id || id >= m.values.size()) return;
        const auto& v = m.values[id];
        const u32 data = static_cast<u32>(v.payload);
        switch (v.kind) {
            case ValueKind::Ref: ref(data, RefRole::Value); break;
            case ValueKind::Eval: ref(data, RefRole::Eval); break;
            case ValueKind::Container: if (nested) container(data, depth + 1); break;
            case ValueKind::Mount: mount(data, depth + 1); break;
            case ValueKind::Entry: entry(data, true, depth + 1); break;
            default: break;
        }
    }

    void entry(u32 id, bool include_head, unsigned depth) {
        if (!id || id >= m.entries.size()) return;
        if (depth > 1024) throw std::runtime_error("entry is cyclic or too deep");
        const auto& e = m.entries[id];
        if (include_head) ref(e.head, RefRole::Head);
        for (u32 arg : children(e.typeargs_off, e.typeargs_cnt)) type(arg, depth + 1);
        container(e.params, depth + 1);
        for (u32 mid : children(e.mounts_off, e.mounts_cnt)) mount(mid, depth + 1);
        const bool nested_entry = depth != 0;
        u32 tid = e.tail;
        while (tid && tid < m.tails.size()) {
            const auto& t = m.tails[tid];
            switch (t.kind) {
                case TailKind::Typed:
                    type(t.a, ++depth);
                    if (depth > 1024) throw std::runtime_error("tail is cyclic or too deep");
                    tid = t.b;
                    continue;
                case TailKind::Bind:
                case TailKind::In:
                case TailKind::Bare: value(t.a, nested_entry, depth + 1); break;
                case TailKind::InOut: ref(t.a, RefRole::Target); break;
                case TailKind::Out:
                    for (u32 target : children(t.a, t.b)) ref(target, RefRole::Target);
                    if (nested_entry) container(t.c, depth + 1);
                    break;
                case TailKind::Body: if (nested_entry) container(t.a, depth + 1); break;
            }
            break;
        }
    }
};

}  // namespace

std::vector<EntryReference> Model::entry_references(u32 id) const {
    ReferenceWalk walk{*this, {}};
    if (id) {
        walk.entry(id, true, 0);
    } else {
        for (u32 mid : walk.children(package_mounts_off, package_mounts_cnt)) walk.mount(mid, 0);
        for (const auto& u : usings)
            for (u32 mid : walk.children(u.mounts_off, u.mounts_cnt)) walk.mount(mid, 0);
        for (u32 decl : metadata_decls) walk.entry(decl, false, 0);
    }
    return std::move(walk.out);
}

namespace {
struct MetadataIndex {
    struct Target { u32 id; size_t slot; };
    const Model& m;
    std::unordered_map<std::string, Target> names;
    std::array<u32, 128> active;
    size_t depth = 0;
    std::vector<u8> checked;
    std::vector<std::string> errors;
    std::vector<u32> result;
    size_t visits = 0;

    explicit MetadataIndex(const Model& model) : m(model) {
        if (!m.metadata_decls.empty()) names.reserve(m.metadata_decls.size());
        for (size_t slot = 0; slot < m.metadata_decls.size(); ++slot) {
            const u32 id = m.metadata_decls[slot];
            auto name = m.format_ref(m.entries.at(id).head);
            if (!names.emplace(name, Target{id, slot}).second) errors.push_back("duplicate metadata declaration !" + name);
        }
    }

    void visit(u32 off, u32 cnt, bool expand) {
        if (off > m.chld.size() || cnt > m.chld.size() - off) throw std::out_of_range("metadata slice");
        for (u32 i = 0; i < cnt; ++i) {
            const auto mid = m.chld[off + i];
            const auto& mount = m.mounts.at(mid);
            if (expand && ++visits > 1048576) throw std::length_error("metadata expansion limit");
            if (!mount.is_ref) {
                if (expand) result.push_back(mid);
                continue;
            }
            const auto name = m.format_ref(mount.path);
            const auto it = names.find(name);
            if (it == names.end()) {
                if (expand) result.push_back(mid);
                else if (m.refs.at(mount.path).scope != RefScope::Abs) errors.push_back("unresolved metadata reference !" + name);
                continue;
            }
            const auto [id, slot] = it->second;
            if (!expand && checked[slot]) continue;
            const auto end = active.begin() + depth;
            if (depth == active.size() || std::find(active.begin(), end, id) != end) {
                if (expand) throw std::invalid_argument("cyclic or too deep metadata reference !" + name);
                errors.push_back("cyclic or too deep metadata reference !" + name);
                continue;
            }
            const auto& e = m.entries[id];
            active[depth++] = id;
            visit(e.mounts_off, e.mounts_cnt, expand);
            --depth;
            if (!expand) checked[slot] = 1;
        }
    }
};
}

std::vector<u32> Model::expanded_mounts(u32 off, u32 cnt) const {
    if (!cnt) return {};
    if (off > chld.size() || cnt > chld.size() - off) throw std::out_of_range("metadata slice");
    const auto first = chld.begin() + off;
    if (metadata_decls.empty() || std::none_of(first, first + cnt, [&](u32 id) { return mounts.at(id).is_ref; }))
        return {first, first + cnt};
    MetadataIndex index(*this);
    index.visit(off, cnt, true);
    return std::move(index.result);
}

void Model::disambiguate_metadata(const Model& previous) {
    if (metadata_decls.empty() || previous.metadata_decls.empty()) return;
    std::unordered_set<std::string> taken;
    for (u32 id : previous.metadata_decls) taken.insert(previous.format_ref(previous.entries[id].head));
    auto used = taken;
    for (u32 id : metadata_decls) used.insert(format_ref(entries[id].head));
    std::unordered_map<std::string, u32> remap;
    size_t serial = 0, numeric = 0;
    for (u32 id : metadata_decls) {
        auto& e = entries[id];
        const auto name = format_ref(e.head);
        if (!taken.contains(name)) continue;
        std::string fresh;
        const bool local_id = name.find_first_not_of("0123456789") == std::string::npos;
        do {
            fresh = local_id ? std::to_string(numeric++) : "__meta_" + std::to_string(++serial);
        } while (!used.insert(fresh).second);
        PartRec part;
        part.name = intern_string(fresh);
        RefRec ref;
        ref.parts_off = push_chld({add_part(part)}).first;
        ref.parts_cnt = 1;
        e.head = add_ref(ref);
        remap.emplace(name, e.head);
    }
    if (remap.empty()) return;
    for (auto& mount : mounts) {
        if (!mount.is_ref) continue;
        const auto it = remap.find(format_ref(mount.path));
        if (it != remap.end()) mount.path = it->second;
    }
}

void Model::materialize_metadata(const std::unordered_map<std::string, u32>& imports) {
    if (metadata_decls.empty() && imports.empty()) return;
    MetadataIndex index(*this);
    std::vector<u32> declarations = metadata_decls;
    declarations.reserve(metadata_decls.size() + imports.size());
    for (const auto& [name, id] : imports) {
        if (!name.starts_with('/') || !id || id >= entries.size()) throw std::invalid_argument("invalid metadata import");
        index.names.emplace(name, MetadataIndex::Target{id, declarations.size()});
        declarations.push_back(id);
    }
    std::sort(declarations.begin(), declarations.end());
    auto expand = [&](u32& off, u32& cnt) {
        if (!cnt) return;
        bool has_ref = false;
        for (u32 i = 0; i < cnt; ++i) {
            const u32 mid = chld[off + i];
            if (mid && mid < mounts.size() && mounts[mid].is_ref) { has_ref = true; break; }
        }
        if (!has_ref) return;
        index.result.clear();
        index.visits = 0;
        index.visit(off, cnt, true);
        const auto ids = push_chld(index.result);
        off = ids.first;
        cnt = ids.second;
    };
    expand(package_mounts_off, package_mounts_cnt);
    for (auto& u : usings) expand(u.mounts_off, u.mounts_cnt);
    auto next = declarations.begin();
    for (u32 i = 1; i < entries.size(); ++i) {
        while (next != declarations.end() && *next < i) ++next;
        if (next == declarations.end() || *next != i) expand(entries[i].mounts_off, entries[i].mounts_cnt);
    }
    metadata_decls.clear();
}

std::vector<std::string> Model::metadata_errors() const {
    if (metadata_decls.empty() && mounts.size() <= 1) return {};
    MetadataIndex index(*this);
    index.checked.resize(metadata_decls.size());
    index.visit(package_mounts_off, package_mounts_cnt, false);
    for (const auto& u : usings) index.visit(u.mounts_off, u.mounts_cnt, false);
    for (size_t slot = 0; slot < metadata_decls.size(); ++slot) {
        if (index.checked[slot]) continue;
        const auto id = metadata_decls[slot];
        index.active[index.depth++] = id;
        const auto& e = entries[id];
        index.visit(e.mounts_off, e.mounts_cnt, false);
        --index.depth;
        index.checked[slot] = 1;
    }
    std::vector<u8> is_decl(entries.size(), 0);
    for (u32 id : metadata_decls) if (id < is_decl.size()) is_decl[id] = 1;
    for (u32 id = 1; id < entries.size(); ++id) {
        if (is_decl[id]) continue;
        const auto& e = entries[id];
        if (!e.mounts_cnt) continue;
        index.visits = 0;
        index.visit(e.mounts_off, e.mounts_cnt, false);
    }
    return std::move(index.errors);
}

u32 Model::find_entry_mount(u32 entry_id, std::string_view mount_name) const {
    if (entry_id == kNullId || entry_id >= entries.size()) return kNullId;
    const auto& e = entries[entry_id];
    if (!e.mounts_cnt) return kNullId;
    for (u32 mid : expanded_mounts(e.mounts_off, e.mounts_cnt)) {
        if (mid == kNullId || mid >= mounts.size()) continue;
        const auto& mr = mounts[mid];
        if (mr.is_ref) continue;
        if (mount_name.empty()) {
            if (mr.path == kNullId) return mid;
        } else if (mr.path != kNullId && format_ref(mr.path) == mount_name) {
            return mid;
        }
    }
    return kNullId;
}

std::optional<std::string_view> Model::find_mount_string_field(
    u32 entry_id, std::string_view mount_name, std::string_view field_name) const {
    const u32 mid = find_entry_mount(entry_id, mount_name);
    if (mid == kNullId || mid >= mounts.size()) return std::nullopt;
    const auto& mr = mounts[mid];
    if (mr.payload_kind != MountPayloadKind::Container || mr.payload == kNullId ||
        mr.payload >= containers.size()) {
        return std::nullopt;
    }
    const auto& cont = containers[mr.payload];
    for (u32 i = 0; i < cont.entries_cnt; ++i) {
        const size_t pos = static_cast<size_t>(cont.entries_off) + i;
        if (pos >= chld.size()) break;
        const u32 feid = chld[pos];
        if (feid == kNullId || feid >= entries.size()) continue;
        const auto& fe = entries[feid];
        if (fe.head == kNullId || format_ref(fe.head) != field_name) continue;
        u32 tid = fe.tail;
        for (int hops = 0; hops < 8 && tid != kNullId && tid < tails.size(); ++hops) {
            const auto& t = tails[tid];
            if (t.kind == TailKind::Typed) {
                tid = t.b;
                continue;
            }
            if ((t.kind == TailKind::Bind || t.kind == TailKind::In || t.kind == TailKind::Bare) &&
                t.a != kNullId && t.a < values.size() &&
                values[t.a].kind == ValueKind::String) {
                return str(static_cast<u32>(values[t.a].payload));
            }
            break;
        }
    }
    return std::nullopt;
}

}  // namespace vsl
