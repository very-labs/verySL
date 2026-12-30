#include "field_codec.hpp"
#include "asset_names.hpp"
#include "bootstrap/reflection_flags.hpp"
#include "instanced_struct.hpp"
#include "local_export.hpp"
#include "material_input.hpp"
#include "movie_channel.hpp"
#include "name_parts.hpp"
#include "pcg_selector.hpp"
#include "reference_import.hpp"
#include "vsl/ext/ue_asset/asset_index.hpp"
#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include "vsl/ext/ue_asset/data_block.hpp"
#include "vsl/ext/ue_asset/graph_pin_codec.hpp"
#include "vsl/ext/ue_asset/table_codec.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <limits>
#include <map>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset {

std::span<const std::string_view> field_detail::archive_enumerators(const PackageData& pkg, const ExportEntry& exp,
        const TaggedProperty& root, std::string_view name, std::span<const PropertyTypeNode> t, std::string_view old) {
    const auto& s = pkg.summary;
    if (!pkg.reflection || t.size() != 2 || t[0].inner_count != 1 || t[1].inner_count || !root.is_legacy_tag || root.array_index ||
        exp.class_index >= 0 || size_t(-i64(exp.class_index)) > pkg.imports.size() || pkg.imports[-(exp.class_index + 1)].is_optional ||
        s.licensee_version || s.ue5_version >= 1012 || (s.package_flags & 0x80002200u) || pkg.reflection->find_type(t[1].name)) return {};
    static constexpr std::string_view tessellation[]{"MTM_NoTessellation", "MTM_FlatTessellation", "MTM_PNTriangles"};
    static constexpr std::string_view mapping[]{"MESP_SceneTextureUV", "MESP_ViewportUV"};
    static constexpr std::string_view transform[]{"EConstraintTransform::Absolute", "EConstraintTransform::Relative"};
    static constexpr std::string_view device[]{"ENeuralDeviceType::CPU", "ENeuralDeviceType::GPU"};
    static constexpr std::string_view usage[]{"ENiagaraScriptParameterUsage::Input", "ENiagaraScriptParameterUsage::Output",
                                              "ENiagaraScriptParameterUsage::InputOutput", "ENiagaraScriptParameterUsage::Local"};
    std::span<const std::string_view> names;
    const auto cls = reflected_class_path(pkg, exp.class_index);
    const auto& type = t[1].name;
    if (t[0].name == "ByteProperty" && !s.ue5_version && s.ue4_version >= 513 && s.ue4_version <= 522) {
        if (cls == "/Script/Engine.Material" && root.name == name && name == "D3D11TessellationMode" && type == "EMaterialTessellationMode")
            names = tessellation;
        else if (cls == "/Script/Engine.MaterialExpressionScreenPosition" && root.name == name && name == "Mapping" &&
                 type == "EMaterialExpressionScreenPositionMapping" && s.find_custom_version("RenderingObject") == 19) names = mapping;
        else if (cls == "/Script/Engine.Rig" && root.name == "TransformBases" && root.type_display == "ArrayProperty(StructProperty)" &&
                 name == "TranformType" && type == "EConstraintTransform") names = transform;
    } else if (t[0].name == "EnumProperty") {
        if (cls == "/Script/NeuralNetworkInference.NeuralNetwork" && root.name == name && name == "OutputDeviceType" &&
            type == "ENeuralDeviceType" && s.ue4_version == 522 && s.ue5_version >= 1000 && s.ue5_version <= 1009) names = device;
        else if (cls == "/Script/NiagaraEditor.NiagaraScriptVariable" && root.name == "Metadata" &&
                 root.type_display == "StructProperty(NiagaraVariableMetaData)" && name == "Usage" && type == "ENiagaraScriptParameterUsage" &&
                 !s.ue5_version && s.ue4_version >= 520 && s.ue4_version <= 522 && s.find_custom_version("Niagara") >= 62 &&
                 s.find_custom_version("Niagara") <= 66) names = usage;
    }
    if (std::ranges::find(names, old) == names.end()) return {};
    return names;
}

const BootstrapType* field_detail::user_enum(const PackageData& pkg, std::span<const PropertyTypeNode> t, std::string_view old) {
    if (!pkg.reflection || t.size() < 2 || (t[0].name != "ByteProperty" && t[0].name != "EnumProperty")) return nullptr;
    const BootstrapType* type = nullptr;
    if (t[1].inner_count == 1 && t.size() >= 3 && !t[2].inner_count && t[2].name.starts_with('/') &&
        !t[2].name.starts_with("/Script/")) {
        const auto path = t[2].name + '.' + t[1].name;
        type = pkg.reflection->find_type(path);
        if (!type || type->path != path) return nullptr;
    } else if (pkg.summary.ue5_version < 1012 && !t[1].inner_count && t.size() == 2) {
        const auto& name = t[1].name;
        if (name.starts_with('/')) {
            type = pkg.reflection->find_type(name);
            if (!type || type->path != name) return nullptr;
        } else {
            for (const auto& entry : pkg.imports) {
                if (entry.class_package != "/Script/Engine" || entry.class_name != "UserDefinedEnum" || entry.object_name != name ||
                    entry.outer_index >= 0 || size_t(-i64(entry.outer_index)) > pkg.imports.size()) continue;
                const auto& outer = pkg.imports[-(entry.outer_index + 1)];
                if (outer.class_name != "Package" || outer.class_package != "/Script/CoreUObject" || outer.outer_index) return nullptr;
                const auto path = outer.object_name + '.' + name;
                if (type && type->path != path) return nullptr;
                type = pkg.reflection->find_type(path);
                if (!type || type->path != path) return nullptr;
            }
            if (!type && old.starts_with(name + "::")) type = pkg.reflection->find_type(name);
        }
    }
    if (!type || type->kind != "Enum" || !type->path.starts_with('/') || type->path.starts_with("/Script/") ||
        !old.starts_with(type->path.substr(type->path.rfind('.') + 1) + "::") ||
        std::ranges::none_of(type->values, [old](const auto& item) { return item.name == old; })) return nullptr;
    return type;
}

bool field_detail::native_delegate(const PackageData& pkg, i32 parent, std::string_view name, bool multicast) {
    if (!pkg.reflection || parent >= 0 || size_t(-i64(parent)) > pkg.imports.size() ||
        !name.ends_with("__DelegateSignature") || name.find_first_of("./:") != name.npos) return false;
    const auto& module = pkg.imports[-(parent + 1)];
    if (module.outer_index || module.class_package != "/Script/CoreUObject" || module.class_name != "Package" ||
        !module.object_name.starts_with("/Script/")) return false;
    const auto path = module.object_name + '.' + std::string(name);
    const auto* type = pkg.reflection->find_type(path);
    if (!type || type->path != path || type->kind != "Delegate") return false;
    const auto bits = reflection_flags(type->flags).value_or(0);
    return (bits & 0x00100000) && bool(bits & 0x00010000) == multicast;
}

bool field_detail::blueprint_delegate(const PackageData& pkg, i32 parent, std::string_view name, std::string_view guid, bool multicast) {
    constexpr std::string_view suffix = "__DelegateSignature";
    if (!pkg.reflection || guid.size() != 32 || guid.find_first_not_of('0') == guid.npos || name.size() <= suffix.size() ||
        !name.ends_with(suffix) || name.find_first_of("./:") != name.npos) return false;
    const auto cls = reflected_class_path(pkg, parent);
    if (!cls.ends_with("_C") || cls.starts_with("/Script/")) return false;
    const auto* fn = pkg.reflection->find_function(cls, name);
    const auto property = name.substr(0, name.size() - suffix.size());
    const auto* field = pkg.reflection->find_property(cls, property);
    if (!field || !fn || fn->member_guid != guid || fn->name != name || fn->path != cls + ':' + fn->name ||
        field->name != property || field->target != fn->path) return false;
    const auto bits = reflection_flags(fn->flags).value_or(0);
    if ((bits & 0x001e0000) != 0x00120000) return false;
    return multicast ? field->kind == "MulticastInlineDelegateProperty" || field->kind == "MulticastDelegateProperty" :
                       field->kind == "DelegateProperty" && !(bits & 0x10000);
}

size_t field_detail::niagara_data_size(const PackageData& pkg, i32 index) {
    const auto kind = reflected_object_kind(pkg, index);
    if (kind == 3) return 4;
    if (kind != 2) return 0;
    const auto type = asset_object_path(pkg, index);
    if (type == "/Script/Niagara.NiagaraBool" || type == "/Script/Niagara.NiagaraFloat" ||
        type == "/Script/Niagara.NiagaraInt32") return 4;
    if (type == "/Script/CoreUObject.Vector2f") return 8;
    if (type == "/Script/CoreUObject.Vector3f" || type == "/Script/Niagara.NiagaraPosition") return 12;
    if (type == "/Script/CoreUObject.Vector4f" || type == "/Script/CoreUObject.LinearColor" ||
        type == "/Script/CoreUObject.Quat4f") return 16;
    if (type == "/Script/Niagara.NiagaraMatrix") return 64;
    if (type == "/Script/Niagara.NiagaraParameterMap") return 1;
    if (pkg.summary.ue5_version < 1004) {
        if (type == "/Script/CoreUObject.Vector2D") return 8;
        if (type == "/Script/CoreUObject.Vector") return 12;
        if (type == "/Script/CoreUObject.Vector4" || type == "/Script/CoreUObject.Quat") return 16;
    }
    return 0;
}

bool field_detail::edit_empty_cache(const PackageData& pkg, const BootstrapProperty* field, const TaggedPropertyBlock& block,
                                    std::span<const u8> raw, std::string_view name, size_t ordinal, bool restoring,
                                    ReferenceScope scope, std::vector<u8>& result) {
    if (!pkg.reflection || name.empty() ||
        name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_") != name.npos ||
        ordinal > block.props.size() || block.bytes_consumed != raw.size() || raw.size() < 8 ||
        std::ranges::count(block.props, name, &TaggedProperty::name) != (restoring ? 0 : 1)) return false;
    PropertyWriteSpec spec;
    spec.name = name;
    spec.type_nodes = {{"ObjectProperty", 0}};
    spec.payload.resize(4);
    const bool transient = field && field->name == name && transient_reference(field) && field->array_dim == 1 &&
        (field->kind == "ObjectProperty" || field->kind == "ClassProperty" || field->kind == "WeakObjectProperty") &&
        pkg.reflection->find_type(field->target);
    if (!transient && !default_reference(pkg, scope, block, name, ordinal, restoring, field, spec)) return false;
    std::vector<u8> tag;
    std::string error;
    if (!encode_tagged_property(pkg, spec, tag, error)) return false;
    const auto offset = ordinal == block.props.size() ? raw.size() - 8 : block.props[ordinal].tag_offset;
    if (offset > raw.size() - 8) return false;
    size_t end = offset;
    if (!restoring) {
        if (ordinal >= block.props.size()) return false;
        const auto& p = block.props[ordinal];
        end = p.total_end_offset;
        if (p.name != name || p.type_display != spec.type_nodes.front().name || p.array_index || p.flags || end < offset || end > raw.size() - 8 ||
            !std::ranges::equal(raw.subspan(offset, end - offset), tag)) return false;
    }
    std::vector<u8> bytes(raw.begin(), raw.begin() + offset);
    if (restoring) bytes.insert(bytes.end(), tag.begin(), tag.end());
    bytes.insert(bytes.end(), raw.begin() + end, raw.end());
    result.swap(bytes);
    return true;
}

namespace {

using Bytes = std::span<const u8>;
using Types = std::span<const PropertyTypeNode>;
using Value = const ValueRec*;
enum class Origin { Tagged, Native, Element };

bool is_material_input(std::string_view s) {
    return s == "ExpressionInput" || s == "MaterialAttributesInput" || s == "ColorMaterialInput" ||
           s == "ScalarMaterialInput" || s == "VectorMaterialInput" || s == "Vector2MaterialInput" ||
           s == "ShadingModelMaterialInput" || s == "SubstrateMaterialInput";
}

std::string_view native_module(std::string_view name) {
    if (is_material_input(name) || name == "EdGraphPinType") return "/Script/Engine";
    if (field_detail::is_movie_channel(name)) return "/Script/MovieScene";
    return {};
}

constexpr int max_depth = 16;
constexpr i32 max_count = 65536;

template<class T>
bool take(Bytes bytes, size_t& pos, T& v) {
    if (pos > bytes.size() || bytes.size() - pos < sizeof(v)) return false;
    std::memcpy(&v, bytes.data() + pos, sizeof(v));
    pos += sizeof(v);
    return true;
}

void append_utf8(std::string& out, u32 cp) {
    if (cp < 128) { out += static_cast<char>(cp); return; }
    if (cp < 2048) out += static_cast<char>(0xc0 | cp >> 6);
    else {
        if (cp < 65536) out += static_cast<char>(0xe0 | cp >> 12);
        else {
            out += static_cast<char>(0xf0 | cp >> 18);
            out += static_cast<char>(0x80 | ((cp >> 12) & 63));
        }
        out += static_cast<char>(0x80 | ((cp >> 6) & 63));
    }
    out += static_cast<char>(0x80 | (cp & 63));
}

}

bool field_detail::read_string(Bytes bytes, size_t& pos, std::string& out) {
    i32 n;
    if (!take(bytes, pos, n)) return false;
    const size_t count = n < 0 ? static_cast<size_t>(-i64(n)) : static_cast<size_t>(n);
    if (count > (bytes.size() - pos) / (n < 0 ? 2 : 1)) return false;
    for (size_t i = 0; i < count; ++i) {
        u16 c = 0;
        if (n > 0) c = bytes[pos++];
        else if (!take(bytes, pos, c)) return false;
        if (!c || i + 1 == count) return !c && i + 1 == count;
        if (c >= 0xd800 && c < 0xdc00) {
            u16 low;
            if (++i >= count - 1 || !take(bytes, pos, low) || low < 0xdc00 || low >= 0xe000) return false;
            append_utf8(out, 0x10000 + ((c - 0xd800) << 10) + (low - 0xdc00));
        } else if (c >= 0xdc00 && c < 0xe000) return false;
        else append_utf8(out, c);
    }
    return true;
}

