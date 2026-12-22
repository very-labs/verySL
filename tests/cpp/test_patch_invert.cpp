#include "vsl/model/diff.hpp"
#include "vsl/model/hash.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"
#include "vsl/wire/vslb.hpp"

#include <iostream>
#include <stdexcept>
#include <string>

static int g_pass = 0;
static int g_fail = 0;

static void check(bool cond, const std::string& msg) {
    if (cond) ++g_pass;
    else {
        ++g_fail;
        std::cerr << "[FAIL] " << msg << "\n";
    }
}

using namespace vsl;

static Model P(const std::string& src) { return text::parse_text(src).model; }

/// Apply `patch` to `base`, then apply `inv` to the result and require `base` back.
static void roundtrip(const std::string& label, const Model& base, const Model& target) {
    const Patch p = diff_models(base, target);
    check(!p.ops.empty(), label + ": forward patch is non-empty");

    Model forward;
    try {
        forward = apply_patch(base, p);
    } catch (const std::exception& ex) {
        check(false, label + ": forward apply threw: " + ex.what());
        return;
    }
    check(hash_model(forward) == hash_model(target), label + ": forward apply reaches target");

    Patch inv;
    try {
        inv = invert_patch(base, p);
    } catch (const std::exception& ex) {
        check(false, label + ": invert threw: " + ex.what());
        return;
    }
    check(inv.base_hash == p.target_hash && inv.target_hash == p.base_hash,
          label + ": inverse swaps base/target hashes");

    Model back;
    try {
        back = apply_patch(forward, inv);
    } catch (const std::exception& ex) {
        check(false, label + ": inverse apply threw: " + ex.what());
        return;
    }
    check(hash_model(back) == hash_model(base), label + ": inverse restores base exactly");
    check(back.structural_equals(base), label + ": inverse result is structurally equal");

    // Double inversion must reproduce the forward patch's effect.
    Patch inv2 = invert_patch(forward, inv);
    check(inv2.base_hash == p.base_hash && inv2.target_hash == p.target_hash,
          label + ": double inverse swaps hashes back");
}

static void test_value_change() {
    const Model a = P("package /p\nX : int32 = 1\n");
    const Model b = P("package /p\nX : int32 = 2\n");
    roundtrip("value change", a, b);
}

static void test_insert_and_delete() {
    const Model a = P("package /p\nA : int32 = 1\nB : int32 = 2\n");
    const Model b = P("package /p\nA : int32 = 1\nN : int32 = 9\nB : int32 = 2\n");
    roundtrip("insert in middle", a, b);
    roundtrip("delete from middle", b, a);

    const Model empty = P("package /p\n");
    const Model one = P("package /p\nA : int32 = 1\n");
    roundtrip("insert first entry", empty, one);
    roundtrip("delete last entry", one, empty);
}

static void test_reorder() {
    const Model a = P("package /p\nA : int32 = 1\nB : int32 = 2\nC : int32 = 3\n");
    const Model b = P("package /p\nC : int32 = 3\nA : int32 = 1\nB : int32 = 2\n");
    roundtrip("pure reorder", a, b);
}

static void test_reorder_with_insert_delete() {
    // The hard case: earlier ops in the same patch change the key set at the
    // same path as a later Reorder, so the inverse must capture the pre-state
    // from a forward simulation rather than from `base`.
    const Model a = P("package /p\nA : int32 = 1\nB : int32 = 2\nC : int32 = 3\n");
    const Model b = P("package /p\nC : int32 = 3\nN : int32 = 7\nA : int32 = 1\n");
    roundtrip("reorder + delete + insert", a, b);
    roundtrip("reorder + delete + insert (reverse)", b, a);
}

static void test_nested_containers() {
    const Model a = P("package /p\nOuter : Type {\n    Inner : int32 = 1\n}\n");
    const Model b = P("package /p\nOuter : Type {\n    Inner : int32 = 2\n    Extra : int32 = 3\n}\n");
    roundtrip("nested container change", a, b);
    roundtrip("nested container change (reverse)", b, a);
}

static void test_tail_and_mounts() {
    const Model a = P("package /p\nX : int32 = 1\n");
    const Model b = P("package /p\n#[Doc{ text = \"hi\" }]\nX : int32 = 1\n");
    roundtrip("decorator mounts added", a, b);
    roundtrip("decorator mounts removed", b, a);
    const Model ref = P("package /p\n#[!0] X : int32 = 1\n!0 = [Flag]\n");
    const Model edited = P("package /p\n#[!0] X : int32 = 1\n!0 = [!Flag]\n!Flag = [Tag(5)]\n");
    roundtrip("metadata declarations added", a, ref);
    roundtrip("only referenced metadata changed", ref, edited);
    roundtrip("metadata declarations removed", edited, a);
    const auto binary = wire::encode_patch(diff_models(ref, edited));
    check(apply_patch(ref, wire::decode_patch(binary)).structural_equals(edited),
          "metadata-only patch survives wire encoding");

    const Model c = P("package /p\nX : int32 = 1\n");
    const Model d = P("package /p\nX : string = \"s\"\n");
    roundtrip("tail kind change", c, d);
}

static void test_package_and_usings() {
    const Model a = P("package /p\nX : int32 = 1\n");
    const Model b = P("package /q\nX : int32 = 1\n");
    roundtrip("package change", a, b);

    const Model c = P("package /p\nX : int32 = 1\n");
    const Model d = P("package /p\nusing /other\nX : int32 = 1\n");
    roundtrip("usings added", c, d);
    roundtrip("usings removed", d, c);
}

static void test_wire_roundtrip_of_inverse() {
    const Model a = P("package /p\nA : int32 = 1\nB : int32 = 2\n");
    const Model b = P("package /p\nB : int32 = 2\nC : int32 = 3\n");

    const Patch p = diff_models(a, b);
    const Patch inv = invert_patch(a, p);

    // The inverse must survive the DELT/VSLD wire codec.
    const std::vector<u8> bytes = wire::encode_patch(inv);
    const Patch decoded = wire::decode_patch(bytes);

    const Model forward = apply_patch(a, p);
    Model back;
    try {
        back = apply_patch(forward, decoded);
        check(hash_model(back) == hash_model(a), "inverse survives DELT/VSLD encode+decode");
    } catch (const std::exception& ex) {
        check(false, std::string("inverse after wire roundtrip threw: ") + ex.what());
    }
}

static void test_rejects_wrong_base() {
    const Model a = P("package /p\nX : int32 = 1\n");
    const Model b = P("package /p\nX : int32 = 2\n");
    const Model unrelated = P("package /z\nZ : int32 = 5\n");

    const Patch p = diff_models(a, b);
    bool threw = false;
    try {
        (void)invert_patch(unrelated, p);
    } catch (const std::runtime_error&) {
        threw = true;
    }
    check(threw, "invert_patch rejects a base whose hash does not match");
}

static void test_identity_patch() {
    const Model a = P("package /p\nX : int32 = 1\n");
    const Patch p = diff_models(a, a);
    check(p.ops.empty(), "identical models produce an empty patch");
    const Patch inv = invert_patch(a, p);
    check(inv.ops.empty(), "inverse of an empty patch is empty");
    Model back = apply_patch(a, inv);
    check(hash_model(back) == hash_model(a), "empty inverse is a no-op");
}

static void test_zero_redundancy_value_delta_dlt3() {
    const std::string doc_a = R"(package /scene/level01
#[Doc{ text = "Initial" }]
Hero : Actor {
    Transform {
        Location { X : float64 = 10.0, Y : float64 = 20.0, Z : float64 = 30.0 }
        bVisible : bool = true
    }
    Health : int32 = 100
    Mana : int32 = 50
    Name : string = "Aria"
    Target = /scene/level01/Boss
    Computed = ${Health}
}
)";
    const std::string doc_b = R"(package /scene/level01
