#include "vsl/ext/ue_asset/tagged_props.hpp"
#include "vsl/ext/ue_asset/bootstrap_registry.hpp"

#include <bit>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <limits>
#include <sstream>
#include <unordered_map>
#include <utility>

namespace vsl::ext::ue_asset {

std::vector<std::string> TaggedPropertyBlock::projected_keys() const {
    std::vector<std::string> keys;
    keys.reserve(props.size());
    std::unordered_map<std::string, size_t> counts;
    for (const auto& prop : props) {
        auto key = prop.name;
        for (char& ch : key)
            if (!std::isalnum(static_cast<unsigned char>(ch)) && ch != '_') ch = '_';
        if (key.empty() || std::isdigit(static_cast<unsigned char>(key.front()))) key.insert(0, 1, '_');
        if (prop.array_index) key += '[' + std::to_string(prop.array_index) + ']';
        const auto occurrence = counts[key]++;
        if (occurrence) key += ':' + std::to_string(occurrence);
        if (prop.array_index || occurrence) key = '`' + key + '`';
        keys.push_back(std::move(key));
    }
    return keys;
}

namespace {

void write_projected_fields(std::ostringstream& out, const TaggedPropertyBlock& block) {
    const auto keys = block.projected_keys();
    out << '{';
    for (size_t i = 0; i < keys.size(); ++i) {
        if (i) out << ',';
        out << ' ' << keys[i] << " = " << block.props[i].vsl_value;
    }
    out << " }";
}

constexpr i32 kUE4ArrayPropertyInnerTags = 282;
constexpr i32 kUE4StructGuidInPropertyTag = 441;
constexpr i32 kUE4PropertyGuidInPropertyTag = 503;
constexpr i32 kUE4PropertyTagSetMapSupport = 509;
constexpr i32 kUE4AddedSoftObjectPath = 514;
constexpr i32 kUE5LargeWorldCoordinates = 1004;
constexpr i32 kUE5SoftObjectPathRemoveAssetPathFNames = 1007;
constexpr i32 kUE5PropertyTagExtension = 1011;
constexpr i32 kUE5PropertyTagCompleteTypeName = 1012;

bool is_none_name(std::string_view s) {
    if (s.size() != 4) return false;
    return (s[0] == 'N' || s[0] == 'n') && (s[1] == 'o' || s[1] == 'O') &&
           (s[2] == 'n' || s[2] == 'N') && (s[3] == 'e' || s[3] == 'E');
}

template <typename T>
bool get_pod(std::span<const u8> b, size_t& p, T& v) {
    if (p + sizeof(T) > b.size()) return false;
    std::memcpy(&v, b.data() + p, sizeof(T));
    p += sizeof(T);
    return true;
}

bool get_fstring(std::span<const u8> b, size_t& p, std::string& out) {
    i32 len = 0;
    if (!get_pod<i32>(b, p, len)) return false;
    if (len == 0) { out.clear(); return true; }
    if (len < 0) {
        // UTF-16LE FString
        size_t chars = static_cast<size_t>(-len);
        if (chars * 2 > b.size() - p) return false;
        out.clear();
        for (size_t i = 0; i < chars; ++i) {
            u16 ch = 0;
            std::memcpy(&ch, b.data() + p + i * 2, 2);
            if (i + 1 == chars && ch == 0) break;
            if (ch < 0x80) out.push_back(static_cast<char>(ch));
            else if (ch < 0x800) {
                out.push_back(static_cast<char>(0xC0 | (ch >> 6)));
                out.push_back(static_cast<char>(0x80 | (ch & 0x3F)));
            } else {
                out.push_back(static_cast<char>(0xE0 | (ch >> 12)));
                out.push_back(static_cast<char>(0x80 | ((ch >> 6) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | (ch & 0x3F)));
            }
        }
        p += chars * 2;
        return true;
    }
    size_t n = static_cast<size_t>(len);
    if (n > b.size() - p) return false;
    size_t slen = (n > 0 && b[p + n - 1] == 0) ? (n - 1) : n;
    out.assign(reinterpret_cast<const char*>(b.data() + p), slen);
    p += n;
    return true;
}

bool read_fname(const PackageData& pkg, std::span<const u8> b, size_t& p, std::string& out) {
    u32 idx = 0, num = 0;
    if (!get_pod<u32>(b, p, idx) || !get_pod<u32>(b, p, num)) return false;
    if (idx >= pkg.names.size()) return false;
    out = pkg.names[idx];
    if (num > 0) out += "_" + std::to_string(num - 1);
    return true;
}

std::string quote_vsl(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 2);
    out.push_back('"');
    for (unsigned char c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == '"') out += "\\\"";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (c < 0x20) {
            char buf[8];
            std::snprintf(buf, sizeof(buf), "\\x%02x", c);
            out += buf;
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    out.push_back('"');
    return out;
}

std::string fmt_float(double d) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.9g", d);
    std::string s(buf);
    if (s.find('.') == std::string::npos && s.find('e') == std::string::npos &&
        s.find('E') == std::string::npos) {
        s += ".0";
    }
    return s;
}

std::string resolve_pkg_index(const PackageData& pkg, i32 idx) {
    if (idx == 0) return "null";
    if (idx > 0) {
        size_t ei = static_cast<size_t>(idx - 1);
        if (ei < pkg.exports.size()) {
            return quote_vsl("Export:" + std::to_string(idx) + ":" + pkg.exports[ei].object_name);
        }
        return quote_vsl("Export:" + std::to_string(idx));
    }
    size_t ii = static_cast<size_t>(-idx - 1);
    if (ii < pkg.imports.size()) {
        return quote_vsl("Import:" + std::to_string(idx) + ":" + pkg.imports[ii].object_name);
    }
    return quote_vsl("Import:" + std::to_string(idx));
}

bool read_type_name(const PackageData& pkg, std::span<const u8> b, size_t& p,
                    std::vector<PropertyTypeNode>& nodes) {
    i32 remaining = 1;
    while (remaining > 0) {
        std::string nm;
        i32 inner_cnt = 0;
        if (!read_fname(pkg, b, p, nm) || !get_pod<i32>(b, p, inner_cnt) || inner_cnt < 0 || inner_cnt > 64) {
            return false;
        }
        nodes.push_back({std::move(nm), inner_cnt});
        remaining = remaining - 1 + inner_cnt;
        if (nodes.size() > 128) return false;
    }
    return true;
}

size_t format_type_node(const std::vector<PropertyTypeNode>& nodes, size_t idx, std::string& out) {
    if (idx >= nodes.size()) return idx;
    out += nodes[idx].name;
    i32 inner = nodes[idx].inner_count;
    size_t next = idx + 1;
    if (inner > 0) {
        out.push_back('(');
        for (i32 i = 0; i < inner; ++i) {
            if (i > 0) out += ", ";
            next = format_type_node(nodes, next, out);
        }
        out.push_back(')');
    }
    return next;
}

struct StructArrayResult {
    std::vector<TaggedPropertyBlock> items;
    bool complete = false;
};
std::string decode_prop_value(const PackageData& pkg,
                              const TaggedProperty& prop,
                              std::span<const u8> payload,
                              int depth = 0, StructArrayResult* elements = nullptr);

bool decode_ue5_tagged_properties_inner(const PackageData& pkg,
                                        std::span<const u8> export_bytes,
                                        bool expect_control_ext,
                                        int depth,
                                        TaggedPropertyBlock& out,
                                        std::string& err_out);

bool decode_simple_elem(const PackageData& pkg, std::string_view elem,
                        std::span<const u8> payload, size_t& p, std::string& out_str) {
    if (elem == "ObjectProperty" || elem == "WeakObjectProperty") {
        i32 idx = 0; if (!get_pod<i32>(payload, p, idx)) return false;
        out_str = resolve_pkg_index(pkg, idx); return true;
    }
    if (elem == "IntProperty") {
        i32 v = 0; if (!get_pod<i32>(payload, p, v)) return false;
        out_str = std::to_string(v); return true;
    }
    if (elem == "UInt32Property") {
        u32 v = 0; if (!get_pod<u32>(payload, p, v)) return false;
        out_str = std::to_string(v); return true;
    }
    if (elem == "Int64Property") {
        i64 v = 0; if (!get_pod<i64>(payload, p, v)) return false;
        out_str = std::to_string(v); return true;
    }
    if (elem == "FloatProperty") {
        float v = 0; if (!get_pod<float>(payload, p, v)) return false;
        out_str = fmt_float(v); return true;
    }
    if (elem == "DoubleProperty") {
        double v = 0; if (!get_pod<double>(payload, p, v)) return false;
        out_str = fmt_float(v); return true;
    }
    if (elem == "BoolProperty" || elem == "ByteProperty") {
        u8 v = 0; if (!get_pod<u8>(payload, p, v)) return false;
        out_str = (elem == "BoolProperty") ? (v ? "true" : "false") : std::to_string(v);
        return true;
    }
    if (elem == "NameProperty" || elem == "EnumProperty") {
        std::string nm; if (!read_fname(pkg, payload, p, nm)) return false;
        out_str = quote_vsl(nm); return true;
    }
    if (elem == "StrProperty") {
        std::string s; if (!get_fstring(payload, p, s)) return false;
        out_str = quote_vsl(s); return true;
    }
    return false;
}

std::string decode_struct_value(const PackageData& pkg,
                                const TaggedProperty& prop,
                                std::span<const u8> payload,
                                int depth) {
    const std::string struct_name = (prop.type_nodes.size() >= 2) ? prop.type_nodes[1].name : "";
    size_t p = 0;

    // 1. Common native/binary UE4 & UE5 structs (LWC double precision for UE5 >= 1004; float for legacy)
    const bool lwc = (pkg.summary.ue5_version >= kUE5LargeWorldCoordinates);
    if (struct_name == "Guid" && payload.size() == 16) {
        return quote_vsl(format_ue_guid_from_disk(payload));
    }
    if (struct_name == "LinearColor" && payload.size() == 16) {
        float r = 0, g = 0, b = 0, a = 0;
        get_pod(payload, p, r); get_pod(payload, p, g); get_pod(payload, p, b); get_pod(payload, p, a);
        return "{ R = " + fmt_float(r) + ", G = " + fmt_float(g) +
               ", B = " + fmt_float(b) + ", A = " + fmt_float(a) + " }";
    }
    if (struct_name == "Color" && payload.size() == 4) {
        u8 b = 0, g = 0, r = 0, a = 0;
        get_pod(payload, p, b); get_pod(payload, p, g); get_pod(payload, p, r); get_pod(payload, p, a);
        return "{ R = " + std::to_string(r) + ", G = " + std::to_string(g) +
               ", B = " + std::to_string(b) + ", A = " + std::to_string(a) + " }";
    }
    if ((struct_name == "Vector" || struct_name == "Vector3d") && payload.size() == 24) {
        double x = 0, y = 0, z = 0;
        get_pod(payload, p, x); get_pod(payload, p, y); get_pod(payload, p, z);
        return "{ X = " + fmt_float(x) + ", Y = " + fmt_float(y) + ", Z = " + fmt_float(z) + " }";
    }
    if ((struct_name == "Vector3f" || (struct_name == "Vector" && !lwc)) && payload.size() == 12) {
        float x = 0, y = 0, z = 0;
        get_pod(payload, p, x); get_pod(payload, p, y); get_pod(payload, p, z);
        return "{ X = " + fmt_float(x) + ", Y = " + fmt_float(y) + ", Z = " + fmt_float(z) + " }";
    }
    if ((struct_name == "Rotator" || struct_name == "Rotator3d") && payload.size() == 24) {
        double pitch = 0, yaw = 0, roll = 0;
        get_pod(payload, p, pitch); get_pod(payload, p, yaw); get_pod(payload, p, roll);
        return "{ Pitch = " + fmt_float(pitch) + ", Yaw = " + fmt_float(yaw) + ", Roll = " + fmt_float(roll) + " }";
    }
    if ((struct_name == "Rotator3f" || (struct_name == "Rotator" && !lwc)) && payload.size() == 12) {
        float pitch = 0, yaw = 0, roll = 0;
        get_pod(payload, p, pitch); get_pod(payload, p, yaw); get_pod(payload, p, roll);
        return "{ Pitch = " + fmt_float(pitch) + ", Yaw = " + fmt_float(yaw) + ", Roll = " + fmt_float(roll) + " }";
    }
    if ((struct_name == "Vector2D" || struct_name == "Vector2d") && payload.size() == 16) {
        double x = 0, y = 0;
        get_pod(payload, p, x); get_pod(payload, p, y);
        return "{ X = " + fmt_float(x) + ", Y = " + fmt_float(y) + " }";
    }
    if ((struct_name == "Vector2f" || (struct_name == "Vector2D" && !lwc)) && payload.size() == 8) {
        float x = 0, y = 0;
        get_pod(payload, p, x); get_pod(payload, p, y);
        return "{ X = " + fmt_float(x) + ", Y = " + fmt_float(y) + " }";
    }
    if ((struct_name == "Quat" || struct_name == "Quat4d" || struct_name == "Vector4") && payload.size() == 32) {
        double x = 0, y = 0, z = 0, w = 0;
        get_pod(payload, p, x); get_pod(payload, p, y); get_pod(payload, p, z); get_pod(payload, p, w);
        return "{ X = " + fmt_float(x) + ", Y = " + fmt_float(y) +
               ", Z = " + fmt_float(z) + ", W = " + fmt_float(w) + " }";
    }
    if ((struct_name == "Quat4f" || struct_name == "Vector4f" ||
         ((struct_name == "Quat" || struct_name == "Vector4") && !lwc)) &&
        payload.size() == 16) {
        float x = 0, y = 0, z = 0, w = 0;
        get_pod(payload, p, x); get_pod(payload, p, y); get_pod(payload, p, z); get_pod(payload, p, w);
        return "{ X = " + fmt_float(x) + ", Y = " + fmt_float(y) +
               ", Z = " + fmt_float(z) + ", W = " + fmt_float(w) + " }";
    }
    if (struct_name == "SoftObjectPath") {
        if (pkg.summary.ue5_version >= kUE5SoftObjectPathRemoveAssetPathFNames) {
            std::string pkg_nm, asset_nm, sub;
            if (read_fname(pkg, payload, p, pkg_nm) && read_fname(pkg, payload, p, asset_nm) &&
                get_fstring(payload, p, sub) && p == payload.size()) {
                return "{ Package = " + quote_vsl(pkg_nm) + ", Asset = " + quote_vsl(asset_nm) +
                       ", SubPath = " + quote_vsl(sub) + " }";
            }
        } else if (pkg.summary.ue4_version >= kUE4AddedSoftObjectPath) {
            std::string asset_path, sub;
            if (read_fname(pkg, payload, p, asset_path) && get_fstring(payload, p, sub) &&
                p == payload.size()) {
                return "{ AssetPath = " + quote_vsl(asset_path) +
                       ", SubPath = " + quote_vsl(sub) + " }";
            }
        } else {
            std::string asset_path;
            if (get_fstring(payload, p, asset_path) && p == payload.size()) {
                return "{ AssetPath = " + quote_vsl(asset_path) + " }";
            }
        }
    }

    // 2. Tagged sub-struct (when HasBinaryOrNativeSerialize (0x08) is NOT set)
    const bool is_native = (prop.flags & 0x08u) != 0;
    if (!is_native && depth < 6 && payload.size() >= 8) {
        TaggedPropertyBlock sub;
        std::string serr;
        if (decode_ue5_tagged_properties_inner(pkg, payload, /*expect_control_ext=*/false,
                                               depth + 1, sub, serr) &&
            sub.bytes_consumed == payload.size()) {
            std::ostringstream oss;
            write_projected_fields(oss, sub);
            return oss.str();
        }
    }

    return quote_vsl("hex:" + bytes_to_hex(payload));
}

std::string decode_prop_value(const PackageData& pkg,
                              const TaggedProperty& prop,
                              std::span<const u8> payload,
                              int depth, StructArrayResult* elements) {
    if (prop.type_nodes.empty()) return quote_vsl(bytes_to_hex(payload));
    const std::string& root_type = prop.type_nodes[0].name;
    size_t p = 0;

    if (root_type == "BoolProperty") {
        return prop.bool_val ? "true" : "false";
    }
    if (root_type == "StructProperty") {
        return decode_struct_value(pkg, prop, payload, depth);
    }
    if (root_type == "IntProperty" && payload.size() == 4) {
        i32 v = 0; get_pod(payload, p, v); return std::to_string(v);
    }
    if (root_type == "Int8Property" && payload.size() == 1) {
        std::int8_t v = 0; get_pod(payload, p, v); return std::to_string(v);
    }
    if (root_type == "Int16Property" && payload.size() == 2) {
        std::int16_t v = 0; get_pod(payload, p, v); return std::to_string(v);
    }
    if (root_type == "Int64Property" && payload.size() == 8) {
        i64 v = 0; get_pod(payload, p, v); return std::to_string(v);
    }
    if (root_type == "UInt16Property" && payload.size() == 2) {
        u16 v = 0; get_pod(payload, p, v); return std::to_string(v);
    }
    if (root_type == "UInt32Property" && payload.size() == 4) {
        u32 v = 0; get_pod(payload, p, v); return std::to_string(v);
    }
    if (root_type == "UInt64Property" && payload.size() == 8) {
        u64 v = 0; get_pod(payload, p, v); return std::to_string(v);
    }
    if (root_type == "ByteProperty") {
        if (payload.size() == 1) {
            u8 v = 0; get_pod(payload, p, v); return std::to_string(v);
        }
        if (payload.size() == 8) {
            std::string nm;
            if (read_fname(pkg, payload, p, nm)) return quote_vsl(nm);
        }
    }
    if (root_type == "EnumProperty" && payload.size() == 8) {
        std::string nm;
        if (read_fname(pkg, payload, p, nm)) return quote_vsl(nm);
    }
    if (root_type == "FloatProperty" && payload.size() == 4) {
        float v = 0; get_pod(payload, p, v); return fmt_float(v);
    }
    if (root_type == "DoubleProperty" && payload.size() == 8) {
        double v = 0; get_pod(payload, p, v); return fmt_float(v);
    }
    if (root_type == "StrProperty") {
        std::string s;
        if (get_fstring(payload, p, s) && p == payload.size()) return quote_vsl(s);
    }
    if (root_type == "NameProperty" && payload.size() == 8) {
        std::string nm;
        if (read_fname(pkg, payload, p, nm)) return quote_vsl(nm);
    }
    if ((root_type == "ObjectProperty" || root_type == "WeakObjectProperty") && payload.size() == 4) {
        i32 idx = 0; get_pod(payload, p, idx); return resolve_pkg_index(pkg, idx);
    }
    if (root_type == "ArrayProperty" && prop.type_nodes.size() >= 2) {
        const std::string& elem = prop.type_nodes[1].name;
        u32 cnt = 0;
        if (get_pod<u32>(payload, p, cnt) && cnt <= 4096) {
            if (cnt == 0 && p == payload.size()) {
                if (elements) elements->complete = true;
                return "[]";
            }
            if (elem == "StructProperty" && depth < 6) {
                std::string elem_struct_name;
                if (prop.is_legacy_tag) {
                    // Legacy UE4 / UE5.0-5.3 ArrayProperty(StructProperty) has a leading inner FPropertyTag
                    std::string inner_nm, inner_ty;
                    i32 inner_sz = 0, inner_idx = 0;
                    if (!read_fname(pkg, payload, p, inner_nm) ||
                        !read_fname(pkg, payload, p, inner_ty) ||
                        inner_ty != "StructProperty" ||
                        !get_pod<i32>(payload, p, inner_sz) ||
                        !get_pod<i32>(payload, p, inner_idx) ||
                        !read_fname(pkg, payload, p, elem_struct_name)) {
                        return quote_vsl("hex:" + bytes_to_hex(payload));
                    }
                    if (pkg.summary.ue4_version >= kUE4StructGuidInPropertyTag) {
                        if (p + 16 > payload.size()) return quote_vsl("hex:" + bytes_to_hex(payload));
                        p += 16;
                    }
                    if (pkg.summary.ue4_version >= kUE4PropertyGuidInPropertyTag) {
                        u8 hg = 0;
                        if (!get_pod<u8>(payload, p, hg)) return quote_vsl("hex:" + bytes_to_hex(payload));
                        if (hg != 0) {
                            if (p + 16 > payload.size()) return quote_vsl("hex:" + bytes_to_hex(payload));
                            p += 16;
                        }
                    }
                    if (pkg.summary.ue5_version >= kUE5PropertyTagExtension) {
                        u8 ext = 0;
                        if (!get_pod<u8>(payload, p, ext)) return quote_vsl("hex:" + bytes_to_hex(payload));
                        if ((ext & 0x02u) != 0) { if (p + 2 > payload.size()) return quote_vsl("hex:" + bytes_to_hex(payload)); p += 2; }
                        if ((ext & 0x04u) != 0) { if (p + 1 > payload.size()) return quote_vsl("hex:" + bytes_to_hex(payload)); p += 1; }
                    }
                } else if (prop.type_nodes.size() >= 3) {
                    elem_struct_name = prop.type_nodes[2].name;
                }

                const bool lwc = (pkg.summary.ue5_version >= kUE5LargeWorldCoordinates);
                size_t fixed_sz = 0;
                if (elem_struct_name == "Guid" || elem_struct_name == "LinearColor") fixed_sz = 16;
                else if (elem_struct_name == "Color") fixed_sz = 4;
                else if (elem_struct_name == "Vector" || elem_struct_name == "Rotator") fixed_sz = lwc ? 24 : 12;
                else if (elem_struct_name == "Vector3d" || elem_struct_name == "Rotator3d") fixed_sz = 24;
                else if (elem_struct_name == "Vector3f" || elem_struct_name == "Rotator3f") fixed_sz = 12;
                else if (elem_struct_name == "Vector2D") fixed_sz = lwc ? 16 : 8;
                else if (elem_struct_name == "Vector2d") fixed_sz = 16;
                else if (elem_struct_name == "Vector2f") fixed_sz = 8;
                else if (elem_struct_name == "Quat" || elem_struct_name == "Vector4") fixed_sz = lwc ? 32 : 16;

                std::ostringstream oss;
                oss << "[";
                bool ok = true;
                if (fixed_sz > 0 && cnt * fixed_sz == payload.size() - p) {
                    TaggedProperty elem_prop;
                    elem_prop.type_nodes = {{"StructProperty", 1}, {elem_struct_name, 0}};
                    elem_prop.flags = 0x08u;
                    for (u32 i = 0; i < cnt; ++i) {
                        if (i > 0) oss << ", ";
                        oss << decode_struct_value(pkg, elem_prop, payload.subspan(p, fixed_sz), depth + 1);
                        p += fixed_sz;
                    }
                } else {
                    for (u32 i = 0; i < cnt; ++i) {
                        if (i > 0) oss << ", ";
                        TaggedPropertyBlock sub;
                        std::string serr;
                        if (!decode_ue5_tagged_properties_inner(pkg, payload.subspan(p),
                                                                /*expect_control_ext=*/false,
                                                                depth + 1, sub, serr)) {
                            ok = false;
                            break;
                        }
                        write_projected_fields(oss, sub);
                        p += sub.bytes_consumed;
                        if (elements) elements->items.push_back(std::move(sub));
                    }
                }
                if (ok && p == payload.size()) {
                    if (elements) elements->complete = elements->items.size() == cnt;
                    oss << "]";
                    return oss.str();
                }
            } else {
                std::ostringstream oss;
                oss << "[";
                bool ok = true;
                for (u32 i = 0; i < cnt; ++i) {
                    if (i > 0) oss << ", ";
                    std::string es;
                    if (!decode_simple_elem(pkg, elem, payload, p, es)) { ok = false; break; }
                    oss << es;
                }
                if (ok && p == payload.size()) {
                    oss << "]";
                    return oss.str();
                }
            }
        }
    }
    if (root_type == "SetProperty" && prop.type_nodes.size() >= 2) {
        const std::string& elem = prop.type_nodes[1].name;
        u32 num_removed = 0, cnt = 0;
        if (get_pod<u32>(payload, p, num_removed) && num_removed == 0 &&
            get_pod<u32>(payload, p, cnt) && cnt <= 4096) {
            std::ostringstream oss;
            oss << "[";
            bool ok = true;
            for (u32 i = 0; i < cnt; ++i) {
                if (i > 0) oss << ", ";
                std::string es;
                if (!decode_simple_elem(pkg, elem, payload, p, es)) { ok = false; break; }
                oss << es;
            }
            if (ok && p == payload.size()) {
                oss << "]";
                return oss.str();
            }
        }
    }
    if (root_type == "MapProperty" && prop.type_nodes.size() >= 3) {
        const std::string& key_ty = prop.type_nodes[1].name;
        // Skip inner nodes of key_ty to find val_ty
        size_t val_idx = 2;
        i32 skip = prop.type_nodes[1].inner_count;
        while (skip > 0 && val_idx < prop.type_nodes.size()) {
            skip = skip - 1 + prop.type_nodes[val_idx].inner_count;
            ++val_idx;
        }
        if (val_idx < prop.type_nodes.size()) {
            const std::string& val_ty = prop.type_nodes[val_idx].name;
            u32 num_removed = 0, cnt = 0;
            if (get_pod<u32>(payload, p, num_removed) && num_removed == 0 &&
                get_pod<u32>(payload, p, cnt) && cnt <= 4096) {
                std::ostringstream oss;
                oss << "[";
                bool ok = true;
                for (u32 i = 0; i < cnt; ++i) {
                    if (i > 0) oss << ", ";
                    std::string ks, vs;
                    if (!decode_simple_elem(pkg, key_ty, payload, p, ks) ||
                        !decode_simple_elem(pkg, val_ty, payload, p, vs)) {
                        ok = false;
                        break;
                    }
                    oss << "{ key = " << ks << ", val = " << vs << " }";
                }
                if (ok && p == payload.size()) {
                    oss << "]";
                    return oss.str();
                }
            }
        }
    }
    return quote_vsl("hex:" + bytes_to_hex(payload));
}

bool decode_ue5_tagged_properties_inner(const PackageData& pkg,
                                        std::span<const u8> export_bytes,
                                        bool expect_control_ext,
                                        int depth,
                                        TaggedPropertyBlock& out,
                                        std::string& err_out) {
    out = {};
    const bool legacy_tag = (pkg.summary.ue5_version < kUE5PropertyTagCompleteTypeName);
    const i32 ue4_ver = pkg.summary.ue4_version;
    const i32 ue5_ver = pkg.summary.ue5_version;
    size_t p = 0;

    if (expect_control_ext && ue5_ver >= kUE5PropertyTagExtension) {
        if (!get_pod<u8>(export_bytes, p, out.control_ext)) {
            err_out = "truncated control extension byte";
            return false;
        }
        out.has_control_ext = true;
        if ((out.control_ext & 0x02u) != 0) {
            u8 ov_op = 0;
            if (!get_pod<u8>(export_bytes, p, ov_op)) {
                err_out = "truncated overridable control header";
                return false;
            }
        }
    }

    auto skip_prop_extensions = [&](size_t& cur) -> bool {
        u8 ext = 0;
        if (!get_pod<u8>(export_bytes, cur, ext)) return false;
        if ((ext & 0x02u) != 0) { if (cur + 2 > export_bytes.size()) return false; cur += 2; }
        if ((ext & 0x04u) != 0) { if (cur + 1 > export_bytes.size()) return false; cur += 1; }
        return true;
    };

    while (p < export_bytes.size()) {
        const size_t tag_start = p;
        std::string prop_name;
        if (!read_fname(pkg, export_bytes, p, prop_name)) {
            err_out = "failed to read property FName";
            return false;
        }
        if (is_none_name(prop_name)) {
            out.terminator_offset = tag_start;
            out.bytes_consumed = p;
            if (depth == 0 && p < export_bytes.size()) {
                out.remaining_tail.assign(export_bytes.begin() + static_cast<std::ptrdiff_t>(p),
                                          export_bytes.end());
            }
            return true;
        }

        TaggedProperty prop;
        prop.name = std::move(prop_name);
        prop.tag_offset = tag_start;

        if (legacy_tag) {
            prop.is_legacy_tag = true;
            std::string root_type;
            if (!read_fname(pkg, export_bytes, p, root_type)) {
                err_out = "failed to read legacy property Type for " + prop.name;
                return false;
            }
            prop.size_field_offset = p;
            prop.has_size_field = true;
            if (!get_pod<i32>(export_bytes, p, prop.size) || prop.size < 0) {
                err_out = "invalid legacy property Size for " + prop.name;
                return false;
            }
            if (!get_pod<i32>(export_bytes, p, prop.array_index)) {
                err_out = "truncated legacy property ArrayIndex for " + prop.name;
                return false;
            }

            if (root_type == "StructProperty") {
                std::string struct_name;
                if (!read_fname(pkg, export_bytes, p, struct_name)) {
                    err_out = "truncated legacy StructName for " + prop.name;
                    return false;
                }
                if (ue4_ver >= kUE4StructGuidInPropertyTag) {
                    if (p + 16 > export_bytes.size()) {
                        err_out = "truncated legacy StructGuid for " + prop.name;
                        return false;
                    }
                    prop.struct_guid = format_ue_guid_from_disk(export_bytes.subspan(p, 16));
                    p += 16;
                }
                prop.type_nodes.push_back({root_type, 1});
                prop.type_nodes.push_back({std::move(struct_name), 0});
            } else if (root_type == "BoolProperty") {
                prop.value_offset = p;
                prop.value_size = 1;
                u8 bv = 0;
                if (!get_pod<u8>(export_bytes, p, bv)) {
                    err_out = "truncated legacy BoolProperty value for " + prop.name;
                    return false;
                }
                prop.bool_val = (bv != 0);
                prop.type_nodes.push_back({root_type, 0});
            } else if (root_type == "ByteProperty" || root_type == "EnumProperty") {
                std::string enum_name;
                if (!read_fname(pkg, export_bytes, p, enum_name)) {
                    err_out = "truncated legacy EnumName for " + prop.name;
                    return false;
                }
                if (!is_none_name(enum_name)) {
                    prop.type_nodes.push_back({root_type, 1});
                    prop.type_nodes.push_back({std::move(enum_name), 0});
                } else {
                    prop.type_nodes.push_back({root_type, 0});
                }
            } else if (root_type == "OptionalProperty" ||
                       (root_type == "ArrayProperty" && ue4_ver >= kUE4ArrayPropertyInnerTags) ||
                       (root_type == "SetProperty" && ue4_ver >= kUE4PropertyTagSetMapSupport)) {
                std::string inner_type;
                if (!read_fname(pkg, export_bytes, p, inner_type)) {
                    err_out = "truncated legacy InnerType for " + prop.name;
                    return false;
                }
                prop.type_nodes.push_back({root_type, 1});
                prop.type_nodes.push_back({std::move(inner_type), 0});
            } else if (root_type == "MapProperty" && ue4_ver >= kUE4PropertyTagSetMapSupport) {
                std::string key_type, val_type;
                if (!read_fname(pkg, export_bytes, p, key_type) ||
                    !read_fname(pkg, export_bytes, p, val_type)) {
                    err_out = "truncated legacy MapProperty Key/ValueType for " + prop.name;
                    return false;
                }
                prop.type_nodes.push_back({root_type, 2});
                prop.type_nodes.push_back({std::move(key_type), 0});
                prop.type_nodes.push_back({std::move(val_type), 0});
            } else {
                prop.type_nodes.push_back({root_type, 0});
            }

            if (ue4_ver >= kUE4PropertyGuidInPropertyTag) {
                u8 has_guid = 0;
                if (!get_pod<u8>(export_bytes, p, has_guid)) {
                    err_out = "truncated legacy HasPropertyGuid for " + prop.name;
                    return false;
                }
                if (has_guid != 0) {
                    if (p + 16 > export_bytes.size()) {
                        err_out = "truncated legacy PropertyGuid for " + prop.name;
                        return false;
                    }
                    prop.prop_guid = format_ue_guid_from_disk(export_bytes.subspan(p, 16));
                    p += 16;
                }
            }
            if (ue5_ver >= kUE5PropertyTagExtension) {
                if (!skip_prop_extensions(p)) {
                    err_out = "truncated legacy PropertyExtensions for " + prop.name;
                    return false;
                }
            }
            format_type_node(prop.type_nodes, 0, prop.type_display);
        } else {
            if (!read_type_name(pkg, export_bytes, p, prop.type_nodes)) {
                err_out = "failed to read FPropertyTypeName for " + prop.name;
                return false;
            }
            format_type_node(prop.type_nodes, 0, prop.type_display);

            prop.size_field_offset = p;
            prop.has_size_field = true;
            if (!get_pod<i32>(export_bytes, p, prop.size) || prop.size < 0) {
                err_out = "invalid property Size for " + prop.name;
                return false;
            }
            const size_t flags_off = p;
            if (!get_pod<u8>(export_bytes, p, prop.flags)) {
                err_out = "truncated property Flags for " + prop.name;
                return false;
            }
            prop.bool_val = (prop.flags & 0x10u) != 0;
            if (!prop.type_nodes.empty() && prop.type_nodes[0].name == "BoolProperty") {
                prop.value_offset = flags_off;
                prop.value_size = 1;
            }

            if ((prop.flags & 0x01u) != 0) {
                if (!get_pod<i32>(export_bytes, p, prop.array_index)) return false;
            }
            if ((prop.flags & 0x02u) != 0) {
                if (p + 16 > export_bytes.size()) return false;
                prop.prop_guid = format_ue_guid_from_disk(export_bytes.subspan(p, 16));
                p += 16;
            }
            if ((prop.flags & 0x04u) != 0) {
                if (!skip_prop_extensions(p)) return false;
            }
        }

        auto check_fixed_width = [&](const TaggedProperty& pr) -> bool {
            if (pr.type_nodes.empty()) return false;
            const std::string& rt = pr.type_nodes[0].name;
            if (rt == "BoolProperty") return true;
            if (rt == "Int8Property" || rt == "Int16Property" || rt == "IntProperty" ||
                rt == "Int64Property" || rt == "UInt16Property" || rt == "UInt32Property" ||
                rt == "UInt64Property" || rt == "FloatProperty" || rt == "DoubleProperty") {
                return pr.value_size > 0;
            }
            if (rt == "ByteProperty") return pr.value_size == 1;  // numeric byte only (not 8B FName enum)
            if (rt == "StructProperty" && pr.type_nodes.size() >= 2) {
                const std::string& sn = pr.type_nodes[1].name;
                if (sn == "Color" && pr.value_size == 4) return true;
                if (sn == "LinearColor" && pr.value_size == 16) return true;
                if ((sn == "Vector" || sn == "Vector3d" || sn == "Vector3f" ||
                     sn == "Rotator" || sn == "Rotator3d" || sn == "Rotator3f") &&
                    (pr.value_size == 12 || pr.value_size == 24)) return true;
                if ((sn == "Vector2D" || sn == "Vector2d" || sn == "Vector2f") &&
                    (pr.value_size == 8 || pr.value_size == 16)) return true;
                if ((sn == "Quat" || sn == "Quat4d" || sn == "Quat4f" ||
                     sn == "Vector4" || sn == "Vector4f") &&
                    (pr.value_size == 16 || pr.value_size == 32)) return true;
            }
            return false;
        };

        const bool is_bool = (!prop.type_nodes.empty() && prop.type_nodes[0].name == "BoolProperty");
        const bool skipped = (!legacy_tag && (prop.flags & 0x20u) != 0);
        if (!is_bool && !skipped) {
            size_t sz = static_cast<size_t>(prop.size);
            if (sz > export_bytes.size() - p) {
                err_out = "property payload out of bounds for " + prop.name;
                return false;
            }
            prop.value_offset = p;
            prop.value_size = sz;
            auto payload = export_bytes.subspan(p, sz);
            prop.raw_value.assign(payload.begin(), payload.end());
            prop.vsl_value = decode_prop_value(pkg, prop, payload, depth);
            prop.is_in_place_patchable = check_fixed_width(prop);
            p += sz;
        } else if (is_bool) {
            prop.vsl_value = prop.bool_val ? "true" : "false";
            prop.is_in_place_patchable = true;
        } else {
            prop.vsl_value = "null";
        }
        prop.total_end_offset = p;

        out.props.push_back(std::move(prop));
    }

    err_out = "reached end of export bytes without 'None' property terminator";
    return false;
}

}  // namespace

bool decode_struct_array(const PackageData& pkg, const TaggedProperty& prop,
                         std::vector<TaggedPropertyBlock>& elements) {
    elements.clear();
    if (prop.type_nodes.size() < 2 || prop.type_nodes[0].name != "ArrayProperty" ||
        prop.type_nodes[1].name != "StructProperty") return false;
    StructArrayResult decoded;
    decode_prop_value(pkg, prop, prop.raw_value, 0, &decoded);
    if (!decoded.complete) return false;
    elements.swap(decoded.items);
    return true;
}

bool decode_tagged_properties(const PackageData& pkg,
                              std::span<const u8> export_bytes,
                              TaggedPropertyBlock& out,
                              std::string& err_out) {
    return decode_ue5_tagged_properties_inner(pkg, export_bytes, /*expect_control_ext=*/true,
                                              /*depth=*/0, out, err_out);
}

std::vector<u8> encode_fstring_bytes(std::string_view utf8) {
    std::vector<u8> out;
    if (utf8.empty()) {
        out.resize(4, 0);
        return out;
    }
    bool ascii = true;
    for (unsigned char c : utf8) {
        if (c >= 0x80u) { ascii = false; break; }
    }
    if (ascii) {
        i32 len = static_cast<i32>(utf8.size() + 1);
        out.resize(4 + static_cast<size_t>(len));
        std::memcpy(out.data(), &len, 4);
        std::memcpy(out.data() + 4, utf8.data(), utf8.size());
        out.back() = 0;
        return out;
    }
    std::vector<std::uint16_t> u16;
    for (size_t i = 0; i < utf8.size();) {
        u32 cp = 0;
        unsigned char c0 = static_cast<unsigned char>(utf8[i]);
        if (c0 < 0x80u) { cp = c0; ++i; }
        else if ((c0 & 0xE0u) == 0xC0u && i + 1 < utf8.size()) {
            cp = ((c0 & 0x1Fu) << 6) | (static_cast<unsigned char>(utf8[i + 1]) & 0x3Fu);
            i += 2;
        } else if ((c0 & 0xF0u) == 0xE0u && i + 2 < utf8.size()) {
            cp = ((c0 & 0x0Fu) << 12) |
                 ((static_cast<unsigned char>(utf8[i + 1]) & 0x3Fu) << 6) |
                 (static_cast<unsigned char>(utf8[i + 2]) & 0x3Fu);
            i += 3;
        } else if ((c0 & 0xF8u) == 0xF0u && i + 3 < utf8.size()) {
            cp = ((c0 & 0x07u) << 18) |
                 ((static_cast<unsigned char>(utf8[i + 1]) & 0x3Fu) << 12) |
                 ((static_cast<unsigned char>(utf8[i + 2]) & 0x3Fu) << 6) |
                 (static_cast<unsigned char>(utf8[i + 3]) & 0x3Fu);
            i += 4;
        } else {
            cp = '?';
            ++i;
        }
        if (cp <= 0xFFFFu) {
            u16.push_back(static_cast<std::uint16_t>(cp));
        } else {
            cp -= 0x10000u;
            u16.push_back(static_cast<std::uint16_t>(0xD800u + (cp >> 10)));
            u16.push_back(static_cast<std::uint16_t>(0xDC00u + (cp & 0x3FFu)));
        }
    }
    u16.push_back(0);
    i32 neg_len = -static_cast<i32>(u16.size());
    out.resize(4 + u16.size() * 2);
    std::memcpy(out.data(), &neg_len, 4);
    for (size_t i = 0; i < u16.size(); ++i) {
        std::memcpy(out.data() + 4 + i * 2, &u16[i], 2);
    }
    return out;
}

static bool patch_tagged_property_inner(const PackageData& pkg,
                                        std::span<u8> slice,
                                        bool expect_control_ext,
                                        std::string_view prop_path,
                                        std::span<const u8> new_value_bytes,
                                        int depth,
                                        std::string& err_out) {
    if (depth > 16) {
        err_out = "property nesting too deep";
        return false;
    }
    TaggedPropertyBlock blk;
    if (!decode_ue5_tagged_properties_inner(pkg, slice, expect_control_ext, depth, blk, err_out)) {
        return false;
    }
    const size_t dot = prop_path.find('.');
    const std::string_view head = (dot == std::string_view::npos) ? prop_path : prop_path.substr(0, dot);
    const std::string_view rest = (dot == std::string_view::npos) ? std::string_view{} : prop_path.substr(dot + 1);

    for (const auto& pr : blk.props) {
        if (pr.name != head) continue;
        if (!rest.empty()) {
            if (pr.type_nodes.empty() || pr.type_nodes[0].name != "StructProperty") {
                err_out = "property '" + pr.name + "' is not a StructProperty";
                return false;
            }
            if (pr.value_offset + pr.value_size > slice.size()) {
                err_out = "struct property offset out of bounds";
                return false;
            }
            return patch_tagged_property_inner(
                pkg, slice.subspan(pr.value_offset, pr.value_size), false, rest, new_value_bytes,
                depth + 1, err_out);
        }
        if (!pr.is_in_place_patchable) {
            err_out = "property '" + pr.name + "' (" + pr.type_display +
                      ") is not fixed-width in-place patchable";
            return false;
        }
        if (pr.value_offset + pr.value_size > slice.size()) {
            err_out = "property offset out of bounds";
            return false;
        }
        const bool is_bool = (!pr.type_nodes.empty() && pr.type_nodes[0].name == "BoolProperty");
        if (is_bool) {
            if (new_value_bytes.size() != 1) {
                err_out = "BoolProperty in-place patch expects 1 byte";
                return false;
            }
            const bool val = (new_value_bytes[0] != 0);
            if (pr.is_legacy_tag) {
                slice[pr.value_offset] = val ? 1u : 0u;
            } else {
                if (val) slice[pr.value_offset] |= 0x10u;
                else slice[pr.value_offset] &= static_cast<u8>(~0x10u);
            }
            return true;
        }
        if (new_value_bytes.size() != pr.value_size) {
            err_out = "in-place patch size mismatch for '" + pr.name + "' (expected " +
                      std::to_string(pr.value_size) + ", got " +
                      std::to_string(new_value_bytes.size()) + ")";
            return false;
        }
        std::memcpy(slice.data() + pr.value_offset, new_value_bytes.data(), pr.value_size);
        return true;
    }

    err_out = "property '" + std::string(head) + "' not found";
    return false;
}

bool patch_tagged_property_in_place(const PackageData& pkg,
                                    std::span<u8> export_bytes,
                                    std::string_view prop_name,
                                    std::span<const u8> new_value_bytes,
                                    std::string& err_out) {
    return patch_tagged_property_inner(pkg, export_bytes, true, prop_name, new_value_bytes, 0, err_out);
}

static bool rewrite_tagged_property_inner(const PackageData& pkg,
                                          std::span<const u8> slice,
                                          bool expect_control_ext,
                                          std::string_view prop_path,
                                          std::span<const u8> new_value_bytes,
                                          int depth,
                                          std::vector<u8>& out_slice,
                                          std::string& err_out) {
    if (depth > 16) {
        err_out = "property nesting too deep";
        return false;
    }
    TaggedPropertyBlock blk;
    if (!decode_ue5_tagged_properties_inner(pkg, slice, expect_control_ext, depth, blk, err_out)) {
        return false;
    }
    const size_t dot = prop_path.find('.');
    const std::string_view head = (dot == std::string_view::npos) ? prop_path : prop_path.substr(0, dot);
    const std::string_view rest = (dot == std::string_view::npos) ? std::string_view{} : prop_path.substr(dot + 1);

    for (const auto& pr : blk.props) {
        if (pr.name != head) continue;
        if (!rest.empty()) {
            if (pr.type_nodes.empty() || pr.type_nodes[0].name != "StructProperty") {
                err_out = "property '" + pr.name + "' is not a StructProperty";
                return false;
            }
            if (pr.value_offset + pr.value_size > slice.size()) {
                err_out = "struct property offset out of bounds";
                return false;
            }
            std::vector<u8> new_struct;
            if (!rewrite_tagged_property_inner(
                    pkg, slice.subspan(pr.value_offset, pr.value_size), false, rest,
                    new_value_bytes, depth + 1, new_struct, err_out)) {
                return false;
            }
            return rewrite_tagged_property_inner(
                pkg, slice, expect_control_ext, head, new_struct, depth + 1, out_slice, err_out);
        }
        const bool is_bool = (!pr.type_nodes.empty() && pr.type_nodes[0].name == "BoolProperty");
        if (is_bool) {
            out_slice.assign(slice.begin(), slice.end());
            return patch_tagged_property_inner(
                pkg, out_slice, expect_control_ext, head, new_value_bytes, depth, err_out);
        }
        if (!pr.has_size_field || pr.size_field_offset + 4 > slice.size() ||
            pr.value_offset + pr.value_size > slice.size()) {
            err_out = "property '" + pr.name + "' has invalid layout offsets";
            return false;
        }
        if (new_value_bytes.size() > static_cast<size_t>(std::numeric_limits<i32>::max())) {
            err_out = "rewritten property payload exceeds int32 max";
            return false;
        }
        out_slice.clear();
        out_slice.reserve(slice.size() - pr.value_size + new_value_bytes.size());
        out_slice.insert(out_slice.end(), slice.begin(),
                         slice.begin() + static_cast<std::ptrdiff_t>(pr.value_offset));
        out_slice.insert(out_slice.end(), new_value_bytes.begin(), new_value_bytes.end());
        out_slice.insert(out_slice.end(),
                         slice.begin() + static_cast<std::ptrdiff_t>(pr.value_offset + pr.value_size),
                         slice.end());
        const i32 new_sz = static_cast<i32>(new_value_bytes.size());
        std::memcpy(out_slice.data() + pr.size_field_offset, &new_sz, 4);
        return true;
    }

    err_out = "property '" + std::string(head) + "' not found";
    return false;
}

bool rewrite_tagged_property(const PackageData& pkg,
                             std::span<const u8> export_bytes,
                             std::string_view prop_path,
                             std::span<const u8> new_value_bytes,
                             std::vector<u8>& out_export_bytes,
                             std::string& err_out) {
    return rewrite_tagged_property_inner(pkg, export_bytes, true, prop_path, new_value_bytes, 0,
                                         out_export_bytes, err_out);
}

namespace {

template <typename T>
void append_pod(std::vector<u8>& out, const T& v) {
    const size_t o = out.size();
    out.resize(o + sizeof(T));
    std::memcpy(out.data() + o, &v, sizeof(T));
}

bool find_name_index(const PackageData& pkg, std::string_view name, u32& idx_out) {
    for (size_t i = 0; i < pkg.names.size(); ++i) {
        if (pkg.names[i] == name) {
            idx_out = static_cast<u32>(i);
            return true;
        }
    }
    return false;
}

bool append_fname(const PackageData& pkg, std::vector<u8>& out, std::string_view name,
                  u32 number, std::string& err_out) {
    u32 idx = 0;
    if (!find_name_index(pkg, name, idx)) {
        err_out = "FName '" + std::string(name) + "' not found in package NameMap";
        return false;
    }
    append_pod<u32>(out, idx);
    append_pod<u32>(out, number);
    return true;
}

bool parse_hex_guid_to_disk(std::string_view hex, std::vector<u8>& out) {
    if (hex.size() != 32) return false;
    auto hex_val = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return -1;
    };
    u32 words[4] = {};
    for (int w = 0; w < 4; ++w) {
        u32 val = 0;
        for (int i = 0; i < 8; ++i) {
            int d = hex_val(hex[static_cast<size_t>(w * 8 + i)]);
            if (d < 0) return false;
            val = (val << 4) | static_cast<u32>(d);
        }
        words[w] = val;
    }
    for (u32 w : words) append_pod<u32>(out, w);
    return true;
}

std::string_view short_type_name(std::string_view path) {
    const size_t dot = path.rfind('.');
    return (dot == std::string_view::npos) ? path : path.substr(dot + 1);
}

bool append_bootstrap_type_nodes(const BootstrapProperty& prop,
                                 std::vector<PropertyTypeNode>& out,
                                 int depth,
                                 std::string& err_out) {
    if (depth > 32) {
        err_out = "bootstrap property nesting too deep for '" + prop.name + "'";
        return false;
    }
    if (prop.kind.empty()) {
        err_out = "empty bootstrap property kind for '" + prop.name + "'";
        return false;
    }
    if (prop.kind == "StructProperty" || prop.kind == "EnumProperty") {
        const std::string_view target = short_type_name(prop.target);
        if (!target.empty()) {
            out.push_back({prop.kind, 1});
            out.push_back({std::string(target), 0});
            return true;
        }
        out.push_back({prop.kind, 0});
        return true;
    }
    if (prop.kind == "ByteProperty") {
        const std::string_view target = short_type_name(prop.target);
        if (!target.empty()) {
            out.push_back({prop.kind, 1});
            out.push_back({std::string(target), 0});
            return true;
        }
        out.push_back({prop.kind, 0});
        return true;
    }
    if (prop.kind == "ArrayProperty" || prop.kind == "SetProperty" || prop.kind == "OptionalProperty") {
        if (!prop.element) {
            err_out = "missing element type for '" + prop.name + "' (" + prop.kind + ")";
            return false;
        }
        out.push_back({prop.kind, 1});
        return append_bootstrap_type_nodes(*prop.element, out, depth + 1, err_out);
    }
    if (prop.kind == "MapProperty") {
        if (!prop.key || !prop.value) {
            err_out = "missing key/value type for '" + prop.name + "' (MapProperty)";
            return false;
        }
        out.push_back({prop.kind, 2});
        return append_bootstrap_type_nodes(*prop.key, out, depth + 1, err_out) &&
               append_bootstrap_type_nodes(*prop.value, out, depth + 1, err_out);
    }
    out.push_back({prop.kind, 0});
    return true;
}

bool append_unique_name(std::vector<std::string>& out, std::string_view name) {
    if (name.empty()) return false;
    for (const auto& existing : out) {
        if (existing == name) return false;
    }
    out.emplace_back(name);
    return true;
}

}  // namespace

