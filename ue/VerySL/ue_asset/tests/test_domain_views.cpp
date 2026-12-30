#include "vsl/ext/ue_asset/domain_views.hpp"
#include "vsl/ext/ue_asset/package.hpp"
#include "vsl/ext/ue_asset/tagged_props.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdlib>
#include <initializer_list>
#include <iostream>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace {
using namespace vsl;
using namespace vsl::ext::ue_asset;
using Buffer = std::vector<u8>;
using Spec = PropertyWriteSpec;
std::string error;

void check(bool ok, const char* detail) {
    if (ok) return;
    std::cerr << detail << ": " << error << '\n';
    std::exit(1);
}

void put(Buffer& data, u64 value, size_t count = 4) {
    for (size_t i = 0; i < count; ++i) data.push_back(u8(value >> (8 * i)));
}

void append(Buffer& data, const Buffer& bytes) {
    data.insert(data.end(), bytes.begin(), bytes.end());
}

Spec property(std::string name, std::initializer_list<std::string> types, Buffer payload) {
    Spec spec;
    spec.name = std::move(name);
    for (const auto& type : types) spec.type_nodes.push_back({type, 1});
    spec.type_nodes.back().inner_count = 0;
    spec.payload = std::move(payload);
    return spec;
}

Spec reference(const std::string& name, i32 id) {
    return property(name, {"ObjectProperty"}, encode_object_property_bytes(id));
}

Spec refs(const std::string& name, std::initializer_list<i32> ids) {
    Buffer payload;
    put(payload, ids.size());
    for (auto id : ids) put(payload, id);
    return property(name, {"ArrayProperty", "ObjectProperty"}, payload);
}

Spec scalar(const std::string& key, float value) {
    Buffer data;
    put(data, std::bit_cast<u32>(value));
    return property(key, {"FloatProperty"}, data);
}

struct Fixture {
    PackageData pkg;
    Fixture() {
        pkg.summary.ue5_version = 1018;
        pkg.names = {"None", "/Script/CoreUObject", "Package", "Class"};
    }

    i32 intern(const std::string& key) {
        auto it = std::find(pkg.names.begin(), pkg.names.end(), key);
        const auto id = i32(it - pkg.names.begin());
        if (it == pkg.names.end()) pkg.names.push_back(key);
        return id;
    }

    Buffer name(const std::string& key) {
        Buffer bytes;
        put(bytes, intern(key), 8);
        return bytes;
    }

    Buffer block(std::initializer_list<Spec> specs) {
        Buffer bytes;
        for (const auto& spec : specs) {
            intern(spec.name);
            for (auto& node : spec.type_nodes) intern(node.name);
            Buffer tag;
            check(encode_tagged_property(pkg, spec, tag, error), "encode property");
            append(bytes, tag);
        }
        put(bytes, 0, 8);
        return bytes;
    }

    void add(std::string module, std::string cls, i32 outer, std::initializer_list<Spec> specs) {
        module = "/Script/" + module;
        intern(module);
        intern(cls);
        pkg.imports.push_back({"/Script/CoreUObject", "Package", 0, module, "None", false});
        pkg.imports.push_back({"/Script/CoreUObject", "Class", -i32(pkg.imports.size()), cls, "None", false});
        ExportEntry e;
        e.object_name = cls + "Object";
        intern(e.object_name);
        e.class_index = -i32(pkg.imports.size());
        e.outer_index = outer;
        e.raw_tail = {0};
        append(e.raw_tail, block(specs));
        e.script_end_offset = e.raw_tail.size();
        put(e.raw_tail, 0x11223344);
        pkg.exports.push_back(std::move(e));
    }

