#include "vsl/ext/ue_asset/codec_runtime.hpp"
#include "vsl/ext/ue_asset/package_edit.hpp"
#include "vsl/ext/ue_asset/tagged_props.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"

#include <cstdlib>
#include <iostream>
#include <span>
#include <string>
#include <utility>
#include <vector>

using namespace vsl;
using namespace vsl::ext::ue_asset;

namespace {
using Bytes = std::vector<u8>;

void require(bool ok, const std::string& message) {
    if (ok) return;
    std::cerr << message << '\n';
    std::exit(1);
}

Model replace(std::string text, const std::string& before, const std::string& after) {
    const auto pos = text.find(before);
    require(pos != text.npos, "missing field: " + before);
    text.replace(pos, before.size(), after);
    auto parsed = text::parse_text(text);
    require(!parsed.diags.has_errors(), "invalid edit: " + text);
    return std::move(parsed.model);
}

struct Fixture {
    CodecRegistry codecs;
    PackageData pkg;
    std::string error;

    Fixture() {
        CodecDirectories dirs;
        dirs.additions = {std::string(VSL_UE_EXT_DIR) + "/profiles/built-in/serialization/codecs"};
        require(codecs.load_directories(dirs, error), error);
        pkg.imports = {{"", "Package", 0, "/Script/Engine", "", false}, {"", "Class", -1, "", "", false}};
        pkg.exports.resize(1);
        pkg.exports.front().class_index = -2;
        pkg.names = {"None", "Idle", "Walk"};
    }

    void tail(const std::string& type, Bytes bytes, const std::string& from, const std::string& to) {
        pkg.imports.back().object_name = type;
        const auto target = "/Script/Engine." + type;
        CodecVersionContext ctx;
        Model decoded, check;
        if (type != "DialogueWave") {
            ctx.ue4_ver = 337;
            require(!codecs.decode_tail(target, bytes, ctx, decoded, error), "pre-338 SkeletonGuid");
            ctx.ue4_ver = 338;
        }
        require(codecs.decode_tail(target, bytes, ctx, decoded, error), error);
        Bytes out;
        require(codecs.encode_tail(target, decoded, ctx, out, error) && out == bytes, type + " encode");
        Bytes prefixed(20, 0x33);
        prefixed[0] = 1;
        prefixed[1] = prefixed[2] = prefixed[3] = 0;
        prefixed.insert(prefixed.end(), bytes.begin(), bytes.end());
        const auto r = codecs.read_export_tail(pkg, pkg.exports.front(), prefixed, &check);
        require(r.status == TailReadResult::Status::Decoded && r.target == target && check.structural_equals(decoded),
                type + " failed to distinguish UObject GUID from native payload");
        auto edited = replace(text::print_model(decoded), from, to);
        require(codecs.rewrite_tail(target, bytes, edited, ctx, out, error), error);
        bytes[0] = 1;
        require(out == bytes && codecs.decode_tail(target, out, ctx, check, error) && check.structural_equals(edited),
                type + " edited wire value");
        bytes.push_back(0);
        require(!codecs.decode_tail(target, bytes, ctx, check, error), type + " trailing byte");
        bytes.resize(bytes.size() - 2);
        require(!codecs.decode_tail(target, bytes, ctx, check, error), type + " truncated field");
    }

    PropertyWriteSpec field(std::string name, std::vector<PropertyTypeNode> nodes, Bytes payload) {
        PropertyWriteSpec spec;
        spec.name = std::move(name);
        spec.type_nodes = std::move(nodes);
        spec.payload = std::move(payload);
        collect_required_names(spec, pkg.names);
        return spec;
    }

    Bytes block(const PropertyWriteSpec& spec) {
        Bytes bytes;
        require(encode_struct_property_payload(pkg, std::span(&spec, 1), bytes, error), error);
        return bytes;
    }

    PropertyWriteSpec structure(const std::string& name, const std::string& type, const PropertyWriteSpec& child, bool array) {
        std::vector<PropertyTypeNode> nodes{{"StructProperty", 1}, {type, 1}, {"/Script/Engine", 0}};
        auto payload = block(child);
        if (array) {
            nodes.insert(nodes.begin(), PropertyTypeNode{"ArrayProperty", 1});
            payload.insert(payload.begin(), {1, 0, 0, 0});
        }
        return field(name, std::move(nodes), std::move(payload));
    }

