#include "../src/package/material_input.hpp"
#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include "vsl/ext/ue_asset/custom_versions.hpp"
#include "vsl/text/parser.hpp"

#include <array>
#include <cstddef>
#include <cstring>
#include <initializer_list>
#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using namespace vsl;
using namespace vsl::ext::ue_asset;
using field_detail::material_input;
using Bytes = std::vector<u8>;

void check(bool result, std::string_view message) {
    if (!result) throw std::runtime_error(std::string(message));
}

template<class T> void set(Bytes& bytes, size_t offset, T value) {
    std::memcpy(bytes.data() + offset, &value, sizeof(value));
}

PackageData fixture(i32 branch = 171, i32 core = 1, i32 framework = 31) {
    PackageData pkg;
    pkg.names = {"None", "Input"};
    pkg.exports.resize(2);
    pkg.exports[0].object_name = "A";
    pkg.exports[1].object_name = "B";
    const auto version = [&](const std::string& key, i32 n) {
        pkg.summary.custom_versions.push_back({resolve_custom_version_key(key), n, key});
    };
    version("CoreObject", core);
    version("FrameworkObject", framework);
    if (branch >= 0) version("FortniteMainBranch", branch);
    return pkg;
}

std::string project(const PackageData& pkg, std::string_view type, const Bytes& data, bool ok = true) {
    size_t pos = 0;
    std::string text = "Value = ";
    Bytes out;
    check(material_input(pkg, type, data, pos, nullptr, 0, text, out) == ok, type);
    check(pos == (ok ? data.size() : 0) && out.empty() && (ok || text == "Value = "), "decode boundary");
    return text;
}

Bytes encode(const PackageData& pkg, std::string_view type, const Bytes& data, std::string text, bool ok = true,
             const ExportEntry* owner = nullptr) {
    auto parsed = text::parse_text(text + "\n");
    auto& m = parsed.model;
    check(!parsed.diags.has_errors() && m.root_entries.size() == 1, text);
    size_t pos = 0;
    Bytes out{99};
    check(material_input(pkg, type, data, pos, &m, m.value_of_entry(m.root_entries.front()), text, out, nullptr, owner) == ok, text);
    check(pos == (ok ? data.size() : 0) && out.size() == pos + 1 && out.front() == 99, "encode boundary");
    return {out.begin() + 1, out.end()};
}

std::string edit(std::string text, std::string_view from, std::string_view to) {
    return text.replace(text.find(from), from.size(), to);
}

void links() {
    auto pkg = fixture();
    TaggedProperty p;
    p.is_legacy_tag = true;
    p.type_nodes = {{"StructProperty", 1}, {"ExpressionInput", 0}};
    p.raw_value.resize(36);
    p.raw_value[0] = 2;
    MaterialLink link;
    check(field_detail::material_link(fixture(-1, 4, 37), p, link) && link.source == 2 && !link.output, "legacy link");
    p.is_legacy_tag = false;
    p.flags = 8;
    p.type_nodes = {{"StructProperty", 1}, {"ScalarMaterialInput", 1}, {"/Script/Other", 0}};
    p.raw_value.resize(44);
    check(!field_detail::material_link(pkg, p, link), "foreign material input");
    p.type_nodes[2].name = "/Script/Engine";
    check(field_detail::material_link(pkg, p, link), "engine input");
    p.raw_value[36] = 1;
    check(!field_detail::material_link(pkg, p, link), "constant overrides link");
    Bytes data(36);
    data[0] = data[8] = data[16] = data[20] = 1;
    data[12] = 2;
    for (auto type : {"ExpressionInput", "MaterialAttributesInput"}) {
        const auto text = project(pkg, type, data);
        check(encode(pkg, type, data, text) == data, "link roundtrip");
        encode(pkg, type, data, edit(text, "Export:1:A", "Export:2:B"), false);
        encode(pkg, type, data, edit(text, "OutputIndex = 0", "OutputIndex = 2"), false);
        auto renamed = data;
        renamed[8] = renamed[12] = 0;
        check(encode(pkg, type, data, edit(text, "Input_1", "None")) == renamed &&
              encode(pkg, type, renamed, text) == data, "input name and suffix");
        auto mask = data;
        mask[20] = 0;
        check(encode(pkg, type, data, edit(text, "MaskR = 1", "MaskR = 0")) == mask &&
              encode(pkg, type, mask, text) == data, "channel mask");
        encode(pkg, type, data, edit(text, "Input_1", "Unknown"), false);
        encode(pkg, type, data, edit(text, "MaskR = 1", "MaskR = 2"), false);
        encode(pkg, type, data, edit(text, "MaskR", "Red"), false);
    }
    set(data, 4, i32(-1));
    project(pkg, "ExpressionInput", data, false);
    data[0] = 0;
    const auto text = project(pkg, "ExpressionInput", data);
    check(encode(pkg, "ExpressionInput", data, text) == data, "disconnected sentinel");
    Bytes array = data;
    array.insert(array.end(), data.begin(), data.end());
    size_t pos = 0;
    std::string result;
    Bytes out;
    for (size_t i = 1; i <= 2; ++i)
        check(material_input(pkg, "ExpressionInput", array, pos, nullptr, 0, result, out) && pos == 36 * i, "array stride");
    check(result == text.substr(8) + text.substr(8), "append projection");
}

