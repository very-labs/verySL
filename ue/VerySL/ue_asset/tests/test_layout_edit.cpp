#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include "vsl/ext/ue_asset/package_edit.hpp"
#include "vsl/ext/ue_asset/tagged_props.hpp"
#include "vsl/text/parser.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace vsl;
using namespace vsl::ext::ue_asset;

namespace {

void require(bool ok, const std::string& label) {
    if (ok) return;
    std::cerr << label << '\n';
    std::exit(1);
}

PackageData fixture(std::string owner) {
    PackageData pkg;
    auto reg = std::make_shared<BootstrapRegistry>();
    std::string error;
    require(reg->load_text(R"(S : UEReflection { Types = [
        { Path = "/Script/Engine.MaterialInstanceConstant", Kind = "Class", Fields = [
            { Name = "bHasStaticPermutationResource", Kind = "BoolProperty" }] }
        { Path = "/Script/Engine.Material", Kind = "Class", Fields = [
            { Name = "bHasStaticPermutationResource", Kind = "BoolProperty" }] }
        { Path = "/Script/Engine.SplineMeshComponent", Kind = "Class", Fields = [
            { Name = "BodySetup", Kind = "ObjectProperty", Target = "/Script/Engine.BodySetup" }
            { Name = "CachedMeshBodySetupGuid", Kind = "StructProperty", Target = "/Script/CoreUObject.Guid" }] }
        { Path = "/Script/Engine.PhysicsAsset", Kind = "Class", Fields = [
            { Name = "SkeletalBodySetups", Kind = "ArrayProperty", Element = { Name = "Bodies", Kind = "ObjectProperty", Target = "/Script/Engine.SkeletalBodySetup" } }
            { Name = "EditorBodyFlags", Kind = "ArrayProperty", Element = { Name = "Flags", Kind = "IntProperty" } }
            { Name = "BoundsBodies", Kind = "ArrayProperty", Element = { Name = "Bounds", Kind = "IntProperty" } }] }
        { Path = "/Script/Engine.BodySetup", Kind = "Class" }
        { Path = "/Script/Paper2D.PaperSprite", Kind = "Class", Fields = [
            { Name = "BodySetup", Kind = "ObjectProperty", Target = "/Script/Engine.BodySetup" }
            { Name = "SpriteCollisionDomain", Kind = "ByteProperty", Target = "/Script/Paper2D.ESpriteCollisionMode" }] }
        { Path = "/Script/Paper2D.ESpriteCollisionMode", Kind = "Enum", Values = [
            { Name = "ESpriteCollisionMode::None", Value = "0" }
            { Name = "ESpriteCollisionMode::Use3DPhysics", Value = "2" }] }
        { Path = "/Script/Engine.SkeletalBodySetup", Kind = "Class", Super = "/Script/Engine.BodySetup" }
    ] })", error), error);
    pkg.reflection = reg;
    pkg.summary.ue4_version = 522;
    pkg.summary.ue5_version = 1017;
    pkg.summary.custom_versions = {{"12F88B9F88754AFCA67CD90C383ABD29", 49, "FRenderingObjectVersion"},
                                   {"CFFC743F43B04480939114DF171D2073", 37, "FFrameworkObjectVersion"},
                                   {"697DD581E64F41ABAA4A51ECBEB7B628", 121, "FUE5MainStreamObjectVersion"},
                                   {"D89B5E4224BD4D468412ACA8DF641779", 51, "FUE5ReleaseStreamObjectVersion"}};
    pkg.imports.resize(2);
    for (auto& i : pkg.imports) i.class_package = "/Script/CoreUObject";
    pkg.imports[0].class_name = "Package";
    pkg.imports[0].object_name = "/Script/Engine";
    pkg.imports[1].class_name = "Class";
    pkg.imports[1].outer_index = -1;
    pkg.imports[1].object_name = std::move(owner);
    pkg.names = {"None", "bHasStaticPermutationResource", "BoolProperty"};
    pkg.exports.resize(1);
    pkg.exports.front().class_index = -2;
    return pkg;
}

void write_export(PackageData& pkg, std::span<const PropertyWriteSpec> tags, std::size_t tail) {
    auto& e = pkg.exports.front();
    std::string error;
    e.raw_tail.clear();
    require(encode_struct_property_payload(pkg, tags, e.raw_tail, error), error);
    e.raw_tail.insert(e.raw_tail.begin(), 0);
    e.script_end_offset = e.raw_tail.size();
    e.raw_tail.resize(e.raw_tail.size() + tail);
}

