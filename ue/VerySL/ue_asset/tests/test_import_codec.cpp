#include "vsl/ext/ue_asset/import_codec.hpp"
#include "vsl/ext/ue_asset/codec_runtime.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"

#include <cstdlib>
#include <iostream>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using namespace vsl;
using namespace vsl::ext::ue_asset;

namespace {

using Bytes = std::vector<u8>;
constexpr auto target = "/Script/InterchangeEngine.InterchangeAssetImportData";

void require(bool ok, const std::string& why) {
    if (!ok) {
        std::cerr << why << '\n';
        std::exit(1);
    }
}

void word(Bytes& b, u64 n, unsigned width = 4) {
    for (unsigned i = 0; i < width; ++i) b.push_back(u8(n >> (8 * i)));
}

void string_field(Bytes& b, std::string_view s, bool wide = false) {
    word(b, wide ? 0u - u32(s.size() + 1) : u32(s.size() + 1));
    for (unsigned char c : s) word(b, c, wide ? 2 : 1);
    word(b, 0, wide ? 2 : 1);
}

Bytes make_cache(i32 version, u64 offset = 0, std::string_view json = R"({"GeneratedPipeline":{"Source":"hidden"}})") {
    Bytes node;
    word(node, 1);
    string_field(node, "Class /Script/InterchangeCore.InterchangeBaseNode");
    word(node, 0, 8);
    word(node, 0x3dcccccd);
    word(node, 1);
    string_field(node, "hiddenKey");
    if (version >= 3) word(node, 1);
    word(node, offset, 8);
    if (version >= 3) word(node, 1);
    word(node, 4, 8);
    word(node, 12);
    word(node, 0);
    node.resize(node.size() + 16);
    word(node, 4, 8);
    word(node, 42);
    Bytes bytes;
    word(bytes, node.size(), 8);
    bytes.insert(bytes.end(), node.begin(), node.end());
    word(bytes, 2);
    string_field(bytes, "Class /Script/InterchangePipelines.InterchangeGenericAssetsPipeline");
    string_field(bytes, json);
    string_field(bytes, "BlueprintGeneratedClass /Game/hidden.hidden_C");
    string_field(bytes, json, true);
    return bytes;
}

}

int main() {
    CodecRegistry registry;
    register_import_codecs(registry);
    CodecDirectories dirs;
    dirs.additions = {std::string(VSL_UE_EXT_DIR) + "/profiles/built-in/serialization/codecs"};
    std::string error;
    require(registry.load_directories(dirs, error), error);
    const auto* schema = registry.find_for_class(target);
    require(schema && schema->exact_class_only && schema->object_guid_prefix, "invalid import dispatch");
    CodecVersionContext ctx;
    auto reject = [&](std::span<const u8> input) {
        Model model;
        require(!registry.decode_tail(target, input, ctx, model, error), "accepted unsupported import cache");
    };
    reject(Bytes(12));
    std::vector<CustomVersionEntry> versions{{"92738C4329884D9C9A3D9BBE6EFF9FC0", 0, "InterchangeAssetImportDataVer"}};
    ctx.custom_versions = &versions;
    for (i32 version = 0; version <= 6; ++version) {
        versions.front().version = version;
        auto bytes = make_cache(version);
        if (!version || version == 6) {
            reject(bytes);
            continue;
        }
        Model model, reread;
        require(registry.decode_tail(target, Bytes(12), ctx, model, error), error);
        require(registry.decode_tail(target, bytes, ctx, model, error), error);
        Bytes out;
        require(registry.rewrite_tail(target, bytes, model, ctx, out, error) && out == bytes, "source replay");
        require(registry.decode_tail(target, out, ctx, reread, error) && reread.structural_equals(model), "reread");
        out = {42};
        require(!registry.encode_tail(target, model, ctx, out, error) && out == Bytes{42}, "summary is not raw data");
        const auto text = text::print_model(model);
        require(text.find("hidden") == text.npos && text.find("ReadOnlySummary = true") != text.npos &&
                text.find("BlueprintGeneratedClass") != text.npos && text.find("AllocationCount = 1") != text.npos,
                "missing or unredacted summary");
        for (const auto& field : std::vector<std::string>{"StorageBytes = 4", "SettingCount = 1",
                                                          "InterchangeVersion = " + std::to_string(version)}) {
            auto changed = text;
            const auto pos = changed.find(field);
            require(pos != changed.npos, "missing summary field");
            changed[pos + field.size() - 1] = '9';
            auto parsed = vsl::text::parse_text(changed);
            require(!parsed.diags.has_errors() && !registry.rewrite_tail(target, bytes, parsed.model, ctx, out, error)
                    && out == Bytes{42}, "accepted summary mutation");
        }
        reject(make_cache(version, 1));
        reject(make_cache(version, 0, "{}"));
        reject(make_cache(version, 0, "{"));
        reject(make_cache(version < 3 ? 3 : 1));
        for (size_t i = 0; i < bytes.size(); ++i) reject(std::span(bytes).first(i));
        bytes.push_back(0);
        reject(bytes);
        bytes.pop_back();
        ++bytes[0];
        reject(bytes);
        bytes[7] = 128;
        reject(bytes);
    }
}
