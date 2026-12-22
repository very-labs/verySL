#include "vsl/vsl_c.h"
#include "vsl/lsp/session.hpp"

#include <cstdio>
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

static std::string read_file_str(const std::string& path) {
    std::ifstream ifs(path, std::ios::binary);
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

// C fallback callback for custom compressed blob ops (simulates native host logic hook)
static int custom_codec_fallback(void* user_data,
                                 VslStrView /*node_path*/,
                                 VslStrView node_type,
                                 VslStrView /*node_name*/,
                                 char* out_target_op,
                                 size_t out_target_op_cap) {
    auto* calls = static_cast<int*>(user_data);
    if (node_type.len == 12 && std::memcmp(node_type.data, "CustomBlobOp", 12) == 0) {
        ++(*calls);
        std::snprintf(out_target_op, out_target_op_cap, "native.decompress_zstd");
        return 1;
    }
    return 0;
}

static void test_c_abi_model_vslb_and_delta() {
    check(vsl_c_abi_version() == VSL_C_ABI_VERSION, "C ABI version matches header");

    const std::string src1 = "package /capi/demo\nA : int32 = 10\nB : string = \"v1\"\n";
    const std::string src2 = "package /capi/demo\nA : int32 = 10\nB : string = \"v2\"\nC : bool = true\n";

    VslOwnedBuf err{};
    VslModel* m1 = vsl_model_parse_text(src1.data(), src1.size(), &err);
    check(m1 != nullptr && err.data == nullptr, "C ABI parse m1 succeeds");

    VslModel* m2 = vsl_model_parse_text(src2.data(), src2.size(), &err);
    check(m2 != nullptr && err.data == nullptr, "C ABI parse m2 succeeds");

    // VSLB encode/decode roundtrip + XXH3-64 Merkle hash
    VslOwnedBuf bin = vsl_model_encode_vslb(m1, 1u | 8u);  // HASH + IDX2
    check(bin.data != nullptr && bin.len > 32, "C ABI VSLB encode succeeds");
    VslModel* m1_dec = vsl_model_decode_vslb(bin.data, bin.len, &err);
    check(m1_dec != nullptr && vsl_model_hash(m1) == vsl_model_hash(m1_dec),
          "C ABI VSLB decode preserves XXH3-64 Merkle hash");
    vsl_free_buf(bin);
    vsl_model_destroy(m1_dec);

    // Incremental binary delta (DELT / VSLD) roundtrip via C ABI
    VslPatch* p = vsl_model_diff(m1, m2);
    check(p != nullptr && vsl_patch_op_count(p) > 0, "C ABI diff produces non-empty patch");
    VslOwnedBuf vsld = vsl_patch_encode_vsld(p);
    check(vsld.data != nullptr && vsld.len > 0, "C ABI VSLD encode succeeds");
    VslPatch* p_dec = vsl_patch_decode_vsld(vsld.data, vsld.len, &err);
    check(p_dec != nullptr, "C ABI VSLD decode succeeds");

    VslModel* m_patched = vsl_model_apply_patch(m1, p_dec);
    check(m_patched != nullptr && vsl_model_hash(m_patched) == vsl_model_hash(m2),
          "C ABI apply_patch reproduces exact m2 Merkle hash");

    vsl_free_buf(vsld);
    vsl_patch_destroy(p);
    vsl_patch_destroy(p_dec);
    vsl_model_destroy(m_patched);
    vsl_model_destroy(m1);
    vsl_model_destroy(m2);
}

static void test_schema_codec_profile_via_c_abi() {
    const std::string prof_path = std::string(VSL_EXAMPLES_DIR) + "/profiles/schema_codec.vsl";
    const std::string prof_src = read_file_str(prof_path);
    check(!prof_src.empty(), "schema_codec.vsl profile file readable");

    VslHost* host = vsl_host_create();
    VslOwnedBuf err{};
    check(vsl_host_load_profile_text(host, prof_src.data(), prof_src.size(), &err) == 1,
          "C ABI loads schema_codec.vsl profile cleanly");
    if (err.data) {
        std::cerr << "profile err: " << reinterpret_cast<const char*>(err.data) << "\n";
        vsl_free_buf(err);
    }

    int fallback_calls = 0;
    check(vsl_host_register_c_backend(host, "codec_ir", &custom_codec_fallback, &fallback_calls) == 1,
          "C ABI registers hybrid codec_ir backend");

    const std::string asset_schema = R"VSL(
package /assets/mesh

#[Version{ since = 1 }]
MeshAsset : AssetRecord {
    Magic = "MESH"
    Version = 1
    Codec = "vslb"
}

Vertices : FieldSpec { Tag = 1, Wire = "blob" }
Indices  : FieldSpec { Tag = 2, Wire = "varint" }
CompressedLod : CustomBlobOp {}
)VSL";

    VslModel* doc = vsl_model_parse_text(asset_schema.data(), asset_schema.size(), &err);
    check(doc != nullptr, "asset schema document parses cleanly");

    VslCompileResult* res = vsl_host_compile(host, doc, "codec_ir");
    check(res != nullptr && vsl_compile_result_ok(res) == 1,
          "schema_codec compile succeeds cleanly");
    check(vsl_compile_result_op_count(res) == 4,
          "codec_ir emitted 4 ops (1 header + 2 fields via .vsl Binding + 1 custom via C fallback)");
    check(fallback_calls == 1, "C fallback invoked exactly once for CustomBlobOp");

    VslOwnedBuf art = vsl_compile_result_backend_artifact(res);
    std::string art_str(reinterpret_cast<const char*>(art.data), art.len);
    check(art_str.find("codec.emit_header") != std::string::npos &&
          art_str.find("codec.emit_field") != std::string::npos &&
          art_str.find("native.decompress_zstd") != std::string::npos,
          "artifact contains both declarative .vsl Binding ops and C fallback op");
    vsl_free_buf(art);

    // Lowered IR projection via C ABI
    VslModel* lowered = vsl_compile_result_export_lowered(res);
    check(lowered != nullptr, "export_lowered returns valid L0 VslModel");
    VslOwnedBuf printed = vsl_model_print_text(lowered);
    std::string lowered_txt(reinterpret_cast<const char*>(printed.data), printed.len);
    check(lowered_txt.find("MeshAsset_Header_MESH") != std::string::npos &&
          lowered_txt.find("#[Provenance") != std::string::npos,
          "lowered asset schema preserves expanded ops and #[Provenance]");
    vsl_free_buf(printed);

    vsl_model_destroy(lowered);
    vsl_compile_result_destroy(res);
    vsl_model_destroy(doc);
    vsl_host_destroy(host);
}