namespace {
using field_detail::read_string;

size_t type_size(Types t) {
    int pending = 1;
    size_t n = 0;
    while (pending && n < t.size()) {
        const auto children = t[n++].inner_count;
        if (children < 0 || children > 64) return 0;
        pending += children - 1;
    }
    return pending ? 0 : n;
}

bool legacy_header(const PackageData& pkg, Bytes b, size_t& p, std::string& name, i32& size,
                   std::string_view expected_field = {}) {
    const auto fname = [&](std::string& result) {
        u32 index, number;
        if (!take(b, p, index) || !take(b, p, number) || index >= pkg.names.size()) return false;
        result = pkg.names[index];
        if (number) result += "_" + std::to_string(number - 1);
        return true;
    };
    std::string field, kind;
    i32 index;
    if (!fname(field) || !fname(kind) || kind != "StructProperty" || !take(b, p, size) || size < 0 ||
        !take(b, p, index) || !fname(name)) return false;
    if (!expected_field.empty() && (field != expected_field || index || !size)) return false;
    if (pkg.summary.ue4_version >= 441) p += 16;
    if (pkg.summary.ue4_version >= 503) {
        u8 guid;
        if (!take(b, p, guid) || guid > 1) return false;
        if (guid) p += 16;
    }
    if (pkg.summary.ue5_version >= 1011) {
        u8 ext;
        if (!take(b, p, ext) || ext) return false;
    }
    return p <= b.size() && (!size || size_t(size) == b.size() - p);
}

bool material_input_record(std::string_view path) {
    return path == "/Script/Engine.CustomInput" || path == "/Script/Engine.SwitchCustomInput" ||
           path == "/Script/Engine.FunctionExpressionInput";
}

bool valid_format_edit(Bytes before, Bytes after, const std::map<std::string, std::string, std::less<>>& keys) {
    const bool renamed = std::ranges::any_of(keys, [](const auto& pair) { return pair.first != pair.second; });
    if (!renamed && std::ranges::equal(before, after)) return true;
    auto invariant = [](Bytes bytes, std::string& text) {
        size_t pos = 9;
        return bytes.size() >= pos && bytes[4] == 255 && bytes[5] == 1 && !bytes[6] && !bytes[7] && !bytes[8] &&
               read_string(bytes, pos, text) && pos == bytes.size();
    };
    auto tokens = [](std::string_view text, std::vector<std::string_view>& result) {
        if (text.find_first_of("`|") != text.npos) return false;
        for (;;) {
            const auto open = text.find_first_of("{}");
            if (open == text.npos) return true;
            if (text[open] != '{') return false;
            text.remove_prefix(open + 1);
            const auto close = text.find('}');
            if (!close || close == text.npos || close > 256 || result.size() >= 65536) return false;
            auto token = text.substr(0, close);
            if (token.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") != token.npos) return false;
            result.push_back(token);
            text.remove_prefix(close + 1);
        }
    };
    std::string old, next;
    std::vector<std::string_view> a, b;
    if (!invariant(before, old) || !invariant(after, next) || !tokens(old, a)) return !renamed;
    if (!tokens(next, b) || a.size() != b.size()) return false;
    std::set<std::string_view> used;
    for (size_t i = 0; i < a.size(); ++i) {
        const auto key = keys.find(a[i]);
        if (key == keys.end() || key->second != b[i]) return false;
        used.insert(a[i]);
    }
    std::set<std::string> unique;
    for (const auto& [from, to] : keys) {
        if (from != to && !used.contains(from)) return false;
        auto folded = to;
        for (char& c : folded) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        if (!unique.insert(folded).second) return false;
    }
    return true;
}

struct Codec {
    const PackageData& pkg;
    Bytes bytes;
    const Model* model;
    field_detail::ReferenceProjection* refs;
    const field_detail::TagVisitor* visit = nullptr;
    const TaggedProperty* tag = nullptr;
    field_detail::EditContext context;
    size_t pos = 0;
    std::vector<u8> encoded;
    std::string text;
    std::string error;
    bool opaque_children = false;

    Codec(const PackageData& pkg, Bytes bytes, const Model* m, field_detail::ReferenceProjection* projection = nullptr)
        : pkg(pkg), bytes(bytes), model(m), refs(m ? nullptr : projection) {}

    void emit(std::string_view s) { if (!model) text += s; }
    void copy(size_t end) {
        if (model) encoded.insert(encoded.end(), bytes.begin() + pos, bytes.begin() + end);
        pos = end;
    }
    template<class T> bool read(T& v) {
        size_t end = pos;
        if (!take(bytes, end, v)) return false;
        copy(end);
        return true;
    }
    template<class T> void replace(T v) {
        std::memcpy(encoded.data() + encoded.size() - sizeof(T), &v, sizeof(T));
    }
    bool string_value(Value v, std::string_view& s) const {
        if (!v || v->kind != ValueKind::String || v->payload >= model->strings.size()) return false;
        s = model->str(static_cast<u32>(v->payload));
        return true;
    }
    bool literal(Value v, std::string_view s) {
        if (!model) { emit(field_detail::quote(s)); return true; }
        std::string_view edit;
        return string_value(v, edit) && edit == s;
    }
    bool boolean(Value v, bool& b) {
        if (!model) { emit(b ? "true" : "false"); return true; }
        if (!v || v->kind != ValueKind::Ref || !v->payload || v->payload >= model->refs.size()) return false;
        const auto name = model->format_ref(static_cast<u32>(v->payload));
        if (name != "true" && name != "false") return false;
        b = name == "true";
        return true;
    }
    bool begin(Value v, size_t count, bool list = false) {
        if (!model) { emit(list ? "[" : "{ "); return true; }
        if (!v || v->kind != ValueKind::Container || !v->payload || v->payload >= model->containers.size()) return false;
        const auto& c = model->containers[v->payload];
        return c.kind == (list ? ContainerKind::Bracket : ContainerKind::Brace) && c.entries_cnt == count &&
               model->container_entries(static_cast<u32>(v->payload)).size() == count;
    }
    bool child(Value parent, size_t i, std::string_view key, Value& result) {
        result = nullptr;
        if (!model) {
            if (i) emit(", ");
            if (!key.empty()) { emit(key); emit(" = "); }
            return true;
        }
        const auto entries = model->container_entries(static_cast<u32>(parent->payload));
        if (i >= entries.size() || !entries[i] || entries[i] >= model->entries.size()) return false;
        const auto& e = model->entries[entries[i]];
        if (e.params || e.mounts_cnt || e.typeargs_cnt || !e.tail || e.tail >= model->tails.size()) return false;
        if (key.empty() ? e.head != 0 : (!e.head || e.head >= model->refs.size() || model->format_ref(e.head) != key)) return false;
        const auto& t = model->tails[e.tail];
        if (t.kind != (key.empty() ? TailKind::Bare : TailKind::Bind) || !t.a || t.a >= model->values.size()) return false;
        result = &model->values[t.a];
        return true;
    }
    template<class T> bool number(Value v) {
        T n;
        if (!read(n)) return false;
        if constexpr (std::is_floating_point_v<T>) {
            if (!std::isfinite(n)) return false;
            if (model) {
                if (v->kind == ValueKind::String && literal(v, "-0.0")) {
                    replace(T(-0.0));
                    return true;
                }
                if (v->kind != ValueKind::Float && v->kind != ValueKind::Int) return false;
                const double d = v->kind == ValueKind::Float ? std::bit_cast<double>(v->payload) : double(std::bit_cast<i64>(v->payload));
                if (!std::isfinite(d) || std::abs(d) > std::numeric_limits<T>::max() || (d && !static_cast<T>(d))) return false;
                if (n == 0 && d == 0) return true;
                replace(static_cast<T>(d));
            } else {
                if (n == 0 && std::signbit(n)) { emit("\"-0.0\""); return true; }
                char buf[64];
                const auto r = std::abs(n) == std::numeric_limits<T>::max()
                    ? std::to_chars(buf, buf + sizeof(buf), double(n), std::chars_format::general)
                    : std::to_chars(buf, buf + sizeof(buf), n, std::chars_format::general);
                if (r.ec != std::errc{}) return false;
                const std::string_view s(buf, r.ptr - buf);
                emit(s);
                if (s.find_first_of(".eE") == s.npos) emit(".0");
            }
        } else if constexpr (std::is_same_v<T, u64>) {
            if (!model) {
                const auto digits = std::to_string(n);
                emit(n > INT64_MAX ? field_detail::quote(digits) : digits);
            } else if (v->kind == ValueKind::Int && v->payload <= INT64_MAX) replace(v->payload);
            else {
                std::string_view digits;
                if (!string_value(v, digits) || digits.empty()) return false;
                const auto r = std::from_chars(digits.data(), digits.data() + digits.size(), n);
                if (r.ec != std::errc{} || r.ptr != digits.data() + digits.size() || n <= INT64_MAX || digits.front() == '0') return false;
                replace(n);
            }
        } else if (model) {
            if (v->kind != ValueKind::Int) return false;
            const auto i = std::bit_cast<i64>(v->payload);
            if (!std::in_range<T>(i)) return false;
            replace(static_cast<T>(i));
        } else emit(std::to_string(n));
        return true;
    }
    bool write_string(Value v, bool text_key = false) {
        std::string_view edit;
        if (!string_value(v, edit) || edit.size() >= size_t(INT32_MAX) / 2) return false;
        auto b = encode_fstring_bytes(edit);
        if (text_key && edit.empty() && (pkg.summary.ue5_version >= 1000 || pkg.summary.ue4_version >= 520))
            b = {1, 0, 0, 0, 0};
        size_t p = 0;
        std::string verify;
        if (!read_string(b, p, verify) || verify != edit) return false;
        encoded.insert(encoded.end(), b.begin(), b.end());
        return true;
    }
    bool string(Value v, bool text_key = false) {
        std::string s;
        size_t end = pos;
        if (!read_string(bytes, end, s)) return false;
        if (literal(v, s)) { copy(end); return true; }
        if (!write_string(v, text_key)) return false;
        pos = end;
        return true;
    }
    bool byte_string(Value v, bool ansi) {
        i32 length;
        if (!read(length) || length < 0 || size_t(length) > bytes.size() - pos) return false;
        const auto valid = [ansi](std::string_view s) {
            if (s.size() > INT32_MAX / 2 || s.find('\0') != s.npos) return false;
            if (ansi) return std::all_of(s.begin(), s.end(), [](unsigned char c) { return c < 128; });
            const auto encoded = encode_fstring_bytes(s);
            std::string check;
            size_t p = 0;
            return read_string(encoded, p, check) && check == s;
        };
        std::string_view s(reinterpret_cast<const char*>(bytes.data() + pos), length);
        if (!valid(s)) return false;
        pos += length;
        if (!model) return literal(v, s);
        if (!string_value(v, s) || !valid(s)) return false;
        replace(static_cast<i32>(s.size()));
        encoded.insert(encoded.end(), s.begin(), s.end());
        return true;
    }
    bool name(Value v, bool extend = false) {
        u32 idx, num;
        if (!read(idx) || !read(num) || idx >= pkg.names.size() || num > INT32_MAX) return false;
        const std::string suffix = num ? "_" + std::to_string(num - 1) : "";
        if (literal(v, pkg.names[idx] + suffix)) return true;
        std::string_view edit;
        if (!string_value(v, edit) || !edit.ends_with(suffix)) return false;
        edit.remove_suffix(suffix.size());
        const auto it = std::find(pkg.names.begin(), pkg.names.end(), edit);
        auto next = static_cast<u32>(it - pkg.names.begin());
        if (it == pkg.names.end()) {
            if (!extend || !context.new_names || edit.empty() || edit.size() >= 1024 || edit.find('\0') != edit.npos) return false;
            auto& names = *context.new_names;
            const auto slot = std::ranges::find(names, edit);
            if (pkg.names.size() + names.size() >= size_t(INT32_MAX)) return false;
            next += u32(slot - names.begin());
            if (slot == names.end()) names.emplace_back(edit);
        }
        std::memcpy(encoded.data() + encoded.size() - 8, &next, 4);
        return true;
    }
    bool enumeration(Types t, Value v, int depth) {
        const auto start = pos;
        if (!name(v, true)) return false;
        if (!model || std::equal(bytes.begin() + start, bytes.begin() + pos, encoded.end() - 8)) return true;
        if (context.restoring) return true;
        std::string_view value;
        if (!pkg.reflection || t.size() < 2 || !string_value(v, value)) return false;
        if (context.owner && (t.size() == 2 || (t.size() >= 3 && !t[2].name.starts_with("/Script/")))) {
            u32 index, number;
            std::memcpy(&index, bytes.data() + start, 4);
            std::memcpy(&number, bytes.data() + start + 4, 4);
            if (number) return false;
            if (const auto* user = field_detail::user_enum(pkg, t, pkg.names[index])) {
                if (context.declaration && context.declaration->kind == t[0].name && !context.declaration->target.empty() &&
                    context.declaration->target != user->path) return false;
                return std::ranges::any_of(user->values, [&](const auto& item) { return item.selectable() && item.name == value; });
            }
            if (tag && context.root && !context.declaration && !tag->array_index && !tag->flags && tag->is_legacy_tag &&
                tag->value_size == 8 && !start && tag->raw_value.size() == 8) {
                const auto choices = field_detail::archive_enumerators(pkg, *context.owner, *context.root, tag->name, t, pkg.names[index]);
                if (!choices.empty()) return std::ranges::find(choices, value) != choices.end();
            }
        }
        const bool legacy = depth && context.owner && pkg.summary.ue5_version < 1012 && t.size() == 2 && !t[1].inner_count;
        if (!legacy && (t.size() < 3 || t[1].inner_count != 1 || !t[2].name.starts_with("/Script/"))) return false;
        const auto* type = pkg.reflection->find_type(legacy ? t[1].name : t[2].name + "." + t[1].name);
        if (!type || type->kind != "Enum" || !type->path.starts_with("/Script/")) return false;
        if (legacy) {
            u32 index, number;
            std::memcpy(&index, bytes.data() + start, 4);
            std::memcpy(&number, bytes.data() + start + 4, 4);
            if (number || !type->path.ends_with("." + t[1].name) ||
                (context.declaration && context.declaration->kind == t[0].name && !context.declaration->target.empty() &&
                 context.declaration->target != type->path) ||
                (std::ranges::none_of(type->values, [&](const auto& item) { return item.name == pkg.names[index]; }) &&
                 !pkg.names[index].starts_with(t[1].name + "::")))
                return false;
        }
        return std::ranges::any_of(type->values, [&](const auto& item) { return item.selectable() && item.name == value; });
    }
    bool guid(Value v) {
        if (bytes.size() - pos < 16) return false;
        if (!model) emit(field_detail::quote(format_ue_guid_from_disk(bytes.subspan(pos, 16))));
        else {
            std::string_view s;
            std::array<u8, 16> b{};
            if (!string_value(v, s) || !parse_ue_guid_to_disk(s, b)) return false;
            encoded.insert(encoded.end(), b.begin(), b.end());
        }
        pos += 16;
        return true;
    }
    bool emit_reference(i32 index) {
        emit(refs->render(index));
        return !refs->failed;
    }
    bool object(Value v, bool preserve = false) {
        i32 idx;
        if (!read(idx)) return false;
        const auto valid = [&](i32 index) {
            return index < 0 ? -i64(index) <= i64(pkg.imports.size()) : size_t(index) <= pkg.exports.size();
        };
        if (!valid(idx)) return false;
        if (refs) return emit_reference(idx);
        if (!model) { emit(field_detail::object_ref(pkg, idx)); return true; }
        const i32 original = idx;
        if (v->kind == ValueKind::Null || (v->kind == ValueKind::Ref && v->payload && v->payload < model->refs.size() &&
            model->format_ref(static_cast<u32>(v->payload)) == "null")) {
            if (preserve && original) return false;
            replace(i32(0)); return true;
        }
        std::string_view s;
        if (!string_value(v, s)) return false;
        const auto colon = s.find(':');
        if (colon == s.npos) return false;
        auto r = std::from_chars(s.data() + colon + 1, s.data() + s.size(), idx);
        if (r.ec != std::errc{} || !idx || !valid(idx) || (preserve && idx != original) ||
            field_detail::quote(s) != field_detail::object_ref(pkg, idx)) return false;
        replace(idx);
        return true;
    }
    bool soft(Value v, std::string_view kind) {
        if (!pkg.soft_object_paths.empty()) {
            u32 index;
            if (!read(index) || index >= pkg.soft_object_paths.size()) return false;
            if (model && visit && visit->soft_object && (kind == "SoftObjectPath" || kind == "SoftObjectProperty"))
                visit->soft_object(u32(v - model->values.data()), index, kind, context.declaration);
            if (literal(v, pkg.soft_object_paths[index])) return true;
            std::string_view edit;
            if (!string_value(v, edit)) return false;
            const auto& paths = pkg.soft_object_paths;
            const auto it = std::find(paths.begin(), paths.end(), edit);
            if (it == paths.end()) {
                if (!edit.empty() || !context.append_null_path || pkg.summary.ue5_version < 1008 || paths.size() >= size_t(INT32_MAX)) return false;
                *context.append_null_path = true;
            }
            replace(static_cast<u32>(it - paths.begin()));
            return true;
        }
        Value x;
        if (pkg.summary.ue5_version >= 1007) {
            if (!begin(v, 3) || !child(v, 0, "Package", x) || !name(x) || !child(v, 1, "Asset", x) ||
                !name(x) || !child(v, 2, "SubPath", x) || !string(x)) return false;
        } else if (pkg.summary.ue4_version >= 514) {
            if (!begin(v, 2) || !child(v, 0, "AssetPath", x) || !name(x) || !child(v, 1, "SubPath", x) || !string(x)) return false;
        } else if (!begin(v, 1) || !child(v, 0, "AssetPath", x) || !string(x)) return false;
        emit(" }");
        return true;
    }
    bool history(Value v, int depth) {
        const auto start = pos;
        u32 flags;
        u8 kind;
        if (depth > max_depth || !read(flags) || !read(kind)) return false;
        Value x;
        const bool notes = !(pkg.summary.package_flags & 0x80000000u) && pkg.summary.find_custom_version("FortniteMainBranch") >= 260;
        const auto version = pkg.summary.find_custom_version("EditorObject");
        const bool invariant = version >= 32 || (version < 0 && pkg.summary.ue5_version >= 1000);
        u8 target = kind;
        if (model) {
            std::string_view name;
            if (v->kind != ValueKind::Container || !v->payload || v->payload >= model->containers.size() ||
                !child(v, 0, "History", x) || !string_value(x, name)) return false;
            if (name == "Base") target = 0;
            else if (name == "None") target = 255;
            else if (name == "NamedFormat") target = 1;
            else if (name == "OrderedFormat") target = 2;
            else if (name != "StringTableEntry" || kind != 11) return false;
            if (target != kind) {
                if (!context.owner) return false;
                replace(target);
                if ((kind == 0 && target == 255) || (kind == 255 && target == 0)) {
                    Codec source(pkg, bytes.subspan(start), nullptr);
                    if (!source.history(nullptr, depth)) return false;
                    pos = start + source.pos;
                    if (target == 255) {
                        const bool present = invariant && begin(v, 2);
                        if (!present && !begin(v, 1)) return false;
                        if (invariant) {
                            encoded.resize(encoded.size() + 4);
                            replace(u32(present));
                        }
                        return !present || (child(v, 1, "Invariant", x) && write_string(x));
                    }
                    return begin(v, notes ? 5 : 4) && child(v, 1, "Namespace", x) && write_string(x, true) &&
                           child(v, 2, "Key", x) && write_string(x, true) && child(v, 3, "Source", x) && write_string(x) &&
                           (!notes || (child(v, 4, "DevNotes", x) && write_string(x)));
                }
                if (!((kind == 1 && target == 2) || (kind == 2 && target == 1))) return false;
            }
        }
        auto header = [&](size_t count, std::string_view type) {
            return begin(v, count + 1) && child(v, 0, "History", x) && literal(x, type);
        };
        if (kind == 0) {
            if (!header(notes ? 4 : 3, "Base") || !child(v, 1, "Namespace", x) || !string(x, true) || !child(v, 2, "Key", x) ||
                !string(x, true) || !child(v, 3, "Source", x) || !string(x)) return false;
            if (notes && (!child(v, 4, "DevNotes", x) || !string(x))) return false;
        } else if (kind == 255) {
            u32 present = 0;
            if (invariant && !read(present)) return false;
            if (present > 1 || !header(present, "None")) return false;
            if (present && (!child(v, 1, "Invariant", x) || !string(x))) return false;
        } else if (kind == 11) {
            if (!header(2, "StringTableEntry") || !child(v, 1, "TableId", x) || !name(x) || !child(v, 2, "Key", x) || !string(x)) return false;
        } else if (kind == 1 || kind == 2) {
            i32 count;
            const size_t original_format = pos, edited_format = encoded.size();
            if (!header(2, target == 1 ? "NamedFormat" : "OrderedFormat") || !child(v, 1, "Format", x) || !history(x, depth + 1) ||
                !child(v, 2, "Arguments", x) || !read(count) || count < 0 || count > max_count || !begin(x, count, true)) return false;
            const bool named_edit = model && (kind == 1 || target == 1);
            const size_t original_size = pos - original_format - 4, edited_size = named_edit ? encoded.size() - edited_format - 4 : 0;
            std::map<std::string, std::string, std::less<>> keys;
            std::set<std::string> names;
            for (i32 i = 0; i < count; ++i) {
                Value item, val;
                u8 type;
                constexpr std::string_view kinds[] = {"Int", "UInt", "Float", "Double", "Text", "Gender"};
                if (!child(x, i, {}, item) || !begin(item, target == 1 ? 2 : 1)) return false;
                if (kind == 1 || target == 1) {
                    std::string name;
                    const auto name_start = pos;
                    if (kind == 1) {
                        if (!read_string(bytes, pos, name)) return false;
                    } else name = std::to_string(i);
                    std::string_view next = name;
                    if (target == 1) {
                        if (!child(item, 0, "Name", val)) return false;
                        if (model) {
                            if (!string_value(val, next)) return false;
                            if (kind == 1 && name == next)
                                encoded.insert(encoded.end(), bytes.begin() + name_start, bytes.begin() + pos);
                            else if (!write_string(val)) return false;
                        } else emit(field_detail::quote(name));
                    }
                    const auto ordinal = target == 2 ? std::to_string(i) : std::string{};
                    if (target == 2) next = ordinal;
                    if (!names.emplace(next).second || (named_edit &&
                        ((name != next && (!context.owner || !context.allow_keys)) || !keys.emplace(name, next).second))) return false;
                }
                if (!read(type) || type >= 6 || !child(item, target == 1 ? 1 : 0, kinds[type], val)) return false;
                if (!(type == 0 ? number<i64>(val) : type == 2 ? number<float>(val) : type == 3 ? number<double>(val) :
                      type == 4 ? history(val, depth + 1) : number<u64>(val))) return false;
                emit(" }");
            }
            if (named_edit && !valid_format_edit(bytes.subspan(original_format, original_size), Bytes(encoded).subspan(edited_format, edited_size), keys)) {
                error = "named format arguments do not match their placeholders"; return false;
            }
            emit("]");
        } else return false;
        emit(" }");
        return true;
    }
    bool self_callback(i32 target, std::string_view name) const {
        const auto* field = context.declaration;
        if (!pkg.reflection || !context.allow_keys || !field || field->kind != "DelegateProperty" || target <= 0 ||
            size_t(target) > pkg.exports.size() || context.owner != &pkg.exports[target - 1] || (context.owner->object_flags & 0x70) ||
            !field->target.starts_with("/Script/") || !field->target.ends_with("__DelegateSignature")) return false;
        const auto cls = field_detail::reflected_class_path(pkg, context.owner->class_index);
        if (!cls.starts_with("/Script/") || asset_object_path(pkg, context.owner->class_index) != cls) return false;
        const auto* signature = pkg.reflection->find_type(field->target);
        const auto* fn = pkg.reflection->find_function(cls, name);
        if (!signature || signature->kind != "Delegate" || signature->path != field->target || !fn ||
            fn->name != name || fn->path != cls + ':' + fn->name || fn->parameters.size() != signature->parameters.size()) return false;
        auto flags = [](std::string_view text, u64 required, u64 allowed) {
            const auto value = reflection_flags(text);
            return value && (*value & required) == required && !(*value & ~allowed);
        };
        if (!flags(signature->flags, 0x120000, 0x120003) || !flags(fn->flags, 0x20400, 0x44020403)) return false;
        return std::ranges::equal(signature->parameters, fn->parameters, [](const auto& a, const auto& b) {
            return a.direction == "In" && b.direction == "In" && a.array_dim == 1 && b.array_dim == 1 &&
                !a.flags.empty() && a.flags == b.flags && a.kind == b.kind && a.target == b.target &&
                (a.kind == "FloatProperty" || a.kind == "DoubleProperty" || a.kind == "IntProperty" || a.kind == "BoolProperty");
        });
    }
    bool delegate(Value v, bool* permutation = nullptr) {
        const auto start = pos;
        Value x;
        if (!begin(v, 2) || !child(v, 0, "Object", x) || !object(x) || !child(v, 1, "Function", x) ||
            !name(x, context.owner && !permutation)) return false;
        if (model && context.owner && !context.restoring &&
            !std::equal(bytes.begin() + start, bytes.begin() + pos, encoded.end() - 12)) {
            i32 target;
            std::memcpy(&target, encoded.data() + encoded.size() - 12, 4);
            if (target || !literal(x, "None")) {
                std::string_view function;
                if (permutation && context.allow_keys) *permutation = true;
                else if (permutation || !string_value(x, function) || !self_callback(target, function)) {
                    error = "delegate rebinding requires a verified function signature"; return false;
                }
            }
        }
        emit(" }");
        return true;
    }
    bool field_path(Value v) {
        const bool owner = pkg.summary.find_custom_version("FortniteMainBranch") >= 33 ||
                           pkg.summary.find_custom_version("ReleaseObject") >= 30;
        i32 count;
        Value path;
        if (!read(count) || count < 0 || count > max_count || !begin(v, owner ? 2 : 1) ||
            !child(v, 0, "Path", path) || size_t(count) > (bytes.size() - pos) / 8) return false;
        if (model && context.owner && !begin(path, count, true)) {
            if (path->kind != ValueKind::Container || !path->payload || path->payload >= model->containers.size()) return false;
            const auto n = model->containers[path->payload].entries_cnt;
            if (n > max_count || !begin(path, n, true)) return false;
            if (n && !context.restoring) { error = "field path requires a verified declaration"; return false; }
            replace(i32(n));
            pos += 8 * size_t(count);
            for (u32 i = 0; i < n; ++i) {
                Value x;
                std::string_view symbol;
                if (!child(path, i, {}, x) || !string_value(x, symbol)) return false;
                const auto [base, number] = field_detail::split_name(symbol);
                std::vector<u8> encoded_name;
                if (!encode_fname_bytes(pkg, base, encoded_name, error, number)) return false;
                encoded.insert(encoded.end(), encoded_name.begin(), encoded_name.end());
            }
            if (!owner) return true;
            Value target;
            if (!child(v, 1, "Owner", target) || !object(target)) return false;
            i32 index;
            std::memcpy(&index, encoded.data() + encoded.size() - 4, 4);
            return bool(index) == bool(n);
        }
        if (!begin(path, count, true)) return false;
        const auto start = pos, offset = encoded.size();
        for (i32 i = 0; i < count; ++i) {
            Value x;
            if (!child(path, i, {}, x) || !name(x)) return false;
        }
        emit("]");
        if (owner) {
            Value x;
            if (!child(v, 1, "Owner", x) || !object(x)) return false;
            i32 index;
            std::memcpy(&index, (model ? encoded.data() + encoded.size() : bytes.data() + pos) - 4, 4);
            if (!index && count) return false;
        }
        if (model && context.owner && !context.restoring &&
            !std::equal(bytes.begin() + start, bytes.begin() + pos, encoded.begin() + offset, encoded.end())) {
            error = "field path requires a verified declaration"; return false;
        }
        emit(" }");
        return true;
    }
    bool pin_type(Value v);
    bool niagara(Value v, int depth, std::string_view name);
    bool tagged_niagara(Value v, int depth, std::string_view name);
    bool niagara_store(Value v, int depth, std::string_view name);
    bool store_array(Value v, const TaggedPropertyBlock& block, size_t i, size_t start);
    bool cache_edit(Value v, int depth, std::string_view owner, const TaggedPropertyBlock& block);
    bool tagged(Value v, int depth, std::string_view owner = {});
    bool structure(Types t, Value v, int depth, Origin origin);
    bool container(Types t, Value v, int depth);
    bool field(Types t, Value v, int depth, Origin origin = Origin::Element);
};

bool curve_candidate(const TaggedProperty& p) {
    const auto& t = p.type_nodes;
    return t.size() >= 2 && t[0].name == "ArrayProperty" && t[1].name == "StructProperty" &&
           (p.is_legacy_tag || (t.size() >= 3 && t[2].name == "RichCurveKey"));
}

bool texture_argument_change(const PackageData& pkg, Bytes before, Bytes after, field_detail::EditContext ctx) {
    if (std::ranges::equal(before, after)) return true;
    constexpr auto argument = "/Script/TextureGraph.TG_Argument", access = "/Script/TextureGraph.TG_ArgumentType";
    if (!ctx.owner || !ctx.root || !ctx.declaration || !pkg.reflection || ctx.root->name != "Argument" || ctx.root->array_index ||
        ctx.declaration->kind != "StructProperty" || ctx.declaration->target != argument ||
        field_detail::reflected_class_path(pkg, ctx.owner->class_index) != "/Script/TextureGraph.TG_Pin" ||
        ctx.root->type_display != "StructProperty(TG_Argument(/Script/TextureGraph))" || !std::ranges::equal(ctx.root->raw_value, before))
        return false;
    TaggedPropertyBlock a, b;
    std::string error;
    if (!field_detail::read_fields(pkg, before, a, error) || a.bytes_consumed != before.size() ||
        !field_detail::read_fields(pkg, after, b, error) || b.bytes_consumed != after.size() || a.props.size() != b.props.size()) return false;
    bool cpp = false, changed = false, typed = false;
    for (size_t i = 0; i < a.props.size(); ++i) {
        const auto& from = a.props[i];
        const auto& to = b.props[i];
        if (from.name != to.name || from.type_display != to.type_display || from.array_index || to.array_index) return false;
        if (from.name == "ArgumentType") {
            if (typed) return false;
            typed = true;
        }
        if (from.name == "CPPTypeName") {
            if (cpp || from.type_display != "NameProperty" || from.raw_value.size() != 8 || from.raw_value != to.raw_value) return false;
            cpp = true;
        } else if (from.name == "ArgumentType" && from.raw_value != to.raw_value) {
            const auto* nested = pkg.reflection->find_property(argument, "ArgumentType");
            const auto* flags = pkg.reflection->find_property(access, "Flags");
            if (changed || !ctx.allow_keys || !nested || nested->kind != "StructProperty" || nested->target != access ||
                !flags || flags->kind != "UInt32Property" || from.type_display != "StructProperty(TG_ArgumentType(/Script/TextureGraph))" ||
                from.flags || to.flags || from.raw_value.size() != to.raw_value.size()) return false;
            TaggedPropertyBlock bits;
            if (!field_detail::read_fields(pkg, from.raw_value, bits, error) || bits.bytes_consumed != from.raw_value.size() ||
                bits.props.size() != 1) return false;
            const auto& field = bits.props.front();
            size_t pos = 0;
            u32 value;
            if (field.name != "Flags" || field.flags || field.array_index || field.type_display != "UInt32Property" ||
                field.raw_value.size() != 4 || !take(Bytes(field.raw_value), pos, value) || (value & ~0x20u) != 4)
                return false;
            auto expected = from.raw_value;
            expected[field.value_offset] ^= 0x20;
            if (expected != to.raw_value) return false;
            changed = true;
        } else if (from.name != "Name" && from.name != "MetaDataMap" && from.raw_value != to.raw_value) return false;
    }
    if (!cpp || !changed) return cpp;
    const auto& pin = *ctx.owner;
    if (pin.outer_index <= 0 || size_t(pin.outer_index) > pkg.exports.size() ||
        field_detail::reflected_class_path(pkg, pkg.exports[pin.outer_index - 1].class_index) != "/Script/TextureGraph.TG_Node") return false;
    TaggedPropertyBlock owner;
    Bytes tail;
    if (!read_export_properties(pkg, pin, pin.raw_tail, owner, tail, error) || !skip_object_guid(tail) || !tail.empty()) return false;
    return std::ranges::count(owner.props, "Argument", &TaggedProperty::name) == 1 &&
           std::ranges::none_of(owner.props, [](const auto& p) { return p.name == "Edges" || p.name == "InputVarConverterKey"; });
}

bool component_array_change(const PackageData& pkg, Bytes original, Bytes edited, field_detail::EditContext context) {
    if (original.size() != edited.size() || original.size() < 4 || (original.size() % 4) != 0) return false;
    bool assigned = false;
    std::vector<i32> before, after;
    for (size_t i = 4; i < original.size(); i += 4) {
        i32 a, b;
        std::memcpy(&a, original.data() + i, 4);
        std::memcpy(&b, edited.data() + i, 4);
        if (a) before.push_back(a);
        if (b) after.push_back(b);
        if (!b || a == b) continue;
        assigned = true;
        if (!context.allow_keys || b < 0 || size_t(b) > pkg.exports.size()) return false;
        const auto outer = pkg.exports[b - 1].outer_index;
        if (outer < 1 || size_t(outer) > pkg.exports.size() || &pkg.exports[outer - 1] != context.owner) return false;
    }
    return !assigned || before == after;
}

bool process(const PackageData& pkg, const TaggedProperty& p, const Model* m, u32 id,
              int depth, std::string& text, std::vector<u8>& out, std::string& error, bool* opaque_children = nullptr,
              field_detail::ReferenceProjection* refs = nullptr, const field_detail::TagVisitor* visit = nullptr,
             field_detail::EditContext context = {}, std::string_view owner = {}) {
    const auto& t = p.reflected_type.empty() ? p.type_nodes : p.reflected_type;
    if (t.empty() || t.size() > 128 || type_size(t) != t.size() || depth > max_depth || (p.flags & 0x20) ||
        (m && (p.opaque_value || !id || id >= m->values.size()))) return false;
    if (curve_candidate(p)) {
        if (m ? encode_curve_keys(pkg, p, *m, id, out) : decode_curve_keys(pkg, p, text)) {
            if (p.is_legacy_tag && visit && visit->legacy_element) visit->legacy_element(id, "RichCurveKey");
            return !m || (!p.is_layout_selector() && p.reflected_type.empty()) || out == p.raw_value;
        }
        if (!p.is_legacy_tag) return false;
        out.clear();
        text.clear();
    }
    Codec c(pkg, p.raw_value, m, refs);
    c.visit = visit;
    c.context = context;
    c.tag = &p;
    if (!depth) c.context.root = &p;
    Value v = m ? &m->values[id] : nullptr;
    if (t[0].name == "BoolProperty") {
        bool b = p.bool_val;
        if (t.size() != 1 || p.size || !p.raw_value.empty() || !c.boolean(v, b)) return false;
        if (m) c.encoded.push_back(b);
    } else if (m && context.owner && owner == "/Script/Engine.EdGraphTerminalType" && p.name == "TerminalCategory" &&
               t[0].name == "NameProperty" && t.size() == 1 && context.declaration && context.declaration->kind == "NameProperty") {
        std::string_view value;
        if (!c.string_value(v, value) || !c.name(v, value == "object" || value == "struct") || c.pos != c.bytes.size()) return false;
    } else if (m && context.owner && context.parameter_store && context.allow_keys && p.name == "Name" &&
               (owner == "/Script/Niagara.NiagaraVariable" || owner == "/Script/Niagara.NiagaraVariableWithOffset") &&
               t.size() == 1 && t[0].name == "NameProperty" && context.declaration && context.declaration->kind == "NameProperty") {
        if (!c.name(v, true) || c.pos != c.bytes.size()) return false;
    } else if (!c.field(t, v, depth, (p.flags & 8) || !p.reflected_type.empty() ? Origin::Native : Origin::Tagged) ||
               c.pos != c.bytes.size()) {
        error = std::move(c.error);
        return false;
    }
    if (m && !p.reflected_type.empty() && c.encoded != p.raw_value &&
        (!p.is_legacy_tag || !context.owner || !context.declaration || context.declaration->kind != t.front().name ||
         p.has_opaque_children || c.opaque_children || c.encoded.size() != p.raw_value.size())) {
        error = "reflected field requires a matching declaration and fixed layout"; return false;
    }
    if (m && p.name == "CachedMeshBodySetupGuid" && c.encoded != p.raw_value &&
        (depth || !context.owner || !context.declaration || context.declaration->target != "/Script/CoreUObject.Guid" ||
         field_detail::reflected_class_path(pkg, context.owner->class_index) != "/Script/Engine.SplineMeshComponent" ||
         (!context.restoring && std::ranges::any_of(c.encoded, [](u8 b) { return b != 0; })))) {
        error = "spline body cache can only be invalidated or restored"; return false;
    }
    if (m && context.owner && !context.restoring && !depth && (p.name == "InstanceComponents" || p.name == "BlueprintCreatedComponents") &&
        t.size() == 2 && t.front().name == "ArrayProperty" && t[1].name == "ObjectProperty" && c.encoded != p.raw_value &&
        !component_array_change(pkg, p.raw_value, c.encoded, context)) {
        error = "actor component changes must preserve ownership and component order"; return false;
    }
    const auto source_model = [&] {
        if (p.name != "SourceModels" || t[0].name != "ArrayProperty" || c.opaque_children) return false;
        if (!p.is_legacy_tag) return true;
        size_t pos = 0;
        i32 count, size;
        std::string type;
        return take(Bytes(p.raw_value), pos, count) && count > 0 && legacy_header(pkg, p.raw_value, pos, type, size) &&
               (type == "StaticMeshSourceModel" || type == "SkeletalMeshSourceModel");
    };
    if (m && p.is_layout_selector() && (t[0].name == "BoolProperty" ? c.encoded.front() != p.bool_val : c.encoded != p.raw_value) &&
        (!context.owner || !field_detail::editable_layout(p) || (c.encoded.size() != p.raw_value.size() && !source_model()))) {
        error = "layout selector requires a dedicated asset editor: " + p.name; return false;
    }
    if (opaque_children && c.opaque_children) *opaque_children = true;
    text = std::move(c.text);
    out = std::move(c.encoded);
    return true;
}

bool attach_curve_row(const PackageData& pkg, const TaggedProperty& p, const Model& edited, u32 id,
                      const field_detail::EditContext& ctx, std::vector<u8>& out) {
    const auto* row = pkg.curve_atlas_row.get();
    if (!row || ctx.restoring || !ctx.owner || !ctx.allow_keys || !pkg.reflection || p.name != "CachedExpressionData" ||
        !p.is_legacy_tag || p.type_display != "StructProperty(MaterialCachedExpressionData)" || p.flags || p.array_index ||
        p.opaque_value || p.has_opaque_children || pkg.summary.legacy_file_version != -7 || pkg.summary.ue5_version ||
        pkg.summary.ue4_version != 518 || pkg.summary.licensee_version || (pkg.summary.package_flags & 0x80002200u) ||
        ctx.owner->outer_index || (ctx.owner->object_flags & 0x70u) ||
        field_detail::reflected_class_path(pkg, ctx.owner->class_index) != "/Script/Engine.Material") return false;
    auto imported = [&](std::string_view path, std::string_view type) {
        i32 index = 0;
        for (size_t i = 0; i < pkg.imports.size(); ++i) {
            const auto candidate = -i32(i) - 1;
            if (detail::engine_asset_import(pkg, candidate, type) != path) continue;
            if (index) return i32(0);
            index = candidate;
        }
        return index;
    };
    const i32 atlas = imported(row->atlas_path(), "CurveLinearColorAtlas"), curve = imported(row->curve_path(), "CurveLinearColor");
    if (!atlas || !curve) return false;
    TaggedPropertyBlock root, params, entries;
    std::string error, text;
    auto one = [](const TaggedPropertyBlock& block, std::string_view name, std::string_view type) -> const TaggedProperty* {
        const TaggedProperty* result = nullptr;
        for (const auto& item : block.props) {
            if (item.name != name) continue;
            if (result || item.array_index || !item.is_legacy_tag || item.flags || item.type_display != type || !item.prop_guid.empty()) return nullptr;
            result = &item;
        }
        return result;
    };
    auto fields = [&](const TaggedProperty* item, TaggedPropertyBlock& block) {
        return item && field_detail::read_fields(pkg, item->raw_value, block, error) && block.bytes_consumed == item->raw_value.size();
    };
    if (!fields(&p, root)) return false;
    const auto* data = one(root, "Parameters", "StructProperty(MaterialCachedParameters)");
    if (!fields(data, params) || !fields(one(params, "Entries", "StructProperty(MaterialCachedParameterEntry)"), entries)) return false;
    auto single = [](const TaggedProperty* item) {
        return item && item->raw_value.size() >= 4 && item->raw_value[0] == 1 && !item->raw_value[1] && !item->raw_value[2] && !item->raw_value[3];
    };
    const auto* scalar = one(params, "ScalarValues", "ArrayProperty(FloatProperty)");
    const auto* curves = one(params, "ScalarCurveValues", "ArrayProperty(ObjectProperty)");
    const auto* atlases = one(params, "ScalarCurveAtlasValues", "ArrayProperty(ObjectProperty)");
    const std::vector<u8> empty{1, 0, 0, 0, 0, 0, 0, 0};
    if (!scalar || !curves || !atlases || !single(scalar) || scalar->raw_value.size() != 8 || curves->raw_value != empty ||
        atlases->raw_value != empty || !single(one(params, "ScalarMinMaxValues", "ArrayProperty(StructProperty)")) ||
        !single(one(entries, "NameHashes", "ArrayProperty(UInt64Property)")) ||
        !single(one(entries, "ParameterInfos", "ArrayProperty(StructProperty)")) ||
        !single(one(entries, "ExpressionGuids", "ArrayProperty(StructProperty)")) ||
        !single(one(entries, "Overrides", "ArrayProperty(BoolProperty)"))) return false;
    auto expected = p;
    auto* base = expected.raw_value.data() + data->value_offset;
    const float position = float(row->index());
    std::memcpy(base + scalar->value_offset + 4, &position, 4);
    std::memcpy(base + curves->value_offset + 4, &curve, 4);
    std::memcpy(base + atlases->value_offset + 4, &atlas, 4);
    return process(pkg, expected, &edited, id, 0, text, out, error) && out == expected.raw_value;
}

bool Codec::cache_edit(Value v, int depth, std::string_view owner, const TaggedPropertyBlock& block) {
    if (!context.allow_keys || !context.owner || !pkg.reflection || owner.empty() || !model || visit || !v ||
        v->kind != ValueKind::Container || !v->payload || v->payload >= model->containers.size() ||
        model->containers[v->payload].kind != ContainerKind::Brace) return false;
    const auto items = model->container_entries(u32(v->payload));
    const auto keys = block.projected_keys();
    if (context.restoring ? items.size() != keys.size() + 1 : keys.size() != items.size() + 1) return false;
    size_t n = 0;
    Value x;
    while (n < items.size() && n < keys.size() && child(v, n, keys[n], x)) ++n;
    std::string name;
    if (context.restoring) {
        if (!items[n] || items[n] >= model->entries.size()) return false;
        const auto head = model->entries[items[n]].head;
        if (!head || head >= model->refs.size()) return false;
        name = model->format_ref(head);
        if (!child(v, n, name, x)) return false;
    } else name = keys[n];
    const auto* declaration = pkg.reflection->find_serialized_property(owner, name);
    std::vector<u8> next;
    if (!field_detail::edit_empty_cache(pkg, declaration, block, bytes.subspan(pos, block.bytes_consumed), name, n,
                                        context.restoring, {*context.owner, context.root, tag, owner}, next))
        return false;
    Codec check(pkg, next, model);
    check.context = context;
    check.context.allow_keys = false;
    if (!check.tagged(v, depth, owner) || check.pos != next.size() || check.encoded != next) return false;
    opaque_children |= check.opaque_children;
    pos += block.bytes_consumed;
    encoded.insert(encoded.end(), next.begin(), next.end());
    return true;
}

bool Codec::store_array(Value v, const TaggedPropertyBlock& block, size_t i, size_t start) {
    if (!model || visit || !context.allow_keys || !context.owner || block.props.size() != 3 || !i ||
        pkg.summary.find_custom_version("Niagara") >= 53) return false;
    const auto& p = block.props[i];
    const bool restore = context.restoring;
    const bool alias = block.props[0].name == "UserParameterRedirects";
    if (alias ? (i != 2 || block.props[1].name != "SortedParameterOffsets") :
        (block.props[0].name != "SortedParameterOffsets" || block.props[1].name != "ParameterData" ||
         block.props[2].name != "UObjects")) return false;
    const bool scalar = alias ? !restore : i == 1;
    const bool was_scalar = alias ? restore : scalar;
    if (!p.is_legacy_tag || p.flags || p.array_index || p.name != (was_scalar ? "ParameterData" : "UObjects") ||
        p.type_display != (was_scalar ? "ArrayProperty(ByteProperty)" : "ArrayProperty(ObjectProperty)") ||
        p.raw_value.size() < 4 || start + p.tag_offset != pos) return false;
    const auto name = scalar ? "ParameterData" : "UObjects";
    Value list;
    if (!child(v, i, name, list)) return false;
    i32 n;
    size_t cursor = 0;
    if (!take(Bytes(p.raw_value), cursor, n) || n < 0 || n > max_count - 4 ||
        p.raw_value.size() != 4 + size_t(n) * (was_scalar ? 1 : 4)) return false;
    if (alias && n != (restore ? 4 : 1)) return false;
    const i32 count = alias ? (restore ? 1 : 4) : n + (restore ? -1 : 1) * (scalar ? 4 : -1);
    if (count < 0 || (!scalar && count > 1) || !begin(list, size_t(count), true)) return false;
    PropertyWriteSpec spec;
    spec.name = name;
    spec.type_nodes = {{"ArrayProperty", 1}, {scalar ? "ByteProperty" : "ObjectProperty", 0}};
    spec.payload.resize(4 + size_t(count) * (scalar ? 1 : 4));
    std::memcpy(spec.payload.data(), &count, 4);
    for (i32 j = 0; j < count; ++j) {
        Value item;
        if (!child(list, j, {}, item)) return false;
        if (scalar) {
            if (item->kind != ValueKind::Int || item->payload > 255) return false;
            spec.payload[4 + j] = u8(item->payload);
        } else if (item->kind != ValueKind::Null && (item->kind != ValueKind::Ref || !item->payload ||
                   item->payload >= model->refs.size() || model->format_ref(u32(item->payload)) != "null")) return false;
    }
    std::vector<u8> tag;
    if (!encode_tagged_property(pkg, spec, tag, error)) return false;
    encoded.insert(encoded.end(), tag.begin(), tag.end());
    pos = start + p.total_end_offset;
    return true;
}

const BootstrapProperty* archived_input(const PackageData& pkg, const field_detail::EditContext& ctx, const TaggedProperty* parent,
                                        const TaggedProperty& field, int depth, std::string_view owner) {
    const auto& s = pkg.summary;
    if (!ctx.owner || !parent || !ctx.root || !pkg.reflection || field.array_index || field.type_display != "ObjectProperty" ||
        field.raw_value.size() != 4 || field.flags || !field.prop_guid.empty() || parent->array_index || parent->flags ||
        ctx.root->array_index || ctx.root->flags || s.ue4_version != 522 || s.licensee_version || (s.package_flags & 0x80002200u) ||
        (field.name != "InputModifierClass" && field.name != "Metadata")) return nullptr;
    const auto& root = *ctx.root;
    const auto* decl = field_detail::property_declaration(pkg, *ctx.owner, root.name, 0);
    if (!decl || decl->kind != "ArrayProperty" || !decl->element || decl->element->kind != "StructProperty") return nullptr;
    const auto cls = field_detail::reflected_class_path(pkg, ctx.owner->class_index);
    if (field.name == "InputModifierClass" && depth == 1 && s.ue5_version == 1017 && !field.is_legacy_tag && parent == &root &&
        cls == "/Script/ChaosModularVehicleEngine.ModularVehicleBaseComponent" && root.name == "InputConfig" &&
        root.type_display == "ArrayProperty(StructProperty(ModuleInputSetup(/Script/ChaosVehiclesCore)))" &&
        owner == "/Script/ChaosVehiclesCore.ModuleInputSetup" && decl->element->target == owner) {
        static const auto modifier = [] {
            BootstrapProperty p;
            p.name = "InputModifierClass";
            p.kind = "ClassProperty";
            p.target = "/Script/ChaosVehiclesCore.DefaultModularVehicleInputModifier";
            return p;
        }();
        return &modifier;
    }
    if (field.name != "Metadata" || depth != 2 || root.name != "Mappings" || parent->name != "PlayerMappableOptions" ||
        cls != "/Script/EnhancedInput.InputMappingContext" || decl->element->target != "/Script/EnhancedInput.EnhancedActionKeyMapping" ||
        pkg.reflection->find_type("/Script/EnhancedInput.PlayerMappableKeyOptions")) return nullptr;
    if (s.ue5_version == 1011) {
        size_t pos = 0;
        i32 count, size;
        std::string name;
        if (!field.is_legacy_tag || root.type_display != "ArrayProperty(StructProperty)" ||
            parent->type_display != "StructProperty(PlayerMappableKeyOptions)" || !take(Bytes(root.raw_value), pos, count) || count <= 0 ||
            !legacy_header(pkg, root.raw_value, pos, name, size) || name != "EnhancedActionKeyMapping" || size <= 0 ||
            size_t(size) != root.raw_value.size() - pos) return nullptr;
    } else if (s.ue5_version != 1013 || field.is_legacy_tag ||
               root.type_display != "ArrayProperty(StructProperty(EnhancedActionKeyMapping(/Script/EnhancedInput)))" ||
               parent->type_display != "StructProperty(PlayerMappableKeyOptions(/Script/EnhancedInput))") return nullptr;
    const auto* prop = pkg.reflection->find_property("/Script/EnhancedInput.PlayerMappableKeySettings", "Metadata");
    return prop && prop->name == field.name && prop->kind == "ObjectProperty" && prop->target == "/Script/CoreUObject.Object" ? prop : nullptr;
}

struct ViewModelChange {
    bool changed = false, manual = false, released = false, setter = false, optional = false, other = false;

    void observe(Codec& codec, Value x, const TaggedProperty& p, const std::vector<u8>& b) {
        if (p.name == "CreationType") {
            changed |= b != p.raw_value;
            manual = codec.literal(x, "EMVVMBlueprintViewModelContextCreationType::Manual");
        } else if (p.name == "Resolver") {
            changed |= b != p.raw_value;
            released = b == encode_object_property_bytes(0);
        } else if (p.type_display == "BoolProperty") {
            if (b.size() != 1) other = true;
            else if (p.name == "bCreateSetterFunction") setter = b.front() != 0;
            else if (p.name == "bOptional") optional = b.front() != 0;
            else other |= bool(b.front()) != p.bool_val;
        } else other |= b != p.raw_value;
    }

    bool valid(const PackageData& pkg, const field_detail::EditContext& ctx, const TaggedPropertyBlock& block) const {
        return !changed || (manual && released && setter && optional && !other && ctx.allow_keys && ctx.owner && ctx.root &&
               ctx.root->name == "AvailableViewModels" && field_detail::resolver_context(pkg, *ctx.owner, block));
    }
};

bool Codec::tagged(Value v, int depth, std::string_view owner) {
    TaggedPropertyBlock block;
    const size_t start = pos;
    const size_t written = encoded.size();
    if (!field_detail::read_fields(pkg, bytes.subspan(pos), block, error)) return false;
    if (!begin(v, block.props.size())) return cache_edit(v, depth, owner, block);
    const auto keys = refs ? std::vector<std::string>{} : block.projected_keys();
    const auto version = model && owner.starts_with("/Script/Niagara.") ? pkg.summary.find_custom_version("Niagara") : -1;
    const bool terminal = model && context.owner && owner == "/Script/Engine.EdGraphTerminalType";
    const bool mapping = model && context.owner && !context.restoring && owner == "/Script/EnhancedInput.EnhancedActionKeyMapping";
    const bool view_model = model && context.owner && !context.restoring && owner == "/Script/ModelViewViewModelBlueprint.MVVMBlueprintViewModelContext";
    ViewModelChange source;
    std::string_view setting_mode;
    i32 settings = 0;
    bool has_settings = false, changed_settings = false, changed_mode = false, check_subject = false;
    bool check_emitter = false, check_event = false;
    std::string_view category, subcategory;
    i32 terminal_object = 0;
    bool check_terminal = false;
    std::set<std::string> names;
    for (size_t i = 0; i < block.props.size(); ++i) {
        auto& p = block.props[i];
        if (context.parameter_store && (owner == "/Script/Niagara.NiagaraParameterStore" ||
            owner == "/Script/Niagara.NiagaraUserRedirectionParameterStore") && store_array(v, block, i, start)) continue;
        Value x = nullptr;
        if (refs) {
            if (i) emit(", ");
            emit(detail::asset::field_name(p, names));
        } else if (!child(v, i, keys[i], x)) return false;
        std::vector<u8> b;
        std::string projection;
        const auto id = model ? static_cast<u32>(x - model->values.data()) : 0;
        auto nested = context;
        const bool legacy_pin = p.is_legacy_tag && p.type_display == "StructProperty(EdGraphPinType)" &&
            ((owner == "/Script/Engine.BPVariableDescription" && p.name == "VarType") ||
             (owner == "/Script/NiagaraEditor.AddedPinData" && p.name == "PinType"));
        const bool legacy_input = p.is_legacy_tag && !p.flags && !p.array_index && p.name == "Input" &&
            p.type_display == "StructProperty(ExpressionInput)" && material_input_record(owner) &&
            tag && !tag->reflected_type.empty();
        const bool aliases = p.is_legacy_tag && !p.array_index && owner == "/Script/Niagara.NiagaraUserRedirectionParameterStore" &&
            p.name == "UserParameterRedirects" && p.type_display == "MapProperty(StructProperty, StructProperty)" &&
            pkg.summary.find_custom_version("Niagara") >= 0 && pkg.summary.find_custom_version("Niagara") < 53;
        nested.parameter_store = context.parameter_store && (aliases || p.name == "SortedParameterOffsets" || p.name == "Name");
        nested.declaration = (model || legacy_pin || legacy_input || aliases) && pkg.reflection && !owner.empty() ?
            pkg.reflection->find_serialized_property(owner, p.name) : nullptr;
        if (nested.declaration && (nested.declaration->name != p.name || u32(p.array_index) >= nested.declaration->array_dim))
            nested.declaration = nullptr;
        if (legacy_pin && nested.declaration && nested.declaration->kind == "StructProperty" &&
            nested.declaration->target == "/Script/Engine.EdGraphPinType" && pkg.summary.find_custom_version("FrameworkObject") >= 26)
            p.reflected_type = {{"StructProperty", 1}, {"EdGraphPinType", 1}, {"/Script/Engine", 0}};
        if (legacy_input && nested.declaration && nested.declaration->kind == "StructProperty" &&
            nested.declaration->target == "/Script/Engine.ExpressionInput")
            p.reflected_type = {{"StructProperty", 1}, {"ExpressionInput", 1}, {"/Script/Engine", 0}};
        if (aliases && nested.declaration && nested.declaration->kind == "MapProperty") {
            const auto variable = [](const BootstrapProperty* d) {
                return d && d->kind == "StructProperty" && d->target == "/Script/Niagara.NiagaraVariable";
            };
            if (variable(nested.declaration->key.get()) && variable(nested.declaration->value.get()))
                p.reflected_type = {{"MapProperty", 2}, {"StructProperty", 1}, {"NiagaraVariable", 1}, {"/Script/Niagara", 0},
                                    {"StructProperty", 1}, {"NiagaraVariable", 1}, {"/Script/Niagara", 0}};
        }
        if (model && version >= 0 && version < 53 && owner == "/Script/Niagara.NiagaraTypeDefinition" &&
            pkg.reflection && (p.name == "Struct" || p.name == "Enum") && p.type_display == "ObjectProperty")
            nested.declaration = pkg.reflection->find_property(owner, "ClassStructOrEnum");
        const bool input = model && !nested.declaration && (p.name == "InputModifierClass" || p.name == "Metadata") &&
                           (nested.declaration = archived_input(pkg, context, tag, p, depth, owner));
        bool decoded = false;
        if (model && context.owner && version >= 0 && version < 64 && p.name == "VarData" &&
            (owner == "/Script/Niagara.NiagaraVariable" || owner == "/Script/Niagara.NiagaraVariableWithOffset") &&
            p.type_display == "ArrayProperty(ByteProperty)" && x->kind == ValueKind::Container &&
            model->containers[u32(x->payload)].kind == ContainerKind::Bracket) {
            const auto entries = model->container_entries(u32(x->payload));
            if (entries.size() <= 64 && p.raw_value.size() != entries.size() + 4) {
                const auto count = i32(entries.size());
                b.resize(4);
                std::memcpy(b.data(), &count, 4);
                for (const auto entry : entries) {
                    const auto& value = model->values[model->value_of_entry(entry)];
                    if (model->entries[entry].head || value.kind != ValueKind::Int || value.payload > 255) return false;
                    b.push_back(u8(value.payload));
                }
                decoded = true;
            }
        }
        if (!decoded) decoded = process(pkg, p, model, id, depth + 1, projection, b, error, &opaque_children, refs, visit, nested, owner);
        if (model && decoded && context.owner && !context.restoring && p.type_display == "ObjectProperty" && b != p.raw_value) {
            const bool handle = owner == "/Script/Engine.ActorInstanceHandle" && (p.name == "Actor" || p.name == "ReferenceObject");
            if ((context.owner->object_flags & 0x10u) && (handle || (owner == "/Script/Engine.HitResult" && p.name == "Component"))) {
                error = "default hit requires the matching actor and component templates"; return false;
            }
            if (b != encode_object_property_bytes(0) && (handle || (view_model && p.name == "InstancedViewModel") ||
                (owner == "/Script/MovieScene.MovieSceneDynamicBinding" && (p.name == "Function" || p.name == "WeakEndpoint")) ||
                (owner == "/Script/Engine.ExposedValueHandler" && p.name == "Function") ||
                (owner == "/Script/StateTreeModule.StateTreePropertyPathSegment" && p.name == "InstanceStruct"))) {
                error = "reference requires its generated binding or live instance"; return false;
            }
        }
        if (view_model && decoded) source.observe(*this, x, p, b);
        if (model && context.owner && decoded && b != p.raw_value && !p.is_legacy_tag &&
            owner == "/Script/ModelViewViewModelBlueprint.MVVMBlueprintViewConversionPath" &&
            (p.name == "SourceToDestinationConversion" || p.name == "DestinationToSourceConversion")) {
            error = "MVVM conversion needs a matching saved input path and binding direction"; return false;
        }
        if (model && context.owner && decoded && b != p.raw_value && owner == "/Script/Engine.AnimNotifyEvent" &&
            (p.name == "Notify" || p.name == "NotifyStateClass")) {
            const auto& object = context.restoring ? p.raw_value : b;
            const auto& before = context.restoring ? b : p.raw_value;
            if (!context.allow_keys || !context.notify || context.notify->attachment || !context.root ||
                context.root->name != "Notifies" || object.size() != 4 || before.size() != 4) {
                error = "expected one complete animation notify attachment"; return false;
            }
            i32 from, to;
            std::memcpy(&from, before.data(), 4);
            std::memcpy(&to, object.data(), 4);
            if (from < 0 || to <= 0) { error = "animation notify must be a local export"; return false; }
            if (!from) context.notify->attachment = to;
            else ++context.notify->replacements;
        }
        if (input && decoded && !context.restoring && b != p.raw_value) {
            i32 index;
            if (b.size() != 4) return false;
            std::memcpy(&index, b.data(), 4);
            if (index && (p.name == "Metadata" ? detail::engine_asset_import(pkg, index, "Texture2D").empty() :
                field_detail::reflected_class_path(pkg, index) != nested.declaration->target)) {
                error = "expected an imported mapping icon or the archived vehicle modifier class"; return false;
            }
        }
        if (model && decoded && !context.restoring && tag && tag->type_display == "StructProperty(MaterialCachedParameters)" &&
            b != p.raw_value && (p.name == "ScalarCurveValues" || p.name == "ScalarCurveAtlasValues" ||
            (p.name == "ScalarValues" && std::ranges::any_of(block.props, [](const auto& item) {
                return (item.name == "ScalarCurveValues" || item.name == "ScalarCurveAtlasValues") && item.raw_value.size() > 4 &&
                       std::ranges::any_of(Bytes(item.raw_value).subspan(4), [](u8 byte) { return byte != 0; });
            })))) {
            error = "curve, atlas and scalar row must be edited together"; return false;
        }
        if (model && context.owner && !context.restoring && decoded && owner == "/Script/LiveLinkInterface.LiveLinkSubjectPreset" &&
            pkg.summary.ue5_version == 1009 && (p.name == "Settings" || p.name == "Key" || p.name == "Role") && b != p.raw_value)
            check_subject = true;
        if (model && context.owner && !context.restoring && decoded && context.root && context.root->name == "EmitterHandles" &&
            (p.name == "EmitterMode" || p.name == "StatelessEmitter" || p.name == "VersionedInstance") && b != p.raw_value)
            check_emitter = true;
        if (model && context.owner && !context.restoring && decoded && owner == "/Script/MovieSceneTracks.MovieSceneEvent" &&
            (p.name == "Ptrs" || p.name == "WeakEndpoint" || p.name == "BoundObjectPinName") && b != p.raw_value)
            check_event = true;
        if (mapping && decoded) {
            if (p.name == "SettingBehavior") {
                if (!setting_mode.empty() || !string_value(x, setting_mode)) return false;
                changed_mode = b != p.raw_value;
            } else if (p.name == "PlayerMappableKeySettings") {
                if (has_settings || p.type_display != "ObjectProperty" || b.size() != 4) return false;
                has_settings = true;
                changed_settings = b != p.raw_value;
                std::memcpy(&settings, b.data(), 4);
            }
        }
        if (terminal && decoded) {
            if (p.name == "TerminalCategory") {
                if (!category.empty() || !string_value(x, category)) return false;
                check_terminal |= b != p.raw_value && (category == "object" || category == "struct");
            } else if (p.name == "TerminalSubCategory") {
                if (!subcategory.empty() || !string_value(x, subcategory)) return false;
            } else if (p.name == "TerminalSubCategoryObject") {
                if (p.type_display != "ObjectProperty" || b.size() != 4) return false;
                check_terminal |= b != p.raw_value;
                std::memcpy(&terminal_object, b.data(), 4);
            }
        }
        if (visit && visit->tag) visit->tag(id, p, decoded);
        if (!decoded) {
            if (refs && refs->failed) return false;
            if (model) {
                if ((p.flags & 0x20) && (x->kind == ValueKind::Null ||
                    (x->kind == ValueKind::Ref && x->payload < model->refs.size() && model->format_ref(u32(x->payload)) == "null"))) {
                    copy(start + p.total_end_offset);
                    continue;
                }
                std::string_view edit;
                if (!(p.flags & 0x20) && string_value(x, edit) && edit.starts_with("hex:") && edit.substr(4) == bytes_to_hex(p.raw_value)) {
                    std::string baseline;
                    if (!field_detail::project(pkg, p, depth + 1, baseline)) {
                        opaque_children = true;
                        copy(start + p.total_end_offset);
                        error.clear();
                        continue;
                    }
                }
                error = "unsupported or invalid nested field " + keys[i] + ": " + error;
                return false;
            }
            if (!(p.flags & 0x20)) opaque_children = true;
            if (refs) emit(" : " + detail::asset::field_type(p));
            else emit((p.flags & 0x20) ? "null" : field_detail::quote("hex:" + bytes_to_hex(p.raw_value)));
            continue;
        }
        if (refs) emit(" = ");
        if (!model) { emit(projection); continue; }
        if (b.size() > INT32_MAX) return false;
        const auto tag = encoded.size();
        copy(start + p.value_offset);
        if (p.type_nodes[0].name == "BoolProperty") {
            const auto mask = p.is_legacy_tag ? 1 : 16;
            const auto value = p.is_legacy_tag ? 0 : bytes[pos] & ~mask;
            encoded.push_back(static_cast<u8>(value | (b.front() ? mask : 0)));
            ++pos;
        } else {
            const auto size = static_cast<i32>(b.size());
            std::memcpy(encoded.data() + tag + p.size_field_offset - p.tag_offset, &size, 4);
            encoded.insert(encoded.end(), b.begin(), b.end());
            pos += p.value_size;
        }
        copy(start + p.total_end_offset);
    }
    if (!source.valid(pkg, context, block)) {
        error = "switching a view model to Manual requires releasing the resolver and enabling setter and optional"; return false;
    }
    if (changed_mode || changed_settings) {
        const bool use = setting_mode == "EPlayerMappableKeySettingBehaviors::OverrideSettings";
        if ((changed_settings && settings && !use) || (use && !detail::valid_mapping_settings(pkg, *context.owner, settings))) {
            error = "player mapping override requires named settings owned by the context"; return false;
        }
    }
    if (check_terminal && !context.restoring) {
        const auto kind = field_detail::reflected_object_kind(pkg, terminal_object);
        if (subcategory != "None" || !((category == "object" && kind == 1) || (category == "struct" && kind == 2) ||
            (category == "None" && !terminal_object))) {
            error = "terminal object requires its matching category"; return false;
        }
    }
    copy(start + block.bytes_consumed);
    if (check_event && !field_detail::valid_event_change(pkg, {*context.owner, context.root, tag, owner}, block,
                                                         Bytes(encoded).subspan(written), context.allow_keys)) {
        error = "movie scene event requires a consistent function, endpoint, pin and property owner"; return false;
    }
    if (check_subject && !detail::valid_subject_settings(pkg, *context.owner, Bytes(encoded).subspan(written))) {
        error = "Live Link settings must match the subject key, role and preset"; return false;
    }
    if (check_emitter && (owner != "/Script/Niagara.NiagaraEmitterHandle" ||
        !detail::valid_emitter_handle(pkg, *context.owner, Bytes(encoded).subspan(written),
            context.new_names ? std::span<const std::string>(*context.new_names) : std::span<const std::string>{}))) {
        error = "Niagara emitter mode requires a matching local instance and valid version"; return false;
    }
    emit(" }");
    return true;
}

bool Codec::pin_type(Value v) {
    GraphPinType pin;
    size_t used = 0;
    if (!decode_graph_pin_type(pkg, bytes.subspan(pos), pin, used, error)) return false;
    const auto original = pin;
    auto integer = [&](Value item, auto& n) {
        if (!model) { emit(std::to_string(n)); return true; }
        using T = std::remove_reference_t<decltype(n)>;
        const auto value = std::bit_cast<i64>(item->payload);
        if (item->kind != ValueKind::Int || !std::in_range<T>(value)) return false;
        n = T(value);
        return true;
    };
    auto index = [&](Value item, i32& n) { return refs ? emit_reference(n) : integer(item, n); };
    auto symbol = [&](Value item, std::string& name) {
        if (!model) return literal(item, name);
        std::string_view value;
        if (!string_value(item, value)) return false;
        name = value;
        return true;
    };
    const GraphPinTypeLayout layout(pkg.summary);
    auto terminal = [&](Value item, GraphPinTerminal& t, bool map_value) {
        Value x;
        size_t n = 3;
        return child(item, 0, "Category", x) && symbol(x, t.category) &&
               child(item, 1, "Subcategory", x) && symbol(x, t.subcategory) &&
               child(item, 2, "TypeObject", x) && index(x, t.subcategory_object) &&
               ((!map_value && !layout.constant) || (child(item, n++, "Const", x) && boolean(x, t.is_const))) &&
               child(item, n++, "Weak", x) && boolean(x, t.is_weak_pointer) &&
               (!layout.wrapper || (child(item, n, "ObjectWrapper", x) && boolean(x, t.is_uobject_wrapper)));
    };
    Value x;
    const bool map = pin.container == 3;
    size_t n = 4 + layout.constant + layout.wrapper;
    if (!begin(v, n + 2 + layout.precision + 3 * layout.member + map) || !terminal(v, pin, false) ||
        !child(v, n++, "Container", x) || !integer(x, pin.container) ||
        !child(v, n++, "Reference", x) || !boolean(x, pin.is_reference)) return false;
    if (layout.precision && (!child(v, n++, "SinglePrecision", x) || !boolean(x, pin.single_precision))) return false;
    if (layout.member && (!child(v, n++, "MemberParent", x) || !index(x, pin.member_parent) ||
        !child(v, n++, "Member", x) || !symbol(x, pin.member_name) ||
        !child(v, n++, "MemberGuid", x) || !symbol(x, pin.member_guid))) return false;
    if (map) {
        if (!child(v, n, "ValueType", x) || !begin(x, 5 + layout.wrapper) || !terminal(x, pin.value_type, true)) return false;
        emit(" }");
    }
    emit(" }");
    if (!model || original == pin) { copy(pos + used); return true; }
    const auto valid = [&](const GraphPinTerminal& old, const GraphPinTerminal& t) {
        if (old == t) return true;
        const auto& cat = t.category;
        const bool object = cat == "object" || cat == "class" || cat == "softobject" || cat == "softclass" || cat == "interface";
        if ((t.is_weak_pointer && cat != "object") || (t.is_uobject_wrapper && !object) ||
            (t.is_weak_pointer && t.is_uobject_wrapper)) return false;
        if (old.category == cat && old.subcategory == t.subcategory && old.subcategory_object == t.subcategory_object) return true;
        const int kind = field_detail::reflected_object_kind(pkg, t.subcategory_object);
        if (cat == "real") return !kind && (t.subcategory == "float" || t.subcategory == "double");
        if (t.subcategory != "None") return false;
        if (object) return kind == 1;
        if (cat == "mcdelegate" || cat == "delegate") return !kind && &t == static_cast<const GraphPinTerminal*>(&pin);
        if (cat == "struct") return kind == 2;
        if (cat == "byte") return kind == 0 || kind == 3;
        return !kind && (cat == "bool" || cat == "int" || cat == "int64" || cat == "name" || cat == "string" || cat == "text");
    };
    if (pin.container > 3 || (pin.container == 3) != map) return false;
    if (!context.restoring) {
        if ((pin.single_precision && pin.category != "real") || !valid(original, pin) || !valid(original.value_type, pin.value_type)) return false;
        if (pin.category != original.category || pin.member_parent != original.member_parent || pin.member_name != original.member_name ||
            pin.member_guid != original.member_guid) {
            const bool has_guid = pin.member_guid.find_first_not_of('0') != std::string::npos;
            if (pin.category == "delegate" || pin.category == "mcdelegate") {
                const bool multi = pin.category == "mcdelegate";
                if (has_guid ? !field_detail::blueprint_delegate(pkg, pin.member_parent, pin.member_name, pin.member_guid, multi) :
                               !field_detail::native_delegate(pkg, pin.member_parent, pin.member_name, multi)) return false;
            } else if (has_guid || pin.member_parent || (!pin.member_name.empty() && pin.member_name != "None")) return false;
        }
    }
    if (context.new_names) {
        auto& names = *context.new_names;
        auto add = [&](const std::string& name) {
            if (!name.empty() && std::ranges::find(pkg.names, name) == pkg.names.end() && std::ranges::find(names, name) == names.end())
                names.push_back(name);
        };
        if (pkg.summary.find_custom_version("FrameworkObject") >= 31) {
            if (pin.category != original.category) add(pin.category);
            if (pin.subcategory != original.subcategory) add(pin.subcategory);
            if (pin.value_type.category != original.value_type.category) add(pin.value_type.category);
            if (pin.value_type.subcategory != original.value_type.subcategory) add(pin.value_type.subcategory);
        }
        if (pin.member_name != original.member_name) add(pin.member_name);
    }
    std::vector<u8> result;
    const std::span<const std::string> names = context.new_names ? std::span(*context.new_names) : std::span<const std::string>{};
    if (!encode_graph_pin_type(pkg, bytes.subspan(pos, used), pin, result, error, names)) return false;
    encoded.insert(encoded.end(), result.begin(), result.end());
    pos += used;
    return true;
}

struct NiagaraDefinition {
    i32 object = 0;
    u16 kind = 0;
    u8 flags = 0;

    bool load(const PackageData& pkg, Bytes bytes, std::string& error, bool with_data = false) {
        TaggedPropertyBlock block;
        if (!field_detail::read_fields(pkg, bytes, block, error)) return false;
        size_t end = block.bytes_consumed;
        if (with_data) {
            i32 size;
            if (!take(bytes, end, size) || size < 0 || size_t(size) != bytes.size() - end) return false;
        } else if (end != bytes.size()) return false;
        const auto version = pkg.summary.find_custom_version("Niagara");
        const bool split = version >= 0 && version < 53;
        i32 enumeration = 0;
        unsigned seen = 0;
        for (const auto& p : block.props) {
            if (p.array_index || (p.flags & 0x20) || p.type_nodes.size() != 1) return false;
            const auto& type = p.type_nodes[0].name;
            auto read = [&](auto& value, unsigned bit) {
                if ((seen & bit) || p.raw_value.size() != sizeof(value)) return false;
                std::memcpy(&value, p.raw_value.data(), sizeof(value));
                seen |= bit;
                return true;
            };
            if (split) {
                if (p.name == "Struct" && type == "ObjectProperty" && read(object, 1)) continue;
                if (p.name == "Enum" && type == "ObjectProperty" && read(enumeration, 2)) continue;
                return false;
            }
            if (p.name == "ClassStructOrEnum" && type == "ObjectProperty" && read(object, 1)) continue;
            if (p.name == "UnderlyingType" && type == "UInt16Property" && read(kind, 2)) continue;
            if (p.name == "Flags" && type == "ByteProperty" && read(flags, 4)) continue;
            return false;
        }
        const auto actual = field_detail::reflected_object_kind(pkg, object);
        if (split) {
            if (actual != 1 && actual != 2) return false;
            if (enumeration) {
                if (actual != 2 || asset_object_path(pkg, object) != "/Script/Niagara.NiagaraInt32" ||
                    field_detail::reflected_object_kind(pkg, enumeration) != 3) return false;
                object = enumeration;
                kind = 3;
            } else kind = u16(actual);
            return true;
        }
        if (version >= 53 && version < 64 && !(seen & 2) && actual == 2) kind = 2;
        return kind == actual;
    }

    bool valid_data(const PackageData& pkg, Bytes data) const {
        if (data.empty()) return true;
        if (data.size() != field_detail::niagara_data_size(pkg, object)) return false;
        const auto type = asset_object_path(pkg, object);
        if (kind == 3) {
            const auto* enumeration = pkg.reflection ? pkg.reflection->find_type(type) : nullptr;
            i32 ordinal;
            std::memcpy(&ordinal, data.data(), 4);
            return enumeration && enumeration->kind == "Enum" && std::ranges::any_of(enumeration->values, [&](const auto& item) {
                return item.selectable() && item.value == std::to_string(ordinal);
            });
        }
        if (type == "/Script/Niagara.NiagaraInt32") return true;
        if (type == "/Script/Niagara.NiagaraParameterMap") return data.front() == 0;
        if (data.size() % 4) return false;
        double norm = 0;
        for (size_t i = 0; i < data.size(); i += 4) {
            u32 bits;
            std::memcpy(&bits, data.data() + i, 4);
            if (type == "/Script/Niagara.NiagaraBool") return !bits || bits == UINT32_MAX;
            const double value = std::bit_cast<float>(bits);
            if (!std::isfinite(value)) return false;
            norm += value * value;
        }
        return (type != "/Script/CoreUObject.Quat4f" && type != "/Script/CoreUObject.Quat") || std::abs(norm - 1.0) <= 1e-4;
    }
};

bool key_name(const PackageData&, Bytes, const std::vector<std::string>*, std::string&);

struct NiagaraAlias {
    std::string name;
    NiagaraDefinition type;

    bool read(const PackageData& pkg, Bytes bytes, size_t& pos, const std::vector<std::string>* names, std::string& error) {
        TaggedPropertyBlock block;
        if (pos >= bytes.size() || !field_detail::read_fields(pkg, bytes.subspan(pos), block, error)) return false;
        bool data = false;
        for (const auto& p : block.props) {
            if (p.array_index || p.flags) return false;
            if (p.name == "Name" && p.type_display == "NameProperty" && name.empty() && key_name(pkg, p.raw_value, names, name)) continue;
            if (p.name == "TypeDef" && p.type_display == "StructProperty(NiagaraTypeDefinition)" && !type.object &&
                type.load(pkg, p.raw_value, error)) continue;
            if (p.name != "VarData" || data || p.type_display != "ArrayProperty(ByteProperty)" ||
                p.raw_value.size() != 4 || std::ranges::any_of(p.raw_value, [](u8 b) { return b != 0; })) return false;
            data = true;
        }
        pos += block.bytes_consumed;
        return !name.empty() && name != "none" && type.object;
    }
};

struct NiagaraStore {
    struct Slot {
        NiagaraDefinition type;
        i32 offset = -1;
        Bytes name;
    };
    std::vector<Slot> slots;
    Bytes data, objects;
    const TaggedProperty* redirects = nullptr;

    bool load(const PackageData& pkg, const TaggedPropertyBlock& fields, std::string& error) {
        for (const auto& p : fields.props) {
            size_t cursor = 0;
            i32 n;
            const Bytes raw(p.raw_value);
            if (p.name == "UserParameterRedirects") {
                if (redirects || p.array_index || p.type_display != "MapProperty(StructProperty, StructProperty)") return false;
                redirects = &p;
            }
            if (p.name == "ParameterData" || p.name == "UObjects") {
                const bool scalar = p.name == "ParameterData";
                auto& dest = scalar ? data : objects;
                if (!dest.empty() || p.array_index || p.type_display != (scalar ? "ArrayProperty(ByteProperty)" : "ArrayProperty(ObjectProperty)") ||
                    !take(raw, cursor, n) || n < 0 || raw.size() - cursor != size_t(n) * (scalar ? 1 : 4)) return false;
                dest = raw.subspan(cursor);
            }
            if (p.name != "SortedParameterOffsets") continue;
            i32 size;
            std::string name;
            if (!slots.empty() || p.array_index || p.type_display != "ArrayProperty(StructProperty)" ||
                !take(raw, cursor, n) || n <= 0 || n > max_count || !legacy_header(pkg, raw, cursor, name, size) ||
                name != "NiagaraVariableWithOffset") return false;
            for (i32 i = 0; i < n; ++i) {
                TaggedPropertyBlock element;
                if (!field_detail::read_fields(pkg, raw.subspan(cursor), element, error) || !element.bytes_consumed) return false;
                cursor += element.bytes_consumed;
                auto& slot = slots.emplace_back();
                for (const auto& part : element.props) {
                    if (part.array_index) return false;
                    if (part.name == "Name") {
                        if (!slot.name.empty() || part.type_display != "NameProperty" || part.raw_value.size() != 8) return false;
                        slot.name = raw.subspan(cursor - element.bytes_consumed + part.value_offset, 8);
                    } else if (part.name == "Offset") {
                        size_t pos = 0;
                        if (slot.offset != -1 || part.type_display != "IntProperty" || part.raw_value.size() != 4 ||
                            !take(part.raw_value, pos, slot.offset) || slot.offset < 0) return false;
                    } else if (part.name == "TypeDef" && (slot.type.object || part.type_display != "StructProperty(NiagaraTypeDefinition)" ||
                        !slot.type.load(pkg, part.raw_value, error))) return false;
                }
                if (slot.offset < 0 || !slot.type.object) return false;
            }
            if (cursor != raw.size()) return false;
        }
        return !slots.empty();
    }

    bool valid_aliases(const PackageData& pkg, const std::vector<std::string>* names, std::string& error) const {
        std::map<std::string, i32> user;
        const Bytes raw(redirects->raw_value);
        size_t pos = 0;
        i32 removed, count;
        if (!take(raw, pos, removed) || removed || !take(raw, pos, count) || count < 0 || size_t(count) > slots.size()) return false;
        for (const auto& slot : slots) {
            std::string name;
            if (!key_name(pkg, slot.name, names, name)) return false;
            if (name.starts_with("user.") && !user.emplace(name, slot.type.object).second) return false;
        }
        if (user.size() != size_t(count)) return false;
        for (i32 i = 0; i < count; ++i) {
            NiagaraAlias from, to;
            if (!from.read(pkg, raw, pos, names, error) || !to.read(pkg, raw, pos, names, error) ||
                from.type.object != to.type.object || to.name != "user." + from.name) return false;
            const auto slot = user.find(to.name);
            if (slot == user.end() || slot->second != from.type.object) return false;
            user.erase(slot);
        }
        return pos == raw.size();
    }

    bool replaced_object(const PackageData& pkg, const NiagaraStore& next) const {
        if (objects.size() != 4 || !next.objects.empty() || next.data.size() != data.size() + 4 ||
            std::ranges::any_of(objects, [](u8 b) { return b != 0; }) || !std::ranges::equal(data, next.data.first(data.size()))) return false;
        bool replaced = false;
        std::vector<std::pair<size_t, size_t>> ranges;
        for (size_t i = 0; i < slots.size(); ++i) {
            const auto& a = slots[i];
            const auto& b = next.slots[i];
            if (a.name.empty() || !std::ranges::equal(a.name, b.name)) return false;
            if (a.type.kind == 1) {
                if (replaced || a.offset || asset_object_path(pkg, a.type.object) != "/Script/Engine.MaterialInterface" ||
                    b.type.kind != 3 || size_t(b.offset) != data.size() || !b.type.valid_data(pkg, next.data.last(4))) return false;
                replaced = true;
            } else {
                const auto width = field_detail::niagara_data_size(pkg, a.type.object);
                if (!width || a.offset != b.offset || a.type.object != b.type.object || a.type.flags != b.type.flags) return false;
                ranges.emplace_back(a.offset, width);
            }
        }
        std::ranges::sort(ranges);
        size_t end = 0;
        for (auto [start, width] : ranges) {
            if (start != end || width > data.size() - end) return false;
            end += width;
        }
        return replaced && end == data.size();
    }

    bool valid_change(const PackageData& pkg, const NiagaraStore& next, const field_detail::EditContext& ctx, std::string& error) const {
        if (slots.size() != next.slots.size()) return false;
        const bool split = pkg.summary.find_custom_version("Niagara") < 53;
        if (bool(redirects) != bool(next.redirects)) return false;
        if (redirects && split && (!valid_aliases(pkg, nullptr, error) || !next.valid_aliases(pkg, ctx.new_names, error))) return false;
        if (data.size() != next.data.size() || objects.size() != next.objects.size())
            return split && ctx.allow_keys && (ctx.restoring ? next.replaced_object(pkg, *this) : replaced_object(pkg, next));
        if (!std::ranges::equal(objects, next.objects)) {
            std::map<size_t, std::string> classes;
            for (const auto& slot : next.slots) {
                if (slot.type.kind != 1) continue;
                const auto cls = asset_object_path(pkg, slot.type.object);
                if (!pkg.reflection || pkg.reflection->is_a(cls, "/Script/Niagara.NiagaraDataInterface")) continue;
                if (!classes.emplace(size_t(slot.offset) * 4, cls).second) return false;
            }
            for (size_t pos = 0; pos < objects.size();) {
                const auto offset = pos;
                i32 object;
                if (!take(next.objects, pos, object)) return false;
                if (!object || std::ranges::equal(objects.subspan(offset, 4), next.objects.subspan(offset, 4))) continue;
                const auto cls = classes.find(offset);
                if (cls == classes.end()) return false;
                BootstrapProperty slot;
                slot.kind = "ObjectProperty";
                slot.target = cls->second;
                if (!field_detail::compatible_reference(pkg, &slot, slot.kind, object)) return false;
            }
        }
        std::vector<std::pair<size_t, size_t>> spans;
        std::set<std::pair<i32, i32>> sources, destinations;
        for (size_t i = 0; i < slots.size(); ++i) {
            const auto& a = slots[i];
            const auto& b = next.slots[i];
            const bool changed = a.type.object != b.type.object;
            const bool moved = a.offset != b.offset;
            if (changed && redirects && !split) return false;
            if (moved && (!ctx.allow_keys || changed || a.type.kind == 1 || a.type.flags != b.type.flags ||
                !sources.emplace(a.type.object, a.offset).second || !destinations.emplace(b.type.object, b.offset).second)) return false;
            if (a.type.kind == 1 || b.type.kind == 1) {
                if (!changed) continue;
                const size_t offset = size_t(a.offset) * 4;
                if (a.type.kind != 1 || b.type.kind != 1 || objects.size() < offset + 4 || !pkg.reflection ||
                    !std::ranges::equal(objects, next.objects) || std::ranges::any_of(objects.subspan(offset, 4), [](u8 byte) { return byte != 0; })) return false;
                const auto from = asset_object_path(pkg, a.type.object), to = asset_object_path(pkg, b.type.object);
                if (!pkg.reflection->is_a(from, "/Script/Engine.MaterialInterface") || !pkg.reflection->is_a(to, "/Script/Engine.MaterialInterface")) return false;
                continue;
            }
            const auto size = field_detail::niagara_data_size(pkg, a.type.object), start = size_t(a.offset);
            if (!size || size != field_detail::niagara_data_size(pkg, b.type.object) || start + size > data.size() ||
                size_t(b.offset) + size > next.data.size()) return false;
            spans.emplace_back(start, start + size);
            if ((changed || moved) && (!a.type.valid_data(pkg, data.subspan(start, size)) ||
                !b.type.valid_data(pkg, next.data.subspan(b.offset, size)))) return false;
        }
        if (sources != destinations) return false;
        std::ranges::sort(spans);
        for (size_t i = 1; i < spans.size(); ++i) if (spans[i - 1].second > spans[i].first) return false;
        return true;
    }
};

bool resize_user_material(const PackageData& pkg, const field_detail::EditContext& ctx, TaggedProperty& p) {
    const auto& s = pkg.summary;
    if (!pkg.reflection || !ctx.owner || !ctx.declaration || ctx.declaration->kind != "StructProperty" ||
        ctx.declaration->target != "/Script/Niagara.NiagaraUserRedirectionParameterStore" ||
        s.ue4_version != 518 || s.ue5_version || s.licensee_version || (s.package_flags & 0x80002200u) || s.find_custom_version("Niagara") != 51 ||
        p.name != "ExposedParameters" || !p.is_legacy_tag || p.array_index || p.flags || !p.prop_guid.empty() ||
        p.type_display != "StructProperty(NiagaraUserRedirectionParameterStore)" || ctx.owner->outer_index || ctx.owner->object_flags != 11 ||
        field_detail::reflected_class_path(pkg, ctx.owner->class_index) != "/Script/Niagara.NiagaraSystem") return false;
    TaggedPropertyBlock block, key, value;
    NiagaraStore store;
    std::string error;
    if (!field_detail::read_fields(pkg, p.raw_value, block, error) || block.props.size() != 3 || block.bytes_consumed != p.raw_value.size() ||
        !store.load(pkg, block, error) || store.redirects != &block.props[0] || !store.valid_aliases(pkg, nullptr, error) ||
        store.slots.size() != 1 + size_t(ctx.restoring) || store.slots.front().type.kind != 1 ||
        asset_object_path(pkg, store.slots.front().type.object) != "/Script/Engine.MaterialInterface") return false;
    const Bytes redirects(store.redirects->raw_value);
    if (!field_detail::read_fields(pkg, redirects.subspan(8), key, error) ||
        !field_detail::read_fields(pkg, redirects.subspan(8 + key.bytes_consumed), value, error)) return false;
    constexpr std::array<std::string_view, 3> layout{"Name", "TypeDef", "VarData"};
    if (!std::ranges::equal(key.props, layout, {}, &TaggedProperty::name) || !std::ranges::equal(value.props, layout, {}, &TaggedProperty::name) ||
        key.props[1].raw_value != value.props[1].raw_value || key.props[2].raw_value != std::vector<u8>(4) ||
        value.props[2].raw_value != std::vector<u8>(4)) return false;
    const auto& short_name = key.props[0];
    const auto& full_name = value.props[0];
    std::string a, b;
    if (!key_name(pkg, short_name.raw_value, nullptr, a) || !key_name(pkg, full_name.raw_value, nullptr, b) ||
        b != "user." + a || b.size() > 1020 || field_detail::split_name(a).number || a.empty() ||
        a.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_") != a.npos) return false;
    const auto pair = redirects.subspan(8, key.bytes_consumed + value.bytes_consumed);
    const auto word = [](i32 v) {
        std::vector<u8> bytes(sizeof(v));
        std::memcpy(bytes.data(), &v, sizeof(v));
        return bytes;
    };
    auto build = [&](i32 count, std::vector<u8>& result) {
        PropertyWriteSpec tags[3], inner;
        for (size_t i = 0; i < block.props.size(); ++i) {
            tags[i].name = block.props[i].name;
            tags[i].type_nodes = block.props[i].type_nodes;
        }
        auto& map = tags[0].payload;
        map = word(0);
        const auto n = word(count);
        map.insert(map.end(), n.begin(), n.end());
        inner.name = "SortedParameterOffsets";
        inner.type_nodes = {{"StructProperty", 1}, {"NiagaraVariableWithOffset", 0}};
        for (i32 i = 0; i < count; ++i) {
            const auto begin = map.size();
            map.insert(map.end(), pair.begin(), pair.end());
            const auto start = begin + key.bytes_consumed;
            std::memcpy(map.data() + begin + short_name.value_offset + 4, &i, 4);
            std::memcpy(map.data() + start + full_name.value_offset + 4, &i, 4);
            PropertyWriteSpec offset;
            offset.name = "Offset";
            offset.type_nodes = {{"IntProperty", 0}};
            offset.payload = word(count - i - 1);
            std::vector<u8> tag;
            if (!encode_tagged_property(pkg, offset, tag, error)) return false;
            inner.payload.insert(inner.payload.end(), tag.begin(), tag.end());
            inner.payload.insert(inner.payload.end(), map.begin() + start, map.end());
        }
        std::vector<u8> array;
        if (!encode_tagged_property(pkg, inner, array, error)) return false;
        tags[1].payload = n;
        tags[1].payload.insert(tags[1].payload.end(), array.begin(), array.end());
        tags[2].payload = n;
        tags[2].payload.resize(4 + 4 * count);
        return encode_struct_property_payload(pkg, tags, result, error);
    };
    std::vector<u8> current;
    if (block.props[1].name != "SortedParameterOffsets" || block.props[2].name != "UObjects" ||
        !build(ctx.restoring ? 2 : 1, current) || current != p.raw_value || !build(ctx.restoring ? 1 : 2, p.raw_value)) return false;
    p.size = i32(p.raw_value.size());
    p.value_size = p.raw_value.size();
    TaggedPropertyBlock next;
    NiagaraStore changed;
    return field_detail::read_fields(pkg, p.raw_value, next, error) && next.bytes_consumed == p.raw_value.size() &&
           changed.load(pkg, next, error) && changed.redirects && changed.valid_aliases(pkg, nullptr, error);
}

bool Codec::niagara_store(Value v, int depth, std::string_view name) {
    const auto start = pos, offset = encoded.size();
    const auto prior = context.parameter_store;
    context.parameter_store = context.owner && model;
    const bool valid = tagged(v, depth, "/Script/Niagara." + std::string(name));
    context.parameter_store = prior;
    if (!valid) return false;
    if (!model || !context.owner) return true;
    const auto before = bytes.subspan(start, pos - start), after = Bytes(encoded).subspan(offset);
    if (std::ranges::equal(before, after)) return true;
    TaggedPropertyBlock a, b;
    if (!field_detail::read_fields(pkg, before, a, error) || !field_detail::read_fields(pkg, after, b, error) ||
        a.props.size() != b.props.size() || a.bytes_consumed != before.size() || b.bytes_consumed != after.size()) return false;
    for (size_t i = 0; i < a.props.size(); ++i) {
        const auto& x = a.props[i];
        const auto& y = b.props[i];
        if (x.name == y.name && x.raw_value.size() == y.raw_value.size() &&
            ((x.name != "SortedParameterOffsets" && x.name != "UserParameterRedirects" && x.name != "UObjects") ||
             x.raw_value == y.raw_value)) continue;
        NiagaraStore old, next;
        if (!old.load(pkg, a, error) || !next.load(pkg, b, error) || !old.valid_change(pkg, next, context, error)) {
            error = "Niagara parameter store offsets or slot data do not match the declared types"; return false;
        }
        break;
    }
    return true;
}

bool Codec::tagged_niagara(Value v, int depth, std::string_view type) {
    const auto begin = pos, offset = encoded.size();
    if (!tagged(v, depth, "/Script/Niagara." + std::string(type))) return false;
    if (!model) return true;
    const auto before = bytes.subspan(begin, pos - begin), after = Bytes(encoded).subspan(offset);
    if (std::ranges::equal(before, after)) return true;
    NiagaraDefinition old, next;
    if (type == "NiagaraTypeDefinition") {
        if (!old.load(pkg, before, error) || !next.load(pkg, after, error) || !next.object || ((old.flags ^ next.flags) & ~1u)) {
            error = "invalid tagged Niagara type"; return false;
        }
        return true;
    }
    struct Variable {
        TaggedPropertyBlock fields;
        Bytes definition, data;
        bool load(const PackageData& pkg, Bytes bytes, std::string& error) {
            if (!field_detail::read_fields(pkg, bytes, fields, error) || fields.bytes_consumed != bytes.size()) return false;
            bool seen = false;
            for (const auto& p : fields.props) {
                if (p.name == "TypeDef") {
                    if (!definition.empty() || p.array_index || p.type_display != "StructProperty(NiagaraTypeDefinition)" || p.raw_value.empty()) return false;
                    definition = p.raw_value;
                } else if (p.name == "VarData") {
                    size_t pos = 0;
                    i32 count;
                    if (seen || p.array_index || p.type_display != "ArrayProperty(ByteProperty)" ||
                        !take(Bytes(p.raw_value), pos, count) || count < 0 || size_t(count) != p.raw_value.size() - pos) return false;
                    seen = true;
                    data = Bytes(p.raw_value).subspan(pos);
                }
            }
            return true;
        }
    } a, b;
    if (!a.load(pkg, before, error) || !b.load(pkg, after, error)) return false;
    if (std::ranges::equal(a.definition, b.definition) && std::ranges::equal(a.data, b.data)) return true;
    if (!old.load(pkg, a.definition, error) || !next.load(pkg, b.definition, error) || !next.object ||
        !old.valid_data(pkg, a.data) || !next.valid_data(pkg, b.data)) {
        error = "invalid tagged Niagara variable type or bytes"; return false;
    }
    if (type == "NiagaraVariableWithOffset" && old.object != next.object && !context.parameter_store) {
        error = "Niagara parameter store layout change"; return false;
    }
    return true;
}

bool Codec::niagara(Value v, int depth, std::string_view type) {
    const bool variable = type != "NiagaraTypeDefinition", data = type == "NiagaraVariable";
    Value x = v;
    if (variable && (!begin(v, data ? 3 : 2) || !child(v, 0, "Name", x) || !name(x, true) || !child(v, 1, "Type", x))) return false;
    const size_t start = pos, offset = encoded.size();
    if (!tagged(x, depth, "/Script/Niagara.NiagaraTypeDefinition")) return false;
    const auto before = bytes.subspan(start, pos - start);
    const auto after = Bytes(encoded).subspan(offset);
    const bool changed = model && !std::ranges::equal(before, after);
    NiagaraDefinition old, next;
    if (changed && (!old.load(pkg, before, error) || !next.load(pkg, after, error) || ((old.flags ^ next.flags) & ~1u))) {
        error = "inconsistent Niagara class, kind or type flags";
        return false;
    }
    if (data) {
        i32 size;
        if (!read(size) || size < 0 || size_t(size) > bytes.size() - pos || !child(v, 2, "VarData", x)) return false;
        const auto original = bytes.subspan(pos, size);
        if (literal(x, "hex:" + bytes_to_hex(original))) {
            if (changed && old.object != next.object && !next.valid_data(pkg, original)) return false;
            copy(pos + size);
        } else {
            std::string_view hex;
            std::vector<u8> decoded;
            if (!string_value(x, hex) || !hex.starts_with("hex:") || hex.size() > 132 ||
                !hex_to_bytes(hex.substr(4), decoded) || hex.substr(4) != bytes_to_hex(decoded) ||
                (!changed && !old.load(pkg, before, error)) || !old.valid_data(pkg, original) ||
                !(changed ? next : old).valid_data(pkg, decoded)) return false;
            replace(i32(decoded.size()));
            encoded.insert(encoded.end(), decoded.begin(), decoded.end());
            pos += size;
        }
    }
    if (variable) emit(" }");
    return true;
}

bool Codec::structure(Types t, Value v, int depth, Origin origin) {
    if (t.size() < 2 || t[0].inner_count != 1) return false;
    const auto& s = t[1].name;
    const bool native = origin == Origin::Native;
    const auto fields = [&] {
        if (model && context.owner && s == "MovieSceneEvent" && (!t[1].inner_count || !pkg.reflection))
            return tagged(v, depth, "/Script/MovieSceneTracks.MovieSceneEvent");
        if (!pkg.reflection || (!model && s != "BPVariableDescription" && s != "AddedPinData" &&
                                (!tag || tag->reflected_type.empty()))) return tagged(v, depth);
        if (t[1].inner_count == 1) return tagged(v, depth, t[2].name + '.' + s);
        const auto* declaration = context.declaration;
        if (t[1].inner_count == 2 && t.size() == 4 && !t[2].inner_count && !t[3].inner_count &&
            t[2].name.starts_with('/') && !t[2].name.starts_with("/Script/") && t[3].name.ends_with("_C")) {
            const auto path = t[2].name + '.' + t[3].name + ':' + s;
            const auto* type = pkg.reflection->find_type(path);
            return tagged(v, depth, type && type->kind == "Struct" && type->path == path && declaration &&
                          declaration->kind == "StructProperty" && declaration->target == path ? path : std::string_view{});
        }
        if (declaration && declaration->kind == "StructProperty" && declaration->target.ends_with("." + s))
            return tagged(v, depth, declaration->target);
        const auto* type = pkg.reflection->find_type(s);
        return tagged(v, depth, type && type->kind == "Struct" && type->path.ends_with("." + s) ? type->path : std::string_view{});
    };
    if (s == "InstancedStruct") {
        return t.size() == 3 && t[1].inner_count == 1 && t[2].name == "/Script/CoreUObject" && origin != Origin::Tagged &&
               field_detail::instanced_struct(pkg, bytes, pos, model, model ? u32(v - model->values.data()) : 0,
                                              text, encoded, depth, refs, visit, context);
    }
    if (field_detail::is_movie_channel(s)) {
        return t.size() == 3 && t[1].inner_count == 1 && t[2].name == "/Script/MovieScene" && origin != Origin::Tagged &&
               field_detail::movie_channel(pkg, s, bytes, pos, model, model ? u32(v - model->values.data()) : 0, text, encoded);
    }
    if (field_detail::is_pcg_selector(s) && origin != Origin::Tagged && (native || pkg.summary.ue5_version >= 1017)) {
        return t.size() == 3 && t[1].inner_count == 1 && t[2].name == "/Script/PCG" &&
               field_detail::pcg_selector(pkg, s, bytes, pos, model, model ? u32(v - model->values.data()) : 0, text, encoded, context);
    }
    if (s == "PerPlatformFloat" && ((native && t.size() == 3 && t[2].name == "/Script/CoreUObject") ||
                                    (origin == Origin::Tagged && depth && t.size() == 2 && pkg.summary.ue5_version < 1012))) {
        i32 cooked, overrides;
        return bytes.size() == 12 && read(cooked) && !cooked && number<float>(v) && read(overrides) && !overrides;
    }
    if (s == "EdGraphPinType") {
        return t.size() == 3 && t[1].inner_count == 1 && t[2].name == "/Script/Engine" &&
               origin != Origin::Tagged && pin_type(v);
    }
    if (s == "TG_Argument" && (!t[1].inner_count || t[2].name == "/Script/TextureGraph")) {
        const size_t start = pos, offset = encoded.size();
        if (native || !fields()) return false;
        if (!model || texture_argument_change(pkg, bytes.subspan(start, pos - start), Bytes(encoded).subspan(offset), context)) return true;
        error = "texture pin signature or connectivity mismatch";
        return false;
    }
    if (is_material_input(s) && (!t[1].inner_count || t[2].name == "/Script/Engine")) {
        if (origin != Origin::Tagged) {
            if (t.size() != 3 || t[1].inner_count != 1 || t[2].name != "/Script/Engine") return false;
            return field_detail::material_input(pkg, s, bytes, pos, model, model ? u32(v - model->values.data()) : 0,
                                                text, encoded, refs, context.owner, context.restoring);
        }
        const size_t start = pos, offset = encoded.size();
        if (!fields()) return false;
        if (!model || std::equal(bytes.begin() + start, bytes.begin() + pos, encoded.begin() + offset, encoded.end())) return true;
        if (!context.owner || (s != "ShadingModelMaterialInput" && s != "SubstrateMaterialInput")) return false;
        TaggedPropertyBlock block;
        const auto input = Bytes(encoded).subspan(offset);
        if (!field_detail::read_fields(pkg, input, block, error) || block.bytes_consumed != input.size()) return false;
        i32 expression = 0, output = 0;
        unsigned seen = 0;
        for (const auto& field : block.props) {
            if (field.array_index || field.type_nodes.size() != 1 || field.raw_value.size() != 4 || (field.flags & 0x20)) return false;
            const bool link = field.name == "Expression" && field.type_nodes.front().name == "ObjectProperty";
            if (!link && (field.name != "OutputIndex" || field.type_nodes.front().name != "IntProperty")) return false;
            const unsigned bit = link ? 1 : 2;
            if (seen & bit) return false;
            seen |= bit;
            std::memcpy(link ? &expression : &output, field.raw_value.data(), 4);
        }
        return (seen & 1) && (context.restoring || field_detail::material_output(pkg, *context.owner, expression, output));
    }
    if (s == "PoseDataContainer" && t[1].inner_count == 1 && t[2].name == "/Script/Engine") return fields();
    if (s == "SmartName" && (!t[1].inner_count || t[2].name == "/Script/Engine")) {
        const auto version = pkg.summary.find_custom_version("29E575DDE0A346279D10D276232CDCEA");
        Value x;
        if (!begin(v, 1 + (version < 5) + (version < 10)) || !child(v, 0, "DisplayName", x) || !name(x)) return false;
        if (version < 5 && (!child(v, 1, "UID", x) || !number<u16>(x))) return false;
        if (version < 10 && (!child(v, version < 5 ? 2 : 1, "Guid", x) || !guid(x))) return false;
        emit(" }");
        return true;
    }
    if (!native && (!t[1].inner_count || t[2].name == "/Script/Niagara") &&
        (s == "NiagaraParameterStore" || s == "NiagaraUserRedirectionParameterStore")) {
        const auto version = pkg.summary.find_custom_version("Niagara");
        if (version >= 0 && version < 64 && pkg.summary.ue5_version < 1012) return niagara_store(v, depth, s);
    }
    if ((!t[1].inner_count || t[2].name == "/Script/Niagara") &&
        (s == "NiagaraVariable" || s == "NiagaraVariableBase" || s == "NiagaraVariableWithOffset" || s == "NiagaraTypeDefinition")) {
        const auto version = pkg.summary.find_custom_version("Niagara");
        if (version >= 64 && s != "NiagaraVariableWithOffset") return niagara(v, depth, s);
        if (version >= 0 && version < 64 && !native) return tagged_niagara(v, depth, s);
    }
    if (t[1].inner_count && t[2].name != "/Script/CoreUObject") return !native && fields();
    if (s == "DateTime" || s == "Timespan") {
        Value x;
        i64 ticks;
        if (origin == Origin::Tagged || t.size() != 3 || t[1].inner_count != 1 || !begin(v, 1) ||
            !child(v, 0, "Ticks", x) || !read(ticks) || (s == "DateTime" && (ticks < 0 || ticks > 3'155'378'975'999'999'999LL))) return false;
        if (model) {
            if (x->kind != ValueKind::Int) return false;
            const auto value = std::bit_cast<i64>(x->payload);
            if (s == "DateTime" && (value < 0 || value > 3'155'378'975'999'999'999LL)) return false;
            replace(value);
        }
        if (!model) emit(std::to_string(ticks));
        emit(" }");
        return true;
    }
    if (s == "Guid") return guid(v);
    if (s == "IntPoint" || s == "IntVector") {
        Value x;
        if (!begin(v, s == "IntPoint" ? 2 : 3) || !child(v, 0, "X", x) || !number<i32>(x) || !child(v, 1, "Y", x) ||
            !number<i32>(x) || (s == "IntVector" && (!child(v, 2, "Z", x) || !number<i32>(x)))) return false;
        emit(" }");
        return true;
    }
    if (s == "SoftObjectPath" || s == "SoftClassPath") return soft(v, s);
    const bool lwc = pkg.summary.ue5_version >= 1004;
    if (s == "Box" || s == "Box3d" || s == "Box3f") {
        const bool wide = s == "Box3d" || (s == "Box" && lwc);
        if (!begin(v, 3)) return false;
        for (size_t i = 0; i < 2; ++i) {
            Value vec;
            if (!child(v, i, i ? "Max" : "Min", vec) || !begin(vec, 3)) return false;
            for (size_t j = 0; j < 3; ++j) {
                Value x;
                if (!child(vec, j, std::string_view("XYZ").substr(j, 1), x) ||
                    !(wide ? number<double>(x) : number<float>(x))) return false;
            }
            emit(" }");
        }
        Value flag;
        u8 valid;
        if (!child(v, 2, "IsValid", flag) || !read(valid) || valid > 1) return false;
        bool b = valid != 0;
        if (!boolean(flag, b)) return false;
        if (model) replace(u8(b));
        emit(" }");
        return true;
    }
    bool wide = lwc;
    std::array<std::string_view, 4> keys = {"X", "Y", "Z", "W"};
    size_t count = 4;
    if (s == "Color" || s == "LinearColor") {
        keys = {"R", "G", "B", "A"};
        wide = false;
    } else if (s == "Rotator" || s == "Rotator3d" || s == "Rotator3f") {
        keys = {"Pitch", "Yaw", "Roll", ""};
        count = 3;
    } else if (s == "Vector" || s == "Vector3d" || s == "Vector3f") count = 3;
    else if (s == "Vector2D" || s == "Vector2d" || s == "Vector2f") count = 2;
    else if (s != "Vector4" && s != "Vector4f" && s != "Vector4d" && s != "Quat" && s != "Quat4f" && s != "Quat4d") {
        return !native && fields();
    }
    if (s.ends_with('d')) wide = true;
    if (s.ends_with('f')) wide = false;
    if (!begin(v, count)) return false;
    const auto start = pos;
    for (size_t i = 0; i < count; ++i) {
        Value x;
        if (!child(v, i, keys[i], x)) return false;
        if (s == "Color") {
            if (bytes.size() - start < 4) return false;
            pos = start + (i < 3 ? 2 - i : i);
            if (!number<u8>(x)) return false;
        } else if (!(wide ? number<double>(x) : number<float>(x))) return false;
    }
    if (s == "Color" && model) std::swap(encoded[encoded.size() - 4], encoded[encoded.size() - 2]);
    emit(" }");
    return true;
}

bool editable_scalar(const PropertyTypeNode& node, bool key) {
    const auto& k = node.name;
    return !node.inner_count && (k == "Int8Property" || k == "Int16Property" || k == "IntProperty" ||
        k == "Int64Property" || k == "UInt16Property" || k == "UInt32Property" || k == "UInt64Property" ||
        k == "BoolProperty" || k == "StrProperty" || k == "NameProperty" ||
        (!key && (k == "FloatProperty" || k == "DoubleProperty")));
}

bool fold_key(std::string& name, bool ascii_only = true) {
    for (auto& c : name) {
        if (!c || (ascii_only && static_cast<unsigned char>(c) >= 128)) return false;
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    }
    return true;
}

bool key_name(const PackageData& pkg, Bytes bytes, const std::vector<std::string>* names, std::string& key) {
    size_t pos = 0;
    u32 index, number;
    if (!take(bytes, pos, index) || !take(bytes, pos, number) || pos != bytes.size()) return false;
    if (index < pkg.names.size()) key = pkg.names[index];
    else if (names && index - pkg.names.size() < names->size()) key = (*names)[index - pkg.names.size()];
    else return false;
    if (key.empty() || !fold_key(key)) return false;
    if (number) key += "_" + std::to_string(number - 1);
    return true;
}

bool selector_key(const PackageData& pkg, Bytes bytes, const std::vector<std::string>* names, std::string& key) {
    TaggedPropertyBlock block;
    std::string error;
    if (!field_detail::read_fields(pkg, bytes, block, error) || block.bytes_consumed != bytes.size()) return false;
    std::string selection = "epcgattributepropertyselection::attribute", domain = "none", attribute = "none", property = "none";
    std::string extra = "epcgextraproperties::index";
    auto append = [&](const std::string& item) { key += std::to_string(item.size()) + ':' + item; };
    for (const auto& p : block.props) {
        if (p.name == "ExtraNames") {
            size_t pos = 0;
            i32 count;
            if (!take(p.raw_value, pos, count) || count < 0 || count > max_count) return false;
            for (i32 i = 0; i < count; ++i) {
                std::string item;
                if (!read_string(p.raw_value, pos, item) || !fold_key(item)) return false;
                append(item);
            }
            if (pos != p.raw_value.size()) return false;
        } else if (!key_name(pkg, p.raw_value, names, p.name == "Selection" ? selection : p.name == "DomainName" ? domain :
                            p.name == "AttributeName" ? attribute : p.name == "PropertyName" ? property : extra)) return false;
    }
    append(selection);
    append(domain);
    append(selection.ends_with("::attribute") ? attribute : selection.ends_with("::property") ? property : extra);
    return true;
}

bool compound_key_type(Types t) {
    if (t.size() != 3 || t[0].name != "StructProperty" || t[0].inner_count != 1 || t[1].inner_count != 1 || t[2].inner_count) return false;
    const auto& name = t[1].name;
    const auto& module = t[2].name;
    return (module == "/Script/Niagara" && (name == "NiagaraVariableBase" || name == "NiagaraVariable" || name == "NiagaraScriptDataKey")) ||
        (module == "/Script/NiagaraCore" && name == "NiagaraCompileHash") ||
        (module == "/Script/Engine" && name == "AnimationCurveIdentifier") ||
        (module == "/Script/ControlRig" && name == "RigElementKey") ||
        (module == "/Script/RigVM" && name == "RigVMGraphFunctionIdentifier") ||
        (module == "/Script/StateTreeEditorModule" && name == "StateTreeEditorColor") ||
        (module == "/Script/OptimusCore" && name == "OptimusValueIdentifier") ||
        (module == "/Script/AvalancheSceneTree" && name == "AvaSceneItem") ||
        (module == "/Script/AvalancheModifiers" && name == "AvaTranslucentPriorityModifierComponentState") ||
        (module == "/Script/AvalancheTag" && name == "AvaTagId") ||
        (module == "/Script/MetasoundFrontend" && name == "MetasoundFrontendVersion") ||
        (module == "/Script/GameplayTags" && name == "GameplayTag") ||
        (module == "/Script/TextureGraph" && name == "TG_Id");
}

struct KeyRecord {
    const PackageData& pkg;
    const std::vector<std::string>* names;
    std::string& key;
    TaggedPropertyBlock block{};

    bool load(Bytes bytes) {
        std::string error;
        if (!field_detail::read_fields(pkg, bytes, block, error) || block.bytes_consumed != bytes.size()) return false;
        std::set<std::string_view> found;
        for (const auto& p : block.props)
            if (p.array_index || (p.flags & 0x20) || p.type_nodes.empty() || !found.emplace(p.name).second) return false;
        return true;
    }

    const TaggedProperty* field(std::string_view name) const {
        const auto it = std::ranges::find(block.props, name, &TaggedProperty::name);
        return it == block.props.end() ? nullptr : &*it;
    }

    void append(std::string_view part) {
        key += std::to_string(part.size()) + ':';
        key += part;
    }

    bool parts(std::initializer_list<std::string_view> fields) {
        for (auto name : fields) {
            const auto* p = field(name);
            if (!p) return false;
            const auto& type = p->type_nodes.front().name;
            const auto& raw = p->raw_value;
            std::string part;
            size_t pos = 0;
            if (type == "NameProperty" || type == "EnumProperty" || (type == "ByteProperty" && p->type_nodes.size() > 1)) {
                if (!key_name(pkg, raw, names, part)) return false;
            } else if (type == "StrProperty") {
                if (!read_string(raw, pos, part) || pos != raw.size() || !fold_key(part, false)) return false;
                if (name == "LibraryNodePath") {
                    const auto colon = part.find(':');
                    if (colon == part.npos || !colon || colon + 1 == part.size()) return false;
                    part.erase(0, colon + 1);
                }
            } else if (type == "StructProperty" && p->type_nodes.size() == 3 && p->type_nodes[2].name == "/Script/CoreUObject" &&
                       p->type_nodes[1].name == "SoftObjectPath") {
                u32 slot;
                if (!take(raw, pos, slot) || pos != raw.size() || slot >= pkg.soft_object_paths.size()) return false;
                part = pkg.soft_object_paths[slot];
                if (!fold_key(part)) return false;
            } else {
                if (type == "StructProperty") {
                    if (p->type_nodes.size() != 3 || p->type_nodes[1].name != "Guid" || p->type_nodes[2].name != "/Script/CoreUObject" || raw.size() != 16) return false;
                } else if (type == "ArrayProperty" && name == "DataHash") {
                    i32 length;
                    if (p->type_nodes.size() != 2 || p->type_nodes[1].name != "ByteProperty" || !take(raw, pos, length) ||
                        (length != 0 && length != 20) || size_t(length) != raw.size() - pos) return false;
                } else if (raw.size() != 4 || (type != "IntProperty" && type != "UInt32Property" && type != "ObjectProperty")) return false;
                part.assign(reinterpret_cast<const char*>(raw.data()), raw.size());
            }
            append(part);
        }
        return true;
    }

    bool identity(std::string_view type) {
        if (type == "RigElementKey" || type == "OptimusValueIdentifier") return parts({"Type", "Name"});
        if (type == "NiagaraScriptDataKey") return parts({"EmitterHandleId", "ScriptUsage", "ScriptUsageId"});
        if (type == "AnimationCurveIdentifier") return parts({"CurveName", "CurveType", "Channel", "Axis"});
        if (type == "RigVMGraphFunctionIdentifier") return parts({"HostObject", "LibraryNodePath"});
        if (type == "AvaSceneItem") return parts({"Id", "IdType"});
        if (type == "AvaTagId") return parts({"Id"});
        if (type == "AvaTranslucentPriorityModifierComponentState") return parts({"PrimitiveComponent"});
        if (type == "GameplayTag") return parts({"TagName"});
        if (type == "TG_Id") return parts({"_IndexRaw"});
        if (type == "NiagaraCompileHash") return parts({"DataHash"});
        KeyRecord nested{pkg, names, key};
        if (type == "StateTreeEditorColor") {
            const auto* ref = field("ColorRef");
            return ref && ref->type_nodes.size() == 3 && ref->type_nodes[1].name == "StateTreeEditorColorRef" &&
                   nested.load(ref->raw_value) && nested.parts({"ID"});
        }
        if (type == "MetasoundFrontendVersion") {
            const auto* number = field("Number");
            if (!parts({"Name"}) || (number && (number->type_nodes.size() != 3 || number->type_nodes[1].name != "MetasoundFrontendVersionNumber" ||
                !nested.load(number->raw_value)))) return false;
            for (std::string_view name : {"Major", "Minor"}) {
                i32 value = name == "Major" ? 1 : 0;
                if (const auto* p = nested.field(name)) {
                    if (p->type_nodes.front().name != "IntProperty" || p->raw_value.size() != 4) return false;
                    std::memcpy(&value, p->raw_value.data(), 4);
                }
                append(std::to_string(value));
            }
            return true;
        }
        return false;
    }
};

bool unique_key(std::set<std::string>& keys, Types type, const PackageData& pkg, Bytes bytes,
                const std::vector<std::string>* names = nullptr) {
    std::string key;
    size_t pos = 0;
    const auto& k = type.front().name;
    if (k == "NameProperty" || k == "EnumProperty" || (k == "ByteProperty" && type.size() > 1)) {
        if (!key_name(pkg, bytes, names, key)) return false;
    } else if (k == "StrProperty") {
        if (!read_string(bytes, pos, key) || pos != bytes.size() || !fold_key(key, false)) return false;
    } else if (k == "SoftObjectProperty" || k == "SoftClassProperty") {
        u32 index;
        if (!take(bytes, pos, index) || pos != bytes.size() || index >= pkg.soft_object_paths.size()) return false;
        key = pkg.soft_object_paths[index];
        if (!fold_key(key)) return false;
    } else if (k == "StructProperty" && type.size() > 1 && type[1].name == "LinearColor") {
        if (bytes.size() != 16) return false;
        key.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        for (size_t i = 0; i < 16; i += 4) {
            float value;
            std::memcpy(&value, bytes.data() + i, 4);
            if (value == 0) std::fill_n(key.begin() + i, 4, '\0');
        }
    } else if (k == "StructProperty" && type.size() > 1 && field_detail::is_pcg_selector(type[1].name)) {
        if (!selector_key(pkg, bytes, names, key)) return false;
    } else if (compound_key_type(type) && (type[1].name == "NiagaraVariableBase" || type[1].name == "NiagaraVariable")) {
        NiagaraDefinition def;
        std::string error;
        const auto version = pkg.summary.find_custom_version("Niagara");
        if (version >= 0 && version < 53 && type[1].name == "NiagaraVariable") {
            NiagaraAlias variable;
            size_t pos = 0;
            if (!variable.read(pkg, bytes, pos, names, error) || pos != bytes.size()) return false;
            key = std::move(variable.name);
            def = variable.type;
        } else if (version < 64 || bytes.size() < 8 || !key_name(pkg, bytes.first(8), names, key) ||
                   !def.load(pkg, bytes.subspan(8), error, type[1].name == "NiagaraVariable")) return false;
        key += ':' + std::to_string(def.object) + ':' + std::to_string(def.flags & 1);
    } else if (compound_key_type(type)) {
        KeyRecord record{pkg, names, key};
        if (!record.load(bytes) || !record.identity(type[1].name)) return false;
    } else key.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    return keys.insert(std::move(key)).second;
}

bool null_reference_container(const PackageData& pkg, const TaggedProperty& p, field_detail::EditContext ctx) {
    const auto& t = p.type_nodes;
    if (!ctx.allow_keys || !ctx.owner || !pkg.reflection || p.array_index || (p.flags & ~2u) || t.size() < 2 ||
        t.back().name != "ObjectProperty" || t.back().inner_count || t[1].inner_count || pkg.summary.licensee_version) return false;
    const bool map = t[0].name == "MapProperty";
    if ((!map && t[0].name != "ArrayProperty") || t.size() != (map ? 3 : 2) || t[0].inner_count != (map ? 2 : 1)) return false;
    const auto owner = field_detail::reflected_class_path(pkg, ctx.owner->class_index);
    const auto* decl = ctx.declaration;
    if (map && !decl && p.is_legacy_tag && p.name == "InitializedVMSnapshots" && pkg.summary.ue5_version == 1006 &&
        t[1].name == "UInt32Property" && pkg.reflection->is_a(owner, "/Script/ControlRig.ControlRig")) return true;
    if (!decl || decl->kind != t[0].name || decl->name != p.name || decl->array_dim != 1) return false;
    const auto& ref = map ? decl->value : decl->element;
    if (!ref || ref->kind != "ObjectProperty" || ref->target.empty() || (map && (!decl->key || decl->key->kind != t[1].name))) return false;
    if (map) {
        if (owner == "/Script/InterchangeCore.InterchangeBaseNodeContainer" && p.name == "Nodes")
            return t[1].name == "StrProperty" && ref->target == "/Script/InterchangeCore.InterchangeBaseNode";
        return owner.ends_with("_C") && !owner.starts_with("/Script/") && (t[1].name == "NameProperty" || t[1].name == "ObjectProperty");
    }
    if (p.name == "InstanceComponents" || p.name == "BlueprintCreatedComponents")
        return ref->target == "/Script/Engine.ActorComponent" && pkg.reflection->is_a(owner, "/Script/Engine.Actor");
    if (p.name == "AssetUserData") return ref->target == "/Script/Engine.AssetUserData";
    if (p.name == "BookmarkArray") return owner == "/Script/Engine.WorldSettings" && ref->target == "/Script/Engine.BookmarkBase";
    if (p.name == "GrassTypes") return owner == "/Script/Landscape.LandscapeComponent" && ref->target == "/Script/Landscape.LandscapeGrassType";
    if (p.name == "GeneratedResources") return ref->target == "/Script/PCG.PCGManagedResource";
    if (p.name == "TimeSources") return ref->target == "/Script/PropertyAnimatorCore.PropertyAnimatorCoreTimeSourceBase";
    return owner.ends_with("_C") && !owner.starts_with("/Script/") &&
           (ref->target == "/Script/Engine.SplineMeshComponent" || ref->target == "/Script/EnhancedInput.InputModifier");
}

bool rebuild_container(const PackageData& pkg, const TaggedProperty& p, const Model& model, Value list,
                       std::vector<u8>& result, std::string& error, const field_detail::EditContext* nulls = nullptr) {
    const Types t = p.type_nodes;
    if (p.opaque_value || p.has_opaque_children || p.is_layout_selector() || !p.reflected_type.empty() ||
        (p.is_legacy_tag && !nulls) || (p.flags & ~0x0b) || p.array_index < 0 || t.empty()) return false;
    const bool map = t.front().name == "MapProperty", keyed = map || t.front().name == "SetProperty";
    const bool optional = t.front().name == "OptionalProperty";
    if ((optional && pkg.summary.ue5_version < 1012) || (!keyed && !optional && t.front().name != "ArrayProperty") ||
        t.size() != (map ? 3 : 2) ||
        t.front().inner_count != (map ? 2 : 1) || (!nulls && (!editable_scalar(t[1], keyed) ||
        (map && !editable_scalar(t[2], false))))) return false;
    if (list->kind != ValueKind::Container || !list->payload || list->payload >= model.containers.size()) return false;
    const auto count = model.containers[list->payload].entries_cnt;
    Codec writer(pkg, {}, &model);
    if (nulls) writer.context = *nulls;
    if (count > (optional ? 1u : max_count) || !writer.begin(list, count, !optional)) return false;
    Codec source(pkg, p.raw_value, nullptr);
    i32 removed, original;
    if ((keyed && (!source.read(removed) || removed != 0)) || !source.read(original) || original < 0 || original > max_count ||
        (optional && original > 1) || (nulls && (nulls->restoring ? original || !count : !original || count)))
        return false;

    std::set<std::string> keys;
    std::map<std::string, Bytes> names;
    std::vector<Bytes> slots;
    for (i32 i = 0; i < original; ++i) {
        for (size_t j = 1; j < t.size(); ++j) {
            const auto start = source.pos;
            source.text.clear();
            const auto type = t.subspan(j, 1);
            if (!source.field(type, nullptr, 1)) return false;
            const auto raw = source.bytes.subspan(start, source.pos - start);
            if (nulls && j + 1 == t.size() && (raw.size() != 4 || std::ranges::any_of(raw, [](u8 b) { return b != 0; }))) return false;
            if (keyed && j == 1 && !unique_key(keys, type, pkg, raw)) return false;
            if (t[j].name == "NameProperty") {
                const auto [it, added] = names.emplace(source.text, raw);
                if (!added && !std::ranges::equal(it->second, raw)) return false;
            }
            slots.push_back(raw);
        }
    }
    if (source.pos != source.bytes.size()) return false;

    keys.clear();
    writer.encoded.resize(keyed ? 8 : 4);
    writer.replace(static_cast<i32>(count));
    constexpr std::array<u8, 8> empty{};
    for (size_t i = 0; i < count; ++i) {
        Value item;
        if (!writer.child(list, i, optional ? "Value" : "", item) || (map && !writer.begin(item, 2))) return false;
        for (size_t j = 1; j < t.size(); ++j) {
            Value value = item;
            if (map && !writer.child(item, j - 1, j == 1 ? "key" : "val", value)) return false;
            const auto start = writer.encoded.size();
            const auto type = t.subspan(j, 1);
            const auto slot = i * (t.size() - 1) + j - 1;
            writer.bytes = slot < slots.size() ? slots[slot] : Bytes(empty);
            writer.pos = 0;
            if (t[j].name == "NameProperty") {
                std::string_view name;
                if (!writer.string_value(value, name) || name.empty() || name.find('\0') != name.npos) return false;
                const auto it = names.find(field_detail::quote(name));
                if (it != names.end()) writer.encoded.insert(writer.encoded.end(), it->second.begin(), it->second.end());
                else {
                    const auto [base, number] = field_detail::split_name(name);
                    std::vector<u8> encoded;
                    if (!encode_fname_bytes(pkg, base, encoded, error, number)) return false;
                    writer.encoded.insert(writer.encoded.end(), encoded.begin(), encoded.end());
                }
            } else if (!writer.field(type, value, 1)) return false;
            if (writer.encoded.size() > INT32_MAX) return false;
            if (nulls && j + 1 == t.size() && (writer.encoded.size() - start != 4 ||
                std::ranges::any_of(Bytes(writer.encoded).subspan(start), [](u8 b) { return b != 0; }))) return false;
            if (keyed && j == 1 && !unique_key(keys, type, pkg, Bytes(writer.encoded).subspan(start))) {
                error = "duplicate or unsupported map key or set member in " + p.name;
                return false;
            }
        }
    }
    result = std::move(writer.encoded);
    return true;
}

bool Codec::container(Types t, Value v, int depth) {
    const bool map = t[0].name == "MapProperty", set = t[0].name == "SetProperty";
    if (t[0].inner_count != (map ? 2 : 1)) return false;
    const auto* declaration = context.declaration && context.declaration->kind == t[0].name ? context.declaration : nullptr;
    const auto* inner = !declaration ? nullptr : map ? declaration->key.get() : declaration->element.get();
    auto element = [&](Types type, Value item, const BootstrapProperty* property) {
        const auto* previous = context.declaration;
        context.declaration = property;
        const bool ok = field(type, item, depth + 1);
        context.declaration = previous;
        return ok;
    };
    t = t.subspan(1);
    auto key = t.first(type_size(t));
    const auto val = t.subspan(key.size());
    const auto& k = key.front().name;
    const bool track = model && context.allow_keys && (map || set) && (editable_scalar(key.front(), true) ||
        k == "ByteProperty" || k == "EnumProperty" || k == "ObjectProperty" || k == "ClassProperty" ||
        k == "SoftObjectProperty" || k == "SoftClassProperty" ||
        (k == "StructProperty" && key.size() > 1 && (key[1].name == "Guid" || key[1].name == "LinearColor" ||
         compound_key_type(key) || field_detail::is_pcg_selector(key[1].name))));
    std::set<std::string> keys;
    bool unique = true, changed = false;
    i32 removed = 0, count;
    if ((map || set) && (!read(removed) || removed < (map ? -1 : 0) || removed > max_count)) return false;
    Value list = v;
    if (removed) {
        Value x;
        if (!begin(v, 2) || !child(v, 0, removed < 0 ? "Replace" : "Removed", x)) return false;
        if (removed < 0) {
            bool replace_all = true;
            if (!boolean(x, replace_all) || !replace_all) return false;
        } else {
            if (!begin(x, removed, true)) return false;
            for (i32 i = 0; i < removed; ++i) {
                Value item;
                const size_t start = pos, offset = encoded.size();
                if (!child(x, i, {}, item) || !element(key, item, inner)) return false;
                if (model && !std::equal(bytes.begin() + start, bytes.begin() + pos, encoded.begin() + offset, encoded.end())) {
                    if (!track) return false;
                    changed = true;
                }
                if (track && !unique_key(keys, key, pkg, Bytes(encoded).subspan(offset), context.new_names)) unique = false;
            }
            emit("]");
        }
        if (!child(v, 1, "Entries", list)) return false;
    }
    if (!read(count) || count < 0 || count > max_count || !begin(list, count, true)) return false;
    std::array<PropertyTypeNode, 2> legacy;
    i32 size = 0;
    const auto header = encoded.size();
    if (!map && !set && key.front().name == "StructProperty" && pkg.summary.ue5_version < 1012 && (count || bytes.size() > pos)) {
        size_t end = pos;
        legacy[0] = {"StructProperty", 1};
        const bool resolved = tag && !tag->reflected_type.empty() && key.size() == 3;
        if (!legacy_header(pkg, bytes, end, legacy[1].name, size, resolved ? std::string_view(tag->name) : std::string_view{}) ||
            (resolved && (key[1].name != legacy[1].name || key[2].name != "/Script/Engine"))) return false;
        if (visit && visit->legacy_element) visit->legacy_element(u32(list - model->values.data()), legacy[1].name);
        if (!resolved) key = legacy;
        copy(end);
    }
    const auto elements = encoded.size();
    for (i32 i = 0; i < count; ++i) {
        Value item;
        if (!child(list, i, {}, item)) return false;
        Value x = item;
        if (map && (!begin(item, 2) || !child(item, 0, "key", x))) return false;
        const size_t start = pos, offset = encoded.size();
        if (!element(key, x, inner)) return false;
        if (track && !unique_key(keys, key, pkg, Bytes(encoded).subspan(offset), context.new_names)) unique = false;
        if (model && (set || map) && !std::equal(bytes.begin() + start, bytes.begin() + pos, encoded.begin() + offset, encoded.end())) {
            if (!track) { error = "map keys and set membership are read-only"; return false; }
            changed = true;
        }
        if (map) {
            if (!child(item, 1, "val", x) || !element(val, x, declaration ? declaration->value.get() : nullptr)) return false;
            if (model && context.owner && k == "ObjectProperty" && val.size() == 3 && val[1].name == "InstancedStruct" &&
                val[2].name == "/Script/CoreUObject" && encoded.size() >= offset + 12 &&
                !std::equal(encoded.begin() + offset, encoded.begin() + offset + 4, bytes.begin() + start) &&
                declaration && declaration->name == "MetaData" && declaration->key &&
                declaration->key->target == "/Script/CoreUObject.Struct") {
                error = "metadata key and instance type must change together"; return false;
            }
            emit(" }");
        }
    }
    if (changed && !unique) { error = "duplicate, removed or unverified key"; return false; }
    if (model && size) {
        if (encoded.size() - elements > INT32_MAX) return false;
        size = static_cast<i32>(encoded.size() - elements);
        std::memcpy(encoded.data() + header + 16, &size, 4);
    }
    emit(removed ? "] }" : "]");
    return true;
}

bool Codec::field(Types t, Value v, int depth, Origin origin) {
    if (depth > max_depth || t.empty()) return false;
    const auto& k = t.front().name;
    if (t[0].inner_count && (k == "Int8Property" || k == "Int16Property" || k == "IntProperty" || k == "Int64Property" ||
        k == "UInt16Property" || k == "UInt32Property" || k == "UInt64Property" || k == "FloatProperty" ||
        k == "DoubleProperty" || k == "BoolProperty" || k == "StrProperty" || k == "TextProperty" || k == "NameProperty")) return false;
    if (k == "Int8Property") return number<std::int8_t>(v);
    if (k == "Int16Property") return number<std::int16_t>(v);
    if (k == "IntProperty") return number<i32>(v);
    if (k == "Int64Property") return number<i64>(v);
    if (k == "UInt16Property") return number<u16>(v);
    if (k == "UInt32Property") return number<u32>(v);
    if (k == "UInt64Property") return number<u64>(v);
    if (k == "FloatProperty") return number<float>(v);
    if (k == "DoubleProperty") return number<double>(v);
    if (k == "BoolProperty") {
        u8 b;
        if (!read(b) || b > 1) return false;
        bool flag = b != 0;
        if (!boolean(v, flag)) return false;
        if (model) replace(static_cast<u8>(flag));
        return true;
    }
    if (k == "ByteProperty" && !t[0].inner_count) return number<u8>(v);
    if (k == "NameProperty") return name(v);
    if (k == "EnumProperty" || k == "ByteProperty") return enumeration(t, v, depth);
    if (k == "StrProperty") return string(v);
    if (k == "Utf8StrProperty" || k == "AnsiStrProperty") return byte_string(v, k == "AnsiStrProperty");
    if (k == "FieldPathProperty") return field_path(v);
    if (k == "TextProperty") return history(v, depth);
    if (k == "SoftObjectProperty" || k == "SoftClassProperty") return soft(v, k);
    if (k == "LazyObjectProperty") return guid(v);
    if (k == "InterfaceProperty" || k == "ObjectProperty" || k == "ClassProperty" || k == "WeakObjectProperty") {
        if (visit && visit->reference && model) visit->reference(u32(v - model->values.data()), context.declaration);
        if (!object(v, depth > 0 && !context.owner)) return false;
        if (!depth || !model || !context.owner || std::equal(bytes.begin() + pos - 4, bytes.begin() + pos, encoded.end() - 4)) return true;
        i32 index;
        std::memcpy(&index, encoded.data() + encoded.size() - 4, 4);
        if (index && !context.restoring && field_detail::transient_reference(context.declaration)) {
            error = "transient reference cache"; return false;
        }
        if (context.restoring || field_detail::compatible_reference(pkg, context.declaration, k, index)) return true;
        error = "unverified nested object assignment";
        return false;
    }
    if (k == "StructProperty") return structure(t, v, depth, origin);
    if (k == "MapProperty" || k == "ArrayProperty" || k == "SetProperty") return container(t, v, depth);
    if (k == "OptionalProperty") {
        u32 present;
        Value x;
        if (pkg.summary.ue5_version < 1012 || t[0].inner_count != 1 || !read(present) || present > 1 || !begin(v, present)) return false;
        if (present && (!child(v, 0, "Value", x) || !field(t.subspan(1), x, depth + 1))) return false;
        emit(" }");
        return true;
    }
    if (k == "DelegateProperty") return delegate(v);
    if (k == "MulticastInlineDelegateProperty" || k == "MulticastSparseDelegateProperty" || k == "MulticastDelegateProperty") {
        i32 count;
        if (!read(count) || count < 0 || count > max_count || !begin(v, count, true)) return false;
        const auto start = pos, offset = encoded.size();
        bool permutation = false;
        for (i32 i = 0; i < count; ++i) {
            Value x;
            if (!child(v, i, {}, x) || !delegate(x, &permutation)) return false;
        }
        if (permutation) {
            std::map<std::array<u8, 12>, size_t> records;
            std::array<u8, 12> record;
            for (auto p = start; p < pos; p += record.size()) {
                std::memcpy(record.data(), bytes.data() + p, record.size());
                ++records[record];
            }
            for (auto p = offset; p < encoded.size(); p += record.size()) {
                std::memcpy(record.data(), encoded.data() + p, record.size());
                const auto it = records.find(record);
                if (it == records.end() || !it->second) { error = "multicast edit must preserve existing bindings"; return false; }
                --it->second;
            }
        }
        emit("]");
        return true;
    }
    return false;
}

}

bool field_detail::editable_layout(const TaggedProperty& p) {
    const auto& t = p.type_nodes;
    if (p.opaque_value || (p.flags & 0x20u) || t.empty()) return false;
    if (p.name == "SourceModels" && t.size() >= 2 && t[0].name == "ArrayProperty" && t[1].name == "StructProperty")
        return (p.is_legacy_tag && t.size() == 2) || (t.size() == 4 && t[3].name == "/Script/Engine" &&
               (t[2].name == "StaticMeshSourceModel" || t[2].name == "SkeletalMeshSourceModel"));
    if (p.name == "AreaClass" && p.is_object_reference()) return true;
    if (p.name == "CachedMeshBodySetupGuid") return p.raw_value.size() == 16 && !p.array_index &&
        (p.is_legacy_tag ? p.type_display == "StructProperty(Guid)" && !p.flags :
                           p.type_display == "StructProperty(Guid(/Script/CoreUObject))" && p.flags == 8);
    if (t[0].name != "StructProperty" || t.size() < 2) return false;
    return (t[1].name == "EdGraphPinType" && (t.size() == 3 || !p.reflected_type.empty())) ||
           (t[1].name == "TG_Argument" && t.size() == 3 && t[2].name == "/Script/TextureGraph");
}

bool field_detail::instanced_fields(const PackageData& pkg, Bytes bytes, const Model* model, u32 id,
                                    std::string& text, std::vector<u8>& encoded, int depth, ReferenceProjection* refs,
                                    const TagVisitor* visit, EditContext context, std::string_view owner) {
    if (depth < 0 || depth > max_depth || (model && (!id || id >= model->values.size()))) return false;
    Codec c(pkg, bytes, model, refs);
    c.visit = visit;
    c.context = context;
    if (!c.tagged(model ? &model->values[id] : nullptr, depth, owner) || c.pos != bytes.size() || c.opaque_children) return false;
    text = std::move(c.text);
    encoded = std::move(c.encoded);
    return true;
}

void field_detail::resolve_legacy_fields(const PackageData& pkg, const ExportEntry& e, TaggedPropertyBlock& block) {
    auto imported = [&](i32 index) -> const ImportEntry* {
        if (index >= 0 || size_t(-(index + 1)) >= pkg.imports.size()) return nullptr;
        return &pkg.imports[-(index + 1)];
    };
    const auto* cls = imported(e.class_index);
    const auto* module = cls ? imported(cls->outer_index) : nullptr;
    if (!module || !module->object_name.starts_with("/Script/") || cls->class_name != "Class") return;
    const auto path = module->object_name + "." + cls->object_name;
    for (auto& p : block.props) {
        const auto& t = p.type_nodes;
        const bool inputs = (p.name == "Inputs" || p.name == "FunctionInputs") && !p.flags && !p.array_index &&
            p.type_display == "ArrayProperty(StructProperty)" && pkg.reflection->is_a(path, "/Script/Engine.MaterialExpression");
        if (!p.is_legacy_tag || (!p.opaque_value && !(inputs && p.has_opaque_children)) || t.size() < 2 || p.array_index < 0) continue;
        const auto owner = t.size() == 2 && t[0].name == "StructProperty" ? native_module(t[1].name) : std::string_view{};
        if (!inputs && owner.empty() && !(t.size() == 3 && t[0].name == "MapProperty")) continue;
        const auto* prop = pkg.reflection->find_property(path, p.name);
        if (!prop || prop->name != p.name || prop->kind != t[0].name || u32(p.array_index) >= prop->array_dim) continue;
        if (inputs) {
            if (property_declaration(pkg, e, p.name, 0) != prop || !prop->element || prop->element->kind != "StructProperty") continue;
            const auto& element = prop->element->target;
            if (element != "/Script/Engine.ExpressionInput" && !material_input_record(element)) continue;
            p.reflected_type = {{"ArrayProperty", 1}, {"StructProperty", 1}, {element.substr(element.find('.') + 1), 1}, {"/Script/Engine", 0}};
        } else if (!owner.empty()) {
            const bool converted_channel = t[1].name == "MovieSceneFloatChannel" &&
                                           prop->target == "/Script/MovieScene.MovieSceneDoubleChannel";
            if (!converted_channel && prop->target != std::string(owner) + "." + t[1].name) continue;
            p.reflected_type = {{"StructProperty", 1}, {t[1].name, 1}, {std::string(owner), 0}};
        } else {
            auto add = [&](const BootstrapProperty* member, const PropertyTypeNode& wire) {
                if (!member || member->kind != wire.name) return false;
                if (wire.name == "StructProperty" && member->target == "/Script/CoreUObject.Guid") {
                    p.reflected_type.insert(p.reflected_type.end(), {{"StructProperty", 1}, {"Guid", 1}, {"/Script/CoreUObject", 0}});
                } else if (wire.name == "NameProperty" || wire.name == "ObjectProperty") {
                    p.reflected_type.push_back(wire);
                } else return false;
                return true;
            };
            p.reflected_type = {{"MapProperty", 2}};
            if (!add(prop->key.get(), t[1]) || !add(prop->value.get(), t[2])) { p.reflected_type.clear(); continue; }
        }
        std::string text;
        bool opaque = false;
        if (!project(pkg, p, 0, text, &opaque) || (inputs && opaque)) { p.reflected_type.clear(); continue; }
        p.vsl_value = std::move(text);
        p.opaque_value = false;
        p.has_opaque_children = opaque;
        p.is_in_place_patchable = false;
    }
}

bool field_detail::protected_struct(Types t) {
    if (t.size() < 2 || t[0].name != "StructProperty") return false;
    const auto& s = t[1].name;
    return !native_module(s).empty() || is_pcg_selector(s) || s == "NiagaraVariable" || s == "NiagaraVariableBase" ||
           s == "NiagaraTypeDefinition" || s == "TG_Argument" || s == "DateTime" || s == "Timespan" || s == "InstancedStruct";
}

bool TaggedProperty::can_remove() const {
    if (array_index < 0 || type_nodes.empty() || (flags & 0x20) || opaque_value || has_opaque_children ||
        !reflected_type.empty() || is_layout_selector()) return false;
    if (is_in_place_patchable) return true;
    return std::ranges::none_of(type_nodes, [](const auto& node) { return node.name == "StructProperty"; });
}

bool field_detail::project(const PackageData& pkg, const TaggedProperty& p, int depth, std::string& text,
                           bool* opaque_children) {
    std::vector<u8> ignored;
    std::string error;
    return process(pkg, p, nullptr, 0, depth, text, ignored, error, opaque_children);
}

bool field_detail::project_references(const PackageData& pkg, const TaggedProperty& p,
                                      const std::function<std::string(i32)>& reference, std::string& text) {
    if (!reference) return false;
    ReferenceProjection refs{reference};
    std::vector<u8> ignored;
    std::string error, result;
    if (!process(pkg, p, nullptr, 0, 0, result, ignored, error, nullptr, &refs) || refs.failed) return false;
    text = std::move(result);
    return true;
}

bool encode_field_value(const PackageData& pkg, const TaggedProperty& original,
                        const Model& edited, u32 value_id, std::vector<u8>& out, std::string& err_out) {
    return field_detail::encode_edit_value(pkg, original, edited, value_id, out, err_out, false);
}

static i32 hit_component(const PackageData& pkg, const Model& model, u32 id) {
    const auto* root = &model.values[id];
    if (root->kind != ValueKind::Container || !root->payload || root->payload >= model.containers.size()) return 0;
    const auto count = model.containers[root->payload].entries_cnt;
    constexpr std::array<u8, 4> empty{};
    Codec read(pkg, empty, &model);
    if (count > 64 || !read.begin(root, count)) return 0;
    for (u32 i = 0; i < count; ++i) {
        Value x;
        if (!read.child(root, i, "Component", x)) continue;
        if (!read.object(x)) return 0;
        i32 index;
        std::memcpy(&index, read.encoded.data(), 4);
        return index;
    }
    return 0;
}

bool field_detail::encode_edit_value(const PackageData& pkg, const TaggedProperty& original,
                                     const Model& edited, u32 value_id, std::vector<u8>& out,
                                     std::string& err_out, bool allow_container_changes, const TagVisitor* visit, EditContext context) {
    std::vector<u8> result;
    std::string text;
    err_out.clear();
    const bool valid = value_id && value_id < edited.values.size();
    const auto name_count = context.new_names ? context.new_names->size() : 0;
    const bool null_path = context.append_null_path && *context.append_null_path;
    bool ok = valid && process(pkg, original, &edited, value_id, 0, text, result, err_out, nullptr, nullptr, visit, context);
    if (!ok && context.new_names) context.new_names->resize(name_count);
    if (!ok && context.append_null_path) *context.append_null_path = null_path;
    const bool hit = original.type_nodes.size() >= 2 && original.type_nodes[0].name == "StructProperty" &&
                     original.type_nodes[1].name == "HitResult";
    if (!ok && valid && context.allow_keys && context.owner && !visit && hit) {
        const auto component = hit_component(pkg, edited, value_id);
        auto check = [&](const PackageData& source, const ExportEntry& owner) {
            auto expected = original;
            return bind_hit_template(source, owner, expected, component, context.restoring) &&
                   process(source, expected, &edited, value_id, 0, text, result, err_out) && result == expected.raw_value;
        };
        if (!context.restoring && component > 0 && pkg.summary.ue5_version == 1009 && context.new_names &&
            std::ranges::find(pkg.names, "ReferenceObject") == pkg.names.end()) {
            const auto owner = std::ranges::find_if(pkg.exports, [&](const auto& e) { return &e == context.owner; });
            if (owner == pkg.exports.end()) return false;
            auto expanded = pkg;
            auto& names = *context.new_names;
            if (std::ranges::find(names, "ReferenceObject") == names.end()) names.emplace_back("ReferenceObject");
            expanded.names.insert(expanded.names.end(), names.begin(), names.end());
            ok = check(expanded, expanded.exports[owner - pkg.exports.begin()]);
            if (!ok) names.resize(name_count);
        } else ok = check(pkg, *context.owner);
    }
    if (!ok && valid && context.allow_keys && context.owner && !visit &&
        (original.name == "Bindings" || original.name == "ExposedParameters" || (original.name == "EventChannel" && !context.restoring))) {
        auto expected = original;
        const bool replaced = original.name == "EventChannel" ? alternate_event(pkg, *context.owner, expected) :
            original.name == "Bindings" ? detail::edit_mvvm_conversion(pkg, *context.owner, expected, context.restoring) :
                                         resize_user_material(pkg, context, expected);
        if (replaced) {
            ok = process(pkg, expected, &edited, value_id, 0, text, result, err_out) && result == expected.raw_value;
        }
    }
    if (!ok && valid && context.allow_keys && !visit)
        ok = attach_curve_row(pkg, original, edited, value_id, context, result) ||
             reorder_instances(pkg, original, edited, value_id, result, context) ||
             reset_instance(pkg, original, edited, value_id, result, context) ||
             (null_reference_container(pkg, original, context) &&
              rebuild_container(pkg, original, edited, &edited.values[value_id], result, err_out, &context));
    if (!ok && valid && allow_container_changes && original.type_nodes.size() == 1 &&
        original.type_nodes[0].name == "NameProperty" && !original.type_nodes[0].inner_count &&
        !original.opaque_value && !original.is_layout_selector() && original.reflected_type.empty() &&
        original.raw_value.size() == 8 && !(original.flags & 0x20) && edited.values[value_id].kind == ValueKind::String) {
        const auto [base, number] = split_name(edited.str(static_cast<u32>(edited.values[value_id].payload)));
        ok = !base.empty() && encode_fname_bytes(pkg, base, result, err_out, number);
    }
    if (!ok && valid && allow_container_changes)
        ok = rebuild_container(pkg, original, edited, &edited.values[value_id], result, err_out);
    if (!ok) {
        if (err_out.empty()) err_out = "unsupported layout or invalid value for " + original.name + " (" + original.type_display + ")";
        return false;
    }
    err_out.clear();
    out.swap(result);
    return true;
}

bool decode_struct_array(const PackageData& pkg, const TaggedProperty& p,
                         std::vector<TaggedPropertyBlock>& elements) {
    elements.clear();
    if (p.type_nodes.size() < 2 || p.type_nodes[0].name != "ArrayProperty" || p.type_nodes[1].name != "StructProperty") return false;
    const Bytes bytes(p.raw_value);
    size_t pos = 0;
    i32 count, size;
    std::string name, error;
    if (!take(bytes, pos, count) || count < 0 || count > max_count) return false;
    if (p.is_legacy_tag && (count || pos < bytes.size()) && !legacy_header(pkg, bytes, pos, name, size)) return false;
    std::vector<TaggedPropertyBlock> result;
    for (i32 i = 0; i < count; ++i) {
        auto& item = result.emplace_back();
        if (!decode_struct_fields(pkg, bytes.subspan(pos), item, error)) return false;
        pos += item.bytes_consumed;
    }
    if (pos != bytes.size()) return false;
    elements.swap(result);
    return true;
}

}
