#include "../src/package/instanced_struct.hpp"
#include "vsl/ext/ue_asset/tagged_props.hpp"
#include "vsl/text/parser.hpp"

#include <cstddef>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <vector>

using namespace vsl;
using namespace vsl::ext::ue_asset;

namespace {

using Bytes = std::vector<u8>;
using field_detail::instanced_struct;

void require(bool ok, const std::string& message) {
    if (ok) return;
    std::cerr << message << '\n';
    std::exit(1);
}

PackageData fixture() {
    PackageData pkg;
    pkg.summary.ue4_version = 522;
    pkg.summary.ue5_version = 1018;
    pkg.summary.custom_versions = {{"E21E1CAAAF47425E89BF6AD44C44A8BB", 0, "InstancedStructCustomVersion"}};
    pkg.names = {"None", "Section", "ObjectProperty", "bApplyMeshSkirt", "BoolProperty", "bIsDaylightSavings", "bUseNanite"};
    pkg.imports.resize(3);
    for (auto& imp : pkg.imports) imp.class_package = "/Script/CoreUObject";
    pkg.imports[0].class_name = "ScriptStruct";
    pkg.imports[0].object_name = "DataHierarchyElementMetaData_SectionAssociation";
    pkg.imports[0].outer_index = -2;
    pkg.imports[1].class_name = "Package";
    pkg.imports[1].object_name = "/Script/DataHierarchyEditor";
    pkg.imports[2].class_name = "Class";
    pkg.imports[2].object_name = "HierarchySection";
    pkg.imports[2].outer_index = -2;
    pkg.exports.resize(2);
    for (auto& exp : pkg.exports) exp.class_index = -3;
    return pkg;
}

void put(Bytes& bytes, size_t pos, i32 value) {
    for (unsigned i = 0; i < 4; ++i) bytes.at(pos + i) = u8(u32(value) >> (8 * i));
}

Bytes instance(const PackageData& pkg, const std::vector<PropertyWriteSpec>& props) {
    Bytes payload;
    std::string error;
    require(encode_struct_property_payload(pkg, props, payload, error), error);
    Bytes result(8);
    put(result, 0, -1);
    put(result, 4, i32(payload.size()));
    result.insert(result.end(), payload.begin(), payload.end());
    return result;
}

std::string read(const PackageData& pkg, std::span<const u8> data, bool valid = true, int depth = 1) {
    std::string text = "prefix";
    Bytes out{47};
    size_t pos = 0;
    require(instanced_struct(pkg, data, pos, nullptr, 0, text, out, depth) == valid, "unexpected instanced decode");
    require(pos == (valid ? data.size() : 0) && out == Bytes{47} && text.starts_with("prefix") &&
            (valid || text == "prefix"), "non-atomic decode");
    return text.substr(6);
}

Bytes write(const PackageData& pkg, const Bytes& data, const std::string& value, bool valid = true) {
    auto parsed = text::parse_text("package /test\nInstance = " + value + "\n");
    auto& m = parsed.model;
    require(!parsed.diags.has_errors() && m.root_entries.size() == 1, value);
    const auto id = m.value_of_entry(m.root_entries.front());
    Bytes source{11};
    source.insert(source.end(), data.begin(), data.end());
    source.push_back(13);
    size_t pos = 1;
    Bytes out{29};
    std::string text = "unchanged";
    require(instanced_struct(pkg, source, pos, &m, id, text, out, 1) == valid, "unexpected encode: " + value);
    require(pos == (valid ? data.size() + 1 : 1) && out.front() == 29 && text == "unchanged" &&
            (valid || out.size() == 1), "non-atomic encode");
    return {out.begin() + 1, out.end()};
}

std::string change(std::string text, const std::string& before, const std::string& after) {
    auto pos = text.find(before);
    require(pos != text.npos, "missing field: " + before + " in " + text);
    return text.replace(pos, before.size(), after);
}

void association() {
    auto pkg = fixture();
    PropertyWriteSpec section;
    section.name = "Section";
    section.type_nodes = {{"ObjectProperty", 0}};
    section.payload = encode_object_property_bytes(1);
    const auto data = instance(pkg, {section});
    const auto text = read(pkg, data);
    require(text.find("Section = ") != text.npos && write(pkg, data, text) == data, "section round trip");
    section.payload = encode_object_property_bytes(2);
    write(pkg, data, read(pkg, instance(pkg, {section})), false);
    write(pkg, data, change(text, "ScriptStruct = -1", "ScriptStruct = -2"), false);
    write(pkg, data, change(text, "/Script/DataHierarchyEditor", "/Script/Unknown"), false);
    write(pkg, data, change(text, "Fields = ", "Extra = 1, Fields = "), false);
    const auto empty = instance(pkg, {});
    require(write(pkg, empty, read(pkg, empty)) == empty, "empty tagged payload");
    read(pkg, instance(pkg, {section, section}), false);
    for (size_t n = 0; n < data.size(); ++n) read(pkg, std::span(data).first(n), false);
    read(pkg, data, false, 16);
    read(pkg, data, false, -1);
    for (auto n : {0, 1, -2, -3, std::numeric_limits<i32>::min()}) {
        auto bad = data;
        put(bad, 0, n);
        read(pkg, bad, false);
    }
    for (auto n : {-1, 0, 7, 8, std::numeric_limits<i32>::max()}) {
        auto bad = data;
        put(bad, 4, n);
        read(pkg, bad, false);
    }
    auto trailing = data;
    trailing.push_back(0);
    put(trailing, 4, i32(trailing.size() - 8));
    read(pkg, trailing, false);
    pkg.imports[2].object_name = "WrongClass";
    read(pkg, data, false);
    pkg = fixture();
    pkg.imports[0].class_package = "/Script/Other";
    read(pkg, data, false);
    pkg = fixture();
    pkg.imports[1].object_name = "/Script/Other";
    read(pkg, empty, false);
    pkg = fixture();
    pkg.summary.package_flags = 0x2000;
    read(pkg, data, false);
    pkg.summary.package_flags = 0;
    pkg.summary.ue5_version = 1019;
    read(pkg, data, false);
    pkg.summary.ue5_version = 1018;
    pkg.summary.custom_versions[0].version = 1;
    read(pkg, data, false);
    pkg.summary.custom_versions.clear();
    read(pkg, data, false);
}

void map_field() {
    auto pkg = fixture();
    PropertyWriteSpec section;
    section.name = "Section";
    section.type_nodes = {{"ObjectProperty", 0}};
    section.payload = encode_object_property_bytes(1);
    PropertyWriteSpec map;
    map.name = "MetaData";
    map.flags = 8;
    map.type_nodes = {{"MapProperty", 2}, {"ObjectProperty", 0}, {"StructProperty", 1},
                      {"InstancedStruct", 1}, {"/Script/CoreUObject", 0}};
    std::string error;
    require(encode_map_property_payload({{encode_object_property_bytes(-1), instance(pkg, {section})}}, map.payload, error), error);
    for (auto name : {"MetaData", "MapProperty", "StructProperty", "InstancedStruct", "/Script/CoreUObject", "/Script/Other"})
        pkg.names.emplace_back(name);
    auto decode = [&] {
        Bytes data;
        TaggedPropertyBlock block;
        require(encode_struct_property_payload(pkg, std::span(&map, 1), data, error) &&
                decode_struct_fields(pkg, data, block, error) && block.props.size() == 1, error);
        return block.props.front();
    };
    auto prop = decode();
    require(!prop.opaque_value && !prop.has_opaque_children && !prop.can_remove() &&
            prop.vsl_value.find("Section = ") != std::string::npos, "map projection");
    auto parsed = text::parse_text("package /test\nValue = " + prop.vsl_value + "\n");
    const auto& model = parsed.model;
    Bytes encoded;
    require(!parsed.diags.has_errors() && model.root_entries.size() == 1 &&
            encode_field_value(pkg, prop, model, model.value_of_entry(model.root_entries.front()), encoded, error) &&
            encoded == map.payload, "map round trip: " + error);
    auto reflection = std::make_shared<BootstrapRegistry>();
    require(reflection->load_text(R"(S : UEReflection { Types = [
        { Path = "/Script/CoreUObject.Struct", Kind = "Class" }
        { Path = "/Script/CoreUObject.ScriptStruct", Kind = "Class", Super = "/Script/CoreUObject.Struct" }
        { Path = "/Script/DataHierarchyEditor.DataHierarchyElementMetaData", Kind = "Struct" }
        { Path = "/Script/DataHierarchyEditor.DataHierarchyElementMetaData_SectionAssociation", Kind = "Struct",
          Super = "/Script/DataHierarchyEditor.DataHierarchyElementMetaData", Fields = [
            { Name = "Section", Kind = "WeakObjectProperty", Target = "/Script/DataHierarchyEditor.HierarchySection" }] }
        { Path = "/Script/DataHierarchyEditor.HierarchySection", Kind = "Class", Super = "/Script/DataHierarchyEditor.HierarchyElement" }
        { Path = "/Script/DataHierarchyEditor.HierarchyElement", Kind = "Class", Fields = [
            { Name = "MetaData", Kind = "MapProperty", Key = { Name = "Key", Kind = "ObjectProperty", Target = "/Script/CoreUObject.Struct" },
              Value = { Name = "Value", Kind = "StructProperty", Target = "/Script/CoreUObject.InstancedStruct" } }] }
    ] })", error), error);
    pkg.reflection = reflection;
    pkg.imports.push_back(pkg.imports[0]);
    pkg.imports.back().object_name = "DataHierarchyElementMetaData";
    field_detail::EditContext context{&pkg.exports[1], field_detail::property_declaration(pkg, pkg.exports[1], "MetaData", 0)};
    auto encode = [&](const TaggedProperty& field, const std::string& text, bool valid) {
        const auto input = text::parse_text("Value = " + text);
        const auto& m = input.model;
        require(!input.diags.has_errors() && m.root_entries.size() == 1, text);
        Bytes result{23};
        const auto ok = field_detail::encode_edit_value(pkg, field, m, m.value_of_entry(m.root_entries.front()), result, error,
                                                        context.allow_keys, nullptr, context);
        require(ok == valid && (ok || (result == Bytes{23} && !error.empty())), "metadata key and type: " + text + " " + error);
        return result;
    };
    auto empty = instance(pkg, {});
    put(empty, 0, -4);
    require(encode_map_property_payload({{encode_object_property_bytes(-4), empty}}, map.payload, error), error);
    const auto marker = decode();
    encode(prop, marker.vsl_value, false);
    context.allow_keys = true;
    encode(prop, change(prop.vsl_value, field_detail::object_ref(pkg, -1), field_detail::object_ref(pkg, -4)), false);
    encode(prop, change(marker.vsl_value, field_detail::object_ref(pkg, -4), field_detail::object_ref(pkg, -1)), false);
    encode(prop, change(marker.vsl_value, "ScriptStruct = -4", "ScriptStruct = -1"), false);
    pkg.imports.back().is_optional = true;
    encode(prop, marker.vsl_value, false);
    pkg.imports.back().is_optional = false;
    require(encode(prop, marker.vsl_value, true) == marker.raw_value, "reset section association");
    encode(marker, prop.vsl_value, false);
    context.restoring = true;
    require(encode(marker, prop.vsl_value, true) == prop.raw_value, "restore section association");
    map.type_nodes.back().name = "/Script/Other";
    require(decode().opaque_value, "wrong outer module");
}