static void test_flow_graph_profile_e2e_lsp_and_c_abi() {
    const std::string prof_path = std::string(VSL_EXAMPLES_DIR) + "/profiles/flow_graph.vsl";
    const std::string prof_src = read_file_str(prof_path);
    check(!prof_src.empty(), "flow_graph.vsl profile file readable");

    const std::string graph_doc = R"VSL(
package /app/combat

OnDamage : EventListener {
    Topic = "Hit"
    Payload = EventPayload
}

#[HotPath]
ScaleDamage : TransformNode {
    Scale = 1.5
}
)VSL";

    // 1. Verify R2 Preview dynamic ports in LSP DocumentSession
    vsl::lsp::DocumentSession sess;
    std::vector<vsl::profile::ProfileDiag> pdiags;
    check(sess.load_profile_text(prof_src, pdiags), "LSP loads flow_graph.vsl cleanly");
    sess.open_document("file:///combat.vsl", graph_doc);
    auto comps = sess.completions("file:///combat.vsl", "/app/combat/OnDamage");
    bool has_amount = false;
    bool has_source = false;
    for (const auto& c : comps) {
        if (c.label == "Amount") has_amount = true;
        if (c.label == "Source") has_source = true;
    }
    check(has_amount && has_source,
          "flow_graph R2 Preview derives dynamic ports Amount and Source on EventListener");

    // 2. Verify R3 expansion + R4 declarative Binding via C ABI (zero C fallback needed!)
    VslHost* host = vsl_host_create();
    VslOwnedBuf err{};
    check(vsl_host_load_profile_text(host, prof_src.data(), prof_src.size(), &err) == 1,
          "C ABI loads flow_graph.vsl cleanly");
    check(vsl_host_register_c_backend(host, "graph_vm", nullptr, nullptr) == 1,
          "C ABI registers pure-.vsl-Binding graph_vm backend");

    VslModel* doc = vsl_model_parse_text(graph_doc.data(), graph_doc.size(), &err);
    VslCompileResult* res = vsl_host_compile(host, doc, "graph_vm");
    check(res != nullptr && vsl_compile_result_ok(res) == 1, "flow_graph compile succeeds cleanly");
    check(vsl_compile_result_op_count(res) == 3,
          "graph_vm emitted 3 ops (vm.subscribe, vm.dispatch, vm.eval_transform) purely via .vsl Bindings");

    vsl_compile_result_destroy(res);
    vsl_model_destroy(doc);
    vsl_host_destroy(host);
}

