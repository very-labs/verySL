#include "vsl/ext/ue_asset/pcg_data_codec.hpp"
#include "vsl/ext/ue_asset/codec_runtime.hpp"
#include "vsl/ext/ue_asset/tagged_props.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset {
namespace {

using Input = std::span<const u8>;
using Output = std::vector<u8>;
using Context = const CodecVersionContext&;
constexpr auto pcg_version = "2763920D0F784B39986E4BB3A88D666D";
constexpr i32 multi_level_metadata = 24, latest_pcg = 27, generic_attributes = 266, merged_attributes = 267;
constexpr size_t item_limit = 65536;
constexpr size_t wire_limit = 16 * 1024 * 1024, text_limit = 32 * 1024 * 1024;
static_assert(std::endian::native == std::endian::little);

struct Budget {
    size_t rows = item_limit, column_values = 4 * 1024 * 1024;
};

std::string special_double(double value) {
    const u64 bits = std::bit_cast<u64>(value);
    const u64 fraction = bits & ((u64(1) << 52) - 1);
    std::string sign = bits >> 63 ? "-" : "+";
    return fraction ? sign + "NaN:" + std::to_string(fraction) : sign + "Infinity";
}

bool parse_special(std::string_view token, double& value) {
    if (token.empty() || (token[0] != '-' && token[0] != '+')) return false;
    const u64 sign = u64(token[0] == '-') << 63;
    token.remove_prefix(1);
    u64 fraction = 0;
    if (token != "Infinity") {
        if (!token.starts_with("NaN:")) return false;
        token.remove_prefix(4);
        const auto end = token.data() + token.size();
        const auto [last, error] = std::from_chars(token.data(), end, fraction);
        if (error != std::errc{} || last != end || !fraction || fraction >= (u64(1) << 52)) return false;
    }
    value = std::bit_cast<double>(sign | (u64(2047) << 52) | fraction);
    return true;
}

struct Column {
    std::string name, data;
    std::string_view remaining;
};

struct Columns {
    std::vector<Column> fields;
    size_t index = 0;
};

struct Archive {
    Input input;
    std::string* text = nullptr;
    const Model* model = nullptr;
    Output* output = nullptr;
    std::span<const u32> fields{};
    Columns* columns = nullptr;
    Budget* budget = nullptr;

    bool load(u32 id) {
        if (!id || id >= model->values.size()) return false;
        const auto& v = model->values[id];
        if (v.kind != ValueKind::Container || !v.payload || v.payload >= model->containers.size() ||
            model->containers[v.payload].kind != ContainerKind::Brace) return false;
        fields = model->container_entries(u32(v.payload));
        return true;
    }

    const ValueRec* next(std::string_view name) {
        if (fields.empty()) return nullptr;
        const auto& e = model->entries[fields.front()];
        if (!e.head || model->format_ref(e.head) != name || !e.tail || model->tails[e.tail].kind != TailKind::Bind) return nullptr;
        fields = fields.subspan(1);
        const auto id = model->tails[e.tail].a;
        return id && id < model->values.size() ? &model->values[id] : nullptr;
    }

    void key(std::string_view name) {
        if (text->back() != '{') *text += ',';
        *text += ' ';
        *text += name;
        *text += " = ";
    }

    template<class T> bool take(T& value) {
        if (input.size() < sizeof(T)) return false;
        std::memcpy(&value, input.data(), sizeof(T));
        input = input.subspan(sizeof(T));
        return true;
    }

    template<class T> void put(T value) {
        const auto pos = output->size();
        output->resize(pos + sizeof(T));
        std::memcpy(output->data() + pos, &value, sizeof(T));
    }

    bool expected(Input data) {
        if (output) output->insert(output->end(), data.begin(), data.end());
        else {
            if (input.size() < data.size() || !std::ranges::equal(input.first(data.size()), data)) return false;
            input = input.subspan(data.size());
        }
        return true;
    }

