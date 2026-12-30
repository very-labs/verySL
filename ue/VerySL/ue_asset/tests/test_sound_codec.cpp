#include "vsl/ext/ue_asset/package.hpp"
#include "vsl/ext/ue_asset/sound_codec.hpp"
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
constexpr auto wave = "/Script/Engine.SoundWave";

void require(bool ok, std::string_view message) {
    if (ok) return;
    std::cerr << message << '\n';
    std::exit(1);
}

struct Fixture {
    CodecRegistry codecs;
    CodecVersionContext ctx;
    std::vector<CustomVersionEntry> versions{
        {"CFFC743F43B04480939114DF171D2073", 37, "FrameworkObject"},
        {"697DD581E64F41ABAA4A51ECBEB7B628", 66, "UE5MainStream"}};
    std::string error;

    Fixture() {
        register_sound_codecs(codecs);
        CodecDirectories dirs;
        dirs.additions = {std::string(VSL_UE_EXT_DIR) + "/profiles/built-in/serialization/codecs"};
        require(codecs.load_directories(dirs, error), error);
        ctx.custom_versions = &versions;
    }

    Model roundtrip(const Bytes& tail) {
        Model decoded, reread;
        Bytes out;
        require(codecs.decode_tail(wave, tail, ctx, decoded, error), error);
        require(codecs.encode_tail(wave, decoded, ctx, out, error) && out == tail, "standalone mismatch");
        require(codecs.decode_tail(wave, out, ctx, reread, error) && decoded.structural_equals(reread), "reread mismatch");
        out.clear();
        require(codecs.rewrite_tail(wave, tail, decoded, ctx, out, error) && out == tail, "unchanged mismatch");
        return decoded;
    }

    void reject(const Bytes& tail) {
        Model decoded;
        require(!codecs.decode_tail(wave, tail, ctx, decoded, error), "decoded bad descriptor");
        require(!sound_tail_allows_relocation(tail, ctx), "relocated bad descriptor");
    }

    void reject_change(const Bytes& tail, const Model& decoded, const std::string& before, const std::string& after) {
        auto source = text::print_model(decoded);
        const auto pos = source.find(before);
        require(pos != std::string::npos, source);
        source.replace(pos, before.size(), after);
        auto edited = text::parse_text(source);
        require(!edited.diags.has_errors(), source);
        Bytes out{42};
        require(!codecs.rewrite_tail(wave, tail, edited.model, ctx, out, error) && out == Bytes{42}, "edited wave metadata");
        ExportEntry exp;
        exp.raw_tail = tail;
        ctx.current_export = &exp;
        require(!codecs.encode_tail(wave, edited.model, ctx, out, error) && out == Bytes{42}, "direct encode bypass");
        ctx.current_export = nullptr;
    }
};

void legacy() {
    Fixture f;
    Bytes tail(40);
    tail[4] = 1;
    tail[6] = 4;
    tail[8] = tail[12] = 100;
    tail[16] = 15;
    tail[24] = 1;
    f.reject(tail);
    f.versions[1].version = 65;
    auto model = f.roundtrip(tail);
    f.reject_change(tail, model, "BulkDataOffsetInFile = 15", "BulkDataOffsetInFile = 16");
    f.reject_change(tail, model, "00000001", "00000002");
    RealPackageLayout layout;
    layout.has_bulk_data_start = true;
    layout.bulk_data_start_offset = 1000;
    auto& exp = layout.exports.emplace_back();
    exp.serial_offset = 900;
    exp.serial_size = 100;
    require(sound_tail_allows_relocation(tail, f.ctx, &layout, 1115), "blocked relative offset");
    require(!sound_tail_allows_relocation(tail, f.ctx, &layout, 1114), "payload beyond file");
    exp.serial_size++;
    require(!sound_tail_allows_relocation(tail, f.ctx, &layout, 1115), "payload overlaps export");
    tail[6] = 1;
    f.roundtrip(tail);
    require(!sound_tail_allows_relocation(tail, f.ctx), "relocated NoOffsetFixUp");
    tail[6] = 0;
    tail[8]++;
    f.reject(tail);
    tail[4] = 3;
    tail[5] = 32;
    tail.insert(tail.begin() + 16, 4, 0);
    tail.insert(tail.begin() + 12, 4, 0);
    f.roundtrip(tail);
    tail[31] = 128;
    f.reject(tail);
    tail[31] = 0;
    f.versions[0].version = 11;
    f.reject(tail);
}

void editor_bulk() {
    Fixture f;
    Bytes tail(68);
    tail[5] = 2;
    f.roundtrip(tail);
    tail[44] = 75;
    f.reject(tail);
    for (u8 i = 8; i < 44; ++i) tail[i] = i;
    auto model = f.roundtrip(tail);
    f.reject_change(tail, model, "PayloadSize = 75", "PayloadSize = 76");
    f.reject_change(tail, model, "EditorBulkDataFlags = 512", "EditorBulkDataFlags = 528");
    f.reject_change(tail, model, "0B0A0908", "0B0A0907");
    f.reject_change(tail, model, "18191", "28191");
    for (size_t n = 0; n < tail.size(); ++n) f.reject(Bytes(tail.begin(), tail.begin() + n));
    for (size_t pos : {0, 2, 4, 5, 51}) {
        auto bad = tail;
        bad[pos] = 255;
        f.reject(bad);
    }
    PackageData pkg;
    f.ctx.package = &pkg;
    f.reject(tail);
    pkg.payload_ids = {bytes_to_hex(std::span<const u8>(tail).subspan(24, 20))};
    RealPackageLayout layout;
    layout.has_trailer = layout.has_payload_toc = true;
    layout.payload_toc_offset = layout.trailer.trailer_offset = 1000;
    layout.trailer.payload_segment_offset = 1100;
    layout.trailer.payloads_data_length = 120;
    auto& record = layout.trailer.payloads.emplace_back();
    record.id_hex = pkg.payload_ids.front();
    record.raw_size = 75;
    record.compressed_size = 100;
    record.offset_in_file = 20;
    auto safe = [&] { return sound_tail_allows_relocation(tail, f.ctx, &layout, 1220); };
    require(safe(), "blocked trailer");
    layout.payload_toc_offset++;
    require(!safe(), "wrong payload table");
    layout.payload_toc_offset--;
    record.raw_size++;
    require(!safe(), "wrong raw size");
    record.raw_size--;
    record.compressed_size++;
    require(!safe(), "payload exceeds segment");
    record.compressed_size--;
    record.access_mode = 1;
    require(!safe(), "external reference");
    record.access_mode = 0;
    pkg.payload_ids.push_back(record.id_hex);
    f.reject(tail);
    f.ctx.package = nullptr;
    tail[5] = 0;
    tail.insert(tail.begin() + 52, 8, 0);
    tail[52] = 88;
    model = f.roundtrip(tail);
    require(!sound_tail_allows_relocation(tail, f.ctx), "relocated absolute offset");
    f.reject_change(tail, model, "OffsetInFile = 88", "OffsetInFile = 89");
    f.versions[1].version = 124;
    f.reject(tail);
}

}

int main() {
    legacy();
    editor_bulk();
}
