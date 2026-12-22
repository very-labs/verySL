#include "vsl/ext/ue_asset/codec_runtime.hpp"
#include "binary_string.hpp"
#include "vsl/ext/ue_asset/package.hpp"
#include "vsl/ext/ue_asset/data_block.hpp"
#include "vsl/text/parser.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <system_error>
#include <unordered_set>

namespace vsl::ext::ue_asset {

bool CodecGuard::matches(const CodecVersionContext& ctx) const {
    return (!min_ue4 || ctx.ue4_ver >= *min_ue4) && (!min_ue5 || ctx.ue5_ver >= *min_ue5) &&
           (!min_legacy || ctx.legacy_ver >= *min_legacy) && (!any_flags || (ctx.flags & any_flags)) &&
           (!min_custom || ctx.custom_version(custom) >= *min_custom) &&
           (requires_custom.empty() || ctx.custom_version(requires_custom) >= 0) &&
           (excludes_custom.empty() || ctx.custom_version(excludes_custom) < 0);
}

namespace {

template <typename T>
void put_pod(std::vector<u8>& b, T v) {
    static_assert(std::endian::native == std::endian::little, "UE binary codecs require little-endian host");
    size_t o = b.size();
    b.resize(o + sizeof(T));
    std::memcpy(b.data() + o, &v, sizeof(T));
}

template <typename T>
bool get_pod(std::span<const u8> b, size_t& p, T& v) {
    static_assert(std::endian::native == std::endian::little, "UE binary codecs require little-endian host");
    if (p > b.size() || b.size() - p < sizeof(T)) return false;
    std::memcpy(&v, b.data() + p, sizeof(T));
    p += sizeof(T);
    return true;
}

bool get_fstring(std::span<const u8> b, size_t& p, std::string& out) {
    out.clear();
    return read_binary_string(b, p, out, [](const char*) { return false; });
}

std::string quote_vsl(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 2);
    out.push_back('"');
    for (unsigned char uc : s) {
        if (uc == '\\') out += "\\\\";
        else if (uc == '"') out += "\\\"";
        else if (uc == '\n') out += "\\n";
        else if (uc == '\r') out += "\\r";
        else if (uc == '\t') out += "\\t";
        else if (uc < 0x20) {
            char hex[8];
            std::snprintf(hex, sizeof(hex), "\\x%02x", uc);
            out += hex;
        } else {
            out.push_back(static_cast<char>(uc));
        }
    }
    out.push_back('"');
    return out;
}

std::string fmt_float(double d) {
    if (std::isnan(d)) return "nan";
    if (std::isinf(d)) return d < 0.0 ? "-inf" : "inf";
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.17g", d);
    std::string s(buf);
    if (s.find('.') == std::string::npos && s.find('e') == std::string::npos &&
        s.find('E') == std::string::npos) {
        s += ".0";
    }
    return s;
}

u32 child_container_of(const Model& m, const EntryRec& e) {
    if (e.tail == kNullId || e.tail >= m.tails.size()) return kNullId;
    const auto& t = m.tails[e.tail];
    if (t.kind == TailKind::Body) return t.a;
    if (t.kind == TailKind::Bare && t.a != kNullId &&
        m.values[t.a].kind == ValueKind::Container) {
        return static_cast<u32>(m.values[t.a].payload);
    }
    if (t.kind == TailKind::Typed && t.b != kNullId && t.b < m.tails.size()) {
        const auto& init = m.tails[t.b];
        if (init.kind == TailKind::Bare && init.a != kNullId &&
            m.values[init.a].kind == ValueKind::Container) {
            return static_cast<u32>(m.values[init.a].payload);
        }
    }
    return kNullId;
}

std::string str_val_of(const Model& m, const EntryRec& e) {
    if (e.tail == kNullId) return "";
    const auto& t = m.tails[e.tail];
    u32 vid = (t.kind == TailKind::Bind) ? t.a
              : ((t.kind == TailKind::Typed && t.b != kNullId) ? m.tails[t.b].a : kNullId);
    if (vid != kNullId && vid < m.values.size() && m.values[vid].kind == ValueKind::String) {
        return std::string(m.str(static_cast<u32>(m.values[vid].payload)));
    }
    return "";
}

bool decode_scalar_elem(std::string_view wire, std::span<const u8> bytes, size_t& p,
                        std::string& out_vsl, std::string& err_out) {
    if (wire == "Int8Property") { std::int8_t v = 0; if (!get_pod(bytes, p, v)) return false; out_vsl = std::to_string(v); return true; }
    if (wire == "ByteProperty") { u8 v = 0; if (!get_pod(bytes, p, v)) return false; out_vsl = std::to_string(v); return true; }
    if (wire == "Int16Property") { std::int16_t v = 0; if (!get_pod(bytes, p, v)) return false; out_vsl = std::to_string(v); return true; }
    if (wire == "UInt16Property") { u16 v = 0; if (!get_pod(bytes, p, v)) return false; out_vsl = std::to_string(v); return true; }
    if (wire == "IntProperty" || wire == "PackageIndex") { i32 v = 0; if (!get_pod(bytes, p, v)) return false; out_vsl = std::to_string(v); return true; }
    if (wire == "UInt32Property") { u32 v = 0; if (!get_pod(bytes, p, v)) return false; out_vsl = std::to_string(v); return true; }
    if (wire == "Int64Property") { i64 v = 0; if (!get_pod(bytes, p, v)) return false; out_vsl = std::to_string(v); return true; }
    if (wire == "UInt64Property") { u64 v = 0; if (!get_pod(bytes, p, v)) return false; out_vsl = std::to_string(v); return true; }
    if (wire == "FloatProperty") { float v = 0; if (!get_pod(bytes, p, v)) return false; out_vsl = fmt_float(v); return true; }
    if (wire == "DoubleProperty") { double v = 0; if (!get_pod(bytes, p, v)) return false; out_vsl = fmt_float(v); return true; }
    if (wire == "Bool32") { u32 v = 0; if (!get_pod(bytes, p, v)) return false; out_vsl = (v != 0) ? "true" : "false"; return true; }
    if (wire == "StrProperty") { std::string s; if (!get_fstring(bytes, p, s)) return false; out_vsl = quote_vsl(s); return true; }
    if (wire == "Guid") {
        if (p > bytes.size() || bytes.size() - p < 16) return false;
        out_vsl = quote_vsl(bytes_to_hex(bytes.subspan(p, 16)));
        p += 16;
        return true;
    }
    if (wire == "NameProperty") {
        u32 idx = 0, num = 0;
        if (!get_pod(bytes, p, idx) || !get_pod(bytes, p, num)) return false;
        out_vsl = "{ idx = " + std::to_string(idx) + ", num = " + std::to_string(num) + " }";
        return true;
    }
    if (wire == "Bytes") {
        u32 cnt = 0;
        if (!get_pod(bytes, p, cnt) || p > bytes.size() || bytes.size() - p < cnt) return false;
        out_vsl = quote_vsl(bytes_to_hex(bytes.subspan(p, cnt)));
        p += cnt;
        return true;
    }
    err_out = "unsupported wire kind '" + std::string(wire) + "'";
    return false;
}

const ValueRec* bound_value(const Model& m, const EntryRec& entry) {
    if (entry.tail == kNullId) return nullptr;
    const auto& tail = m.tails[entry.tail];
    return tail.kind == TailKind::Bind && tail.a < m.values.size() ? &m.values[tail.a] : nullptr;
}

std::string codec_identifier(const Model& m, const EntryRec& entry, RefScope scope) {
    const auto* value = bound_value(m, entry);
    if (!value || value->kind != ValueKind::Ref) return str_val_of(m, entry);
    const auto id = static_cast<u32>(value->payload);
    const auto& ref = m.refs[id];
    if (ref.scope != scope || !ref.parts_cnt) return {};
    for (u32 i = 0; i < ref.parts_cnt; ++i) {
        const auto& part = m.parts[m.chld[ref.parts_off + i]];
        if (part.quoted || part.ordinal != kNoOrdinal) return {};
    }
    return m.format_ref(id);
}

bool load_guard(const Model& m, const EntryRec& entry, CodecGuard& guard) {
    u32 id = child_container_of(m, entry);
    if (id == kNullId) return false;
    const auto& c = m.containers[id];
    std::unordered_set<std::string> seen;
    for (u32 i = 0; i < c.entries_cnt; ++i) {
        const auto& e = m.entries[m.chld[c.entries_off + i]];
        auto key = m.format_ref(e.head);
        if (!seen.insert(key).second) return false;
        auto* v = bound_value(m, e);
        if (!v) return false;
        if (v->kind == ValueKind::String || v->kind == ValueKind::Ref) {
            auto name = codec_identifier(m, e, RefScope::None);
            if (name.empty()) return false;
            if (key == "Custom") guard.custom = name;
            else if (key == "HasCustom") guard.requires_custom = name;
            else if (key == "MissingCustom") guard.excludes_custom = name;
            else return false;
        } else if (v->kind == ValueKind::Int) {
            i64 n = static_cast<i64>(v->payload);
            if (key == "AnyFlags" && n > 0 && n <= UINT32_MAX) guard.any_flags = u32(n);
            else if (n < INT32_MIN || n > INT32_MAX) return false;
            else if (key == "MinUE4" && n >= 0) guard.min_ue4 = i32(n);
            else if (key == "MinUE5" && n >= 0) guard.min_ue5 = i32(n);
            else if (key == "MinLegacy") guard.min_legacy = i32(n);
            else if (key == "MinCustom" && n >= 0) guard.min_custom = i32(n);
            else return false;
        } else return false;
    }
    return !seen.empty() && guard.min_custom.has_value() == !guard.custom.empty() &&
           (guard.excludes_custom.empty() || (guard.excludes_custom != guard.requires_custom &&
                                              guard.excludes_custom != guard.custom));
}

bool scalar_kind(std::string_view kind) {
    for (auto token : {"Int8Property", "ByteProperty", "Int16Property", "UInt16Property", "IntProperty", "UInt32Property", "Int64Property", "UInt64Property",
                       "FloatProperty", "DoubleProperty", "Bool32", "StrProperty", "Guid", "NameProperty", "PackageIndex", "Bytes"})
        if (kind == token) return true;
    return false;
}

bool load_wire(const Model& m, const EntryRec& entry, CodecWireSpec& out, CodecFieldSpec* field,
               unsigned depth, std::string& error) {
    u32 id = child_container_of(m, entry);
    if (id == kNullId || depth > 8) { error = "missing body or nesting exceeds 8"; return false; }
    const auto& c = m.containers[id];
    std::unordered_map<std::string, const EntryRec*> args;
    for (u32 i = 0; i < c.entries_cnt; ++i) {
        const auto& e = m.entries[m.chld[c.entries_off + i]];
        auto key = m.format_ref(e.head);
        if (!args.emplace(key, &e).second) { error = "duplicate " + key; return false; }
    }
    auto take = [&](const char* key) -> const EntryRec* {
        auto node = args.extract(key);
        return node.empty() ? nullptr : node.mapped();
    };
    auto* wire = take("Wire");
    auto* value = wire ? bound_value(m, *wire) : nullptr;
    if (!value || value->kind != ValueKind::Ref) { error = "Wire requires an enum literal"; return false; }
    const auto id_ref = u32(value->payload);
    const auto& path = m.refs[id_ref];
    auto part = [&](u32 index) -> const PartRec& { return m.parts[m.chld[path.parts_off + index]]; };
    const bool relative = path.scope == RefScope::Self && path.parts_cnt == 1;
    const bool qualified = path.scope == RefScope::Abs && path.parts_cnt == 5 &&
        part(1).sep == PartSep::Slash && part(2).sep == PartSep::Slash &&
        part(3).sep == PartSep::Slash && part(4).sep == PartSep::Dot &&
        m.str(part(0).name) == "ue" && m.str(part(1).name) == "bootstrap" &&
        m.str(part(2).name) == "codec" && m.str(part(3).name) == "CodecWire";
    if (!relative && !qualified) {
        error = "expected .Member or /ue/bootstrap/codec/CodecWire.Member for Wire, got " + m.format_ref(id_ref);
        return false;
    }
    for (u32 i = 0; i < path.parts_cnt; ++i) {
        if (part(i).quoted || part(i).ordinal != kNoOrdinal) { error = "invalid Wire identifier"; return false; }
    }
    out.kind = m.str(part(path.parts_cnt - 1).name);
    if (field) {
        if (auto* when = take("When"); when && !load_guard(m, *when, field->when)) {
            error = "invalid When block"; return false;
        }
    }
    auto child = [&](const char* role) {
        auto* e = take(role);
        if (!e) { error = std::string("missing ") + role; return false; }
        if (!load_wire(m, *e, out.children.emplace_back(), nullptr, depth + 1, error)) {
            error = std::string(role) + "." + error; return false;
        }
        return true;
    };
    if (out.kind == "MapProperty") {
        if (!child("Key") || !child("Value")) return false;
        if (!scalar_kind(out.children[0].kind)) { error = "Key must be scalar"; return false; }
    } else if (out.kind == "ArrayProperty") {
        if (!child("Element")) return false;
    } else if (field && out.kind == "Custom") {
        auto* op = take("CustomOp");
        if (!op || (field->custom_op = codec_identifier(m, *op, RefScope::None)).empty()) { error = "missing CustomOp"; return false; }
    } else if (!scalar_kind(out.kind)) { error = "unsupported Wire " + m.format_ref(id_ref); return false; }
    if (!args.empty()) { error = "unexpected " + args.begin()->first + " for " + m.format_ref(id_ref); return false; }
    return true;
}

bool read_wire(const CodecWireSpec& spec, std::span<const u8> bytes, size_t& p,
               const PackageData* pkg, std::string& out, std::string& error) {
    const auto& wire = spec.kind;
    if (wire == "MapProperty" || wire == "ArrayProperty") {
        u32 n = 0;
        if (!get_pod(bytes, p, n) || n > (bytes.size() - p) / spec.children.size()) return false;
        out = "[";
        for (u32 i = 0; i < n; ++i) {
            std::string k, v;
            if (wire == "MapProperty" && !read_wire(spec.children.front(), bytes, p, pkg, k, error)) return false;
            if (!read_wire(spec.children.back(), bytes, p, pkg, v, error)) return false;
            if (i) out += ", ";
            out += wire == "MapProperty" ? "{ key = " + k + ", val = " + v + " }" : v;
        }
        out += "]";
        return true;
    }
    if (pkg && wire == "NameProperty") {
        u32 idx, num;
        if (!get_pod(bytes, p, idx) || !get_pod(bytes, p, num) || idx >= pkg->names.size()) {
            error = "invalid FName"; return false;
        }
        out = "{ idx = " + std::to_string(idx) + ", num = " + std::to_string(num) +
              ", name = " + quote_vsl(pkg->names[idx]) + " }";
        return true;
    }
    if (pkg && wire == "PackageIndex") {
        i32 index;
        if (!get_pod(bytes, p, index) || (index < 0 && size_t(-(index+1)) >= pkg->imports.size()) ||
            (index > 0 && size_t(index) > pkg->exports.size())) {
            error = "invalid package index"; return false;
        }
        out = std::to_string(index);
        return true;
    }
    return decode_scalar_elem(wire, bytes, p, out, error);
}

bool encode_scalar_elem(std::string_view wire, const Model& m, const ValueRec& val,
                        std::vector<u8>& out_bytes, std::string& err_out) {
    const bool string = wire == "StrProperty" || wire == "Guid" || wire == "Bytes";
    const bool real = wire == "FloatProperty" || wire == "DoubleProperty";
    if ((string && val.kind != ValueKind::String) ||
        (!string && wire != "NameProperty" && val.kind != ValueKind::Int && !(real && val.kind == ValueKind::Float) &&
         !(wire == "Bool32" && val.kind == ValueKind::Ref)) || (wire == "ByteProperty" && val.payload > 255)) {
        err_out = "invalid value for " + std::string(wire);
        return false;
    }
    auto as_i64 = [&]() -> i64 { return static_cast<i64>(val.payload); };
    auto as_f64 = [&]() -> double {
        return (val.kind == ValueKind::Float) ? std::bit_cast<double>(val.payload)
                                              : static_cast<double>(static_cast<i64>(val.payload));
    };
    auto check_range = [&](i64 lo, i64 hi) -> bool {
        const i64 v = as_i64();
        if (v < lo || v > hi) { err_out = "integer out of range for " + std::string(wire); return false; }
        return true;
    };
    if (wire == "Int8Property") { if (!check_range(std::numeric_limits<std::int8_t>::min(), std::numeric_limits<std::int8_t>::max())) return false; put_pod<std::int8_t>(out_bytes, static_cast<std::int8_t>(as_i64())); return true; }
    if (wire == "ByteProperty") { if (!check_range(0, 255)) return false; put_pod<u8>(out_bytes, static_cast<u8>(as_i64())); return true; }
    if (wire == "Int16Property") { if (!check_range(std::numeric_limits<std::int16_t>::min(), std::numeric_limits<std::int16_t>::max())) return false; put_pod<std::int16_t>(out_bytes, static_cast<std::int16_t>(as_i64())); return true; }
    if (wire == "UInt16Property") { if (!check_range(0, std::numeric_limits<u16>::max())) return false; put_pod<u16>(out_bytes, static_cast<u16>(as_i64())); return true; }
    if (wire == "IntProperty" || wire == "PackageIndex") { if (!check_range(std::numeric_limits<i32>::min(), std::numeric_limits<i32>::max())) return false; put_pod<i32>(out_bytes, static_cast<i32>(as_i64())); return true; }
    if (wire == "UInt32Property") { if (!check_range(0, static_cast<i64>(std::numeric_limits<u32>::max()))) return false; put_pod<u32>(out_bytes, static_cast<u32>(as_i64())); return true; }
    if (wire == "Int64Property") { put_pod<i64>(out_bytes, as_i64()); return true; }
    if (wire == "UInt64Property") { if (as_i64() < 0) { err_out = "integer out of range for UInt64Property"; return false; } put_pod<u64>(out_bytes, static_cast<u64>(as_i64())); return true; }
    if (wire == "FloatProperty") { put_pod<float>(out_bytes, static_cast<float>(as_f64())); return true; }
    if (wire == "DoubleProperty") { put_pod<double>(out_bytes, as_f64()); return true; }
    if (wire == "Bool32") {
        bool b = false;
        if (val.kind == ValueKind::Ref) {
            const std::string ref = m.format_ref(static_cast<u32>(val.payload));
            if (ref == "true") b = true;
            else if (ref == "false") b = false;
            else { err_out = "invalid Bool32 ref '" + ref + "'"; return false; }
        } else if (val.kind == ValueKind::Int) b = (as_i64() != 0);
        put_pod<u32>(out_bytes, b ? 1u : 0u);
        return true;
    }
    if (wire == "StrProperty") {
        if (!append_binary_string(out_bytes, m.str(static_cast<u32>(val.payload)))) {
            err_out = "invalid FString";
            return false;
        }
        return true;
    }
    if (wire == "Guid") {
        std::vector<u8> raw;
        if (!hex_to_bytes(m.str(static_cast<u32>(val.payload)), raw) || raw.size() != 16) {
            err_out = "invalid 16-byte Guid hex";
            return false;
        }
        out_bytes.insert(out_bytes.end(), raw.begin(), raw.end());
        return true;
    }
    if (wire == "NameProperty") {
        if (val.kind != ValueKind::Container) { err_out = "NameProperty expects { idx, num }"; return false; }
        const u32 cid = static_cast<u32>(val.payload);
        if (cid == kNullId || cid >= m.containers.size()) {
            err_out = "NameProperty container id out of bounds";
            return false;
        }
        const auto& obj = m.containers[cid];
        u32 idx = 0, num = 0;
        for (u32 j = 0; j < obj.entries_cnt; ++j) {
            const u32 eid = m.chld[obj.entries_off + j];
            if (eid == kNullId || eid >= m.entries.size()) continue;
            const auto& oe = m.entries[eid];
            if (oe.tail == kNullId || oe.tail >= m.tails.size() || m.tails[oe.tail].kind != TailKind::Bind) {
                err_out = "NameProperty field is not a Bind";
                return false;
            }
            const u32 vid = m.tails[oe.tail].a;
            if (vid == kNullId || vid >= m.values.size() || m.values[vid].kind != ValueKind::Int) {
                err_out = "NameProperty field must be an integer";
                return false;
            }
            const i64 raw_int = static_cast<i64>(m.values[vid].payload);
            if (raw_int < 0 || raw_int > static_cast<i64>(std::numeric_limits<u32>::max())) {
                err_out = "NameProperty field out of u32 range";
                return false;
            }
            std::string k = m.format_ref(oe.head);
            if (k == "idx") idx = static_cast<u32>(raw_int);
            else if (k == "num") num = static_cast<u32>(raw_int);
        }
        put_pod<u32>(out_bytes, idx);
        put_pod<u32>(out_bytes, num);
        return true;
    }
    if (wire == "Bytes") {
        std::vector<u8> raw;
        if (!hex_to_bytes(m.str(static_cast<u32>(val.payload)), raw)) {
            err_out = "invalid bytes hex";
            return false;
        }
        put_pod<u32>(out_bytes, static_cast<u32>(raw.size()));
        out_bytes.insert(out_bytes.end(), raw.begin(), raw.end());
        return true;
    }
    err_out = "unsupported wire kind '" + std::string(wire) + "'";
    return false;
}

}  // namespace