#[Doc{ text = "Updated" }]
Hero : Actor {
    Transform {
        Location { X : float64 = 12.5, Y : float64 = 20.0, Z : float64 = 30.0 }
        bVisible : bool = false
    }
    Health : int32 = 85
    Mana : int32 = 50
    Name : string = "Aria"
    Target = /scene/level01/Boss2
    Computed = ${Mana}
}
)";
    const Model a = P(doc_a);
    const Model b = P(doc_b);

    check(hash_structure(a) == hash_structure(b),
          "hash_structure is invariant to leaf scalar/bool/ref/eval/mount-value changes");

    auto vd = try_diff_values(a, b);
    check(vd.has_value(), "try_diff_values succeeds on identical-structure models");
    if (!vd) return;
    check(vd->changes.size() == 6,
          "ValueDelta captures exact 6 changed leaf slots (Doc.text, X, bVisible, Health, Target, Computed)");

    // Full DLT3 (with base_hash + target_hash)
    auto dlt3_full = wire::encode_value_delta(*vd, {.include_hashes = true});
    check(wire::is_value_delta(dlt3_full), "DLT3 magic detected by is_value_delta");
    auto vd_dec = wire::decode_value_delta(dlt3_full);
    Model applied = apply_value_delta(a, vd_dec);
    check(hash_model(applied) == hash_model(b) && text::print_model(applied) == text::print_model(b),
          "DLT3 decode + apply_value_delta reproduces target Model byte-for-byte");

    // Minimal-wire DLT3 (include_hashes = false: 13B header + pure slot deltas/values)
    auto dlt3_min = wire::encode_value_delta(*vd, {.include_hashes = false});
    auto vd_min_dec = wire::decode_value_delta(dlt3_min);
    Model applied_min = apply_value_delta(a, vd_min_dec);
    check(hash_model(applied_min) == hash_model(b),
          "minimal-wire DLT3 (no base/target hashes) reproduces exact target Model");

    // Verify ZERO structural strings ("Transform", "Location", "bVisible", "Health") in DLT3 wire bytes!
    std::string raw_str(reinterpret_cast<const char*>(dlt3_min.data()), dlt3_min.size());
    check(raw_str.find("Transform") == std::string::npos &&
              raw_str.find("Location") == std::string::npos &&
              raw_str.find("bVisible") == std::string::npos &&
              raw_str.find("Health") == std::string::npos,
          "DLT3 contains zero path/key/type redundancy strings");

    // Compare DLT2 vs DLT3 size on a single-int update
    const Model b_one = P(R"(package /scene/level01
#[Doc{ text = "Initial" }]
Hero : Actor {
    Transform {
        Location { X : float64 = 10.0, Y : float64 = 20.0, Z : float64 = 30.0 }
        bVisible : bool = true
    }
    Health : int32 = 99
    Mana : int32 = 50
    Name : string = "Aria"
    Target = /scene/level01/Boss
    Computed = ${Health}
}
)");
    auto dlt2_one = wire::encode_patch(diff_models(a, b_one));
    auto vd_one = try_diff_values(a, b_one);
    auto dlt3_one_full = wire::encode_value_delta(*vd_one, {.include_hashes = true});
    auto dlt3_one_min = wire::encode_value_delta(*vd_one, {.include_hashes = false});
    check(dlt3_one_full.size() < dlt2_one.size() && dlt3_one_min.size() <= 20,
          "DLT3 single-int delta is drastically smaller than DLT2 (minimal <= 20B)");
    std::cout << "  [size] 1-field int edit: DLT2=" << dlt2_one.size()
              << "B, DLT3(hashes)=" << dlt3_one_full.size()
              << "B, DLT3(minimal)=" << dlt3_one_min.size() << "B\n";

    // Inverse value delta (O(changed) undo)
    ValueDelta inv = invert_value_delta(a, *vd);
    Model restored = apply_value_delta(applied, inv);
    check(hash_model(restored) == hash_model(a), "invert_value_delta restores base exactly");

    // Structural change -> try_diff_values returns nullopt (fallback to DLT2)
    const Model c_struct = P("package /scene/level01\nHero : Actor { Extra : int32 = 1 }\n");
    check(!try_diff_values(a, c_struct).has_value(),
          "try_diff_values returns nullopt when structure differs");
    bool threw_mismatch = false;
    try {
        (void)apply_value_delta(c_struct, *vd);
    } catch (const std::runtime_error&) {
        threw_mismatch = true;
    }
    check(threw_mismatch, "apply_value_delta rejects mismatched struct_hash");

    // Malformed huge count guard in decode_value_delta
    std::vector<u8> bad = {'D', 'L', 'T', '3', 0x00, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF, 0xFF, 0x7F};
    bool threw_bad = false;
    try {
        (void)wire::decode_value_delta(bad);
    } catch (const std::runtime_error&) {
        threw_bad = true;
    }
    check(threw_bad, "decode_value_delta rejects untrusted oversized change_count");
}

static void test_nested_structs_containers_and_runs_dlt3() {
    // 1. Deeply nested structs + 2D nested containers + 64-bool RunBool + RunInt + RunFloat
    std::string flags_a = "[";
    std::string flags_b = "[";
    std::string nums_a = "[";
    std::string nums_b = "[";
    for (int i = 0; i < 64; ++i) {
        if (i > 0) { flags_a += ", "; flags_b += ", "; nums_a += ", "; nums_b += ", "; }
        flags_a += (i % 2 == 0) ? "false" : "true";
        flags_b += (i % 2 == 0) ? "true" : "false";  // flip all 64 bools!
        nums_a += std::to_string(i);
        nums_b += std::to_string(i + 1);             // increment all 64 ints!
    }
    flags_a += "]"; flags_b += "]";
    nums_a += "]"; nums_b += "]";

    const Model m1 = P(
        "package /nested\n"
        "Scene : Group {\n"
        "    Actor_0 : Pawn {\n"
        "        Transform { Pos { X = 1.0, Y = 2.0, Z = 3.0 } }\n"
        "        Matrix = [[1, 0], [0, 1]]\n"
        "        Flags = " + flags_a + "\n"
        "        Nums = " + nums_a + "\n"
        "    }\n"
        "}\n");
    const auto target_with = [&](const std::string& numbers) { return P(
        "package /nested\n"
        "Scene : Group {\n"
        "    Actor_0 : Pawn {\n"
        "        Transform { Pos { X = 10.5, Y = 20.5, Z = 30.5 } }\n"
        "        Matrix = [[2, 3], [4, 5]]\n"
        "        Flags = " + flags_b + "\n"
        "        Nums = " + numbers + "\n"
        "    }\n"
        "}\n"); };
    const Model m2 = target_with(nums_b);

    auto vd = try_diff_values(m1, m2);
    check(vd.has_value() && vd->changes.size() == 3 + 4 + 64 + 64,
          "nested struct + 2D matrix + 64 bools + 64 ints all captured in ValueDelta");
    auto dlt2_bytes = wire::encode_patch(diff_models(m1, m2));
    auto dlt3_bytes = wire::encode_value_delta(*vd, {.include_hashes = false});
    auto dlt3_dec = wire::decode_value_delta(dlt3_bytes);
    Model applied = apply_value_delta(m1, dlt3_dec);
    check(hash_model(applied) == hash_model(m2),
          "RunFloat + RunInt + bit-packed RunBool roundtrip reproduces exact nested Model");
    check(dlt3_bytes.size() <= 128 && dlt2_bytes.size() < 1024,
          "both encoders keep overlapping shifted runs compact");
    check(apply_patch(m1, wire::decode_patch(dlt2_bytes)).structural_equals(m2),
          "structural diff preserves shifted integer and boolean runs");
    std::cout << "  [size] 135 nested leaf edits (Vec3+2x2+64bool+64int): DLT2="
              << dlt2_bytes.size() << "B, DLT3(runs)=" << dlt3_bytes.size() << "B\n";

    std::string disjoint_nums = "[";
    for (int i = 64; i < 128; ++i) {
        if (i > 64) disjoint_nums += ", ";
        disjoint_nums += std::to_string(i);
    }
    disjoint_nums += "]";
    const auto m3 = target_with(disjoint_nums);
    const auto values = try_diff_values(m1, m3);
    check(values && values->changes.size() == 135, "all non-overlapping values collected");
    if (values) {
        const auto compact = wire::encode_value_delta(*values, {.include_hashes = false});
        const auto structural = wire::encode_patch(diff_models(m1, m3));
        check(compact.size() * 10 < structural.size(),
              "DLT3 with RunFloat/RunInt/RunBool is >10x smaller than structural diff for disjoint values");
        check(apply_value_delta(m1, wire::decode_value_delta(compact)).structural_equals(m3) &&
              apply_patch(m1, wire::decode_patch(structural)).structural_equals(m3), "disjoint runs roundtrip");
        std::cout << "  [size] disjoint runs: structural=" << structural.size() << "B, DLT3=" << compact.size() << "B\n";
    }

    // 2. Nested container resize: AppendBareLeaves + Truncate + ReplaceEntries (ZERO path strings!)
    const Model c1 = P(R"(package /nested_resize
Root : Group {
    Inventory {
        Items = [10, 20]
        Tags = ["a", "b", "c"]
        Slots = [ { Id = 1 }, { Id = 2 } ]
    }
}
)");
    const Model c2 = P(R"(package /nested_resize
Root : Group {
    Inventory {
        Items = [10, 25, 30, 40]
        Tags = ["a"]
        Slots = [ { Id = 1 }, { Id = 2 }, { Id = 3 } ]
    }
}
)");
    check(!try_diff_values(c1, c2).has_value(),
          "pure try_diff_values returns nullopt when nested container sizes change");
    auto cd = try_diff_compact(c1, c2);
    check(cd.has_value() && cd->container_ops.size() == 3,
          "try_diff_compact captures AppendBareLeaves + Truncate + ReplaceEntries on nested containers");
    if (cd) {
        check(cd->container_ops[0].kind == ContainerDeltaKind::AppendBareLeaves &&
                  cd->container_ops[1].kind == ContainerDeltaKind::Truncate &&
                  cd->container_ops[2].kind == ContainerDeltaKind::ReplaceEntries,
              "container_ops select exact minimal op kind per nested container");
        auto cd_wire = wire::encode_value_delta(*cd, {.include_hashes = true});
        std::string cd_raw(reinterpret_cast<const char*>(cd_wire.data()), cd_wire.size());
        check(cd_raw.find("Inventory") == std::string::npos &&
                  cd_raw.find("Items") == std::string::npos &&
                  cd_raw.find("Tags") == std::string::npos,
              "DLT3 container_ops contain ZERO path strings for resized nested containers");
        auto cd_dec = wire::decode_value_delta(cd_wire);
        Model c_applied = apply_value_delta(c1, cd_dec);
        check(hash_model(c_applied) == hash_model(c2) &&
                  text::print_model(c_applied) == text::print_model(c2),
              "DLT3 nested container Append/Truncate/Replace roundtrips 100% identically");
        auto dlt2_c = wire::encode_patch(diff_models(c1, c2));
        std::cout << "  [size] 3 nested container resizes: DLT2=" << dlt2_c.size()
                  << "B, DLT3(container_ops)=" << cd_wire.size() << "B\n";
    }
}