bool build_type_nodes_from_bootstrap(const BootstrapProperty& prop,
                                     std::vector<PropertyTypeNode>& out,
                                     std::string& err_out) {
    out.clear();
    return append_bootstrap_type_nodes(prop, out, 0, err_out);
}

void collect_required_names(const PropertyWriteSpec& spec, std::vector<std::string>& out) {
    append_unique_name(out, "None");
    append_unique_name(out, spec.name);
    for (const auto& node : spec.type_nodes) {
        append_unique_name(out, node.name);
    }
}

bool encode_fname_bytes(const PackageData& pkg, std::string_view name,
                        std::vector<u8>& out, std::string& err_out, u32 number) {
    out.clear();
    return append_fname(pkg, out, name, number, err_out);
}

std::vector<u8> encode_object_property_bytes(i32 pkg_index) {
    std::vector<u8> out;
    append_pod<i32>(out, pkg_index);
    return out;
}

bool encode_enum_property_bytes(const PackageData& pkg, std::string_view enum_value,
                                std::vector<u8>& out, std::string& err_out) {
    return encode_fname_bytes(pkg, enum_value, out, err_out, 0);
}

bool encode_array_property_payload(const PackageData& pkg,
                                   const std::vector<std::vector<u8>>& elements,
                                   std::vector<u8>& out, std::string& err_out,
                                   const PropertyWriteSpec* legacy_struct_tag) {
    if (elements.size() > static_cast<size_t>(std::numeric_limits<u32>::max())) {
        err_out = "array element count exceeds uint32 max";
        return false;
    }
    out.clear();
    append_pod<u32>(out, static_cast<u32>(elements.size()));
    if (legacy_struct_tag && pkg.summary.ue5_version < kUE5PropertyTagCompleteTypeName) {
        PropertyWriteSpec hdr = *legacy_struct_tag;
        hdr.payload.clear();
        std::vector<u8> hdr_bytes;
        if (!encode_tagged_property(pkg, hdr, hdr_bytes, err_out)) return false;
        out.insert(out.end(), hdr_bytes.begin(), hdr_bytes.end());
    }
    for (const auto& elem : elements) {
        out.insert(out.end(), elem.begin(), elem.end());
    }
    return true;
}

