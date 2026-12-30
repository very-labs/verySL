#include "vsl/ext/ue_asset/domain_views.hpp"
#include "vsl/ext/ue_asset/data_block.hpp"
#include "vsl/ext/ue_asset/tagged_props.hpp"

#include <blake3.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset {
namespace {
using Block = TaggedPropertyBlock;
using Prop = TaggedProperty;
using Color = std::array<float, 4>;
using Bytes = std::span<const u8>;
struct Invalid { std::string message; };

bool editable_version(const PackageSummary& summary) {
    constexpr u32 cooked = 0x200u, unversioned = 0x2000u, filtered = 0x80000000u;
    return summary.ue5_version >= 1000 && summary.ue5_version <= 1018 && !summary.licensee_version &&
           !(summary.package_flags & (cooked | unversioned | filtered));
}

void require(bool valid, std::string_view reason) {
    if (!valid) throw Invalid{std::string(reason)};
}

i32 integer(Bytes bytes, size_t pos = 0) {
    require(pos <= bytes.size() && bytes.size() - pos >= 4, "truncated domain value");
    u32 bits = 0;
    for (unsigned i = 0; i < 4; ++i) bits |= u32(bytes[pos + i]) << (8 * i);
    return std::bit_cast<i32>(bits);
}

std::string digest(Bytes data) {
    blake3_hasher hash;
    blake3_hasher_init(&hash);
    blake3_hasher_update(&hash, data.data(), data.size());
    std::array<u8, BLAKE3_OUT_LEN> bytes{};
    blake3_hasher_finalize(&hash, bytes.data(), bytes.size());
    return bytes_to_hex(bytes);
}

std::string_view type(const Prop& p, size_t index = 0) {
    return index < p.type_nodes.size() ? std::string_view(p.type_nodes[index].name) : std::string_view{};
}

const Prop* lookup(const Block& b, std::string_view key) {
    const Prop* found = nullptr;
    for (const auto& p : b.props) {
        if (p.name != key) continue;
        if (found || p.array_index || (p.flags & 0x20)) throw Invalid{"ambiguous or skipped field: " + p.name};
        found = &p;
    }
    return found;
}

const Prop& field(const Block& b, std::string_view key) {
    if (auto p = lookup(b, key)) return *p;
    throw Invalid{"missing domain field: " + std::string(key)};
}

i32 ref(const Prop& p) {
    require(type(p) == "ObjectProperty" && p.raw_value.size() == 4, "invalid object reference");
    return integer(p.raw_value);
}

i32 optional_ref(const Block& b, std::string_view key) {
    auto p = lookup(b, key);
    return p ? ref(*p) : 0;
}

std::vector<i32> references(const Block& b, std::string_view key) {
    const Prop* p = lookup(b, key);
    if (!p) return {};
    require(type(*p) == "ArrayProperty" && type(*p, 1) == "ObjectProperty", "expected array of object references");
    const Bytes data = p->raw_value;
    const i32 count = integer(data);
    require(count >= 0 && data.size() % 4 == 0 && data.size() / 4 - 1 == size_t(count), "invalid reference array");
    std::vector<i32> result;
    for (size_t i = 4; i < data.size(); i += 4) result.push_back(integer(data, i));
    return result;
}

struct Location {
    size_t offset;
    bool legacy;
};

struct Reader {
    const PackageData& pkg;
    DomainView view;
    std::vector<Location> locations;

    const ExportEntry& object(i32 id) const {
        require(id > 0 && size_t(id) <= pkg.exports.size(), "missing or external domain object");
        return pkg.exports[id - 1];
    }

    const ImportEntry& imported(i32 id) const {
        require(id < 0 && size_t(-(id + 1)) < pkg.imports.size(), "invalid import index");
        return pkg.imports[-(id + 1)];
    }

    std::string path(i32 id) const {
        const auto index = object(id).class_index;
        if (index >= 0) return {};
        const auto& cls = imported(index);
        if (cls.outer_index >= 0 || cls.class_name != "Class" || cls.class_package != "/Script/CoreUObject") return {};
        const auto& outer = imported(cls.outer_index);
        if (outer.outer_index != 0 || outer.class_name != "Package" || outer.class_package != "/Script/CoreUObject") return {};
        return outer.object_name + "." + cls.object_name;
    }