void CodecRegistry::register_custom_hook(std::string op_name, CodecCustomHook hook) {
    custom_hooks_[std::move(op_name)] = std::move(hook);
}

bool CodecRegistry::load_schema_text(std::string_view vsl_src, std::string& err_out) {
    auto parsed = text::parse_text(vsl_src);
    if (parsed.diags.has_errors()) {
        err_out = parsed.diags.items.front().message;
        return false;
    }
    const Model& m = parsed.model;
    if (m.package_ref != kNullId && m.package_ref < m.refs.size()) {
        const auto pkg = m.format_ref(m.package_ref);
        if (pkg == "/ue/bootstrap" || pkg.starts_with("/ue/bootstrap/")) {
            err_out = "reserved bootstrap package: " + pkg;
            return false;
        }
    }
    // Standalone schema parsing has no workspace index. Never guess which other
    // imports export a type, or capture a local declaration of the same name.
    bool standalone = true;
    for (const auto& use : m.usings) {
        if (m.format_ref(use.ref) != "/ue/bootstrap/codec") standalone = false;
    }
    std::unordered_set<std::string> local_names;
    for (u32 eid : m.root_entries) local_names.insert(m.format_ref(m.entries[eid].head));
    auto matches_type = [&](u32 ref, const std::string& name, bool shadowed = false) {
        const auto spelling = m.format_ref(ref);
        const auto full = "/ue/bootstrap/codec/" + name;
        if (spelling == full) return true;
        if (spelling != name) return false;
        if (standalone && !shadowed && !local_names.count(name)) return true;
        err_out = "ambiguous " + name + " in standalone codec loader, qualify as " + full;
        return false;
    };
    err_out.clear();
    decltype(by_class_) pending;
    for (u32 eid : m.root_entries) {
        const auto& e = m.entries[eid];
        if (e.tail == kNullId || m.tails[e.tail].kind != TailKind::Typed) continue;
        u32 ty = m.tails[e.tail].a;
        if (ty == kNullId || m.types[ty].kind != TypeKind::Named) continue;
        if (!matches_type(m.types[ty].a, "CodecSchema")) {
            if (!err_out.empty()) return false;
            continue;
        }

        CodecSchemaSpec schema;
        schema.name = m.format_ref(e.head);
        std::unordered_set<std::string> members;
        u32 cont_id = child_container_of(m, e);
        if (cont_id == kNullId) { err_out = "missing CodecSchema body"; return false; }
        const auto& c = m.containers[cont_id];
        bool shadows_field = false;
        for (u32 i = 0; i < c.entries_cnt; ++i) {
            if (m.format_ref(m.entries[m.chld[c.entries_off + i]].head) == "CodecField") shadows_field = true;
        }
        for (u32 i = 0; i < c.entries_cnt; ++i) {
            const auto& ce = m.entries[m.chld[c.entries_off + i]];
            std::string cname = m.format_ref(ce.head);
            if (!members.insert(cname).second) { err_out = "duplicate member " + cname; return false; }
            if (cname == "TargetClass") {
                schema.target_class = codec_identifier(m, ce, RefScope::Abs);
                continue;
            }
            if (cname == "Prefix") {
                auto value = str_val_of(m, ce);
                if (value != "UObjectGuid" && value != "None") { err_out = "invalid Prefix"; return false; }
                schema.object_guid_prefix = value == "UObjectGuid";
                continue;
            }
            if (cname == "Endian" && str_val_of(m, ce) == "little") continue;
            if (ce.tail != kNullId && m.tails[ce.tail].kind == TailKind::Typed) {
                u32 cty = m.tails[ce.tail].a;
                if (cty != kNullId && m.types[cty].kind == TypeKind::Named &&
                    matches_type(m.types[cty].a, "CodecField", shadows_field)) {
                    CodecFieldSpec fs;
                    fs.name = cname;
                    if (!load_wire(m, ce, fs.wire, &fs, 0, err_out)) {
                        err_out = schema.name + "." + cname + ": " + err_out; return false;
                    }
                    schema.fields.push_back(std::move(fs));
                    continue;
                }
            }
            if (err_out.empty()) err_out = "unsupported CodecSchema member " + cname;
            return false;
        }
        if (schema.target_class.empty() || schema.fields.empty()) {
            err_out = "missing TargetClass or fields for " + schema.name; return false;
        }
        if (by_class_.contains(schema.target_class) || pending.count(schema.target_class)) {
            err_out = "duplicate TargetClass " + schema.target_class; return false;
        }
        pending.emplace(schema.target_class, std::move(schema));
    }
    if (pending.empty()) { err_out = "no CodecSchema found"; return false; }
    by_class_.merge(pending);
    return true;
}