bool encode_set_property_payload(const std::vector<std::vector<u8>>& elements,
                                 std::vector<u8>& out, std::string& err_out) {
    if (elements.size() > static_cast<size_t>(std::numeric_limits<u32>::max())) {
        err_out = "set element count exceeds uint32 max";
        return false;
    }
    out.clear();
    append_pod<u32>(out, 0u);
    append_pod<u32>(out, static_cast<u32>(elements.size()));
    for (const auto& elem : elements) {
        out.insert(out.end(), elem.begin(), elem.end());
    }
    return true;
}

bool encode_map_property_payload(const std::vector<std::pair<std::vector<u8>, std::vector<u8>>>& entries,
                                 std::vector<u8>& out, std::string& err_out) {
    if (entries.size() > static_cast<size_t>(std::numeric_limits<u32>::max())) {
        err_out = "map entry count exceeds uint32 max";
        return false;
    }
    out.clear();
    append_pod<u32>(out, 0u);
    append_pod<u32>(out, static_cast<u32>(entries.size()));
    for (const auto& [k, v] : entries) {
        out.insert(out.end(), k.begin(), k.end());
        out.insert(out.end(), v.begin(), v.end());
    }
    return true;
}

bool encode_struct_property_payload(const PackageData& pkg,
                                    std::span<const PropertyWriteSpec> fields,
                                    std::vector<u8>& out, std::string& err_out) {
    out.clear();
    for (const auto& f : fields) {
        std::vector<u8> encoded;
        if (!encode_tagged_property(pkg, f, encoded, err_out)) return false;
        out.insert(out.end(), encoded.begin(), encoded.end());
    }
    return append_fname(pkg, out, "None", 0, err_out);
}

