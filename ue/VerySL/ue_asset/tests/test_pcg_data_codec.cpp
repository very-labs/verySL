#include "vsl/ext/ue_asset/codec_runtime.hpp"
#include "vsl/ext/ue_asset/package.hpp"
#include "vsl/ext/ue_asset/pcg_data_codec.hpp"
#include "vsl/ext/ue_asset/tagged_props.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace vsl;
using namespace vsl::ext::ue_asset;

namespace {
using Bytes = std::vector<u8>;
constexpr auto metadata = "/Script/PCG.PCGMetadata";
constexpr auto polygon = "/Script/PCG.PCGPolygon2DData";

void require(bool ok, std::string_view message) {
    if (ok) return;
    std::cerr << message << '\n';
    std::exit(1);
}

template<class T> void put(Bytes& out, T value) {
    const auto pos = out.size();
    out.resize(pos + sizeof(T));
    std::memcpy(out.data() + pos, &value, sizeof(T));
}

template<class T> Bytes changed(Bytes bytes, size_t at, T value) {
    require(at + sizeof(T) <= bytes.size(), "bad fixture offset");
    std::memcpy(bytes.data() + at, &value, sizeof(T));
    return bytes;
}

Model edit(const Model& m, std::string_view from, std::string_view to) {
    auto src = text::print_model(m);
    auto pos = src.find(from);
    require(pos != std::string::npos, from);
    src.replace(pos, from.size(), to);
    auto parsed = text::parse_text(src);
    require(!parsed.diags.has_errors(), "invalid fixture edit");
    return std::move(parsed.model);
}

struct Fixture {
    CodecRegistry registry;
    PackageData pkg;
    CodecVersionContext ctx;
    std::string error;

    Fixture() {
        register_pcg_data_codecs(registry);
        std::ifstream stream(std::string(VSL_UE_EXT_DIR) + "/profiles/built-in/serialization/codecs/pcg_data.vsl");
        const std::string schema{std::istreambuf_iterator<char>(stream), {}};
        require(registry.load_schema_text(schema, error), error);
        pkg.names = {"None", "Weight", "Name", "NameProperty", "ValueType", "EnumProperty", "EPCGMetadataTypes",
                     "/Script/PCG", "ByteProperty", "EPCGMetadataTypes::Double", "ContainerTypes", "ArrayProperty",
                     "EPCGMetadataAttributeContainerTypes", "IntProperty", "ValueTypeObject", "ObjectProperty",
                     "KeyType", "EPCGMetadataTypes::Unknown", "KeyTypeObject"};
        pkg.summary.ue5_version = 1018;
        pkg.summary.custom_versions = {{"2763920D0F784B39986E4BB3A88D666D", 27, "PCG"},
                                       {"601D1886AC644F84AA16D3DE0DEAC7D6", 268, "FortniteMainBranch"}};
        pkg.exports.resize(1);
        ctx = TailReadResult{}.context(pkg, pkg.exports[0]);
    }

    Model exact(const char* type, const Bytes& bytes) {
        Model m, check;
        Bytes out;
        require(registry.decode_tail(type, bytes, ctx, m, error), error);
        auto standalone = ctx;
        standalone.current_export = nullptr;
        require(registry.encode_tail(type, m, standalone, out, error) && out == bytes, "independent encoding");
        require(registry.decode_tail(type, out, ctx, check, error) && check.structural_equals(m), "reread");
        out.clear();
        require(registry.rewrite_tail(type, bytes, m, ctx, out, error) && out == bytes, "no-op replay");
        return m;
    }

    void reject(const char* type, const Bytes& bytes) {
        Model m;
        require(!registry.decode_tail(type, bytes, ctx, m, error), "unsafe decode");
    }

