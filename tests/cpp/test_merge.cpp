// Model merging: two parsed files become one walkable arena model.
#include "vsl/model/hash.hpp"
#include "vsl/model/merge.hpp"
#include "vsl/model/validate.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"
#include "vsl/wire/vslb.hpp"

#include <cstdio>
#include <string>

namespace {

int g_pass = 0;
int g_fail = 0;

void check(bool cond, const std::string& what) {
    if (cond) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("[FAIL] %s\n", what.c_str());
    }
}

vsl::Model parse_ok(const char* src) {
    auto r = vsl::text::parse_text(src);
    if (r.diags.has_errors()) {
        std::printf("[FAIL] fixture does not parse: %s\n", src);
        ++g_fail;
    }
    return r.model;
}

// The merged model must equal, structurally, the model parsed from the concatenation.
void test_merge_equals_concatenation() {
    const auto a = parse_ok("package /p\nA {\n    X : int32 = 1\n}\n");
    const auto b = parse_ok("package /p\nB {\n    Y : int32 = 2\n}\n");
    const auto both = parse_ok("package /p\nA {\n    X : int32 = 1\n}\nB {\n    Y : int32 = 2\n}\n");

    vsl::Model merged = a;  // start from a copy
    const auto r = vsl::merge_from(merged, b);
    check(r.ok, "merge succeeds");
    check(r.roots_added == 1, "one root was appended");
    check(merged.root_entries.size() == both.root_entries.size(), "root count matches");
    check(vsl::hash_model(merged) == vsl::hash_model(both),
          "merged model hashes like the concatenation");
    check(vsl::validate(merged).ok, "merged model validates");

    auto left = parse_ok("#[!Shared] A\n!Shared = [!0]\n!0 = [One]\n");
    const auto right = parse_ok("#[!Shared] Shared\n!Shared = [!0]\n!0 = [Two]\n");
    check(vsl::merge_from(left, right).ok && left.metadata_decls.size() == 4 &&
          left.root_entries.size() == 2 && left.metadata_errors().empty() &&
          left.find_entry_mount(left.root_entries[0], "One") && left.find_entry_mount(left.root_entries[1], "Two") &&
          left.format_ref(left.entries[left.root_entries[1]].head) == "Shared" &&
          left.format_ref(left.entries[left.metadata_decls.back()].head) == "1" &&
          left.structural_equals(parse_ok(vsl::text::print_model(left).c_str())), "isolate colliding declarations and preserve object names");
}

// The destination must not observe the source's arenas afterwards.
void test_merge_copies() {
    auto a = parse_ok("package /p\nA {\n    X : int32 = 1\n}\n");
    auto b = parse_ok("package /p\nB {\n    Y : int32 = 2\n}\n");
    vsl::Model merged = a;
    check(vsl::merge_from(merged, b).ok, "merge succeeds");
    const vsl::u64 before = vsl::hash_model(merged);

    // Dropping the source afterwards must not affect the merged model.
    b = vsl::Model();
    check(vsl::hash_model(merged) == before, "the merged model owns its own arena");
    check(vsl::validate(merged).ok, "still valid after the source is gone");
}

// A package mismatch is refused, and the destination is left untouched.
void test_package_mismatch_refused() {
    const auto a = parse_ok("package /one\nA {\n    X : int32 = 1\n}\n");
    const auto b = parse_ok("package /two\nB {\n    Y : int32 = 2\n}\n");
    vsl::Model merged = a;
    const vsl::u64 before = vsl::hash_model(merged);
    std::string err;
    check(!vsl::merge_from(merged, b, &err), "a package mismatch is refused");
    check(!err.empty(), "the refusal carries a message");
    check(vsl::hash_model(merged) == before, "the destination is unchanged");
}

// Roots-only / usings-only switches must be honoured.
void test_switches() {
    const auto a = parse_ok("package /p\nusing /std/math\nA {\n    X : int32 = 1\n}\n");
    const auto b = parse_ok("package /p\nusing /std/math\nusing /std/time\nB {\n    Y : int32 = 2\n}\n");

    vsl::Model roots_only = a;
    vsl::MergeOptions o;
    o.merge_usings = false;
    check(vsl::merge_from(roots_only, b, o).ok, "roots-only merge succeeds");
    check(roots_only.root_entries.size() == 2, "roots-only added the root");
    check(roots_only.usings.size() == a.usings.size(), "roots-only added no using");

    vsl::Model usings_only = a;
    vsl::MergeOptions o2;
    o2.merge_roots = false;
    const auto r2 = vsl::merge_from(usings_only, b, o2);
    check(r2.ok, "usings-only merge succeeds");
    check(usings_only.root_entries.size() == a.root_entries.size(), "usings-only added no root");
    check(r2.usings_added == 1, "usings-only added exactly the new clause (shared one skipped)");
}

// Merging is transitive: three parts, then compare against the concatenation.
void test_three_parts_transitive() {
    const auto a = parse_ok("package /p\nA {\n    X : int32 = 1\n}\n");
    const auto b = parse_ok("package /p\nB {\n    Y : int32 = 2\n}\n");
    const auto c = parse_ok("package /p\nC {\n    Z : int32 = 3\n}\n");
    const auto all = parse_ok("package /p\nA {\n    X : int32 = 1\n}\nB {\n    Y : int32 = 2\n}\n"
                              "C {\n    Z : int32 = 3\n}\n");

    vsl::Model merged = a;
    check(vsl::merge_from(merged, b).ok, "second merge succeeds");
    check(vsl::merge_from(merged, c).ok, "third merge succeeds");
    check(vsl::hash_model(merged) == vsl::hash_model(all),
          "three-part merge hashes like the concatenation");
}

