#include "vsl/ext/ue_asset/atomic_write.hpp"
#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include "vsl/ext/ue_asset/codec_runtime.hpp"
#include "vsl/ext/ue_asset/dirty_manifest.hpp"
#include "vsl/ext/ue_asset/package.hpp"
#include "vsl/ext/ue_asset/package_edit.hpp"
#include "vsl/ext/ue_asset/payload_index.hpp"
#include "vsl/ext/ue_asset/tagged_props.hpp"
#include "vsl/ext/ue_asset/ue_extension.hpp"
#include "vsl/lsp/session.hpp"
#include "vsl/model/diff.hpp"
#include "vsl/model/hash.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"
#include "vsl/wire/vslb.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

static int g_pass = 0;
static int g_fail = 0;

static void check(bool cond, const std::string& msg) {
    if (cond) ++g_pass;
    else {
        ++g_fail;
        std::cerr << "[FAIL] " << msg << "\n";
    }
}

static std::string read_text(const std::string& path) {
    std::ifstream ifs(path, std::ios::binary);
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

using namespace vsl;
using namespace vsl::ext::ue_asset;

static void test_extract_object_versions() {
    const std::string mock_ue584_hdr = R"(
enum class EUnrealEngineObjectUE5Version : uint32
{
    INITIAL_VERSION = 1000,
    NAMES_REFERENCED_FROM_EXPORT_DATA = 1001,
    PAYLOAD_TOC = 1002,
    OPTIONAL_RESOURCES = 1003,
    LARGE_WORLD_COORDINATES = 1004,
    DATA_RESOURCES = 1008,
    UE584_ASSET_LAYOUT = 1012,
    AUTOMATIC_VERSION_PLUS_ONE,
    AUTOMATIC_VERSION = AUTOMATIC_VERSION_PLUS_ONE - 1
};
)";
    std::string vsl_out = extract_object_versions_to_vsl(mock_ue584_hdr, "/ue/versions/ue584");
    auto parsed = text::parse_text(vsl_out);
    check(!parsed.diags.has_errors(), "extracted UE 5.8.4 ObjectVersion .vsl parses cleanly");
    check(vsl_out.find("UE584_ASSET_LAYOUT : int32 = 1012") != std::string::npos,
          "extracted UE584_ASSET_LAYOUT == 1012");
    check(vsl_out.find("DATA_RESOURCES : int32 = 1008") != std::string::npos,
          "extracted DATA_RESOURCES == 1008");
}

static void test_package_export_roundtrip_and_incremental_patch() {
    PackageData pkg;
    pkg.summary.ue4_version = 522;
    pkg.summary.ue5_version = 1012;
    pkg.summary.package_flags = 0x04;
    pkg.summary.folder_name = "/Game/UI/ST_Main";
    pkg.imports.push_back({"/Script/CoreUObject", "Class", 0, "StringTable", "", false});
    pkg.exports.push_back({"ST_Main", -1, 0, 0, 0x0000000B, {0xDE, 0xAD, 0xBE, 0xEF, 0x01, 0x02}});
    pkg.exports.push_back({"ST_Meta", -1, 0, 1, 0x00000001, {0xAA, 0xBB, 0xCC, 0xDD}});

    std::vector<u8> raw = write_package(pkg);
    PackageData read_back;
    std::string err;
    check(read_package(raw, read_back, err), "UE5 package binary parses cleanly");
    check(read_back.summary.ue5_version == 1012 && read_back.exports.size() == 2,
          "UE5 package summary and exports match");

    // Export to L0 Model -> print .vsl -> reparse -> VSLB roundtrip
    Model m1 = export_serialization_model(read_back, "/game/ui/st_main");
    std::string vsl_txt = text::print_model(m1);
    auto reparsed = text::parse_text(vsl_txt);
    check(!reparsed.diags.has_errors(), "exported package .vsl reparses cleanly");
    check(hash_model(m1) == hash_model(reparsed.model), "exported package .vsl reaches print-parse fixpoint");

    auto bin = wire::encode(m1, {.include_hashes = true});
    Model m1_vslb = wire::decode(bin);
    check(hash_model(m1) == hash_model(m1_vslb), "exported package VSLB preserves XXH3-64 Merkle hash");

    // Rebuild package from Model -> byte-exact match with original!
    PackageData rebuilt;
    check(rebuild_package_from_model(m1, rebuilt, err, &read_back), "rebuild_package_from_model succeeds");
    std::vector<u8> raw2 = write_package(rebuilt);
    check(raw == raw2, "package binary -> Model -> package binary is 100% byte-exact");

    // Incremental VSLD patch: edit ONLY Export_1's TailHex, keep Export_0 untouched
    PackageData edited_pkg = read_back;
    edited_pkg.exports[1].raw_tail = {0x11, 0x22, 0x33, 0x44};
    Model m2 = export_serialization_model(edited_pkg, "/game/ui/st_main");
    Patch delta = diff_models(m1, m2);
    check(!delta.ops.empty(), "diff_models produces compact structural patch for single export change");

    auto vsld = wire::encode_patch(delta);
    Patch decoded_delta = wire::decode_patch(vsld);
    Model m_patched = apply_patch(m1, decoded_delta);
    check(hash_model(m_patched) == hash_model(m2), "VSLD patch reproduces exact target Merkle hash");

    PackageData patched_pkg;
    check(rebuild_package_from_model(m_patched, patched_pkg, err, &read_back),
          "incremental rebuild from patched Model succeeds");
    check(patched_pkg.exports[0].raw_tail == read_back.exports[0].raw_tail,
          "untouched Export_0 tail preserved verbatim");
    check(patched_pkg.exports[1].raw_tail == edited_pkg.exports[1].raw_tail,
          "modified Export_1 tail updated via VSLD patch");
}

static void test_schema_driven_codec_runtime() {
    CodecRegistry reg;
    std::string err;

    const std::string st_schema = read_text(std::string(VSL_UE_EXT_DIR) + "/profiles/built-in/serialization/codecs/string_table.vsl");
    const std::string or_schema = read_text(std::string(VSL_UE_EXT_DIR) + "/profiles/built-in/serialization/codecs/object_redirector.vsl");
    check(reg.load_schema_text(st_schema, err), "load string_table.vsl CodecSchema");
    check(reg.load_schema_text(or_schema, err), "load object_redirector.vsl CodecSchema");

    auto append_i32 = [](std::vector<u8>& b, i32 v) {
        size_t o = b.size(); b.resize(o + 4); std::memcpy(b.data() + o, &v, 4);
    };
    auto append_u32 = [](std::vector<u8>& b, u32 v) {
        size_t o = b.size(); b.resize(o + 4); std::memcpy(b.data() + o, &v, 4);
    };
    auto append_fstr = [&](std::vector<u8>& b, std::string_view s) {
        append_i32(b, static_cast<i32>(s.size() + 1));
        b.insert(b.end(), s.begin(), s.end());
        b.push_back(0);
    };

    std::vector<u8> st_bytes;
    append_fstr(st_bytes, "UI");
    append_u32(st_bytes, 2);
    append_fstr(st_bytes, "OK");
    append_fstr(st_bytes, "Confirm");
    append_fstr(st_bytes, "Accept choice");
    append_fstr(st_bytes, "Cancel");
    append_fstr(st_bytes, "Back");
    append_fstr(st_bytes, "Go back");
    append_u32(st_bytes, 0);

    std::vector<CustomVersionEntry> custom{{"601D1886AC644F84AA16D3DE0DEAC7D6", 260, "FortniteMainBranch"}};
    CodecVersionContext ver_v2{522, 1018, 0, -9, &custom};
    Model decoded;
    check(reg.decode_tail("/Script/Engine.StringTable", st_bytes, ver_v2, decoded, err),
          "CodecRegistry decodes StringTable binary tail via pure .vsl schema");

    std::string printed = text::print_model(decoded);
    check(printed.find("TableNamespace = \"UI\"") != std::string::npos &&
          printed.find("Confirm") != std::string::npos &&
          printed.find("DevNotes = \"Go back\"") != std::string::npos,
          "decoded StringTable includes version-gated developer notes");

    std::vector<u8> reencoded;
    check(reg.encode_tail("/Script/Engine.StringTable", decoded, ver_v2, reencoded, err),
          "CodecRegistry re-encodes StringTable Model via pure .vsl schema");
    check(reencoded == st_bytes,
          "StringTable binary -> decode -> Model -> encode is 100% BYTE-EXACT");

    std::vector<u8> st_bytes_legacy;
    append_fstr(st_bytes_legacy, "UI");
    append_u32(st_bytes_legacy, 1);
    append_fstr(st_bytes_legacy, "OK");
    append_fstr(st_bytes_legacy, "Confirm");
    append_u32(st_bytes_legacy, 0);
    CodecVersionContext ver_legacy{522, 1012, 0x00};
    Model decoded_legacy;
    check(reg.decode_tail("/Script/Engine.StringTable", st_bytes_legacy, ver_legacy, decoded_legacy, err),
          "legacy StringTable decodes without developer notes");
    std::vector<u8> reencoded_legacy;
    check(reg.encode_tail("/Script/Engine.StringTable", decoded_legacy, ver_legacy, reencoded_legacy, err) &&
          reencoded_legacy == st_bytes_legacy,
          "StringTable legacy roundtrip is 100% BYTE-EXACT");
    ver_v2.flags = 0x80000000u;
    check(reg.decode_tail("/Script/Engine.StringTable", st_bytes_legacy, ver_v2, decoded, err) &&
          !reg.decode_tail("/Script/Engine.StringTable", st_bytes, ver_v2, decoded, err),
          "editor-filtered string tables omit developer notes");

    // ObjectRedirector pure .vsl schema test
    std::vector<u8> or_bytes;
    append_i32(or_bytes, -3);  // package_idx pointing to Import #3
    Model or_decoded;
    check(reg.decode_tail("/Script/CoreUObject.ObjectRedirector", or_bytes, ver_v2, or_decoded, err),
          "ObjectRedirector decodes via pure .vsl schema");
    std::vector<u8> or_reencoded;
    check(reg.encode_tail("/Script/CoreUObject.ObjectRedirector", or_decoded, ver_v2, or_reencoded, err) &&
          or_reencoded == or_bytes,
          "ObjectRedirector roundtrip is 100% BYTE-EXACT");
}

static void test_profiles_load_in_lsp() {
    lsp::DocumentSession sess;
    std::vector<profile::ProfileDiag> diags;
    check(sess.load_profile_text(
              read_text(std::string(VSL_UE_EXT_DIR) + "/profiles/built-in/bootstrap/ue_base.vsl"), diags),
          "ue_base.vsl loads into LSP DocumentSession cleanly");
    check(sess.load_profile_text(
              read_text(std::string(VSL_UE_EXT_DIR) + "/profiles/built-in/bootstrap/ue_codec.vsl"), diags),
          "ue_codec.vsl loads into LSP DocumentSession cleanly");
}

static void test_extended_vsl_codecs_and_custom_hook() {
    auto ext = std::make_shared<UeAssetExtension>(std::string(VSL_UE_EXT_DIR) + "/profiles");
    host::ExtensionHost h;
    std::string err;
    std::vector<profile::ProfileDiag> business_diags;
    check(h.load_profile_text(R"(package /game/types
        CodecSchema : Type { kind = .enum, values = ["GameOnly"] }
        UEPackage : Type { kind = .enum, values = ["GamePackage"] }
    )", business_diags), "business types may use bootstrap names");
    check(h.load_extension(ext, err), "UeAssetExtension loads isolated bootstrap and business codecs");
    check(h.profile().find_type("CodecSchema") && h.profile().find_type("UEPackage") &&
           !h.profile().find_type("UEReflection") && ext->bootstrap_profile().find_type("UEReflection") &&
           !h.profile().find_type("Prop") && ext->bootstrap_profile().find_type("Prop") &&
           !h.profile().find_type("CodecField") && ext->bootstrap_profile().find_type("CodecField") &&
          ext->bootstrap_profile().find_type("CodecSchema") && ext->bootstrap_profile().find_type("UEPackage") &&
          !ext->bootstrap_profile().find_type("UEEventListenNode"), "host and bootstrap have separate type indexes");
    check(ext->codecs().find_for_class("/Script/CoreUObject.MetaData") != nullptr &&
          ext->codecs().find_for_class("/Script/Engine.SubUVAnimation") != nullptr &&
          ext->codecs().find_for_class("/Script/Engine.BlendSpace1D") != nullptr,
          "auto-discovered MetaData, SubUVAnimation, BlendSpace1D .vsl codec schemas");

    auto put_u32 = [](std::vector<u8>& b, u32 v) {
        size_t o = b.size(); b.resize(o + 4); std::memcpy(b.data() + o, &v, 4);
    };
    auto put_f32 = [](std::vector<u8>& b, float v) {
        size_t o = b.size(); b.resize(o + 4); std::memcpy(b.data() + o, &v, 4);
    };

    std::vector<u8> subuv;
    put_u32(subuv, 1u);
    put_u32(subuv, 1u);
    put_f32(subuv, 0.25f);
    put_f32(subuv, 0.75f);

    CodecVersionContext vctx{522, 1012, 0x08};
    Model subuv_m;
    check(ext->codecs().decode_tail("/Script/Engine.SubUVAnimation", subuv, vctx, subuv_m, err),
          "SubUVAnimation decodes bCooked and a two-component vertex");
    std::vector<u8> subuv_out;
    check(ext->codecs().encode_tail("/Script/Engine.SubUVAnimation", subuv_m, vctx, subuv_out, err) &&
          subuv_out == subuv,
          "SubUVAnimation roundtrip is 100% BYTE-EXACT");

    std::vector<u8> bs1d;
    for (u8 i = 0; i < 16; ++i) bs1d.push_back(i);

    Model bs_m;
    check(ext->codecs().decode_tail("/Script/Engine.BlendSpace1D", bs1d, vctx, bs_m, err),
          "BlendSpace1D decodes the inherited skeleton GUID");
    std::vector<u8> bs_out;
    check(ext->codecs().encode_tail("/Script/Engine.BlendSpace1D", bs_m, vctx, bs_out, err) &&
          bs_out == bs1d,
          "BlendSpace1D roundtrip preserves all four GUID words");
    bs1d.push_back(0);
    check(!ext->codecs().decode_tail("/Script/Engine.BlendSpace1D", bs1d, vctx, bs_m, err),
          "BlendSpace1D rejects an unexplained extra byte");
}

static void test_m3_ue_graph_extension() {
    auto ext_v1 = std::make_shared<UeAssetExtension>(std::string(VSL_UE_EXT_DIR) + "/profiles", "0.1.0");
    host::ExtensionHost h;
    std::string err;
    check(h.load_extension(ext_v1, err), "load UeAssetExtension v0.1.0");

    const std::string bp_doc = R"VSL(
package /game/bp/hero

#[EditorPos{ x = 100, y = 200 }]
OnHit : UEEventListenNode {
    Tag = "Combat.Damage"
    Payload = EventPayload
}

ApplyKnockback : UECompositeActionNode {
    Action = "Impulse"
}

CustomCppNode : K2NativeCustomOp {}
)VSL";

    auto parsed = text::parse_text(bp_doc);
    check(!parsed.diags.has_errors(), "UE node graph .vsl parses cleanly");

    auto res = h.compile(parsed.model, "ue_k2");
    check(!res.has_errors(), "UeAssetExtension compiles UE node graph to ue_k2 cleanly");
    check(res.rules_ctx.has_value(), "RuleContext produced");
    if (res.rules_ctx) {
        const auto* on_hit = res.rules_ctx->graph.find_node("/game/bp/hero/OnHit");
        check(on_hit != nullptr && res.rules_ctx->preview_ports.count(on_hit->id) > 0 &&
              res.rules_ctx->preview_ports.at(on_hit->id).size() == 2,
              "R2 Preview derived 2 dynamic pins (Instigator, Damage) on UEEventListenNode");
    }
    check(res.backend.has_value() && res.backend->ops.size() == 4,
          "ue_k2 emitted 4 ops (Delegate + Call + CompositeCall via .vsl Binding + Custom via native fallback)");
    if (res.backend) {
        check(res.backend->artifact_text.find("K2Node_AddDelegate") != std::string::npos &&
              res.backend->artifact_text.find("K2Node_CallFunction") != std::string::npos &&
              res.backend->artifact_text.find("K2Node_NativeFallback") != std::string::npos,
              "ue_k2 artifact contains both .vsl Binding ops and native fallback op");
    }

    // Hot atomic module replacement
    auto ext_v2 = std::make_shared<UeAssetExtension>(std::string(VSL_UE_EXT_DIR) + "/profiles", "0.2.0");
    check(h.replace_extension(ext_v2, err), "UeAssetExtension hot-replaced cleanly to v0.2.0");
}