// ---------------------------------------------------------------------------
// Structure sharing: a patch reuses a tail the base already holds
// ---------------------------------------------------------------------------
static void test_shared_tail() {
    // Duplicating a block whose body already exists in the base must not
    // re-encode that body. Before sharing this DELT was 35% of the full document.
    std::string b = "package /s\nBig : Type {\n";
    for (int i = 0; i < 400; ++i) b += "    C" + std::to_string(i) + " : int32 = " + std::to_string(i) + "\n";
    b += "}\n";
    std::string b2 = b + "Copy : Type {\n";
    for (int i = 0; i < 400; ++i) b2 += "    C" + std::to_string(i) + " : int32 = " + std::to_string(i) + "\n";
    b2 += "}\n";

    const auto a = vsl::text::parse_text(b);
    const auto c = vsl::text::parse_text(b2);
    check(!a.diags.has_errors() && !c.diags.has_errors(), "sources parse");
    if (a.diags.has_errors() || c.diags.has_errors()) return;

    const auto p = vsl::diff_models(a.model, c.model);
    check(p.shared_tails.size() == 1, "one tail is shared from the base");
    if (p.shared_tails.size() == 1) {
        check(p.shared_tails[0] == "/Big", "and it is the original block (got " +
                                                 p.shared_tails[0] + ")");
    }
    bool any_shared_op = false;
    for (const auto& op : p.ops) {
        if (op.shared_tail != vsl::kNoSharedTail) any_shared_op = true;
    }
    check(any_shared_op, "an op references the shared tail");

    // The patch must still reproduce the target exactly.
    const vsl::Model applied = vsl::apply_patch(a.model, p);
    check(vsl::hash_model(applied) == vsl::hash_model(c.model), "apply reproduces the target");

    // And it must survive the wire, which carries the shared table.
    const std::vector<vsl::u8> bytes = vsl::wire::encode_patch(p);
    const vsl::Patch decoded = vsl::wire::decode_patch(bytes);
    check(decoded.shared_tails == p.shared_tails, "the shared table survives the wire");
    check(vsl::hash_model(vsl::apply_patch(a.model, decoded)) == vsl::hash_model(c.model),
          "the decoded patch reproduces the target");

    // Sharing must actually shrink the delta.
    const std::vector<vsl::u8> full = vsl::wire::encode(c.model, true);
    check(bytes.size() * 20 < full.size(),
          "the delta is at least 20x smaller than the full document (" +
              std::to_string(bytes.size()) + " vs " + std::to_string(full.size()) + ")");

    // Inverting must still work.
    const vsl::Patch inv = vsl::invert_patch(a.model, p);
    const vsl::Model back = vsl::apply_patch(applied, inv);
    check(vsl::hash_model(back) == vsl::hash_model(a.model), "the inverse restores the base");
}

// ---------------------------------------------------------------------------
// Move detection: a block moved between containers is one op, not 2N
// ---------------------------------------------------------------------------
static void test_move_detection() {
    // Without move detection this is 10 DeleteEntry plus 10 InsertEntry ops.
    std::string a = "package /mv\nSrc : Type {\n";
    for (int i = 0; i < 10; ++i) a += "    C" + std::to_string(i) + " : int32 = " + std::to_string(i) + "\n";
    a += "}\nDst : Type {\n    K : int32 = 1\n}\n";
    std::string b = "package /mv\nDst : Type {\n    K : int32 = 1\n    Src : Type {\n";
    for (int i = 0; i < 10; ++i) b += "        C" + std::to_string(i) + " : int32 = " + std::to_string(i) + "\n";
    b += "    }\n}\n";

    const auto ra = vsl::text::parse_text(a);
    const auto rb = vsl::text::parse_text(b);
    check(!ra.diags.has_errors() && !rb.diags.has_errors(), "move sources parse");
    if (ra.diags.has_errors() || rb.diags.has_errors()) return;

    const auto p = vsl::diff_models(ra.model, rb.model);
    check(p.ops.size() <= 3, "moving a block is a handful of ops (got " +
                                 std::to_string(p.ops.size()) + ")");

    const vsl::Model applied = vsl::apply_patch(ra.model, p);
    check(vsl::hash_model(applied) == vsl::hash_model(rb.model), "apply reproduces the move");

    // The wire must carry src_path, or a decoded patch cannot replay a move.
    const std::vector<vsl::u8> bytes = vsl::wire::encode_patch(p);
    const vsl::Patch dec = vsl::wire::decode_patch(bytes);
    check(vsl::hash_model(vsl::apply_patch(ra.model, dec)) == vsl::hash_model(rb.model),
          "the decoded patch replays the move");

    // And the inverse must put it back.
    const vsl::Patch inv = vsl::invert_patch(ra.model, p);
    check(vsl::hash_model(vsl::apply_patch(applied, inv)) == vsl::hash_model(ra.model),
          "the inverse restores the original");

    // Same-named but different content must NOT be collapsed into a move.
    std::string c = "package /mv\nSrc : Type {\n    Only : int32 = 1\n}\n"
                    "Dst : Type {\n    Only : int32 = 2\n}\n";
    std::string d = "package /mv\nSrc : Type {\n}\n"
                    "Dst : Type {\n    Only : int32 = 2\n    Other : int32 = 1\n}\n";
    const auto rc = vsl::text::parse_text(c);
    const auto rd = vsl::text::parse_text(d);
    if (!rc.diags.has_errors() && !rd.diags.has_errors()) {
        const auto p2 = vsl::diff_models(rc.model, rd.model);
        const vsl::Model ap2 = vsl::apply_patch(rc.model, p2);
        check(vsl::hash_model(ap2) == vsl::hash_model(rd.model),
              "a delete plus a same-named different entry is not turned into a move");
    }
}

