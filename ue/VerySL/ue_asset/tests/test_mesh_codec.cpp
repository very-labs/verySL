#include "vsl/ext/ue_asset/mesh_codec.hpp"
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
constexpr auto mesh = "/Script/Engine.StaticMesh";
constexpr auto bulk = "/Script/Engine.StaticMeshDescriptionBulkData";
constexpr auto skeletal = "/Script/Engine.SkeletalMeshDescriptionBulkData";

void require(bool ok, std::string_view message) {
    if (ok) return;
    std::cerr << message << '\n';
    std::exit(1);
}

Model replace(const Model& model, const std::string& before, const std::string& after) {
    auto src = text::print_model(model);
    const auto pos = src.find(before);
    require(pos != std::string::npos, src);
    src.replace(pos, before.size(), after);
    auto result = text::parse_text(src);
    require(!result.diags.has_errors(), src);
    return std::move(result.model);
}

struct Fixture {
    CodecRegistry registry;
    CodecVersionContext ctx;
    std::vector<CustomVersionEntry> versions{
        {"697DD581E64F41ABAA4A51ECBEB7B628", 123, "UE5MainStream"},
        {"E4B068EDF49442E9A231DA0B2E46BB41", 40, "EditorObject"},
        {"9DFFBCD6494F0158E22112823C92A888", 11, "EnterpriseObject"},
        {"12F88B9F88754AFCA67CD90C383ABD29", 49, "RenderingObject"},
        {"601D1886AC644F84AA16D3DE0DEAC7D6", 196, "FortniteMainBranch"}};
    std::string error;

    Fixture() {
        register_mesh_codecs(registry);
        CodecDirectories dirs;
        dirs.additions = {std::string(VSL_UE_EXT_DIR) + "/profiles/built-in/serialization/codecs"};
        require(registry.load_directories(dirs, error), error);
        ctx.custom_versions = &versions;
    }

    Model roundtrip(const char* type, const Bytes& input) {
        Model model, reread;
        Bytes out;
        require(registry.decode_tail(type, input, ctx, model, error), error);
        require(registry.encode_tail(type, model, ctx, out, error) && out == input, "standalone encode mismatch");
        require(registry.decode_tail(type, out, ctx, reread, error) && model.structural_equals(reread), "reread mismatch");
        out.clear();
        require(registry.rewrite_tail(type, input, model, ctx, out, error) && out == input, "unchanged rewrite mismatch");
        return model;
    }

    void reject(const char* type, const Bytes& input) {
        Model model;
        require(!registry.decode_tail(type, input, ctx, model, error), "decoded invalid tail");
        require(!mesh_tail_allows_relocation(type, input, ctx), "relocated invalid tail");
    }

    void reject_edit(const char* type, const Bytes& input, const Model& edited) {
        Bytes out{42};
        require(!registry.rewrite_tail(type, input, edited, ctx, out, error) && out == Bytes{42}, "unsafe rewrite");
        ExportEntry e;
        e.raw_tail = input;
        ctx.current_export = &e;
        require(!registry.encode_tail(type, edited, ctx, out, error) && out == Bytes{42}, "unsafe direct encode");
        ctx.current_export = nullptr;
    }
};