static void test_ue58_tagged_properties_decoder() {
    PackageData pkg;
    pkg.summary.ue4_version = 522;
    pkg.summary.ue5_version = 1017;
    pkg.names = {
        "None",           // 0
        "Triggers",       // 1
        "ArrayProperty",  // 2
        "ObjectProperty", // 3
        "bConsumeInput",  // 4
        "BoolProperty",   // 5
        "Priority",       // 6
        "IntProperty",    // 7
    };
    pkg.exports.push_back({"IA_Jump", -1, 0, 0, 11, {}});
    pkg.exports.push_back({"InputTriggerPressed_0", -2, 0, 1, 9, {}});

    auto put_u32 = [](std::vector<u8>& b, u32 v) {
        size_t o = b.size(); b.resize(o + 4); std::memcpy(b.data() + o, &v, 4);
    };
    auto put_i32 = [](std::vector<u8>& b, i32 v) {
        size_t o = b.size(); b.resize(o + 4); std::memcpy(b.data() + o, &v, 4);
    };
    auto put_fname = [&](std::vector<u8>& b, u32 idx, u32 num = 0) {
        put_u32(b, idx); put_u32(b, num);
    };

    std::vector<u8> bytes;
    bytes.push_back(0x00);  // EClassSerializationControlExtension = None

    // Prop 1: Triggers : ArrayProperty(ObjectProperty) = [Export:2]
    put_fname(bytes, 1);  // Triggers
    put_fname(bytes, 2); put_i32(bytes, 1);  // ArrayProperty (1 inner)
    put_fname(bytes, 3); put_i32(bytes, 0);  // ObjectProperty (0 inner)
    put_i32(bytes, 8);    // Size = 4 (count) + 4 (1 * i32)
    bytes.push_back(0x00);  // Flags
    put_u32(bytes, 1);    // count = 1
    put_i32(bytes, 2);    // Export:2 (InputTriggerPressed_0)

    // Prop 2: bConsumeInput : BoolProperty = true (Flags & 0x10, 0 payload bytes)
    put_fname(bytes, 4);  // bConsumeInput
    put_fname(bytes, 5); put_i32(bytes, 0);  // BoolProperty
    put_i32(bytes, 0);    // Size = 0
    bytes.push_back(0x10);  // BoolTrue

    // Prop 3: Priority : IntProperty = 42
    put_fname(bytes, 6);  // Priority
    put_fname(bytes, 7); put_i32(bytes, 0);  // IntProperty
    put_i32(bytes, 4);    // Size = 4
    bytes.push_back(0x00);  // Flags
    put_i32(bytes, 42);

    // Terminator: None
    put_fname(bytes, 0);
    // Remaining object tail (4 bytes)
    put_u32(bytes, 0);

    TaggedPropertyBlock block;
    std::string err;
    check(decode_tagged_properties(pkg, bytes, block, err),
          "UE 5.8 Tagged Properties decode succeeds");
    check(block.props.size() == 3, "decoded 3 tagged properties");
    if (block.props.size() == 3) {
        check(block.props[0].name == "Triggers" &&
              block.props[0].type_display == "ArrayProperty(ObjectProperty)" &&
              block.props[0].vsl_value == "[\"Export:2:InputTriggerPressed_0\"]",
              "decoded ArrayProperty(ObjectProperty) with resolved Export name");
        check(block.props[1].name == "bConsumeInput" && block.props[1].vsl_value == "true",
              "decoded BoolProperty from Flags & 0x10");
        check(block.props[2].name == "Priority" && block.props[2].vsl_value == "42",
              "decoded IntProperty == 42");
    }
    check(block.remaining_tail.size() == 4, "captured exact 4-byte remaining object tail after None");

    TaggedPropertyBlock repeated;
    repeated.props.resize(5);
    repeated.props[0].name = repeated.props[1].name = repeated.props[2].name = "Slot";
    repeated.props[1].array_index = repeated.props[2].array_index = 2;
    repeated.props[3].name = "Other_Key";
    repeated.props[4].name = "Other-Key";
    const auto keys = repeated.projected_keys();
    check(keys == std::vector<std::string>{"Slot", "`Slot[2]`", "`Slot[2]:1`", "Other_Key", "`Other_Key:1`"},
          "projected static array fields and sanitized collisions have unique object keys");
    std::string record = "Fields {\n";
    for (const auto& key : keys) record += key + " = true\n";
    check(!text::parse_text(record + "}\n").diags.has_errors(), "projected property keys parse as object members");

    // Also test LWC Vector (24B double3) + MapProperty(NameProperty, IntProperty)
    PackageData pkg2;
    pkg2.summary.ue4_version = 522;
    pkg2.summary.ue5_version = 1017;
    pkg2.names = {"None", "Loc", "StructProperty", "Vector", "Scores", "MapProperty", "NameProperty", "IntProperty", "Hero"};
    auto put_f64 = [](std::vector<u8>& b, double v) {
        size_t o = b.size(); b.resize(o + 8); std::memcpy(b.data() + o, &v, 8);
    };
    std::vector<u8> b2;
    b2.push_back(0x00);
    // Loc : StructProperty(Vector) = { 1.5, 2.5, 3.5 }
    put_fname(b2, 1);
    put_fname(b2, 2); put_i32(b2, 1);
    put_fname(b2, 3); put_i32(b2, 0);
    put_i32(b2, 24);
    b2.push_back(0x08);  // HasBinaryOrNativeSerialize
    put_f64(b2, 1.5); put_f64(b2, 2.5); put_f64(b2, 3.5);
    // Scores : MapProperty(NameProperty, IntProperty) = [ { key = "Hero", val = 99 } ]
    put_fname(b2, 4);
    put_fname(b2, 5); put_i32(b2, 2);
    put_fname(b2, 6); put_i32(b2, 0);
    put_fname(b2, 7); put_i32(b2, 0);
    put_i32(b2, 20);  // 4(numRemoved=0) + 4(count=1) + 8(FName) + 4(i32)
    b2.push_back(0x00);
    put_u32(b2, 0);   // numRemoved
    put_u32(b2, 1);   // count
    put_fname(b2, 8); // "Hero"
    put_i32(b2, 99);
    put_fname(b2, 0); // None

    TaggedPropertyBlock blk2;
    check(decode_tagged_properties(pkg2, b2, blk2, err) && blk2.props.size() == 2,
          "decoded LWC Vector + MapProperty(NameProperty, IntProperty)");
    if (blk2.props.size() == 2) {
        check(blk2.props[0].vsl_value == "{ X = 1.5, Y = 2.5, Z = 3.5 }",
              "LWC Vector decoded to { X = 1.5, Y = 2.5, Z = 3.5 }");
        check(blk2.props[1].vsl_value == "[{ key = \"Hero\", val = 99 }]",
              "MapProperty decoded to [{ key = \"Hero\", val = 99 }]");
    }
}

static void test_custom_version_registry_and_profile() {
    // UE5MainStream: FGuid(0x697DD581, 0xE64F41AB, 0xAA4A51EC, 0xBEB7B628)
    // On-disk 4x little-endian uint32 bytes:
    const std::array<u8, 16> disk_bytes = {
        0x81, 0xD5, 0x7D, 0x69, 0xAB, 0x41, 0x4F, 0xE6,
        0xEC, 0x51, 0x4A, 0xAA, 0x28, 0xB6, 0xB7, 0xBE,
    };
    std::string canonical = format_ue_guid_from_disk(disk_bytes);
    check(canonical == "697DD581E64F41ABAA4A51ECBEB7B628",
          "format_ue_guid_from_disk converts 4xLE u32 to canonical UE GUID");

    std::array<u8, 16> parsed_disk = {};
    check(parse_ue_guid_to_disk("{697dd581-e64f-41ab-aa4a-51ecbeb7b628}", parsed_disk) &&
              parsed_disk == disk_bytes,
          "parse_ue_guid_to_disk roundtrips hyphenated/braced GUID");

    const auto* info = find_known_custom_version("UE5MainStream");
    check(info != nullptr && info->guid_hex == canonical &&
              info->ue_name == "FUE5MainStreamObjectVersion",
          "find_known_custom_version resolves short name");
    check(find_known_custom_version("FCoreObjectVersion") != nullptr,
          "find_known_custom_version resolves UE struct name");

    std::string cv_vsl = read_text(std::string(VSL_UE_EXT_DIR) + "/profiles/built-in/serialization/versions/ue_custom_versions.vsl");
    auto cv_parsed = text::parse_text(cv_vsl);
    check(!cv_parsed.diags.has_errors() && !cv_parsed.model.root_entries.empty(),
          "ue_custom_versions.vsl profile parses cleanly");
}

static void test_legacy_ue4_package_parsing_and_custom_versions() {
    auto put_u32 = [](std::vector<u8>& b, u32 v) {
        size_t o = b.size(); b.resize(o + 4); std::memcpy(b.data() + o, &v, 4);
    };
    auto put_i32 = [&](std::vector<u8>& b, i32 v) {
        u32 u = 0; std::memcpy(&u, &v, 4); put_u32(b, u);
    };
    auto put_u64 = [](std::vector<u8>& b, u64 v) {
        size_t o = b.size(); b.resize(o + 8); std::memcpy(b.data() + o, &v, 8);
    };
    auto put_fstr = [&](std::vector<u8>& b, std::string_view s) {
        if (s.empty()) { put_i32(b, 0); return; }
        put_i32(b, static_cast<i32>(s.size() + 1));
        b.insert(b.end(), s.begin(), s.end());
        b.push_back(0);
    };
    auto put_utf16_fstr = [&](std::vector<u8>& b, std::string_view ascii) {
        put_i32(b, -static_cast<i32>(ascii.size() + 1));
        for (char c : ascii) {
            u16 ch = static_cast<u8>(c);
            size_t o = b.size(); b.resize(o + 2); std::memcpy(b.data() + o, &ch, 2);
        }
        u16 z = 0; size_t o = b.size(); b.resize(o + 2); std::memcpy(b.data() + o, &z, 2);
    };

    // Case A: UE4.4-era package (LegacyFileVersion = -2, Enums CustomVersions, UE4Ver = 397,
    // no NameMap hashes, no GatherableTextData, 32-bit Export SerialSize/Offset, bNotAlwaysLoaded=yes, bIsAsset=no)
    {
        std::vector<u8> raw;
        put_u32(raw, kUePackageMagic);
        put_i32(raw, -2);     // LegacyFileVersion (-2 => Enums CustomVersions)
        put_i32(raw, 864);    // LegacyUE3Version
        put_i32(raw, 397);    // UE4Ver
        put_i32(raw, 0);      // Licensee
        // CustomVersions (Enums format: 1 entry)
        put_u32(raw, 1);
        put_i32(raw, 42);     // enum key
        put_i32(raw, 7);      // version
        put_i32(raw, 128);    // TotalHeaderSize
        put_fstr(raw, "/Game/Legacy/OldMesh");
        put_u32(raw, 0);      // PackageFlags
        size_t name_off_pos = raw.size();
        put_i32(raw, 2); put_i32(raw, 0);  // NameCount, NameOffset
        // No LocalizationId (UE4 < 516), no GatherableTextData (UE4 < 459)
        size_t exp_off_pos = raw.size();
        put_i32(raw, 1); put_i32(raw, 0);  // ExportCount, ExportOffset
        put_i32(raw, 0); put_i32(raw, 0);  // ImportCount, ImportOffset

        // NameMap (no hashes since UE4 < 504)
        i32 name_off = static_cast<i32>(raw.size());
        std::memcpy(raw.data() + name_off_pos + 4, &name_off, 4);
        put_fstr(raw, "None");
        put_fstr(raw, "OldAsset");

        // ExportMap (UE4 = 397: 32-bit serial_size/offset, 16B PackageGuid, bNotAlwaysLoadedForEditorGame)
        i32 exp_off = static_cast<i32>(raw.size());
        std::memcpy(raw.data() + exp_off_pos + 4, &exp_off, 4);
        put_i32(raw, 0); put_i32(raw, 0);  // ClassIndex, SuperIndex
        put_i32(raw, 0);                   // OuterIndex
        put_u32(raw, 1); put_u32(raw, 0);  // ObjectName = "OldAsset"
        put_u32(raw, 0x0B);                // ObjectFlags
        put_i32(raw, 4);                   // 32-bit SerialSize
        size_t tail_off_pos = raw.size();
        put_i32(raw, 0);                   // 32-bit SerialOffset
        put_u32(raw, 0); put_u32(raw, 0); put_u32(raw, 0);  // Forced/NotClient/NotServer
        raw.insert(raw.end(), 16, 0);      // PackageGuid (UE5 < 1005)
        put_u32(raw, 0);                   // PackageFlags
        put_u32(raw, 0);                   // bNotAlwaysLoadedForEditorGame (UE4 >= 365)

        i32 tail_off = static_cast<i32>(raw.size());
        std::memcpy(raw.data() + tail_off_pos, &tail_off, 4);
        raw.insert(raw.end(), {0xCA, 0xFE, 0xBA, 0xBE});

        PackageData pkg;
        std::string err;
        check(read_package(raw, pkg, err), "UE4.4 legacy package (lf=-2, ue4=397) parses via read_package");
        check(pkg.summary.legacy_file_version == -2 && pkg.summary.ue4_version == 397 && pkg.summary.ue5_version == 0,
              "UE4.4 summary versions preserved");
        check(pkg.summary.custom_versions.size() == 1 &&
                  pkg.summary.custom_versions[0].format == CustomVersionFormat::Enums &&
                  pkg.summary.find_custom_version("enum:42") == 7,
              "UE4.4 Enum CustomVersion parsed");
        check(pkg.exports.size() == 1 && pkg.exports[0].object_name == "OldAsset" &&
                  pkg.exports[0].raw_tail == std::vector<u8>({0xCA, 0xFE, 0xBA, 0xBE}),
              "UE4.4 32-bit export offset & raw tail parsed cleanly");
    }

    // Case B: UE4.12-era package (LegacyFileVersion = -5, Guids+FriendlyName CustomVersions,
    // UE4Ver = 490, UTF-16LE FString in NameMap, bIsAsset present)
    {
        std::vector<u8> raw;
        put_u32(raw, kUePackageMagic);
        put_i32(raw, -5);     // LegacyFileVersion (-5 => Guids + FriendlyName)
        put_i32(raw, 864);    // LegacyUE3Version
        put_i32(raw, 490);    // UE4Ver
        put_i32(raw, 0);      // Licensee
        // CustomVersions (Guids format: 1 entry)
        put_u32(raw, 1);
        std::array<u8, 16> core_disk = {};
        parse_ue_guid_to_disk("375EC13C06E448FBB50084F0262A717E", core_disk);
        raw.insert(raw.end(), core_disk.begin(), core_disk.end());
        put_i32(raw, 3);
        put_fstr(raw, "CoreObject");
        put_i32(raw, 128);    // TotalHeaderSize
        put_fstr(raw, "/Game/Legacy/Utf16Asset");
        put_u32(raw, 0);      // PackageFlags
        size_t name_off_pos = raw.size();
        put_i32(raw, 2); put_i32(raw, 0);
        put_i32(raw, 0); put_i32(raw, 0);  // GatherableTextData (UE4 >= 459)
        size_t exp_off_pos = raw.size();
        put_i32(raw, 1); put_i32(raw, 0);
        put_i32(raw, 0); put_i32(raw, 0);  // ImportCount/Off

        i32 name_off = static_cast<i32>(raw.size());
        std::memcpy(raw.data() + name_off_pos + 4, &name_off, 4);
        put_fstr(raw, "None");
        put_utf16_fstr(raw, "WideObj");

        i32 exp_off = static_cast<i32>(raw.size());
        std::memcpy(raw.data() + exp_off_pos + 4, &exp_off, 4);
        put_i32(raw, 0); put_i32(raw, 0); put_i32(raw, 0);
        put_u32(raw, 1); put_u32(raw, 0);
        put_u32(raw, 1);
        put_i32(raw, 2);
        size_t tail_off_pos = raw.size();
        put_i32(raw, 0);
        put_u32(raw, 0); put_u32(raw, 0); put_u32(raw, 0);
        raw.insert(raw.end(), 16, 0);      // PackageGuid
        put_u32(raw, 0);                   // PackageFlags
        put_u32(raw, 0);                   // bNotAlwaysLoaded (UE4 >= 365)
        put_u32(raw, 1);                   // bIsAsset (UE4 >= 485)

        i32 tail_off = static_cast<i32>(raw.size());
        std::memcpy(raw.data() + tail_off_pos, &tail_off, 4);
        raw.insert(raw.end(), {0x12, 0x34});

        PackageData pkg;
        std::string err;
        check(read_package(raw, pkg, err), "UE4.12 legacy package (lf=-5, ue4=490) parses cleanly");
        check(pkg.summary.custom_versions.size() == 1 &&
                  pkg.summary.custom_versions[0].format == CustomVersionFormat::Guids &&
                  pkg.summary.custom_versions[0].friendly_name == "CoreObject" &&
                  pkg.summary.find_custom_version("FCoreObjectVersion") == 3,
              "UE4.12 Guids+FriendlyName CustomVersion parsed & resolvable by UE name");
        check(pkg.exports.size() == 1 && pkg.exports[0].object_name == "WideObj",
              "UTF-16LE FString in NameMap decoded cleanly");
    }

    // Case C: UE4.27 package (LegacyFileVersion = -7, Optimized CustomVersions, UE4Ver = 522)
    // + export_package_to_model -> rebuild_package_from_model CustomVersion roundtrip
    {
        std::vector<u8> raw;
        put_u32(raw, kUePackageMagic);
        put_i32(raw, -7);     // LegacyFileVersion (-7 => Optimized)
        put_i32(raw, 864);    // LegacyUE3Version
        put_i32(raw, 522);    // UE4Ver
        put_i32(raw, 0);      // Licensee
        put_u32(raw, 1);
        std::array<u8, 16> ed_disk = {};
        parse_ue_guid_to_disk("E4B068EDF49442E9A231DA0B2E46BB41", ed_disk);
        raw.insert(raw.end(), ed_disk.begin(), ed_disk.end());
        put_i32(raw, 40);
        put_i32(raw, 128);
        put_fstr(raw, "/Game/UE427/BP_Door");
        put_u32(raw, 0);
        size_t name_off_pos = raw.size();
        put_i32(raw, 2); put_i32(raw, 0);
        put_fstr(raw, "LOC_ID");           // LocalizationId (UE4 >= 516)
        put_i32(raw, 0); put_i32(raw, 0);  // GatherableTextData
        size_t exp_off_pos = raw.size();
        put_i32(raw, 1); put_i32(raw, 0);
        put_i32(raw, 0); put_i32(raw, 0);

        i32 name_off = static_cast<i32>(raw.size());
        std::memcpy(raw.data() + name_off_pos + 4, &name_off, 4);
        put_fstr(raw, "None"); put_u32(raw, 0);     // +4B hashes (UE4 >= 504)
        put_fstr(raw, "BP_Door"); put_u32(raw, 0);

        i32 exp_off = static_cast<i32>(raw.size());
        std::memcpy(raw.data() + exp_off_pos + 4, &exp_off, 4);
        put_i32(raw, 0); put_i32(raw, 0);
        put_i32(raw, 0);                   // TemplateIndex (UE4 >= 508)
        put_i32(raw, 0);
        put_u32(raw, 1); put_u32(raw, 0);
        put_u32(raw, 0x0B);
        put_u64(raw, 3);                   // 64-bit SerialSize (UE4 >= 511)
        size_t tail_off_pos = raw.size();
        put_u64(raw, 0);                   // 64-bit SerialOffset
        put_u32(raw, 0); put_u32(raw, 0); put_u32(raw, 0);
        raw.insert(raw.end(), 16, 0);      // PackageGuid
        put_u32(raw, 0);                   // PackageFlags
        put_u32(raw, 0);                   // bNotAlwaysLoaded
        put_u32(raw, 1);                   // bIsAsset
        raw.insert(raw.end(), 20, 0);      // 5x PreloadDependencies (UE4 >= 507)

        u64 tail_off = static_cast<u64>(raw.size());
        std::memcpy(raw.data() + tail_off_pos, &tail_off, 8);
        raw.insert(raw.end(), {0xAA, 0xBB, 0xCC});

        PackageData pkg;
        std::string err;
        check(read_package(raw, pkg, err), "UE4.27 package (lf=-7, ue4=522) parses cleanly");
        check(pkg.summary.custom_versions.size() == 1 &&
                  pkg.summary.custom_versions[0].friendly_name == "EditorObject" &&
                  pkg.summary.find_custom_version("EditorObject") == 40,
              "UE4.27 Optimized CustomVersion auto-populates friendly name from registry");

        Model m = export_package_tables(pkg, "/game/ue427/bp_door");
        std::string vsl = text::print_model(m);
        check(vsl.find("CustomVersions") != std::string::npos &&
                  vsl.find("EditorObject") != std::string::npos,
              "exported .vsl model includes CustomVersions table");

        PackageData rebuilt;
        check(!rebuild_package_from_model(m, rebuilt, err, &pkg) && write_package(pkg).empty(),
              "real packages cannot be passed to the compact fixture writer");
        Model bound;
        std::vector<u8> unchanged;
        check(export_ue_edit_model(raw, "/game/ue427/bp_door", PackageEditView::Raw, bound, err) &&
              rewrite_ue_edit_model(raw, "/game/ue427/bp_door", bound, unchanged, err) && unchanged == raw,
              "UE4.27 raw view preserves custom versions and legacy version");
    }
}