// ---------------------------------------------------------------------------
// DLT5: varint op fields, prefix-compressed paths, interned strings
// ---------------------------------------------------------------------------
static void test_dlt5_compaction() {
    // Many ops in the SAME container: without prefix compression and string
    // interning every op repeats its path, key and source path verbatim.
    std::string a = "package /c\n";
    std::string b = "package /c\n";
    for (int i = 0; i < 300; ++i) {
        a += "Entry_" + std::to_string(i) + " : int32 = 1\n";
        b += "Entry_" + std::to_string(i) + " : int32 = 2\n";
    }
    const auto ra = vsl::text::parse_text(a);
    const auto rb = vsl::text::parse_text(b);
    check(!ra.diags.has_errors() && !rb.diags.has_errors(), "DLT5 sources parse");
    if (ra.diags.has_errors() || rb.diags.has_errors()) return;

    const auto p = vsl::diff_models(ra.model, rb.model);
    check(p.ops.size() == 300, "one op per edited entry (got " +
                                   std::to_string(p.ops.size()) + ")");

    const std::vector<vsl::u8> bytes = vsl::wire::encode_patch(p);
    const vsl::Patch dec = vsl::wire::decode_patch(bytes);
    check(vsl::hash_model(vsl::apply_patch(ra.model, dec)) == vsl::hash_model(rb.model),
          "the DLT5 round-trip reproduces the target");

    // Fields must survive exactly, including paths and the shared-tail sentinel.
    check(dec.ops.size() == p.ops.size(), "op count survives");
    bool fields_ok = true;
    for (size_t i = 0; i < p.ops.size() && i < dec.ops.size(); ++i) {
        if (p.ops[i].path != dec.ops[i].path) fields_ok = false;
        if (p.ops[i].src_path != dec.ops[i].src_path) fields_ok = false;
        if (p.ops[i].index != dec.ops[i].index) fields_ok = false;
        if (p.ops[i].shared_tail != dec.ops[i].shared_tail) fields_ok = false;
    }
    check(fields_ok, "every op field round-trips");

    // Prefix compression and interning are only visible when strings actually
    // repeat, so measure that shape separately: a full reorder of 400 keys puts
    // every key into one op's `order` list. Storing them as raw length-prefixed
    // strings costs roughly 400 x (4 + len); the string table stores each once and
    // the op references them by varint index.
    std::string big_a = "package /r\n";
    std::string big_b = "package /r\n";
    for (int i = 0; i < 400; ++i) big_a += "Key_" + std::to_string(i) + " : int32 = 1\n";
    for (int i = 399; i >= 0; --i) big_b += "Key_" + std::to_string(i) + " : int32 = 1\n";
    const auto rba = vsl::text::parse_text(big_a);
    const auto rbb = vsl::text::parse_text(big_b);
    if (!rba.diags.has_errors() && !rbb.diags.has_errors()) {
        const auto rp = vsl::diff_models(rba.model, rbb.model);
        const std::vector<vsl::u8> rbytes = vsl::wire::encode_patch(rp);
        const std::vector<vsl::u8> rfull = vsl::wire::encode(rbb.model, true);
        check(rbytes.size() * 10 < rfull.size(),
              "a full reorder encodes to under a tenth of the document (" +
                  std::to_string(rbytes.size()) + " vs " + std::to_string(rfull.size()) + ")");
        const vsl::Patch rdec = vsl::wire::decode_patch(rbytes);
        check(vsl::hash_model(vsl::apply_patch(rba.model, rdec)) ==
                  vsl::hash_model(rbb.model),
              "the reorder round-trips");
    }
}

// ---------------------------------------------------------------------------
// Payload arena dedup: repeated types/tails/values are stored once
// ---------------------------------------------------------------------------
static void test_payload_dedup() {
    // 400 entries each set to the same value. Every payload entry has the same
    // declared type, tail shape and value, so without interning the arena holds
    // 400 copies of each. Measured: this is the dominant cost of a many-op delta.
    std::string a = "package /d\n";
    std::string b = "package /d\n";
    for (int i = 0; i < 400; ++i) {
        a += "N" + std::to_string(i) + " : int32 = 1\n";
        b += "N" + std::to_string(i) + " : int32 = 2\n";
    }
    const auto ra = vsl::text::parse_text(a);
    const auto rb = vsl::text::parse_text(b);
    check(!ra.diags.has_errors() && !rb.diags.has_errors(), "dedup sources parse");
    if (ra.diags.has_errors() || rb.diags.has_errors()) return;

    const auto p = vsl::diff_models(ra.model, rb.model);
    check(p.ops.size() == 400, "one op per entry");

    // The arena must not hold one set of records per op. With interning the type,
    // tail and value are shared, so the arena's object counts stay small.
    check(p.payload_arena.types.size() < 40,
          "types are shared, not cloned per op (types=" +
              std::to_string(p.payload_arena.types.size()) + ")");
    check(p.payload_arena.values.size() < 40,
          "values are shared (values=" + std::to_string(p.payload_arena.values.size()) + ")");
    check(p.payload_arena.tails.size() < 40,
          "tails are shared (tails=" + std::to_string(p.payload_arena.tails.size()) + ")");

    const std::vector<vsl::u8> bytes = vsl::wire::encode_patch(p);
    const vsl::Patch dec = vsl::wire::decode_patch(bytes);
    check(vsl::hash_model(vsl::apply_patch(ra.model, dec)) == vsl::hash_model(rb.model),
          "the deduplicated payload still applies correctly");

    // And the inverse must work against the deduplicated payload.
    const vsl::Model applied = vsl::apply_patch(ra.model, p);
    const vsl::Patch inv = vsl::invert_patch(ra.model, p);
    check(vsl::hash_model(vsl::apply_patch(applied, inv)) == vsl::hash_model(ra.model),
          "inversion works with a deduplicated payload");
}

// ---------------------------------------------------------------------------
// Many moves: the container cache must keep apply linear
// ---------------------------------------------------------------------------
static void test_many_moves() {
    // Applying each move by re-reading and rewriting the whole container is
    // O(n^2) — 2,000 moves took 149 ms before the two-container cache. This pins
    // correctness for a long run so the cache cannot silently reorder entries.
    std::string a = "package /mm\nS : Type {\n";
    std::string b = "package /mm\nS : Type {\n}\nD : Type {\n    K : int32 = 1\n";
    for (int i = 0; i < 200; ++i) {
        const std::string line = "    C" + std::to_string(i) + " : int32 = " + std::to_string(i) + "\n";
        a += line;
        b += line;
    }
    a += "}\nD : Type {\n    K : int32 = 1\n}\n";
    b += "}\n";

    const auto ra = vsl::text::parse_text(a);
    const auto rb = vsl::text::parse_text(b);
    check(!ra.diags.has_errors() && !rb.diags.has_errors(), "many-move sources parse");
    if (ra.diags.has_errors() || rb.diags.has_errors()) return;

    const auto p = vsl::diff_models(ra.model, rb.model);
    size_t moves = 0;
    for (const auto& op : p.ops) {
        if (op.op == vsl::PatchOpKind::MoveEntry) ++moves;
    }
    check(moves == 200, "every moved child became a MoveEntry (got " +
                            std::to_string(moves) + ")");

    const vsl::Model applied = vsl::apply_patch(ra.model, p);
    check(vsl::hash_model(applied) == vsl::hash_model(rb.model),
          "200 moves apply to the exact target");

    const vsl::Patch inv = vsl::invert_patch(ra.model, p);
    check(vsl::hash_model(vsl::apply_patch(applied, inv)) == vsl::hash_model(ra.model),
          "and 200 move inverses restore the original");
}

