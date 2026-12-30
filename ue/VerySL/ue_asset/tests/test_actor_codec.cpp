#include "vsl/ext/ue_asset/codec_runtime.hpp"
#include "vsl/ext/ue_asset/package.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"

#include <cstddef>
#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace vsl;
using namespace vsl::ext::ue_asset;

namespace {
using Bytes = std::vector<u8>;
constexpr auto actor = "/Script/Engine.Actor";
constexpr auto mesh_actor = "/Script/Engine.StaticMeshActor";
constexpr auto scene = "/Script/Engine.SceneComponent";
constexpr auto mesh = "/Script/Engine.StaticMeshComponent";

void require(bool ok, const std::string& message) {
    if (ok) return;
    std::cerr << message << '\n';
    std::exit(1);
}

Model edit(const Model& m, const std::string& from, const std::string& to) {
    auto src = text::print_model(m);
    const auto at = src.find(from);
    require(at != std::string::npos, "missing " + from + " in " + src);
    src.replace(at, from.size(), to);
    auto parsed = text::parse_text(src);
    require(!parsed.diags.has_errors(), "invalid test edit: " + src);
    return std::move(parsed.model);
}

struct Fixture {
    CodecRegistry registry;
    PackageData package;
    CodecVersionContext ctx;
    std::string error;

    Fixture() {
        CodecDirectories dirs;
        dirs.additions = {std::string(VSL_UE_EXT_DIR) + "/profiles/built-in/serialization/codecs"};
        require(registry.load_directories(dirs, error), error);
        package.names = {"None", "RelativeLocation"};
        package.imports.resize(1);
        package.exports.resize(1);
        package.summary.custom_versions = {
            {"59DA5D5212324948B878597870B8E98B", 4, "UE5SpecialProjectStream"},
            {"E70863686B234C5884391B7016265E91", 4, "FortniteReleaseBranch"},
            {"601D1886AC644F84AA16D3DE0DEAC7D6", 166, "FortniteMainBranch"},
            {"12F88B9F88754AFCA67CD90C383ABD29", 9, "RenderingObject"}};
        ctx.package = &package;
        ctx.custom_versions = &package.summary.custom_versions;
    }

    Model roundtrip(const char* type, const Bytes& bytes) {
        Model m, check;
        Bytes out;
        require(registry.decode_tail(type, bytes, ctx, m, error), error);
        require(registry.encode_tail(type, m, ctx, out, error) && out == bytes, "standalone encode: " + error);
        require(registry.decode_tail(type, out, ctx, check, error) && check.structural_equals(m), "reread");
        out.clear();
        require(registry.rewrite_tail(type, bytes, m, ctx, out, error) && out == bytes, "no-op rewrite");
        return m;
    }

    void reject(const char* type, const Bytes& bytes) {
        Model m;
        require(!registry.decode_tail(type, bytes, ctx, m, error), std::string("accepted ") + type);
    }

    void reject_model(const char* type, const Model& m) {
        Bytes out{42};
        require(!registry.encode_tail(type, m, ctx, out, error) && out == Bytes{42}, "invalid encode");
    }
};

void actor_layout() {
    Fixture f;
    f.registry.set_super_resolver([](std::string_view type) { return type.ends_with("Component") ? mesh : actor; });
    require(!f.registry.find_for_class("/Script/Engine.UnknownActor") &&
            !f.registry.find_for_class("/Script/Engine.InstancedStaticMeshComponent"), "unsafe inherited match");
    const Bytes flag(4);
    f.roundtrip(actor, flag);
    const auto model = f.roundtrip(mesh_actor, flag);
    f.package.imports.resize(2);
    f.package.imports[0].object_name = "StaticMeshActor";
    f.package.imports[0].outer_index = -2;
    f.package.imports[1].object_name = "/Script/Engine";
    auto& exp = f.package.exports.front();
    exp.class_index = -1;
    Bytes prefixed(24);
    prefixed[0] = 1;
    prefixed[4] = 42;
    Model dispatched;
    const auto r = f.registry.read_export_tail(f.package, exp, prefixed, &dispatched);
    require(r.status == TailReadResult::Status::Decoded && r.target == mesh_actor &&
            model.structural_equals(dispatched), "GUID-prefixed native dispatch");
    f.package.imports[0].object_name = "UnknownActor";
    require(f.registry.read_export_tail(f.package, exp, prefixed).status == TailReadResult::Status::Unregistered,
            "child actor matched base schema");
    f.reject_model(mesh_actor, edit(model, "false", "true"));
    f.reject(mesh_actor, {1, 0, 0, 0});
    f.reject(actor, Bytes(5));
    f.ctx.flags = 0x200;
    f.reject(actor, flag);
    f.ctx.flags = 0;
    f.package.summary.custom_versions[0].version = 3;
    f.reject(mesh_actor, flag);
    f.reject_model(mesh_actor, model);
}

void component_layout() {
    Fixture f;
    Bytes input{1,0,0,0, 255,255,255,255, 1,0,0,0, 2,0,0,0};
    input.resize(32);
    const auto refs = f.roundtrip(scene, input);
    f.reject_model(scene, edit(refs, "-1", "-2"));
    f.reject_model(scene, edit(refs, "-1", "2"));
    f.reject_model(scene, edit(refs, "MemberNameIndex = 1", "MemberNameIndex = 2"));
    f.reject_model(scene, edit(refs, "MemberNameNumber = 2", "MemberNameNumber = -1"));
    f.reject_model(scene, edit(refs, "MemberNameNumber", "UnknownMember"));
    auto bad = input;
    bad[4] = 254;
    f.reject(scene, bad);
    bad = input;
    bad[8] = 2;
    f.reject(scene, bad);
    f.ctx.package = nullptr;
    f.reject(scene, input);
    f.ctx.package = &f.package;
    input.insert(input.end(), {1,0,0,0, 0,0, 4,3,2,1});
    input.resize(63);
    const auto model = f.roundtrip(mesh, input);
    f.roundtrip("/Script/Engine.SplineMeshComponent", input);
    f.reject_model(mesh, edit(model, "01020304", "0102030Z"));
    Bytes out{42};
    for (const auto& changed : {edit(model, "01020304", "01020305"), edit(model, "-1", "1")}) {
        require(!f.registry.rewrite_tail(mesh, input, changed, f.ctx, out, f.error) && out == Bytes{42},
                "changed lighting or member reference");
    }
    for (size_t at : {0, 32, 36, 37, 54, 55, 59}) {
        bad = input;
        bad[at] = 9;
        f.reject(mesh, bad);
    }
    for (size_t length = 0; length < input.size(); ++length)
        f.reject(mesh, Bytes(input.begin(), input.begin() + length));
    auto& versions = f.package.summary.custom_versions;
    versions[2].version = 165;
    f.reject(mesh, input);
    f.roundtrip(mesh, Bytes(8));
    versions[1].version = 3;
    f.reject(scene, Bytes(4));
    f.roundtrip(mesh, Bytes(4));
    versions[3].version = 8;
    f.reject(mesh, Bytes(4));
}
}

int main() {
    actor_layout();
    component_layout();
}