    void reject_edit(const char* type, const Bytes& bytes, const Model& m, bool invalid = false) {
        Bytes out{7};
        require(!registry.rewrite_tail(type, bytes, m, ctx, out, error) && out == Bytes{7}, "cache edit accepted");
        if (invalid) require(!registry.encode_tail(type, m, ctx, out, error) && out == Bytes{7}, "invalid model");
    }
};

void polygon_data() {
    Fixture f;
    Bytes b;
    put(b, 3);
    for (double v : {-0.0, 0.0, 10.0, 0.0, 0.0, 10.0}) put(b, v);
    put(b, 1);
    put(b, 3);
    for (double v : {1.0, 1.0, 1.0, 2.0, 2.0, 1.0}) put(b, v);
    for (double v : {0.0, 0.0, 0.0, 1.0, 0.125, 0.0, 0.0, 1.0, 1.0, 1.0}) put(b, v);
    const auto count_at = b.size();
    put(b, 0);
    f.exact(polygon, b);
    b = changed(b, count_at, 6);
    for (i64 i = 0; i < 6; ++i) put(b, i);
    auto model = f.exact(polygon, b);
    f.reject_edit(polygon, b, edit(model, "0.125", "0.25"));
    f.reject_edit(polygon, b, edit(model, "-0.0", "+Infinity"), true);
    f.reject(polygon, changed(b, 4, std::numeric_limits<double>::infinity()));
    f.reject(polygon, changed(b, 0, 65537));
    f.reject(polygon, changed(b, 52, -1));
    f.reject(polygon, changed(b, count_at + 4, i64(-2)));
    b.resize(b.size() - 8);
    f.reject(polygon, changed(b, count_at, 5));
    f.reject(polygon, b);
}

Bytes prefix() {
    Bytes b;
    auto domain = [&](u8 flag) { put(b, flag); put(b, -1); };
    domain(2);
    put(b, 3);
    domain(0); domain(1); domain(2);
    put(b, 1); put(b, 0); put(b, 1);
    put(b, 1);
    put(b, i64(1));
    return b;
}

void legacy_metadata() {
    Fixture f;
    auto& versions = f.pkg.summary.custom_versions;
    versions[1].version = 253;
    auto b = prefix();
    put(b, 1);
    put(b, 1); put(b, i64(0)); put(b, 0);
    put(b, -1); put(b, i64(1)); put(b, 0);
    put(b, 129);
    put(b, u64(0xfff8000000000001ULL));
    put(b, -0.0);
    for (int i = 2; i < 129; ++i) put(b, i / 3.0);
    put(b, std::numeric_limits<double>::infinity());
    put(b, 1); put(b, i64(-1));
    auto m = f.exact(metadata, b);
    f.reject_edit(metadata, b, edit(m, "-NaN:2251799813685249", "+NaN:1"));
    f.reject_edit(metadata, b, edit(m, "-NaN:2251799813685249", "-NaN:0"), true);
    f.reject_edit(metadata, b, edit(m, "+Infinity", "-NaN:4503599627370496"), true);
    f.reject_edit(metadata, b, edit(m, "129", "130"), true);
    f.reject(metadata, changed(b, 9, u8(1)));
    f.reject(metadata, changed(b, 24, 2));
    f.reject(metadata, changed(b, 40, 1000));
    f.reject(metadata, changed(b, 48, 255));
    f.reject(metadata, changed(b, 64, 129));
    f.reject(metadata, changed(b, 68, 0));
    f.reject(metadata, changed(b, 72, 0));
    f.reject(metadata, changed(b, 84, 65537));
    f.reject(metadata, changed(b, b.size() - 8, i64(-2)));
    versions[1].version = 268;
    f.reject(metadata, b);
    versions[1].version = 253;
    for (int version : {-1, 23, 28}) {
        versions[0].version = version;
        f.reject(metadata, b);
    }
    versions[0].version = 25;
    f.ctx.flags = 0x200;
    f.reject(metadata, b);
}

void generic_metadata() {
    Fixture f;
    Bytes b = prefix();
    auto fname = [&](int index) { put(b, index); put(b, 0); };
    auto tag = [&](int key, int type, int children) { fname(key); fname(type); put(b, children); };
    auto enum_type = [&] { fname(6); put(b, 1); fname(7); put(b, 0); fname(8); put(b, 0); };
    auto size = [&](int n) { put(b, n); put(b, u8(0)); };
    auto desc = [&] {
        tag(2, 3, 0); size(8); fname(1);
        tag(4, 5, 2); enum_type(); size(8); fname(9);
    };
    desc(); fname(0);
    put(b, 0); put(b, -1); fname(1); put(b, 0);
    desc();
    tag(10, 11, 1); fname(5); put(b, 2); fname(12); put(b, 1); fname(7); put(b, 0); fname(13); put(b, 0);
    size(4); put(b, 0);
    tag(14, 15, 0); size(4); put(b, 0);
    tag(16, 5, 2); enum_type(); size(8); fname(17);
    tag(18, 15, 0); size(4); put(b, 0);
    fname(0);
    put(b, 1.25); put(b, 0); put(b, 0);
    auto model = f.exact(metadata, b);
    f.reject_edit(metadata, b, edit(model, "1.25", "2.25"));
    f.reject(metadata, changed(b, 48, 4));
    f.reject(metadata, changed(b, b.size() - 28, 1));
    b.push_back(0);
    f.reject(metadata, b);
}
}

int main() {
    polygon_data();
    legacy_metadata();
    generic_metadata();
}
