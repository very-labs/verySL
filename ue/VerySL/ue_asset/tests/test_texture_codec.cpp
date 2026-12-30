#include "vsl/ext/ue_asset/codec_runtime.hpp"
#include "vsl/ext/ue_asset/package.hpp"
#include "vsl/ext/ue_asset/texture_codec.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"

#include <cstddef>
#include <cstdlib>
#include <iostream>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace vsl;
using namespace vsl::ext::ue_asset;

namespace {

using Bytes = std::vector<u8>;
constexpr auto texture = "/Script/Engine.Texture2D";

void require(bool ok, std::string_view message) {
    if (ok) return;
    std::cerr << message << '\n';
    std::exit(1);
}

Model replace(const Model& m, const std::string& from, const std::string& to) {
    auto src = text::print_model(m);
    const auto pos = src.find(from);
    require(pos != std::string::npos, src);
    src.replace(pos, from.size(), to);
    auto parsed = text::parse_text(src);
    require(!parsed.diags.has_errors(), src);
    return std::move(parsed.model);
}

struct Fixture {
    CodecRegistry registry;
    CodecVersionContext ctx;
    std::vector<CustomVersionEntry> versions{{"697DD581E64F41ABAA4A51ECBEB7B628", 42, "UE5MainStream"}};
    std::string err;

    Fixture() {
        CodecDirectories dirs;
        dirs.additions = {std::string(VSL_UE_EXT_DIR) + "/profiles/built-in/serialization/codecs"};
        require(registry.load_directories(dirs, err), err);
        ctx.custom_versions = &versions;
    }

    Model roundtrip(const Bytes& input, const char* type = texture) {
        Model m, reread;
        Bytes out;
        require(registry.decode_tail(type, input, ctx, m, err), err);
        require(registry.encode_tail(type, m, ctx, out, err) && out == input, "standalone encode mismatch");
        require(registry.decode_tail(type, out, ctx, reread, err) && reread.structural_equals(m), "reread mismatch");
        out.clear();
        require(registry.rewrite_tail(type, input, m, ctx, out, err) && out == input, "unchanged rewrite mismatch");
        return m;
    }

    void reject(const Bytes& input) {
        Model m;
        require(!registry.decode_tail(texture, input, ctx, m, err), "accepted malformed texture");
        require(!texture_tail_allows_relocation(input, ctx), "relocated malformed texture");
    }

    void reject_model(const Model& edited) {
        Bytes out{42};
        require(!registry.encode_tail(texture, edited, ctx, out, err) && out == Bytes{42}, "encoded invalid descriptor");
    }

    void reject_edit(const Bytes& input, const Model& edited) {
        Bytes out{42};
        require(!registry.rewrite_tail(texture, input, edited, ctx, out, err) && out == Bytes{42}, "modified bulk reference");
        ExportEntry exp;
        exp.raw_tail = input;
        ctx.current_export = &exp;
        reject_model(edited);
        ctx.current_export = nullptr;
    }
};

void editor_bulk() {
    Fixture f;
    Bytes input(56);
    input[3] = 2;
    for (u8 i = 0; i < 36; ++i) input[6 + i] = i;
    input[42] = 75;
    f.versions[0].version = 118;
    require(texture_tail_allows_relocation(input, f.ctx), "blocked trailer references");
    RealPackageLayout layout;
    layout.has_trailer = true;
    layout.file_size = 200;
    layout.trailer.payload_segment_offset = 100;
    layout.trailer.payloads_data_length = 100;
    auto& rec = layout.trailer.payloads.emplace_back();
    rec.id_hex = bytes_to_hex(std::span(input).subspan(22, 20));
    rec.compressed_size = 100;
    rec.raw_size = 75;
    rec.offset_in_file = 0;
    require(texture_tail_allows_relocation(input, f.ctx, &layout), "valid local texture reference");
    rec.access_mode = 1;
    require(!texture_tail_allows_relocation(input, f.ctx, &layout), "external texture source");
    rec.access_mode = 0;
    ++rec.raw_size;
    require(!texture_tail_allows_relocation(input, f.ctx, &layout), "texture payload size mismatch");
    for (auto type : {"/Script/Engine.TextureCube", "/Script/Engine.Texture2DArray", "/Script/Engine.TextureCubeArray",
                      "/Script/Engine.VolumeTexture"}) f.roundtrip(input, type);
    const auto m = f.roundtrip(input);
    f.reject_edit(input, replace(m, "PayloadSize = 75", "PayloadSize = 76"));
    f.reject_edit(input, replace(m, "03020100", "03020101"));
    f.reject_edit(input, replace(m, "10111213", "10111214"));
    f.reject_model(replace(m, "03020100", "0"));
    f.reject_model(replace(m, "10111213", "1011121Z"));
    f.reject_model(replace(m, "PayloadSize = 75", "PayloadSize = -1"));
    f.reject_model(replace(m, "PayloadSize = 75", "PayloadSize = 75, Extra = 1"));
    f.reject_model(replace(m, "false", "true"));
    for (size_t n = 0; n < input.size(); ++n) f.reject(Bytes(input.begin(), input.begin() + n));
    for (size_t pos : {0, 1, 2, 3, 4, 5, 49, 50, 51, 52, 55}) {
        auto bad = input;
        bad[pos] = 255;
        f.reject(bad);
    }
    input.push_back(0);
    f.reject(input);
    input.resize(64);
    f.reject(input);
    input[3] = 0;
    input[2] = 64;
    input[50] = 91;
    f.versions[0].version = 42;
    const auto offset = f.roundtrip(input);
    require(!texture_tail_allows_relocation(input, f.ctx), "relocated absolute offset");
    f.reject_edit(input, replace(offset, "OffsetInFile = 91", "OffsetInFile = 92"));
    f.versions[0].version = 41;
    f.reject(input);
}

void legacy_bulk() {
    Fixture f;
    Bytes input(28);
    input[2] = 3;
    input[6] = 200;
    input[10] = 84;
    f.reject(input);
    f.versions[0].version = 41;
    const auto m = f.roundtrip(input);
    require(texture_tail_allows_relocation(input, f.ctx), "blocked relative bulk offset");
    RealPackageLayout layout;
    layout.has_bulk_data_start = true;
    layout.bulk_data_start_offset = 200;
    layout.file_size = 284;
    require(texture_tail_allows_relocation(input, f.ctx, &layout), "bounded texture bulk offset");
    --layout.file_size;
    require(!texture_tail_allows_relocation(input, f.ctx, &layout), "truncated texture bulk data");
    input[4] = 1;
    f.reject(input);
    input[4] = 0;
    f.reject_edit(input, replace(m, "SizeOnDisk = 84", "SizeOnDisk = 85"));
    f.reject_model(replace(m, "ElementCount = 200", "ElementCount = 2147483648"));
    f.ctx.custom_versions = nullptr;
    f.ctx.ue5_ver = 0;
    f.ctx.ue4_ver = 449;
    f.roundtrip(input);
    input[2] = 1;
    f.reject(input);
    input[10] = 200;
    f.roundtrip(input);
    input[2] = 0;
    f.reject(input);
    input.assign(36, 0);
    input[2] = 1;
    input[3] = 32;
    input[10] = input[18] = 1;
    f.roundtrip(input);
    input[29] = 255;
    f.reject(input);
}

}

int main() {
    editor_bulk();
    legacy_bulk();
    Fixture f;
    f.registry.set_super_resolver([](std::string_view name) { return name == texture ? "" : texture; });
    require(!f.registry.find_for_class("/Script/Engine.LightMapTexture2D"), "matched derived class");
}