bool CodecRegistry::load_directories(const CodecDirectories& dirs, std::string& error) {
    namespace fs = std::filesystem;
    error.clear();
    auto staged = by_class_;
    for (const auto* roots : {&dirs.additions, &dirs.fork_overrides, &dirs.project_overrides}) {
        CodecRegistry layer;
        for (const auto& root : *roots) {
            std::error_code ec;
            std::vector<fs::path> paths;
            for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
                if (it->is_regular_file(ec) && it->path().extension() == ".vsl") paths.push_back(it->path());
                if (ec) break;
            }
            if (ec || paths.empty()) {
                error = root + ": " + (ec ? ec.message() : "no codec files");
                return false;
            }
            std::sort(paths.begin(), paths.end());
            for (const auto& path : paths) {
                std::ifstream input(path, std::ios::binary);
                std::ostringstream text;
                if (!input || !(text << input.rdbuf()) || input.bad()) {
                    error = path.string() + ": empty or unreadable codec";
                    return false;
                }
                if (!layer.load_schema_text(text.str(), error)) {
                    error = path.string() + ": " + error;
                    return false;
                }
            }
        }
        for (auto& [target, schema] : layer.by_class_) {
            if (roots == &dirs.additions) {
                if (staged.contains(target)) { error = "duplicate TargetClass " + target; return false; }
            } else if (!target.starts_with('/') || target.find('.') == std::string::npos || !staged.contains(target)) {
                error = "override requires an existing full UE class path: " + target;
                return false;
            }
            staged.insert_or_assign(target, std::move(schema));
        }
    }
    by_class_.swap(staged);
    return true;
}

