// Hot/cold decode: a reader that only needs the tree can skip the diagnostic payload.
#include "vsl/model/hash.hpp"
#include "vsl/model/validate.hpp"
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

struct Fixture {
    vsl::Model model;
    std::vector<vsl::u8> bytes;
};

Fixture make(const char* src) {
    Fixture f;
    auto r = vsl::text::parse_text(src);
    if (r.diags.has_errors()) {
        std::printf("[FAIL] fixture does not parse\n");
        ++g_fail;
    }
    f.model = r.model;
    vsl::wire::EncodeOptions opts;
    opts.include_hashes = true;
    opts.include_spans = true;
    opts.include_source = true;
    f.bytes = vsl::wire::encode(f.model, opts);
    return f;
}

// Skipping the cold payload must not change the tree.
void test_hot_only_keeps_the_tree() {
    Fixture f = make("package /p\nS {\n    A : int32 = 1\n    B {\n        C : int32 = 2\n    }\n}\n");
    const auto full = vsl::wire::decode(f.bytes);
    check(full.spans.size() > 1, "the full artifact carries spans");
    check(!full.source.empty(), "the full artifact carries source");

    vsl::wire::DecodeOptions hot;
    hot.decode_spans = false;
    hot.decode_source = false;
    const auto lean = vsl::wire::decode(f.bytes, hot);

    check(lean.spans.size() == 1, "skip-spans leaves only the null span slot");
    check(lean.source.empty(), "skip-source leaves no source text");
    check(vsl::hash_model(lean) == vsl::hash_model(full),
          "the skipped read hashes identically to the full read");
    check(vsl::validate(lean).ok, "the skipped read is a valid model");
    check(lean.entries.size() == full.entries.size(), "entry count is unchanged");
    check(lean.containers.size() == full.containers.size(), "container count is unchanged");
}

// Each flag must be independent.
void test_flags_are_independent() {
    Fixture f = make("package /p\nS {\n    A : int32 = 1\n}\n");
    vsl::wire::DecodeOptions spans_only;
    spans_only.decode_source = false;
    const auto a = vsl::wire::decode(f.bytes, spans_only);
    check(a.spans.size() > 1, "keeping spans keeps them");
    check(a.source.empty(), "while dropping source");

    vsl::wire::DecodeOptions source_only;
    source_only.decode_spans = false;
    const auto b = vsl::wire::decode(f.bytes, source_only);
    check(b.spans.size() == 1, "dropping spans drops them");
    check(!b.source.empty(), "while keeping source");
}

// The default overload must still behave like the full decode.
void test_default_is_full() {
    Fixture f = make("package /p\nS {\n    A : int32 = 1\n}\n");
    const auto d = vsl::wire::decode(f.bytes);
    const auto e = vsl::wire::decode(f.bytes, vsl::wire::DecodeOptions{});
    check(vsl::hash_model(d) == vsl::hash_model(e), "default options equal the plain decode");
    check(d.spans.size() == e.spans.size(), "default keeps spans");
    check(d.source == e.source, "default keeps source");
}

// Multi-file spans must keep FNAM even when source text is skipped.
void test_spans_without_source_keeps_file_table() {
    auto r = vsl::text::parse_text("package /p\nS {\n    A : int32 = 1\n}\n");
    check(!r.diags.has_errors(), "multi-file fixture parses");
    const vsl::u32 fid = r.model.intern_file("Content/FileA.vsl");
    for (size_t i = 1; i < r.model.spans.size(); ++i) r.model.spans[i].file = fid;

    vsl::wire::EncodeOptions eopts;
    eopts.include_spans = true;
    eopts.include_source = false;
    const auto bytes = vsl::wire::encode(r.model, eopts);

    vsl::wire::DecodeOptions dopts;
    dopts.decode_spans = true;
    dopts.decode_source = false;
    const auto back = vsl::wire::decode(bytes, dopts);
    check(back.files.size() == 2, "FNAM survives spans-only encode/decode");
    check(back.file_name(fid) == "Content/FileA.vsl", "Span::file resolves without SRCE");
    check(vsl::validate(back).ok, "spans-without-source model validates");
}

}  // namespace

int main() {
    test_hot_only_keeps_the_tree();
    test_flags_are_independent();
    test_default_is_full();
    test_spans_without_source_keeps_file_table();
    std::printf("Decode options tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