void string_input_names() {
    auto pkg = fixture(-1, 2, 30);
    pkg.summary.ue4_version = 513;
    pkg.summary.ue5_version = 0;
    const auto make = [](Bytes name) {
        Bytes bytes(8);
        bytes[0] = 1;
        bytes.insert(bytes.end(), name.begin(), name.end());
        bytes.resize(bytes.size() + 20);
        return bytes;
    };
    const auto x = make({2, 0, 0, 0, 'X', 0}), y = make({2, 0, 0, 0, 'Y', 0});
    constexpr auto type = "ExpressionInput";
    const auto text = project(pkg, type, x);
    check(text.find("InputName = \"X\"") != std::string::npos, "string name outside name table");
    pkg.summary.custom_versions.pop_back();
    check(project(pkg, type, x) == text, "no framework version before name migration");
    check(encode(pkg, type, x, edit(text, "\"X\"", "\"Y\"")) == y && encode(pkg, type, y, text) == x, "string name edit");
    encode(pkg, type, x, edit(text, "\"X\"", "\"XY\""), false);
    auto mask = x;
    mask[14] = mask[30] = 1;
    check(encode(pkg, type, x, edit(edit(text, "Mask = 0", "Mask = 1"), "MaskA = 0", "MaskA = 1")) == mask &&
          encode(pkg, type, mask, text) == x, "variable mask position");
    const auto empty = make({0, 0, 0, 0});
    const auto wide = make({254, 255, 255, 255, 'X', 0, 0, 0});
    const auto other = make({254, 255, 255, 255, 0x2d, 0x4e, 0, 0});
    check(project(pkg, type, wide) == text && encode(pkg, type, wide, text) == wide, "preserve wide ASCII");
    encode(pkg, type, wide, edit(text, "\"X\"", "\"Y\""), false);
    const auto unicode = project(pkg, type, other);
    auto changed = other;
    changed[12] = 0x0a;
    check(encode(pkg, type, other, project(pkg, type, changed)) == changed &&
          encode(pkg, type, changed, unicode) == other, "UTF-16 name edit");
    Bytes array, out;
    size_t pos = 0;
    std::string result;
    for (const auto* input : {&x, &empty, &other, &y}) array.insert(array.end(), input->begin(), input->end());
    size_t end = 0;
    for (const auto* input : {&x, &empty, &other, &y}) {
        end += input->size();
        check(material_input(pkg, type, array, pos, nullptr, 0, result, out) && pos == end, "variable input stride");
    }
    TaggedProperty tag;
    tag.is_legacy_tag = true;
    tag.type_nodes = {{"StructProperty", 1}, {type, 0}};
    tag.raw_value = empty;
    MaterialLink link;
    check(field_detail::material_link(pkg, tag, link) && link.source == 1 &&
          encode(pkg, type, empty, project(pkg, type, empty)) == empty, "empty input name");
    tag.raw_value.resize(36);
    check(!field_detail::material_link(pkg, tag, link), "reject trailing input bytes");
    tag.raw_value = x;
    check(!field_detail::material_link(pkg, tag, link), "named input is not anonymous");
    auto scalar = x;
    scalar.resize(x.size() + 8);
    scalar[34] = 1;
    set(scalar, 38, 0.5f);
    auto expected = scalar;
    set(expected, 38, 1.25f);
    check(encode(pkg, "ScalarMaterialInput", scalar, edit(project(pkg, "ScalarMaterialInput", scalar), "0.5", "1.25")) == expected,
          "string input with constant");
    project(pkg, type, make({2, 0, 0, 0, 'X', 'Y'}), false);
    project(pkg, type, make({254, 255, 255, 255, 0, 0xd8, 0, 0}), false);
    project(pkg, type, make({0, 0, 0, 128}), false);
    auto truncated = x;
    while (!truncated.empty()) { truncated.pop_back(); project(pkg, type, truncated, false); }
    project(fixture(), type, x, false);
    pkg.summary.ue5_version = 1000;
    project(pkg, type, x, false);
    pkg.summary.ue5_version = 0;
    pkg.summary.custom_versions.clear();
    project(pkg, type, x, false);
}

