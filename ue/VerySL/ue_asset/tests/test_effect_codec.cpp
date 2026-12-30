#include "vsl/ext/ue_asset/codec_runtime.hpp"
#include "vsl/ext/ue_asset/tagged_props.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"

#include <cstddef>
#include <cstdlib>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

using namespace vsl;
using namespace vsl::ext::ue_asset;

namespace {
constexpr auto niagara = "/Script/Niagara.NiagaraDataInterfaceTexture";
constexpr auto particle = "/Script/Engine.ParticleModuleRequired";
constexpr auto dataflow = "/Script/DataflowEngine.Dataflow";
using Bytes = std::vector<u8>;

void check(bool ok, const std::string& message) {
    if (ok) return;
    std::cerr << message << '\n';
    std::exit(1);
}

void word(Bytes& b, u32 n) {
    for (unsigned i = 0; i < 4; ++i) b.push_back(static_cast<u8>(n >> (8 * i)));
}

void guid(Bytes& b, u32 n) {
    word(b, n);
    b.insert(b.end(), 12, 0);
}

void identity(Bytes& b, u32 id, u32 number) {
    guid(b, id);
    word(b, 1);
    word(b, 0);
    word(b, 2);
    word(b, number);
}

Bytes graph_bytes(const PackageData& pkg, i32 branch, u8 value) {
    Bytes graph;
    guid(graph, 1);
    if (branch >= 236) guid(graph, 2);
    word(graph, 2);
    for (u32 i = 0; i < 2; ++i) {
        identity(graph, 3 + i, i);
        Bytes block;
        if (i == 0) {
            PropertyWriteSpec field;
            field.name = "Count";
            field.type_nodes = {{"IntProperty", 0}};
            word(field.payload, value);
            std::string error;
            check(encode_tagged_property(pkg, field, block, error), error);
        }
        block.insert(block.end(), 8, 0);
        word(block, 1 - i);
        if (i) word(block, 1);
        identity(block, 5 + i, i);
        if (branch >= 142) word(block, 0);
        if (branch >= 154) word(block, 1);
        if (!i) word(block, 0);
        word(graph, static_cast<u32>(block.size()));
        word(graph, 0);
        graph.insert(graph.end(), block.begin(), block.end());
    }
    word(graph, 1);
    for (auto id : {4, 3, 6, 5}) guid(graph, id);
    return graph;
}

struct Fixture {
    CodecRegistry codecs;
    PackageData pkg;
    CodecVersionContext ctx;
    std::string error;
    Fixture() {
        CodecDirectories dirs;
        dirs.additions = {std::string(VSL_UE_EXT_DIR) + "/profiles/built-in/serialization/codecs"};
        check(codecs.load_directories(dirs, error), error);
        pkg.names = {"None", "ExampleType", "ExampleName", "Count", "IntProperty"};
        pkg.summary.custom_versions = {{"FCF57AFA50764283B9A9E658FFA02D32", 39, "Niagara"},
            {"12F88B9F88754AFCA67CD90C383ABD29", 8, "RenderingObject"},
            {"697DD581E64F41ABAA4A51ECBEB7B628", 115, "UE5MainStream"},
            {"601D1886AC644F84AA16D3DE0DEAC7D6", 236, "FortniteMainBranch"}};
        ctx.package = &pkg;
        ctx.custom_versions = &pkg.summary.custom_versions;
    }
    void reject(const char* target, const Bytes& b) {
        Model m;
        check(!codecs.decode_tail(target, b, ctx, m, error), std::string(target) + " accepted invalid bytes");
    }
    Model decode(const char* target, const Bytes& b) {
        Model m;
        check(codecs.decode_tail(target, b, ctx, m, error), error);
        return m;
    }
    void roundtrip(const char* target, const Bytes& b) {
        const auto m = decode(target, b);
        Bytes out;
        check(codecs.encode_tail(target, m, ctx, out, error), error);
        check(out == b && decode(target, out).structural_equals(m), "independent roundtrip");
    }
};

Model edit(const Model& model, const std::string& from, const std::string& to) {
    auto text = text::print_model(model);
    auto at = text.find(from);
    check(at != std::string::npos, "missing field: " + from);
    text.replace(at, from.size(), to);
    auto parsed = text::parse_text(text);
    check(!parsed.diags.has_errors(), "invalid test model");
    return std::move(parsed.model);
}

void effects() {
    Fixture f;
    const Bytes empty(4);
    f.roundtrip(niagara, empty);
    f.roundtrip(particle, empty);
    f.roundtrip(particle, {1,0,0,0, 1,0,0,0, 0,0,128,63, 0,0,0,0});
    f.reject(particle, {2,0,0,0});
    f.reject(particle, {1,0,0,0, 1,0,0,0});
    f.reject(niagara, {1,0,0,0, 1});
    f.reject(niagara, {0,0,0});
    f.reject(niagara, {0,0,0,0, 0});
    Bytes out{77};
    auto changed = edit(f.decode(niagara, empty), "[", "[1");
    check(!f.codecs.encode_tail(niagara, changed, f.ctx, out, f.error) && out == Bytes{77}, "nonempty texture stream");
    f.pkg.summary.custom_versions[0].version = 38;
    f.pkg.summary.custom_versions[1].version = 7;
    f.reject(niagara, empty);
    f.reject(particle, empty);
}

void graphs() {
    Fixture f;
    for (i32 branch : {141, 142, 153, 154, 235, 236}) {
        f.pkg.summary.custom_versions[3].version = branch;
        const auto b = graph_bytes(f.pkg, branch, 17);
        const auto m = f.decode(dataflow, b);
        const auto text = text::print_model(m);
        check((text.find("AnyType") != std::string::npos) == (branch >= 142), "any-type version");
        check((text.find("Hidden") != std::string::npos) == (branch >= 154), "hidden-pin version");
        check((text.find("TopologyGuid") != std::string::npos) == (branch >= 236), "topology version");
        Bytes out{77};
        check(!f.codecs.encode_tail(dataflow, m, f.ctx, out, f.error) && out == Bytes{77}, "independent graph encoding");
        auto changed = edit(m, "Value = 17", "Value = 19");
        check(f.codecs.rewrite_tail(dataflow, b, changed, f.ctx, out, f.error), f.error);
        check(out == graph_bytes(f.pkg, branch, 19), "modified unrelated graph bytes");
        auto before = out;
        auto renamed = edit(changed, "ExampleName", "OtherName");
        check(!f.codecs.rewrite_tail(dataflow, b, renamed, f.ctx, out, f.error) && out == before, "graph rename");
    }
    const auto b = graph_bytes(f.pkg, 236, 17);
    for (size_t i = 0; i < b.size(); ++i) f.reject(dataflow, Bytes(b.begin(), b.begin() + i));
    auto repeated = b;
    repeated[b.size() - 68] = 2;
    repeated.insert(repeated.end(), b.end() - 64, b.end());
    f.reject(dataflow, repeated);
    auto extra = b;
    extra.push_back(0);
    f.reject(dataflow, extra);
    for (auto [at, value] : std::vector<std::pair<size_t, u8>>{{32, 255}, {52, 255}, {68, 1}, {72, 1},
            {b.size() - 164, 3}, {b.size() - 108, 5}, {b.size() - 72, 2}, {b.size() - 64, 3},
            {b.size() - 32, 5}, {b.size() - 16, 99}}) {
        auto bad = b;
        bad[at] = value;
        f.reject(dataflow, bad);
    }
    f.pkg.summary.package_flags = 0x2000;
    f.reject(dataflow, b);
    f.pkg.summary.package_flags = 0;
    f.pkg.summary.custom_versions[2].version = 114;
    f.reject(dataflow, b);
}
}

int main() {
    effects();
    graphs();
}