void CodecRegistry::set_super_resolver(std::function<std::string(std::string_view)> resolver) {
    super_resolver_ = std::move(resolver);
}

const CodecSchemaSpec* CodecRegistry::find_for_class(std::string_view target_class) const {
    std::string path(target_class);
    std::unordered_set<std::string> visited;
    while (!path.empty()) {
        if (auto it = by_class_.find(path); it != by_class_.end()) return &it->second;
        if (!super_resolver_ || visited.size() >= 256 || !visited.insert(path).second) break;
        path = super_resolver_(path);
    }
    return nullptr;
}

bool CodecRegistry::decode_tail(std::string_view target_class,
                                std::span<const u8> bytes,
                                const CodecVersionContext& ver_ctx,
                                Model& out_model,
                                std::string& err_out) const {
    const auto* schema = find_for_class(target_class);
    if (!schema) {
        err_out = "no CodecSchema registered for class '" + std::string(target_class) + "'";
        return false;
    }
    std::string fields;
    return decode_fields(*schema, bytes, ver_ctx, out_model, fields, err_out);
}

TailReadResult CodecRegistry::read_export_tail(const PackageData& pkg, const ExportEntry& exp,
                                               std::span<const u8> tail, Model* model) const {
    TailReadResult result;
    auto import_at = [&](i32 index) -> const ImportEntry* {
        if (index >= 0) return nullptr;
        auto i = static_cast<size_t>(-(index + 1));
        return i < pkg.imports.size() ? &pkg.imports[i] : nullptr;
    };
    const CodecSchemaSpec* spec = nullptr;
    if (auto cls = import_at(exp.class_index)) {
        result.target = cls->object_name;
        if (auto outer = import_at(cls->outer_index)) {
            const auto full = outer->object_name + "." + result.target;
            if (!by_class_.contains(full) && by_class_.contains(result.target)) spec = &by_class_.at(result.target);
            else spec = find_for_class(full);
        }
    } else if (exp.class_index > 0 && size_t(exp.class_index) <= pkg.exports.size()) {
        result.target = pkg.exports[exp.class_index - 1].object_name;
    }
    if (!spec) spec = find_for_class(result.target);
    if (!spec) return result;
    result.target = spec->target_class;
    result.schema = spec->name;
    result.status = TailReadResult::Status::Rejected;
    if (spec->object_guid_prefix && !skip_object_guid(tail)) {
        result.error = "invalid UObject GUID prefix"; return result;
    }
    const auto& s = pkg.summary;
    CodecVersionContext ctx{s.ue4_version, s.ue5_version, s.package_flags, s.legacy_file_version, &s.custom_versions, &pkg};
    Model m;
    if (decode_fields(*spec, tail, ctx, model ? *model : m, result.fields_vsl, result.error, &result.asset_fields_vsl))
        result.status = TailReadResult::Status::Decoded;
    return result;
}