void constants() {
    const auto pkg = fixture();
    for (auto type : {"ScalarMaterialInput", "Vector2MaterialInput", "VectorMaterialInput", "ColorMaterialInput"}) {
        const std::string_view name(type);
        Bytes data(name == "ScalarMaterialInput" ? 44 : name == "Vector2MaterialInput" ? 48 : name == "VectorMaterialInput" ? 52 : 56);
        data[36] = 1;
        set(data, 40, 0.5f);
        if (data.size() > 44) set(data, 44, -0.0f);
        auto text = project(pkg, type, data);
        check(encode(pkg, type, data, text) == data, "constant roundtrip");
        auto expected = data;
        set(expected, 40, 1.25f);
        check(encode(pkg, type, data, edit(text, "0.5", "1.25")) == expected, "constant patch");
        auto flag = data;
        flag[36] = 0;
        check(encode(pkg, type, data, edit(text, "true", "false")) == flag && encode(pkg, type, flag, text) == data, "constant flag");
        encode(pkg, type, data, edit(text, "true", "1"), false);
        encode(pkg, type, data, edit(text, "0.5", "1e80"), false);
        data[0] = 1;
        expected[0] = 1;
        check(encode(pkg, type, data, edit(project(pkg, type, data), "0.5", "1.25")) == expected, "linked constant");
        set(data, 40, std::numeric_limits<float>::infinity());
        project(pkg, type, data, false);
    }
    Bytes bytes(44);
    bytes[40] = 12;
    bytes[42] = 34;
    auto old = fixture(170);
    auto text = project(old, "ColorMaterialInput", bytes);
    auto expected = bytes;
    expected[42] = 56;
    check(encode(old, "ColorMaterialInput", bytes, edit(text, "R = 34", "R = 56")) == expected, "legacy BGRA");
    project(pkg, "ColorMaterialInput", bytes, false);
    project(fixture(-1), "ColorMaterialInput", bytes, false);
    for (auto type : {"ShadingModelMaterialInput", "SubstrateMaterialInput"}) {
        set(bytes, 40, u32(1234));
        text = project(pkg, type, bytes);
        check(encode(pkg, type, bytes, text) == bytes, "uint roundtrip");
        encode(pkg, type, bytes, edit(text, "1234", "1"), false);
    }
}

