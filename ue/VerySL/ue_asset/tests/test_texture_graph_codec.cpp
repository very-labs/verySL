#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include "vsl/ext/ue_asset/data_block.hpp"
#include "vsl/ext/ue_asset/package_edit.hpp"
#include "vsl/ext/ue_asset/texture_graph_codec.hpp"
#include "vsl/text/parser.hpp"

#include <array>
#include <cstdlib>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using namespace vsl;
using namespace vsl::ext::ue_asset;

namespace {
std::string error;
constexpr auto target = "/Script/TextureGraph.TG_Pin";

void check(bool ok, std::string_view label) {
    if (!ok) {
        std::cerr << label << ": " << error << '\n';
        std::exit(1);
    }
    error.clear();
}

std::vector<u8> words(std::initializer_list<u32> values) {
    std::vector<u8> bytes;
    for (auto n : values)
        for (int shift = 0; shift < 32; shift += 8) bytes.push_back(static_cast<u8>(n >> shift));
    return bytes;
}

ExportEntry pin(const PackageData& pkg, std::string_view type, const std::vector<u8>& payload, u32 flags = 16) {
    PropertyWriteSpec bits, access, cpp, arg;
    bits.name = "Flags";
    bits.type_nodes = {{"UInt32Property", 0}};
    bits.payload = words({flags});
    access.name = "ArgumentType";
    access.type_nodes = {{"StructProperty", 1}, {"TG_ArgumentType", 1}, {"/Script/TextureGraph", 0}};
    check(encode_struct_property_payload(pkg, {&bits, 1}, access.payload, error), "access");
    cpp.name = "CPPTypeName";
    cpp.type_nodes = {{"NameProperty", 0}};
    check(encode_fname_bytes(pkg, type, cpp.payload, error), "argument name");
    arg.name = "Argument";
    arg.type_nodes = {{"StructProperty", 1}, {"TG_Argument", 1}, {"/Script/TextureGraph", 0}};
    check(encode_struct_property_payload(pkg, std::array{cpp, access}, arg.payload, error), "argument");
    ExportEntry e;
    e.class_index = -2;
    check(encode_struct_property_payload(pkg, {&arg, 1}, e.raw_tail, error), "pin tags");
    e.raw_tail.insert(e.raw_tail.begin(), 0);
    e.script_end_offset = e.raw_tail.size();
    e.raw_tail.insert(e.raw_tail.end(), 4, 0);
    e.raw_tail.insert(e.raw_tail.end(), payload.begin(), payload.end());
    return e;
}

TailReadResult read(const CodecRegistry& registry, const PackageData& pkg, const ExportEntry& e, Model& m) {
    return registry.read_export_tail(pkg, e, std::span(e.raw_tail).subspan(e.script_end_offset), &m);
}

void settings(PackageData pkg) {
    auto types = std::make_shared<BootstrapRegistry>();
    check(types->load_text(R"(package /ue/reflection
        Snapshot : /ue/bootstrap/reflection/UEReflection {
            Version = 3
            Types = [
                { Path = "/Script/TextureGraph.TG_Pin", Kind = "Class", Fields = [
                    { Name = "Argument", Kind = "StructProperty", Target = "/Script/TextureGraph.TG_Argument" }] }
                { Path = "/Script/TextureGraph.TG_Argument", Kind = "Struct", Fields = [
                    { Name = "CPPTypeName", Kind = "NameProperty" }
                    { Name = "ArgumentType", Kind = "StructProperty", Target = "/Script/TextureGraph.TG_ArgumentType" }] }
                { Path = "/Script/TextureGraph.TG_ArgumentType", Kind = "Struct", Fields = [
                    { Name = "Flags", Kind = "UInt32Property" }] }
            ]
        })", error), "texture reflection");
    pkg.reflection = types;
    pkg.imports = {{"/Script/CoreUObject", "Package", 0, "/Script/TextureGraph", "", false},
                   {"/Script/CoreUObject", "Class", -1, "TG_Pin", "", false},
                   {"/Script/CoreUObject", "Class", -1, "TG_Node", "", false}};
    pkg.exports.resize(2);
    pkg.exports[1].class_index = -3;
    auto write = [&](u32 before, u32 after, std::string type, bool structural, bool valid, bool payload = false) {
        auto& exp = pkg.exports[0];
        exp = pin(pkg, "float", payload ? words({1}) : words({}), before);
        exp.outer_index = 2;
        auto parsed = text::parse_text("Value = { CPPTypeName = \"" + type + "\", ArgumentType = { Flags = " + std::to_string(after) + " } }");
        check(!parsed.diags.has_errors(), "parse argument");
        ExportRewrite plan{42, {17}};
        const auto& m = parsed.model;
        check(prepare_field_edit(pkg, 0, {"Argument", 0, "StructProperty", m, m.value_of_entry(m.root_entries.front()), nullptr, structural},
                                 plan, error) == valid, "pin signature edit");
        check(valid ? plan.bytes == pin(pkg, "float", {}, after).raw_tail : plan.export_index == 42 && plan.bytes == std::vector<u8>{17},
              "only the setting bit may change");
    };
    write(4, 36, "float", true, true);
    write(36, 4, "float", true, true);
    write(4, 36, "float", false, false);
    write(4, 36, "float", true, false, true);
    write(4, 20, "float", true, false);
    write(4, 4, "uint32", true, false);
    write(20, 52, "float", true, false);
    pkg.exports[1].class_index = -2;
    write(4, 36, "float", true, false);
}
}

int main() {
    CodecRegistry registry;
    register_texture_graph_codecs(registry);
    std::ifstream input(std::string(VSL_UE_EXT_DIR) + "/profiles/built-in/serialization/codecs/tg_pin.vsl");
    const std::string schema{std::istreambuf_iterator<char>(input), {}};
    check(registry.load_schema_text(schema, error), "load schema");
    PackageData pkg;
    pkg.summary.ue5_version = 1017;
    pkg.summary.custom_versions.push_back({"84F72F2E4181C25526721CB537DFB222", 3, {}});
    pkg.names = {"None", "/Game/Example", "Example", "Flags", "UInt32Property", "ArgumentType", "TG_ArgumentType",
                 "StructProperty", "/Script/TextureGraph", "Argument", "TG_Argument", "NameProperty", "CPPTypeName",
                 "bool", "float", "int32", "uint32", "FLinearColor", "FVector2f", "FVector4f", "FTG_Texture",
                 "TObjectPtr<UTexture>", "FTG_Material", "FTG_Variant"};
    pkg.soft_object_paths = {"/Game/Example.Example"};
    pkg.imports.resize(2);
    pkg.imports[0].object_name = "/Script/TextureGraph";
    pkg.imports[1].object_name = "TG_Pin";
    pkg.imports[1].outer_index = -1;
    settings(pkg);
    using Status = TailReadResult::Status;
    Model m, back;
    auto verify = [&](std::string_view type, const std::vector<u8>& bytes, std::string_view expected) {
        const auto e = pin(pkg, type, bytes);
        const auto r = read(registry, pkg, e, m);
        check(r.status == Status::Decoded && r.asset_fields_vsl.find(expected) != std::string::npos, type);
        auto ctx = r.context(pkg, e);
        ctx.current_export = nullptr;
        std::vector<u8> out;
        check(registry.encode_tail(target, m, ctx, out, error) && out == bytes, "detached encoding");
        check(!registry.decode_tail(target, bytes, ctx, back, error), "no guessing from length");
        ctx.current_export = &e;
        check(registry.decode_tail(target, out, ctx, back, error) && back.structural_equals(m), "round trip");
        out.pop_back();
        check(!registry.decode_tail(target, out, ctx, back, error), "truncation");
        out = bytes;
        out.push_back(0);
        check(!registry.decode_tail(target, out, ctx, back, error), "extra bytes");
    };
    verify("float", words({0x80000000}), "Value = \"-0.0\"");
    verify("float", words({0x3e19999a}), "Value = 1.5");
    verify("int32", words({0x80000000}), "Value = -2147483648");
    verify("uint32", words({0xffffffff}), "Value = 4294967295");
    verify("FLinearColor", words({0, 0x3f000000, 0x3f800000, 0x3f800000}), "G = 5e-01");
    verify("FVector2f", words({0, 1}), "Y = ");
    verify("FVector4f", words({0, 0, 0, 0}), "W = ");
    verify("FTG_Texture", words({1, 0, 2, 3, 0}), "AssetNumber = 3");
    verify("TObjectPtr<UTexture>", words({0, 0, 0, 0, 0}), "PackageName = \"None\"");
    verify("FTG_Material", words({0}), "AssetPath = \"/Game/Example.Example\"");
    verify("bool", words({1}), "Value = true");
    const auto original = pin(pkg, "bool", words({0}));
    auto ctx = read(registry, pkg, original, back).context(pkg, original);
    std::vector<u8> result{42};
    check(!registry.rewrite_tail(target, words({0}), m, ctx, result, error) && result == std::vector<u8>{42},
          "reject changed pin without modifying output");
    check(registry.rewrite_tail(target, words({0}), back, ctx, result, error) && result == words({0}), "unchanged pin");
    auto reject = [&](std::string_view type, const std::vector<u8>& bytes, u32 flags = 16) {
        check(read(registry, pkg, pin(pkg, type, bytes, flags), back).status == Status::Rejected, type);
    };
    reject("float", words({0}), 24);
    reject("float", words({0}), 1);
    reject("float", words({0x7f800000}));
    reject("bool", words({2}));
    reject("FTG_Variant", words({0}));
    reject("FTG_Material", words({1}));
    reject("FTG_Texture", words({999, 0, 2, 0, 0}));
    reject("FTG_Texture", words({1, 0, 2, 0, 1}));
    pkg.summary.custom_versions.front().version = 0;
    reject("FTG_Texture", words({1, 0, 2, 0, 0}));
    check(read(registry, pkg, pin(pkg, "FTG_Texture", {}), back).status == Status::GuidOnly, "no stored path");
}