// A merged model must survive the wire and come back equal.
void test_merge_wire_roundtrip() {
    const auto a = parse_ok("package /p\nA {\n    X : int32 = 1\n}\n");
    const auto b = parse_ok("package /p\nB {\n    Y : int32 = 2\n}\n");
    vsl::Model merged = a;
    check(vsl::merge_from(merged, b).ok, "merge succeeds");
    vsl::wire::EncodeOptions opts;
    const auto bytes = vsl::wire::encode(merged, opts);
    const auto back = vsl::wire::decode(bytes);
    check(vsl::hash_model(back) == vsl::hash_model(merged), "wire round-trip preserves the merge");
    check(vsl::validate(back).ok, "the round-tripped merge validates");
}

void test_self_merge() {
    const auto a = parse_ok("package /p\nA {\n    X : int32 = 1\n}\n");
    vsl::Model m = a;
    check(!vsl::merge_from(m, m).ok, "self-merge refuses duplicate root names");
    check(m.structural_equals(a) && m.entries.size() == a.entries.size(), "self-merge leaves roots intact");
    const auto conflict = parse_ok("package /p\nusing /other\nB = 2\nA = 3\n!0 = [Tag]\n");
    check(!vsl::merge_from(m, conflict).ok && m.structural_equals(a) && m.entries.size() == a.entries.size(),
          "a late name collision cannot partially merge roots, metadata or imports");
    vsl::MergeOptions imports;
    imports.merge_roots = false;
    check(vsl::merge_from(m, conflict, imports).ok && m.usings.size() == 1 && m.root_entries.size() == 1,
          "imports-only merge ignores root collisions");
    check(vsl::validate(m).ok, "model validates after rejecting duplicate roots");
}

// Rejected merges must leave the destination arena completely untouched.
void test_rejected_merge_leaves_arenas_untouched() {
    vsl::Model dst = parse_ok("package /p\nA : int32 = 1\n");
    vsl::Model bad = parse_ok("package /p\nB : int32 = 2\n");
    bad.root_entries.push_back(9999);

    const size_t entries_before = dst.entries.size();
    const size_t strings_before = dst.strings.size();
    const size_t spans_before = dst.spans.size();
    const auto r = vsl::merge_from(dst, bad);
    check(!r.ok, "merge with out-of-range root is rejected");
    check(dst.entries.size() == entries_before, "rejected merge did not grow entries");
    check(dst.strings.size() == strings_before, "rejected merge did not grow strings");
    check(dst.spans.size() == spans_before, "rejected merge did not grow spans");
}

// Merging models with file tables must remap Span::file rather than colliding indices.
void test_merge_remaps_file_table() {
    vsl::Model dst = parse_ok("package /p\nA : int32 = 1\n");
    const vsl::u32 f_dst = dst.intern_file("Content/Dst.vsl");
    for (size_t i = 1; i < dst.spans.size(); ++i) dst.spans[i].file = f_dst;

    vsl::Model src = parse_ok("package /p\nB : int32 = 2\n");
    const vsl::u32 f_src = src.intern_file("Content/Src.vsl");
    for (size_t i = 1; i < src.spans.size(); ++i) src.spans[i].file = f_src;

    check(vsl::merge_from(dst, src).ok, "multi-file merge succeeds");
    check(dst.files.size() == 3, "merged model carries both file names");
    check(vsl::validate(dst).ok, "merged multi-file model validates");
    const vsl::u32 cloned_root = dst.root_entries.back();
    const vsl::u32 span_id = dst.entries[cloned_root].span;
    check(span_id != vsl::kNullId && dst.file_name(dst.spans[span_id].file) == "Content/Src.vsl",
          "cloned root span resolves to Content/Src.vsl");
}

// Using deduplication must compare mount content, not arena-local mount ids.
void test_using_dedup_by_mount_content() {
    vsl::Model dst = parse_ok("package /p\n#[DepA]\nusing /x\nA : int32 = 1\n");
    vsl::Model src_diff = parse_ok("package /p\n#[DepB]\nusing /x\nB : int32 = 2\n");
    const auto r1 = vsl::merge_from(dst, src_diff);
    check(r1.ok, "merge with distinct using mounts succeeds");
    check(r1.usings_added == 1, "different mount content at same local id is NOT dropped");

    vsl::Model src_same = parse_ok("package /p\n#[Other]\nusing /w\n#[DepA]\nusing /x\nC : int32 = 3\n");
    const auto r2 = vsl::merge_from(dst, src_same);
    check(r2.ok, "merge with shared using mount at different local id succeeds");
    check(r2.usings_added == 1, "identical mount content at different local id IS deduped");
}

}  // namespace

int main() {
    test_merge_equals_concatenation();
    test_merge_copies();
    test_package_mismatch_refused();
    test_switches();
    test_three_parts_transitive();
    test_merge_wire_roundtrip();
    test_self_merge();
    test_rejected_merge_leaves_arenas_untouched();
    test_merge_remaps_file_table();
    test_using_dedup_by_mount_content();
    std::printf("Merge tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
