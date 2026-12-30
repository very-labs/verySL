#include "vsl/ext/ue_asset/physics_codec.hpp"
#include "vsl/ext/ue_asset/custom_versions.hpp"
#include "vsl/ext/ue_asset/package.hpp"
#include "vsl/ext/ue_asset/tagged_props.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"

#include <cstdlib>
#include <initializer_list>
#include <iostream>
#include <span>
#include <string>
#include <utility>
#include <vector>

using namespace vsl;
using namespace vsl::ext::ue_asset;

namespace {

using Bytes = std::vector<u8>;
constexpr auto body = "/Script/Engine.BodySetup";
constexpr auto skeletal = "/Script/Engine.SkeletalBodySetup";
constexpr auto nav = "/Script/NavigationSystem.NavCollision";
constexpr auto asset = "/Script/Engine.PhysicsAsset";

void require(bool ok, const std::string& message) {
    if (ok) return;
    std::cerr << message << '\n';
    std::exit(1);
}

Bytes words(std::initializer_list<i32> values) {
    Bytes result;
    for (auto n : values) for (int shift = 0; shift < 32; shift += 8) result.push_back(u8(u32(n) >> shift));
    return result;
}

Model replace(const Model& m, const std::string& from, const std::string& to) {
    auto text = text::print_model(m);
    auto pos = text.find(from);
    require(pos != std::string::npos, "missing " + from + " in " + text);
    text.replace(pos, from.size(), to);
    auto parsed = text::parse_text(text);
    require(!parsed.diags.has_errors(), "bad test text: " + text);
    return std::move(parsed.model);
}

struct Fixture {
    CodecRegistry codecs;
    PackageData pkg;
    CodecVersionContext ctx;
    std::string error;

    Fixture() {
        register_physics_codecs(codecs);
        CodecDirectories dirs;
        dirs.additions = {VSL_UE_EXT_DIR "/profiles/built-in/serialization/codecs"};
        require(codecs.load_directories(dirs, error), error);
        ctx.package = &pkg;
        ctx.custom_versions = &pkg.summary.custom_versions;
    }

    Model roundtrip(const std::string& type, const Bytes& bytes) {
        Model m, verify;
        Bytes result;
        auto standalone = ctx;
        standalone.current_export = nullptr;
        require(codecs.decode_tail(type, bytes, ctx, m, error), type + ": " + error);
        require(codecs.encode_tail(type, m, standalone, result, error) && result == bytes, "standalone " + type);
        require(codecs.decode_tail(type, result, ctx, verify, error) && verify.structural_equals(m), "reread " + type);
        require(codecs.rewrite_tail(type, bytes, m, ctx, result, error) && result == bytes, "preserve " + type);
        require(physics_tail_allows_relocation(type.substr(type.find('.') + 1), bytes, ctx), "relocate " + type);
        return m;
    }

    void reject(const std::string& type, const Bytes& bytes) {
        Model m;
        require(!codecs.decode_tail(type, bytes, ctx, m, error), "accepted invalid " + type);
        require(!physics_tail_allows_relocation(type.substr(type.find('.') + 1), bytes, ctx), "relocated invalid " + type);
    }

    void reject_model(const std::string& type, const Model& m) {
        Bytes result{91};
        require(!codecs.encode_tail(type, m, ctx, result, error) && result == Bytes{91}, "encoded invalid " + type);
    }