// ---------------------------------------------------------------------------
// Duplicate-named peers: keys are re-derived, so ops must stay resolvable
// ---------------------------------------------------------------------------
static void test_duplicate_names() {
    const auto check_pair = [](const char* label, const std::string& as, const std::string& bs) {
        const auto ra = vsl::text::parse_text(as);
        const auto rb = vsl::text::parse_text(bs);
        check(!ra.diags.has_errors() && !rb.diags.has_errors(),
              std::string(label) + ": sources parse");
        if (ra.diags.has_errors() || rb.diags.has_errors()) return;
        const auto p = vsl::diff_models(ra.model, rb.model);
        const vsl::Model ap = vsl::apply_patch(ra.model, p);
        check(vsl::hash_model(ap) == vsl::hash_model(rb.model),
              std::string(label) + ": applies to the target");
        const vsl::Patch inv = vsl::invert_patch(ra.model, p);
        check(vsl::hash_model(vsl::apply_patch(ap, inv)) == vsl::hash_model(ra.model),
              std::string(label) + ": inverse restores the base");
    };

    check_pair("delete two same-named entries",
               "package /d\nG : Type = [\n    B : int32 = 1\n    B : int32 = 2\n]\n",
               "package /d\nG : Type = []\n");

    // A same-named block moved out while its twin stays behind: the shared-tail
    // path must name the right one of the two.
    std::string body;
    for (int i = 0; i < 40; ++i) body += "        K" + std::to_string(i) + " : int32 = " + std::to_string(i) + "\n";
    const std::string twin_a = "package /d\nG : Type = [\n    B : Type {\n" + body +
                               "    }\n    B : Type {\n" + body + "    }\n]\nD : Type {\n}\n";
    const std::string twin_b = "package /d\nG : Type = [\n    B : Type {\n" + body +
                               "    }\n]\nD : Type {\n    B : Type {\n" + body + "    }\n}\n";
    check_pair("move one of two same-named blocks", twin_a, twin_b);
}

// ---------------------------------------------------------------------------
// Malformed patches must throw, never crash
// ---------------------------------------------------------------------------
static void test_malformed_patch_is_safe() {
    std::string a = "package /f\n";
    std::string b = "package /f\n";
    for (int i = 0; i < 20; ++i) {
        a += "E" + std::to_string(i) + " : int32 = 1\n";
        b += "E" + std::to_string(i) + " : int32 = 2\n";
    }
    b += "New : Type {\n    X : int32 = 1\n}\n";
    const auto ra = vsl::text::parse_text(a);
    const auto rb = vsl::text::parse_text(b);
    if (ra.diags.has_errors() || rb.diags.has_errors()) {
        check(false, "malformed-patch sources parse");
        return;
    }
    const auto p = vsl::diff_models(ra.model, rb.model);
    const std::vector<vsl::u8> full = vsl::wire::encode_patch(p);

    // Truncation at every offset: decode either succeeds or throws.
    bool trunc_ok = true;
    for (size_t cut = 0; cut <= full.size(); ++cut) {
        std::vector<vsl::u8> t(full.begin(), full.begin() + static_cast<long>(cut));
        try {
            (void)vsl::wire::decode_patch(t);
        } catch (const std::exception&) {
        } catch (...) {
            trunc_ok = false;
        }
    }
    check(trunc_ok, "every truncation throws a std::exception rather than crashing");

    // Bit flips: decode+apply either succeeds or throws. This is what used to die
    // with SIGBUS/SIGSEGV — first from unchecked arena indices, then from unbounded
    // clone recursion on a cyclic arena.
    bool flip_ok = true;
    for (int i = 0; i < 400 && flip_ok; ++i) {
        std::vector<vsl::u8> g = full;
        for (int k = 0; k < 3; ++k) {
            if (!g.empty()) {
                g[(static_cast<size_t>(i) * 37 + static_cast<size_t>(k) * 11) % g.size()] ^=
                    static_cast<vsl::u8>(1u << ((i + k) % 8));
            }
        }
        try {
            const vsl::Patch q = vsl::wire::decode_patch(g);
            (void)vsl::apply_patch(ra.model, q);
        } catch (const std::exception&) {
        } catch (...) {
            flip_ok = false;
        }
    }
    check(flip_ok, "a corrupted patch throws rather than crashing");
}

// ---------------------------------------------------------------------------
// Container values bound to an entry, and declared-type-only changes
// ---------------------------------------------------------------------------
static void test_bound_container_and_set_type() {
    // A list value parses as TailKind::Bind over a container. Bind was missing
    // from the container lookup, so a list was never recursed into and appending
    // one item was emitted as a single op carrying the whole list (246 KB).
    std::string la = "package /b\nL = [\n";
    for (int i = 0; i < 200; ++i) la += "    { V = " + std::to_string(i) + " }\n";
    la += "]\n";
    std::string lb = la;
    lb.insert(lb.rfind(']'), "    { V = 9999 }\n");

    const auto ra = vsl::text::parse_text(la);
    const auto rb = vsl::text::parse_text(lb);
    check(!ra.diags.has_errors() && !rb.diags.has_errors(), "list sources parse");
    if (!ra.diags.has_errors() && !rb.diags.has_errors()) {
        const auto p = vsl::diff_models(ra.model, rb.model);
        check(p.ops.size() == 1, "a list append is one op (got " +
                                     std::to_string(p.ops.size()) + ")");
        const vsl::Model ap = vsl::apply_patch(ra.model, p);
        check(vsl::hash_model(ap) == vsl::hash_model(rb.model), "the append applies");
        const auto bytes = vsl::wire::encode_patch(p);
        check(bytes.size() < 2048,
              "the delta carries one item, not the whole list (" +
                  std::to_string(bytes.size()) + " bytes)");
        const vsl::Patch inv = vsl::invert_patch(ra.model, p);
        check(vsl::hash_model(vsl::apply_patch(ap, inv)) == vsl::hash_model(ra.model),
              "the append inverts");
    }

    // Changing only the declared type must not carry the body. SetTail would
    // re-encode it: 174 KB for a 1,500-child block.
    std::string ca = "package /b\nBig : T1 {\n";
    std::string cb = "package /b\nBig : T2 {\n";
    for (int i = 0; i < 200; ++i) {
        const std::string line = "    C" + std::to_string(i) + " : int32 = " + std::to_string(i) + "\n";
        ca += line;
        cb += line;
    }
    ca += "}\n";
    cb += "}\n";

    const auto rca = vsl::text::parse_text(ca);
    const auto rcb = vsl::text::parse_text(cb);
    check(!rca.diags.has_errors() && !rcb.diags.has_errors(), "type-change sources parse");
    if (!rca.diags.has_errors() && !rcb.diags.has_errors()) {
        const auto p = vsl::diff_models(rca.model, rcb.model);
        check(p.ops.size() == 1, "one op for a type change");
        check(p.ops[0].op == vsl::PatchOpKind::SetType,
              "and it is SetType, not SetTail");
        const vsl::Model ap = vsl::apply_patch(rca.model, p);
        check(vsl::hash_model(ap) == vsl::hash_model(rcb.model), "the type change applies");
        const auto bytes = vsl::wire::encode_patch(p);
        check(bytes.size() < 1024,
              "the delta carries the type, not the body (" + std::to_string(bytes.size()) +
                  " bytes)");
        const vsl::Patch inv = vsl::invert_patch(rca.model, p);
        check(vsl::hash_model(vsl::apply_patch(ap, inv)) == vsl::hash_model(rca.model),
              "the type change inverts");
    }
}