bool encode_tagged_property(const PackageData& pkg,
                            const PropertyWriteSpec& spec,
                            std::vector<u8>& out,
                            std::string& err_out) {
    if (spec.name.empty() || spec.type_nodes.empty()) {
        err_out = "PropertyWriteSpec requires non-empty name and type_nodes";
        return false;
    }
    if (spec.payload.size() > static_cast<size_t>(std::numeric_limits<i32>::max())) {
        err_out = "property payload exceeds int32 max";
        return false;
    }
    const bool legacy_tag = (pkg.summary.ue5_version < kUE5PropertyTagCompleteTypeName);
    const i32 ue4_ver = pkg.summary.ue4_version;
    const i32 ue5_ver = pkg.summary.ue5_version;
    const std::string& root_type = spec.type_nodes[0].name;
    const bool is_bool = (root_type == "BoolProperty");

    out.clear();
    if (!append_fname(pkg, out, spec.name, 0, err_out)) return false;

    if (legacy_tag) {
        if (!append_fname(pkg, out, root_type, 0, err_out)) return false;
        append_pod<i32>(out, is_bool ? 0 : static_cast<i32>(spec.payload.size()));
        append_pod<i32>(out, spec.array_index);

        if (root_type == "StructProperty") {
            if (spec.type_nodes.size() < 2) {
                err_out = "StructProperty missing struct type name for '" + spec.name + "'";
                return false;
            }
            if (!append_fname(pkg, out, spec.type_nodes[1].name, 0, err_out)) return false;
            if (ue4_ver >= kUE4StructGuidInPropertyTag) {
                if (spec.struct_guid.empty()) {
                    out.resize(out.size() + 16, 0);
                } else if (!parse_hex_guid_to_disk(spec.struct_guid, out)) {
                    err_out = "invalid struct_guid for '" + spec.name + "'";
                    return false;
                }
            }
        } else if (is_bool) {
            out.push_back(spec.bool_val ? 1u : 0u);
        } else if (root_type == "ByteProperty" || root_type == "EnumProperty") {
            const std::string_view enum_nm =
                (spec.type_nodes.size() >= 2) ? std::string_view(spec.type_nodes[1].name) : "None";
            if (!append_fname(pkg, out, enum_nm, 0, err_out)) return false;
        } else if (root_type == "OptionalProperty" ||
                   (root_type == "ArrayProperty" && ue4_ver >= kUE4ArrayPropertyInnerTags) ||
                   (root_type == "SetProperty" && ue4_ver >= kUE4PropertyTagSetMapSupport)) {
            if (spec.type_nodes.size() < 2) {
                err_out = root_type + " missing inner type name for '" + spec.name + "'";
                return false;
            }
            if (!append_fname(pkg, out, spec.type_nodes[1].name, 0, err_out)) return false;
        } else if (root_type == "MapProperty" && ue4_ver >= kUE4PropertyTagSetMapSupport) {
            if (spec.type_nodes.size() < 3) {
                err_out = "MapProperty missing key/value type names for '" + spec.name + "'";
                return false;
            }
            size_t val_idx = 2;
            i32 skip = spec.type_nodes[1].inner_count;
            while (skip > 0 && val_idx < spec.type_nodes.size()) {
                skip = skip - 1 + spec.type_nodes[val_idx].inner_count;
                ++val_idx;
            }
            if (val_idx >= spec.type_nodes.size()) {
                err_out = "MapProperty value type missing for '" + spec.name + "'";
                return false;
            }
            if (!append_fname(pkg, out, spec.type_nodes[1].name, 0, err_out) ||
                !append_fname(pkg, out, spec.type_nodes[val_idx].name, 0, err_out)) {
                return false;
            }
        }

        if (ue4_ver >= kUE4PropertyGuidInPropertyTag) {
            if (spec.prop_guid.empty()) {
                out.push_back(0u);
            } else {
                out.push_back(1u);
                if (!parse_hex_guid_to_disk(spec.prop_guid, out)) {
                    err_out = "invalid prop_guid for '" + spec.name + "'";
                    return false;
                }
            }
        }
        if (ue5_ver >= kUE5PropertyTagExtension) {
            out.push_back(0u);
        }
    } else {
        i32 remaining = 1;
        for (const auto& node : spec.type_nodes) {
            if (!append_fname(pkg, out, node.name, 0, err_out)) return false;
            append_pod<i32>(out, node.inner_count);
            remaining = remaining - 1 + node.inner_count;
        }
        if (remaining != 0) {
            err_out = "unbalanced FPropertyTypeName tree for '" + spec.name + "'";
            return false;
        }
        append_pod<i32>(out, is_bool ? 0 : static_cast<i32>(spec.payload.size()));
        u8 flags = spec.flags & static_cast<u8>(~0x07u & ~0x10u);
        if (spec.array_index != 0) flags |= 0x01u;
        if (!spec.prop_guid.empty()) flags |= 0x02u;
        if (is_bool && spec.bool_val) flags |= 0x10u;
        out.push_back(flags);
        if ((flags & 0x01u) != 0) append_pod<i32>(out, spec.array_index);
        if ((flags & 0x02u) != 0) {
            if (!parse_hex_guid_to_disk(spec.prop_guid, out)) {
                err_out = "invalid prop_guid for '" + spec.name + "'";
                return false;
            }
        }
    }

    if (!is_bool) {
        out.insert(out.end(), spec.payload.begin(), spec.payload.end());
    }
    return true;
}