static std::string take_buf(VslOwnedBuf b) {
    if (!b.data) return "";
    std::string s(reinterpret_cast<const char*>(b.data), b.len);
    vsl_free_buf(b);
    return s;
}

static void test_c_abi_readonly_model_traversal() {
    const std::string src = R"VSL(
package /codec/traverse

#[Version{ since = 3 }]
Header : AssetRecord {
    Version = 3
    Scale = 1.5
    Magic = "VSLX"
}
)VSL";

    VslOwnedBuf err{};
    VslModel* m = vsl_model_parse_text(src.data(), src.size(), &err);
    check(m != nullptr, "traversal model parsed via C ABI");
    check(take_buf(vsl_model_package(m)) == "/codec/traverse", "vsl_model_package returns /codec/traverse");
    check(vsl_model_root_count(m) == 1, "vsl_model_root_count == 1");

    uint32_t root = vsl_model_root_at(m, 0);
    check(root != 0, "root entry id non-zero");
    check(take_buf(vsl_model_entry_name(m, root)) == "Header", "root entry name == Header");
    check(take_buf(vsl_model_entry_type(m, root)) == "AssetRecord", "root entry type == AssetRecord");
    check(vsl_model_entry_hash(m, root) != 0, "root entry hash non-zero");
    check(vsl_model_entry_mount_count(m, root) == 1, "root has 1 mount (#[Version])");
    check(take_buf(vsl_model_entry_mount_name(m, root, 0)) == "Version", "mount name == Version");
    check(vsl_model_entry_child_count(m, root) == 3, "root has 3 child fields");

    uint32_t c0 = vsl_model_entry_child_at(m, root, 0);
    uint32_t c1 = vsl_model_entry_child_at(m, root, 1);
    uint32_t c2 = vsl_model_entry_child_at(m, root, 2);

    check(take_buf(vsl_model_entry_name(m, c0)) == "Version" &&
          vsl_model_entry_value_kind(m, c0) == VSL_VAL_INT &&
          vsl_model_entry_int_val(m, c0) == 3,
          "child 0 Version int == 3");
    check(take_buf(vsl_model_entry_name(m, c1)) == "Scale" &&
          vsl_model_entry_value_kind(m, c1) == VSL_VAL_FLOAT &&
          vsl_model_entry_float_val(m, c1) > 1.49 && vsl_model_entry_float_val(m, c1) < 1.51,
          "child 1 Scale float == 1.5");
    check(take_buf(vsl_model_entry_name(m, c2)) == "Magic" &&
          vsl_model_entry_value_kind(m, c2) == VSL_VAL_STRING &&
          take_buf(vsl_model_entry_str_val(m, c2)) == "VSLX",
          "child 2 Magic string == VSLX");

    vsl_model_destroy(m);
}