    Block properties(i32 id) const {
        Block block;
        Bytes tail;
        std::string error;
        const auto& e = object(id);
        if (!read_export_properties(pkg, e, e.raw_tail, block, tail, error))
            throw Invalid{"export " + std::to_string(id) + ": " + error};
        return block;
    }

    Block nested(const Prop& p, std::string_view name) const {
        require(type(p) == "StructProperty" && type(p, 1) == name, "unexpected domain struct");
        // Nested tagged structs omit the UObject serialization control byte.
        std::vector<u8> data(pkg.summary.ue5_version >= 1011 ? 1 : 0, 0);
        data.insert(data.end(), p.raw_value.begin(), p.raw_value.end());
        Block block;
        std::string error;
        require(decode_tagged_properties(pkg, data, block, error) && block.bytes_consumed == data.size(),
                "unsupported nested domain struct");
        return block;
    }

    std::string fname(Bytes bytes) const {
        require(bytes.size() == 8, "invalid parameter name width");
        const auto index = integer(bytes), number = integer(bytes, 4);
        require(index >= 0 && size_t(index) < pkg.names.size() && number >= 0, "invalid domain FName");
        return pkg.names[index] + (number ? "_" + std::to_string(number - 1) : "");
    }

    void expose(i32 owner, const Prop& p, std::string_view expected, const Prop* array = nullptr,
                i32 element = -1, size_t base = 0) {
        require(type(p) == expected && p.is_in_place_patchable, "unexpected editable domain field type");
        DomainValue value;
        if (expected == "BoolProperty") {
            require(p.size == 0, "nonstandard boolean payload");
            value = p.bool_val;
        } else if (expected == "StructProperty") {
            require(type(p, 1) == "LinearColor" && p.raw_value.size() == 16, "invalid vector parameter");
            Color c{};
            for (size_t i = 0; i < c.size(); ++i) c[i] = std::bit_cast<float>(integer(p.raw_value, i * 4));
            value = c;
        } else {
            require(p.raw_value.size() == 4, "invalid scalar width");
            auto word = integer(p.raw_value);
            if (expected == "FloatProperty") value = std::bit_cast<float>(word);
            else value = word;
        }
        DomainField target{owner, array ? array->name : p.name, element, value};
        if (!editable_version(pkg.summary)) {
            view.read_only.push_back(std::move(target));
            return;
        }
        view.editable.push_back(std::move(target));
        locations.push_back({size_t(object(owner).script_start_offset) + base + p.value_offset, p.is_legacy_tag});
    }

    void widget_fields(i32 id, const Block& b, bool slot) {
        const auto cls = path(id);
        if (!cls.starts_with("/Script/UMG.")) return;
        if (!slot) {
            if (auto p = lookup(b, "bIsEnabled")) expose(id, *p, "BoolProperty");
            if (auto p = lookup(b, "RenderOpacity")) expose(id, *p, "FloatProperty");
        } else if (cls == "/Script/UMG.CanvasPanelSlot") {
            if (auto p = lookup(b, "bAutoSize")) expose(id, *p, "BoolProperty");
            if (auto p = lookup(b, "ZOrder")) expose(id, *p, "IntProperty");
        }
    }

    void widget_tree(const Block& asset) {
        view.kind = DomainView::Kind::WidgetBlueprint;
        const auto tree = view.widget_tree = ref(field(asset, "WidgetTree"));
        require(object(tree).outer_index == view.asset && path(tree) == "/Script/UMG.WidgetTree", "invalid design WidgetTree");
        view.root_widget = optional_ref(properties(tree), "RootWidget");
        if (!view.root_widget) return;
        view.widgets.push_back({view.root_widget, 0, 0, {}});
        std::unordered_set<i32> seen{view.root_widget};
        for (size_t i = 0; i < view.widgets.size(); ++i) {
            const auto id = view.widgets[i].widget;
            require(object(id).outer_index == tree, "widget belongs to another tree");
            auto b = properties(id);
            require(optional_ref(b, "Slot") == view.widgets[i].slot, "widget Slot backlink mismatch");
            widget_fields(id, b, false);
            auto slots = references(b, "Slots");
            for (auto slot : slots) {
                require(seen.insert(slot).second && object(slot).outer_index == id, "duplicate or misplaced panel slot");
                auto s = properties(slot);
                require(ref(field(s, "Parent")) == id, "slot Parent backlink mismatch");
                auto child = ref(field(s, "Content"));
                require(child > 0 && seen.insert(child).second, "missing, cyclic or shared widget");
                widget_fields(slot, s, true);
                view.widgets.push_back({child, id, slot, {}});
            }
            view.widgets[i].slots = std::move(slots);
        }
    }