bool add_or_replace_tagged_property(const PackageData& pkg,
                                    std::span<const u8> export_bytes,
                                    const PropertyWriteSpec& spec,
                                    std::vector<u8>& out_export_bytes,
                                    std::string& err_out) {
    TaggedPropertyBlock blk;
    if (!decode_ue5_tagged_properties_inner(pkg, export_bytes, true, 0, blk, err_out)) {
        return false;
    }
    std::vector<u8> encoded;
    if (!encode_tagged_property(pkg, spec, encoded, err_out)) return false;

    for (const auto& pr : blk.props) {
        if (pr.name == spec.name && pr.array_index == spec.array_index) {
            if (pr.tag_offset > pr.total_end_offset || pr.total_end_offset > export_bytes.size()) {
                err_out = "existing property byte range out of bounds";
                return false;
            }
            out_export_bytes.clear();
            out_export_bytes.reserve(export_bytes.size() - (pr.total_end_offset - pr.tag_offset) + encoded.size());
            out_export_bytes.insert(out_export_bytes.end(), export_bytes.begin(),
                                    export_bytes.begin() + static_cast<std::ptrdiff_t>(pr.tag_offset));
            out_export_bytes.insert(out_export_bytes.end(), encoded.begin(), encoded.end());
            out_export_bytes.insert(out_export_bytes.end(),
                                    export_bytes.begin() + static_cast<std::ptrdiff_t>(pr.total_end_offset),
                                    export_bytes.end());
            return true;
        }
    }

    if (blk.terminator_offset > export_bytes.size()) {
        err_out = "property terminator offset out of bounds";
        return false;
    }
    out_export_bytes.clear();
    out_export_bytes.reserve(export_bytes.size() + encoded.size());
    out_export_bytes.insert(out_export_bytes.end(), export_bytes.begin(),
                            export_bytes.begin() + static_cast<std::ptrdiff_t>(blk.terminator_offset));
    out_export_bytes.insert(out_export_bytes.end(), encoded.begin(), encoded.end());
    out_export_bytes.insert(out_export_bytes.end(),
                            export_bytes.begin() + static_cast<std::ptrdiff_t>(blk.terminator_offset),
                            export_bytes.end());
    return true;
}