Bytes sequence(const Bytes& first, const Bytes& second = {}) {
    Bytes list(4);
    put(list, 0, second.empty() ? 1 : 2);
    list.insert(list.end(), first.begin(), first.end());
    list.insert(list.end(), second.begin(), second.end());
    return list;
}

void change_type(bool reorder) {
    auto pkg = fixture();
    auto registry = std::make_shared<BootstrapRegistry>();
    std::string error;
    require(registry->load_text(R"(package /ue/reflection
        Snapshot : /ue/bootstrap/reflection/UEReflection {
            Version = 3
            Types = [
                { Path = "/Script/UAF.UAFAssetInstanceComponent", Kind = "Struct" }
                { Path = "/Script/UAF.UAFRigVMComponent", Kind = "Struct", Super = "/Script/UAF.UAFAssetInstanceComponent" }
                { Path = "/Script/UAF.AnimNextSkeletalMeshComponentReferenceComponent", Kind = "Struct", Super = "/Script/UAF.UAFAssetInstanceComponent" }
                { Path = "/Script/UAF.UAFSystem", Kind = "Class", Fields = [
                    { Name = "Components", Kind = "ArrayProperty", Element = { Name = "Components", Kind = "StructProperty", Target = "/Script/CoreUObject.InstancedStruct" } }
                ] }
                { Path = "/Script/DaySequence.ProceduralDaySequence", Kind = "Struct" }
                { Path = "/Script/DaySequence.SunPositionSequence", Kind = "Struct", Super = "/Script/DaySequence.ProceduralDaySequence", Fields = [
                    { Name = "bIsDaylightSavings", Kind = "BoolProperty" }
                ] }
                { Path = "/Script/DaySequence.SunAngleSequence", Kind = "Struct", Super = "/Script/DaySequence.ProceduralDaySequence" }
                { Path = "/Script/DaySequence.DaySequenceCollectionAsset", Kind = "Class", Fields = [
                    { Name = "ProceduralDaySequences", Kind = "ArrayProperty", Element = { Name = "ProceduralDaySequences", Kind = "StructProperty", Target = "/Script/CoreUObject.InstancedStruct" } }
                ] }
            ]
        })", error), error);
    pkg.reflection = registry;
    pkg.imports[0].object_name = reorder ? "UAFRigVMComponent" : "SunPositionSequence";
    pkg.imports[1].object_name = reorder ? "/Script/UAF" : "/Script/DaySequence";
    pkg.imports[2].object_name = reorder ? "UAFSystem" : "DaySequenceCollectionAsset";
    pkg.imports.push_back(pkg.imports[0]);
    pkg.imports[3].object_name = reorder ? "AnimNextSkeletalMeshComponentReferenceComponent" : "SunAngleSequence";
    TaggedProperty p;
    p.name = reorder ? "Components" : "ProceduralDaySequences";
    p.type_nodes = {{"ArrayProperty", 1}, {"StructProperty", 1}, {"InstancedStruct", 1}, {"/Script/CoreUObject", 0}};
    p.type_display = "ArrayProperty(StructProperty(InstancedStruct(/Script/CoreUObject)))";
    p.flags = 8;
    PropertyWriteSpec spec;
    spec.name = reorder ? "bUseNanite" : "bIsDaylightSavings";
    spec.type_nodes = {{"BoolProperty", 0}};
    spec.bool_val = true;
    auto first = instance(pkg, {spec}), second = instance(pkg, {});
    put(second, 0, -4);
    const auto a = read(pkg, first), b = read(pkg, second);
    const auto old = reorder ? sequence(first, second) : sequence(first);
    const auto next = reorder ? sequence(second, first) : sequence(second);
    const auto from = reorder ? "[" + a + ", " + b + "]" : "[" + a + "]";
    const auto to = reorder ? "[" + b + ", " + a + "]" : "[" + b + "]";
    p.raw_value = old;
    const auto* decl = field_detail::property_declaration(pkg, pkg.exports[0], p.name, 0);
    require(decl != nullptr, "missing instance array declaration");
    field_detail::EditContext ctx{&pkg.exports[0], decl};
    auto encode = [&](const std::string& text, bool valid) {
        auto parsed = text::parse_text("package /test\nValue = " + text + "\n");
        const auto& m = parsed.model;
        require(!parsed.diags.has_errors() && m.root_entries.size() == 1, text);
        Bytes data{23};
        const bool ok = field_detail::encode_edit_value(pkg, p, m, m.value_of_entry(m.root_entries.front()), data, error,
                                                        ctx.allow_keys, nullptr, ctx);
        require(ok == valid && (ok || (data == Bytes{23} && !error.empty())), "instance array guard: " + text + " " + error);
        return data;
    };
    encode(to, false);
    ctx.allow_keys = true;
    encode("[" + b + ", " + b + "]", false);
    encode(change(to, "-4", "-1"), false);
    encode(change(to, pkg.imports[3].object_name, pkg.imports[0].object_name), false);
    if (reorder) encode(change(to, "true", "false"), false);
    pkg.imports[3].is_optional = true;
    encode(to, false);
    pkg.imports[3].is_optional = false;
    const auto owner = pkg.imports[2].object_name;
    pkg.imports[2].object_name = "Other";
    encode(to, false);
    pkg.imports[2].object_name = owner;
    require(encode(to, true) == next, "wrong instance type or bytes");
    p.raw_value = next;
    if (!reorder) encode(from, false);
    ctx.restoring = !reorder;
    require(encode(from, true) == old, "inverse instance payload reconstruction");
}

void flag(bool mesh) {
    auto pkg = fixture();
    pkg.imports[0].object_name = mesh ? "StaticMeshTransformer" : "SunPositionSequence";
    pkg.imports[1].object_name = mesh ? "/Script/MeshPartitionEditor" : "/Script/DaySequence";
    pkg.summary.ue5_version = mesh ? 1018 : 1013;
    PropertyWriteSpec spec;
    spec.name = mesh ? "bApplyMeshSkirt" : "bIsDaylightSavings";
    spec.type_nodes = {{"BoolProperty", 0}};
    spec.flags = 8;
    const auto original = instance(pkg, {spec});
    auto before = read(pkg, original);
    auto after = change(before, "false", "true");
    auto changed = write(pkg, original, after);
    spec.bool_val = true;
    require(changed == instance(pkg, {spec}) && read(pkg, changed) == after && write(pkg, changed, before) == original,
            "boolean edit or restoration failed");
    if (mesh) {
        spec.name = "bUseNanite";
        auto other = instance(pkg, {spec});
        const auto value = read(pkg, other);
        auto result = write(pkg, other, change(value, "true", "false"));
        require(result != other && write(pkg, result, value) == other, "nested boolean outside the original two fields");
        write(pkg, other, change(value, "true", "1"), false);
    }
}

}

int main() {
    association();
    map_field();
    change_type(true);
    change_type(false);
    flag(true);
    flag(false);
}