    void links(i32 owner, const Block& b, const std::unordered_set<i32>& nodes, i32 function_input = -1) {
        for (const auto& p : b.props) {
            if (function_input < 0 && p.name == "FunctionInputs") {
                std::vector<Block> inputs;
                require(decode_struct_array(pkg, p, inputs), "unsupported function input array");
                i32 index = 0;
                for (const auto& input : inputs) links(owner, input, nodes, index++);
                continue;
            }
            if (type(p) != "StructProperty") continue;
            auto t = type(p, 1);
            const auto size = p.raw_value.size();
            if (t == "SubstrateMaterialInput" && size != 44) {
                const auto input = nested(p, t);
                const auto source = optional_ref(input, "Expression");
                if (!source) continue;
                MaterialLink link{source, 0, owner, p.name, p.array_index, {}};
                if (auto output = lookup(input, "OutputIndex")) {
                    require(type(*output) == "IntProperty" && output->raw_value.size() == 4, "invalid tagged output index");
                    link.output = integer(output->raw_value);
                }
                require(nodes.contains(source) && link.output >= 0, "invalid tagged material link");
                view.links.push_back(std::move(link));
                continue;
            }
            if (t == "ExpressionInput" || t == "MaterialAttributesInput") require(size == 36, "invalid expression input");
            else if (t == "ColorMaterialInput") require(size == 44 || size == 56, "invalid color input");
            else if (t == "VectorMaterialInput") require(size == 52, "invalid vector input");
            else if (t == "Vector2MaterialInput") require(size == 48, "invalid vector2 input");
            else if (t == "ScalarMaterialInput" || t == "ShadingModelMaterialInput" || t == "SubstrateMaterialInput")
                require(size == 44, "invalid scalar input");
            else continue;
            const Bytes data = p.raw_value;
            const auto source = integer(data);
            if (!source) continue;
            require(nodes.contains(source) && integer(data, 4) >= 0, "invalid material input source or output");
            fname(data.subspan(8, 8));
            MaterialLink link{source, integer(data, 4), owner, p.name, p.array_index, {}};
            if (function_input >= 0) {
                link.input = "FunctionInputs." + p.name;
                link.array_index = function_input;
            }
            for (size_t i = 0; i < link.mask.size(); ++i) link.mask[i] = integer(data, 16 + i * 4);
            view.links.push_back(std::move(link));
        }
    }

    void parameter(MaterialParameter param, const Block& b, const Prop& name) {
        require(type(name) == "NameProperty", "invalid parameter name");
        param.name = fname(name.raw_value);
        if (auto guid = lookup(b, "ExpressionGUID")) {
            require(type(*guid, 1) == "Guid" && guid->raw_value.size() == 16, "invalid expression GUID");
            param.expression_guid = bytes_to_hex(guid->raw_value);
        }
        if (param.texture < 0) imported(param.texture);
        if (param.texture > 0) object(param.texture);
        view.parameters.push_back(std::move(param));
    }

