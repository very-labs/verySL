#include "vsl/sema/abi.hpp"
#include "metadata.hpp"

#include "vsl/model/hash.hpp"
#include "vsl/model/xxh3.hpp"

#include <algorithm>
#include <unordered_set>

namespace vsl::sema {

namespace {

constexpr u64 kEntityAbiSeed = 0x56534C41424945ull;  // "VSLABIE"
constexpr u64 kFileAbiSeed = 0x56534C41424946ull;    // "VSLABIF"

/// Canonical type shape. Depth-bounded to stay safe on malformed models.
void type_repr(const Model& m, u32 tid, std::string& out, int depth = 0) {
    if (tid == kNullId || tid >= m.types.size() || depth > 16) {
        out += "?";
        return;
    }
    const auto& t = m.types[tid];
    switch (t.kind) {
        case TypeKind::Named:
            out += m.format_ref(t.a);
            break;
        case TypeKind::Seq:
            type_repr(m, t.a, out, depth + 1);
            out += "[";
            out += std::to_string(t.b);
            out += "]";
            break;
        case TypeKind::Apply:
            type_repr(m, t.a, out, depth + 1);
            out += "(";
            for (u32 i = 0; i < t.c; ++i) {
                if (i) out += ",";
                type_repr(m, m.chld[t.b + i], out, depth + 1);
            }
            out += ")";
            break;
        case TypeKind::Columns:
            type_repr(m, t.a, out, depth + 1);
            out += "{";
            for (u32 i = 0; i < t.c; ++i) {
                if (i) out += ",";
                out += std::string(m.str(m.chld[t.b + i]));
            }
            out += "}";
            break;
        case TypeKind::Function:
            out += "(";
            for (u32 i = 0; i < t.b; ++i) {
                if (i) out += ",";
                type_repr(m, m.chld[t.a + i], out, depth + 1);
            }
            out += ")->";
            type_repr(m, t.c, out, depth + 1);
            break;
    }
}

const char* tail_kind_name(TailKind k) {
    switch (k) {
        case TailKind::Bare: return "bare";
        case TailKind::Typed: return "typed";
        case TailKind::Bind: return "bind";
        case TailKind::In: return "in";
        case TailKind::Out: return "out";
        case TailKind::InOut: return "inout";
        case TailKind::Body: return "body";
    }
    return "?";
}

std::string value_repr(const Model& m, u32 vid) {
    if (vid == kNullId || vid >= m.values.size()) return {};
    const auto& v = m.values[vid];
    switch (v.kind) {
        case ValueKind::Int: return std::to_string(static_cast<i64>(v.payload));
        case ValueKind::Float: return std::to_string(v.payload);
        case ValueKind::String: return std::string(m.str(static_cast<u32>(v.payload)));
        case ValueKind::Ref: return m.format_ref(static_cast<u32>(v.payload));
        case ValueKind::Eval: return "${" + m.format_ref(static_cast<u32>(v.payload)) + "}";
        default: return {};
    }
}

/// Interface shell of one Entry, excluding descendants.
std::string entity_shell(const Model& m, u32 eid, std::string_view canonical_path,
                         std::string_view uid, const AbiOptions& opts) {
    const auto& e = m.entries[eid];
    std::string out;
    out.reserve(96);

    out += "path=";
    out += canonical_path;
    out += "\nuid=";
    out += uid;
    out += "\nhead=";
    if (e.head != kNullId) out += m.format_ref(e.head);

    // Type arguments (shape only).
    out += "\ntypeargs=";
    for (u32 i = 0; i < e.typeargs_cnt; ++i) {
        if (i) out += ",";
        type_repr(m, m.chld[e.typeargs_off + i], out);
    }

    // Parameter container: names plus declared types.
    out += "\nparams=";
    if (e.params != kNullId && e.params < m.containers.size()) {
        const auto& pc = m.containers[e.params];
        for (u32 i = 0; i < pc.entries_cnt; ++i) {
            const u32 pe = m.chld[pc.entries_off + i];
            if (pe == kNullId || pe >= m.entries.size()) continue;
            if (i) out += ",";
            if (m.entries[pe].head != kNullId) out += m.format_ref(m.entries[pe].head);
            out += ":";
            const u32 ptid = m.entries[pe].tail;
            if (ptid != kNullId && ptid < m.tails.size() &&
                m.tails[ptid].kind == TailKind::Typed) {
                type_repr(m, m.tails[ptid].a, out);
            } else {
                const u32 pvid = m.value_of_entry(m.entries[pe]);
                if (pvid != kNullId && pvid < m.values.size() &&
                    m.values[pvid].kind == ValueKind::Ref) {
                    out += m.format_ref(static_cast<u32>(m.values[pvid].payload));
                }
            }
        }
    }

    // Tail: kind plus declared type name; never the value (unless opted in).
    out += "\ntail=";
    if (e.tail != kNullId && e.tail < m.tails.size()) {
        const auto& t = m.tails[e.tail];
        out += tail_kind_name(t.kind);
        if (t.kind == TailKind::Typed) {
            out += ":";
            type_repr(m, t.a, out);
        }
        if (opts.include_values) {
            out += "=";
            out += value_repr(m, m.value_of_entry(e));
        }
    }

    // Decorators: type names plus bag FIELD NAMES. Bag values are excluded
    // unless the caller declares them contract-bearing.
    out += "\nmounts=";
    const auto mounts = projected_mounts(m, e);
    for (size_t i = 0; i < mounts.size(); ++i) {
        const u32 mid = mounts[i];
        if (mid == kNullId || mid >= m.mounts.size()) continue;
        const auto& mr = m.mounts[mid];
        if (i) out += ",";
        if (mr.is_ref) {
            out += "@!";
            out += m.format_ref(mr.path);
            continue;
        }
        out += "@";
        out += (mr.path != kNullId) ? m.format_ref(mr.path) : std::string("<default>");
        if (mr.payload_kind == MountPayloadKind::Value && opts.include_decorator_values) {
            out += "(" + value_repr(m, mr.payload) + ")";
        }
        if (mr.payload_kind == MountPayloadKind::Container && mr.payload < m.containers.size()) {
            const auto& bc = m.containers[mr.payload];
            out += "{";
            for (u32 k = 0; k < bc.entries_cnt; ++k) {
                const u32 be = m.chld[bc.entries_off + k];
                if (be == kNullId || be >= m.entries.size()) continue;
                if (m.entries[be].head == kNullId) continue;
                if (k) out += ",";
                out += m.format_ref(m.entries[be].head);
                if (opts.include_decorator_values) {
                    out += "=";
                    out += value_repr(m, m.value_of_entry(m.entries[be]));
                }
            }
            out += "}";
        }
    }
    out += "\n";
    return out;
}

std::string explicit_uid_of(const Model& m, u32 eid) {
    const auto& e = m.entries[eid];
    for (const u32 mid : projected_mounts(m, e)) {
        if (mid == kNullId || mid >= m.mounts.size()) continue;
        const auto& mr = m.mounts[mid];
        if (mr.is_ref || mr.path == kNullId) continue;
        if (m.format_ref(mr.path) != "Uid") continue;
        if (mr.payload_kind != MountPayloadKind::Container || mr.payload >= m.containers.size()) continue;
        const auto& bc = m.containers[mr.payload];
        for (u32 k = 0; k < bc.entries_cnt; ++k) {
            const u32 be = m.chld[bc.entries_off + k];
            if (be == kNullId || be >= m.entries.size()) continue;
            if (m.entries[be].head == kNullId) continue;
            if (m.format_ref(m.entries[be].head) != "id") continue;
            const u32 vid = m.value_of_entry(m.entries[be]);
            if (vid == kNullId || vid >= m.values.size()) continue;
            if (m.values[vid].kind != ValueKind::String) continue;
            return std::string(m.str(static_cast<u32>(m.values[vid].payload)));
        }
    }
    return {};
}

}  // namespace

std::vector<EntityAbi> abi_entities(const Model& m, const AbiOptions& opts) {
    std::vector<EntityAbi> out;
    for (const auto& w : walk_entries(m)) {
        EntityAbi ea;
        ea.canonical_path = w.canonical_path;
        ea.entry_id = w.entry_id;
        ea.uid = explicit_uid_of(m, w.entry_id);
        const std::string shell = entity_shell(m, w.entry_id, w.canonical_path, ea.uid, opts);
        ea.abi = xxh3_64(shell, kEntityAbiSeed);
        out.push_back(std::move(ea));
    }
    return out;
}

u64 abi_hash(const Model& m, const AbiOptions& opts) {
    std::string buf;
    buf += "package=";
    buf += (m.package_ref != kNullId) ? m.format_ref(m.package_ref) : std::string();
    buf += "\n";
    for (const auto& ea : abi_entities(m, opts)) {
        buf += std::to_string(ea.abi);
        buf.push_back('\n');
    }
    return xxh3_64(buf, kFileAbiSeed);
}

ChangeClass classify_change(const Model& before, const Model& after, const AbiOptions& opts) {
    if (hash_model(before) == hash_model(after)) return ChangeClass::Identical;
    if (abi_hash(before, opts) == abi_hash(after, opts)) return ChangeClass::Cosmetic;
    return ChangeClass::Breaking;
}

const char* change_class_name(ChangeClass c) {
    switch (c) {
        case ChangeClass::Identical: return "identical";
        case ChangeClass::Cosmetic: return "cosmetic";
        case ChangeClass::Breaking: return "breaking";
    }
    return "?";
}

}  // namespace vsl::sema