static bool has_opaque_payload(const CodecWireSpec& wire) {
    return wire.kind == "Bytes" || wire.kind == "Custom" ||
           std::any_of(wire.children.begin(), wire.children.end(), has_opaque_payload);
}

bool CodecRegistry::decode_fields(const CodecSchemaSpec& spec, std::span<const u8> bytes,
                                  const CodecVersionContext& ver_ctx, Model& out_model,
                                  std::string& fields, std::string& err_out, std::string* asset_fields, Slices* slices) const {
    size_t p = 0;
    std::ostringstream oss;
    std::ostringstream visible;

    for (const auto& f : spec.fields) {
        if (!f.when.matches(ver_ctx)) continue;
        if (f.wire.kind == "Custom") {
            auto hit = custom_hooks_.find(f.custom_op);
            if (hit == custom_hooks_.end() || (!hit->second.decode && !hit->second.decode_vsl)) {
                err_out = "missing custom codec hook '" + f.custom_op + "'";
                return false;
            }
            std::string decoded_str;
            auto start = p;
            const auto& structured = hit->second.decode_vsl;
            const auto& decode = structured ? structured : hit->second.decode;
            if (!decode(bytes, p, ver_ctx, decoded_str) || p < start || p > bytes.size()) {
                err_out = "custom hook decode failed for '" + f.custom_op + "'";
                return false;
            }
            if (slices) slices->emplace(f.name, bytes.subspan(start, p - start));
            if (structured) {
                auto value = text::parse_text("Value = " + decoded_str + "\n");
                const auto& m = value.model;
                if (value.diags.has_errors() || m.root_entries.size() != 1 ||
                    !bound_value(m, m.entries[m.root_entries.front()])) {
                    err_out = "expected a single VSL value from '" + f.custom_op + "'";
                    return false;
                }
                visible << "    " << f.name << " = " << decoded_str << "\n";
            }
            oss << "    " << f.name << " = " << (structured ? decoded_str : quote_vsl(decoded_str)) << "\n";
        } else {
            std::string vsl_val;
            if (!read_wire(f.wire, bytes, p, ver_ctx.package, vsl_val, err_out)) {
                if (err_out.empty()) err_out = "truncated " + f.name;
                return false;
            }
            oss << "    " << f.name << " = " << vsl_val << "\n";
            if (asset_fields && !has_opaque_payload(f.wire))
                visible << "    " << f.name << " = " << vsl_val << "\n";
        }
    }
    if (p != bytes.size()) { err_out = "unconsumed tail bytes: " + std::to_string(bytes.size()-p); return false; }
    auto body = oss.str();
    if (body.empty()) { err_out = "no applicable fields"; return false; }
    auto name = spec.target_class.substr(spec.target_class.find_last_of('.') + 1);
    if (name.empty()) name = spec.name.empty() ? "Object" : spec.name;
    auto parsed = text::parse_text("package /ue/decoded/" + name + "\n\n" + spec.name + " {\n" + body + "}\n");
    if (parsed.diags.has_errors()) {
        err_out = parsed.diags.items.front().message;
        return false;
    }
    out_model = std::move(parsed.model);
    fields = std::move(body);
    if (asset_fields) *asset_fields = visible.str();
    return true;
}

