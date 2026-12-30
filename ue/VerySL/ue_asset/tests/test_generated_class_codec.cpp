#include "vsl/ext/ue_asset/codec_runtime.hpp"
#include "vsl/ext/ue_asset/generated_class_codec.hpp"
#include "vsl/ext/ue_asset/package.hpp"
#include "vsl/text/parser.hpp"

#include <cstddef>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <span>
#include <string>
#include <vector>

using namespace vsl;
using namespace vsl::ext::ue_asset;

namespace {

using Bytes = std::vector<u8>;
constexpr auto generated = "/Script/Engine.BlueprintGeneratedClass";
constexpr auto blueprint = "/Script/Engine.Blueprint";

void require(bool value, const std::string& reason) {
    if (value) return;
    std::cerr << reason << '\n';
    std::exit(1);
}

void append(Bytes& data, i32 value) {
    for (unsigned shift = 0; shift < 32; shift += 8) data.push_back(u8(u32(value) >> shift));
}

void field(Bytes& data, i32 type) {
    for (int value : {type, 0, 1, 2, 0, 0, 1, 8, 0, 0}) append(data, value);
    data.insert(data.end(), 11, 0);
}

void class_body(Bytes& data, i32 function) {
    for (int value : {1, 4, 0, function, 0x40000, -1, 0, 0, 2, 1, -1, 0, 1, 0, 0, 0, 0, 4}) append(data, value);
}

struct Fixture {
    PackageData pkg;
    CodecRegistry registry;
    std::string error;

    Fixture() {
        register_generated_class_codecs(registry);
        std::ifstream schema(VSL_UE_EXT_DIR "/profiles/built-in/serialization/codecs/generated_class.vsl");
        require(schema.good(), "missing generated class schema");
        const std::string src(std::istreambuf_iterator<char>{schema}, {});
        require(registry.load_schema_text(src, error), error);
        registry.set_super_resolver([](auto) { return generated; });
        require(!registry.find_for_class("/Script/Test.OtherGeneratedClass"), "unverified subclass inherited codec");
        pkg.summary.ue4_version = 522;
        pkg.summary.custom_versions = {{"CFFC743F43B04480939114DF171D2073", 37, "FrameworkObject"},
                                       {"375EC13C06E448FBB50084F0262A717E", 4, "CoreObject"}};
        pkg.names = {"None", "Data", "ArrayProperty", "ObjectProperty", "Start", "UnknownProperty"};
        pkg.imports.resize(5);
        pkg.imports[0].class_name = "Class";
        pkg.imports[1].object_name = "BlueprintGeneratedClass";
        pkg.imports[1].outer_index = -5;
        pkg.imports[2].object_name = "Blueprint";
        pkg.imports[2].outer_index = -5;
        pkg.imports[3].object_name = "Function";
        pkg.imports[4].object_name = "/Script/Engine";
        pkg.exports.resize(4);
        pkg.exports[0].class_index = -2;
        pkg.exports[0].super_index = -1;
        pkg.exports[1].class_index = -3;
        pkg.exports[2].class_index = -4;
        pkg.exports[3].class_index = 1;
        pkg.exports[3].object_flags = 0x10;
    }

    void reject(std::span<const u8> bytes, const std::string& target = generated) {
        Model model;
        const auto ctx = TailReadResult{}.context(pkg, pkg.exports[target == blueprint]);
        require(!registry.decode_tail(target, bytes, ctx, model, error), "unexpected decode: " + target);
    }