void descriptions() {
    Fixture f;
    Bytes tail(68);
    tail[1] = 2;
    f.roundtrip(bulk, tail);
    tail[40] = 88;
    f.reject(bulk, tail);
    for (u8 i = 4; i < 40; ++i) tail[i] = i;
    tail[48] = 1;
    tail[64] = 1;
    auto original = f.roundtrip(bulk, tail);
    f.roundtrip(skeletal, tail);
    f.reject_edit(bulk, tail, replace(original, "PayloadSize = 88", "PayloadSize = 89"));
    f.reject_edit(bulk, tail, replace(original, "07060504", "07060503"));
    f.reject_edit(bulk, tail, replace(original, "14151617", "14151618"));
    f.reject_edit(bulk, tail, replace(original, "bGuidIsHash = true", "bGuidIsHash = false"));
    for (size_t n = 0; n < tail.size(); ++n) f.reject(bulk, Bytes(tail.begin(), tail.begin() + n));
    for (size_t pos : {0, 1, 47, 64}) {
        auto bad = tail;
        bad[pos] = 255;
        f.reject(bulk, bad);
    }
    PackageData pkg;
    f.ctx.package = &pkg;
    f.reject(bulk, tail);
    pkg.payload_ids.push_back(bytes_to_hex(std::span<const u8>(tail).subspan(20, 20)));
    RealPackageLayout layout;
    layout.has_trailer = true;
    layout.file_size = 120;
    layout.trailer.payloads_data_length = 120;
    auto& record = layout.trailer.payloads.emplace_back();
    record.id_hex = pkg.payload_ids.front();
    record.raw_size = 88;
    record.offset_in_file = 10;
    record.compressed_size = 110;
    require(mesh_tail_allows_relocation(bulk, tail, f.ctx, &layout), "blocked local trailer");
    record.compressed_size++;
    require(!mesh_tail_allows_relocation(bulk, tail, f.ctx, &layout), "payload out of bounds");
    record.compressed_size--;
    record.raw_size++;
    require(!mesh_tail_allows_relocation(bulk, tail, f.ctx, &layout), "payload size mismatch");
    record.raw_size--;
    record.access_mode = 1;
    require(!mesh_tail_allows_relocation(bulk, tail, f.ctx, &layout), "external reference");
    pkg.payload_ids.push_back(record.id_hex);
    f.reject(bulk, tail);
    f.ctx.package = nullptr;
    tail[1] = 0;
    tail[0] = 64;
    tail.insert(tail.begin() + 48, 8, 0);
    tail[48] = 75;
    f.versions[0].version = 41;
    original = f.roundtrip(bulk, tail);
    require(!mesh_tail_allows_relocation(bulk, tail, f.ctx), "relocated absolute offset");
    f.reject_edit(bulk, tail, replace(original, "OffsetInFile = 75", "OffsetInFile = 76"));
    f.versions[0].version = 40;
    f.reject(bulk, tail);
    tail.assign(40, 0);
    tail[0] = 3;
    tail[1] = 2;
    tail[4] = 100;
    tail[8] = 70;
    tail[12] = 12;
    original = f.roundtrip(bulk, tail);
    f.reject_edit(bulk, tail, replace(original, "BulkDataOffsetInFile = 12", "BulkDataOffsetInFile = 13"));
    require(mesh_tail_allows_relocation(bulk, tail, f.ctx), "blocked relative payload");
    RealPackageLayout legacy;
    legacy.has_bulk_data_start = true;
    legacy.total_header_size = 100;
    legacy.bulk_data_start_offset = 100;
    legacy.file_size = 182;
    require(mesh_tail_allows_relocation(bulk, tail, f.ctx, &legacy), "relative payload ends at EOF");
    --legacy.file_size;
    require(!mesh_tail_allows_relocation(bulk, tail, f.ctx, &legacy), "relative payload extends past EOF");
    --legacy.bulk_data_start_offset;
    require(!mesh_tail_allows_relocation(bulk, tail, f.ctx, &legacy), "relative payload starts in header");
    tail[2] = 1;
    f.reject(bulk, tail);
    tail[2] = 0;
    f.versions[2].version = 7;
    f.reject(bulk, tail);
    tail.resize(36);
    f.roundtrip(bulk, tail);
    f.versions[1].version = 28;
    tail.resize(20);
    f.roundtrip(bulk, tail);
    f.versions[0].version = 24;
    f.reject(bulk, tail);
}

void static_mesh() {
    Fixture f;
    Bytes tail(90);
    tail[38] = 1;
    tail[62] = 1;
    tail[72] = 128;
    tail[73] = 63;
    auto original = f.roundtrip(mesh, tail);
    require(mesh_tail_allows_relocation(mesh, tail, f.ctx), "blocked static mesh");
    for (size_t n = 0; n < tail.size(); ++n) f.reject(mesh, Bytes(tail.begin(), tail.begin() + n));
    for (size_t pos : {0, 1, 2, 30, 34, 38, 49, 62, 66, 73}) {
        auto bad = tail;
        bad[pos] = 255;
        f.reject(mesh, bad);
    }
    f.reject_edit(mesh, tail, replace(original, "BodySetup = 0", "BodySetup = 1"));
    f.reject_edit(mesh, tail, replace(original, "MaterialInterface = 0", "MaterialInterface = -1"));
    f.reject_edit(mesh, tail, replace(original, "MaterialSlotNameIndex = 0", "MaterialSlotNameIndex = 1"));
    f.reject_edit(mesh, tail, replace(original, "LocalUVDensity0 = 1.0", "LocalUVDensity0 = 2.0"));
    const auto enabled = replace(original, "bOverrideDensities = false", "bOverrideDensities = true");
    const auto edited = replace(enabled, "LocalUVDensity0 = 1.0", "LocalUVDensity0 = 2.0");
    Bytes out, restored;
    require(f.registry.rewrite_tail(mesh, tail, edited, f.ctx, out, f.error), f.error);
    auto expected = tail;
    expected[66] = 1;
    expected[72] = 0;
    expected[73] = 64;
    require(out == expected, "unexpected UV override bytes");
    require(f.registry.rewrite_tail(mesh, out, enabled, f.ctx, restored, f.error), f.error);
    require(f.registry.rewrite_tail(mesh, restored, original, f.ctx, out, f.error) && out == tail, "restore mismatch");
    f.versions[4].version = 195;
    f.reject(mesh, tail);
    tail.resize(86);
    f.roundtrip(mesh, tail);
    f.versions[3].version = 48;
    f.reject(mesh, tail);
    tail.insert(tail.begin() + 14, 8, 0);
    f.roundtrip(mesh, tail);
    f.versions[0].version = 24;
    f.reject(mesh, tail);
}

}

int main() {
    descriptions();
    static_mesh();
}