static void test_legacy_tagged_properties_decoder() {
    auto put_u32 = [](std::vector<u8>& b, u32 v) {
        size_t o = b.size(); b.resize(o + 4); std::memcpy(b.data() + o, &v, 4);
    };
    auto put_i32 = [&](std::vector<u8>& b, i32 v) {
        u32 u = 0; std::memcpy(&u, &v, 4); put_u32(b, u);
    };
    auto put_f32 = [](std::vector<u8>& b, float v) {
        size_t o = b.size(); b.resize(o + 4); std::memcpy(b.data() + o, &v, 4);
    };
    auto put_fname = [&](std::vector<u8>& b, u32 idx, u32 num = 0) {
        put_u32(b, idx); put_u32(b, num);
    };

    // UE 4.27 (UE4Ver = 522, UE5Ver = 0): legacy FPropertyTag, pre-LWC float Vector,
    // legacy SoftObjectPath (1 FName + SubPath), BoolProperty, MapProperty, PropertyGuid
    PackageData pkg;
    pkg.summary.legacy_file_version = -7;
    pkg.summary.ue4_version = 522;
    pkg.summary.ue5_version = 0;
    pkg.names = {
        "none",            // 0 (lowercase terminator!)
        "bEnabled",        // 1
        "BoolProperty",    // 2
        "Origin",          // 3
        "StructProperty",  // 4
        "Vector",          // 5
        "TargetAsset",     // 6
        "SoftObjectPath",  // 7
        "/Game/Maps/Main.Main",  // 8
        "Health",          // 9
        "IntProperty",     // 10
    };

    std::vector<u8> bytes;
    // 1) bEnabled : BoolProperty = true (no control_ext byte in UE4)
    put_fname(bytes, 1); put_fname(bytes, 2);
    put_i32(bytes, 0);   // Size = 0
    put_i32(bytes, 0);   // ArrayIndex = 0
    bytes.push_back(1);  // BoolVal = true
    bytes.push_back(0);  // HasPropertyGuid = 0 (UE4 >= 503)

    // 2) Origin : StructProperty(Vector) = { 1.0f, 2.0f, 3.0f } (12 bytes pre-LWC!)
    put_fname(bytes, 3); put_fname(bytes, 4);
    put_i32(bytes, 12);  // Size = 12
    put_i32(bytes, 0);   // ArrayIndex = 0
    put_fname(bytes, 5); // StructName = "Vector"
    bytes.insert(bytes.end(), 16, 0);  // StructGuid (UE4 >= 441)
    bytes.push_back(0);  // HasPropertyGuid = 0
    put_f32(bytes, 1.0f); put_f32(bytes, 2.0f); put_f32(bytes, 3.0f);

    // 3) TargetAsset : StructProperty(SoftObjectPath) (UE4 >= 514, UE5 < 1007: 1 FName + FString)
    put_fname(bytes, 6); put_fname(bytes, 4);
    put_i32(bytes, 12);  // 8B FName + 4B empty FString
    put_i32(bytes, 0);
    put_fname(bytes, 7); // "SoftObjectPath"
    bytes.insert(bytes.end(), 16, 0);
    bytes.push_back(0);
    put_fname(bytes, 8);
    put_i32(bytes, 0);   // empty SubPath

    // 4) Health : IntProperty = 100 with PropertyGuid present
    put_fname(bytes, 9); put_fname(bytes, 10);
    put_i32(bytes, 4);
    put_i32(bytes, 0);
    bytes.push_back(1);  // HasPropertyGuid = 1
    std::array<u8, 16> pguid = {};
    parse_ue_guid_to_disk("112233445566778899AABBCCDDEEFF00", pguid);
    bytes.insert(bytes.end(), pguid.begin(), pguid.end());
    put_i32(bytes, 100);

    // Terminator ("none", case-insensitive) + 2-byte object tail
    put_fname(bytes, 0);
    bytes.push_back(0xDE); bytes.push_back(0xAD);

    TaggedPropertyBlock blk;
    std::string err;
    check(decode_tagged_properties(pkg, bytes, blk, err) && blk.props.size() == 4,
          "UE4 legacy FPropertyTag stream decodes all 4 properties");
    if (blk.props.size() == 4) {
        check(blk.props[0].is_legacy_tag && blk.props[0].vsl_value == "true",
              "legacy BoolProperty decoded");
        check(blk.props[1].vsl_value == "{ X = 1.0, Y = 2.0, Z = 3.0 }",
              "pre-LWC 12-byte float Vector decoded cleanly");
        check(blk.props[2].vsl_value == "{ AssetPath = \"/Game/Maps/Main.Main\", SubPath = \"\" }",
              "legacy SoftObjectPath (1 FName + SubPath) decoded cleanly");
        check(blk.props[3].vsl_value == "100" &&
                  blk.props[3].prop_guid == "112233445566778899AABBCCDDEEFF00",
              "legacy PropertyGuid & IntProperty decoded cleanly");
    }
    check(blk.remaining_tail == std::vector<u8>({0xDE, 0xAD}),
          "legacy TaggedPropertyBlock preserves trailing bytes after lowercase 'none'");

    // UE 5.3 bridge version (UE5Ver = 1011): control_ext byte + legacy tag + PropertyExtensions byte
    PackageData pkg53 = pkg;
    pkg53.summary.legacy_file_version = -8;
    pkg53.summary.ue5_version = 1011;
    std::vector<u8> b53;
    b53.push_back(0x00);  // control_ext (UE5 >= 1011)
    put_fname(b53, 9); put_fname(b53, 10);
    put_i32(b53, 4); put_i32(b53, 0);
    b53.push_back(0);     // HasPropertyGuid = 0
    b53.push_back(0x00);  // PropertyExtensions = 0 (UE5 == 1011)
    put_i32(b53, 77);
    put_fname(b53, 0);
    TaggedPropertyBlock blk53;
    check(decode_tagged_properties(pkg53, b53, blk53, err) && blk53.has_control_ext &&
              blk53.props.size() == 1 && blk53.props[0].vsl_value == "77",
          "UE 5.3 (UE5Ver=1011) hybrid legacy+extension FPropertyTag decodes cleanly");
}

static void test_custom_version_gated_vsl_codec() {
    const std::string schema_src = R"VSL(
package /ue/codecs/custom_ver_demo

CustomVerAsset : CodecSchema {
    TargetClass = "CustomVerAsset"
    BaseId : CodecField { Wire = .IntProperty }
    LegacyTag : CodecField { Wire = .IntProperty, When { MinLegacy = -7 } }
    CoreV4Field : CodecField { Wire = .StrProperty, When { Custom = "CoreObject", MinCustom = 4, HasCustom = "UE5MainStream" } }
    NoEditorField : CodecField { Wire = .UInt32Property, When { MissingCustom = "EditorObject" } }
}
)VSL";
    CodecRegistry reg;
    std::string err;
    check(reg.load_schema_text(schema_src, err), "CustomVersion-gated CodecSchema loads cleanly");

    std::vector<CustomVersionEntry> cvs = {
        {"375EC13C06E448FBB50084F0262A717E", 5, "CoreObject", CustomVersionFormat::Optimized},
        {"697DD581E64F41ABAA4A51ECBEB7B628", 40, "UE5MainStream", CustomVersionFormat::Optimized},
    };
    CodecVersionContext ctx_modern{522, 1012, 0, -8, &cvs};

    // Modern context: BaseId (4B) + CoreV4Field ("hi") + NoEditorField (99u), LegacyTag skipped!
    std::vector<u8> raw_modern;
    auto push_i32 = [&](i32 v) { size_t o = raw_modern.size(); raw_modern.resize(o + 4); std::memcpy(raw_modern.data() + o, &v, 4); };
    auto push_u32 = [&](u32 v) { size_t o = raw_modern.size(); raw_modern.resize(o + 4); std::memcpy(raw_modern.data() + o, &v, 4); };
    push_i32(11);
    push_i32(3); raw_modern.push_back('h'); raw_modern.push_back('i'); raw_modern.push_back(0);
    push_u32(99);

    Model decoded;
    check(reg.decode_tail("CustomVerAsset", raw_modern, ctx_modern, decoded, err),
          "CustomVersion-gated decode_tail succeeds for matching CustomVersions");
    std::string txt = text::print_model(decoded);
    check(txt.find("CoreV4Field = \"hi\"") != std::string::npos &&
              txt.find("NoEditorField = 99") != std::string::npos &&
              txt.find("LegacyTag") == std::string::npos,
          "CustomVer / HasCustomVer / LegacyVer predicates select exact fields");

    std::vector<u8> reencoded;
    check(reg.encode_tail("CustomVerAsset", decoded, ctx_modern, reencoded, err) &&
              reencoded == raw_modern,
          "CustomVersion-gated encode_tail is 100% byte-exact");

    // Legacy context without CustomVersions: BaseId + LegacyTag + NoEditorField (CoreV4Field skipped!)
    CodecVersionContext ctx_legacy{490, 0, 0, -5, nullptr};
    std::vector<u8> raw_legacy(12, 0);
    i32 b_id = 1, l_tag = 2; u32 ne = 3;
    std::memcpy(raw_legacy.data(), &b_id, 4);
    std::memcpy(raw_legacy.data() + 4, &l_tag, 4);
    std::memcpy(raw_legacy.data() + 8, &ne, 4);
    Model dec_leg;
    check(reg.decode_tail("CustomVerAsset", raw_legacy, ctx_legacy, dec_leg, err),
          "legacy context decodes LegacyTag & skips CustomVer-gated CoreV4Field");
    std::string leg_txt = text::print_model(dec_leg);
    check(leg_txt.find("LegacyTag = 2") != std::string::npos &&
              leg_txt.find("CoreV4Field") == std::string::npos,
          "absent CustomVersions safely evaluate CustomVer() == -1");
    // Reject malformed conditions before decoding any bytes.
    const std::string typo_schema = R"VSL(
package /ue/codecs/typo_demo

TypoAsset : CodecSchema {
    TargetClass = "TypoAsset"
    BaseId : CodecField { Wire = .IntProperty }
    BadPredField : CodecField { Wire = .IntProperty, When { HasCustomVersion = "CoreObject" } }
}
)VSL";
    CodecRegistry typo_reg;
    check(!typo_reg.load_schema_text(typo_schema, err) && !typo_reg.find_for_class("TypoAsset"),
          "unrecognized When fields reject registration");

    // Compact write_package preserves licensee_version & saved_hash_hex
    PackageData compact_pkg;
    compact_pkg.summary.licensee_version = 7;
    compact_pkg.summary.saved_hash_hex = "0123456789abcdef0123456789abcdef01234567";
    compact_pkg.exports.push_back({"ObjA", 0, 0, 0, 1, {0x01, 0x02}});
    auto compact_raw = write_package(compact_pkg);
    PackageData compact_back;
    check(read_package(compact_raw, compact_back, err) &&
              compact_back.summary.licensee_version == 7 &&
              compact_back.summary.saved_hash_hex == compact_pkg.summary.saved_hash_hex,
          "compact write_package/read_package preserves licensee_version and saved_hash_hex");

    // rebuild_package_from_model must reject missing TailHex without incremental_base,
    // and fall back to incremental_base raw_tail when provided
    auto no_tail_m = text::parse_text(R"VSL(
package /game/no_tail
Summary : UEPackage { UE4Ver = 522, UE5Ver = 1012, Flags = 0, Folder = "None" }
Export_0 : UEExport { ObjectName = "ObjA", ClassIndex = 0, SuperIndex = 0, OuterIndex = 0, ObjectFlags = 1 }
)VSL").model;
    PackageData reb_fail, reb_ok;
    check(!rebuild_package_from_model(no_tail_m, reb_fail, err, nullptr) &&
              err.find("missing TailHex") != std::string::npos,
          "rebuild_package_from_model fails loudly when TailHex is missing without incremental_base");
    check(rebuild_package_from_model(no_tail_m, reb_ok, err, &compact_pkg) &&
              reb_ok.exports.size() == 1 &&
              reb_ok.exports[0].raw_tail == std::vector<u8>({0x01, 0x02}),
          "rebuild_package_from_model falls back to incremental_base raw_tail when TailHex omitted");

    // read_ue_uasset rejects package-level compression (CompressedChunks != 0)
    {
        std::vector<u8> comp;
        auto p32 = [&](u32 v) { size_t o = comp.size(); comp.resize(o + 4); std::memcpy(comp.data() + o, &v, 4); };
        auto pi32 = [&](i32 v) { u32 u = 0; std::memcpy(&u, &v, 4); p32(u); };
        p32(kUePackageMagic);
        pi32(-7); pi32(864); pi32(522); pi32(0);  // lf=-7, ue3=864, ue4=522, licensee=0
        p32(0);                                    // CustomVersions = 0
        pi32(200);                                 // TotalHeaderSize
        pi32(0);                                   // Folder = ""
        p32(0);                                    // PackageFlags = 0
        pi32(0); pi32(0);                          // Name
        pi32(0);                                   // LocalizationId = ""
        pi32(0); pi32(0);                          // GatherableTextData
        pi32(0); pi32(0); pi32(0); pi32(0);        // Export, Import
        // Post-import up to CompressedChunks
        pi32(0);                                   // DependsOffset
        pi32(0); pi32(0);                          // SoftPackageReferences
        pi32(0);                                   // SearchableNamesOffset
        pi32(0);                                   // ThumbnailTableOffset
        comp.insert(comp.end(), 16, 0);            // Legacy Guid
        comp.insert(comp.end(), 16, 0);            // PersistentGuid (UE4>=518)
        pi32(0);                                   // Generations = 0
        comp.insert(comp.end(), 10, 0); pi32(0);   // SavedByEngineVersion
        comp.insert(comp.end(), 10, 0); pi32(0);   // CompatibleWithEngineVersion
        p32(1);                                    // CompressionFlags
        pi32(2);                                   // CompressedChunks = 2 (unsupported!)
        PackageData comp_pkg;
        std::string comp_err;
        check(!read_ue_uasset(comp, comp_pkg, comp_err) &&
                  comp_err.find("compression") != std::string::npos,
              "read_ue_uasset explicitly rejects package-level compression (CompressedChunks != 0)");
    }
}

static void test_additional_vsl_codecs_and_in_place_patching() {
    CodecRegistry reg;
    std::string err;
    const std::string codec_dir = std::string(VSL_UE_EXT_DIR) + "/profiles/built-in/serialization/codecs/";
    check(reg.load_schema_text(read_text(codec_dir + "data_table.vsl"), err),
          "data_table.vsl CodecSchema loads cleanly");
    check(!reg.find_for_class("/Script/Engine.CurveFloat"), "FloatCurve uses tagged properties, not a fabricated native tail");
    check(reg.load_schema_text(read_text(codec_dir + "user_defined_enum.vsl"), err),
          "user_defined_enum.vsl CodecSchema loads cleanly");
    check(reg.load_schema_text(read_text(codec_dir + "material_instance_constant.vsl"), err),
          "material_instance_constant.vsl CodecSchema loads cleanly");

    // MaterialInstanceConstant CustomVersion-gated roundtrip
    std::vector<CustomVersionEntry> cvs = {
        {"697DD581E64F41ABAA4A51ECBEB7B628", 100, "UE5MainStream", CustomVersionFormat::Optimized},
    };
    CodecVersionContext mic_ctx{522, 1012, 0, -8, &cvs};
    std::vector<u8> mic_raw;
    auto push_u32 = [&](u32 v) { size_t o = mic_raw.size(); mic_raw.resize(o + 4); std::memcpy(mic_raw.data() + o, &v, 4); };
    push_u32(0);

    Model mic_m;
    std::vector<u8> mic_re;
    check(reg.decode_tail("/Script/Engine.MaterialInstanceConstant", mic_raw, mic_ctx, mic_m, err) &&
              reg.encode_tail("/Script/Engine.MaterialInstanceConstant", mic_m, mic_ctx, mic_re, err) &&
              mic_re == mic_raw,
          "MaterialInstanceConstant roundtrips byte-exact with CustomVer gating");

    // Safe In-Place Fixed-Width Patching (UE4 legacy: BoolProperty, IntProperty, pre-LWC Vector;
    // reject variable-length SoftObjectPath / StrProperty loudly!)
    PackageData pkg;
    pkg.summary.legacy_file_version = -7;
    pkg.summary.ue4_version = 522;
    pkg.summary.ue5_version = 0;
    pkg.names = {"None", "bFlag", "BoolProperty", "Count", "IntProperty", "Label", "StrProperty"};
    std::vector<u8> exp;
    auto put_u32 = [&](u32 v) { size_t o = exp.size(); exp.resize(o + 4); std::memcpy(exp.data() + o, &v, 4); };
    auto put_i32 = [&](i32 v) { u32 u = 0; std::memcpy(&u, &v, 4); put_u32(u); };
    auto put_fn = [&](u32 idx) { put_u32(idx); put_u32(0); };

    // bFlag : BoolProperty = false
    put_fn(1); put_fn(2); put_i32(0); put_i32(0); exp.push_back(0); exp.push_back(0);
    // Count : IntProperty = 10
    put_fn(3); put_fn(4); put_i32(4); put_i32(0); exp.push_back(0); put_i32(10);
    // Label : StrProperty = "abc"
    put_fn(5); put_fn(6); put_i32(8); put_i32(0); exp.push_back(0);
    put_i32(4); exp.push_back('a'); exp.push_back('b'); exp.push_back('c'); exp.push_back(0);
    put_fn(0);  // None

    const size_t orig_size = exp.size();
    u8 new_bool = 1;
    i32 new_cnt = 4242;
    std::array<u8, 4> cnt_bytes = {};
    std::memcpy(cnt_bytes.data(), &new_cnt, 4);

    check(patch_tagged_property_in_place(pkg, exp, "bFlag", std::span<const u8>(&new_bool, 1), err),
          "in-place patch flips legacy BoolProperty");
    check(patch_tagged_property_in_place(pkg, exp, "Count", cnt_bytes, err),
          "in-place patch updates IntProperty");
    check(exp.size() == orig_size, "in-place patching never changes export byte length");

    // Reject variable-length StrProperty!
    std::array<u8, 4> dummy = {1, 2, 3, 4};
    check(!patch_tagged_property_in_place(pkg, exp, "Label", dummy, err) &&
              err.find("not fixed-width") != std::string::npos,
          "in-place patch rejects variable-length StrProperty loudly");

    TaggedPropertyBlock after;
    check(decode_tagged_properties(pkg, exp, after, err) && after.props.size() == 3 &&
              after.props[0].vsl_value == "true" && after.props[1].vsl_value == "4242" &&
              after.props[2].vsl_value == "\"abc\"",
          "re-decoded export reflects exact in-place patches without corrupting StrProperty");

    const auto unchanged = exp;
    const std::array<u8, 1> nonbool{2};
    check(!patch_tagged_property_in_place(pkg, exp, "bFlag", nonbool, err) &&
          !rewrite_tagged_property(pkg, exp, "bFlag", nonbool, exp, err) && exp == unchanged,
          "non-boolean bytes cannot change legacy bool tags");
    check(!patch_tagged_property_in_place(pkg, exp, "Count.", cnt_bytes, err) &&
          !rewrite_tagged_property(pkg, exp, "Count.", cnt_bytes, exp, err) &&
          !rewrite_tagged_property(pkg, exp, "Label", dummy, exp, err) && exp == unchanged,
          "invalid paths and malformed strings preserve aliased output");
    auto duplicate = exp;
    duplicate.insert(duplicate.begin() + 55, exp.begin() + 26, exp.begin() + 55);
    auto ambiguous = duplicate;
    check(!patch_tagged_property_in_place(pkg, ambiguous, "Count", cnt_bytes, err) &&
          !rewrite_tagged_property(pkg, ambiguous, "Count", cnt_bytes, ambiguous, err) &&
          !remove_tagged_property(pkg, ambiguous, "Count", ambiguous, err) && ambiguous == duplicate,
          "ambiguous names and equal array indices cannot be edited or removed");
    PropertyWriteSpec spec;
    spec.name = "Count";
    spec.type_nodes = {{"StrProperty", 0}};
    spec.payload = encode_fstring_bytes("abc");
    check(!add_or_replace_tagged_property(pkg, exp, spec, exp, err) && exp == unchanged,
          "tag replacement cannot change the type");
    spec.type_nodes = {{"BoolProperty", 0}};
    check(!encode_tagged_property(pkg, spec, ambiguous, err), "bool tags cannot carry raw payload bytes");
    auto protected_pkg = pkg;
    protected_pkg.names[3] = spec.name = "SourceModels";
    spec.type_nodes = {{"IntProperty", 0}};
    spec.payload.assign(cnt_bytes.begin(), cnt_bytes.end());
    check(!patch_tagged_property_in_place(protected_pkg, exp, spec.name, cnt_bytes, err) &&
          !rewrite_tagged_property(protected_pkg, exp, spec.name, cnt_bytes, exp, err) &&
          !remove_tagged_property(protected_pkg, exp, spec.name, exp, err) &&
          !add_or_replace_tagged_property(protected_pkg, exp, spec, exp, err) && exp == unchanged,
          "layout selectors are protected at every tagged edit entry point");
    check(rewrite_tagged_property(pkg, exp, "Label", encode_fstring_bytes("expanded"), exp, err) &&
          exp.size() > unchanged.size() && rewrite_tagged_property(pkg, exp, "Label", encode_fstring_bytes("abc"), exp, err) &&
          exp == unchanged, "aliased variable-width field rewrites are reversible");

    // Legacy ArrayProperty(StructProperty) with leading inner FPropertyTag (2x pre-LWC Vector)
    PackageData arr_pkg;
    arr_pkg.summary.legacy_file_version = -7;
    arr_pkg.summary.ue4_version = 522;
    arr_pkg.summary.ue5_version = 0;
    arr_pkg.names = {"None", "Points", "ArrayProperty", "StructProperty", "Vector"};
    std::vector<u8> ab;
    auto ap32 = [&](u32 v) { size_t o = ab.size(); ab.resize(o + 4); std::memcpy(ab.data() + o, &v, 4); };
    auto api32 = [&](i32 v) { u32 u = 0; std::memcpy(&u, &v, 4); ap32(u); };
    auto apf32 = [&](float v) { size_t o = ab.size(); ab.resize(o + 4); std::memcpy(ab.data() + o, &v, 4); };
    auto apfn = [&](u32 idx) { ap32(idx); ap32(0); };

    // Build payload first so we know exact outer Size
    std::vector<u8> apay;
    auto pp32 = [&](u32 v) { size_t o = apay.size(); apay.resize(o + 4); std::memcpy(apay.data() + o, &v, 4); };
    auto ppi32 = [&](i32 v) { u32 u = 0; std::memcpy(&u, &v, 4); pp32(u); };
    auto ppf32 = [&](float v) { size_t o = apay.size(); apay.resize(o + 4); std::memcpy(apay.data() + o, &v, 4); };
    auto ppfn = [&](u32 idx) { pp32(idx); pp32(0); };
    pp32(2);        // count = 2
    ppfn(1);        // inner tag Name = "Points"
    ppfn(3);        // inner tag Type = "StructProperty"
    ppi32(24);      // inner Size = 2 * 12
    ppi32(0);       // inner ArrayIndex = 0
    ppfn(4);        // inner StructName = "Vector"
    apay.insert(apay.end(), 16, 0);  // StructGuid
    apay.push_back(0);               // HasPropertyGuid = 0
    ppf32(1.0f); ppf32(2.0f); ppf32(3.0f);
    ppf32(4.0f); ppf32(5.0f); ppf32(6.0f);

    apfn(1); apfn(2);                       // Points : ArrayProperty
    api32(static_cast<i32>(apay.size()));   // Size
    api32(0);                               // ArrayIndex
    apfn(3);                                // InnerType = "StructProperty"
    ab.push_back(0);                        // HasPropertyGuid = 0
    ab.insert(ab.end(), apay.begin(), apay.end());
    apfn(0);                                // None
    (void)apf32;

    TaggedPropertyBlock arr_blk;
    check(decode_tagged_properties(arr_pkg, ab, arr_blk, err) && arr_blk.props.size() == 1 &&
              arr_blk.props[0].vsl_value ==
                  "[{ X = 1.0, Y = 2.0, Z = 3.0 }, { X = 4.0, Y = 5.0, Z = 6.0 }]",
          "legacy ArrayProperty(StructProperty) with inner FPropertyTag decodes pre-LWC Vector array");

    // Unversioned cooked package OverrideVersion support
    std::vector<u8> unv;
    auto up32 = [&](u32 v) { size_t o = unv.size(); unv.resize(o + 4); std::memcpy(unv.data() + o, &v, 4); };
    auto upi32 = [&](i32 v) { u32 u = 0; std::memcpy(&u, &v, 4); up32(u); };
    up32(kUePackageMagic);
    upi32(-8); upi32(0); upi32(0); upi32(0); upi32(0);  // lf=-8, ue3=0, ue4=0, ue5=0, licensee=0 (unversioned!)
    up32(0);         // CustomVersions = 0
    upi32(100);      // TotalHeaderSize
    upi32(0);        // Folder = ""
    up32(0x80000000u);  // PKG_FilterEditorOnly (cooked)
    upi32(0); upi32(0);  // Name
    upi32(0); upi32(0);  // SoftObjectPaths (UE5 >= 1008 when overridden to 1012)
    upi32(0); upi32(0);  // GatherableTextData (UE4 >= 459 when overridden to 522)
    upi32(0); upi32(0); upi32(0); upi32(0);  // Export, Import
    PackageData unv_pkg;
    PackageReadOptions unv_opts{522, 1012, {}};
    check(read_ue_uasset(unv, unv_pkg, err, unv_opts) &&
              unv_pkg.summary.ue4_version == 522 && unv_pkg.summary.ue5_version == 1012,
          "unversioned cooked package applies PackageReadOptions OverrideVersion");
}