    template<class T> bool column_number(std::string_view name, T& value) {
        if (!budget->column_values) return false;
        --budget->column_values;
        auto& cols = columns->fields;
        if (columns->index == cols.size()) {
            auto& col = cols.emplace_back();
            col.name = name;
            if (output) {
                const auto* v = next(name);
                if (!v || v->kind != ValueKind::String) return false;
                col.remaining = model->str(u32(v->payload));
            }
        }
        auto& col = cols[columns->index++];
        if (col.name != name) return false;
        if (output) {
            auto& data = col.remaining;
            if (data.empty()) return false;
            const auto token = data.substr(0, data.find(' '));
            if (token.empty() || token.size() > 64 || token.size() + 1 == data.size()) return false;
            data.remove_prefix(token.size() + (token.size() < data.size()));
            const auto end = token.data() + token.size();
            const auto [last, error] = std::from_chars(token.data(), end, value);
            if constexpr (std::is_same_v<T, double>) {
                if ((error != std::errc{} || last != end || !std::isfinite(value)) && !parse_special(token, value)) return false;
            } else if (error != std::errc{} || last != end) return false;
            put(value);
        } else {
            if (!take(value)) return false;
            if (!col.data.empty()) col.data += ' ';
            if constexpr (std::is_same_v<T, double>) {
                if (!std::isfinite(value)) {
                    col.data += special_double(value);
                    return true;
                }
            }
            char buffer[64];
            const auto [last, error] = std::to_chars(buffer, buffer + sizeof(buffer), value);
            if (error != std::errc{}) return false;
            col.data.append(buffer, last);
        }
        return true;
    }

    template<class T> bool integer(std::string_view name, T& value) {
        if (columns) return column_number(name, value);
        if (output) {
            const auto* v = next(name);
            if (!v || v->kind != ValueKind::Int || !std::in_range<T>(i64(v->payload))) return false;
            value = T(v->payload);
            put(value);
        } else {
            if (!take(value) || i64(value) == INT64_MIN) return false;
            key(name);
            *text += std::to_string(value);
        }
        return true;
    }

    bool real(std::string_view name, bool special = false) {
        if (columns) {
            double value;
            return column_number(name, value) && (special || std::isfinite(value));
        }
        if (output) {
            const auto* v = next(name);
            if (v && v->kind == ValueKind::String) {
                const auto token = model->str(u32(v->payload));
                double d = -0.0;
                if (token != "-0.0" && (!special || !parse_special(token, d))) return false;
                put(d);
                return true;
            }
            if (!v || v->kind != ValueKind::Float || !std::isfinite(std::bit_cast<double>(v->payload))) return false;
            put(v->payload);
        } else {
            double d;
            if (!take(d)) return false;
            if (!std::isfinite(d)) {
                if (!special) return false;
                key(name);
                *text += '"' + special_double(d) + '"';
                return true;
            }
            if (d == 0 && std::signbit(d)) {
                key(name);
                *text += "\"-0.0\"";
                return true;
            }
            char buf[64];
            auto result = std::to_chars(buf, buf + sizeof(buf), d, std::chars_format::scientific);
            if (result.ec != std::errc{}) return false;
            key(name);
            text->append(buf, result.ptr);
        }
        return true;
    }

    bool string(std::string_view name, std::string& value) {
        if (output) {
            const auto* v = next(name);
            if (!v || v->kind != ValueKind::String) return false;
            value = model->str(u32(v->payload));
        } else {
            key(name);
            *text += '"';
        }
        for (unsigned char ch : value) {
            if (ch < 32 || ch > 126) return false;
            if (text) {
                if (ch == '"' || ch == '\\') *text += '\\';
                *text += char(ch);
            }
        }
        if (text) *text += '"';
        return true;
    }

    bool fstring(std::string_view name) {
        std::string value;
        if (text) {
            i32 length;
            if (!take(length) || length < 0 || size_t(length) > std::min(item_limit, input.size())) return false;
            if (length) {
                if (length == 1 || input[length - 1]) return false;
                value.assign(reinterpret_cast<const char*>(input.data()), length - 1);
                input = input.subspan(length);
            }
        }
        if (!string(name, value) || value.size() >= item_limit) return false;
        if (output) {
            put(value.empty() ? i32(0) : i32(value.size() + 1));
            output->insert(output->end(), value.begin(), value.end());
            if (!value.empty()) output->push_back(0);
        }
        return true;
    }

