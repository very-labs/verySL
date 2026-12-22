// Unit tests for the Model's source-file table (Span::file needs a registry).
#include "vsl/model/arena.hpp"
#include "vsl/model/hash.hpp"
#include "vsl/text/parser.hpp"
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

// A single-file model keeps exactly the unnamed slot.
void test_default_table() {
    vsl::Model m = parse_ok("package /p\nA : int32 = 1\n");
    check(m.files.size() == 1, "a fresh model has only the unnamed file slot");
    check(m.files[0].empty(), "slot 0 is the empty name");
    check(m.file_name(0).empty(), "file_name(0) is empty");
    check(m.file_name(99).empty(), "an out-of-range index degrades to empty, not UB");
}

// Interning the same path twice must not grow the table.
void test_intern_dedupes() {
    vsl::Model m = parse_ok("package /p\nA : int32 = 1\n");
    const vsl::u32 a = m.intern_file("Content/A.vsl");
    const vsl::u32 b = m.intern_file("Content/B.vsl");
    const vsl::u32 a2 = m.intern_file("Content/A.vsl");
    check(a == 1, "first interned file takes index 1");
    check(b == 2, "second interned file takes index 2");
    check(a2 == a, "interning the same path returns the same index");
    check(m.files.size() == 3, "the table did not grow on the repeat");
    check(m.file_name(b) == "Content/B.vsl", "file_name round-trips the path");
}

// File names are metadata, like Span: they must not change structural identity.
void test_hash_ignores_file_names() {
    vsl::Model m = parse_ok("package /p\nA : int32 = 1\n");
    const vsl::u64 before = vsl::hash_model(m);
    m.intern_file("Somewhere/Else.vsl");
    check(vsl::hash_model(m) == before, "adding a file name does not change the model hash");
}

// The table must survive both wire profiles and compaction.
void test_roundtrips() {
    vsl::Model m = parse_ok("package /p\nA : int32 = 1\n");
    m.intern_file("Content/A.vsl");
    m.intern_file("Content/B.vsl");

    for (int include_source = 0; include_source < 2; ++include_source) {
        vsl::wire::EncodeOptions opts;
        opts.include_source = include_source != 0;
        const auto bytes = vsl::wire::encode(m, opts);
        const vsl::Model back = vsl::wire::decode(bytes);
        const std::string tag = include_source ? "full profile" : "wire profile";
        if (include_source) {
            check(back.files.size() == m.files.size(), tag + ": file table survives");
            check(back.files.size() > 2 && back.files[2] == "Content/B.vsl",
                  tag + ": file index maps to the same path");
        } else {
            check(back.files.size() == 1, tag + ": names are omitted, not corrupted");
        }
        check(vsl::hash_model(back) == vsl::hash_model(m),
              tag + ": hash unaffected by whether names were carried");
    }

    const vsl::Model compacted = m.compact();
    check(compacted.files.size() == m.files.size(), "compact() keeps the file table");
    check(compacted.files.size() > 1 && compacted.files[1] == "Content/A.vsl",
          "compact() keeps the paths in order");
}

// A model that spans files can be described: every span points at a real slot.
void test_spans_reference_the_table() {
    vsl::Model m = parse_ok("package /p\nA : int32 = 1\n");
    const vsl::u32 second = m.intern_file("Content/Second.vsl");
    vsl::Span sp;
    sp.file = second;
    sp.offset = 10;
    sp.length = 4;
    sp.line = 1;
    const vsl::u32 id = m.add_span(sp);
    check(id != vsl::kNullId, "a span pointing at an interned file is accepted");
    check(m.file_name(m.spans[id].file) == "Content/Second.vsl",
          "the span's file index resolves to the right path");
}

}  // namespace

int main() {
    test_default_table();
    test_intern_dedupes();
    test_hash_ignores_file_names();
    test_roundtrips();
    test_spans_reference_the_table();
    std::printf("File table tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