    Buffer package() {
        Buffer data;
        auto zeros = [&](size_t n) { data.resize(data.size() + n); };
        auto patch = [&](size_t pos, size_t value) {
            for (unsigned i = 0; i < 4; ++i) data[pos + i] = u8(value >> (8 * i));
        };
        put(data, kUePackageMagic);
        put(data, u32(-8));
        put(data, 864);
        put(data, 522);
        put(data, 1018);
        zeros(32);
        append(data, encode_fstring_bytes("/Game/Fixture"));
        put(data, 0);
        put(data, pkg.names.size());
        const auto name_offset = data.size();
        zeros(24);
        put(data, pkg.exports.size());
        const auto export_offset = data.size();
        put(data, 0);
        put(data, pkg.imports.size());
        const auto import_offset = data.size();
        zeros(4 + 140);
        put(data, pkg.names.size());
        put(data, 0, 8);
        put(data, ~u64(0), 8);
        patch(name_offset, data.size());
        for (auto& n : pkg.names) {
            append(data, encode_fstring_bytes(n));
            put(data, 0);
        }
        patch(import_offset, data.size());
        for (auto& imp : pkg.imports) {
            append(data, name(imp.class_package));
            append(data, name(imp.class_name));
            put(data, imp.outer_index);
            append(data, name(imp.object_name));
            zeros(12);
        }
        patch(export_offset, data.size());
        std::vector<size_t> offsets;
        for (auto& e : pkg.exports) {
            put(data, e.class_index);
            zeros(8);
            put(data, e.outer_index);
            append(data, name(e.object_name));
            put(data, 0);
            put(data, e.raw_tail.size(), 8);
            offsets.push_back(data.size());
            zeros(8 + 32 + 20 + 8);
            put(data, e.script_end_offset, 8);
        }
        patch(44, data.size());
        for (size_t i = 0; i < offsets.size(); ++i) {
            patch(offsets[i], data.size());
            append(data, pkg.exports[i].raw_tail);
        }
        RealPackageLayout layout;
        check(inspect_real_package_layout(data, layout, error) && layout.has_saved_hash &&
              update_package_saved_hash(data, layout), "initialize package hash");
        return data;
    }
};

DomainView exercise(Fixture& f, size_t index, const DomainValue& replacement) {
    const auto bytes = f.package();
    DomainView view;
    check(read_domain_view(bytes, 1, view, error), "read original package");
    check(view.editable.size() > index, "missing editable field");
    auto field = view.editable[index];
    Buffer output;
    check(rewrite_domain_value(bytes, view, field, field.value, output, error) && bytes == output, "unchanged identity");
    check(rewrite_domain_value(bytes, view, field, replacement, output, error) && bytes != output, "edit domain field");
    DomainView after;
    check(read_domain_view(output, 1, after, error) && after.editable[index].value == replacement, "reread domain value");
    Buffer rejected{42};
    check(!rewrite_domain_value(output, view, field, replacement, rejected, error), "reject stale baseline");
    auto corrupt = bytes;
    corrupt[24] ^= 1;
    DomainView damaged;
    check(read_domain_view(corrupt, 1, damaged, error) &&
          !rewrite_domain_value(corrupt, damaged, damaged.editable.at(index), replacement, rejected, error) &&
          error.starts_with("SavedHash mismatch") && rejected == Buffer{42}, "reject damaged source hash");
    field.field = "Parent";
    check(!rewrite_domain_value(bytes, view, field, replacement, rejected, error) && rejected == Buffer{42}, "reject topology edits");
    return view;
}