ExportRewrite prepare(const PackageData& pkg, const PropertyWriteSpec& tag, const std::string& value, bool valid,
                      bool structural = true, std::size_t ordinal = 0) {
    const auto parsed = text::parse_text("Value = " + value);
    const auto& m = parsed.model;
    require(!parsed.diags.has_errors() && m.root_entries.size() == 1, "value parse");
    ExportRewrite plan{73, {17}};
    std::string error;
    const FieldEdit edit{tag.name, 0, tag.type_nodes.front().name, m, m.value_of_entry(m.root_entries.front()),
                         nullptr, structural, ordinal};
    require(prepare_field_edit(pkg, 0, edit, plan, error) == valid, tag.name + " " + value + ": " + error);
    if (!valid) require(!error.empty() && plan.export_index == 73 && plan.bytes == std::vector<u8>{17}, "non-atomic rejection");
    return plan;
}

PackageData collision(bool skeletal) {
    auto pkg = fixture(skeletal ? "PhysicsAsset" : "SplineMeshComponent");
    pkg.names.insert(pkg.names.end(), {"BodySetup", "CachedMeshBodySetupGuid", "StructProperty", "Guid", "/Script/CoreUObject",
                    "ArrayProperty", "ObjectProperty", "IntProperty", "SkeletalBodySetups", "EditorBodyFlags", "BoundsBodies",
                    "BoneName", "NameProperty", "Bone", "ConstraintSetup"});
    pkg.imports.push_back(pkg.imports[1]);
    pkg.imports.back().object_name = skeletal ? "SkeletalBodySetup" : "BodySetup";
    PropertyWriteSpec bone;
    bone.name = "BoneName";
    bone.type_nodes = {{"NameProperty", 0}};
    std::string error;
    require(encode_fname_bytes(pkg, "Bone", bone.payload, error), error);
    write_export(pkg, {&bone, skeletal ? 1u : 0u}, 24);
    pkg.exports.push_back(pkg.exports.front());
    auto& child = pkg.exports.back();
    child.class_index = -3;
    child.outer_index = 1;
    child.object_name = "Collision";
    child.raw_tail[child.script_end_offset + 4] = 73;
    return pkg;
}

void spline() {
    auto pkg = collision(false);
    PropertyWriteSpec tags[2];
    tags[0].name = "BodySetup";
    tags[0].type_nodes = {{"ObjectProperty", 0}};
    tags[0].payload = encode_object_property_bytes(2);
    tags[1].name = "CachedMeshBodySetupGuid";
    tags[1].type_nodes = {{"StructProperty", 1}, {"Guid", 1}, {"/Script/CoreUObject", 0}};
    tags[1].flags = 8;
    tags[1].payload.resize(16);
    tags[1].payload.front() = 73;
    write_export(pkg, tags, 4);
    prepare(pkg, tags[0], "null", false, false);
    prepare(pkg, tags[1], "\"00000000000000000000000000000000\"", true, false, 1);
    prepare(pkg, tags[1], "\"12345678000000000000000000000000\"", false, true, 1);
    prepare(pkg, tags[0], "\"Export:2:Collision\"", false);
    auto& child = pkg.exports.back();
    child.outer_index = 0;
    prepare(pkg, tags[0], "null", false);
    child.outer_index = 1;
    child.raw_tail.back() = 1;
    prepare(pkg, tags[0], "null", false);
    child.raw_tail.back() = 0;
    auto edit = prepare(pkg, tags[0], "null", true);
    require(edit.bytes.size() == pkg.exports.front().raw_tail.size() && !edit.update_script_offsets &&
            std::ranges::find(edit.bytes, 73) == edit.bytes.end(), "spline cache invalidation");
    pkg.exports.front().raw_tail = edit.bytes;
    prepare(pkg, tags[0], "\"Export:2:Collision\"", false);
    tags[1].payload[0] = 11;
    write_export(pkg, tags, 4);
    prepare(pkg, tags[0], "null", false);
}

void sprite() {
    auto pkg = collision(false);
    pkg.summary.legacy_file_version = -7;
    pkg.summary.ue4_version = 514;
    pkg.summary.ue5_version = 0;
    pkg.summary.custom_versions = {{"11310AED2E554D61AF679AA3C5A1082C", 17, "Paper"}};
    pkg.imports.push_back(pkg.imports[0]);
    pkg.imports.back().object_name = "/Script/Paper2D";
    pkg.imports[1].outer_index = -4;
    pkg.imports[1].object_name = "PaperSprite";
    auto& body = pkg.exports.back();
    body.raw_tail.erase(body.raw_tail.begin());
    body.script_end_offset = 0;
    PropertyWriteSpec ref;
    ref.name = "BodySetup";
    ref.type_nodes = {{"ObjectProperty", 0}};
    ref.payload = encode_object_property_bytes(2);
    auto& exp = pkg.exports.front();
    exp.script_end_offset = 0;
    std::string error;
    require(encode_struct_property_payload(pkg, {&ref, 1}, exp.raw_tail, error), error);
    exp.raw_tail.resize(exp.raw_tail.size() + 4);
    const auto edit = prepare(pkg, ref, "null", true);
    require(edit.new_names.size() == 4 && edit.bytes.size() == exp.raw_tail.size() + 41, "sprite tag and names");
    prepare(pkg, ref, "null", false, false);
    pkg.summary.custom_versions[0].version = 13;
    prepare(pkg, ref, "null", false);
    pkg.summary.custom_versions[0].version = 17;
    pkg.names.emplace_back("spritecollisiondomain");
    prepare(pkg, ref, "null", false);
    pkg.names.pop_back();
    pkg.names.insert(pkg.names.end(), edit.new_names.begin(), edit.new_names.end());
    TaggedPropertyBlock block;
    require(decode_tagged_properties(pkg, edit.bytes, block, error) && block.props.size() == 2 &&
            block.props[0].raw_value == std::vector<u8>(4) && block.props[1].name == "SpriteCollisionDomain" &&
            block.props[1].vsl_value == "\"ESpriteCollisionMode::None\"", "sprite collision disabled");
    exp.raw_tail = edit.bytes;
    prepare(pkg, ref, "\"Export:2:Collision\"", false);
    PropertyWriteSpec domain;
    domain.name = "SpriteCollisionDomain";
    domain.type_nodes = {{"ByteProperty", 1}, {"ESpriteCollisionMode", 0}};
    prepare(pkg, domain, "\"ESpriteCollisionMode::Use3DPhysics\"", false, true, 1);
}

