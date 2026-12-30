#include "vsl/model/diff.hpp"
#include "vsl/model/hash.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"
#include "vsl/wire/model_view.hpp"
#include "vsl/wire/vslb.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

int g_failed = 0;
int g_passed = 0;

void check(bool cond, const std::string& msg) {
    if (cond) {
        ++g_passed;
    } else {
        ++g_failed;
        std::cerr << "[FAIL] " << msg << "\n";
    }
}

std::string read_file(const fs::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

bool has_error_code(const vsl::text::Diags& d, std::string_view code) {
    for (const auto& item : d.items) {
        if (item.code == code) return true;
    }
    return false;
}

void test_all_examples_c1w() {
    fs::path root(VSL_EXAMPLES_DIR);
    std::vector<fs::path> files;
    for (const auto& entry : fs::directory_iterator(root)) {
        if (entry.is_regular_file() && entry.path().extension() == ".vsl") {
            files.push_back(entry.path());
        }
    }
    for (const char* sub : {"proposal-v0.7", "std"}) {
        fs::path dir = root / sub;
        if (fs::exists(dir)) {
            for (const auto& entry : fs::directory_iterator(dir)) {
                if (entry.is_regular_file() && entry.path().extension() == ".vsl") {
                    files.push_back(entry.path());
                }
            }
        }
    }
    std::sort(files.begin(), files.end());
    check(files.size() >= 20, "expected >= 20 v0.7 example files (including std/meta.vsl)");

    for (const auto& p : files) {
        std::string src = read_file(p);
        auto r1 = vsl::text::parse_text(src);
        check(!r1.diags.has_errors(), "parse example: " + p.filename().string());

        // C1: canonical fixed point
        std::string printed1 = vsl::text::print_model(r1.model);
        auto r2 = vsl::text::parse_text(printed1);
        check(!r2.diags.has_errors(), "reparse printed: " + p.filename().string());
        check(r1.model.structural_equals(r2.model), "model equality after print: " + p.filename().string());
        check(printed1 == vsl::text::print_model(r2.model), "print fixed point: " + p.filename().string());

        // C1W: VSLB deterministic encode/decode + HASH section
        auto bin1 = vsl::wire::encode(r1.model, true);
        check(vsl::wire::is_vslb(bin1), "vslb magic: " + p.filename().string());
        auto decoded = vsl::wire::decode(bin1);
        check(r1.model.structural_equals(decoded), "vslb roundtrip model equality: " + p.filename().string());
        check(printed1 == vsl::text::print_model(decoded), "vslb roundtrip text equality: " + p.filename().string());
        auto bin2 = vsl::wire::encode(decoded, true);
        check(bin1 == bin2, "vslb deterministic bytes: " + p.filename().string());

        auto ht = vsl::wire::read_hashes(bin1);
        check(ht.model_hash == vsl::hash_model(r1.model), "vslb header model_hash match: " + p.filename().string());
        check(ht.entry_hashes.size() == decoded.entries.size(), "vslb HASH entry count: " + p.filename().string());
    }
}

void test_unified_addressing_and_errors() {
    auto r = vsl::text::parse_text(
        "a = /root/mod/Item/#2\n"
        "b = ./peer/Item\n"
        "c = ../Parent\n"
        "d = ../../Grand.Health\n"
        "e = .SelfMember\n"
        "f = ..OuterMember\n"
        "g = #0\n"
        "h = `A.B`.#1.child\n"
        "i = Matrix.#1.#2\n"
        "j = `Actor#2`\n"
        "p : uint16 = ${/config/Port}\n"
        "q : int32 = ${..DefaultHp}\n"
        "u : string = \"https://${Host}:${Port}/api\"\n");
    check(!r.diags.has_errors(), "unified addressing + eval parses cleanly");
    auto out_addr = vsl::text::print_model(r.model);
    for (const auto path : {"/root/mod/Item/#2", "`A.B`.#1.child", "Matrix.#1.#2", "`Actor#2`"})
        check(out_addr.find(path) != std::string::npos, std::string("path preserved: ") + path);
    check(out_addr.find("../../Grand.Health") != std::string::npos, "multi-level ../ preserved");
    check(out_addr.find("${/config/Port}") != std::string::npos, "${/config/Port} eval preserved");
    check(out_addr.find("${..DefaultHp}") != std::string::npos, "${..DefaultHp} eval preserved");
    check(out_addr.find("\"https://${Host}:${Port}/api\"") != std::string::npos, "string interpolation preserved");
    auto bin_eval = vsl::wire::encode(r.model, true);
    check(r.model.structural_equals(vsl::wire::decode(bin_eval)), "eval VSLB roundtrip");
    check(has_error_code(vsl::text::parse_text("A = $X\n").diags, "E0006"), "bare $ -> E0006");

    // String hex/unicode escapes (\xXX, \uXXXX, \UXXXXXXXX) + control char roundtrip
    auto re = vsl::text::parse_text(
        "a = \"\\x41\\x00\\x1b\"\n"
        "b = \"\\u4E2D\"\n"
        "c = \"\\U0001F600\"\n");
    check(!re.diags.has_errors(), "\\x/\\u/\\U escapes parse cleanly");
    auto pe = vsl::text::print_model(re.model);
    check(pe.find("\\x00\\x1b") != std::string::npos, "control bytes print as \\xXX");
    auto re2 = vsl::text::parse_text(pe);
    check(!re2.diags.has_errors() && re.model.structural_equals(re2.model), "escape roundtrip equality");
    check(has_error_code(vsl::text::parse_text("a = \"\\uD800\"\n").diags, "E0002"), "surrogate escape -> E0002");
    check(has_error_code(vsl::text::parse_text("a = \"\\x4\"\n").diags, "E0002"), "short \\x escape -> E0002");

    // Diagnostics
    check(has_error_code(vsl::text::parse_text("A = ...Health\n").diags, "E0115"), "triple dot -> E0115");
    check(has_error_code(vsl::text::parse_text("A ->\n").diags, "E0116"), "empty arrow -> E0116");
    check(!vsl::text::parse_text("package /demo #[!0]\n!0 = [Flag]\n").diags.has_errors(),
          "trailing ref-only mount on package frame parses cleanly");
    check(has_error_code(vsl::text::parse_text("package /demo #[ReadOnly]\n").diags, "E0135"),
          "trailing non-ref mount on package frame -> E0135");
    check(has_error_code(vsl::text::parse_text("package /demo #[!0\nX = 1\n").diags, "E0132"),
          "unterminated trailing ref mount on package frame recovers cleanly");
    check(has_error_code(vsl::text::parse_text("#[Doc{ #[I18n{ lang = \"zh\" }] text = \"x\" }]\nX = 1\n").diags, "E0130"),
          "meta in meta -> E0130");
    check(has_error_code(vsl::text::parse_text("#[!theme = { a = 1 }] X = 1\n").diags, "E0131"),
          "ref with payload -> E0131");
    for (const std::string old : {"@Doc", "@Doc(1)", "@Doc[1]", "@Doc{ text = 1 }", "@{ text = 1 }", "@Doc = {}",
                                  "@[Doc]", "@!Doc", "@!0"})
        check(has_error_code(vsl::text::parse_text(old + "\nX = 1\n").diags, "E0132"), "reject legacy form: " + old);
    {
        auto parsed = vsl::text::parse_text(
            "package /demo\n"
            "A = @#0\n"
            "B = @a9858ab41c59a319c3f1\n"
            "C = @blake3:4878ca0425c739fa\n"
            "D = @\"custom:id with spaces\"\n"
            "E = @#0(codec = oodle, raw = 262144)#iohash:a9858ab41c59a319\n"
            "F = @pkg.uasset[#0](raw = 16)#iohash:a9858ab41c59a319\n");
        check(!parsed.diags.has_errors(), "value-position @ data-ref parses cleanly");
        check(parsed.model.data_refs.size() == 7, "DataRefRec table populated (sentinel + 6 refs)");
        const auto& e_dr = parsed.model.data_refs[5];
        check(parsed.model.str(e_dr.locator) == "#0" &&
              e_dr.params != 0 &&
              parsed.model.str(e_dr.digest_algo) == "iohash" &&
              parsed.model.str(e_dr.digest_hex) == "a9858ab41c59a319",
              "structured DataRefRec fields populated without string reparsing");
        const auto& f_dr = parsed.model.data_refs[6];
        check(parsed.model.str(f_dr.locator) == "pkg.uasset[#0]" && f_dr.params != 0,
              "OpenUSD-style [entry] sub-path parsed cleanly");
        auto printed = vsl::text::print_model(parsed.model);
        auto reparsed = vsl::text::parse_text(printed);
        check(!reparsed.diags.has_errors() && parsed.model.structural_equals(reparsed.model),
              "@ data-ref roundtrips cleanly through text print/parse");
        vsl::wire::EncodeOptions full;
        full.include_source = full.include_spans = full.include_index = true;
        const auto bytes = vsl::wire::encode(parsed.model, full);
        const auto decoded = vsl::wire::decode(bytes);
        check(vsl::wire::VslbView::open_verified(bytes).model_hash() == vsl::hash_model(decoded) &&
              parsed.model.structural_equals(decoded) && vsl::text::print_model(decoded) == printed &&
              vsl::wire::encode(decoded, full) == bytes, "full VSLB preserves structured data references");
        check(decoded.data_refs[5].span != 0 && decoded.data_refs[5].span == e_dr.span,
              "data reference shares its source value span");
    }
    for (const std::string invalid : {"#!A X = 1", "X = 1 @!theme", "#[] X = 1", "#[!A(2)] X = 1", "#[A,,B] X = 1", "#[A B] X = 1",
                                      "#[A, #[B]] X = 1", "!A = []", "!A = {}", "X { !A = [Flag] }",
                                      "#[!12A] X=1", "#[!0abc] X=2", "#[!01] X=1", "#[!0xA] X=1", "#[!-1] X=1"})
        check(vsl::text::parse_text(invalid).diags.has_errors(), "reject malformed metadata: " + invalid);
    for (const std::string invalid : {"X = A#0", "X = ${/a/b#1}", "X = `A.B`#2", "X = 1\nX = 2",
                                      "X = { A = 1, A = 2 }", "X = { 1 }", "X { <- Y }", "<- Y", "#0 = 3"})
        check(vsl::text::parse_text(invalid).diags.has_errors(), "reject invalid object or path: " + invalid);
    auto flow = vsl::text::parse_text("Run => [ Print { Text = 1 }, Wait {}, Print { Text = 2 }, <- Done ]\n");
    const auto steps = flow.model.scope_entries();
    check(!flow.diags.has_errors() && steps.size() == 7 && flow.model.scope_name(steps[1]) == "#0" &&
          flow.model.scope_name(steps[3]) == "#1" && flow.model.scope_name(steps[4]) == "#2" &&
          flow.model.scope_name(steps[6]) == "#3", "sequence uses absolute positions, including unnamed steps");
    const auto again = vsl::text::parse_text(vsl::text::print_model(flow.model));
    check(!again.diags.has_errors() && flow.model.structural_equals(again.model), "sequence body roundtrip");
    check(has_error_code(vsl::text::parse_text("#[Doc{ text = \"x\" }]\n1\n").diags, "E0133"),
          "scalar decorator host -> E0133");
    check(has_error_code(vsl::text::parse_text("Panel { x = 1 } #[Doc{ text = \"x\" }]\n").diags, "E0135"),
          "trailing category -> E0135");
    check(has_error_code(vsl::text::parse_text("X = 1 #[ReadOnly]\n").diags, "E0135"),
          "trailing bare category -> E0135");
    check(has_error_code(vsl::text::parse_text("X = 1 #[!Common, ReadOnly]\n!Common = [Flag]\n").diags, "E0135"),
          "trailing mixed ref and category -> E0135");
    check(has_error_code(vsl::text::parse_text("1 #[!Common]\n!Common = [Flag]\n").diags, "E0133"),
          "trailing ref on pure scalar -> E0133");
    check(has_error_code(vsl::text::parse_text("Items = [ 1 #[!Common] ]\n!Common = [Flag]\n").diags, "E0135"),
          "trailing ref in value context -> E0135");
    {
        auto trailing = vsl::text::parse_text(
            "#[A] X = 1 #[!Common] #[!0]\n!Common = [B]\n!0 = [C]\n");
        check(!trailing.diags.has_errors(), "trailing ref-only mounts parse cleanly");
        const auto& e = trailing.model.entries[trailing.model.root_entries.front()];
        check(e.mounts_cnt == 3, "prefix + trailing ref mounts merged on host");
        const auto& m0 = trailing.model.mounts[trailing.model.chld[e.mounts_off]];
        const auto& m1 = trailing.model.mounts[trailing.model.chld[e.mounts_off + 1]];
        const auto& m2 = trailing.model.mounts[trailing.model.chld[e.mounts_off + 2]];
        check(!m0.is_ref && m1.is_ref && m2.is_ref, "mount order preserves prefix then trailing refs");
        auto rt = vsl::text::parse_text(vsl::text::print_model(trailing.model));
        check(!rt.diags.has_errors() && trailing.model.structural_equals(rt.model),
              "trailing ref mounts roundtrip structurally");
    }
    check(has_error_code(vsl::text::parse_text("#[Doc{ text = \"x\" }],\nX = 1\n").diags, "E0136"),
          "trailing comma before host -> E0136");
}

void test_metadata() {
    auto parsed = vsl::text::parse_text(R"(
#[!0]
package /meta
#[Flag, !Shared, Align(16), Data[1, 2], { a = 2 },]
Shared = 1
#[!Shared] Other = 2
!Shared = [
    Doc{ text = "hello" }
    !0
]
!0 = [Base]
)");
    const auto& m = parsed.model;
    check(!parsed.diags.has_errors() && m.metadata_decls.size() == 2 && m.root_entries.size() == 2,
          "metadata has an independent declaration list");
    if (parsed.diags.has_errors() || m.root_entries.size() != 2) return;
    check(m.scope_entries().size() == 2, "metadata does not add object paths");
    const auto& host = m.entries[m.root_entries.front()];
    const auto mounts = m.expanded_mounts(host.mounts_off, host.mounts_cnt);
    std::vector<std::string> names;
    for (auto id : mounts) names.push_back(m.mounts[id].path ? m.format_ref(m.mounts[id].path) : "");
    check(names == std::vector<std::string>{"Flag", "Doc", "Base", "Align", "Data", ""},
          "mixed metadata expands in place without sorting");
    auto printed = vsl::text::print_model(m);
    auto reparsed = vsl::text::parse_text(printed);
    check(!reparsed.diags.has_errors() && m.structural_equals(reparsed.model) &&
          printed == vsl::text::print_model(reparsed.model), "metadata print fixed point");
    check(m.compact().structural_equals(m), "compaction retains metadata");
    const auto bytes = vsl::wire::encode(m, true);
    const auto view = vsl::wire::VslbView::open_verified(bytes);
    check(view.model_hash() == vsl::hash_model(m), "metadata model hash");
    const auto decoded = vsl::wire::decode(bytes);
    check(m.structural_equals(decoded) && bytes == vsl::wire::encode(decoded, true), "metadata binary fixed point");
    check(view.metadata_decl_count() == 2 && view.entry_name(view.metadata_decl_id(0)) == "Shared" &&
          view.entry_name(view.metadata_decl_id(1)) == "0" && view.root_entry_count() == 2,
          "wire declaration table is separate from object roots");
    check(view.mount_is_ref(view.entry_mount_at(view.root_entry_id(0), 1)) &&
          !view.mount_is_ref(view.entry_mount_at(view.root_entry_id(0), 0)), "wire mount kinds survive");
    for (const auto& model : {vsl::wire::ModelView(m), vsl::wire::FrozenModel(bytes).view()}) {
        check(model.metadata_decl_count() == 2 && model.child_count() == 2 &&
              model.name(model.metadata_decl_id(0)) == "Shared" && model.find_child(0, "Shared") != model.metadata_decl_id(0),
              "live and frozen views distinguish metadata from objects");
    }
    const auto start = printed.find("hello");
    check(start != std::string::npos, "declaration payload printed");
    if (start == std::string::npos) return;
    auto changed = vsl::text::parse_text(printed.replace(start, 5, "other"));
    check(!changed.diags.has_errors() && !m.structural_equals(changed.model) &&
          vsl::hash_model(m) != vsl::hash_model(changed.model), "declaration-only changes affect hash and equality");
}

void test_full_profile_spans_source_index() {
    const std::string src =
        "package /demo/full\n"
        "\n"
        "#[Doc{ text = \"x\" }]\n"
        "Health : Int = 100\n"
        "\n"
        "Panel : Widget {\n"
        "    Title : Text = \"Hi\"\n"
        "}\n";
    auto r = vsl::text::parse_text(src);
    check(!r.diags.has_errors(), "full profile sample parses");
    check(r.model.source == src, "parser records source blob");
    check(r.model.spans.size() > 1, "parser records spans");
    check(r.model.entries.size() > 1 && r.model.entries[1].span != 0,
          "entry span is populated");

    vsl::wire::EncodeOptions opts;
    opts.include_hashes = true;
    opts.include_spans = true;
    opts.include_source = true;
    opts.include_index = true;
    auto bin = vsl::wire::encode(r.model, opts);
    check(vsl::wire::is_vslb(bin), "full profile VSLB magic");

    auto view = vsl::wire::VslbView::open(bin);
    check(view.has_spans(), "full profile has SPAN");
    check(view.has_source(), "full profile has SRCE");
    check(view.has_index(), "full profile has INDX");
    check(view.has_hashes(), "full profile has HASH");
    check(view.source() == src, "VslbView source is zero-copy original");
    check(view.span_count() > 1, "VslbView span count");
    check(view.index_count() > 0, "VslbView index count");
    check(view.find_entry("/demo/full/Health") != 0, "INDX finds Health");
    check(view.find_entry("/demo/full/Panel/Title") != 0, "INDX finds nested Title");

    auto dec = vsl::wire::decode(bin);
    check(dec.source == src, "SRCE roundtrip");
    check(dec.spans.size() == r.model.spans.size(), "SPAN count roundtrip");
    check(dec.structural_equals(r.model), "full profile structural roundtrip");
    check(dec.entries[1].span != 0, "decoded entry span");

    // Deterministic with optional sections present.
    check(vsl::wire::encode(dec, opts) == bin, "full profile deterministic bytes");

    // Optional hash-table index layout (IDX2) must answer the same lookups.
    auto hopts = opts;
    hopts.index_kind = vsl::wire::IndexKind::Hash;
    auto hbin = vsl::wire::encode(r.model, hopts);
    auto hview = vsl::wire::VslbView::open(hbin);
    check(hview.has_index(), "hash index has INDX");
    check(hview.index_count() > 0, "hash index count");
    check(hview.find_entry("/demo/full/Health") != 0, "hash INDX finds Health");
    check(hview.find_entry("/demo/full/Panel/Title") != 0, "hash INDX finds nested Title");
    check(hview.find_entry("/demo/full/Missing") == 0, "hash INDX missing -> 0");
    check(vsl::wire::encode(vsl::wire::decode(hbin), hopts) == hbin,
          "hash index deterministic bytes");

    // Default/wire profile must not carry the optional sections.
    auto wire = vsl::wire::encode(r.model, true);
    auto wire_view = vsl::wire::VslbView::open(wire);
    check(!wire_view.has_spans() && !wire_view.has_source() && !wire_view.has_index(),
          "wire profile omits SPAN/SRCE/INDX");
}

void test_data_ref_deltas() {
    using namespace vsl;
    auto base = text::parse_text("A = [@old, @old, @old, @old, @old]\nB = 1\n");
    auto target = text::parse_text("A = [@outer(source = @inner, size = 2)#sha256:abcd, @old]\nB = 1\n");
    check(!base.diags.has_errors() && !target.diags.has_errors(), "nested data references parse");
    const auto original = wire::encode(base.model);
    check(wire::decode(original).structural_equals(base.model), "data reference count may exceed string count");
    const auto expected = wire::encode(target.model);
    const auto bytes = wire::encode_patch(diff_models(base.model, target.model));
    const auto patch = wire::decode_patch(bytes);
    check(wire::encode_patch(patch) == bytes && wire::encode(apply_patch(base.model, patch)) == expected,
          "binary structural patch retains nested data references and renumbers reachable records");
    const auto compact = try_diff_compact(base.model, target.model);
    check(compact && wire::encode(apply_value_delta(base.model, wire::decode_value_delta(
              wire::encode_value_delta(*compact)))) == expected, "compact delta replaces the container, not a locator id");
    const auto edit = text::parse_text("A = [@outer(source = @inner, size = 2)#sha256:abcd, @old]\nB = 2\n");
    const auto delta = try_diff_values(target.model, edit.model);
    check(delta && delta->changes.size() == 1 && apply_value_delta(target.model, *delta).structural_equals(edit.model),
          "an unchanged parameterized reference does not become a leaf edit");
    check(!try_diff_compact(text::parse_text("A = @old").model, text::parse_text("A = @new").model),
          "root data reference changes require a structural patch");
}

void test_merkle_diff_and_patch() {
    auto old_r = vsl::text::parse_text(
        "package /demo/ui\n"
        "PanelA : Widget { X = 1, Y = 2 }\n"
        "PanelB : Widget { Title : Text = \"Old\", Footer : Text = \"Same\" }\n"
        "PanelC : Widget { X = 5, Y = 6 }\n");
    auto new_r = vsl::text::parse_text(
        "package /demo/ui\n"
        "Header : Text = \"InsertedAtTop\"\n"
        "PanelA : Widget { X = 1, Y = 2 }\n"
        "PanelB : Widget { Title : Text = \"New\", Footer : Text = \"Same\" }\n"
        "PanelC : Widget { X = 5, Y = 6 }\n");
    check(!old_r.diags.has_errors() && !new_r.diags.has_errors(), "diff inputs parse");

    auto patch = vsl::diff_models(old_r.model, new_r.model);
    // Only 2 ops: insert Header at top + set_tail /PanelB/Title (PanelA, PanelC, Footer pruned!)
    check(patch.ops.size() == 2, "O(changed) diff produces exactly 2 ops");
    check(patch.stats.skipped_subtrees >= 3, "Merkle hash pruned >= 3 unchanged subtrees");

    auto patched = vsl::apply_patch(old_r.model, patch);
    check(patched.structural_equals(new_r.model), "apply_patch(old, diff(old, new)) == new");
    check(vsl::wire::encode(patched) == vsl::wire::encode(new_r.model),
          "patched model encodes to identical deterministic VSLB bytes");

    // Binary DELT roundtrip
    auto dlt = vsl::wire::encode_patch(patch);
    check(vsl::wire::is_vsld(dlt), "DELT magic is recognised");
    auto decoded_patch = vsl::wire::decode_patch(dlt);
    auto patched_from_bin = vsl::apply_patch(old_r.model, decoded_patch);
    check(patched_from_bin.structural_equals(new_r.model), "apply_patch via binary DELT == new");

    // Zero-copy VslbView O(1) checks
    auto vslb_new = vsl::wire::encode(new_r.model, true);
    auto view = vsl::wire::VslbView::open(vslb_new);
    check(view.model_hash() == vsl::hash_model(new_r.model), "VslbView model_hash matches");
    check(view.root_entry_count() == 4, "VslbView root_entry_count == 4");
    check(view.has_hashes(), "VslbView detects HASH section");
    check(view.entry_hash_at(view.root_entry_id(0)) != 0, "VslbView O(1) entry_hash_at");
    check(view.string_at(0).empty(), "VslbView string_at(0) is empty sentinel");
}

}  // namespace