void attribute_outputs() {
    auto pkg = fixture(171, 4, 37);
    auto registry = std::make_shared<BootstrapRegistry>();
    std::string error;
    check(registry->load_text(R"(R : UEReflection {
        Types = [
            { Path = "/Script/Engine.MaterialFunction", Kind = "Class" }
            { Path = "/Script/Engine.MaterialFunctionEditorOnlyData", Kind = "Class" }
            { Path = "/Script/Engine.MaterialExpression", Kind = "Class" }
            { Path = "/Script/Engine.MaterialExpressionGetMaterialAttributes", Kind = "Class", Super = "/Script/Engine.MaterialExpression" }
            { Path = "/Script/Engine.MaterialExpressionFunctionInput", Kind = "Class", Super = "/Script/Engine.MaterialExpression" }
            { Path = "/Script/Engine.MaterialExpressionAdd", Kind = "Class", Super = "/Script/Engine.MaterialExpression" }]
        MaterialPins = [{ Class = "/Script/Engine.MaterialExpressionGetMaterialAttributes", Inputs = [], Outputs = [{ Name = "MaterialAttributes" }] }]
        MaterialAttributes = [
            { Guid = "ABCD1234ABCD1234ABCD1234ABCD1234", Name = "BaseColor", Property = "MP_BaseColor", ValueType = 4, Default = [0,0,0,0] }
            { Guid = "ABCD1234ABCD1234ABCD1234ABCD5678", Name = "EmissiveColor", Property = "MP_EmissiveColor", ValueType = 4, Default = [0,0,0,0] }]
    })", error), error);
    pkg.reflection = registry;
    pkg.summary.ue4_version = 522;
    pkg.summary.ue5_version = 1017;
    pkg.imports.push_back({"/Script/CoreUObject", "Package", 0, "/Script/Engine", {}, false});
    for (auto cls : {"MaterialExpressionGetMaterialAttributes", "MaterialExpressionAdd", "MaterialFunction",
                     "MaterialFunctionEditorOnlyData", "MaterialExpressionFunctionInput"})
        pkg.imports.push_back({"/Script/CoreUObject", "Class", -1, cls, {}, false});
    pkg.exports = {{"A", -2, 0, 4, 8, {}}, {"B", -2, 0, 4, 8, {}}, {"Sum", -3, 0, 4, 8, {}},
                   {"Root", -4, 0, 0, 11, {}}, {"Data", -5, 0, 4, 9, {}}, {"Left", -6, 0, 4, 8, {}}, {"Right", -6, 0, 4, 8, {}}};
    auto& owner = pkg.exports[2];
    pkg.names.insert(pkg.names.end(), {"MaterialAttributes", "Base Color", "Emissive Color", "Ba seColor", "FunctionInput_MaterialAttributes"});
    using Specs = std::vector<PropertyWriteSpec>;
    auto prop = [](std::string name, std::vector<PropertyTypeNode> types, Bytes data, u8 flags = 0) {
        return PropertyWriteSpec{std::move(name), std::move(types), 0, false, flags, {}, {}, std::move(data)};
    };
    auto tags = [&](const Specs& fields) {
        Bytes out;
        for (const auto& field : fields) collect_required_names(field, pkg.names);
        check(encode_struct_property_payload(pkg, fields, out, error), error);
        return out;
    };
    auto store = [&](size_t n, const Specs& fields) {
        auto& out = pkg.exports.at(n - 1).raw_tail;
        out = tags(fields);
        out.insert(out.begin(), 0);
        out.resize(out.size() + 4);
    };
    auto array = [&](const std::vector<Bytes>& items) {
        Bytes out;
        check(encode_array_property_payload(pkg, items, out, error), error);
        return out;
    };
    auto name = [&](std::string_view value) {
        Bytes out;
        check(encode_fname_bytes(pkg, value, out, error), error);
        return out;
    };
    auto obj = encode_object_property_bytes;
    auto parent = prop("Function", {{"ObjectProperty", 0}}, obj(4));
    auto collection = [&](std::initializer_list<i32> members) {
        std::vector<Bytes> refs;
        for (auto i : members) refs.push_back(obj(i));
        auto expressions = prop("Expressions", {{"ArrayProperty", 1}, {"ObjectProperty", 0}}, array(refs));
        store(5, {prop("ExpressionCollection", {{"StructProperty", 1}, {"MaterialExpressionCollection", 1}, {"/Script/Engine", 0}}, tags({expressions}))});
    };
    auto pin = [&](std::string_view value) {
        Specs fields{prop("OutputName", {{"NameProperty", 0}}, name(value))};
        for (auto mask : {"Mask", "MaskR", "MaskG", "MaskB", "MaskA"}) fields.push_back(prop(mask, {{"IntProperty", 0}}, obj(0)));
        return tags(fields);
    };
    auto getter = [&](size_t n, u8 source, std::string_view label = "Base Color",
                      std::string_view guid = "ABCD1234ABCD1234ABCD1234ABCD1234", size_t count = 1) {
        std::array<u8, 16> bytes;
        check(parse_ue_guid_to_disk(guid, bytes), "attribute GUID");
        Bytes link(36, 0);
        link[0] = source;
        std::vector<Bytes> pins{pin("MaterialAttributes")};
        pins.resize(count + 1, pin(label));
        store(n, {parent, prop("MaterialAttributes", {{"StructProperty", 1}, {"MaterialAttributesInput", 1}, {"/Script/Engine", 0}}, link, 8),
            prop("AttributeGetTypes", {{"ArrayProperty", 1}, {"StructProperty", 1}, {"Guid", 1}, {"/Script/CoreUObject", 0}},
                 array(std::vector<Bytes>(count, Bytes(bytes.begin(), bytes.end()))), 8),
            prop("Outputs", {{"ArrayProperty", 1}, {"StructProperty", 1}, {"ExpressionOutput", 1}, {"/Script/Engine", 0}}, array(pins))});
    };
    store(4, {prop("EditorOnlyData", {{"ObjectProperty", 0}}, obj(5))});
    store(3, {parent});
    collection({1, 2, 3, 6, 7});
    const auto input = prop("InputType", {{"ByteProperty", 1}, {"EFunctionInputType", 1}, {"/Script/Engine", 0}}, name("FunctionInput_MaterialAttributes"));
    for (auto n : {6, 7}) store(n, {parent, input});
    getter(1, 6);
    getter(2, 7);
    Bytes data(36, 0);
    data[0] = data[4] = 1;
    const auto text = project(pkg, "ExpressionInput", data), change = edit(text, "Export:1:A", "Export:2:B");
    auto accept = [&] { return field_detail::matching_attribute_outputs(pkg, owner, 1, 2, 1); };
    auto valid = [&] { return field_detail::material_output(pkg, owner, 2, 0); };
    check(valid() && accept() && !field_detail::material_output(pkg, owner, 2, 1), "dynamic pin is not a static output");
    auto result = encode(pkg, "ExpressionInput", data, change, true, &owner);
    check(encode(pkg, "ExpressionInput", result, text, true, &owner) == data, "undo dynamic output");
    result[0] = 1;
    check(data == result, "preserve all other input words");
    encode(pkg, "ExpressionInput", data, edit(change, "MaskR = 0", "MaskR = 1"), false, &owner);
    encode(pkg, "ExpressionInput", data, edit(change, "None", "Input"), false, &owner);
    encode(pkg, "ExpressionInput", data, edit(change, "OutputIndex = 1", "OutputIndex = 2"), false, &owner);
    getter(2, 7, "Emissive Color", "ABCD1234ABCD1234ABCD1234ABCD5678");
    encode(pkg, "ExpressionInput", data, change, false, &owner);
    getter(2, 7, "Ba seColor");
    check(!accept(), "invalid pin display");
    getter(2, 7, "Base Color", "12341234123412341234123412341234");
    check(!accept(), "unregistered attribute");
    for (size_t count : {0, 2}) {
        getter(2, 7, "Base Color", "ABCD1234ABCD1234ABCD1234ABCD1234", count);
        check(!accept(), "empty or duplicate attribute");
    }
    getter(2, 7);
    collection({1, 2, 3, 6});
    check(!accept(), "upstream is not in graph");
    collection({1, 2, 3, 6, 7});
    store(7, {parent});
    check(!accept(), "not an attributes input");
    store(7, {parent, input});
    pkg.exports[1].outer_index = 5;
    check(!valid() && !accept(), "wrong graph");
    pkg.exports[1].outer_index = 4;
    check(accept(), "restored graph");
    getter(2, 2);
    check(!valid(), "self loop");
    getter(2, 1);
    getter(1, 2);
    check(!valid(), "upstream loop");
    getter(1, 3);
    check(!valid(), "upstream reaches owner");
}

void malformed() {
    auto pkg = fixture();
    Bytes bytes(36);
    project(fixture(171, 0), "ExpressionInput", bytes, false);
    project(fixture(171, 4, 30), "ExpressionInput", bytes, false);
    project(fixture(171, 4, 38), "ExpressionInput", bytes, false);
    project(pkg, "OtherInput", bytes, false);
    for (auto offset : {0, 8, 16, 32}) {
        bytes[offset] = 3;
        project(pkg, "ExpressionInput", bytes, false);
        bytes[offset] = 0;
    }
    bytes.resize(44);
    bytes[36] = 2;
    project(pkg, "ScalarMaterialInput", bytes, false);
    bytes[36] = 0;
    while (!bytes.empty()) {
        bytes.pop_back();
        project(pkg, "ScalarMaterialInput", bytes, false);
    }
}
}

int main() {
    try {
        links();
        string_input_names();
        constants();
        attribute_outputs();
        malformed();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