void physics() {
    auto pkg = collision(true);
    std::vector<PropertyWriteSpec> tags;
    for (const auto* name : {"SkeletalBodySetups", "BoundsBodies", "EditorBodyFlags"}) {
        const bool body = tags.empty();
        auto& spec = tags.emplace_back();
        spec.name = name;
        spec.type_nodes = {{"ArrayProperty", 1}, {body ? "ObjectProperty" : "IntProperty", 0}};
        spec.payload = {1, 0, 0, 0, u8(body ? 2 : 0), 0, 0, 0};
    }
    write_export(pkg, tags, 8);
    prepare(pkg, tags[0], "[]", false, false);
    prepare(pkg, tags[0], "[null]", false);
    prepare(pkg, tags[1], "[1]", false, true, 1);
    auto& exp = pkg.exports.front();
    auto edit = prepare(pkg, tags[0], "[]", true);
    require(edit.update_script_offsets && edit.script_end_offset + 12 == exp.script_end_offset && edit.physics_body_count == 0,
            "body slot removal");
    exp.raw_tail.back() = 1;
    prepare(pkg, tags[0], "[]", false);
    for (auto& tag : tags) {
        tag.payload[4] ^= 1;
        write_export(pkg, tags, 8);
        prepare(pkg, tags[0], "[]", false);
        tag.payload[4] ^= 1;
    }
    tags.push_back(tags[0]);
    tags.back().name = "ConstraintSetup";
    write_export(pkg, tags, 8);
    prepare(pkg, tags[0], "[]", false);
}

void resources() {
    auto pkg = fixture("MaterialInstanceConstant");
    auto& e = pkg.exports.front();
    PropertyWriteSpec tag;
    tag.name = "bHasStaticPermutationResource";
    tag.type_nodes = {{"BoolProperty", 0}};
    tag.bool_val = true;
    write_export(pkg, {&tag, 1}, 16);
    const auto bytes = e.raw_tail;
    prepare(pkg, tag, "false", false, false);
    prepare(pkg, tag, "false", false, true, 1);
    prepare(pkg, tag, "true", false);
    prepare(pkg, tag, "0", false);
    auto changed = prepare(pkg, tag, "false", true);
    require(changed.bytes.size() + 4 == bytes.size() && !changed.update_script_offsets, "native-only growth");
    e.raw_tail = changed.bytes;
    require(prepare(pkg, tag, "true", true).bytes == bytes, "resource count roundtrip");
    e.raw_tail = bytes;
    for (std::size_t i = 0; i < 16; ++i) {
        e.raw_tail[e.script_end_offset + i] = 1;
        prepare(pkg, tag, "false", false);
        e.raw_tail = bytes;
    }
    e.raw_tail.insert(e.raw_tail.begin() + e.script_end_offset + 4, 16, 17);
    e.raw_tail[e.script_end_offset] = 1;
    const auto guid = e.raw_tail;
    e.raw_tail = prepare(pkg, tag, "false", true).bytes;
    require(prepare(pkg, tag, "true", true).bytes == guid, "preserve object guid");
    e.raw_tail = bytes;
    pkg.imports[1].object_name = "Material";
    prepare(pkg, tag, "false", false);
    pkg.imports[1].object_name = "MaterialInstanceConstant";
    pkg.summary.custom_versions[0].version = 20;
    prepare(pkg, tag, "false", false);
    pkg.summary.custom_versions[0].version = 49;
    const PropertyWriteSpec duplicate[]{tag, tag};
    write_export(pkg, duplicate, 16);
    prepare(pkg, tag, "false", false);
}

}

int main() {
    resources();
    spline();
    sprite();
    physics();
}