bool add_or_replace_tagged_property_with_bootstrap(const PackageData& pkg,
                                                   const BootstrapRegistry& registry,
                                                   std::string_view class_path,
                                                   std::span<const u8> export_bytes,
                                                   PropertyWriteSpec spec,
                                                   std::vector<u8>& out_export_bytes,
                                                   std::string& err_out) {
    const auto* bp = registry.find_property(class_path, spec.name);
    if (!bp) {
        err_out = "property '" + spec.name + "' not found on bootstrap type '" +
                  std::string(class_path) + "'";
        return false;
    }
    if (!build_type_nodes_from_bootstrap(*bp, spec.type_nodes, err_out)) return false;
    return add_or_replace_tagged_property(pkg, export_bytes, spec, out_export_bytes, err_out);
}

bool remove_tagged_property(const PackageData& pkg,
                            std::span<const u8> export_bytes,
                            std::string_view prop_name,
                            std::vector<u8>& out_export_bytes,
                            std::string& err_out,
                            i32 array_index) {
    TaggedPropertyBlock blk;
    if (!decode_ue5_tagged_properties_inner(pkg, export_bytes, true, 0, blk, err_out)) {
        return false;
    }
    for (const auto& pr : blk.props) {
        if (pr.name == prop_name && pr.array_index == array_index) {
            if (pr.tag_offset > pr.total_end_offset || pr.total_end_offset > export_bytes.size()) {
                err_out = "property byte range out of bounds";
                return false;
            }
            out_export_bytes.clear();
            out_export_bytes.reserve(export_bytes.size() - (pr.total_end_offset - pr.tag_offset));
            out_export_bytes.insert(out_export_bytes.end(), export_bytes.begin(),
                                    export_bytes.begin() + static_cast<std::ptrdiff_t>(pr.tag_offset));
            out_export_bytes.insert(out_export_bytes.end(),
                                    export_bytes.begin() + static_cast<std::ptrdiff_t>(pr.total_end_offset),
                                    export_bytes.end());
            return true;
        }
    }
    err_out = "property '" + std::string(prop_name) + "' not found";
    return false;
}

}  // namespace vsl::ext::ue_asset
