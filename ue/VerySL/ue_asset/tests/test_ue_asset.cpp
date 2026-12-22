#include "vsl/ext/ue_asset/codec_runtime.hpp"
#include "vsl/ext/ue_asset/package.hpp"
#include "vsl/ext/ue_asset/tagged_props.hpp"
#include "vsl/ext/ue_asset/ue_extension.hpp"
#include "vsl/lsp/session.hpp"
#include "vsl/model/diff.hpp"
#include "vsl/model/hash.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"
#include "vsl/wire/vslb.hpp"

#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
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

    // Build a binary StringTable tail: Namespace="UI", Entries=[("OK","Confirm"),("Cancel","Back")], MetaCount=7 (gated by UE5Ver>=1008 && Flags&0x04)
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
    append_fstr(st_bytes, "Cancel");
    append_fstr(st_bytes, "Back");
    append_u32(st_bytes, 7);  // MetaCount present when UE5Ver >= 1008 && Flags & 0x04

    CodecVersionContext ver_v2{522, 1012, 0x04};
    Model decoded;
    check(reg.decode_tail("/Script/Engine.StringTable", st_bytes, ver_v2, decoded, err),
          "CodecRegistry decodes StringTable binary tail via pure .vsl schema");

    std::string printed = text::print_model(decoded);
    check(printed.find("TableNamespace = \"UI\"") != std::string::npos &&
          printed.find("Confirm") != std::string::npos &&
          printed.find("MetaCount = 7") != std::string::npos,
          "decoded StringTable .vsl contains Namespace, Entries, and version-gated MetaCount");

    std::vector<u8> reencoded;
    check(reg.encode_tail("/Script/Engine.StringTable", decoded, ver_v2, reencoded, err),
          "CodecRegistry re-encodes StringTable Model via pure .vsl schema");
    check(reencoded == st_bytes,
          "StringTable binary -> decode -> Model -> encode is 100% BYTE-EXACT");

    // Version-gating check: when Flags bit 0x04 is cleared, MetaCount is skipped cleanly!
    std::vector<u8> st_bytes_legacy(st_bytes.begin(), st_bytes.end() - 4);
    CodecVersionContext ver_legacy{522, 1012, 0x00};
    Model decoded_legacy;
    check(reg.decode_tail("/Script/Engine.StringTable", st_bytes_legacy, ver_legacy, decoded_legacy, err),
          "StringTable decodes without MetaCount when Flags & 0x04 is false");
    std::vector<u8> reencoded_legacy;
    check(reg.encode_tail("/Script/Engine.StringTable", decoded_legacy, ver_legacy, reencoded_legacy, err) &&
          reencoded_legacy == st_bytes_legacy,
          "StringTable legacy roundtrip is 100% BYTE-EXACT");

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
    auto put_i32 = [](std::vector<u8>& b, i32 v) {
        size_t o = b.size(); b.resize(o + 4); std::memcpy(b.data() + o, &v, 4);
    };
    auto put_f32 = [](std::vector<u8>& b, float v) {
        size_t o = b.size(); b.resize(o + 4); std::memcpy(b.data() + o, &v, 4);
    };

    // SubUVAnimation: 16B fguid + bool32(true) + array<float>[0.25, 0.75] + bytes{0xCA,0xFE}
    std::vector<u8> subuv;
    for (u8 i = 0; i < 16; ++i) subuv.push_back(static_cast<u8>(0x10 + i));
    put_u32(subuv, 1u);
    put_u32(subuv, 2u);
    put_f32(subuv, 0.25f);
    put_f32(subuv, 0.75f);
    put_u32(subuv, 2u);
    subuv.push_back(0xCA);
    subuv.push_back(0xFE);

    CodecVersionContext vctx{522, 1012, 0x08};
    Model subuv_m;
    check(ext->codecs().decode_tail("/Script/Engine.SubUVAnimation", subuv, vctx, subuv_m, err),
          "SubUVAnimation decodes fguid/bool32/array<float>/bytes via pure .vsl schema");
    std::vector<u8> subuv_out;
    check(ext->codecs().encode_tail("/Script/Engine.SubUVAnimation", subuv_m, vctx, subuv_out, err) &&
          subuv_out == subuv,
          "SubUVAnimation roundtrip is 100% BYTE-EXACT");

    // BlendSpace1D with modular native custom hook for `ue.compressed_grid`
    ext->codecs().register_custom_hook("ue.compressed_grid", CodecCustomHook{
        [](std::span<const u8> bytes, size_t& pos, const CodecVersionContext&, std::string& out_str) -> bool {
            if (pos + 4 > bytes.size()) return false;
            out_str = bytes_to_hex(bytes.subspan(pos, 4));
            pos += 4;
            return true;
        },
        [](std::string_view val, const CodecVersionContext&, std::vector<u8>& out_bytes) -> bool {
            std::vector<u8> raw;
            if (!hex_to_bytes(val, raw) || raw.size() != 4) return false;
            out_bytes.insert(out_bytes.end(), raw.begin(), raw.end());
            return true;
        }
    });

    std::vector<u8> bs1d;
    put_u32(bs1d, 42u);  // fname_idx.idx
    put_u32(bs1d, 0u);   // fname_idx.num
    put_u32(bs1d, 3u);   // SampleIndices count
    put_i32(bs1d, 0);
    put_i32(bs1d, 1);
    put_i32(bs1d, 2);
    bs1d.insert(bs1d.end(), {0xDE, 0xAD, 0x00, 0xFF});  // custom compressed grid (4 bytes)

    Model bs_m;
    check(ext->codecs().decode_tail("/Script/Engine.BlendSpace1D", bs1d, vctx, bs_m, err),
          "BlendSpace1D decodes fname_idx + array<int32> + custom native hook");
    std::vector<u8> bs_out;
    check(ext->codecs().encode_tail("/Script/Engine.BlendSpace1D", bs_m, vctx, bs_out, err) &&
          bs_out == bs1d,
          "BlendSpace1D roundtrip (with native custom hook) is 100% BYTE-EXACT");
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
    check(decode_ue5_tagged_properties(pkg, bytes, block, err),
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
    check(decode_ue5_tagged_properties(pkg2, b2, blk2, err) && blk2.props.size() == 2,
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

        Model m = export_package_to_model(pkg, "/game/ue427/bp_door");
        std::string vsl = text::print_model(m);
        check(vsl.find("CustomVersions") != std::string::npos &&
                  vsl.find("EditorObject") != std::string::npos,
              "exported .vsl model includes CustomVersions table");

        PackageData rebuilt;
        check(rebuild_package_from_model(m, rebuilt, err, &pkg),
              "rebuild_package_from_model restores UE4.27 package");
        check(rebuilt.summary.legacy_file_version == -7 &&
                  rebuilt.summary.find_custom_version("EditorObject") == 40,
              "CustomVersions & LegacyVer survive Model -> rebuild roundtrip");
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
    check(reg.load_schema_text(read_text(codec_dir + "curve_float.vsl"), err),
          "curve_float.vsl CodecSchema loads cleanly");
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
    push_u32(1);           // bHasStaticPermutationResource = true
    push_u32(2);           // SavedCachedData len = 2
    mic_raw.push_back(0xAB); mic_raw.push_back(0xCD);
    mic_raw.push_back(1);  // ThinSurfaceOverride = 1 (UE5MainStream >= 99)

    Model mic_m;
    std::vector<u8> mic_re;
    check(reg.decode_tail("/Script/Engine.MaterialInstanceConstant", mic_raw, mic_ctx, mic_m, err) &&
              reg.encode_tail("/Script/Engine.MaterialInstanceConstant", mic_m, mic_ctx, mic_re, err) &&
              mic_re == mic_raw,
          "MaterialInstanceConstant pure .vsl codec roundtrips byte-exact with CustomVer gating");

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
    PackageReadOptions unv_opts{522, 1012};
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
    check(ext->codecs().read_export_tail(pkg, exp, {}).status == TailReadResult::Status::Unregistered,
          "same short name in another UE module cannot capture a built-in reader");
}

static void test_read_extensions() {
    CodecRegistry reg;
    std::string err;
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
    auto text = text::print_model(export_package_to_model(pkg, "/test/pkg", true, &reg, &context));
    check(text.find("SavedByEngineVersion") != std::string::npos && text.find("NativeFields") != std::string::npos &&
          text.find("\"Label\"") != std::string::npos && text.find("\"ok\"") != std::string::npos,
          "qualified class wins, nested values and version reach exported model");
    check(context.exports.size() == 2 && context.exports[0].tail.schema == "Specific" &&
          context.exports[0].raw_tail == exp.raw_tail, "context owns original bytes and schema");
    for (auto key : {"Specific", "DecodedTail", "RawHex", "TailHex", "#[RawTail", "TargetClass", "TailError"})
        check(text.find(key) == std::string::npos, std::string("asset omits ") + key);
    exp.raw_tail.push_back(42);
    auto raw = vsl::text::print_model(export_package_to_model(pkg, "/test/pkg", true, &reg, &context));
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
    auto hidden = vsl::text::print_model(export_package_to_model(pkg, "/test/pkg", true, &opaque, &context));
    check(hidden.find("Payload") == std::string::npos && context.exports[0].tail.fields_vsl.find("Payload") != std::string::npos,
          "opaque fields stay in context");
    pkg.exports[1].raw_tail = {0xff};
    auto fallback = vsl::text::print_model(export_package_to_model(pkg, "/test/pkg", true, nullptr, &context));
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

    std::cout << "UE Asset Extension Track A tests: " << g_pass << " passed, " << g_fail << " failed\n";
    return g_fail == 0 ? 0 : 1;
}
