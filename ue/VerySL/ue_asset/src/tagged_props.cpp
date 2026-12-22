#include "vsl/ext/ue_asset/tagged_props.hpp"

#include <bit>
#include <cctype>
#include <cstdio>
#include <cstring>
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
        std::string prop_name;
        if (!read_fname(pkg, export_bytes, p, prop_name)) {
            err_out = "failed to read property FName";
            return false;
        }
        if (is_none_name(prop_name)) {
            out.bytes_consumed = p;
            if (depth == 0 && p < export_bytes.size()) {
                out.remaining_tail.assign(export_bytes.begin() + static_cast<std::ptrdiff_t>(p),
                                          export_bytes.end());
            }
            return true;
        }

        TaggedProperty prop;
        prop.name = std::move(prop_name);

        if (legacy_tag) {
            prop.is_legacy_tag = true;
            std::string root_type;
            if (!read_fname(pkg, export_bytes, p, root_type)) {
                err_out = "failed to read legacy property Type for " + prop.name;
                return false;
            }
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

bool patch_tagged_property_in_place(const PackageData& pkg,
                                    std::span<u8> export_bytes,
                                    std::string_view prop_name,
                                    std::span<const u8> new_value_bytes,
                                    std::string& err_out) {
    TaggedPropertyBlock blk;
    if (!decode_tagged_properties(pkg, export_bytes, blk, err_out)) return false;

    for (const auto& pr : blk.props) {
        if (pr.name != prop_name) continue;
        if (!pr.is_in_place_patchable) {
            err_out = "property '" + pr.name + "' (" + pr.type_display +
                      ") is not fixed-width in-place patchable";
            return false;
        }
        if (pr.value_offset + pr.value_size > export_bytes.size()) {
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
                export_bytes[pr.value_offset] = val ? 1u : 0u;
            } else {
                if (val) export_bytes[pr.value_offset] |= 0x10u;
                else export_bytes[pr.value_offset] &= static_cast<u8>(~0x10u);
            }
            return true;
        }
        if (new_value_bytes.size() != pr.value_size) {
            err_out = "in-place patch size mismatch for '" + pr.name + "' (expected " +
                      std::to_string(pr.value_size) + ", got " +
                      std::to_string(new_value_bytes.size()) + ")";
            return false;
        }
        std::memcpy(export_bytes.data() + pr.value_offset, new_value_bytes.data(), pr.value_size);
        return true;
    }

    err_out = "property '" + std::string(prop_name) + "' not found";
    return false;
}

}  // namespace vsl::ext::ue_asset