void widgets() {
    Fixture f;
    f.add("UMGEditor", "WidgetBlueprint", 0, {reference("WidgetTree", 2)});
    f.add("UMG", "WidgetTree", 1, {reference("RootWidget", 3)});
    f.add("UMG", "CanvasPanel", 2, {refs("Slots", {4})});
    f.add("UMG", "CanvasPanelSlot", 3, {reference("Parent", 3), reference("Content", 5), property("bAutoSize", {"BoolProperty"}, {})});
    f.add("UMG", "Button", 2, {reference("Slot", 4), scalar("RenderOpacity", .5f)});
    f.add("UMG", "WidgetTree", 6, {reference("RootWidget", 7)});
    f.add("UMG", "Button", 6, {scalar("RenderOpacity", .8f)});
    auto d = exercise(f, 0, true);
    check(d.widgets.size() == 2 && d.widgets[1].parent == 3 && d.widgets[1].slot == 4 && d.widgets[1].widget == 5 &&
          d.editable.size() == 2, "only traverse design tree");
    Buffer out;
    check(!rewrite_domain_value(f.package(), d, d.editable[1], 2.f, out, error), "reject invalid opacity");
    d.widgets[1].slot = 0;
    check(!rewrite_domain_value(f.package(), d, d.editable[1], .2f, out, error), "reject unconsumed model edits");
    f.pkg.summary.package_flags = 0x200;
    check(read_domain_view(f.pkg, 1, d, error) && d.editable.empty() && d.read_only.size() == 2, "cooked assets are read-only");
    f.pkg.summary.package_flags = 0;
    f.pkg.exports[3].outer_index = 6;
    check(!read_domain_view(f.pkg, 1, d, error), "reject wrong slot outer");
    f.pkg.exports[3].outer_index = 3;
    auto& slot = f.pkg.exports[3];
    slot.raw_tail = {0};
    append(slot.raw_tail, f.block({reference("Parent", 3), reference("Content", 3)}));
    slot.script_end_offset = slot.raw_tail.size();
    check(!read_domain_view(f.pkg, 1, d, error), "reject circular tree");
}

void materials() {
    Fixture f;
    f.add("Engine", "Material", 0, {reference("EditorOnlyData", 2)});
    Buffer input(44);
    input[0] = 3;
    input[4] = 1;
    f.add("Engine", "MaterialEditorOnlyData", 1, {
        property("ExpressionCollection", {"StructProperty", "MaterialExpressionCollection"}, f.block({refs("Expressions", {3})})),
        property("Roughness", {"StructProperty", "ScalarMaterialInput"}, input)});
    f.add("Engine", "MaterialExpressionScalarParameter", 1, {reference("Material", 1),
        property("ParameterName", {"NameProperty"}, f.name("Factor")), scalar("DefaultValue", .4f)});
    auto d = exercise(f, 0, .7f);
    check(d.links.size() == 1 && d.links[0].source == 3 && d.links[0].destination == 2 && d.links[0].output == 1 &&
          d.parameters.size() == 1 && d.parameters[0].name == "Factor", "material links and identity");
    Buffer out;
    check(!rewrite_domain_value(f.package(), d, d.editable[0], std::numeric_limits<float>::infinity(), out, error), "reject infinite value");
    f.pkg.exports[2].outer_index = 2;
    check(!read_domain_view(f.pkg, 1, d, error), "reject foreign expression");
}

void instances() {
    Fixture f;
    Buffer values;
    put(values, 2);
    for (auto key : {"First", "Second"}) {
        auto info = f.block({property("Name", {"NameProperty"}, f.name(key)),
                             property("Association", {"ByteProperty"}, f.name("GlobalParameter")),
                             property("Index", {"IntProperty"}, encode_object_property_bytes(-1))});
        append(values, f.block({property("ParameterInfo", {"StructProperty", "MaterialParameterInfo"}, info),
                                scalar("ParameterValue", .6f)}));
    }
    f.add("Engine", "MaterialInstanceConstant", 0, {reference("Parent", -3),
        property("ScalarParameterValues", {"ArrayProperty", "StructProperty", "ScalarParameterValue"}, values)});
    f.pkg.imports.push_back({"/Script/Engine", "Material", 0, "Base", "None", false});
    f.intern("Material");
    f.intern("Base");
    auto d = exercise(f, 1, .9f);
    check(d.parent_material == -3 && d.parameters.size() == 2 && d.parameters[1].name == "Second" &&
          d.parameters[1].element == 1 && d.parameters[1].association == "GlobalParameter", "override identity");
    f.pkg.imports.pop_back();
    check(!read_domain_view(f.pkg, 1, d, error), "reject missing parent import");
}
}

int main() {
    widgets();
    materials();
    instances();
}