    void reject_edit(const std::string& type, const Bytes& bytes, const Model& edited) {
        Bytes result{92};
        require(!codecs.rewrite_tail(type, bytes, edited, ctx, result, error) && result == Bytes{92}, "unsafe edit " + type);
    }
};

void setups() {
    Fixture f;
    auto bytes = words({0x12345678, 2, 3, 4, 0});
    auto m = f.roundtrip(body, bytes);
    f.roundtrip(skeletal, bytes);
    f.reject_edit(body, bytes, replace(m, "12345678", "12345679"));
    f.reject_model(body, replace(m, "12345678", "1234567G"));
    f.reject_model(body, replace(m, "false", "true"));
    f.reject(body, Bytes(20));
    f.reject(body, words({1, 2, 3, 4, 1}));
    f.reject(body, words({1, 2, 3, 4, -1}));
    f.reject(body, words({1, 2, 3, 4}));
    auto legacy = bytes;
    legacy.resize(24);
    f.reject(body, legacy);
    f.pkg.summary.custom_versions = {{resolve_custom_version_key("FortniteMainBranch"), 42, {}},
                                     {resolve_custom_version_key("FortniteReleaseBranch"), 0, {}}};
    f.reject(body, bytes);
    f.reject_model(body, m);
    auto old = f.roundtrip(body, legacy);
    f.reject_model(body, replace(old, "NumImplicits = 0", "NumImplicits = 1"));
    f.reject(body, words({1, 2, 3, 4, 0, 1}));
    f.pkg.summary.custom_versions.back().version = 1;
    f.reject(body, legacy);
    f.roundtrip(body, bytes);
    f.pkg.summary.custom_versions.front().version = 41;
    f.pkg.summary.custom_versions.back().version = 0;
    f.roundtrip(body, bytes);
    f.ctx.flags = 0x200;
    f.reject(body, bytes);
    f.ctx.flags = 0;
    f.ctx.ue4_ver = 213;
    f.reject(body, bytes);
}

void navigation() {
    Fixture f;
    f.pkg.imports.resize(2);
    f.pkg.imports[0].class_name = "Class";
    f.pkg.imports[0].object_name = "NavArea_Default";
    f.pkg.imports[0].outer_index = -2;
    f.pkg.imports[1].object_name = "/Script/NavigationSystem";
    const auto bytes = words({-1573391817, 4, 0, 0, 0, 0, 0, -1});
    auto m = f.roundtrip(nav, bytes);
    f.reject_edit(nav, bytes, replace(m, "AreaClass = -1", "AreaClass = 0"));
    f.reject_model(nav, replace(m, "AreaClass = -1", "AreaClass = -2"));
    f.reject_model(nav, replace(m, "Version = 4", "Version = 5"));
    f.reject_model(nav, replace(m, "DummyGuid", "UnexpectedGuid"));
    for (int v : {2, 3}) f.roundtrip(nav, words({-1573391817, v, 0, 0, 0, 0, 0, 0}));
    for (auto [offset, value] : {std::pair{0, 0}, {4, 1}, {4, 5}, {8, 1}, {24, 1}, {24, 2}, {28, 252}}) {
        auto bad = bytes;
        bad[offset] = u8(value);
        f.reject(nav, bad);
    }
    auto bad = bytes;
    bad.push_back(0);
    f.reject(nav, bad);
    bad.resize(31);
    f.reject(nav, bad);
    f.reject(nav, words({-1573391817, 4, 0, 0, 0, 0, 0, 1}));
    f.pkg.imports[0].class_name = "Object";
    f.reject(nav, bytes);
}

void pairs() {
    Fixture f;
    const auto src = words({2, 0, 1, 0, 1, 2, 0});
    const auto dst = words({2, 0, 2, 0, 1, 2, 0});
    auto before = f.roundtrip(asset, src);
    auto after = f.roundtrip(asset, dst);
    f.reject_edit(asset, src, after);
    f.reject(asset, words({-1}));
    f.reject(asset, words({1, 1, 1, 0}));
    f.reject(asset, words({1, 2, 1, 0}));
    f.reject(asset, words({1, 0, 1, 2}));
    f.reject(asset, words({1, -1, 1, 0}));
    f.reject(asset, words({2, 0, 1, 0, 0, 1, 1}));
    f.reject(asset, words({2, 0, 1, 0}));
    f.reject(asset, words({0, 0}));
    f.reject_model(asset, replace(before, "BodyB = 1", "BodyB = 2147483648"));
    f.reject_model(asset, replace(before, "BodyA = 0", "BodyA = 1"));
    f.reject_model(asset, replace(before, "Value = false", "Value = 1"));
    auto& p = f.pkg;
    p.imports.resize(3);
    p.imports[0].object_name = "/Script/Engine";
    p.imports[1].object_name = "PhysicsAsset";
    p.imports[2].object_name = "SkeletalBodySetup";
    p.imports[1].outer_index = p.imports[2].outer_index = -1;
    p.exports.resize(4);
    for (auto& e : p.exports) { e.class_index = -3; e.outer_index = 1; }
    auto& e = p.exports[0];
    e.class_index = -2;
    e.outer_index = 0;
    p.names = {"None", "SkeletalBodySetups", "ArrayProperty", "ObjectProperty"};
    PropertyWriteSpec prop;
    prop.name = "SkeletalBodySetups";
    prop.type_nodes = {{"ArrayProperty", 1}, {"ObjectProperty", 0}};
    prop.payload = words({3, 2, 3, 4});
    require(encode_struct_property_payload(p, std::span(&prop, 1), e.raw_tail, f.error), f.error);
    e.raw_tail.insert(e.raw_tail.begin(), 0);
    e.raw_tail.resize(e.raw_tail.size() + 4);
    e.raw_tail.insert(e.raw_tail.end(), src.begin(), src.end());
    f.ctx.current_export = &e;
    f.roundtrip(asset, src);
    f.reject(asset, words({1, 0, 3, 0}));
    f.reject_edit(asset, src, replace(before, "false", "true"));
    f.reject_edit(asset, src, f.roundtrip(asset, words({0})));
    Bytes output, restored;
    require(f.codecs.rewrite_tail(asset, src, after, f.ctx, output, f.error) && output == dst, "pair edit");
    require(f.codecs.rewrite_tail(asset, output, before, f.ctx, restored, f.error) && restored == src, "restore");
    p.exports[1].outer_index = 2;
    f.reject(asset, src);
    f.reject_edit(asset, src, after);
    p.exports[1].outer_index = 1;
    p.exports[1].class_index = -2;
    f.reject(asset, src);
}

}

int main() {
    setups();
    navigation();
    pairs();
}
