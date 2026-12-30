#include "vsl/ext/ue_asset/tagged_props.hpp"
#include "field_codec.hpp"
#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include "vsl/text/parser.hpp"

#include <algorithm>
#include <bit>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <limits>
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

constexpr i32 kUE4ArrayPropertyInnerTags = 282;
constexpr i32 kUE4StructGuidInPropertyTag = 441;
constexpr i32 kUE4PropertyGuidInPropertyTag = 503;
constexpr i32 kUE4PropertyTagSetMapSupport = 509;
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

bool read_fname(const PackageData& pkg, std::span<const u8> b, size_t& p, std::string& out) {
    u32 idx = 0, num = 0;
    if (!get_pod<u32>(b, p, idx) || !get_pod<u32>(b, p, num)) return false;
    if (idx >= pkg.names.size() || num > INT32_MAX) return false;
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

std::string resolve_pkg_index(const PackageData& pkg, i32 idx) {
    if (idx == 0) return "null";
    if (idx > 0) {
        size_t ei = static_cast<size_t>(idx - 1);
        if (ei < pkg.exports.size()) {
            return quote_vsl("Export:" + std::to_string(idx) + ":" + pkg.exports[ei].object_name);
        }
        return quote_vsl("Export:" + std::to_string(idx));
    }
    size_t ii = static_cast<size_t>(-(idx + 1));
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

bool decode_ue5_tagged_properties_inner(const PackageData& pkg,
                                        std::span<const u8> export_bytes,
                                        bool expect_control_ext,
                                        int depth,
                                        TaggedPropertyBlock& out,
                                        std::string& err_out, bool project = true) {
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
                if (!get_pod<u8>(export_bytes, p, bv) || bv > 1) {
                    err_out = "invalid legacy BoolProperty value for " + prop.name;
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
                if (!get_pod<u8>(export_bytes, p, has_guid) || has_guid > 1) {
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
            if (rt != "StructProperty" && pr.type_nodes.size() != 1) return false;
            if (rt == "ByteProperty" || rt == "Int8Property") return pr.value_size == 1;
            if (rt == "Int16Property" || rt == "UInt16Property") return pr.value_size == 2;
            if (rt == "IntProperty" || rt == "UInt32Property" || rt == "FloatProperty") return pr.value_size == 4;
            if (rt == "Int64Property" || rt == "UInt64Property" || rt == "DoubleProperty") return pr.value_size == 8;
            if (rt == "StructProperty" && pr.type_nodes.size() >= 2) {
                if (pr.type_nodes[0].inner_count != 1 || pr.type_nodes[1].inner_count > 1 ||
                    (pr.type_nodes.size() != 2 && (pr.type_nodes.size() != 3 || pr.type_nodes[2].name != "/Script/CoreUObject"))) return false;
                const std::string& sn = pr.type_nodes[1].name;
                if (sn == "Color") return pr.value_size == 4;
                if (sn == "LinearColor") return pr.value_size == 16;
                const size_t width = sn.ends_with('f') ? 4 : sn.ends_with('d') || ue5_ver >= 1004 ? 8 : 4;
                if (sn == "Vector" || sn == "Vector3d" || sn == "Vector3f" ||
                    sn == "Rotator" || sn == "Rotator3d" || sn == "Rotator3f") return pr.value_size == 3 * width;
                if (sn == "Vector2D" || sn == "Vector2d" || sn == "Vector2f") return pr.value_size == 2 * width;
                if (sn == "Quat" || sn == "Quat4d" || sn == "Quat4f" || sn == "Vector4" || sn == "Vector4d" ||
                    sn == "Vector4f") return pr.value_size == 4 * width;
            }
            return false;
        };

        const bool is_bool = (!prop.type_nodes.empty() && prop.type_nodes[0].name == "BoolProperty");
        const bool skipped = (!legacy_tag && (prop.flags & 0x20u) != 0);
        if (prop.array_index < 0 || (is_bool && prop.size != 0)) {
            err_out = "invalid index or boolean tag size for " + prop.name; return false;
        }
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
            if (project && !field_detail::project(pkg, prop, depth, prop.vsl_value, &prop.has_opaque_children)) {
                prop.opaque_value = true;
                prop.vsl_value = quote_vsl("hex:" + bytes_to_hex(payload));
            }
            prop.is_in_place_patchable = check_fixed_width(prop);
            p += sz;
        } else if (is_bool && !skipped) {
            prop.vsl_value = prop.bool_val ? "true" : "false";
            prop.is_in_place_patchable = prop.size == 0 && prop.type_nodes.size() == 1;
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

std::string field_detail::quote(std::string_view s) { return quote_vsl(s); }

std::string field_detail::object_ref(const PackageData& pkg, i32 index) {
    return resolve_pkg_index(pkg, index);
}

bool field_detail::read_fields(const PackageData& pkg, std::span<const u8> bytes,
                               TaggedPropertyBlock& out, std::string& err_out) {
    return decode_ue5_tagged_properties_inner(pkg, bytes, false, 1, out, err_out, false);
}

bool decode_struct_fields(const PackageData& pkg, std::span<const u8> bytes,
                          TaggedPropertyBlock& out, std::string& err_out) {
    return decode_ue5_tagged_properties_inner(pkg, bytes, false, 1, out, err_out);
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

static bool editable_path(const TaggedPropertyBlock& block, std::string_view path,
                          std::string_view head, std::string& error) {
    if (head.empty() || path.ends_with('.') ||
        std::ranges::count_if(block.props, [&](const auto& p) { return p.name == head; }) != 1) {
        error = "invalid, missing or ambiguous property: " + std::string(head); return false;
    }
    return true;
}

static bool validate_raw_value(const PackageData& pkg, const TaggedProperty& p, std::span<const u8> bytes,
                               std::string& error) {
    if (bytes.size() > size_t(INT32_MAX) || p.is_layout_selector() || p.opaque_value ||
        !p.reflected_type.empty() || (p.flags & 0x20)) {
        error = "protected or invalid property: " + p.name; return false;
    }
    if (std::ranges::equal(bytes, p.raw_value)) return true;
    if (p.is_object_reference() && std::ranges::any_of(bytes, [](u8 v) { return v != 0; })) {
        error = "object assignment requires an owning export: " + p.name; return false;
    }
    TaggedProperty candidate = p;
    candidate.raw_value.assign(bytes.begin(), bytes.end());
    candidate.size = static_cast<i32>(bytes.size());
    candidate.value_size = bytes.size();
    std::string value;
    if (!field_detail::project(pkg, candidate, 0, value)) { error = "invalid raw property value: " + p.name; return false; }
    const auto parsed = text::parse_text("Value = " + value);
    const auto& m = parsed.model;
    std::vector<u8> check;
    if (parsed.diags.has_errors() || m.root_entries.size() != 1 ||
        !encode_field_value(pkg, p, m, m.value_of_entry(m.root_entries.front()), check, error) ||
        !std::ranges::equal(bytes, check)) {
        error = "raw bytes do not match an allowed field edit: " + p.name; return false;
    }
    return true;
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

    if (!editable_path(blk, prop_path, head, err_out)) return false;
    for (const auto& pr : blk.props) {
        if (pr.name != head) continue;
        if (pr.opaque_value || pr.is_layout_selector() || (pr.flags & 0x20u) ||
            (!rest.empty() && ((pr.flags & 0x08u) || field_detail::protected_struct(pr.type_nodes)))) {
            err_out = "cannot edit skipped tags or descend through native serialization";
            return false;
        }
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
            if (new_value_bytes.size() != 1 || new_value_bytes[0] > 1) {
                err_out = "BoolProperty in-place patch expects 0 or 1";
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
        if (!validate_raw_value(pkg, pr, new_value_bytes, err_out)) return false;
        std::memmove(slice.data() + pr.value_offset, new_value_bytes.data(), pr.value_size);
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

    if (!editable_path(blk, prop_path, head, err_out)) return false;
    for (const auto& pr : blk.props) {
        if (pr.name != head) continue;
        if (pr.opaque_value || pr.is_layout_selector() || (pr.flags & 0x20u) ||
            (!rest.empty() && ((pr.flags & 0x08u) || field_detail::protected_struct(pr.type_nodes)))) {
            err_out = "cannot edit skipped tags or descend through native serialization";
            return false;
        }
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
        if (!validate_raw_value(pkg, pr, new_value_bytes, err_out)) return false;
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
    std::vector<u8> candidate;
    if (!rewrite_tagged_property_inner(pkg, export_bytes, true, prop_path, new_value_bytes, 0, candidate, err_out)) return false;
    out_export_bytes.swap(candidate);
    return true;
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
    if (elements.size() > static_cast<size_t>(std::numeric_limits<i32>::max())) {
        err_out = "array element count exceeds int32 max";
        return false;
    }
    std::vector<u8> result;
    append_pod<i32>(result, static_cast<i32>(elements.size()));
    if (legacy_struct_tag && pkg.summary.ue5_version < kUE5PropertyTagCompleteTypeName) {
        if (legacy_struct_tag->type_nodes.empty() || legacy_struct_tag->type_nodes.front().name != "StructProperty" ||
            !legacy_struct_tag->payload.empty()) {
            err_out = "expected an empty legacy struct element tag"; return false;
        }
        auto inner = *legacy_struct_tag;
        for (const auto& elem : elements) {
            if (elem.size() > size_t(std::numeric_limits<i32>::max()) - inner.payload.size()) {
                err_out = "legacy array payload exceeds int32 max"; return false;
            }
            inner.payload.insert(inner.payload.end(), elem.begin(), elem.end());
        }
        std::vector<u8> encoded;
        if (!encode_tagged_property(pkg, inner, encoded, err_out)) return false;
        result.insert(result.end(), encoded.begin(), encoded.end());
    } else {
        for (const auto& elem : elements) result.insert(result.end(), elem.begin(), elem.end());
    }
    out.swap(result);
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
    if (spec.name.empty() || is_none_name(spec.name) || spec.array_index < 0 || spec.type_nodes.empty() ||
        spec.type_nodes.size() > 128) {
        err_out = "PropertyWriteSpec requires a valid name, index and type_nodes";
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
    if (is_bool && (!spec.payload.empty() || spec.type_nodes.size() != 1 || spec.type_nodes[0].inner_count != 0)) {
        err_out = "BoolProperty requires a single tag and no payload"; return false;
    }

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
            if (!remaining || node.inner_count < 0 || node.inner_count > 64 || node.name.empty()) {
                err_out = "invalid FPropertyTypeName tree for '" + spec.name + "'"; return false;
            }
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
    TaggedProperty added;
    added.name = spec.name;
    added.type_nodes = spec.type_nodes;
    if (added.is_layout_selector() || (spec.flags & 0x20) ||
        std::ranges::count_if(blk.props, [&](const auto& p) { return p.name == spec.name && p.array_index == spec.array_index; }) > 1) {
        err_out = "cannot add or replace a protected or ambiguous property"; return false;
    }
    std::vector<u8> candidate;
    for (const auto& pr : blk.props) {
        if (pr.name == spec.name && pr.array_index == spec.array_index) {
            if (!pr.can_remove() || !std::ranges::equal(pr.type_nodes, spec.type_nodes, [](const auto& a, const auto& b) {
                return a.name == b.name && a.inner_count == b.inner_count;
            }) || pr.prop_guid != spec.prop_guid || (pr.flags & ~0x13u) != (spec.flags & ~0x13u) ||
                (pr.type_display != "BoolProperty" && !validate_raw_value(pkg, pr, spec.payload, err_out))) {
                err_out = "unsupported replacement or property identity change: " + pr.name; return false;
            }
            if (pr.tag_offset > pr.total_end_offset || pr.total_end_offset > export_bytes.size()) {
                err_out = "existing property byte range out of bounds";
                return false;
            }
            candidate.reserve(export_bytes.size() - (pr.total_end_offset - pr.tag_offset) + encoded.size());
            candidate.insert(candidate.end(), export_bytes.begin(),
                                    export_bytes.begin() + static_cast<std::ptrdiff_t>(pr.tag_offset));
            candidate.insert(candidate.end(), encoded.begin(), encoded.end());
            candidate.insert(candidate.end(),
                                    export_bytes.begin() + static_cast<std::ptrdiff_t>(pr.total_end_offset),
                                    export_bytes.end());
            out_export_bytes.swap(candidate);
            return true;
        }
    }

    if (blk.terminator_offset > export_bytes.size()) {
        err_out = "property terminator offset out of bounds";
        return false;
    }
    candidate.reserve(export_bytes.size() + encoded.size());
    candidate.insert(candidate.end(), export_bytes.begin(),
                            export_bytes.begin() + static_cast<std::ptrdiff_t>(blk.terminator_offset));
    candidate.insert(candidate.end(), encoded.begin(), encoded.end());
    candidate.insert(candidate.end(),
                            export_bytes.begin() + static_cast<std::ptrdiff_t>(blk.terminator_offset),
                            export_bytes.end());
    TaggedPropertyBlock check;
    if (!decode_tagged_properties(pkg, candidate, check, err_out) || check.props.size() != blk.props.size() + 1 ||
        check.props.back().name != spec.name || check.props.back().array_index != spec.array_index ||
        check.props.back().opaque_value || check.props.back().has_opaque_children) {
        err_out = "new tag failed validation: " + spec.name; return false;
    }
    out_export_bytes.swap(candidate);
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
    if (std::ranges::count_if(blk.props, [&](const auto& p) { return p.name == prop_name && p.array_index == array_index; }) != 1) {
        err_out = "missing or ambiguous tag: " + std::string(prop_name); return false;
    }
    for (const auto& pr : blk.props) {
        if (pr.name == prop_name && pr.array_index == array_index) {
            if (!pr.can_remove()) { err_out = "cannot remove protected property: " + pr.name; return false; }
            if (pr.tag_offset > pr.total_end_offset || pr.total_end_offset > export_bytes.size()) {
                err_out = "property byte range out of bounds";
                return false;
            }
            std::vector<u8> candidate(export_bytes.begin(), export_bytes.begin() + pr.tag_offset);
            candidate.insert(candidate.end(), export_bytes.begin() + pr.total_end_offset, export_bytes.end());
            out_export_bytes.swap(candidate);
            return true;
        }
    }
    err_out = "property '" + std::string(prop_name) + "' not found";
    return false;
}

}  // namespace vsl::ext::ue_asset