    std::string check(const Bytes& bytes, const std::string& before, const std::string& after,
                      const std::string& target = generated) {
        const auto& exp = pkg.exports[target == blueprint];
        Bytes tail(4);
        tail.insert(tail.end(), bytes.begin(), bytes.end());
        Model model;
        auto result = registry.read_export_tail(pkg, exp, tail, &model);
        require(result.status == TailReadResult::Status::Decoded && result.target == target, target + ": " + result.error);
        const auto ctx = result.context(pkg, exp);
        auto text = result.asset_fields_vsl;
        require(text.find("ReadOnlyPartial = true") != text.npos, "missing read-only status");
        Bytes out;
        require(registry.rewrite_tail(target, bytes, model, ctx, out, error) && out == bytes, "original bytes changed");
        out = {13};
        require(!registry.encode_tail(target, model, ctx, out, error) && out == Bytes{13}, "standalone encode accepted");
        const auto at = text.find(before);
        require(at != text.npos, "missing field: " + before);
        text.replace(at, before.size(), after);
        auto edited = text::parse_text("package /ue/decoded/" + target.substr(target.rfind('.') + 1) + "\n" +
                                       result.schema + " {\n" + text + "}\n");
        require(!edited.diags.has_errors() && !registry.rewrite_tail(target, bytes, edited.model, ctx, out, error) &&
                out == Bytes{13}, "accepted generated data edit: " + before);
        return result.asset_fields_vsl;
    }
};

void generated_class() {
    Fixture f;
    Bytes data;
    for (int n : {-1, 1, 3, 1}) append(data, n);
    field(data, 2);
    field(data, 3);
    for (int n : {-1, 7, 3}) append(data, n);
    data.insert(data.end(), {0x0b, 0x0b, 0x53});
    class_body(data, 3);
    const auto text = f.check(data, "BytecodeSize = 7", "BytecodeSize = 8");
    for (auto item : {"SuperStruct = -1", "Children = [3]", "Inner = { Offset = 67", "Name = \"Data_1\"",
                      "PropertyClass = -1", "Script = { Offset = 130, Size = 3", "Name = \"Start\", Function = 3",
                      "ClassGeneratedBy = 2", "ImplementedByK2 = true", "ClassDefaultObject = 4"})
        require(text.find(item) != text.npos, item);
    f.check(data, "ClassFlags = 262144", "ClassFlags = 0");
    f.check(data, "PropertyClass = -1", "PropertyClass = 0");
    for (size_t i = 0; i < data.size(); ++i) f.reject(std::span(data).first(i));
    auto corrupt = [&](size_t offset, i32 n) {
        auto bad = data;
        for (unsigned i = 0; i < 4; ++i) bad.at(offset + i) = u8(u32(n) >> (8 * i));
        f.reject(bad);
    };
    corrupt(0, 3);
    corrupt(4, -1);
    corrupt(8, std::numeric_limits<i32>::min());
    corrupt(12, std::numeric_limits<i32>::max());
    corrupt(16, 5);
    corrupt(24, 6);
    corrupt(36, 2);
    corrupt(118, 3);
    corrupt(122, 0);
    corrupt(126, -1);
    corrupt(126, std::numeric_limits<i32>::max());
    corrupt(145, 2);
    corrupt(149, 0x40080);
    corrupt(165, 3);
    corrupt(181, 2);
    corrupt(201, 3);
    f.pkg.exports[3].object_flags = 0;
    f.reject(data);
    f.pkg.exports[3].object_flags = 0x10;
    f.pkg.summary.package_flags = 0x80000000;
    f.reject(data);
    f.pkg.summary.package_flags = 0;
    data.push_back(0);
    f.reject(data);
}

void versions() {
    Fixture f;
    auto& versions = f.pkg.summary.custom_versions;
    versions[0].version = 28;
    versions[1].version = 3;
    Bytes data;
    for (int value : {0, -1, 3, 0, 0}) append(data, value);
    class_body(data, 3);
    f.check(data, "Next = 0, SuperStruct = -1, FirstChild = 3", "Next = 0, SuperStruct = -1, FirstChild = 0");
    versions[0].version = 29;
    f.reject(data);
    versions[0].version = 34;
    Bytes legacy{1, 0, 0, 0};
    f.check(legacy, "LegacyGeneratedClassIsAuthoritative = true", "LegacyGeneratedClassIsAuthoritative = false", blueprint);
    f.reject(Bytes{2, 0, 0, 0}, blueprint);
    f.reject(Bytes(5), blueprint);
    versions[0].version = 35;
    f.reject(legacy, blueprint);
    f.pkg.summary.custom_versions.clear();
    f.check(legacy, "LegacyGeneratedClassIsAuthoritative = true", "LegacyGeneratedClassIsAuthoritative = false", blueprint);
}

void derived() {
    Fixture f;
    Bytes data;
    for (int n : {-1, 1, 0, 0, 0, 0}) append(data, n);
    class_body(data, 0);
    for (std::string target : {"/Script/UMG.WidgetBlueprintGeneratedClass", "/Script/Engine.AnimBlueprintGeneratedClass",
                               "/Script/DisplayCluster.DisplayClusterBlueprintGeneratedClass"}) {
        f.pkg.imports[1].object_name = target.substr(target.rfind('.') + 1);
        f.pkg.imports[4].object_name = target.substr(0, target.rfind('.'));
        f.check(data, "Function = 0", "Function = 3", target);
    }
}

}

int main() {
    generated_class();
    versions();
    derived();
}
