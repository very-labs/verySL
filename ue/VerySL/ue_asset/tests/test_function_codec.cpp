#include "vsl/ext/ue_asset/codec_runtime.hpp"
#include "vsl/ext/ue_asset/function_codec.hpp"
#include "vsl/ext/ue_asset/package.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <span>
#include <string>
#include <vector>

using namespace vsl;
using namespace vsl::ext::ue_asset;

namespace {

constexpr auto target = "/Script/CoreUObject.Function";
using Bytes = std::vector<u8>;

void require(bool ok, const std::string& message) {
    if (ok) return;
    std::cerr << message << '\n';
    std::exit(1);
}

void append(Bytes& b, i32 n) {
    for (unsigned i = 0; i < 32; i += 8) b.push_back(u8(u32(n) >> i));
}

void field(Bytes& b, i32 type, i32 flags, bool metadata = false, i32 name = 1, i32 suffix = 3) {
    for (int n : {type, 0, name, suffix, 0, int(metadata)}) append(b, n);
    if (metadata) {
        for (int n : {1, 4, 0, 2}) append(b, n);
        b.insert(b.end(), {'a', 0});
    }
    for (int n : {1, 8, flags, 0}) append(b, n);
    b.insert(b.end(), 11, 0);
}

struct Fixture {
    PackageData pkg;
    CodecRegistry codecs;
    CodecVersionContext ctx;
    std::string error;

    Fixture() {
        register_function_codecs(codecs);
        CodecDirectories dirs;
        dirs.additions = {std::string(VSL_UE_EXT_DIR) + "/profiles/built-in/serialization/codecs"};
        require(codecs.load_directories(dirs, error), error);
        codecs.set_super_resolver([](auto) { return target; });
        require(!codecs.find_for_class("/Script/CoreUObject.DelegateFunction"), "inherited function layout");
        pkg.names = {"None", "Data", "ArrayProperty", "StructProperty", "Key", "IntProperty", "UnknownProperty",
                     "EnumProperty", "BoolProperty"};
        pkg.imports.resize(4);
        pkg.imports[0].class_name = "Function";
        pkg.imports[1].class_name = "ScriptStruct";
        pkg.imports[2].object_name = "Function";
        pkg.imports[2].outer_index = -4;
        pkg.imports[3].object_name = "/Script/CoreUObject";
        pkg.exports.resize(2);
        for (auto& e : pkg.exports) e.class_index = -3;
        pkg.summary.ue4_version = 522;
        pkg.summary.custom_versions = {{"CFFC743F43B04480939114DF171D2073", 29, "FrameworkObject"},
                                      {"375EC13C06E448FBB50084F0262A717E", 4, "CoreObject"}};
        ctx = TailReadResult{}.context(pkg, pkg.exports.front());
    }

    void reject(std::span<const u8> data) {
        Model m;
        require(!codecs.decode_tail(target, data, ctx, m, error), "accepted invalid function");
    }