static void test_export_hygiene_gate() {
    auto clean = vsl::text::parse_text("package /demo/ue\nActor: UEObject {\n  Health: Int = 100\n}\n");
    check(!clean.diags.has_errors(), "clean model parses");
    auto rep_ok = vsl::ext::ue_asset::check_export_hygiene(clean.model);
    check(rep_ok.ok() && rep_ok.leaked_key_count == 0 && rep_ok.print_idempotent,
          "clean exported model passes hygiene gate");

    auto dirty = vsl::text::parse_text(
        "package /demo/ue\nActor: UEObject {\n  __fieldTags = 1\n  __TRUNCATED_0 = 2\n}\n");
    check(!dirty.diags.has_errors(), "dirty model parses");
    auto rep_bad = vsl::ext::ue_asset::check_export_hygiene(dirty.model);
    check(!rep_bad.ok() && rep_bad.leaked_key_count == 2,
          "hygiene gate catches leaked internal bookkeeping keys");
    check(vsl::ext::ue_asset::is_internal_bookkeeping_key("__note") &&
              !vsl::ext::ue_asset::is_internal_bookkeeping_key("__nativeName"),
          "bookkeeping predicate filters internal keys without blocking native payload keys");
}

static void test_codec_layers() {
    const std::string root = std::string(VSL_UE_EXT_DIR) + "/tests/fixtures/codecs/";
    const std::string target = "/Script/TestModule.Item";
    CodecRegistry reg;
    std::string err;
    CodecDirectories dirs{{root + "additions"}, {root + "fork"}, {root + "project"}};
    check(reg.load_directories(dirs, err), "load nested additions and both override layers");
    auto item = reg.find_for_class(target);
    check(item && item->fields.size() == 1 && item->fields[0].name == "ProjectValue",
          "project replaces the entire fork layout");
    CodecDirectories bad{{std::string(VSL_UE_EXT_DIR) + "/profiles/built-in/serialization/codecs"}, {},
                         {root + "project", root + "fork"}};
    check(!reg.load_directories(bad, err) && err.find("duplicate TargetClass") != std::string::npos &&
          !reg.find_for_class("/Script/Engine.DataTable") && reg.find_for_class(target) == item,
          "duplicate in last layer leaves the complete old registry intact");
    CodecRegistry empty;
    check(!empty.load_directories({{}, {}, {root + "project"}}, err), "override must match existing target");
    host::ExtensionHost host;
    auto ext = std::make_shared<UeAssetExtension>(std::string(VSL_UE_EXT_DIR) + "/profiles");
    dirs.project_overrides.clear();
    ext->codec_directories = dirs;
    check(host.load_extension(ext, err) && ext->codecs().find_for_class(target) &&
          ext->codecs().find_for_class(target)->name == "ForkTail", "host mounts nested project and fork roots");
    PackageData pkg;
    pkg.imports.push_back({"/Script/CoreUObject", "Package", 0, "/Script/Other", "", false});
    pkg.imports.push_back({"/Script/CoreUObject", "Class", -1, "MetaData", "", false});
    ExportEntry exp{};
    exp.class_index = -2;
    check(ext->codecs().read_export_tail(pkg, exp, {}).status == TailReadResult::Status::Empty,
          "empty tail reported separately");
    check(ext->codecs().read_export_tail(pkg, exp, std::vector<u8>{1}).status == TailReadResult::Status::Unregistered,
          "same short name in another UE module cannot capture a built-in reader");
}

