#include "vsl/sema/abi.hpp"

#include "vsl/model/hash.hpp"
#include "vsl/text/parser.hpp"

#include <iostream>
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
using sema::ChangeClass;

static Model P(const std::string& src) { return text::parse_text(src).model; }

// ---------------------------------------------------------------------------
// 1. Value-only edits are cosmetic, not breaking
// ---------------------------------------------------------------------------
static void test_value_change_is_cosmetic() {
    const Model a = P("package /g\nHealth : int32 = 100\nName : string = \"a\"\n");
    const Model b = P("package /g\nHealth : int32 = 999\nName : string = \"zzz\"\n");

    check(hash_model(a) != hash_model(b), "model hashes differ");
    check(sema::abi_hash(a) == sema::abi_hash(b), "ABI unchanged by value edits");
    check(sema::classify_change(a, b) == ChangeClass::Cosmetic, "classified cosmetic");
}

// ---------------------------------------------------------------------------
// 2. Interface edits are breaking
// ---------------------------------------------------------------------------
static void test_interface_change_is_breaking() {
    const Model a = P("package /g\nX : int32 = 1\n");
    const Model b = P("package /g\nX : string = \"s\"\n");
    check(sema::abi_hash(a) != sema::abi_hash(b), "declared type change alters ABI");
    check(sema::classify_change(a, b) == ChangeClass::Breaking, "type change is breaking");

    const Model c = P("package /g\nX : int32 = 1\n");
    const Model d = P("package /g\nX : int32 = 1\nY : int32 = 2\n");
    check(sema::classify_change(c, d) == ChangeClass::Breaking, "added entry is breaking");

    const Model e = P("package /g\nA : int32 = 1\nB : int32 = 2\n");
    const Model f = P("package /g\nA : int32 = 1\n");
    check(sema::classify_change(e, f) == ChangeClass::Breaking, "removed entry is breaking");

    const Model g = P("package /p\nX : int32 = 1\n");
    const Model h = P("package /q\nX : int32 = 1\n");
    check(sema::classify_change(g, h) == ChangeClass::Breaking, "package change is breaking");
}

// ---------------------------------------------------------------------------
// 3. Comments / formatting / source text never affect ABI
// ---------------------------------------------------------------------------
static void test_trivia_and_source_ignored() {
    const Model a = P("package /g\nX : int32 = 1\n");
    const Model b = P("// a comment\npackage /g\n\nX : int32 = 1\n");
    check(sema::abi_hash(a) == sema::abi_hash(b), "comments do not affect ABI");
    check(sema::classify_change(a, b) != ChangeClass::Breaking, "comment edit is not breaking");
}

// ---------------------------------------------------------------------------
// 4. Decorator type names matter; bag values do not (by default)
// ---------------------------------------------------------------------------
static void test_decorator_contract() {
    const Model plain = P("package /g\nX : int32 = 1\n");
    const Model deco = P("package /g\n#[Doc{ text = \"hi\" }]\nX : int32 = 1\n");
    check(sema::abi_hash(plain) != sema::abi_hash(deco),
          "adding a decorator changes ABI");

    const Model d1 = P("package /g\n#[Doc{ text = \"one\" }]\nX : int32 = 1\n");
    const Model d2 = P("package /g\n#[Doc{ text = \"two\" }]\nX : int32 = 1\n");
    check(sema::abi_hash(d1) == sema::abi_hash(d2),
          "decorator bag value does not affect ABI by default");
    check(sema::classify_change(d1, d2) == ChangeClass::Cosmetic,
          "decorator value edit is cosmetic by default");

    // A Profile that treats bag values as contract-bearing can opt in.
    sema::AbiOptions strict;
    strict.include_decorator_values = true;
    check(sema::abi_hash(d1, strict) != sema::abi_hash(d2, strict),
          "opting in makes decorator values part of the ABI");
    check(sema::classify_change(d1, d2, strict) == ChangeClass::Breaking,
          "opted-in decorator value edit is breaking");

    // A bag FIELD rename is a contract change even without values.
    const Model f1 = P("package /g\n#[Doc{ text = \"x\" }]\nY : int32 = 1\n");
    const Model f2 = P("package /g\n#[Doc{ label = \"x\" }]\nY : int32 = 1\n");
    check(sema::abi_hash(f1) != sema::abi_hash(f2),
          "decorator bag field rename changes ABI");
}

