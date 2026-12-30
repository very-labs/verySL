#include "vsl/ext/ue_asset/codec_runtime.hpp"
#include "vsl/ext/ue_asset/package.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"

#include <cstdlib>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

using namespace vsl;
using namespace vsl::ext::ue_asset;

namespace {
using Bytes = std::vector<u8>;
constexpr auto metadata = "/Script/CoreUObject.MetaData";
constexpr auto material = "/Script/Engine.MaterialInstanceConstant";
constexpr auto derived = "/Script/Landscape.LandscapeMaterialInstanceConstant";
constexpr auto blend = "/Script/Engine.BlendSpace1D";
constexpr auto subuv = "/Script/Engine.SubUVAnimation";

void require(bool ok, const std::string& label) {
    if (ok) return;
    std::cerr << label << '\n';
    std::exit(1);
}

Model edit(const Model& model, const std::string& old_text, const std::string& replacement) {
    auto text = text::print_model(model);
    const auto pos = text.find(old_text);
    require(pos != std::string::npos, "missing test field " + old_text);
    text.replace(pos, old_text.size(), replacement);
    auto parsed = text::parse_text(text);
    if (parsed.diags.has_errors()) require(false, replacement + ": " + parsed.diags.items.front().message);
    return std::move(parsed.model);
}

struct Fixture {
    CodecRegistry codecs;
    CodecVersionContext ctx;
    std::string error;