    void check(const Bytes& data, const std::string& value) {
        Bytes tail(4);
        tail.insert(tail.end(), data.begin(), data.end());
        Model model;
        auto r = codecs.read_export_tail(pkg, pkg.exports.front(), tail, &model);
        require(r.status == TailReadResult::Status::Decoded, r.error);
        require(r.asset_fields_vsl.find(value) != std::string::npos, value + " missing: " + r.asset_fields_vsl);
        require(r.asset_fields_vsl.find("ReadOnlyPartial = true") != std::string::npos, "missing partial status");
        Bytes out{37};
        require(!codecs.encode_tail(target, model, ctx, out, error) && out == Bytes{37}, "unexpected encode");
    }
};

void modern() {
    Fixture f;
    Bytes data;
    for (int n : {-1, 0, 1}) append(data, n);
    field(data, 2, 0x80, true);
    field(data, 3, 0);
    for (int n : {-2, 12, 2}) append(data, n);
    data.insert(data.end(), {7, 8});
    append(data, 64);
    data.insert(data.end(), {255, 255});
    append(data, 2);
    append(data, 42);
    for (auto value : {"SuperStruct = -1", "Offset = 12", "Name = \"Data_2\"", "Role = .Parameter",
                       "Key = \"Key\", Value = \"a\"", "Inner = { Offset = 81", "Struct = -2, Size = 55",
                       "Size = 124", "Offset = 144, Size = 2, BytecodeSize = 12", "RepOffset = -1",
                       "EventGraphFunction = 2, EventGraphCallOffset = 42"}) f.check(data, value);
    auto edited = text::parse_text("package /ue/decoded/Function\nFunctionTail { Declaration = { FunctionFlags = 0 } }\n");
    Bytes out{42};
    require(!edited.diags.has_errors() && !f.codecs.rewrite_tail(target, data, edited.model, f.ctx, out, f.error)
            && out == Bytes{42}, "unexpected rewrite");
    for (size_t n = 0; n < data.size(); ++n) f.reject(std::span(data).first(n));
    auto corrupt = [&](size_t at, i32 value) {
        auto bad = data;
        for (unsigned i = 0; i < 4; ++i) bad.at(at + i) = u8(u32(value) >> (8 * i));
        f.reject(bad);
    };
    corrupt(0, std::numeric_limits<i32>::min());
    corrupt(0, -2);
    corrupt(4, -1);
    corrupt(8, 2147483647);
    corrupt(12, 6);
    corrupt(16, 1);
    corrupt(20, i32(f.pkg.names.size()));
    corrupt(24, -1);
    corrupt(32, 2);
    corrupt(40, -1);
    corrupt(48, 1);
    corrupt(54, 0);
    corrupt(81, 0);
    corrupt(132, -1);
    corrupt(136, -1);
    corrupt(140, 0);
    corrupt(140, 2147483647);
    corrupt(152, 3);
    f.pkg.exports[1].class_index = -5;
    f.reject(data);
    f.pkg.exports[1].class_index = -3;
    data.push_back(0);
    f.reject(data);
}

void signatures() {
    Fixture f;
    f.pkg.summary.ue5_version = 0;
    f.pkg.names.insert(f.pkg.names.end(), {"EntryPoint", "Output", "Result", "Temporary"});
    f.pkg.imports[0].object_name = "OtherFunction";
    f.pkg.imports[0].outer_index = -4;
    auto& function = f.pkg.exports.front();
    function.object_name = "Run";
    f.pkg.exports[1].object_name = "BaseFunction";
    auto& data = function.raw_tail;
    data.resize(12);
    for (int n : {2, 0, 4}) append(data, n);
    i32 name = 9;
    for (int flags : {0x80, 0x180, 0x580, 0}) field(data, 5, flags, false, name++, 0);
    data.insert(data.end(), 20, 0);
    auto project = [&](i32 parent, bool conflict) {
        function.super_index = parent;
        SerializationContext context;
        const auto model = export_package_to_model(f.pkg, {}, true, &f.codecs, &context);
        require(context.exports.size() == 2, "missing function context");
        const auto& record = context.exports.front();
        require(model.root_entries.size() == 2 && record.tail.status == TailReadResult::Status::Decoded,
                "function projection failed: " + record.property_error + record.tail.error + record.tail.asset_fields_vsl);
        require(conflict ? context.diagnostics.size() == 1 && context.diagnostics.front().find("Run: conflicting SuperStruct") != std::string::npos
                         : context.diagnostics.empty(), "unexpected function diagnostics");
        const auto printed = text::print_model(model);
        require(printed.find("using /Script/CoreUObject") != std::string::npos && printed.find("Run : Function") != std::string::npos &&
                printed.find("SuperStruct = ") != std::string::npos && printed.find("SuperStruct = ") == printed.rfind("SuperStruct = "), printed);
        return printed;
    };
    const auto printed = project(0, false);
    for (auto expected : {"SuperStruct = BaseFunction", "EntryPoint : int32 {\n        Role = .Parameter",
                          "Output : int32 {\n        Role = .OutParameter", "Result : int32 {\n        Role = .Return",
                          "Temporary : int32 {\n        Role = .Local"})
        require(printed.find(expected) != std::string::npos, printed);
    require(project(2, false) == printed, "duplicate parent");
    require(project(-1, true).find("SuperStruct = OtherFunction") != std::string::npos, "changed export parent");
    f.pkg.summary.custom_versions[1].version = 3;
    data.resize(12);
    for (int n : {0, 1, 2, 0, 0, 0, 0, 0}) append(data, n);
    require(project(-1, false).find("Role =") == std::string::npos, "invented legacy role");
}

void versions() {
    Fixture f;
    auto& versions = f.pkg.summary.custom_versions;
    versions[1].version = 3;
    Bytes b;
    for (int n : {-1, 1, 2, 0, 0, 0, 0, 0}) append(b, n);
    f.check(b, "Children = [2]");
    versions[0].version = 28;
    f.check(b, "Next = -1, SuperStruct = 1, FirstChild = 2");
    b.resize(b.size() - 8);
    f.ctx.ue4_ver = 451;
    f.reject(b);
    f.pkg.summary.ue4_version = 450;
    f.ctx.ue4_ver = 450;
    f.check(b, "BytecodeSize = 0");
    f.ctx.package = nullptr;
    f.reject(b);
}

void nested_types() {
    Fixture f;
    f.pkg.imports[1].class_name = "UserDefinedEnum";
    Bytes b(8);
    append(b, 2);
    field(b, 8, 0x580);
    b.insert(b.end(), {1, 0, 1, 255, 1, 1});
    field(b, 7, 0x180);
    append(b, -2);
    const auto start = b.size();
    field(b, 5, 0);
    b.insert(b.end(), 20, 0);
    f.check(b, "Role = .Return");
    f.check(b, "NativeBool = 1, Size = 57");
    f.check(b, "Role = .OutParameter, Enum = -2, Underlying = ");
    b.resize(start);
    field(b, 8, 0);
    b.insert(b.end(), {1, 0, 1, 255, 1, 1});
    b.insert(b.end(), 20, 0);
    f.reject(b);
}

void recursion_limit() {
    Fixture f;
    Bytes b(8);
    append(b, 1);
    for (int i = 0; i < 16; ++i) field(b, 2, 0);
    field(b, 5, 0);
    b.insert(b.end(), 20, 0);
    f.reject(b);
}

}

int main() {
    modern();
    signatures();
    versions();
    nested_types();
    recursion_limit();
}