    void material(const Block& asset) {
        view.kind = DomainView::Kind::Material;
        const auto editor = view.editor_data = optional_ref(asset, "EditorOnlyData");
        if (editor) require(object(editor).outer_index == view.asset && path(editor) == "/Script/Engine.MaterialEditorOnlyData",
                            "invalid material editor data");
        const auto data = editor ? properties(editor) : asset;
        if (auto collection = lookup(data, "ExpressionCollection"))
            view.expressions = references(nested(*collection, "MaterialExpressionCollection"), "Expressions");
        else {
            require(lookup(data, "Expressions") != nullptr, "missing material expression collection");
            view.expressions = references(data, "Expressions");
        }
        std::unordered_set<i32> nodes(view.expressions.begin(), view.expressions.end());
        require(nodes.size() == view.expressions.size(), "duplicate expression reference");
        links(editor ? editor : view.asset, data, nodes);
        for (auto id : view.expressions) {
            require(object(id).outer_index == view.asset, "expression belongs to another material");
            const auto cls = path(id);
            require(!cls.starts_with("/Script/Engine.") || cls.starts_with("/Script/Engine.MaterialExpression"),
                    "non-expression object in material collection");
            auto b = properties(id);
            if (auto mat = lookup(b, "Material")) require(ref(*mat) == view.asset, "expression Material backlink mismatch");
            links(id, b, nodes);
            if (auto name = lookup(b, "ParameterName")) {
                MaterialParameter param;
                param.owner = id;
                param.texture = optional_ref(b, "Texture");
                param.field = param.texture ? "Texture" : "DefaultValue";
                param.association = "GlobalParameter";
                parameter(std::move(param), b, *name);
                if (auto p = lookup(b, "DefaultValue")) {
                    if (cls == "/Script/Engine.MaterialExpressionScalarParameter") expose(id, *p, "FloatProperty");
                    if (cls == "/Script/Engine.MaterialExpressionVectorParameter") expose(id, *p, "StructProperty");
                }
            }
        }
    }

    void overrides(const Prop& array, std::string_view kind) {
        const auto& raw = array.raw_value;
        std::vector<Block> rows;
        require(decode_struct_array(pkg, array, rows), "invalid material parameter array");
        if (rows.empty()) return;
        const auto row_type = std::string(kind) + "ParameterValue";
        if (array.is_legacy_tag) {
            require(raw.size() >= 36 && fname(Bytes(raw).subspan(28, 8)) == row_type, "unexpected legacy override struct");
        } else require(type(array, 2) == row_type, "unexpected override struct");
        size_t prefix = raw.size();
        for (const auto& row : rows) {
            require(row.bytes_consumed <= prefix, "invalid parameter row length");
            prefix -= row.bytes_consumed;
        }
        require(array.is_legacy_tag ? prefix >= 36 : prefix == 4, "invalid parameter array prefix");
        i32 element = 0;
        for (const auto& row : rows) {
            auto info = nested(field(row, "ParameterInfo"), "MaterialParameterInfo");
            MaterialParameter param;
            param.owner = view.asset;
            param.field = array.name;
            param.element = element;
            const auto& assoc = field(info, "Association");
            require(type(assoc) == "ByteProperty" || type(assoc) == "EnumProperty", "invalid parameter association");
            param.association = fname(assoc.raw_value);
            const auto& index = field(info, "Index");
            require(type(index) == "IntProperty" && index.raw_value.size() == 4, "invalid parameter index");
            param.index = integer(index.raw_value);
            const auto& value = field(row, "ParameterValue");
            if (kind == "Texture") param.texture = ref(value);
            else expose(view.asset, value, kind == "Scalar" ? "FloatProperty" : "StructProperty",
                        &array, element, array.value_offset + prefix);
            parameter(std::move(param), row, field(info, "Name"));
            prefix += row.bytes_consumed;
            ++element;
        }
    }