static bool encode_wire(const CodecWireSpec& wire, const Model& m, const ValueRec& value,
                        std::vector<u8>& out, std::string& error) {
    if (wire.kind != "MapProperty" && wire.kind != "ArrayProperty")
        return encode_scalar_elem(wire.kind, m, value, out, error);
    if (value.kind != ValueKind::Container || !value.payload || value.payload >= m.containers.size()) {
        error = "expected binary collection";
        return false;
    }
    auto items = m.container_entries(static_cast<u32>(value.payload));
    put_pod<u32>(out, static_cast<u32>(items.size()));
    for (auto item : items) {
        const auto id = m.value_of_entry(item);
        if (!id || id >= m.values.size()) { error = "missing collection value"; return false; }
        if (wire.kind == "ArrayProperty") {
            if (!encode_wire(wire.children.front(), m, m.values[id], out, error)) return false;
            continue;
        }
        const auto body = m.body_container_of(item);
        if (!body || m.container_entries(body).size() != 2) { error = "expected map pair"; return false; }
        const ValueRec *key = nullptr, *val = nullptr;
        for (auto field : m.container_entries(body)) {
            const auto& e = m.entries[field];
            if (!e.head) continue;
            auto name = m.format_ref(e.head);
            if (name == "key") key = bound_value(m, e);
            if (name == "val") val = bound_value(m, e);
        }
        if (!key || !val) { error = "missing map key or value"; return false; }
        if (!encode_wire(wire.children.front(), m, *key, out, error) ||
            !encode_wire(wire.children.back(), m, *val, out, error)) return false;
    }
    return true;
}

