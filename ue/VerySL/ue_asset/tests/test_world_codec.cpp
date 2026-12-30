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
constexpr auto world = "/Script/Engine.World";
constexpr auto partition = "/Script/Engine.WorldPartition";
constexpr auto cache = "/Script/PCG.PCGLandscapeCache";

void require(bool ok, const std::string& message) {
    if (ok) return;
    std::cerr << message << '\n';
    std::exit(1);
}

Model replace(const Model& m, const std::string& from, const std::string& to) {
    auto src = text::print_model(m);
    const auto pos = src.find(from);
    require(pos != std::string::npos, "missing " + from + " in " + src);
    src.replace(pos, from.size(), to);
    auto parsed = text::parse_text(src);
    require(!parsed.diags.has_errors(), "invalid test model");
    return std::move(parsed.model);
}

struct Fixture {
    CodecRegistry codecs;
    CodecVersionContext ctx;
    PackageData pkg;
    std::string error;

    Fixture() {
        CodecDirectories dirs;
        dirs.additions = {std::string(VSL_UE_EXT_DIR) + "/profiles/built-in/serialization/codecs"};
        require(codecs.load_directories(dirs, error), error);
        pkg.imports.resize(2);
        pkg.exports.resize(3);
        pkg.summary.custom_versions = {{"697DD581E64F41ABAA4A51ECBEB7B628", 74, "UE5MainStream"}};
        ctx.package = &pkg;
        ctx.custom_versions = &pkg.summary.custom_versions;
    }

    Model roundtrip(const char* type, const Bytes& input) {
        Model m, reread;
        Bytes output;
        require(codecs.decode_tail(type, input, ctx, m, error), error);
        require(codecs.encode_tail(type, m, ctx, output, error), error);
        require(input == output, std::string(type) + " independent encode mismatch");
        require(codecs.decode_tail(type, output, ctx, reread, error) && reread.structural_equals(m), "reread");
        return m;
    }

    void reject(const char* type, const Bytes& input) {
        Model m;
        require(!codecs.decode_tail(type, input, ctx, m, error), std::string(type) + " accepted invalid tail");
    }

    void reject_model(const char* type, const Model& m) {
        Bytes result{42};
        require(!codecs.encode_tail(type, m, ctx, result, error) && result == Bytes{42}, "encoded invalid model");
    }

    void reject_edit(const char* type, const Bytes& input, const Model& m) {
        Bytes result{42};
        require(!codecs.rewrite_tail(type, input, m, ctx, result, error) && result == Bytes{42}, "unsafe rewrite");
    }
};

void levels() {
    Fixture f;
    const Bytes input{1,0,0,0, 2,0,0,0, 255,255,255,255, 0,0,0,0, 1,0,0,0, 3,0,0,0};
    f.ctx.ue4_ver = 448;
    const auto m = f.roundtrip(world, input);
    f.reject_edit(world, input, replace(m, "PersistentLevel = 1", "PersistentLevel = 2"));
    f.reject_edit(world, input, replace(m, "-1", "-2"));
    f.reject_edit(world, input, replace(m, "3]", "2]"));
    f.reject_model(world, replace(m, "-1", "-3"));
    f.reject_model(world, replace(m, "-1", "2147483648"));
    f.reject_model(world, replace(m, "PersistentLevel = 1", "PersistentLevel = 4"));
    auto bad = input;
    bad[8] = 253;
    f.reject(world, bad);
    bad = input;
    bad[4] = 127;
    f.reject(world, bad);
    bad[7] = 128;
    f.reject(world, bad);
    bad = input;
    bad.pop_back();
    f.reject(world, bad);
    f.ctx.ue4_ver = 447;
    f.reject(world, input);
    f.reject_model(world, m);
}

void streaming() {
    Fixture f;
    const Bytes editor(4);
    const Bytes cooked{1,0,0,0, 2,0,0,0};
    const auto m = f.roundtrip(partition, editor);
    const auto c = f.roundtrip(partition, cooked);
    f.reject_edit(partition, editor, c);
    f.reject_edit(partition, cooked, replace(c, "StreamingPolicy = 2", "StreamingPolicy = 1"));
    f.reject_model(partition, replace(m, "false", "true"));
    f.reject_model(partition, replace(c, "true", "false"));
    f.reject_model(partition, replace(c, "StreamingPolicy = 2", "StreamingPolicy = 4"));
    f.reject(partition, {2,0,0,0});
    f.reject(partition, {1,0,0,0});
    f.reject(partition, {0,0,0,0, 1,0,0,0});
    f.pkg.summary.custom_versions.front().version = 73;
    f.reject(partition, editor);
    f.reject_model(partition, m);
    f.pkg.imports.front().object_name = "WorldPartition";
    f.pkg.imports.front().outer_index = -2;
    f.pkg.imports.back().object_name = "/Script/Engine";
    f.pkg.exports.front().class_index = -1;
    auto result = f.codecs.read_export_tail(f.pkg, f.pkg.exports.front(), editor);
    require(result.status == TailReadResult::Status::GuidOnly, "legacy partition has no native payload");
}

void landscape() {
    Fixture f;
    const auto m = f.roundtrip(cache, Bytes(4));
    f.reject(cache, {1,0,0,0});
    f.reject(cache, {255,255,255,255});
    f.reject(cache, Bytes(8));
    f.reject_model(cache, replace(m, "[ ]", "[1]"));
    f.reject_model(cache, replace(m, "[ ]", "{}"));
}

}

int main() {
    levels();
    streaming();
    landscape();
}