    void read(i32 id) {
        view.asset = id;
        const auto cls = path(id);
        require(object(id).outer_index == 0 && !(object(id).object_flags & 0x10u), "expected a top-level asset, not a CDO");
        auto b = properties(id);
        if (cls == "/Script/UMGEditor.WidgetBlueprint") widget_tree(b);
        else if (cls == "/Script/Engine.Material") material(b);
        else if (cls == "/Script/Engine.MaterialInstanceConstant" || cls == "/Script/Engine.MaterialInstance") {
            view.kind = DomainView::Kind::MaterialInstance;
            view.parent_material = optional_ref(b, "Parent");
            require(view.parent_material != id, "self-referential material parent");
            if (view.parent_material < 0) {
                const auto& parent = imported(view.parent_material);
                require(parent.class_name != "Package" && parent.class_name != "Class", "invalid material parent import");
            }
            if (view.parent_material > 0) object(view.parent_material);
            for (auto kind : {"Scalar", "Vector", "Texture"})
                if (auto p = lookup(b, std::string(kind) + "ParameterValues")) overrides(*p, kind);
        } else throw Invalid{"unsupported domain asset class: " + cls};
    }
};

void store(std::vector<u8>& bytes, Location location, const DomainValue& value, const std::string& key) {
    auto offset = location.offset;
    if (auto b = std::get_if<bool>(&value)) {
        require(offset < bytes.size(), "boolean location out of bounds");
        bytes[offset] = location.legacy ? u8(*b) : u8((bytes[offset] & ~0x10u) | (*b ? 0x10u : 0u));
        return;
    }
    auto word = [&](u32 bits) {
        require(offset <= bytes.size() && bytes.size() - offset >= 4, "domain edit out of bounds");
        for (unsigned i = 0; i < 4; ++i) bytes[offset++] = u8(bits >> (8 * i));
    };
    auto scalar = [&](float f) {
        require(std::isfinite(f), "non-finite domain value");
        if (key == "RenderOpacity") require(f >= 0 && f <= 1, "opacity must be in [0,1]");
        word(std::bit_cast<u32>(f));
    };
    if (auto i = std::get_if<i32>(&value)) word(std::bit_cast<u32>(*i));
    else if (auto f = std::get_if<float>(&value)) scalar(*f);
    else for (auto channel : std::get<Color>(value)) scalar(channel);
}
}

bool read_domain_view(const PackageData& package, i32 asset, DomainView& view, std::string& error) {
    try {
        Reader reader{package, {}, {}};
        reader.read(asset);
        view = std::move(reader.view);
        error.clear();
        return true;
    } catch (const Invalid& failure) {
        error = failure.message;
        return false;
    }
}

bool read_domain_view(Bytes source, i32 asset, DomainView& view, std::string& error) {
    PackageData pkg;
    if (!read_ue_uasset(source, pkg, error) || !read_domain_view(pkg, asset, view, error)) return false;
    view.source_digest = digest(source);
    return true;
}

bool rewrite_domain_value(Bytes source, const DomainView& baseline, const DomainField& expected,
                          const DomainValue& replacement, std::vector<u8>& output, std::string& error) {
    try {
        require(!baseline.source_digest.empty() && digest(source) == baseline.source_digest, "domain baseline digest mismatch");
        require(expected.value.index() == replacement.index(), "domain replacement type mismatch");
        PackageData pkg;
        if (!read_ue_uasset(source, pkg, error)) return false;
        require(editable_version(pkg.summary), "unsupported domain edit version or package flags");
        Reader reader{pkg, {}, {}};
        reader.read(baseline.asset);
        reader.view.source_digest = baseline.source_digest;
        auto& fields = reader.view.editable;
        require(reader.view == baseline, "domain baseline view mismatch");
        auto it = std::find(fields.begin(), fields.end(), expected);
        require(it != fields.end(), "unsupported or stale domain field");
        const size_t index = size_t(it - fields.begin());
        ExportRewrite edit{size_t(expected.owner - 1), reader.object(expected.owner).raw_tail};
        store(edit.bytes, reader.locations[index], replacement, expected.field);
        std::vector<u8> result;
        if (edit.bytes == pkg.exports[edit.export_index].raw_tail) result.assign(source.begin(), source.end());
        else if (!rewrite_ue_uasset_exports(source, std::span(&edit, 1), result, error)) return false;
        PackageData verified;
        if (!read_ue_uasset(result, verified, error)) return false;
        require(result.size() == source.size() && verified.exports.size() == pkg.exports.size(), "domain package size changed");
        for (size_t i = 0; i < pkg.exports.size(); ++i)
            require(verified.exports[i].serial_offset == pkg.exports[i].serial_offset &&
                    verified.exports[i].raw_tail == (i == edit.export_index ? edit.bytes : pkg.exports[i].raw_tail),
                    "domain export verification failed");
        DomainView after;
        if (!read_domain_view(verified, baseline.asset, after, error)) return false;
        fields[index].value = replacement;
        reader.view.source_digest.clear();
        require(after == reader.view, "domain value or relationship verification failed");
        output.swap(result);
        error.clear();
        return true;
    } catch (const Invalid& failure) {
        error = failure.message;
        return false;
    }
}
}