bool CodecRegistry::rewrite_tail(std::string_view target, std::span<const u8> original, const Model& edited,
                                 const CodecVersionContext& ctx, std::vector<u8>& result, std::string& error) const {
    const auto* spec = find_for_class(target);
    if (!spec) { error = "unregistered binary layout"; return false; }
    Slices slices;
    Model baseline, verified;
    std::string fields;
    if (!decode_fields(*spec, original, ctx, baseline, fields, error, nullptr, &slices)) return false;
    std::vector<u8> candidate;
    if (baseline.structural_equals(edited)) candidate.assign(original.begin(), original.end());
    else {
        if (!encode_fields(target, edited, ctx, candidate, error, &slices) ||
            !decode_tail(target, candidate, ctx, verified, error)) return false;
        if (!verified.structural_equals(edited)) { error = "unsupported edit or lossy binary conversion"; return false; }
    }
    result.swap(candidate);
    return true;
}

bool CodecRegistry::encode_tail(std::string_view target, const Model& model, const CodecVersionContext& ctx,
                               std::vector<u8>& result, std::string& error) const {
    std::vector<u8> candidate;
    if (!encode_fields(target, model, ctx, candidate, error, nullptr)) return false;
    result.swap(candidate);
    return true;
}

bool CodecRegistry::encode_fields(std::string_view target_class,
                                const Model& model,
                                const CodecVersionContext& ver_ctx,
                                std::vector<u8>& out_bytes,
                                std::string& err_out, const Slices* slices) const {
    const auto* schema = find_for_class(target_class);
    if (!schema) {
        err_out = "no CodecSchema registered for class '" + std::string(target_class) + "'";
        return false;
    }
    out_bytes.clear();
    if (model.root_entries.empty()) { err_out = "empty decoded model"; return false; }
    u32 root_eid = model.root_entries[0];
    u32 cont_id = child_container_of(model, model.entries[root_eid]);
    if (cont_id == kNullId) { err_out = "decoded model root has no body"; return false; }
    const auto& cont = model.containers[cont_id];
    std::unordered_map<std::string, u32> field_entries;
    for (u32 i = 0; i < cont.entries_cnt; ++i) {
        u32 cid = model.chld[cont.entries_off + i];
        field_entries[model.format_ref(model.entries[cid].head)] = cid;
    }

    for (const auto& f : schema->fields) {
        if (!f.when.matches(ver_ctx)) continue;
        auto it = field_entries.find(f.name);
        if (it == field_entries.end()) {
            err_out = "missing field '" + f.name + "' in decoded model";
            return false;
        }
        const auto& fe = model.entries[it->second];
        if (fe.tail == kNullId || model.tails[fe.tail].kind != TailKind::Bind) {
            err_out = "field '" + f.name + "' is not a Bind";
            return false;
        }
        u32 vid = model.tails[fe.tail].a;
        if (vid == kNullId || vid >= model.values.size()) {
            err_out = "field '" + f.name + "' value id out of bounds";
            return false;
        }
        const auto& val = model.values[vid];

        if (f.wire.kind == "Custom") {
            auto hit = custom_hooks_.find(f.custom_op);
            if (slices && hit != custom_hooks_.end() && hit->second.rewrite) {
                auto slice = slices->find(f.name);
                if (slice == slices->end() || !hit->second.rewrite(model, vid, ver_ctx, slice->second, out_bytes)) {
                    err_out = "unsupported binary edit in " + f.name;
                    return false;
                }
                continue;
            }
            if (hit == custom_hooks_.end() || (!hit->second.encode_value && !hit->second.encode)) {
                err_out = "missing custom codec hook '" + f.custom_op + "'";
                return false;
            }
            const auto& hook = hit->second;
            const bool encoded = hook.encode_value ? hook.encode_value(model, vid, ver_ctx, out_bytes)
                : val.kind == ValueKind::String && hook.encode(model.str(static_cast<u32>(val.payload)), ver_ctx, out_bytes);
            if (!encoded) {
                err_out = "custom hook encode failed for '" + f.custom_op + "'";
                return false;
            }
        } else {
            if (!encode_wire(f.wire, model, val, out_bytes, err_out)) return false;
        }
    }
    return true;
}

}  // namespace vsl::ext::ue_asset