// ---------------------------------------------------------------------------
// Findings from the second review
// ---------------------------------------------------------------------------
static void test_second_review_fixes() {
    // #2: an entry whose name starts with the package text. find_base_entry used to
    // strip the package prefix with a bare starts_with, so `/pBig` under package
    // `/p` became `Big` and every shared tail for it was unapplicable.
    std::string body;
    for (int i = 0; i < 200; ++i) body += "        C" + std::to_string(i) + " : int32 = " + std::to_string(i) + "\n";
    {
        const std::string a = "package /p\npBig : Type {\n" + body + "}\n";
        const std::string b = a + "pCopy : Type {\n" + body + "}\n";
        const auto ra = vsl::text::parse_text(a);
        const auto rb = vsl::text::parse_text(b);
        check(!ra.diags.has_errors() && !rb.diags.has_errors(), "#2 sources parse");
        if (!ra.diags.has_errors() && !rb.diags.has_errors()) {
            const auto p = vsl::diff_models(ra.model, rb.model);
            const vsl::Model ap = vsl::apply_patch(ra.model, p);
            check(vsl::hash_model(ap) == vsl::hash_model(rb.model),
                  "#2 a name beginning with the package does not break sharing");
        }
    }

    // #1: SetType on a non-Typed tail. `.a` is a value id there, so writing a type
    // made hash_value index values[] out of range (ASan heap-buffer-overflow).
    {
        const auto a = vsl::text::parse_text("package /p\nX = 5\n");
        vsl::Patch p;
        p.base_hash = vsl::hash_model(a.model);
        p.target_hash = 1;
        vsl::PatchOp op;
        op.op = vsl::PatchOpKind::SetType;
        op.path = "";
        op.entry_id = a.model.root_entries.front();
        std::vector<vsl::u32> args;
        for (int i = 0; i < 100; ++i) {
            args.push_back(p.payload_arena.add_type(
                vsl::TypeRec{vsl::TypeKind::Named, p.payload_arena.add_ref(vsl::RefRec{})}));
        }
        auto [off, cnt] = p.payload_arena.push_chld(args);
        op.payload_id = p.payload_arena.add_type(vsl::TypeRec{vsl::TypeKind::Apply, 0, off, cnt});
        p.ops.push_back(op);

        bool threw = false;
        std::string msg;
        try {
            (void)vsl::apply_patch(a.model, p);
        } catch (const std::exception& e) {
            threw = true;
            msg = e.what();
        }
        check(threw, "#1 SetType on a Bind tail is rejected");
        check(msg.find("non-typed") != std::string::npos,
              "#1 and says why (got: " + msg + ")");
    }

    // #11: an arena with many values must still decode. count(16) for 12-byte value
    // records rejected valid patches.
    {
        std::string a = "package /q\n";
        std::string b = "package /q\n";
        for (int i = 0; i < 1000; ++i) {
            a += "E" + std::to_string(i) + " : int32 = 1\n";
            b += "E" + std::to_string(i) + " : int32 = " + std::to_string(i + 2) + "\n";
        }
        const auto ra = vsl::text::parse_text(a);
        const auto rb = vsl::text::parse_text(b);
        if (!ra.diags.has_errors() && !rb.diags.has_errors()) {
            const auto p = vsl::diff_models(ra.model, rb.model);
            check(p.payload_arena.values.size() > 500, "#11 the arena really holds many values");
            const vsl::Patch q = vsl::wire::decode_patch(vsl::wire::encode_patch(p));
            check(vsl::hash_model(vsl::apply_patch(ra.model, q)) == vsl::hash_model(rb.model),
                  "#11 a many-value patch round-trips");
        }
    }
}

// ---------------------------------------------------------------------------
// Injective keys: a literal name ending in #<digits> must not collide
// ---------------------------------------------------------------------------
static void test_keys_are_injective() {
    const auto pair = [](const char* label, const std::string& as, const std::string& bs) {
        const auto ra = vsl::text::parse_text(as);
        const auto rb = vsl::text::parse_text(bs);
        check(!ra.diags.has_errors() && !rb.diags.has_errors(),
              std::string(label) + ": sources parse");
        if (ra.diags.has_errors() || rb.diags.has_errors()) return;
        const auto p = vsl::diff_models(ra.model, rb.model);
        const vsl::Model ap = vsl::apply_patch(ra.model, p);
        check(vsl::hash_model(ap) == vsl::hash_model(rb.model),
              std::string(label) + ": applies");
        const vsl::Patch inv = vsl::invert_patch(ra.model, p);
        check(vsl::hash_model(vsl::apply_patch(ap, inv)) == vsl::hash_model(ra.model),
              std::string(label) + ": inverts");
    };

    pair("delete one of two A#0 blocks",
         "package /h\nG = [`A#0` : Type { V : int32 = 1 }, `A#0` : Type { V : int32 = 2 }]\n",
         "package /h\nG = [`A#0` : Type { V : int32 = 1 }]\n");
    pair("quoted name containing #",
         "package /h\nG : Type { `x#1` : Type { V : int32 = 1 }, `#1` : Type { V : int32 = 2 } }\n",
         "package /h\nG : Type { `x#1` : Type { V : int32 = 3 } }\n");

    std::string body;
    for (int i = 0; i < 200; ++i) {
        body += "        C" + std::to_string(i) + " : int32 = " + std::to_string(i) + "\n";
    }
    const std::string base = "package /i\n`A#0` : Type {\n" + body +
                             "}\nA = [A : T1 { X = 1 }, A : T2 { X = 2 }]\n";
    const auto ra = vsl::text::parse_text(base);
    const auto rb = vsl::text::parse_text(base + "Copy : Type {\n" + body + "}\n");
    check(!ra.diags.has_errors() && !rb.diags.has_errors(), "quoted name next to indexed list parses");
    if (!ra.diags.has_errors() && !rb.diags.has_errors()) {
        const auto p = vsl::diff_models(ra.model, rb.model);
        check(p.shared_tails.size() == 1,
              "a literal A#0 beside two A does not break the shared-tail index");
        const auto bytes = vsl::wire::encode_patch(p);
        check(bytes.size() < 2048,
              "and the duplicate stays small (" + std::to_string(bytes.size()) + " bytes)");
        check(vsl::hash_model(vsl::apply_patch(ra.model, p)) == vsl::hash_model(rb.model),
              "and applies");
    }
}

// ---------------------------------------------------------------------------
// Quoted names containing '/'
// ---------------------------------------------------------------------------
static void test_quoted_paths_with_slash() {
    const auto pair = [](const char* label, const std::string& as, const std::string& bs) {
        const auto ra = vsl::text::parse_text(as);
        const auto rb = vsl::text::parse_text(bs);
        check(!ra.diags.has_errors() && !rb.diags.has_errors(),
              std::string(label) + ": sources parse");
        if (ra.diags.has_errors() || rb.diags.has_errors()) return;
        const auto p = vsl::diff_models(ra.model, rb.model);
        const vsl::Model ap = vsl::apply_patch(ra.model, p);
        check(vsl::hash_model(ap) == vsl::hash_model(rb.model),
              std::string(label) + ": applies");
        const vsl::Patch inv = vsl::invert_patch(ra.model, p);
        check(vsl::hash_model(vsl::apply_patch(ap, inv)) == vsl::hash_model(ra.model),
              std::string(label) + ": inverts");
    };

    // A quoted name may contain '/'; splitting on every '/' cut it in half so the
    // traversal disagreed with canonical_paths.
    pair("quoted name containing /",
         "package /d\n`q/r` : Foo {\n    B : Foo {\n        V : int32 = 1\n    }\n}\n",
         "package /d\n`q/r` : Foo {\n    B : Foo {\n        V : int32 = 2\n    }\n}\n");
    pair("quoted name with an escaped backtick",
         "package /d\n`a``b/c` : Foo {\n    V : int32 = 1\n}\n",
         "package /d\n`a``b/c` : Foo {\n    V : int32 = 2\n}\n");
    pair("nested quoted names",
         "package /d\n`p/q` : Foo {\n    `r/s` : Foo {\n        V : int32 = 1\n    }\n}\n",
         "package /d\n`p/q` : Foo {\n    `r/s` : Foo {\n        V : int32 = 2\n    }\n}\n");
}