// ---------------------------------------------------------------------------
// ref_simple_name must agree with format_ref whenever it returns a value.
// It is a non-allocating fast path used on hot sema paths, so a divergence
// would silently change diagnostics.
// ---------------------------------------------------------------------------
static void test_ref_simple_name_agrees_with_format_ref() {
    const auto parsed = vsl::text::parse_text(R"(
package /refs
Bare : int32 = 1
A : int32 = 2
Deep : Type {
    Inner : int32 = 3
}
Abs : int32 = ${/refs/Bare}
Self : int32 = ${.Bare}
Outer : int32 = ${..Bare}
Rel : int32 = ${./Bare}
Parent : int32 = ${../Bare}
Dotted : int32 = ${Bare.Inner}
Items = [Dup1 : int32 = 4, Dup1 : int32 = 5]
Ord : int32 = ${Items.#1}
)");
    check(!parsed.diags.has_errors(), "reference-shape source parses");
    const vsl::Model& m = parsed.model;

    vsl::u32 fast = 0, slow = 0, mismatch = 0;
    for (vsl::u32 id = 0; id < m.refs.size(); ++id) {
        const std::string full = m.format_ref(id);
        if (auto simple = m.ref_simple_name(id)) {
            ++fast;
            if (std::string(*simple) != full) {
                ++mismatch;
                std::cerr << "[FAIL] ref_simple_name disagrees: simple='" << *simple
                          << "' format_ref='" << full << "'\n";
            }
        } else {
            ++slow;
        }
    }
    check(mismatch == 0, "ref_simple_name matches format_ref on every fast-path hit");
    check(fast > 0, "the fast path is actually taken (" + std::to_string(fast) + " refs)");
    check(slow > 0, "composite refs fall back (" + std::to_string(slow) + " refs)");

    // A multi-part reference must NOT take the fast path.
    bool saw_dotted_slow = false;
    for (vsl::u32 id = 0; id < m.refs.size(); ++id) {
        if (m.format_ref(id).find('.') != std::string::npos &&
            !m.ref_simple_name(id)) {
            saw_dotted_slow = true;
        }
    }
    check(saw_dotted_slow, "a dotted reference does not take the fast path");

    // Out-of-range ids are rejected, not read.
    check(!m.ref_simple_name(vsl::kNullId).has_value(), "kNullId rejected");
    check(!m.ref_simple_name(static_cast<vsl::u32>(m.refs.size() + 100)).has_value(),
          "out-of-range id rejected");
}

// ---------------------------------------------------------------------------
// A string containing CR must survive print -> parse.
// ---------------------------------------------------------------------------
static void test_crlf_string_roundtrip() {
    // The multiline (triple-quoted) printer emits content verbatim, and the
    // lexer normalises `\r\n` to `\n` on re-parse. A string holding a CR
    // therefore has to take the escaped path or the `\r` is silently lost.
    const std::string src =
        "package /p\nX = \"line1\\r\\nline2\"\nY = \"a\\rb\"\n"
        "Z = \"x\\n  \\ny\"\nW = \"\\t\\nx\\n \\t\"\n";
    auto a = vsl::text::parse_text(src);
    check(!a.diags.has_errors(), "CR string source parses");
    if (a.diags.has_errors()) return;

    const std::string printed = vsl::text::print_model(a.model);
    check(printed.find("\\r") != std::string::npos,
          "the printer escapes CR instead of emitting it raw");
    auto b = vsl::text::parse_text(printed);
    check(!b.diags.has_errors(), "printed output re-parses");
    check(vsl::hash_model(b.model) == vsl::hash_model(a.model),
          "CR and whitespace-only lines survive print -> parse");
    check(vsl::text::print_model(b.model) == printed, "whitespace formatting is stable");
}

int main() {
    test_metadata();
    test_crlf_string_roundtrip();
    test_ref_simple_name_agrees_with_format_ref();
    test_all_examples_c1w();
    test_unified_addressing_and_errors();
    test_full_profile_spans_source_index();
    test_data_ref_deltas();
    test_merkle_diff_and_patch();
    std::cout << "C1W C++ conformance: " << g_passed << " passed, " << g_failed << " failed\n";
    return g_failed == 0 ? 0 : 1;
}