// ---------------------------------------------------------------------------
// 5. Explicit UID is part of the ABI
// ---------------------------------------------------------------------------
static void test_uid_is_contract() {
    const Model a = P("package /g\n#[Uid{ id = \"k1\" }]\nX : int32 = 1\n");
    const Model b = P("package /g\n#[Uid{ id = \"k2\" }]\nX : int32 = 1\n");
    check(sema::abi_hash(a) != sema::abi_hash(b), "changing an explicit UID changes ABI");

    // A rename that keeps the UID is still an interface change (path is contract).
    const Model c = P("package /g\n#[Uid{ id = \"k\" }]\nOld : int32 = 1\n");
    const Model d = P("package /g\n#[Uid{ id = \"k\" }]\nNew : int32 = 1\n");
    check(sema::abi_hash(c) != sema::abi_hash(d), "renaming an entry changes ABI");
}

// ---------------------------------------------------------------------------
// 6. Per-entity ABI + stability
// ---------------------------------------------------------------------------
static void test_entity_abi() {
    const Model m = P(R"(
package /g
A : int32 = 1
Outer : Type {
    Inner : int32 = 2
}
)");

    const auto ents = sema::abi_entities(m);
    check(ents.size() == 3, "one ABI record per entry");
    bool saw_inner = false;
    for (const auto& e : ents) {
        if (e.canonical_path == "/g/Outer/Inner") saw_inner = true;
        check(e.abi != 0, "entity ABI is non-zero for " + e.canonical_path);
    }
    check(saw_inner, "nested entry has its own ABI record");

    // Stable across repeated calls.
    const auto again = sema::abi_entities(m);
    check(again.size() == ents.size(), "entity ABI count is stable");
    for (size_t i = 0; i < ents.size() && i < again.size(); ++i) {
        check(ents[i].abi == again[i].abi, "entity ABI is deterministic");
    }

    // Changing a child must not change the parent's own shell ABI.
    const Model m2 = P(R"(
package /g
A : int32 = 1
Outer : Type {
    Inner : int32 = 99
}
)");
    const auto ents2 = sema::abi_entities(m2);
    const sema::EntityAbi* p1 = nullptr;
    const sema::EntityAbi* p2 = nullptr;
    for (const auto& e : ents) if (e.canonical_path == "/g/Outer") p1 = &e;
    for (const auto& e : ents2) if (e.canonical_path == "/g/Outer") p2 = &e;
    check(p1 && p2 && p1->abi == p2->abi, "child value change leaves parent shell ABI intact");
}

// ---------------------------------------------------------------------------
// 7. Identity + opt-in values
// ---------------------------------------------------------------------------
static void test_identity_and_options() {
    const Model a = P("package /g\nX : int32 = 1\n");
    check(sema::classify_change(a, a) == ChangeClass::Identical, "same model is Identical");

    sema::AbiOptions with_values;
    with_values.include_values = true;
    const Model b = P("package /g\nX : int32 = 2\n");
    check(sema::abi_hash(a, with_values) != sema::abi_hash(b, with_values),
          "opting in values makes a value edit change the ABI");

    check(std::string(sema::change_class_name(ChangeClass::Breaking)) == "breaking",
          "change_class_name breaking");
    check(std::string(sema::change_class_name(ChangeClass::Cosmetic)) == "cosmetic",
          "change_class_name cosmetic");
}

int main() {
    test_value_change_is_cosmetic();
    test_interface_change_is_breaking();
    test_trivia_and_source_ignored();
    test_decorator_contract();
    test_uid_is_contract();
    test_entity_abi();
    test_identity_and_options();

    std::cout << "Semantic ABI hash tests: " << g_pass << " passed, " << g_fail << " failed\n";
    return g_fail == 0 ? 0 : 1;
}