// ---------------------------------------------------------------------------
// Move collapsing must not change the result
// ---------------------------------------------------------------------------
static void test_move_collapse_is_safe() {
    const auto pair = [](const char* label, const std::string& as, const std::string& bs) {
        const auto ra = vsl::text::parse_text(as);
        const auto rb = vsl::text::parse_text(bs);
        check(!ra.diags.has_errors() && !rb.diags.has_errors(),
              std::string(label) + ": sources parse");
        if (ra.diags.has_errors() || rb.diags.has_errors()) return;
        const auto p = vsl::diff_models(ra.model, rb.model);
        const vsl::Model ap = vsl::apply_patch(ra.model, p);
        check(vsl::hash_model(ap) == vsl::hash_model(rb.model),
              std::string(label) + ": applies");
        const vsl::Patch inv = vsl::invert_patch(ra.model, p);
        check(vsl::hash_model(vsl::apply_patch(ap, inv)) == vsl::hash_model(ra.model),
              std::string(label) + ": inverts");
    };

    // Inserting into the container a move leaves: dropping the delete would leave
    // the insert index computed with the moved entry still present.
    pair("insert into A while moving out of A",
         "package /p\nA {\n    X : int32 = 1\n    P : int32 = 2\n}\nB {\n}\n",
         "package /p\nA {\n    P : int32 = 2\n    N : int32 = 9\n}\nB {\n    X : int32 = 1\n}\n");
    // Two containers exchanging entries: a cycle no sequential insertion order satisfies.
    pair("two-container swap",
         "package /p\nA {\n    M : int32 = 1\n    P : int32 = 2\n}\nB {\n    E : int32 = 3\n}\n",
         "package /p\nA {\n    P : int32 = 2\n    E : int32 = 3\n}\nB {\n    M : int32 = 1\n}\n");
    pair("duplicate-name moves out of S",
         "package /p\nS = [G : int32 = 1, G : int32 = 2]\nD = []\n",
         "package /p\nS = []\nD = [G : int32 = 1, G : int32 = 2]\n");
}

// ---------------------------------------------------------------------------
// Reorder addressed by permutation, not by positional keys
// ---------------------------------------------------------------------------
static void test_reorder_by_permutation() {
    const auto pair = [](const char* label, const std::string& as, const std::string& bs) {
        const auto ra = vsl::text::parse_text(as);
        const auto rb = vsl::text::parse_text(bs);
        check(!ra.diags.has_errors() && !rb.diags.has_errors(),
              std::string(label) + ": sources parse");
        if (ra.diags.has_errors() || rb.diags.has_errors()) return;
        const auto p = vsl::diff_models(ra.model, rb.model);
        const vsl::Model ap = vsl::apply_patch(ra.model, p);
        check(vsl::hash_model(ap) == vsl::hash_model(rb.model),
              std::string(label) + ": applies");
        // The permutation has to survive the wire or a decoded patch reorders wrongly.
        const vsl::Patch dec = vsl::wire::decode_patch(vsl::wire::encode_patch(p));
        check(vsl::hash_model(vsl::apply_patch(ra.model, dec)) == vsl::hash_model(rb.model),
              std::string(label) + ": wire round-trip");
        const vsl::Patch inv = vsl::invert_patch(ra.model, p);
        check(vsl::hash_model(vsl::apply_patch(ap, inv)) == vsl::hash_model(ra.model),
              std::string(label) + ": inverts");
    };

    pair("swap two", "package /s\nA : int32 = 1\nB : int32 = 2\n",
         "package /s\nB : int32 = 2\nA : int32 = 1\n");
    pair("rotate three", "package /s\nA : int32 = 1\nB : int32 = 2\nC : int32 = 3\n",
         "package /s\nC : int32 = 3\nA : int32 = 1\nB : int32 = 2\n");
    pair("insert and reorder", "package /s\nA : int32 = 1\nB : int32 = 2\n",
         "package /s\nB : int32 = 2\nN : int32 = 9\nA : int32 = 1\n");
    pair("delete and reorder", "package /s\nA : int32 = 1\nB : int32 = 2\nC : int32 = 3\n",
         "package /s\nC : int32 = 3\nA : int32 = 1\n");

    pair("duplicate inserts plus reorder",
         "package /g\nG [\n    A : Foo = 1\n    B : Foo = [1,2]\n    A = [0,1]\n]\n",
         "package /g\nG [\n    A = [0,1]\n    M : T2 {\n        V : int32 = 1\n    }\n"
         "    A : Foo = 1\n    A = [0,1]\n    B : Foo = [1,2]\n    A = [0,1]\n]\n");
    {
        const auto ra = vsl::text::parse_text(
            "package /g\nItems = [A { X : int32 = 1 }, { Y : int32 = 1 }]\n");
        const auto rb = vsl::text::parse_text(
            "package /g\nItems = [{ Z : int32 = 1 }, { W : int32 = 1 }, A { X : int32 = 1 }, { Y : int32 = 1 }]\n");
        check(!ra.diags.has_errors() && !rb.diags.has_errors(), "mixed list insertion parses");
        if (!ra.diags.has_errors() && !rb.diags.has_errors()) {
            const auto p = vsl::diff_models(ra.model, rb.model);
            check(vsl::hash_model(vsl::apply_patch(ra.model, p)) ==
                      vsl::hash_model(rb.model),
                  "headless inserts plus reorder: applies");
            const vsl::Patch dec = vsl::wire::decode_patch(vsl::wire::encode_patch(p));
            check(vsl::hash_model(vsl::apply_patch(ra.model, dec)) ==
                      vsl::hash_model(rb.model),
                  "headless inserts plus reorder: wire round-trip");
            const vsl::Patch inv = vsl::invert_patch(ra.model, p);
            check(vsl::hash_model(vsl::apply_patch(
                      vsl::apply_patch(ra.model, p), inv)) == vsl::hash_model(ra.model),
                  "headless inserts plus reorder: inverts");
        }
    }
}

// ---------------------------------------------------------------------------
// Ops locate their target by BASE ENTRY ID, which is order independent
// ---------------------------------------------------------------------------
static void test_entry_id_addressing() {
    // A move removes `Box` from the root. diff_entry_list reaches `Dest` first and
    // recurses into it, so the insert (collapsed into a move) is emitted BEFORE the
    // root's own later updates. Position addressing then computed `UseLeaf` at 2 and
    // applied it to a root that already held 2 entries; id addressing cannot drift.
    const std::string as =
        "package /g\nDest : Type {\n    fields = []\n}\nBox : Type {\n    Leaf : int32 = 1\n}\n"
        "UseLeaf : int32 = ${Box.Leaf}\n";
    const std::string bs =
        "package /g\nDest : Type {\n    fields = []\n    Box : Type {\n        Leaf : int32 = 1\n    }\n}\n"
        "UseLeaf : int32 = ${Dest.Box.Leaf}\n";
    const auto ra = vsl::text::parse_text(as);
    const auto rb = vsl::text::parse_text(bs);
    check(!ra.diags.has_errors() && !rb.diags.has_errors(), "entry-id sources parse");
    if (ra.diags.has_errors() || rb.diags.has_errors()) return;

    const auto p = vsl::diff_models(ra.model, rb.model);
    const vsl::Model ap = vsl::apply_patch(ra.model, p);
    check(vsl::hash_model(ap) == vsl::hash_model(rb.model),
          "a nested move does not shift a later update onto the wrong entry");
    const vsl::Patch dec = vsl::wire::decode_patch(vsl::wire::encode_patch(p));
    check(vsl::hash_model(vsl::apply_patch(ra.model, dec)) == vsl::hash_model(rb.model),
          "the entry id survives the wire");
    const vsl::Patch inv = vsl::invert_patch(ra.model, p);
    check(vsl::hash_model(vsl::apply_patch(ap, inv)) == vsl::hash_model(ra.model),
          "and the inverse restores the base");
}