    Fixture() {
        CodecDirectories dirs;
        dirs.additions = {std::string(VSL_UE_EXT_DIR) + "/profiles/built-in/serialization/codecs"};
        require(codecs.load_directories(dirs, error), error);
        codecs.set_super_resolver([](auto type) { return type == derived ? material : ""; });
    }
    Model check(const char* type, const Bytes& input) {
        Model m, reread;
        Bytes encoded;
        require(codecs.decode_tail(type, input, ctx, m, error), error);
        require(codecs.encode_tail(type, m, ctx, encoded, error), error);
        require(encoded == input, std::string(type) + " independent encoding differs");
        require(codecs.decode_tail(type, encoded, ctx, reread, error) && reread.structural_equals(m), "reread");
        return m;
    }
    void reject(const char* type, const Bytes& input) {
        Model m;
        require(!codecs.decode_tail(type, input, ctx, m, error), std::string(type) + " accepted invalid binary");
    }
    void reject(const char* type, const Model& m) {
        Bytes out{42};
        require(!codecs.encode_tail(type, m, ctx, out, error) && out == Bytes{42}, "invalid model was encoded");
    }
    void change(const char* type, const Bytes& raw, const Model& edited, const Bytes& expected) {
        Bytes out;
        require(codecs.rewrite_tail(type, raw, edited, ctx, out, error), error);
        require(out == expected && check(type, out).structural_equals(edited), "incorrect edit");
    }
};

void names() {
    Fixture f;
    PackageData pkg;
    pkg.names = {"None", "Key", "Key"};
    pkg.exports.resize(1);
    pkg.summary.custom_versions = {{"E4B068EDF49442E9A231DA0B2E46BB41", 3, "EditorObject"}};
    f.ctx.custom_versions = &pkg.summary.custom_versions;
    f.ctx.package = &pkg;
    Bytes raw{1,0,0,0, 1,0,0,0, 1,0,0,0, 2,0,0,0, 7,0,0,0, 2,0,0,0, 'a',0,
              1,0,0,0, 1,0,0,0, 0,0,0,0, 0,0,0,0};
    const auto m = f.check(metadata, raw);
    auto expected = raw;
    expected[16] = 9;
    f.change(metadata, raw, edit(m, "num = 7", "num = 9"), expected);
    expected = raw;
    expected[20] = 4;
    expected.insert(expected.begin() + 25, {'b','c'});
    f.change(metadata, raw, edit(m, "\"a\"", "\"abc\""), expected);
    f.reject(metadata, edit(m, "\"Key\"", "\"Other\""));
    f.reject(metadata, edit(m, "idx = 2", "idx = 3"));
    f.reject(metadata, edit(m, "key = 1", "key = 2"));
    f.reject(metadata, edit(m, "idx = 2", "idx = -1"));
    f.reject(metadata, edit(m, "num = 7", "extra = 7"));
    f.reject(metadata, edit(m, "num = 7", "num = 4294967296"));
    f.reject(metadata, edit(m, "num = 7", "num = 2147483648"));
    auto two = raw;
    two[8] = 2;
    two.insert(two.begin() + 26, raw.begin() + 12, raw.begin() + 26);
    two[26] = 1;
    two[30] = 8;
    auto unique = f.check(metadata, two);
    auto duplicate = edit(unique, "num = 8", "num = 7");
    f.reject(metadata, duplicate);
    Bytes sentinel{42};
    require(!f.codecs.rewrite_tail(metadata, two, duplicate, f.ctx, sentinel, f.error) && sentinel == Bytes{42},
            "FName aliases cannot form duplicate map keys");
    auto missing = raw;
    missing[0] = 2;
    missing[4] = 0;
    missing.insert(missing.begin() + 26, 8, 0);
    const auto slots = f.check(metadata, missing);
    f.change(metadata, missing, slots, missing);
    require(!f.codecs.rewrite_tail(metadata, missing, edit(slots, "\"a\"", "\"c\""), f.ctx, sentinel, f.error) &&
            !f.codecs.rewrite_tail(metadata, missing, edit(slots, "key = 0", "key = 1"), f.ctx, sentinel, f.error) &&
            sentinel == Bytes{42}, "unresolved metadata owners are preserved, not edited");
    auto owners = edit(slots, "key = 0", "key = 1");
    f.reject(metadata, edit(owners, "key = 0", "key = 1"));
    f.ctx.package = nullptr;
    f.check(metadata, raw);
}

void animations() {
    Fixture f;
    Bytes guid(16);
    f.ctx.ue4_ver = 337;
    f.reject(blend, guid);
    f.ctx.ue4_ver = 338;
    auto m = f.check(blend, guid);
    Bytes changed = guid;
    changed[0] = 0x11;
    f.change(blend, guid, edit(m, std::string(32,'0'), "11" + std::string(30,'0')), changed);
    guid.pop_back();
    f.reject(blend, guid);
    f.ctx.ue4_ver = 522;
    f.check(subuv, Bytes(4));
    Bytes cooked{1,0,0,0, 1,0,0,0, 0,0,128,63, 0,0,0,63};
    auto geometry = f.check(subuv, cooked);
    changed = cooked;
    changed[14] = 128;
    changed[15] = 62;
    f.change(subuv, cooked, edit(geometry, "0.5", "0.25"), changed);
    cooked.pop_back();
    f.reject(subuv, cooked);
    f.reject(subuv, Bytes{2,0,0,0});
    f.reject(subuv, Bytes{1,0,0,0, 255,255,255,255});
    f.reject(subuv, Bytes(8));
}

void materials() {
    Fixture f;
    std::vector<CustomVersionEntry> versions{
        {"D89B5E4224BD4D468412ACA8DF641779", 13, "UE5ReleaseStream"},
        {"697DD581E64F41ABAA4A51ECBEB7B628", 35, "UE5MainStream"},
        {"12F88B9F88754AFCA67CD90C383ABD29", 21, "RenderingObject"}};
    f.ctx.custom_versions = &versions;
    f.ctx.static_permutation = true;
    f.check(material, Bytes(4));
    versions[1].version = 36;
    f.check(material, Bytes(8));
    versions[0].version = 14;
    f.check(derived, Bytes(12));
    f.reject(derived, Bytes(8));
    f.ctx.static_permutation = false;
    f.check(derived, Bytes(8));
    f.reject(derived, Bytes(12));
    f.reject(material, Bytes{1,0,0,0, 0,0,0,0});
    f.ctx.static_permutation.reset();
    auto modern = f.check(material, Bytes(8));
    f.reject(material, edit(modern, "false", "true"));
    Bytes out{42};
    auto with_count = f.check(material, Bytes(12));
    require(!f.codecs.rewrite_tail(material, Bytes(8), with_count, f.ctx, out, f.error) && out == Bytes{42},
            "resource count cannot be added without a property edit");
    versions.clear();
    f.ctx.ue4_ver = 379;
    f.check(material, Bytes(8));
    Bytes old(50);
    old[16] = old[20] = old[32] = old[46] = 1;
    old[31] = 63;
    auto legacy = f.check(material, old);
    auto changed = old;
    changed[36] = 2;
    f.change(material, old, edit(legacy, "BlendMode = 0", "BlendMode = 2"), changed);
    old[0] = 1;
    f.reject(material, old);
}

void booleans() {
    Fixture f;
    require(f.codecs.load_schema_text(R"(
        TestFlag : CodecSchema {
            TargetClass = /Script/Test.Flag
            Enabled : CodecField { Wire = .Bool32 }
        }
    )", f.error), f.error);
    constexpr auto flag = "/Script/Test.Flag";
    f.check(flag, Bytes(4));
    auto enabled = f.check(flag, Bytes{1,0,0,0});
    f.reject(flag, Bytes{2,0,0,0});
    f.reject(flag, Bytes{1,0,0,1});
    f.reject(flag, edit(enabled, "true", "2"));
    f.reject(flag, edit(enabled, "true", "-1"));
}

void numeric_limits() {
    Fixture f;
    require(f.codecs.load_schema_text(R"(
        Limits : CodecSchema {
            TargetClass = /Script/Test.Limits
            Bits : CodecField { Wire = .UInt64Property }
            Single : CodecField { Wire = .FloatProperty }
            Wide : CodecField { Wire = .DoubleProperty }
        }
    )", f.error), f.error);
    constexpr auto target = "/Script/Test.Limits";
    Bytes bytes(8, 255);
    bytes.resize(20);
    bytes[11] = bytes[19] = 128;
    const auto model = f.check(target, bytes);
    f.reject(target, edit(model, "18446744073709551615", "18446744073709551616"));
    f.reject(target, edit(model, "\"-0.0\"", "1.0e50"));
    f.reject(target, edit(model, "\"-0.0\"", "1.0e-60"));
    bytes[10] = 128; bytes[11] = 127;
    f.reject(target, bytes);
}

void opaque_fields() {
    Fixture f;
    require(f.codecs.load_schema_text(R"(
        WithBlob : CodecSchema {
            TargetClass = /Script/Test.WithBlob
            Count : CodecField { Wire = .IntProperty }
            Raw : CodecField { Wire = .Bytes }
            Blocks : CodecField { Wire = .ArrayProperty, Element { Wire = .Bytes } }
        }
    )", f.error), f.error);
    constexpr auto target = "/Script/Test.WithBlob";
    Bytes bytes{1,0,0,0, 2,0,0,0, 0x11,0x22, 1,0,0,0, 1,0,0,0, 0x33};
    const auto model = f.check(target, bytes);
    const auto changed = edit(model, "Count = 1", "Count = 2");
    auto expected = bytes;
    expected.front() = 2;
    f.change(target, bytes, changed, expected);
    for (const auto* old : {"\"1122\"", "\"33\""}) {
        Bytes output{42};
        require(!f.codecs.rewrite_tail(target, bytes, edit(changed, old, "\"44\""), f.ctx, output, f.error) &&
                output == Bytes{42}, "opaque field must not change with its sibling");
    }
}

void statuses() {
    Fixture f;
    PackageData pkg;
    ExportEntry exp;
    using Status = TailReadResult::Status;
    auto status = [&](const Bytes& bytes) { return f.codecs.read_export_tail(pkg, exp, bytes).status; };
    require(status({}) == Status::Empty && status(Bytes(4)) == Status::GuidOnly &&
            status(Bytes(5)) == Status::Unregistered, "unknown class tail status");
    pkg.imports = {{"", "Package", 0, "/Script/Engine", "", false}, {"", "Class", -1, "BlendSpace1D", "", false}};
    exp.class_index = -2;
    require(status(Bytes(4)) == Status::GuidOnly && status(Bytes(5)) == Status::Rejected &&
            status(Bytes(20)) == Status::Decoded, "registered class tail status");
}
}  // namespace

int main() {
    names();
    animations();
    materials();
    booleans();
    numeric_limits();
    opaque_fields();
    statuses();
}