static void test_guard_comparison_and_bitwise_operators() {
    const std::string prof_src = R"VSL(
package /codec/guards

Chunk : Type {
    kind = .node
    fields = [
        { name = "Version", type = uint32, dir = .in }
        { name = "Flags",   type = uint32, dir = .in }
        { name = "Codec",   type = string, dir = .in }
    ]
}
V2CompressedOp : Type { kind = .node }
LegacyOrRawOp  : Type { kind = .node }

ExpandV2Compressed : Rule {
    stage = .R3
    match = "Chunk"
    guard = ".Version >= 2 && .Flags & 0x04 && .Codec != 'none'"
    emit = [
        { kind = .emit_node, name = "${.name}_V2Comp", type = "V2CompressedOp" }
    ]
}

ExpandLegacyOrRaw : Rule {
    stage = .R3
    match = "Chunk"
    guard = "field_lt(Version, 2) || .Codec == 'raw'"
    emit = [
        { kind = .emit_node, name = "${.name}_Legacy", type = "LegacyOrRawOp" }
    ]
}

BindV2 : Binding { op = "V2CompressedOp", target = "chk", lower_to = "chk.v2_comp" }
BindLg : Binding { op = "LegacyOrRawOp",  target = "chk", lower_to = "chk.legacy" }
)VSL";

    const std::string doc_src = R"VSL(
package /codec/app
C1 : Chunk { Version = 3, Flags = 5, Codec = "zstd" }   // 5 = 0b101 -> matches V2Comp (bit 4 set)
C2 : Chunk { Version = 3, Flags = 1, Codec = "zstd" }   // bit 4 NOT set -> matches neither
C3 : Chunk { Version = 1, Flags = 0, Codec = "lz4" }    // Version < 2 -> matches Legacy
C4 : Chunk { Version = 4, Flags = 0, Codec = "raw" }    // Codec == 'raw' -> matches Legacy
)VSL";

    VslHost* host = vsl_host_create();
    VslOwnedBuf err{};
    check(vsl_host_load_profile_text(host, prof_src.data(), prof_src.size(), &err) == 1,
          "guard test profile loads cleanly");
    check(vsl_host_register_c_backend(host, "chk", nullptr, nullptr) == 1,
          "register chk backend");

    VslModel* doc = vsl_model_parse_text(doc_src.data(), doc_src.size(), &err);
    VslCompileResult* res = vsl_host_compile(host, doc, "chk");
    check(res != nullptr && vsl_compile_result_ok(res) == 1, "guard compile succeeds cleanly");

    std::string art = take_buf(vsl_compile_result_backend_artifact(res));
    check(art.find("C1_V2Comp") != std::string::npos, "C1 matched (.Version >= 2 && .Flags & 0x04)");
    check(art.find("C2_") == std::string::npos, "C2 did not match (bit 0x04 unset, Version >= 2, Codec != raw)");
    check(art.find("C3_Legacy") != std::string::npos, "C3 matched (field_lt(Version, 2))");
    check(art.find("C4_Legacy") != std::string::npos, "C4 matched (|| .Codec == 'raw')");
    check(vsl_compile_result_op_count(res) == 3, "exactly 3 guarded ops emitted");

    vsl_compile_result_destroy(res);
    vsl_model_destroy(doc);
    vsl_host_destroy(host);
}

int main() {
    test_c_abi_model_vslb_and_delta();
    test_schema_codec_profile_via_c_abi();
    test_flow_graph_profile_e2e_lsp_and_c_abi();
    test_c_abi_readonly_model_traversal();
    test_guard_comparison_and_bitwise_operators();

    std::cout << "C ABI & Real-World Profiles tests: " << g_pass << " passed, " << g_fail << " failed\n";
    return g_fail == 0 ? 0 : 1;
}