    template<class Fn> bool array(std::string_view name, Fn item, i32 fixed = -1) {
        if (output) {
            const auto* v = next(name);
            if (!v || v->kind != ValueKind::Container || !v->payload || v->payload >= model->containers.size() ||
                model->containers[v->payload].kind != ContainerKind::Bracket) return false;
            const auto items = model->container_entries(u32(v->payload));
            if (items.size() > budget->rows || (fixed >= 0 && i32(items.size()) != fixed)) return false;
            budget->rows -= items.size();
            if (fixed < 0) put(i32(items.size()));
            for (auto id : items) {
                Archive row = *this;
                if (model->entries[id].head || !row.load(model->value_of_entry(id)) || !item(row) || !row.fields.empty() ||
                    output->size() > wire_limit) return false;
            }
        } else {
            i32 count = fixed;
            if ((fixed < 0 && !take(count)) || count < 0 || size_t(count) > std::min(input.size(), budget->rows)) return false;
            budget->rows -= size_t(count);
            key(name);
            *text += '[';
            for (i32 i = 0; i < count; ++i) {
                *text += i ? ", {" : "{";
                if (!item(*this) || text->size() > text_limit) return false;
                *text += " }";
            }
            *text += ']';
        }
        return true;
    }

    template<class Fn> bool table(std::string_view name, Fn item) {
        constexpr i32 inline_limit = 128;
        const auto column_name = std::string(name) + "Columns";
        if (text) {
            i32 count;
            if (input.size() < sizeof(count)) return false;
            std::memcpy(&count, input.data(), sizeof(count));
            if (count <= inline_limit) return array(name, item);
        } else if (fields.empty() || model->format_ref(model->entries[fields.front()].head) != column_name) {
            return array(name, item);
        }
        return array(column_name, [&](Archive& row) {
            i32 count;
            if (!row.integer("RowCount", count) || count <= inline_limit || size_t(count) > item_limit) return false;
            Columns cols;
            row.columns = &cols;
            for (i32 i = 0; i < count; ++i) {
                cols.index = 0;
                if (!item(row) || cols.index != cols.fields.size()) return false;
            }
            row.columns = nullptr;
            for (auto& col : cols.fields) {
                if (!col.remaining.empty() || (text && !row.string(col.name, col.data))) return false;
            }
            return true;
        }, 1);
    }
};

bool transform(Archive& ar, const PackageData* tagged = nullptr) {
    std::string error;
    Output encoded;
    auto tag = [&](const char* name, const char* type, size_t width) {
        if (!tagged) return true;
        PropertyWriteSpec spec;
        spec.name = name;
        spec.type_nodes = {{"StructProperty", 1}, {type, 1}, {"/Script/CoreUObject"}};
        spec.flags = 8;
        spec.payload.resize(width);
        return encode_tagged_property(*tagged, spec, encoded, error) && encoded.size() >= width &&
               ar.expected(Input(encoded).first(encoded.size() - width));
    };
    if (!tag("Rotation", "Quat", 32) || !ar.real("RotationX") || !ar.real("RotationY") ||
        !ar.real("RotationZ") || !ar.real("RotationW") || !tag("Translation", "Vector", 24) ||
        !ar.real("TranslationX") || !ar.real("TranslationY") || !ar.real("TranslationZ") ||
        !tag("Scale3D", "Vector", 24) || !ar.real("ScaleX") || !ar.real("ScaleY") || !ar.real("ScaleZ")) return false;
    return !tagged || (encode_fname_bytes(*tagged, "None", encoded, error) && ar.expected(encoded));
}

bool polygon(Archive& ar, Context) {
    size_t vertices = 0, keys = 0;
    auto ring = [&](Archive& row, std::string_view name) {
        const auto start = vertices;
        return row.array(name, [&](Archive& vertex) {
            return ++vertices <= item_limit && vertex.real("X") && vertex.real("Y");
        }) && vertices - start >= 3;
    };
    return ring(ar, "OuterVertices") && ar.array("Holes", [&](Archive& hole) { return ring(hole, "Vertices"); }) &&
           transform(ar) && ar.array("VertexEntryKeys", [&](Archive& row) {
               i64 key;
               return ++keys <= vertices && row.integer("EntryKey", key) && key >= -1;
           }) && (!keys || keys == vertices);
}

using Name = std::pair<i32, i32>;

bool read_name(Archive& ar, const PackageData& pkg, Name& name) {
    return ar.integer("NameIndex", name.first) && name.first >= 0 && size_t(name.first) < pkg.names.size() &&
           ar.integer("NameNumber", name.second) && name.second >= 0;
}

Output name_bytes(Name name) {
    Output bytes(8);
    std::memcpy(bytes.data(), &name.first, 4);
    std::memcpy(bytes.data() + 4, &name.second, 4);
    return bytes;
}

bool descriptor(Archive& ar, const PackageData& pkg, Name name, const std::string& type, bool full) {
    std::vector<PropertyWriteSpec> props;
    auto add = [&](const char* key, std::vector<PropertyTypeNode> nodes, Output payload) {
        auto& spec = props.emplace_back();
        spec.name = key;
        spec.type_nodes = std::move(nodes);
        spec.payload = std::move(payload);
    };
    std::string error;
    auto add_type = [&](const char* key, const std::string& value) {
        Output payload;
        if (!encode_fname_bytes(pkg, "EPCGMetadataTypes::" + value, payload, error)) return false;
        add(key, {{"EnumProperty", 2}, {"EPCGMetadataTypes", 1}, {"/Script/PCG"}, {"ByteProperty"}}, std::move(payload));
        return true;
    };
    if (full || pkg.names[name.first] != "None" || name.second) add("Name", {{"NameProperty"}}, name_bytes(name));
    if (!add_type("ValueType", type)) return false;
    if (full) {
        add("ContainerTypes", {{"ArrayProperty", 1}, {"EnumProperty", 2}, {"EPCGMetadataAttributeContainerTypes", 1},
                               {"/Script/PCG"}, {"IntProperty"}}, Output(4));
        add("ValueTypeObject", {{"ObjectProperty"}}, Output(4));
        if (!add_type("KeyType", "Unknown")) return false;
        add("KeyTypeObject", {{"ObjectProperty"}}, Output(4));
    }
    Output encoded;
    return encode_struct_property_payload(pkg, props, encoded, error) && ar.expected(encoded);
}

bool attribute_type(Archive& ar, const PackageData& pkg, Name name, std::string& type, bool merged) {
    constexpr std::array<std::string_view, 15> types{"Float", "Double", "Integer32", "Integer64", "Vector2", "Vector",
        "Vector4", "Quaternion", "Transform", "String", "Boolean", "Rotator", "Name", "SoftObjectPath", "SoftClassPath"};
    if (ar.text) {
        if (merged) {
            TaggedPropertyBlock block;
            std::string error;
            constexpr size_t max_delta_desc = 33 + 69 + 8;
            if (!decode_struct_fields(pkg, ar.input.first(std::min(ar.input.size(), max_delta_desc)), block, error) ||
                block.props.empty() || block.props.size() > 2) return false;
            const auto& value = block.props.back().vsl_value;
            for (auto t : types) if (value == "\"EPCGMetadataTypes::" + std::string(t) + "\"") type = t;
        } else {
            i32 id;
            if (!ar.take(id) || id < 0 || size_t(id) >= types.size()) return false;
            type = types[id];
        }
    }
    if (!ar.string("ValueType", type)) return false;
    const auto it = std::ranges::find(types, type);
    if (it == types.end()) return false;
    if (merged) return descriptor(ar, pkg, name, type, false);
    if (ar.output) ar.put(i32(it - types.begin()));
    return true;
}

bool attribute(Archive& ar, const PackageData& pkg, i32 version, std::set<Name>& names, std::set<i32>& ids) {
    Name name;
    std::string type;
    if (!read_name(ar, pkg, name) || !names.insert(name).second ||
        !attribute_type(ar, pkg, name, type, version >= merged_attributes)) return false;
    std::set<i64> entries;
    i32 max_key = -1;
    if (!ar.table("EntryToValueKeyMap", [&](Archive& row) {
        i64 entry;
        i32 key;
        if (!row.integer("EntryKey", entry) || entry < 0 || !entries.insert(entry).second ||
            !row.integer("ValueKey", key) || key < -1) return false;
        max_key = std::max(max_key, key);
        return true;
    })) return false;
    i32 parent, id;
    if (!ar.integer("ParentAttributeId", parent) || parent != -1 || !ar.expected(name_bytes(name)) ||
        !ar.integer("AttributeId", id) || id < 0 || !ids.insert(id).second) return false;
    auto value = [&](Archive& row) {
        i32 index;
        i64 number;
        Name item;
        if (type == "Double") return row.real("Value", true);
        if (type == "Integer32") return row.integer("Value", index);
        if (type == "Integer64") return row.integer("Value", number);
        if (type == "Boolean" && version >= generic_attributes) {
            u8 flag;
            return row.integer("Value", flag) && flag <= 1;
        }
        if (type == "String") return row.fstring("Value");
        if (type == "Name") return read_name(row, pkg, item);
        if (type == "SoftObjectPath" || type == "SoftClassPath")
            return row.integer("SoftPathIndex", index) && index >= 0 && size_t(index) < pkg.soft_object_paths.size();
        if (type == "Transform") return transform(row, version >= generic_attributes ? &pkg : nullptr);
        if (type == "Vector2" || type == "Vector" || type == "Vector4" || type == "Quaternion")
            return row.real("X") && row.real("Y") && (type == "Vector2" || row.real("Z")) &&
                   (type == "Vector2" || type == "Vector" || row.real("W"));
        return false;
    };
    i32 count = 0;
    auto values = [&] {
        auto entry = [&](Archive& row) { ++count; return value(row); };
        return type == "String" ? ar.array("Values", entry) : ar.table("Values", entry);
    };
    auto initial = [&] { return ar.array("DefaultValue", value, 1); };
    if (version >= generic_attributes) {
        if (!descriptor(ar, pkg, name, type, true) || !initial() || !values()) return false;
    } else if (!values() || !initial()) return false;
    return max_key < count;
}

bool metadata(Archive& ar, Context ctx) {
    const i32 version = ctx.custom_version("FortniteMainBranch");
    if (!ctx.package || version < 0 || version > 268) return false;
    using Domain = std::pair<u8, i32>;
    auto domain = [](Archive& row, Domain& id) {
        return row.integer("Flag", id.first) && row.integer("CustomFlag", id.second) &&
               ((id.first <= 2 && id.second == -1) || (id.first == 255 && id.second >= 0));
    };
    Domain default_id;
    std::vector<Domain> domains;
    if (!domain(ar, default_id) || !ar.array("DomainIDs", [&](Archive& row) {
        Domain id;
        if (!domain(row, id) || (!domains.empty() && domains.back() >= id)) return false;
        domains.push_back(id);
        return true;
    }) || std::ranges::find(domains, default_id) == domains.end()) return false;
    size_t i = 0;
    return ar.array("DomainData", [&](Archive& row) {
        auto id = domains[i++];
        i32 valid;
        if (!row.integer("IsValid", valid) || (valid != 0 && valid != 1)) return false;
        if (!valid || !id.first) return true;
        std::set<Name> names;
        std::set<i32> ids;
        return row.array("Attributes", [&](Archive& attr) { return attribute(attr, *ctx.package, version, names, ids); }) &&
               row.table("ParentKeys", [](Archive& entry) {
                   i64 parent;
                   return entry.integer("ParentKey", parent) && parent >= -1;
               });
    }, i32(domains.size()));
}

bool supported(Context ctx) {
    const i32 version = ctx.custom_version(pcg_version);
    return ctx.ue4_ver == 522 && ctx.ue5_ver >= 1017 && ctx.ue5_ver <= 1018 && !(ctx.flags & 0x80000200u) &&
           version >= multi_level_metadata && version <= latest_pcg;
}

CodecCustomHook hook(bool (*layout)(Archive&, Context)) {
    CodecCustomHook result;
    result.decode_vsl = [layout](Input bytes, size_t& pos, Context ctx, std::string& text) {
        if (!supported(ctx) || pos > bytes.size() || bytes.size() - pos > wire_limit) return false;
        text = "{";
        Budget budget;
        Archive ar{bytes.subspan(pos), &text};
        ar.budget = &budget;
        if (!layout(ar, ctx) || !ar.input.empty() || text.size() + 2 > text_limit) return false;
        text += " }";
        pos = bytes.size();
        return true;
    };
    result.encode_value = [layout](const Model& model, u32 id, Context ctx, Output& out) {
        Budget budget;
        Archive ar{{}, nullptr, &model, &out};
        ar.budget = &budget;
        return supported(ctx) && ar.load(id) && layout(ar, ctx) && ar.fields.empty() && out.size() <= wire_limit;
    };
    result.rewrite = [](const Model&, u32, Context, Input, Output&) { return false; };
    return result;
}

}

void register_pcg_data_codecs(CodecRegistry& registry) {
    registry.register_custom_hook("ue.pcg_metadata", hook(metadata));
    registry.register_custom_hook("ue.pcg_polygon_2d", hook(polygon));
}

}