static void test_read_extensions() {
    CodecRegistry reg;
    std::string err;
    CodecRegistry direct;
    direct.set_super_resolver([](std::string_view) { return "/Script/Test.Base"; });
    check(direct.load_schema_text(R"(package /test/codecs
        Base : CodecSchema { TargetClass = "/Script/Test.Base", ExactClassOnly = true, X : CodecField { Wire = .IntProperty } }
    )", err) && direct.find_for_class("/Script/Test.Base") && !direct.find_for_class("/Script/Test.Derived"),
          "exact class layouts never consume subclass data");
    check(!reg.load_schema_text(R"(package /ue/bootstrap/codec
        A : CodecSchema { TargetClass = "Reserved", X : CodecField { Wire = .IntProperty } }
    )", err) && err.find("reserved bootstrap") != std::string::npos && !reg.find_for_class("Reserved"),
          "business codecs cannot occupy bootstrap packages");
    check(reg.load_schema_text(R"(package /project/mixed
        using /ue/bootstrap/codec
        using /other
        CodecSchema { }
        CodecField { }
        Mixed : /ue/bootstrap/codec/CodecSchema {
            TargetClass = "Mixed"
            NameProperty : /ue/bootstrap/codec/CodecField { Wire = /ue/bootstrap/codec/CodecWire.IntProperty }
            Label : /ue/bootstrap/codec/CodecField { Wire = .NameProperty }
        }
    )", err), "explicit codec package bypasses shadowing and unrelated imports");
    auto* mixed = reg.find_for_class("Mixed");
    check(mixed && mixed->fields.size() == 2 && mixed->fields[0].wire.kind == "IntProperty" &&
          mixed->fields[1].wire.kind == "NameProperty", "Wire enum scope is independent of field names");
    check(!reg.load_schema_text(R"(package /project/other
        using /other
        A : CodecSchema { TargetClass = "Other", X : CodecField { Wire = .IntProperty } }
    )", err) && err.find("/ue/bootstrap/codec/CodecSchema") != std::string::npos, "do not capture foreign schema types");
    check(!reg.load_schema_text(R"(package /project/shadow
        A : CodecSchema { TargetClass = "Other", X : CodecField { Wire = .IntProperty } }
        CodecField { }
    )", err) && err.find("/ue/bootstrap/codec/CodecField") != std::string::npos, "forward declarations shadow implicit field type");
    check(reg.load_schema_text(R"(package /test/reader
        Generic : CodecSchema { TargetClass = "Item", Code : CodecField { Wire = .ByteProperty } }
        Specific : CodecSchema {
            TargetClass = "/Script/TestModule.Item"
            Entries : CodecField {
                Wire = .MapProperty
                Key { Wire = .PackageIndex }
                Value {
                    Wire = .MapProperty
                    Key { Wire = .NameProperty }
                    Value { Wire = .StrProperty }
                }
            }
        }
        Local : CodecSchema { TargetClass = "BP_Item_C", Prefix = "None", Value : CodecField { Wire = .IntProperty } }
    )", err), "register per-module and local class codecs");
    check(!reg.load_schema_text(R"(package /test/rejected
        Other : CodecSchema { TargetClass = "Other", X : CodecField { Wire = .IntProperty } }
        Conflict : CodecSchema { TargetClass = "Item", X : CodecField { Wire = .IntProperty } }
    )", err) && !reg.find_for_class("Other"), "reject duplicate targets atomically");
    check(!reg.load_schema_text(R"(package /test/bad
        Bad : CodecSchema { TargetClass = "Other", X : CodecField { Wire = .MapProperty, Key { Wire = .IntProperty }, Value { Wire = .typo } } }
    )", err), "reject malformed nested map");
    check(!reg.load_schema_text(R"(package /test/check
        Bad : CodecSchema { TargetClass = "Bad", X : CodecField { Wire = .IntProperty, Wire = .UInt32Property } }
    )", err) && !reg.find_for_class("Bad") && err.find("duplicate member `Wire`") != std::string::npos,
          "reject duplicate Wire at object parsing before codec registration");
    for (std::string body : {
            "Wire = .FName", "Wire = .fname_idx", "Wire = .FString", "Wire = .TMap",
            "Wire = /other/CodecWire.IntProperty", "Wire = ..IntProperty", "Wire = IntProperty",
            "Wire = \"map<int32,int32>\"", "Wire = .MapProperty, Key { Wire = .IntProperty }",
            "Wire = .IntProperty, Element { Wire = .IntProperty }", "Wire = .ArrayProperty", "Wire = .Custom",
            "Wire = .IntProperty, CustomOp = \"unexpected\"",
            "Wire = .ArrayProperty, Element { Wire = .ByteProperty, When { MinUE5 = 1 } }",
            "Wire = .ByteProperty, When = \"UE5Ver >= 1000\"", "Wire = .IntProperty, When { MinCustom = 3 }",
            "Wire = .IntProperty, When { Custom = \"X\" }", "Wire = .IntProperty, When { AnyFlags = 0 }",
            "Wire = .IntProperty, When { HasCustom = \"X\", MissingCustom = \"X\" }"}) {
        auto src = "package /test/check\nBad : CodecSchema { TargetClass = \"Bad\", X : CodecField { " + body + " } }";
        check(!reg.load_schema_text(src, err) && !reg.find_for_class("Bad") && err.find("Bad.X") != std::string::npos,
              "reject conflicting declarations at registration: " + body);
    }
    check(reg.load_schema_text(R"(package /test/recursive
        Rows : CodecSchema {
            TargetClass = "Rows"
            Items : CodecField {
                Wire = .ArrayProperty
                Element { Wire = .MapProperty, Value { Wire = .ByteProperty }, Key { Wire = .IntProperty } }
            }
        }
    )", err), "nested layouts bind by member name");
    Model rows;
    std::vector<u8> row_data = {1,0,0,0, 1,0,0,0, 42,0,0,0, 7};
    check(reg.decode_tail("Rows", row_data, {}, rows, err) &&
          text::print_model(rows).find("key = 42") != std::string::npos, "read an array of maps");
    PackageData pkg;
    pkg.summary.ue5_version = 1000; // Legacy tags without a control extension byte.
    pkg.summary.saved_by = {5, 0, 0, 123, "test"};
    pkg.names = {"None", "Label"};
    pkg.imports.resize(2);
    pkg.imports[0].object_name = "/Script/TestModule";
    pkg.imports[1].object_name = "Item";
    pkg.imports[1].outer_index = -1;
    pkg.exports.resize(2);
    auto& exp = pkg.exports[0];
    exp.object_name = "Example";
    exp.class_index = -2;
    pkg.exports[1].object_name = "BP_Item_C";
    exp.raw_tail = {0,0,0,0, 0,0,0,0, // None
                    1,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, // GUID
                    1,0,0,0, 1,0,0,0, 1,0,0,0, 1,0,0,0, 0,0,0,0, 3,0,0,0,'o','k',0};
    SerializationContext context;
    auto text = text::print_model(export_package_tables(pkg, "/test/pkg", true, &reg, &context));
    check(text.find("SavedByEngineVersion") != std::string::npos && text.find("NativeFields") != std::string::npos &&
          text.find("\"Label\"") != std::string::npos && text.find("\"ok\"") != std::string::npos,
          "qualified class wins, nested values and version reach exported model");
    check(context.exports.size() == 2 && context.exports[0].tail.schema == "Specific" &&
          context.exports[0].raw_tail == exp.raw_tail, "context owns original bytes and schema");
    const auto asset = vsl::text::print_model(export_package_to_model(pkg, "/test/pkg", true, &reg, &context));
    check(asset.find("Example : /Script/TestModule.Item") != std::string::npos && asset.find("key = Example") != std::string::npos &&
          asset.find("key = \"Label\"") != std::string::npos &&
          asset.find("\"ok\"") != std::string::npos && asset.find("idx =") == std::string::npos &&
          asset.find("NativeFields") == std::string::npos && context.exports[0].raw_tail == exp.raw_tail,
          "native names and values appear in the object, not a serialization wrapper");
    auto material = pkg;
    material.imports[0].object_name = "/Script/Engine";
    material.imports[1].object_name = "Material";
    CodecRegistry custom;
    check(custom.load_schema_text(R"(package /test/material
        Surface : CodecSchema {
            TargetClass = /Script/Engine.Material
            Layers : CodecField {
                Wire = .ArrayProperty
                Element { Wire = .Record, Members {
                    Owner { Wire = .PackageIndex }
                    Count { Wire = .IntProperty }
                    Label { Wire = .NameProperty }
                    Note { Wire = .StrProperty }
                } }
            }
        }
    )", err), "custom material layout");
    const auto layers = vsl::text::print_model(export_package_to_model(material, "/test/pkg", true, &custom));
    check(layers.find("Owner = Example") != std::string::npos && layers.find("Label = \"Label\"") != std::string::npos &&
          layers.find("Note = \"ok\"") != std::string::npos, "preserve custom native fields on a known asset class");
    for (auto key : {"Specific", "DecodedTail", "RawHex", "TailHex", "#[RawTail", "TargetClass", "TailError"})
        check(text.find(key) == std::string::npos, std::string("asset omits ") + key);
    exp.raw_tail.push_back(42);
    auto raw = vsl::text::print_model(export_package_tables(pkg, "/test/pkg", true, &reg, &context));
    check(raw.find("unconsumed") == std::string::npos && raw.find("TailHex") == std::string::npos &&
          raw.find("NativeFields") == std::string::npos && context.exports[0].raw_tail == exp.raw_tail &&
          context.exports[0].tail.error.find("unconsumed") != std::string::npos,
          "partial codec retains raw bytes and diagnostic only in context");
    auto diagnostic = vsl::text::print_model(export_serialization_model(pkg, "/test/pkg", true, &reg));
    check(diagnostic.find("TailError") != std::string::npos && diagnostic.find("ObjectTailHex") != std::string::npos,
          "serialization view retains fallback diagnostics");
    CodecRegistry opaque;
    check(opaque.load_schema_text(R"(package /test/opaque
        Blob : CodecSchema { TargetClass = "Item", Payload : CodecField { Wire = .Bytes } }
    )", err), "register opaque payload");
    exp.raw_tail.resize(28); // Property terminator and GUID prefix.
    exp.raw_tail.insert(exp.raw_tail.end(), {2, 0, 0, 0, 0xab, 0xcd});
    auto hidden = vsl::text::print_model(export_package_tables(pkg, "/test/pkg", true, &opaque, &context));
    const auto body = vsl::text::print_model(export_package_to_model(pkg, "/test/pkg", true, &opaque, &context));
    check(body.find("Example : /Script/TestModule.Item") != std::string::npos && body.find("Payload") == std::string::npos &&
          context.exports[0].raw_tail == exp.raw_tail, "asset context retains opaque values outside the body");
    check(hidden.find("Payload") == std::string::npos && context.exports[0].tail.fields_vsl.find("Payload") != std::string::npos,
          "opaque fields stay in context");
    pkg.exports[1].raw_tail = {0xff};
    auto fallback = vsl::text::print_model(export_package_tables(pkg, "/test/pkg", true, nullptr, &context));
    check(fallback.find("TailHex") == std::string::npos && context.exports[0].tail.schema.empty() &&
          context.exports[0].raw_tail == exp.raw_tail && !context.exports[1].property_error.empty() &&
          context.exports[1].raw_tail == pkg.exports[1].raw_tail, "unknown reader and bad properties retain bytes outside asset");
    exp.class_index = 2;
    std::vector<u8> zero(4);
    using Status = TailReadResult::Status;
    check(reg.read_export_tail(pkg, exp, zero).status == Status::Decoded, "explicit prefix-free local class reads zero");
    exp.class_index = -2;
    zero[0] = 1;
    check(reg.read_export_tail(pkg, exp, zero).status == Status::Rejected, "reject truncated GUID");
    exp.class_index = -99;
    check(reg.read_export_tail(pkg, exp, zero).status == Status::Unregistered, "unknown class keeps raw tail");
}

static std::vector<u8> plain_payload_fixture() {
    std::vector<u8> bytes(64);
    const std::array<u8, 8> header{0xb7, 0x75, 0x63, 0x62, 0x9a, 0x8b, 0x80, 0x97};
    const std::array<u8, 32> digest{222, 248, 208, 133, 171, 152, 17, 23, 118, 125, 120, 59, 108, 228, 167, 70,
                                    15, 229, 139, 242, 68, 182, 128, 158, 44, 175, 1, 37, 53, 116, 48, 246};
    std::copy(header.begin(), header.end(), bytes.begin());
    bytes[15] = 1;
    bytes[23] = 11;
    bytes[31] = 75;
    std::copy(digest.begin(), digest.end(), bytes.begin() + 32);
    bytes.insert(bytes.end(), {'v','s','l','-','p','a','y','l','o','a','d'});
    return bytes;
}

static void test_additional_property_packages(const std::vector<u8>& original) {
    using Buffer = std::vector<u8>;
    struct Case {
        std::string type;
        Buffer initial;
        std::string replacement;
        bool refuse_restore = false;
        std::vector<std::string> inner{};
    };
    const Case cases[] = {
        {"Int16Property", Buffer(2), "-32768"},
        {"UInt16Property", Buffer(2), "65535"},
        {"Int64Property", Buffer(8), "-9223372036854775807"},
        {"AnsiStrProperty", Buffer(4), "\"Plain\""},
        {"Utf8StrProperty", Buffer(4), "\"中\""},
        {"FieldPathProperty", {1,0,0,0,1,0,0,0,0,0,0,0}, "{ Path = [] }", true},
        {"DelegateProperty", {2,0,0,0,1,0,0,0,0,0,0,0}, "{ Object = null, Function = \"None\" }", true},
        {"SoftClassProperty", Buffer(20), "{ Package = \"None\", Asset = \"ObjA\", SubPath = \"\" }"},
        {"ClassProperty", {2,0,0,0}, "null", true},
        {"WeakObjectProperty", {2,0,0,0}, "null", true},
        {"InterfaceProperty", {2,0,0,0}, "null", true},
        {"FloatProperty", {0,0,0,128}, "1.5"},
        {"DoubleProperty", {0,0,0,0,0,0,0,128}, "1.5"},
        {"ArrayProperty", Buffer(4), "[-32, 127]", false, {"Int16Property"}},
        {"SetProperty", Buffer(8), "[17, 65535]", false, {"UInt16Property"}},
        {"MapProperty", Buffer(8), "[{ key = 2, val = 1.5 }]", false, {"Int64Property", "FloatProperty"}},
        {"OptionalProperty", Buffer(4), "{ Value = 1.5 }", false, {"DoubleProperty"}},
    };
    std::vector<std::string> names{"Probe"};
    for (const auto& c : cases) names.push_back(c.type);
    std::string error;
    Buffer base;
    std::vector<i32> indices;
    PackageData pkg;
    if (!append_ue_uasset_names(original, names, base, indices, error) || !read_ue_uasset(base, pkg, error) || pkg.exports.size() != 2)
        return check(false, "additional field fixture: " + error);

    const auto exercise = [&](const Case& c) {
        PropertyWriteSpec spec;
        spec.name = "Probe";
        spec.type_nodes = {{c.type, static_cast<i32>(c.inner.size())}};
        for (const auto& name : c.inner) spec.type_nodes.push_back({name, 0});
        spec.payload = c.initial;
        ExportRewrite added;
        Buffer bytes;
        PackageData before;
        TaggedPropertyBlock block;
        if (!add_or_replace_tagged_property(pkg, pkg.exports[0].raw_tail, spec, added.bytes, error) ||
            !rewrite_ue_uasset_exports(base, std::span(&added, 1), bytes, error) || !read_ue_uasset(bytes, before, error) ||
            before.exports.size() != 2 || !decode_tagged_properties(before, before.exports[0].raw_tail, block, error) ||
            block.props.size() != 4 || block.props.back().raw_value != c.initial || block.props.back().opaque_value) return false;
        const auto& p = block.props.back();
        const auto parse = [](const std::string& s) { return text::parse_text("Probe = " + s); };
        const auto start = parse(p.vsl_value), next = parse(c.replacement);
        if (next.diags.has_errors() || start.diags.has_errors() || next.model.structural_equals(start.model)) return false;
        if (c.type == "FloatProperty" || c.type == "DoubleProperty") {
            constexpr auto path = "/game/asset";
            for (auto view : {PackageEditView::Fields, PackageEditView::Asset}) {
                Model fields;
                Buffer result{42};
                if (!export_ue_edit_model(bytes, path, view, fields, error) ||
                    !rewrite_ue_edit_model(bytes, path, wire::decode(wire::encode(fields)), result, error) || result != bytes) return false;
                auto source = text::print_model(fields);
                const auto pos = source.find("\"-0.0\"");
                if (pos == source.npos) return false;
                source.replace(pos, 6, "0.0");
                const auto legacy = text::parse_text(source);
                result = {42};
                if (legacy.diags.has_errors() || rewrite_ue_edit_model(bytes, path, legacy.model, result, error) ||
                    error.empty() || result != Buffer{42}) return false;
            }
        }
        auto prepare = [&](const PackageData& data, const Model& m, ExportRewrite& edit) {
            FieldEdit field{p.name, 0, c.type, m, m.value_of_entry(m.root_entries.at(0))};
            if (!c.inner.empty()) {
                ExportRewrite sentinel{77, {42}};
                if (prepare_field_edit(data, 0, field, sentinel, error) || error.empty() ||
                    sentinel.export_index != 77 || sentinel.bytes != Buffer{42}) return false;
                field.allow_container_changes = true;
            }
            return prepare_field_edit(data, 0, field, edit, error);
        };
        ExportRewrite edit{77, {42}};
        if (c.type == "DelegateProperty" || c.type == "FieldPathProperty") {
            auto invalid = parse(c.type == "DelegateProperty" ? "{ Object = \"Export:2:ObjA\", Function = \"Health\" }" : "{ Path = [\"Stats\"] }");
            if (invalid.diags.has_errors() || prepare(before, invalid.model, edit) || error.empty() || edit.bytes != Buffer{42}) return false;
        }
        const bool ok = prepare(before, wire::decode(wire::encode(next.model)), edit);
        Buffer output, restored;
        PackageData after;
        TaggedPropertyBlock updated;
        PackageEditReceipt record;
        PackageReadOptions capture;
        capture.receipt = &record;
        if (!ok || !rewrite_ue_uasset_exports(bytes, std::span(&edit, 1), output, error, capture) || output == bytes ||
            !read_ue_uasset(output, after, error) || after.exports.size() != 2 || after.exports[1].raw_tail != pkg.exports[1].raw_tail ||
            !decode_tagged_properties(after, after.exports[0].raw_tail, updated, error) || updated.props.size() != block.props.size() ||
            updated.remaining_tail != block.remaining_tail || updated.props.back().type_display != p.type_display ||
            updated.props.back().raw_value == c.initial || !parse(updated.props.back().vsl_value).model.structural_equals(next.model) ||
            !std::ranges::equal(std::span(before.exports[0].raw_tail).first(p.tag_offset),
                                std::span(after.exports[0].raw_tail).first(updated.props.back().tag_offset))) return false;
        ExportRewrite reverse{77, {42}};
        error.clear();
        const bool allowed = prepare(after, wire::decode(wire::encode(start.model)), reverse);
        if (c.refuse_restore) {
            const auto reason = c.type == "DelegateProperty" ? "delegate rebinding requires a verified function signature" :
                c.type == "FieldPathProperty" ? "field path requires a verified declaration" : "unsupported reference type for assignment";
            if (allowed || !error.starts_with(reason) ||
                reverse.export_index != 77 || reverse.bytes != Buffer{42}) return false;
            FieldEdit field{p.name, 0, c.type, start.model, start.model.value_of_entry(start.model.root_entries.front())};
            field.undo = &record;
            PackageReadOptions undo;
            undo.undo = &record;
            if (prepare_field_edit(after, 0, field, reverse, error) || !read_ue_uasset(output, after, error, undo)) return false;
            auto other = after;
            other.undo_source.clear();
            if (prepare_field_edit(other, 0, field, reverse, error) || reverse.bytes != Buffer{42}) return false;
            field.ordinal = 0;
            if (prepare_field_edit(after, 0, field, reverse, error) || reverse.bytes != Buffer{42}) return false;
            field.ordinal = block.props.size() - 1;
            if (!prepare_field_edit(after, 0, field, reverse, error) || reverse.bytes != before.exports[0].raw_tail) return false;
            restored = {42};
            if (rewrite_ue_uasset_exports(output, std::span(&reverse, 1), restored, error) || restored != Buffer{42} ||
                rewrite_ue_uasset_exports(bytes, std::span(&reverse, 1), restored, error, undo) || restored != Buffer{42}) return false;
            auto wrong = reverse;
            wrong.bytes = edit.bytes;
            if (rewrite_ue_uasset_exports(output, std::span(&wrong, 1), restored, error, undo) || restored != Buffer{42}) return false;
            return rewrite_ue_uasset_exports(output, std::span(&reverse, 1), restored, error, undo) && restored == bytes;
        }
        return allowed && rewrite_ue_uasset_exports(output, std::span(&reverse, 1), restored, error) && restored == bytes;
    };
    for (const auto& c : cases) {
        error.clear();
        const bool ok = exercise(c);
        check(ok, "additional package field " + c.type + ": " + error);
    }
}

static std::vector<u8> test_real_uasset_incremental_rewrite_and_saved_hash() {
    auto pu32 = [](std::vector<u8>& b, u32 v) {
        size_t o = b.size(); b.resize(o + 4); std::memcpy(b.data() + o, &v, 4);
    };
    auto pi32 = [&](std::vector<u8>& b, i32 v) { u32 u = 0; std::memcpy(&u, &v, 4); pu32(b, u); };
    auto pu64 = [](std::vector<u8>& b, u64 v) {
        size_t o = b.size(); b.resize(o + 8); std::memcpy(b.data() + o, &v, 8);
    };
    auto pi64 = [&](std::vector<u8>& b, std::int64_t v) { u64 u = 0; std::memcpy(&u, &v, 8); pu64(b, u); };
    auto pfstr = [&](std::vector<u8>& b, std::string_view s) {
        if (s.empty()) { pi32(b, 0); return; }
        pi32(b, static_cast<i32>(s.size() + 1));
        b.insert(b.end(), s.begin(), s.end());
        b.push_back(0);
    };
    auto pfname = [&](std::vector<u8>& b, i32 idx) { pi32(b, idx); pi32(b, 0); };
    auto ptype = [&](std::vector<u8>& b, i32 idx, i32 inner) { pfname(b, idx); pi32(b, inner); };

    // NameMap: 0=None, 1=Title, 2=StrProperty, 3=Health, 4=IntProperty, 5=Stats, 6=StructProperty, 7=FStats, 8=ObjA, 9=ObjB
    const std::vector<std::string> names = {
        "None", "Title", "StrProperty", "Health", "IntProperty",
        "Stats", "StructProperty", "FStats", "ObjA", "ObjB"
    };

    // Export 0: UE5.4+ tagged props: Title="Hi", Stats={Health=42}, Health=123, None
    std::vector<u8> struct_body;
    pfname(struct_body, 3);
    ptype(struct_body, 4, 0);
    pi32(struct_body, 4);
    struct_body.push_back(0);
    pi32(struct_body, 42);
    pfname(struct_body, 0);

    std::vector<u8> exp0;
    exp0.push_back(0);  // control_ext
    pfname(exp0, 1);
    ptype(exp0, 2, 0);
    std::vector<u8> hi = encode_fstring_bytes("Hi");
    pi32(exp0, static_cast<i32>(hi.size()));
    exp0.push_back(0);
    exp0.insert(exp0.end(), hi.begin(), hi.end());
    pfname(exp0, 5);
    ptype(exp0, 6, 1);
    ptype(exp0, 7, 0);
    pi32(exp0, static_cast<i32>(struct_body.size()));
    exp0.push_back(0);
    exp0.insert(exp0.end(), struct_body.begin(), struct_body.end());
    pfname(exp0, 3);
    ptype(exp0, 4, 0);
    pi32(exp0, 4);
    exp0.push_back(0);
    const size_t health_pos = exp0.size();
    pi32(exp0, 123);
    pfname(exp0, 0);
    const std::vector<u8> exp0_tail = {0xDE, 0xAD, 0xBE, 0xEF};
    exp0.insert(exp0.end(), exp0_tail.begin(), exp0_tail.end());

    const std::vector<u8> exp1 = {0x11, 0x22, 0x33, 0x44, 0x55};
    std::vector<u8> trailer;
    pu64(trailer, 0xD1C43B2E80A5F697ull);
    pu32(trailer, 2); pu32(trailer, 28); pu64(trailer, 0); pu32(trailer, 0);
    pu64(trailer, 0x29BFCA045138DE76ull);
    pu64(trailer, 48); pu32(trailer, kUePackageMagic);

    // Build real UE 5.8 FPackageFileSummary (Legacy=-8, UE4=522, UE5=1018)
    std::vector<u8> pkg_bytes;
    pu32(pkg_bytes, kUePackageMagic);
    pi32(pkg_bytes, -8);
    pi32(pkg_bytes, 864);
    pi32(pkg_bytes, 522);
    pi32(pkg_bytes, 1018);
    pi32(pkg_bytes, 0);
    pkg_bytes.resize(pkg_bytes.size() + 20, 0);  // SavedHash slot at byte 24
    const size_t total_hdr_pos = pkg_bytes.size();
    pi32(pkg_bytes, 0);  // TotalHeaderSize
    pu32(pkg_bytes, 0);  // CustomVersion count
    pfstr(pkg_bytes, "/Game/Test");
    pu32(pkg_bytes, 0);  // PackageFlags
    pi32(pkg_bytes, static_cast<i32>(names.size()));
    const size_t name_off_pos = pkg_bytes.size();
    pi32(pkg_bytes, 0);
    pi32(pkg_bytes, 0); pi32(pkg_bytes, 0);  // SoftObjectPaths
    pfstr(pkg_bytes, "");                    // LocalizationId
    pi32(pkg_bytes, 0); pi32(pkg_bytes, 0);  // GatherableTextData
    pi32(pkg_bytes, 2);
    const size_t export_off_pos = pkg_bytes.size();
    pi32(pkg_bytes, 0);
    pi32(pkg_bytes, 0);
    const size_t import_off_pos = pkg_bytes.size();
    pi32(pkg_bytes, 0);
    pkg_bytes.resize(pkg_bytes.size() + 16, 0);  // VerseCells
    pi32(pkg_bytes, 0);  // MetaDataOffset
    pi32(pkg_bytes, 0);  // DependsOffset
    pkg_bytes.resize(pkg_bytes.size() + 8, 0);   // SoftPackageRefs
    pi32(pkg_bytes, 0);  // SearchableNamesOffset
    pi32(pkg_bytes, 0);  // ThumbnailTableOffset
    pkg_bytes.resize(pkg_bytes.size() + 8, 0);   // ImportTypeHierarchies
    pkg_bytes.resize(pkg_bytes.size() + 16, 0);  // PackageOwner
    pi32(pkg_bytes, 0);  // Generations
    pkg_bytes.resize(pkg_bytes.size() + 10, 0);  // SavedBy (3*u16 + u32)
    pfstr(pkg_bytes, "");
    pkg_bytes.resize(pkg_bytes.size() + 10, 0);  // CompatibleWith
    pfstr(pkg_bytes, "");
    pu32(pkg_bytes, 0);  // CompressionFlags
    pi32(pkg_bytes, 0);  // CompressedChunks
    pu32(pkg_bytes, 0);  // PackageSource
    pi32(pkg_bytes, 0);  // AdditionalPackagesToCook
    pi32(pkg_bytes, 0);  // AssetRegistryDataOffset
    const size_t bulk_off_pos = pkg_bytes.size();
    pi64(pkg_bytes, 0);  // BulkDataStartOffset
    pi32(pkg_bytes, 0);  // WorldTileInfoDataOffset
    pi32(pkg_bytes, 0);  // ChunkIDs
    pi32(pkg_bytes, 0); pi32(pkg_bytes, 0);  // PreloadDependencies
    pi32(pkg_bytes, static_cast<i32>(names.size()));  // NamesReferencedFromExportDataCount
    const size_t ptoc_off_pos = pkg_bytes.size();
    pi64(pkg_bytes, 0);  // PayloadTocOffset
    pi64(pkg_bytes, -1); // DataResourceOffset

    // NameMap (with 4-byte hashes)
    const i32 name_off = static_cast<i32>(pkg_bytes.size());
    std::memcpy(pkg_bytes.data() + name_off_pos, &name_off, 4);
    for (const auto& n : names) { pfstr(pkg_bytes, n); pu32(pkg_bytes, 0); }

    // ImportMap (empty)
    const i32 import_off = static_cast<i32>(pkg_bytes.size());
    std::memcpy(pkg_bytes.data() + import_off_pos, &import_off, 4);

    // ExportMap (2 exports, UE 5.8 layout)
    const i32 export_off = static_cast<i32>(pkg_bytes.size());
    std::memcpy(pkg_bytes.data() + export_off_pos, &export_off, 4);
    auto push_export = [&](i32 name_idx, size_t& ss_pos, size_t& so_pos) {
        pi32(pkg_bytes, 0); pi32(pkg_bytes, 0); pi32(pkg_bytes, 0); pi32(pkg_bytes, 0);
        pfname(pkg_bytes, name_idx);
        pu32(pkg_bytes, 0);
        ss_pos = pkg_bytes.size(); pu64(pkg_bytes, 0);
        so_pos = pkg_bytes.size(); pu64(pkg_bytes, 0);
        pkg_bytes.resize(pkg_bytes.size() + 12, 0);  // Forced/NotForClient/NotForServer
        pu32(pkg_bytes, 0);  // bIsInheritedInstance
        pu32(pkg_bytes, 0);  // PackageFlags
        pu32(pkg_bytes, 0);  // bNotAlwaysLoadedForEditorGame
        pu32(pkg_bytes, 0);  // bIsAsset
        pu32(pkg_bytes, 0);  // bGeneratePublicHash
        pkg_bytes.resize(pkg_bytes.size() + 20, 0);  // PreloadDependencies
        pu64(pkg_bytes, 0); pu64(pkg_bytes, 0);      // ScriptSerialization offsets
    };
    size_t e0_ss = 0, e0_so = 0, e1_ss = 0, e1_so = 0;
    push_export(9, e0_ss, e0_so);
    push_export(8, e1_ss, e1_so);

    const i32 total_hdr = static_cast<i32>(pkg_bytes.size());
    std::memcpy(pkg_bytes.data() + total_hdr_pos, &total_hdr, 4);

    const u64 off0 = pkg_bytes.size();
    pkg_bytes.insert(pkg_bytes.end(), exp0.begin(), exp0.end());
    const u64 off1 = pkg_bytes.size();
    pkg_bytes.insert(pkg_bytes.end(), exp1.begin(), exp1.end());
    const std::int64_t exports_end = static_cast<std::int64_t>(pkg_bytes.size());
    pkg_bytes.insert(pkg_bytes.end(), trailer.begin(), trailer.end());

    const u64 sz0 = exp0.size(), sz1 = exp1.size();
    std::memcpy(pkg_bytes.data() + e0_ss, &sz0, 8);
    std::memcpy(pkg_bytes.data() + e0_so, &off0, 8);
    std::memcpy(pkg_bytes.data() + e1_ss, &sz1, 8);
    std::memcpy(pkg_bytes.data() + e1_so, &off1, 8);
    std::memcpy(pkg_bytes.data() + bulk_off_pos, &exports_end, 8);
    std::memcpy(pkg_bytes.data() + ptoc_off_pos, &exports_end, 8);

    RealPackageLayout orig_layout;
    std::string err;
    check(inspect_real_package_layout(pkg_bytes, orig_layout, err), "inspect_real_package_layout: " + err);
    check(orig_layout.has_saved_hash && orig_layout.saved_hash_pos == 24, "SavedHash slot at byte 24");
    check(orig_layout.has_bulk_data_start && orig_layout.bulk_data_start_offset == exports_end, "BulkDataStartOffset parsed");
    check(orig_layout.has_payload_toc && orig_layout.payload_toc_offset == exports_end, "PayloadTocOffset parsed");
    check(orig_layout.has_data_resource && orig_layout.data_resource_offset == -1, "DataResourceOffset parsed");
    check(update_package_saved_hash(pkg_bytes, orig_layout), "initial SavedHash computed");
    test_additional_property_packages(pkg_bytes);
    const std::vector<u8> prefix(pkg_bytes.begin(), pkg_bytes.begin() + exports_end);

    PackageData parsed;
    check(read_ue_uasset(pkg_bytes, parsed, err), "read synthetic UE 5.8 package: " + err);
    const std::string initial_hash = parsed.summary.saved_hash_hex;

    {
        constexpr auto path = "/game/asset";
        Model fields, raw, asset;
        check(export_ue_edit_model(pkg_bytes, path, PackageEditView::Asset, asset, err), "project asset: " + err);
        check(parsed.exports.size() == 2 && asset.root_entries.size() == 2 &&
              parsed.exports[0].object_name == "ObjB" && parsed.exports[1].object_name == "ObjA" &&
              asset.ref_simple_name(asset.entries[asset.root_entries.front()].head) == "ObjA", "display order leaked into package");
        check(export_ue_edit_model(pkg_bytes, path, PackageEditView::Fields, fields, err), "project editable fields: " + err);
        check(export_ue_edit_model(pkg_bytes, path, PackageEditView::Raw, raw, err), "project raw view: " + err);
        auto changed = [&](const Model& m, const std::string& from, const std::string& to) {
            auto source = text::print_model(m);
            const auto index = source.find(from);
            check(index != std::string::npos, "projected field present: " + from);
            if (index != std::string::npos) source.replace(index, from.size(), to);
            auto result = text::parse_text(source);
            check(!result.diags.has_errors(), "edited text parses");
            return std::move(result.model);
        };
        std::vector<u8> output;
        for (const auto* view : {&fields, &raw, &asset}) {
            auto binary = wire::decode(wire::encode(*view, true));
            check(rewrite_ue_edit_model(pkg_bytes, path, binary, output, err) && output == pkg_bytes,
                  "bound model no-op keeps full package identical: " + err);
        }
        const auto grows = changed(fields, "\"Hi\"", "\"Longer title\"");
        const auto nested = changed(grows, "Health = 42", "Health = 45");
        const auto delta = wire::decode_patch(wire::encode_patch(diff_models(fields, nested)));
        auto patched = apply_patch(fields, delta);
        check(patched.structural_equals(nested) && rewrite_ue_edit_model(pkg_bytes, path, patched, output, err),
              "delta updates nested and variable-size fields: " + err);
        Model result;
        check(output.size() > pkg_bytes.size() && export_ue_edit_model(output, path, PackageEditView::Fields, result, err) &&
              text::print_model(result).find("Health = 45") != std::string::npos &&
              text::print_model(result).find("Longer title") != std::string::npos,
              "both changes survive a fresh package projection");
        const auto edited = changed(changed(asset, "\"Hi\"", "\"Longer title\""), "Health = 42", "Health = 45");
        const auto applied = apply_patch(asset, wire::decode_patch(wire::encode_patch(diff_models(asset, edited))));
        std::vector<u8> candidate;
        check(rewrite_ue_edit_model(pkg_bytes, path, applied, candidate, err) && candidate == output,
              "asset value edits match physical edits byte for byte: " + err);
        auto legacy = changed(changed(changed(edited, "using /Script/CoreUObject", ""),
            "ObjA : Class", "ObjA : /Script/CoreUObject.Class"), "ObjB : Class", "ObjB : /Script/CoreUObject.Class");
        std::reverse(legacy.root_entries.begin(), legacy.root_entries.end());
        check(!rewrite_ue_edit_model(pkg_bytes, path, legacy, candidate, err) && candidate == output,
              "old asset ordering must not change the projection used for validation");
        for (const auto& invalid : {changed(edited, "ObjA", "ObjC"), changed(edited, "ObjA : Class", "ObjA : ObjB"),
                                   changed(edited, "using /Script/CoreUObject", "using /Script/Other"),
                                   changed(edited, "using /Script/CoreUObject", ""),
                                   changed(edited, "using /Script/CoreUObject", "using /Script/CoreUObject\nusing /Script/Other"),
                                   changed(asset, "\"Hi\"", "[1, 2]")})
            check(!rewrite_ue_edit_model(pkg_bytes, path, invalid, candidate, err) && candidate == output,
                  "invalid asset changes leave output intact");
        auto fixed = exp0;
        fixed[health_pos] = 125;
        check(rewrite_ue_edit_model(pkg_bytes, path, changed(raw, bytes_to_hex(exp0), bytes_to_hex(fixed)), output, err) &&
              output.size() == pkg_bytes.size() && output[off0 + health_pos] == 125,
              "same-size scalar raw edit succeeds: " + err);
        const std::vector<u8> sentinel{7, 8, 9};
        output = sentinel;
        auto stale = pkg_bytes;
        stale[exports_end] ^= 1;
        check(!rewrite_ue_edit_model(stale, path, edited, output, err) && output == sentinel &&
              err.find("SourceBlake3") != std::string::npos, "asset binding covers untouched regions");
        check(!rewrite_ue_edit_model(stale, path, nested, output, err) && err.find("SourceBlake3") != std::string::npos,
              "binding covers even bytes outside SavedHash");
        check(!rewrite_ue_edit_model(pkg_bytes, path, export_package_to_model(parsed, path), output, err),
              "an unbound display model cannot save");
        check(!rewrite_ue_edit_model(pkg_bytes, path, changed(nested, "ObjA", "ObjC"), output, err),
              "mixed permitted and unsupported edits fail as a unit");
        check(!rewrite_ue_edit_model(pkg_bytes, path, changed(fields, "\"Hi\"", "true"), output, err),
              "field type mismatch refused");
        check(!rewrite_ue_edit_model(pkg_bytes, path, changed(raw, bytes_to_hex(exp1), "1122334456"), output, err),
              "opaque export cannot be patched as a raw buffer");
        fixed.back() ^= 1;
        check(!rewrite_ue_edit_model(pkg_bytes, path, changed(raw, bytes_to_hex(exp0), bytes_to_hex(fixed)), output, err),
              "raw native tail edits cannot ride a scalar patch");
        auto duplicate = parsed;
        duplicate.exports[1].object_name = duplicate.exports[0].object_name;
        size_t target = 0;
        check(!select_export(duplicate, "ObjB", target, err) && !select_export(duplicate, "", target, err) &&
              !select_export(duplicate, "9999999999999999999999", target, err) &&
              select_export(duplicate, "1", target, err) && target == 1, "ambiguous names require an exact numeric index");
        const auto v = text::parse_text("Value = 52").model;
        const auto vid = v.value_of_entry(v.root_entries.front());
        ExportRewrite single;
        check(prepare_field_edit(parsed, 0, {"Stats.Health", -1, "IntProperty", v, vid}, single, err) &&
              !prepare_field_edit(parsed, 0, {"Stats.Health", -1, "FloatProperty", v, vid}, single, err) &&
              !prepare_field_edit(parsed, 0, {"Stats.Health", 2, "IntProperty", v, vid}, single, err),
              "typed nested edit rejects wrong tag and static array index");
        const std::array dup{single, single};
        check(!rewrite_ue_uasset_exports(pkg_bytes, dup, output, err), "duplicate rewrites refused");
        auto overlap = pkg_bytes;
        std::memcpy(overlap.data() + e1_so, &off0, 8);
        check(!rewrite_ue_uasset_exports(overlap, std::span(&single, 1), output, err), "overlapping exports refused");
        auto bad_script = pkg_bytes;
        const u64 end = sz0 + 1;
        std::memcpy(bad_script.data() + orig_layout.exports[0].script_end_pos, &end, 8);
        check(!rewrite_ue_uasset_exports(bad_script, std::span(&single, 1), output, err), "invalid script end refused");
        auto truncated = std::span<const u8>(pkg_bytes).first(off1 + 1);
        PackageData partial;
        check(!read_ue_uasset(truncated, partial, err), "truncated or split payload is not an empty export");
        check(output == sentinel, "failed writes never publish a partial output");
    }

    // 1) Nested Struct.Field in-place POD patch
    std::vector<u8> patched_in_place = pkg_bytes;
    i32 new_hp = 999;
    std::vector<u8> hp_bytes(4);
    std::memcpy(hp_bytes.data(), &new_hp, 4);
    check(patch_tagged_property_in_place(
              parsed,
              std::span<u8>(patched_in_place.data() + off0, sz0),
              "Stats.Health", hp_bytes, err),
          "nested Struct.Field in-place patch: " + err);
    check(update_package_saved_hash(patched_in_place, orig_layout), "update SavedHash after in-place patch");
    PackageData after_in_place;
    check(read_ue_uasset(patched_in_place, after_in_place, err), "re-read after in-place patch");
    check(after_in_place.summary.saved_hash_hex != initial_hash, "SavedHash changed after in-place patch");
    check(after_in_place.exports[1].raw_tail == exp1, "untouched export identical after in-place patch");

    // 2) Variable-length StrProperty rewrite (UTF-16LE longer string) + real uasset export shift
    std::vector<u8> new_exp0;
    const std::vector<u8> longer_str = encode_fstring_bytes("Hello World!");
    check(rewrite_tagged_property(parsed, exp0, "Title", longer_str, new_exp0, err),
          "rewrite_tagged_property(StrProperty): " + err);
    check(new_exp0.size() > exp0.size(), "new export grown after longer string");

    ExportRewrite edit;
    edit.export_index = 0;
    edit.bytes = new_exp0;
    std::vector<u8> rewritten;
    check(rewrite_ue_uasset_exports(pkg_bytes, std::span<const ExportRewrite>(&edit, 1), rewritten, err),
          "rewrite_ue_uasset_exports (grow): " + err);

    PackageData after_grow;
    RealPackageLayout grow_layout;
    check(read_ue_uasset(rewritten, after_grow, err), "re-read after grow: " + err);
    check(inspect_real_package_layout(rewritten, grow_layout, err), "inspect layout after grow");
    const std::int64_t delta = static_cast<std::int64_t>(new_exp0.size()) - static_cast<std::int64_t>(exp0.size());
    check(grow_layout.bulk_data_start_offset == exports_end + delta, "BulkDataStartOffset shifted");
    check(grow_layout.payload_toc_offset == exports_end + delta, "PayloadTocOffset shifted");
    check(after_grow.exports[1].serial_offset == off1 + static_cast<u64>(delta), "Export 1 offset shifted");
    check(after_grow.exports[1].raw_tail == exp1, "Export 1 bytes preserved verbatim");
    check(after_grow.summary.saved_hash_hex != initial_hash, "SavedHash updated after grow");
    check(std::equal(trailer.begin(), trailer.end(),
                     rewritten.end() - static_cast<std::ptrdiff_t>(trailer.size())),
          "trailing bytes preserved verbatim");

    TaggedPropertyBlock blk;
    check(decode_tagged_properties(after_grow, after_grow.exports[0].raw_tail, blk, err),
          "decode rewritten tagged properties: " + err);
    check(blk.props.size() == 3 && blk.props[0].vsl_value == "\"Hello World!\"",
          "rewritten StrProperty decoded cleanly");
    check(blk.remaining_tail == exp0_tail, "remaining tail preserved byte-for-byte after property rewrite");

    // 3) Re-verify SavedHash idempotence
    std::vector<u8> rehash = rewritten;
    check(update_package_saved_hash(rehash, grow_layout) && rehash == rewritten,
          "SavedHash matches BLAKE3-160 over [0, PayloadTocOffset) idempotently");

    // 4) Append unique names to real UE 5.8 NameMap (deduplicating existing entries)
    const std::vector<std::string> to_add = {"Title", "NewField", "NewTag"};
    std::vector<u8> with_names;
    std::vector<i32> new_indices;
    check(append_ue_uasset_names(rewritten, to_add, with_names, new_indices, err),
          "append_ue_uasset_names: " + err);
    check(new_indices.size() == 3 && new_indices[0] == 1 && new_indices[1] == 10 && new_indices[2] == 11,
          "append_ue_uasset_names deduplicates existing name and returns new indices");
    PackageData after_names;
    RealPackageLayout names_layout;
    check(read_ue_uasset(with_names, after_names, err), "re-read after NameMap append: " + err);
    check(inspect_real_package_layout(with_names, names_layout, err), "inspect layout after NameMap append");
    check(after_names.names.size() == 12 && after_names.names[10] == "NewField" && after_names.names[11] == "NewTag",
          "appended names visible in NameMap");
    check(after_names.exports[0].raw_tail == after_grow.exports[0].raw_tail &&
          after_names.exports[1].raw_tail == exp1,
          "both exports preserved verbatim after NameMap append");
    const std::int64_t hdr_delta = static_cast<std::int64_t>(with_names.size()) - static_cast<std::int64_t>(rewritten.size());
    check(names_layout.total_header_size == grow_layout.total_header_size + static_cast<u64>(hdr_delta),
          "TotalHeaderSize shifted after NameMap append");
    check(names_layout.bulk_data_start_offset == grow_layout.bulk_data_start_offset + hdr_delta &&
          names_layout.payload_toc_offset == grow_layout.payload_toc_offset + hdr_delta,
          "BulkDataStartOffset and PayloadTocOffset shifted after NameMap append");
    check(after_names.exports[1].serial_offset == after_grow.exports[1].serial_offset + static_cast<u64>(hdr_delta),
          "Export 1 serial_offset shifted after NameMap append");
    std::vector<u8> rehash_names = with_names;
    check(update_package_saved_hash(rehash_names, names_layout) && rehash_names == with_names,
          "SavedHash valid after NameMap append");

    // 5) Insert and update FVerySLObjectVersion CustomVersion metadata inside the .uasset
    std::vector<u8> with_cv;
    check(set_ue_uasset_custom_version(with_names, "VerySL",
                                       kVerySLDirtyRescanAssetRegistry | kVerySLDirtyResavePackage,
                                       with_cv, err),
          "insert VerySL CustomVersion: " + err);
    check(with_cv.size() == with_names.size() + 20, "optimized CustomVersion insertion adds 20 bytes");
    PackageData after_cv;
    RealPackageLayout cv_layout;
    check(read_ue_uasset(with_cv, after_cv, err), "re-read after CustomVersion insert: " + err);
    check(inspect_real_package_layout(with_cv, cv_layout, err), "inspect layout after CustomVersion insert");
    check(after_cv.summary.find_custom_version("VerySL") ==
              (kVerySLDirtyRescanAssetRegistry | kVerySLDirtyResavePackage),
          "VerySL CustomVersion flags readable");
    check(after_cv.names == after_names.names, "NameMap intact after CustomVersion insert");
    check(after_cv.exports[0].raw_tail == after_names.exports[0].raw_tail &&
          after_cv.exports[1].raw_tail == exp1,
          "exports intact after CustomVersion insert");
    check(cv_layout.total_header_size == names_layout.total_header_size + 20 &&
          cv_layout.bulk_data_start_offset == names_layout.bulk_data_start_offset + 20 &&
          cv_layout.payload_toc_offset == names_layout.payload_toc_offset + 20,
          "header/bulk/payload offsets shifted by +20 after CustomVersion insert");
    std::vector<u8> rehash_cv = with_cv;
    check(update_package_saved_hash(rehash_cv, cv_layout) && rehash_cv == with_cv,
          "SavedHash valid after CustomVersion insert");

    std::vector<u8> cleared_cv;
    check(set_ue_uasset_custom_version(with_cv, kVerySLCustomVersionGuidHex, kVerySLDirtyNone,
                                       cleared_cv, err),
          "update existing VerySL CustomVersion in-place: " + err);
    check(cleared_cv.size() == with_cv.size(), "in-place CustomVersion update preserves file size");
    PackageData after_clear;
    check(read_ue_uasset(cleared_cv, after_clear, err) &&
          after_clear.summary.find_custom_version("VerySL") == kVerySLDirtyNone,
          "cleared VerySL CustomVersion reads back as Clean (0)");

    // Referenced offsets belong to another file, even when their values fall inside this one.
    std::vector<u8> with_trailer(cleared_cv.begin(), cleared_cv.end() - trailer.size());
    const size_t trailer_start = with_trailer.size();
    const u64 kHeaderTag = 0xD1C43B2E80A5F697ull;
    const u64 kFooterTag = 0x29BFCA045138DE76ull;
    const u32 tr_ver = 2u;
    const u32 tr_num = 2u;
    const u32 tr_hlen = 28u + tr_num * 49u;
    const auto fcb = plain_payload_fixture();
    const u64 tr_plen = fcb.size();
    auto push_u64 = [](std::vector<u8>& b, u64 v) {
        size_t o = b.size(); b.resize(o + 8); std::memcpy(b.data() + o, &v, 8);
    };
    auto push_u32 = [](std::vector<u8>& b, u32 v) {
        size_t o = b.size(); b.resize(o + 4); std::memcpy(b.data() + o, &v, 4);
    };
    push_u64(with_trailer, kHeaderTag);
    push_u32(with_trailer, tr_ver);
    push_u32(with_trailer, tr_hlen);
    push_u64(with_trailer, tr_plen);
    push_u32(with_trailer, tr_num);
    // Entry 0: local (access_mode = 0), offset = 0 (relative to PayloadSegmentOffset)
    with_trailer.insert(with_trailer.end(), fcb.begin() + 32, fcb.begin() + 52);
    push_u64(with_trailer, 0u);
    push_u64(with_trailer, fcb.size());
    push_u64(with_trailer, fcb.size() - 64);
    with_trailer.resize(with_trailer.size() + 4, 0);
    with_trailer.push_back(0u);
    with_trailer.resize(with_trailer.size() + 20, 0xBB);
    push_u64(with_trailer, static_cast<u64>(trailer_start));
    push_u64(with_trailer, 8u);
    push_u64(with_trailer, 8u);
    with_trailer.resize(with_trailer.size() + 4, 0);
    with_trailer.push_back(1u);
    with_trailer.insert(with_trailer.end(), fcb.begin(), fcb.end());
    const u64 tr_len = static_cast<u64>(with_trailer.size() + 20 - trailer_start);
    push_u64(with_trailer, kFooterTag);
    push_u64(with_trailer, tr_len);
    push_u32(with_trailer, kUePackageMagic);

    PackageTrailerLayout tr_before;
    check(inspect_package_trailer(with_trailer, tr_before, err), "inspect_package_trailer: " + err);
    check(tr_before.version == 2 && tr_before.payloads.size() == 2 &&
          tr_before.payloads[0].access_mode == 0 && tr_before.payloads[1].access_mode == 1,
          "trailer v2 entries parsed accurately");

    {
        constexpr auto path = "/game/asset";
        PackageData pkg;
        check(read_ue_uasset(with_trailer, pkg, err), "read package with payloads: " + err);
        auto roundtrip = [&](const Model& model) {
            auto decoded = wire::decode(wire::encode(model));
            check(decoded.data_refs.size() == 3 && model.structural_equals(decoded) &&
                  text::print_model(decoded) == text::print_model(model), "local and external payload references survive VSLB");
            return decoded;
        };
        roundtrip(export_package_tables(pkg, path));
        for (auto view : {PackageEditView::Fields, PackageEditView::Raw}) {
            Model model;
            std::vector<u8> restored;
            check(export_ue_edit_model(with_trailer, path, view, model, err) &&
                  rewrite_ue_edit_model(with_trailer, path, roundtrip(model), restored, err) && restored == with_trailer,
                  "binary edit view preserves the package and its payload directory: " + err);
        }
    }

    std::vector<u8> tr_after_names;
    std::vector<i32> tr_idx;
    const std::vector<std::string> extra = {"TrailerCheckName"};
    check(append_ue_uasset_names(with_trailer, extra, tr_after_names, tr_idx, err),
          "append_ue_uasset_names with FPackageTrailer: " + err);
    const i64 tr_delta = static_cast<i64>(tr_after_names.size()) - static_cast<i64>(with_trailer.size());
    PackageTrailerLayout tr_after;
    check(inspect_package_trailer(tr_after_names, tr_after, err), "re-inspect trailer after NameMap append");
    check(tr_after.payloads[0].offset_in_file == 0, "local trailer entry stays relative (0)");
    auto same_trailer = [&](const auto& bytes) {
        return bytes.size() >= tr_len && std::equal(with_trailer.begin() + trailer_start, with_trailer.end(),
                                                     bytes.end() - tr_len);
    };
    check(tr_after.trailer_offset == trailer_start + tr_delta && tr_delta > 0 &&
          tr_after.payloads[1].offset_in_file == static_cast<i64>(trailer_start) && same_trailer(tr_after_names),
          "name insertion moves the trailer without changing external offsets");
    std::vector<u8> tr_grown;
    ExportRewrite tr_edit;
    tr_edit.export_index = 0;
    tr_edit.bytes = exp0;
    check(rewrite_ue_uasset_exports(with_trailer, std::span(&tr_edit, 1), tr_grown, err) &&
          tr_grown.size() < with_trailer.size() && same_trailer(tr_grown),
          "export resize preserves external offsets: " + err);
    check(set_ue_uasset_custom_version(with_trailer, "123456789abcdef0123456789abcdef0", 1, tr_grown, err) &&
          tr_grown.size() == with_trailer.size() + 20 && same_trailer(tr_grown),
          "version insertion preserves external offsets: " + err);
    auto bad = with_trailer;
    bad.back() ^= 1;
    tr_grown = {17};
    check(!rewrite_ue_uasset_exports(bad, std::span(&tr_edit, 1), tr_grown, err) && tr_grown == std::vector<u8>{17},
          "broken trailer footer prohibits rewriting");
    bad = with_trailer;
    bad[cv_layout.payload_toc_pos] ^= 1;
    check(!append_ue_uasset_names(bad, extra, tr_grown, tr_idx, err) && tr_grown == std::vector<u8>{17},
          "mismatched trailer directory prohibits relocation");
    for (auto pos : {size_t(24), size_t(tr_before.payload_segment_offset + 4), size_t(tr_before.payload_segment_offset + 64)}) {
        bad = with_trailer;
        bad[pos] ^= 1;
        check(!rewrite_ue_uasset_exports(bad, std::span(&tr_edit, 1), tr_grown, err) &&
              !append_ue_uasset_names(bad, extra, tr_grown, tr_idx, err) &&
              !set_ue_uasset_custom_version(bad, "VerySL", 1, tr_grown, err) && tr_grown == std::vector<u8>{17},
              "invalid package or payload digest prevents all three write paths");
    }
    return prefix;
}

static void test_l2b_full_type_encode_bootstrap_and_dirty_manifest() {
    std::string err;

    // 1) BootstrapRegistry-driven type nodes & add/replace/remove
    BootstrapRegistry reg;
    const std::string boot_text = R"(
package /ue/bootstrap/test
Snapshot : /ue/bootstrap/reflection/UEReflection {
    Version = 3
    Types = [
        { Path = "/Script/Test.Item", Kind = "Class", Fields = [
            { Name = "Tags", Kind = "ArrayProperty", Element = { Name = "Tags", Kind = "NameProperty" } }
            { Name = "Flags", Kind = "SetProperty", Element = { Name = "Flags", Kind = "IntProperty" } }
            { Name = "Counts", Kind = "MapProperty",
              Key = { Name = "Counts", Kind = "StrProperty" },
              Value = { Name = "Counts", Kind = "IntProperty" } }
            { Name = "Mode", Kind = "EnumProperty", Target = "/Script/Test.EMode" }
            { Name = "Owner", Kind = "ObjectProperty", Target = "/Script/CoreUObject.Object" }
            { Name = "Meta", Kind = "StructProperty", Target = "/Script/Test.FMeta" }
            { Name = "Score", Kind = "IntProperty" }
        ] }
    ]
}
)";
    check(reg.load_text(boot_text, err), "load bootstrap registry: " + err);

    PackageData pkg;
    pkg.summary.ue4_version = 522;
    pkg.summary.ue5_version = 1012;
    pkg.names = {
        "None", "Title", "StrProperty", "Tags", "ArrayProperty", "NameProperty",
        "Flags", "SetProperty", "IntProperty", "Counts", "MapProperty",
        "Mode", "EnumProperty", "EMode", "EMode::Fast",
        "Owner", "ObjectProperty", "Meta", "StructProperty", "FMeta",
        "Score", "Alpha", "Beta"
    };
    ImportEntry imp;
    imp.object_name = "HeroActor";
    pkg.imports.push_back(std::move(imp));

    auto put_u32 = [](std::vector<u8>& b, u32 v) {
        size_t o = b.size(); b.resize(o + 4); std::memcpy(b.data() + o, &v, 4);
    };
    auto put_i32 = [](std::vector<u8>& b, i32 v) {
        size_t o = b.size(); b.resize(o + 4); std::memcpy(b.data() + o, &v, 4);
    };
    auto put_fname = [&](std::vector<u8>& b, u32 idx) { put_u32(b, idx); put_u32(b, 0); };

    // Initial export: control_ext(0) + Title("Hi") + None + tail
    std::vector<u8> exp;
    exp.push_back(0u);
    {
        PropertyWriteSpec title_spec;
        title_spec.name = "Title";
        title_spec.type_nodes = {{"StrProperty", 0}};
        title_spec.payload = encode_fstring_bytes("Hi");
        std::vector<u8> enc;
        check(encode_tagged_property(pkg, title_spec, enc, err), "encode initial Title: " + err);
        exp.insert(exp.end(), enc.begin(), enc.end());
    }
    put_fname(exp, 0);
    const std::vector<u8> tail = {0xDE, 0xAD, 0xBE, 0xEF};
    exp.insert(exp.end(), tail.begin(), tail.end());

    // Add ArrayProperty(NameProperty) via bootstrap
    {
        std::vector<u8> n0, n1, arr_payload;
        check(encode_fname_bytes(pkg, "Alpha", n0, err) && encode_fname_bytes(pkg, "Beta", n1, err),
              "encode FName elems: " + err);
        check(encode_array_property_payload(pkg, {n0, n1}, arr_payload, err), "encode array: " + err);
        PropertyWriteSpec spec;
        spec.name = "Tags";
        spec.payload = std::move(arr_payload);
        std::vector<u8> next;
        check(add_or_replace_tagged_property_with_bootstrap(
                  pkg, reg, "/Script/Test.Item", exp, spec, next, err),
              "add Tags via bootstrap: " + err);
        exp.swap(next);
    }
    // Add SetProperty(IntProperty)
    {
        std::vector<u8> e0, e1, set_payload;
        put_i32(e0, 7); put_i32(e1, 42);
        check(encode_set_property_payload({e0, e1}, set_payload, err), "encode set: " + err);
        PropertyWriteSpec spec;
        spec.name = "Flags";
        spec.payload = std::move(set_payload);
        std::vector<u8> next;
        check(add_or_replace_tagged_property_with_bootstrap(
                  pkg, reg, "/Script/Test.Item", exp, spec, next, err),
              "add Flags via bootstrap: " + err);
        exp.swap(next);
    }
    // Add MapProperty(StrProperty, IntProperty)
    {
        std::vector<u8> v0, v1, map_payload;
        put_i32(v0, 3); put_i32(v1, 9);
        check(encode_map_property_payload({{encode_fstring_bytes("a"), v0}, {encode_fstring_bytes("b"), v1}},
                                          map_payload, err),
              "encode map: " + err);
        PropertyWriteSpec spec;
        spec.name = "Counts";
        spec.payload = std::move(map_payload);
        std::vector<u8> next;
        check(add_or_replace_tagged_property_with_bootstrap(
                  pkg, reg, "/Script/Test.Item", exp, spec, next, err),
              "add Counts via bootstrap: " + err);
        exp.swap(next);
    }
    // Add EnumProperty, ObjectProperty, StructProperty
    {
        std::vector<u8> enum_bytes;
        check(encode_enum_property_bytes(pkg, "EMode::Fast", enum_bytes, err), "encode enum: " + err);
        PropertyWriteSpec mode_spec;
        mode_spec.name = "Mode";
        mode_spec.payload = std::move(enum_bytes);
        std::vector<u8> next;
        check(add_or_replace_tagged_property_with_bootstrap(
                  pkg, reg, "/Script/Test.Item", exp, mode_spec, next, err),
              "add Mode via bootstrap: " + err);
        exp.swap(next);

        PropertyWriteSpec owner_spec;
        owner_spec.name = "Owner";
        owner_spec.payload = encode_object_property_bytes(-1);
        check(add_or_replace_tagged_property_with_bootstrap(
                  pkg, reg, "/Script/Test.Item", exp, owner_spec, next, err),
              "add Owner via bootstrap: " + err);
        exp.swap(next);

        PropertyWriteSpec inner;
        inner.name = "Score";
        inner.type_nodes = {{"IntProperty", 0}};
        put_i32(inner.payload, 123);
        std::vector<u8> struct_payload;
        check(encode_struct_property_payload(pkg, std::span<const PropertyWriteSpec>(&inner, 1),
                                             struct_payload, err),
              "encode struct payload: " + err);
        PropertyWriteSpec meta_spec;
        meta_spec.name = "Meta";
        meta_spec.payload = std::move(struct_payload);
        std::vector<std::string> req_names;
        collect_required_names(meta_spec, req_names);
        check(!req_names.empty() && req_names[0] == "None", "collect_required_names includes None");
        check(add_or_replace_tagged_property_with_bootstrap(
                  pkg, reg, "/Script/Test.Item", exp, meta_spec, next, err),
              "add Meta via bootstrap: " + err);
        exp.swap(next);
    }

    TaggedPropertyBlock blk;
    check(decode_tagged_properties(pkg, exp, blk, err), "decode added properties: " + err);
    check(blk.props.size() == 7, "all 7 properties present after add");
    if (blk.props.size() == 7) {
        check(blk.props[1].vsl_value == "[\"Alpha\", \"Beta\"]", "ArrayProperty(NameProperty) decoded");
        check(blk.props[2].vsl_value == "[7, 42]", "SetProperty(IntProperty) decoded");
        check(blk.props[3].vsl_value == "[{ key = \"a\", val = 3 }, { key = \"b\", val = 9 }]",
              "MapProperty(StrProperty, IntProperty) decoded");
        check(blk.props[4].vsl_value == "\"EMode::Fast\"", "EnumProperty decoded");
        check(blk.props[5].vsl_value == "\"Import:-1:HeroActor\"", "ObjectProperty decoded");
        check(blk.props[6].vsl_value == "{ Score = 123 }", "StructProperty decoded");
        check(blk.remaining_tail == tail, "remaining tail preserved after adds");
    }

    // Remove one property and verify others + tail intact
    std::vector<u8> removed;
    check(remove_tagged_property(pkg, exp, "Flags", removed, err), "remove Flags: " + err);
    TaggedPropertyBlock after_rm;
    check(decode_tagged_properties(pkg, removed, after_rm, err), "decode after remove: " + err);
    check(after_rm.props.size() == 6 && after_rm.props[2].name == "Counts", "Flags removed cleanly");
    check(after_rm.remaining_tail == tail, "remaining tail preserved after remove");

    // 2) Legacy UE5.3 tag roundtrip
    PackageData leg = pkg;
    leg.summary.ue5_version = 1009;
    PropertyWriteSpec leg_spec;
    leg_spec.name = "Score";
    leg_spec.type_nodes = {{"IntProperty", 0}};
    put_i32(leg_spec.payload, 77);
    std::vector<u8> leg_exp;
    std::vector<u8> leg_enc;
    check(encode_tagged_property(leg, leg_spec, leg_enc, err), "encode legacy tag: " + err);
    leg_exp.insert(leg_exp.end(), leg_enc.begin(), leg_enc.end());
    put_fname(leg_exp, 0);
    TaggedPropertyBlock leg_blk;
    check(decode_tagged_properties(leg, leg_exp, leg_blk, err), "decode legacy tag: " + err);
    check(leg_blk.props.size() == 1 && leg_blk.props[0].vsl_value == "77", "legacy tag value matches");

    // 3) DirtyManifest upsert / deduplicate / JSON roundtrip
    DirtyManifest dm;
    upsert_dirty_entry(dm, {"/Game/Data/Item.uasset", DirtyAction::RescanAssetRegistry, "tag changed", "aa"});
    upsert_dirty_entry(dm, {"/Game/Data/Item.uasset", DirtyAction::RescanAssetRegistry, "tag updated", "bb"});
    upsert_dirty_entry(dm, {"/Game/BP/Hero.uasset", DirtyAction::RecompileBlueprint, "graph edit", "cc"});
    check(dm.entries.size() == 2 && dm.entries[0].saved_hash_hex == "bb",
          "dirty manifest deduplicates by (package, action)");
    const std::string json_text = serialize_dirty_manifest(dm);
    DirtyManifest parsed_dm;
    check(parse_dirty_manifest(json_text, parsed_dm, err), "parse dirty manifest: " + err);
    check(parsed_dm.entries.size() == 2 &&
          parsed_dm.entries[0].action == DirtyAction::RescanAssetRegistry &&
          parsed_dm.entries[1].action == DirtyAction::RecompileBlueprint &&
          parsed_dm.entries[0].reason == "tag updated",
          "dirty manifest roundtrip matches");
}

static void test_atomic_write_file_and_history_pool() {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path root = fs::temp_directory_path() / "vsl_atomic_write_test";
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);

    const fs::path target = root / "sample.uasset";
    const fs::path history = root / "history";
    std::string err;
    AtomicWriteResult res;

    auto read_all = [](const fs::path& p) -> std::string {
        std::ifstream ifs(p, std::ios::binary);
        return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    };
    auto as_span = [](std::string_view s) {
        return std::span<const u8>(reinterpret_cast<const u8*>(s.data()), s.size());
    };

    check(atomic_write_file(target.string(), as_span("v1"), err, {}, &res), "atomic initial write: " + err);
    check(!res.replaced_existing && res.backup_path.empty(), "initial write marks replaced_existing=false");
    check(read_all(target) == "v1", "initial write content matches");

    check(atomic_write_file(target.string(), as_span("v2"), err, {}, &res), "atomic overwrite delete: " + err);
    check(res.replaced_existing && res.backup_path.empty(), "default overwrite deletes backup");
    check(read_all(target) == "v2", "overwrite content matches");

    size_t sidecar_count = 0;
    for (const auto& entry : fs::directory_iterator(root)) {
        if (entry.is_regular_file() && entry.path() != target) ++sidecar_count;
    }
    check(sidecar_count == 0, "no leftover tmp/bak files after default overwrite");

    AtomicWriteOptions hist_opts;
    hist_opts.history_dir = history.string();
    check(atomic_write_file(target.string(), as_span("v3"), err, hist_opts, &res),
          "atomic overwrite with history: " + err);
    check(res.replaced_existing && !res.backup_path.empty(), "history overwrite returns archived backup path");
    check(read_all(target) == "v3", "target updated to v3");
    check(fs::exists(res.backup_path) && read_all(res.backup_path) == "v2",
          "archived backup preserves previous v2 content");

    // History pruning keeps only the newest N backups per asset
    hist_opts.max_history_per_asset = 2;
    check(atomic_write_file(target.string(), as_span("v4"), err, hist_opts, &res), "atomic v4: " + err);
    check(atomic_write_file(target.string(), as_span("v5"), err, hist_opts, &res), "atomic v5: " + err);
    std::vector<std::string> hist_contents;
    for (const auto& entry : fs::directory_iterator(history)) {
        if (entry.is_regular_file()) hist_contents.push_back(read_all(entry.path()));
    }
    std::sort(hist_contents.begin(), hist_contents.end());
    check(hist_contents.size() == 2 && hist_contents[0] == "v3" && hist_contents[1] == "v4",
          "history pruning retains newest 2 backups (v3, v4)");

    // Multi-file atomic batch write (.uasset + .umap) with rollback on invalid target
    const fs::path map_target = root / "Level.umap";
    check(atomic_write_file(map_target.string(), as_span("map-v1"), err), "seed Level.umap: " + err);
    const std::vector<AtomicBatchItem> ok_batch = {
        {target.string(), as_span("v6")},
        {map_target.string(), as_span("map-v2")},
    };
    std::vector<AtomicWriteResult> batch_res;
    check(atomic_write_batch(ok_batch, err, hist_opts, &batch_res), "atomic batch ok: " + err);
    check(batch_res.size() == 2 && read_all(target) == "v6" && read_all(map_target) == "map-v2",
          "atomic batch updated both .uasset and .umap");

    const std::vector<AtomicBatchItem> bad_batch = {
        {target.string(), as_span("v7")},
        {map_target.string(), as_span("map-v3")},
        {"", as_span("bad")},
    };
    check(!atomic_write_batch(bad_batch, err, hist_opts), "atomic batch rejects empty target");
    check(read_all(target) == "v6" && read_all(map_target) == "map-v2",
          "rejected batch leaves .uasset and .umap untouched");

    const fs::path dup_target = root / "sample.uasset";
    const std::vector<AtomicBatchItem> dup_batch = {
        {target.string(), as_span("v7")},
        {dup_target.string(), as_span("v8")},
    };
    check(!atomic_write_batch(dup_batch, err, hist_opts), "atomic batch rejects duplicate target");
    auto invalid_opts = hist_opts;
    invalid_opts.temp_suffix += '\0';
    check(!atomic_write_file(target.string() + '\0' + "suffix", as_span("bad"), err) &&
          !atomic_write_file(target.string(), as_span("bad"), err, invalid_opts) && read_all(target) == "v6",
          "NUL cannot truncate an output or its staging path");

    const fs::path bad_history = root / "not-a-directory";
    std::ofstream(bad_history) << "sentinel";
    AtomicWriteOptions failed_opts = hist_opts;
    failed_opts.history_dir = bad_history.string();
    const std::vector<AtomicBatchItem> failed = {{target.string(), as_span("v7"), false},
                                                 {map_target.string(), as_span("map-v3")}};
    check(!atomic_write_batch(failed, err, failed_opts, &batch_res) && batch_res.empty() &&
          read_all(target) == "v6" && read_all(map_target) == "map-v2" && read_all(bad_history) == "sentinel",
          "failed history copy rolls both originals back before publishing");
    auto conflicts = [&](const fs::path& a, const fs::path& b) {
        const AtomicBatchItem pair[] = {{a.string(), as_span("bad1")}, {b.string(), as_span("bad2")}};
        return !atomic_write_batch(pair, err) && read_all(target) == "v6";
    };
    check(conflicts(target, history) && fs::is_directory(history), "cannot replace a directory with a file");
    check(conflicts(target, root / "missing" / ".." / target.filename()), "canonical aliases conflict");
    check(conflicts(root / "new", root / "new" / "file") && !fs::exists(root / "new"), "file and parent conflict");
    fs::create_hard_link(target, root / "alias", ec);
    if (!ec) check(conflicts(target, root / "alias"), "two paths to the same file conflict");
    fs::create_symlink(target, root / "link", ec);
    if (!ec) check(!atomic_write_file((root / "link").string(), as_span("bad"), err) && read_all(target) == "v6",
                   "reject a symbolic link target");

    DirtyManifest dm;
    upsert_dirty_entry(dm, {"/Game/Test.uasset", DirtyAction::ResavePackage, "atomic check", "00"});
    const fs::path dm_path = root / "dirty.json";
    check(save_dirty_manifest(dm_path.string(), dm, err), "atomic save_dirty_manifest: " + err);
    DirtyManifest dm_loaded;
    check(load_dirty_manifest(dm_path.string(), dm_loaded, err) && dm_loaded.entries.size() == 1,
          "reload atomic dirty manifest: " + err);

    fs::remove_all(root, ec);
}

static void test_payload_index_and_data_ref_extensions(const std::vector<u8>& prefix) {
    namespace fs = std::filesystem;
    std::string err;

    // 1) Parse structured @ data-ref with params and digest
    ParsedDataRef ref;
    check(parse_data_ref("@#0(codec = oodle, raw = 262144, comp = 9372)#iohash:a9858ab41c59a319c3f1aabbccddeeff00112233", ref, err),
          "parse_data_ref with params and digest: " + err);
    check(ref.locator == "#0" && ref.params.size() == 3 &&
          ref.params[0].first == "codec" && ref.params[0].second == "oodle" &&
          ref.digest_algo == "iohash",
          "parsed DataRef fields match");

    ParsedDataRef custom_ref;
    check(parse_data_ref("mem://blob1#custom:abcd", custom_ref, err), "parse custom scheme DataRef: " + err);
    check(custom_ref.scheme == "mem" && custom_ref.digest_algo == "custom" && custom_ref.digest_hex == "abcd",
          "custom scheme and digest parsed");

    // 2) Custom resolver, digest verifier, and decompressor extension points
    DataRefExtensionRegistry reg;
    const std::string payload_str = "hello-ext";
    reg.register_resolver("mem", [&](const ParsedDataRef&, const AssetPayloadIndex*,
                                     std::vector<u8>& out, std::string&) {
        out.assign(payload_str.begin(), payload_str.end());
        return true;
    });
    reg.register_digest_verifier("custom", [](std::span<const u8> bytes, std::string_view expected, std::string& e) {
        if (bytes.size() == 9 && expected == "abcd") return true;
        e = "bad custom digest";
        return false;
    });
    std::vector<u8> resolved_bytes;
    check(reg.resolve(custom_ref, nullptr, resolved_bytes, err) &&
          std::string(resolved_bytes.begin(), resolved_bytes.end()) == payload_str,
          "custom DataRefResolver + DigestVerifier succeeded: " + err);

    // 3) Built-in BLAKE3 / IOHash verification
    check(reg.verify_digest(resolved_bytes, "blake3",
                            "a5b5a7f6c9a5e9d9c0f0e1d2c3b4a5968778695a4b3c2d1e0f0e1d2c3b4a5968", err) == false,
          "mismatched blake3 digest rejected");

    // 4) PayloadIndexCache O(1) lookup on a synthetic uncompressed FPackageTrailer asset
    const fs::path tmp = fs::temp_directory_path() / "vsl_payload_index_test.uasset";
    const auto fcb = plain_payload_fixture();
    const std::vector<u8> raw_data(fcb.begin() + 64, fcb.end());
    const auto digest = std::span(fcb).subspan(32, 32);
    const u64 rsz = raw_data.size();

    std::vector<u8> file = prefix;
    const size_t tstart = file.size();
    auto push_u64 = [&](u64 v) { size_t o = file.size(); file.resize(o + 8); std::memcpy(file.data() + o, &v, 8); };
    auto push_u32 = [&](u32 v) { size_t o = file.size(); file.resize(o + 4); std::memcpy(file.data() + o, &v, 4); };
    push_u64(0xD1C43B2E80A5F697ull);
    push_u32(2u);
    push_u32(28u + 49u);
    push_u64(fcb.size());
    push_u32(1u);
    file.insert(file.end(), digest.begin(), digest.begin() + 20);
    push_u64(0u);
    push_u64(fcb.size());
    push_u64(rsz);
    file.resize(file.size() + 4, 0);
    file.push_back(0u); // local
    file.insert(file.end(), fcb.begin(), fcb.end());
    const u64 tlen = static_cast<u64>(file.size() + 20 - tstart);
    push_u64(0x29BFCA045138DE76ull);
    push_u64(tlen);
    push_u32(kUePackageMagic);
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        ofs.write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size()));
    }

    PayloadIndexCache cache;
    const AssetPayloadIndex* idx_ptr = nullptr;
    check(cache.get_or_build(tmp.string(), idx_ptr, err) && idx_ptr && idx_ptr->trailer.payloads.size() == 1,
          "PayloadIndexCache builds index: " + err);
    ResolvedPayload rp;
    check(resolve_payload(*idx_ptr, "#0", rp, err), "resolve_payload(#0): " + err);
    check(read_payload_header(tmp.string(), rp, err) && rp.compression == 0,
          "read_payload_header parses Method=None: " + err);
    std::vector<u8> extracted;
    check(read_payload_bytes(tmp.string(), rp, false, extracted, err, &reg) && extracted == raw_data,
          "read_payload_bytes extracts uncompressed FCompressedBuffer verbatim: " + err);

    // 5) OpenUSD-style [entry] package sub-path resolution + OCI raw/size pre-check
    ParsedDataRef sub_ref;
    check(parse_data_ref(tmp.string() + "[#0](raw = 11)", sub_ref, err) &&
          sub_ref.locator == tmp.string() && sub_ref.sub_entry == "#0",
          "parse_data_ref extracts [entry] sub-path: " + err);
    std::vector<u8> sub_bytes;
    check(reg.resolve(sub_ref, nullptr, sub_bytes, err) && sub_bytes == raw_data,
          "resolve package[sub_entry] with matching raw size succeeds: " + err);

    ParsedDataRef bad_size_ref;
    check(parse_data_ref(tmp.string() + "[#0](raw = 999)", bad_size_ref, err), "parse bad raw size ref");
    check(!reg.resolve(bad_size_ref, nullptr, sub_bytes, err) && err.find("size mismatch") != std::string::npos,
          "mismatched raw size rejected before digest hashing");

    // 6) is_external_data_ref classification + replace_trailer_payload roundtrip
    ParsedDataRef internal_idx, internal_id, external_rel;
    check(parse_data_ref("@#0", internal_idx, err) && !is_external_data_ref(internal_idx),
          "#0 classified as internal");
    check(parse_data_ref("@a9858ab41c59a319", internal_id, err) && !is_external_data_ref(internal_id),
          "hex id classified as internal");
    check(parse_data_ref("@./src/new_icon.png", external_rel, err) && is_external_data_ref(external_rel),
          "./src/new_icon.png classified as external");

    const std::vector<u8> replacement = {'n', 'e', 'w', '-', 'e', 'x', 't', '-', 'b', 'y', 't', 'e', 's', '!'};
    std::vector<u8> replaced_file;
    std::string new_id;
    check(replace_trailer_payload(file, "#0", replacement, replaced_file, new_id, err),
          "replace_trailer_payload(#0): " + err);
    check(new_id.size() == 40, "replace_trailer_payload returns new 40-hex BLAKE3-160 ID");
    const size_t payload_pos = tstart + 28 + 49;
    check(new_id == "5cb88b5e87be18b1838af9510d3419ea00c6cccb" && replaced_file.size() > payload_pos + 64 &&
          bytes_to_hex(std::span(replaced_file).subspan(payload_pos + 4, 4)) == "0f530f3a" &&
          replaced_file[payload_pos + 31] == 78, "UE header total length and independent CRC32 vector");
    const fs::path tmp2 = fs::temp_directory_path() / "vsl_payload_replaced_test.uasset";
    {
        std::ofstream ofs(tmp2, std::ios::binary | std::ios::trunc);
        ofs.write(reinterpret_cast<const char*>(replaced_file.data()),
                  static_cast<std::streamsize>(replaced_file.size()));
    }
    const AssetPayloadIndex* idx2 = nullptr;
    check(cache.get_or_build(tmp2.string(), idx2, err) && idx2 && idx2->trailer.payloads.size() == 1,
          "reload replaced trailer asset: " + err);
    ResolvedPayload rp2;
    check(resolve_payload(*idx2, new_id.substr(0, 16), rp2, err), "resolve by new short 16-hex ID: " + err);
    std::vector<u8> rep_out;
    check(read_payload_bytes(tmp2.string(), rp2, false, rep_out, err, &reg) && rep_out == replacement,
          "read back replaced payload bytes verbatim: " + err);
    check(reg.verify_digest(rep_out, "iohash", new_id, err), "replaced payload passes iohash verify: " + err);

    const auto original_id = rp.id_hex;
    const auto original_index = *idx_ptr;
    const std::vector<u8> sentinel{19, 21};
    auto reject = [&](const std::vector<u8>& input, std::string_view locator) {
        auto dst = sentinel;
        std::string id = "unchanged";
        return !replace_trailer_payload(input, locator, replacement, dst, id, err) && dst == sentinel && id == "unchanged";
    };
    auto save = [&](const std::vector<u8>& bytes) {
        std::ofstream stream(tmp, std::ios::binary | std::ios::trunc);
        stream.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        stream.close();
        check(bool(stream), "save temporary payload fixture");
    };
    for (const auto* locator : {"", "#", "#-0", "#+0", "# 0", "#1x", "#1", "#18446744073709551616", "xyz"}) {
        auto kept = rp2;
        check(!resolve_payload(original_index, locator, kept, err) && kept.id_hex == rp2.id_hex && reject(file, locator),
              "reject invalid locator " + std::string(locator));
    }
    auto aliased = replaced_file;
    check(replace_trailer_payload(aliased, new_id, raw_data, aliased, new_id, err) && aliased == file && new_id == original_id,
          "restoring the source payload recovers the entire package, including SavedHash");
    check(replace_trailer_payload(aliased, "#0", std::span(aliased).subspan(payload_pos + 64, rsz), aliased, new_id, err) &&
          aliased == file && new_id == original_id, "identical aliased payload is byte-preserving");
    auto bad = file;
    RealPackageLayout original_layout;
    check(inspect_real_package_layout(file, original_layout, err), "fixture layout");
    std::copy_n(digest.begin(), 20, bad.begin() + original_layout.exports[0].serial_offset);
    check(update_package_saved_hash(bad, original_layout) && reject(bad, "#0") && err.starts_with("payload id is referenced"),
          "reference in package prefix prevents ID substitution");
    for (const size_t pos : std::array<size_t, 13>{0, tstart, tstart + 8, tstart + 12, tstart + 16, tstart + 28,
              tstart + 55, tstart + 64, tstart + 72, payload_pos + 4, payload_pos + 31, payload_pos + 64, file.size() - 1}) {
        bad = file;
        bad[pos] ^= 0x80;
        check(reject(bad, "#0"), "reject damaged package, table or payload byte " + std::to_string(pos));
    }
    bad = file;
    bad.pop_back();
    check(reject(bad, "#0"), "truncated footer cannot be replaced");
    for (const size_t pos : {payload_pos + 4, payload_pos + 64}) {
        bad = file;
        bad[pos] ^= 1;
        save(bad);
        auto bytes = sentinel;
        check(!read_payload_bytes(tmp.string(), rp, false, bytes, err) && !read_payload_bytes(tmp.string(), rp, true, bytes, err) &&
              bytes == sentinel, "invalid CRC or body hash cannot leak partial bytes");
    }
    auto set = [](std::vector<u8>& data, size_t start, auto x) { std::memcpy(data.data() + start, &x, sizeof(x)); };
    auto version = [&](u32 ver, u8 mode) {
        auto data = file;
        set(data, tstart + 8, ver);
        if (mode == 2) {
            set(data, tstart + 48, i64(-1));
            set(data, tstart + 56, i64(-1));
        }
        data[tstart + 76] = mode;
        if (ver < 2) data.erase(data.begin() + tstart + 72, data.begin() + tstart + 76 + (ver == 0));
        if (ver == 0) data.insert(data.begin() + tstart + 24, mode == 2 ? 0 : mode);
        set(data, tstart + 12, u32(data.size() - tstart - 20 - fcb.size()));
        set(data, data.size() - 12, u64(data.size() - tstart));
        return data;
    };
    for (u32 ver : {0u, 1u, 2u}) {
        auto local = version(ver, 0);
        auto changed = local;
        check(replace_trailer_payload(changed, "#0", replacement, changed, new_id, err) &&
              replace_trailer_payload(changed, "#0", raw_data, changed, new_id, err) && changed == local,
              "versioned trailer replacement and reversal");
        for (u8 mode : {1, 2}) {
            auto external = version(ver, mode);
            PackageTrailerLayout parsed;
            check(inspect_package_trailer(external, parsed, err) && parsed.payloads.size() == 1 &&
                  parsed.payloads[0].access_mode == mode && reject(external, "#0"), "external metadata preserved, write refused");
            save(external);
            AssetPayloadIndex index;
            auto copy = rp;
            check(build_payload_index_from_file(tmp.string(), index, err) && !resolve_payload(index, original_id, copy, err),
                  "external offsets are never local");
            copy.access_mode = mode;
            auto bytes = sentinel;
            check(!read_payload_header(tmp.string(), copy, err) && !read_payload_bytes(tmp.string(), copy, true, bytes, err) &&
                  bytes == sentinel, "direct external payload reads refused");
        }
    }
    auto two = file;
    two.insert(two.begin() + payload_pos, file.begin() + tstart + 28, file.begin() + payload_pos);
    set(two, tstart + 12, u32(28 + 98));
    set(two, tstart + 24, u32(2));
    set(two, two.size() - 12, u64(two.size() - tstart));
    PackageTrailerLayout parsed;
    parsed.version = 77;
    check(!inspect_package_trailer(two, parsed, err) && parsed.version == 77 && reject(two, "#0"), "duplicate payload IDs");
    two[tstart + 77 + 19] ^= 1;
    check(!inspect_package_trailer(two, parsed, err) && parsed.version == 77 && reject(two, "#0"), "overlapping payloads");
    std::copy_n(replaced_file.begin() + tstart + 28, 49, two.begin() + tstart + 77);
    set(two, tstart + 77 + 20, i64(fcb.size()));
    two.insert(two.end() - 20, replaced_file.begin() + payload_pos, replaced_file.end() - 20);
    set(two, tstart + 16, u64(two.size() - tstart - 126 - 20));
    set(two, two.size() - 12, u64(two.size() - tstart));
    check(inspect_package_trailer(two, parsed, err) && reject(two, "#0"), "replacement ID collision rejected");
    auto pair = two;
    check(replace_trailer_payload(pair, "#0", sentinel, pair, new_id, err) && inspect_package_trailer(pair, parsed, err) &&
          parsed.payloads[1].offset_in_file == i64(64 + sentinel.size()) &&
          replace_trailer_payload(pair, "#0", raw_data, pair, new_id, err) && pair == two,
          "only subsequent local offsets move and reverse exactly");
    auto changed_raw = raw_data;
    changed_raw.back() ^= 1;
    check(replace_trailer_payload(file, "#0", changed_raw, aliased, new_id, err) && aliased.size() == file.size() &&
          std::equal(prefix.begin(), prefix.end(), aliased.begin()) && new_id != original_id, "same-length edit outside SavedHash");
    save(aliased);
    check(cache.get_or_build(tmp.string(), idx_ptr, err) && idx_ptr && idx_ptr->id_to_entry.contains(new_id) &&
          !idx_ptr->id_to_entry.contains(original_id) && cache.get_or_build(tmp.string(), idx_ptr, err),
          "cached index invalidated by changed directory even with identical SavedHash and length");
    aliased.back() ^= 1;
    save(aliased);
    check(!cache.get_or_build(tmp.string(), idx_ptr, err) && !idx_ptr, "a broken footer never hits the cache");

    std::error_code ec;
    fs::remove(tmp, ec);
    fs::remove(tmp2, ec);
}

int main() {
    test_codec_layers();
    test_read_extensions();
    test_extract_object_versions();
    test_package_export_roundtrip_and_incremental_patch();
    test_schema_driven_codec_runtime();
    test_profiles_load_in_lsp();
    test_extended_vsl_codecs_and_custom_hook();
    test_m3_ue_graph_extension();
    test_ue58_tagged_properties_decoder();
    test_custom_version_registry_and_profile();
    test_legacy_ue4_package_parsing_and_custom_versions();
    test_legacy_tagged_properties_decoder();
    test_custom_version_gated_vsl_codec();
    test_additional_vsl_codecs_and_in_place_patching();
    test_export_hygiene_gate();
    const auto package_prefix = test_real_uasset_incremental_rewrite_and_saved_hash();
    test_l2b_full_type_encode_bootstrap_and_dirty_manifest();
    test_atomic_write_file_and_history_pool();
    test_payload_index_and_data_ref_extensions(package_prefix);

    std::cout << "UE Asset Extension Track A tests: " << g_pass << " passed, " << g_fail << " failed\n";
    return g_fail == 0 ? 0 : 1;
}