// ---------------------------------------------------------------------------
// Inverse of a delete must be located by id, not by the base position
// ---------------------------------------------------------------------------
static void test_inverse_delete_after_move_out() {
    // A move-out is emitted before the delete that follows it in the same container,
    // so by the time the inverse runs, the base position no longer addresses the
    // deleted entry. Using op.index there cloned the WRONG entry into the undo patch.
    int failures = 0;
    int cases = 0;
    for (int n = 3; n <= 6; ++n) {
        for (int m = 0; m < n; ++m) {
            for (int d = 0; d < n; ++d) {
                if (m == d) continue;
                ++cases;
                std::string as = "package /p\nQ : Type {\n}\nP : Type {\n";
                for (int i = 0; i < n; ++i) {
                    as += "    C" + std::to_string(i) + " : int32 = " + std::to_string(i + 1) + "\n";
                }
                as += "}\n";
                std::string bs = "package /p\nQ : Type {\n    C" + std::to_string(m) +
                                 " : int32 = " + std::to_string(m + 1) + "\n}\nP : Type {\n";
                for (int i = 0; i < n; ++i) {
                    if (i == m || i == d) continue;
                    bs += "    C" + std::to_string(i) + " : int32 = " + std::to_string(i + 1) + "\n";
                }
                bs += "}\n";

                const auto ra = vsl::text::parse_text(as);
                const auto rb = vsl::text::parse_text(bs);
                if (ra.diags.has_errors() || rb.diags.has_errors()) { ++failures; continue; }
                const auto p = vsl::diff_models(ra.model, rb.model);
                const vsl::Model fwd = vsl::apply_patch(ra.model, p);
                if (vsl::hash_model(fwd) != vsl::hash_model(rb.model)) { ++failures; continue; }
                try {
                    const vsl::Patch inv = vsl::invert_patch(ra.model, p);
                    if (vsl::hash_model(vsl::apply_patch(fwd, inv)) !=
                        vsl::hash_model(ra.model)) {
                        ++failures;
                    }
                } catch (const std::exception&) {
                    ++failures;
                }
            }
        }
    }
    check(failures == 0, "every move-out plus delete inverts (" + std::to_string(failures) +
                             " of " + std::to_string(cases) + " failed)");
}

// ---------------------------------------------------------------------------
// A params/typeargs change inverts, with and without a preceding move
// ---------------------------------------------------------------------------
static void test_update_round_trips_without_a_move() {
    // The inverse-id translation pass used to sit inside the MoveEntry branch, so a
    // patch with no move never translated any inverse id. These four shapes all reach
    // a ReplaceEntry and must invert.
    struct Case { const char* name; const char* from; const char* to; };
    const Case cases[] = {
        {"params change", "package /p\nF(a) = 1\n", "package /p\nF(a, b) = 1\n"},
        {"typeargs change", "package /p\nF : T<a> = 1\n", "package /p\nF : T<a,b> = 1\n"},
        {"nested params", "package /p\nTop {\n    F(a) = 1\n}\n",
         "package /p\nTop {\n    F(a, b) = 1\n}\n"},
        {"move then params",
         "package /p\nTop {\n    D {\n        M : int32 = 1\n    }\n    S : int32 = 2\n"
         "    Ren(a) : T = 1\n}\n",
         "package /p\nTop {\n    D {\n        M : int32 = 1\n    }\n    S : int32 = 2\n"
         "    Ren(a, b) : T = 1\n}\n"},
        {"shared-tail replace",
         "package /p\nBig : T {\n    C0 : int32 = 1\n    C1 : int32 = 2\n    C2 : int32 = 3\n}\n"
         "Ren(a) : T = 1\n",
         "package /p\nBig : T {\n    C0 : int32 = 1\n    C1 : int32 = 2\n    C2 : int32 = 3\n}\n"
         "Ren(a, b) : T {\n    C0 : int32 = 1\n    C1 : int32 = 2\n    C2 : int32 = 3\n}\n"},
    };
    for (const Case& c : cases) {
        const auto ra = vsl::text::parse_text(c.from);
        const auto rb = vsl::text::parse_text(c.to);
        check(!ra.diags.has_errors() && !rb.diags.has_errors(),
              std::string(c.name) + ": parses");
        const auto p = vsl::diff_models(ra.model, rb.model);
        // The forward step must be guarded too: when the patch itself is broken this
        // throws, and an uncaught throw would abort the process instead of reporting a
        // failed check.
        bool forward_ok = false;
        vsl::Model fwd;
        try {
            fwd = vsl::apply_patch(ra.model, p);
            forward_ok = vsl::hash_model(fwd) == vsl::hash_model(rb.model);
        } catch (const std::exception&) {
            forward_ok = false;
        }
        check(forward_ok, std::string(c.name) + ": forward reaches target");
        bool inverted = false;
        if (forward_ok) {
            try {
                const vsl::Patch inv = vsl::invert_patch(ra.model, p);
                inverted = vsl::hash_model(vsl::apply_patch(fwd, inv)) == vsl::hash_model(ra.model);
            } catch (const std::exception&) {
                inverted = false;
            }
        }
        check(inverted, std::string(c.name) + ": inverts");
    }
}

static void test_generic_typearg_change() {
    const auto ra = vsl::text::parse_text("package /g\nFoo<A> = 1\n");
    const auto rb = vsl::text::parse_text("package /g\nFoo<B> = 1\n");
    check(!ra.diags.has_errors() && !rb.diags.has_errors(), "generic typearg models parse");
    const auto p = vsl::diff_models(ra.model, rb.model);
    check(!p.ops.empty(), "generic typearg change emits ReplaceEntry op");
    const auto applied = vsl::apply_patch(ra.model, p);
    check(vsl::hash_model(applied) == vsl::hash_model(rb.model),
          "generic typearg patch applies cleanly to target hash");
    const auto inv = vsl::invert_patch(ra.model, p);
    check(vsl::hash_model(vsl::apply_patch(applied, inv)) == vsl::hash_model(ra.model),
          "generic typearg inverse restores base hash");
}

int main() {
    // An exception escaping a test would unwind out of main and kill the process. That
    // is reported by CI as a failure, but as "the binary crashed" rather than as a
    // named check, which sends the next reader looking for a memory bug instead of the
    // assertion that should have caught it. Turn it into a FAIL line.
    try {
    test_shared_tail();
    test_move_detection();
    test_dlt5_compaction();
    test_payload_dedup();
    test_many_moves();
    test_duplicate_names();
    test_malformed_patch_is_safe();
    test_bound_container_and_set_type();
    test_second_review_fixes();
    test_keys_are_injective();
    test_quoted_paths_with_slash();
    test_move_collapse_is_safe();
    test_inverse_delete_after_move_out();
    test_update_round_trips_without_a_move();
    test_reorder_by_permutation();
    test_entry_id_addressing();
    test_value_change();
    test_insert_and_delete();
    test_reorder();
    test_reorder_with_insert_delete();
    test_nested_containers();
    test_tail_and_mounts();
    test_package_and_usings();
    test_wire_roundtrip_of_inverse();
    test_rejects_wrong_base();
    test_identity_patch();
    test_zero_redundancy_value_delta_dlt3();
    test_nested_structs_containers_and_runs_dlt3();
    test_generic_typearg_change();

    std::cout << "Patch invert tests: " << g_pass << " passed, " << g_fail << " failed\n";
    return g_fail == 0 ? 0 : 1;
    } catch (const std::exception& e) {
        std::printf("[FAIL] a test threw: %s\n", e.what());
        ++g_fail;
    } catch (...) {
        std::printf("[FAIL] a test threw a non-standard exception\n");
        ++g_fail;
    }

}