    void property(const std::string& type, const PropertyWriteSpec& spec, const std::string& from, const std::string& to) {
        pkg.imports.back().object_name = type;
        auto& exp = pkg.exports.front();
        auto bytes = block(spec);
        if (pkg.summary.ue5_version >= 1011) bytes.insert(bytes.begin(), 0);
        bytes.resize(bytes.size() + (type == "DialogueWave" ? 8 : 20));
        exp.raw_tail = bytes;
        TaggedPropertyBlock before, after;
        require(decode_tagged_properties(pkg, bytes, before, error) && before.props.size() == 1, error);
        auto edited = replace("Value = " + before.props.front().vsl_value, from, to);
        ExportRewrite change;
        const FieldEdit edit{spec.name, -1, spec.type_nodes.front().name, edited, edited.value_of_entry(edited.root_entries.front())};
        require(prepare_field_edit(pkg, 0, edit, change, error), error);
        require(decode_tagged_properties(pkg, change.bytes, after, error) && after.props.size() == 1, error);
        auto expected = before.props.front().vsl_value;
        expected.replace(expected.find(from), from.size(), to);
        require(after.props.front().vsl_value == expected && before.remaining_tail == after.remaining_tail,
                type + " property rewrite");
        require(codecs.read_export_tail(pkg, exp, after.remaining_tail).status == TailReadResult::Status::Decoded,
                type + " native read after property edit");
    }

    void properties() {
        const auto rate = field("AnimPlayRate", {{"FloatProperty", 0}}, {0, 0, 128, 63});
        const auto segments = structure("AnimSegments", "AnimSegment", rate, true);
        const auto track = structure("AnimTrack", "AnimTrack", segments, false);
        property("AnimMontage", structure("SlotAnimTracks", "SlotAnimationTrack", track, true),
                 "AnimPlayRate = 1.0", "AnimPlayRate = 0.5");
        const auto scale = field("RateScale", {{"FloatProperty", 0}}, {0, 0, 128, 63});
        property("BlendSpace", structure("SampleData", "BlendSample", scale, true), "RateScale = 1.0", "RateScale = 0.5");
        const auto key = field("LocalizationKeyFormat", {{"StrProperty", 0}}, encode_fstring_bytes("Key"));
        property("DialogueWave", structure("ContextMappings", "DialogueContextMapping", key, true), "\"Key\"", "\"NewKey\"");
        const auto names = field("PoseFNames", {{"ArrayProperty", 1}, {"NameProperty", 0}}, {1,0,0,0, 1,0,0,0, 0,0,0,0});
        auto poses = structure("PoseContainer", "PoseDataContainer", names, false);
        poses.flags = 8;
        property("PoseAsset", poses, "\"Idle\"", "\"Walk\"");
    }

    void smart_names() {
        pkg.summary.ue5_version = 1006;
        for (int version : {4, 5, 9, 10, 17}) {
            pkg.summary.custom_versions = {{"29E575DDE0A346279D10D276232CDCEA", version, "Dev-AnimPhys"}};
            Bytes data{1,0,0,0, 0,0,0,0};
            if (version < 5) data.insert(data.end(), {42, 0});
            if (version < 10) data.resize(data.size() + 16, 0x55);
            auto inner = field("PoseNames", {{"StructProperty", 1}, {"SmartName", 0}}, data);
            Bytes array{1,0,0,0}, item;
            require(encode_tagged_property(pkg, inner, item, error), error);
            array.insert(array.end(), item.begin(), item.end());
            auto spec = field("PoseNames", {{"ArrayProperty", 1}, {"StructProperty", 0}}, array);
            property("PoseAsset", spec, "DisplayName = \"Idle\"", "DisplayName = \"Walk\"");
            if (version < 5) property("PoseAsset", spec, "UID = 42", "UID = 43");
            if (version < 10) property("PoseAsset", spec, std::string(32, '5'), std::string(32, '6'));
        }
    }
};
}

int main() {
    Fixture f;
    for (auto type : {"AnimMontage", "BlendSpace", "PoseAsset"})
        f.tail(type, Bytes(16), std::string(32, '0'), "01" + std::string(30, '0'));
    f.tail("DialogueWave", Bytes(4), "bCooked = false", "bCooked = true");
    Model invalid;
    require(!f.codecs.decode_tail("/Script/Engine.DialogueWave", Bytes{2,0,0,0}, {}, invalid, f.error), "invalid cooked flag");
    f.properties();
    f.smart_names();
}
