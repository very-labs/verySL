#include "vsl/ext/ue_asset/landscape_codec.hpp"
#include "vsl/ext/ue_asset/package.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace vsl;
using namespace vsl::ext::ue_asset;

namespace {
using Bytes = std::vector<u8>;
constexpr auto component = "/Script/Landscape.LandscapeComponent";
constexpr auto collision = "/Script/Landscape.LandscapeHeightfieldCollisionComponent";

void require(bool ok, std::string_view message) {
    if (ok) return;
    std::cerr << message << '\n';
    std::exit(1);
}

template<class T>
Bytes changed(Bytes bytes, size_t offset, T value) {
    require(offset + sizeof(T) <= bytes.size(), "bad fixture offset");
    std::memcpy(bytes.data() + offset, &value, sizeof(T));
    return bytes;
}

Model replace(const Model& model, std::string_view from, std::string_view to) {
    auto text = text::print_model(model);
    auto at = text.find(from);
    require(at != std::string::npos, from);
    text.replace(at, from.size(), to);
    auto result = text::parse_text(text);
    require(!result.diags.has_errors(), "bad edit");
    return std::move(result.model);
}

struct Fixture {
    CodecRegistry codecs;
    PackageData pkg;
    CodecVersionContext ctx;
    std::string error;

    Fixture() {
        register_landscape_codecs(codecs);
        std::ifstream stream(std::string(VSL_UE_EXT_DIR) + "/profiles/built-in/serialization/codecs/landscape.vsl");
        const std::string schema{std::istreambuf_iterator<char>(stream), {}};
        require(codecs.load_schema_text(schema, error), error);
        pkg.summary.custom_versions = {
            {"601D1886AC644F84AA16D3DE0DEAC7D6", 116, "FortniteMainBranch"},
            {"E70863686B234C5884391B7016265E91", 4, "FortniteReleaseBranch"},
            {"12F88B9F88754AFCA67CD90C383ABD29", 9, "RenderingObject"},
            {"23AFE18E4CE14E588D61C252B953BEB7", 11, "Landscape"}};
        pkg.exports.resize(1);
        ctx = TailReadResult{}.context(pkg, pkg.exports.front());
    }

    Model exact(const char* type, const Bytes& bytes) {
        Model model, verify;
        Bytes encoded;
        require(codecs.decode_tail(type, bytes, ctx, model, error), error);
        auto standalone = ctx;
        standalone.current_export = nullptr;
        require(codecs.encode_tail(type, model, standalone, encoded, error) && encoded == bytes, "independent encode");
        require(codecs.decode_tail(type, encoded, ctx, verify, error) && model.structural_equals(verify), "reread");
        encoded.clear();
        require(codecs.rewrite_tail(type, bytes, model, ctx, encoded, error) && encoded == bytes, "no-op");
        return model;
    }

    void reject(const char* type, const Bytes& bytes) {
        Model model;
        require(!codecs.decode_tail(type, bytes, ctx, model, error), "bad layout accepted");
        if (type == std::string_view(collision))
            require(!landscape_collision_tail_allows_relocation(bytes, ctx), "unsafe relocation");
    }

    void reject_edit(const char* type, const Bytes& bytes, const Model& edited, bool invalid = false) {
        Bytes out{9};
        require(!codecs.rewrite_tail(type, bytes, edited, ctx, out, error) && out == Bytes{9}, "cache edited");
        if (invalid) require(!codecs.encode_tail(type, edited, ctx, out, error) && out == Bytes{9}, "invalid model");
    }
};

void grass_cache() {
    Fixture f;
    auto bytes = changed(Bytes(28), 4, UINT32_MAX);
    auto m = f.exact(component, bytes);
    f.reject_edit(component, bytes, replace(m, "4294967295", "42"));
    f.reject_edit(component, bytes, replace(m, "4294967295", "4294967296"), true);
    f.reject_edit(component, bytes, replace(m, "HeightMipCount", "ExtraCount"), true);
    f.exact(component, changed(bytes, 12, -1));
    for (size_t i : {8, 12, 16, 20, 24}) f.reject(component, changed(bytes, i, 1));
    f.pkg.exports.front().object_flags = 0x10;
    f.reject(component, bytes);
    f.pkg.exports.front().object_flags = 0;
    auto& versions = f.pkg.summary.custom_versions;
    versions[0].version = 115;
    f.reject(component, bytes);
    f.ctx.ue5_ver = 1004;
    f.exact(component, Bytes(60));
    f.reject(component, changed(Bytes(60), 8, 1));
    f.ctx.ue5_ver = 1003;
    f.reject(component, Bytes(60));
    f.exact(component, Bytes(44));
    versions[1].version = 3;
    f.exact(component, Bytes(40));
    versions[2].version = 8;
    f.reject(component, Bytes(40));
    versions[2].version = 9;
    versions[3].version = 4;
    f.reject(component, Bytes(40));
    versions[3].version = 11;
    versions[0].version = 53;
    f.reject(component, Bytes(40));
}

void collision_headers() {
    Fixture f;
    Bytes bytes{0,0,0,0, 0,0,0,0,
                1,0,4,0, 4,0,0,0, 8,0,0,0, 16,0,0,0,0,0,0,0,
                1,0,0,0, 4,0,0,0, 4,0,0,0, 24,0,0,0,0,0,0,0,
                1,0,4,0, 4,0,0,0, 4,0,0,0, 28,0,0,0,0,0,0,0};
    auto m = f.exact(collision, bytes);
    f.reject_edit(collision, bytes, replace(m, "16", "15"));
    f.reject_edit(collision, bytes, replace(m, "16", "-1"), true);
    require(landscape_collision_tail_allows_relocation(bytes, f.ctx, 32), "valid bulk range");
    require(!landscape_collision_tail_allows_relocation(bytes, f.ctx, 31), "truncated bulk region");
    f.reject(collision, changed(bytes, 0, -1));
    f.reject(collision, changed(bytes, 4, 1));
    f.reject(collision, changed(bytes, 8, 0x10001));
    f.reject(collision, changed(bytes, 28, 0));
    f.reject(collision, changed(bytes, 48, 0x2001));
    f.reject(collision, changed(bytes, 12, INT32_MAX));
    f.reject(collision, changed(bytes, 16, 4));
    f.reject(collision, changed(bytes, 20, i64(-1)));
    f.reject(collision, changed(bytes, 40, i64(23)));
    f.reject(collision, changed(bytes, 60, i64(INT64_MAX)));
    f.reject(collision, changed(changed(bytes, 32, 3), 36, 3));
    f.reject(collision, changed(bytes, 52, -1));
    for (u32 flag : {0x200u, 0x80000000u}) {
        f.ctx.flags = flag;
        f.reject(collision, bytes);
    }
    f.ctx.flags = 0;
    bytes.push_back(0);
    f.reject(collision, bytes);
    bytes.resize(67);
    f.reject(collision, bytes);
    bytes.resize(68);
    f.pkg.summary.custom_versions[0].version = 36;
    f.reject(collision, bytes);
}
}

int main() {
    grass_cache();
    collision_headers();
}
