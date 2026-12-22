// The read-only view must expose exactly the same traversal facts as a decoded Model.
// Because the encoder renumbers tail/value ids in its own traversal order, the oracle is
// `decode(encode(m))` — that model lives in the buffer's id space — and NOT `m` itself.
#include "vsl/text/parser.hpp"
#include "vsl/wire/vslb.hpp"

#include <cstdio>
#include <string>
#include <vector>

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

// Compare every accessor against the decoded model, field by field.
void verify(const char* name, const char* src) {
    auto r = vsl::text::parse_text(src);
    check(!r.diags.has_errors(), std::string(name) + ": fixture parses");
    if (r.diags.has_errors()) return;

    vsl::wire::EncodeOptions opts;
    opts.include_hashes = true;
    const auto bytes = vsl::wire::encode(r.model, opts);
    const auto v = vsl::wire::VslbView::open(bytes);
    const auto d = vsl::wire::decode(bytes);  // same id space as the buffer

    check(v.entry_count() == d.entries.size() - 1, std::string(name) + ": entry count");
    check(v.tail_count() == d.tails.size() - 1, std::string(name) + ": tail count");
    check(v.value_count() == d.values.size() - 1, std::string(name) + ": value count");
    check(v.container_count() == d.containers.size() - 1, std::string(name) + ": container count");

    int tail_bad = 0;
    for (vsl::u32 e = 1; e <= v.entry_count(); ++e) {
        if (v.entry_tail(e) != d.entries[e].tail) ++tail_bad;
        if (v.entry_params_container(e) != d.entries[e].params) ++tail_bad;
    }
    check(tail_bad == 0, std::string(name) + ": entry fields match the decoded model");

    int tail_bad2 = 0;
    for (vsl::u32 t = 1; t <= v.tail_count(); ++t) {
        if (v.tail_kind(t) != static_cast<vsl::u32>(d.tails[t].kind)) ++tail_bad2;
        if (v.tail_field_a(t) != d.tails[t].a) ++tail_bad2;
        if (v.tail_field_b(t) != d.tails[t].b) ++tail_bad2;
    }
    check(tail_bad2 == 0, std::string(name) + ": tail records match");

    int val_bad = 0;
    for (vsl::u32 val = 1; val <= v.value_count(); ++val) {
        if (v.value_kind(val) != static_cast<vsl::u32>(d.values[val].kind)) ++val_bad;
        if (v.value_payload(val) != d.values[val].payload) ++val_bad;
    }
    check(val_bad == 0, std::string(name) + ": value records match");

    auto model_tail_body = [&](vsl::u32 tid) -> vsl::u32 {
        for (int g = 0; g < 8 && tid != vsl::kNullId && tid < d.tails.size(); ++g) {
            const auto& t = d.tails[tid];
            if (t.kind == vsl::TailKind::Body) return t.a;
            if (t.kind == vsl::TailKind::Typed) { tid = t.b; continue; }
            if (t.kind == vsl::TailKind::Bind || t.kind == vsl::TailKind::In ||
                t.kind == vsl::TailKind::Bare) {
                if (t.a != vsl::kNullId && t.a < d.values.size() &&
                    d.values[t.a].kind == vsl::ValueKind::Container) {
                    return static_cast<vsl::u32>(d.values[t.a].payload);
                }
                return vsl::kNullId;
            }
            return vsl::kNullId;
        }
        return vsl::kNullId;
    };
    int body_bad = 0;
    for (vsl::u32 t = 1; t <= v.tail_count(); ++t) {
        if (v.tail_body_container(t) != model_tail_body(t)) ++body_bad;
    }
    check(body_bad == 0, std::string(name) + ": tail_body_container matches for every tail");

    int cont_bad = 0;
    for (vsl::u32 c = 1; c <= v.container_count(); ++c) {
        if (v.container_entry_count(c) != d.containers[c].entries_cnt) ++cont_bad;
        for (vsl::u32 i = 0; i < v.container_entry_count(c); ++i) {
            if (v.container_entry_at(c, i) != d.chld[d.containers[c].entries_off + i]) ++cont_bad;
        }
    }
    check(cont_bad == 0, std::string(name) + ": container children match CHLD");

    // A body is reachable from the root through the tail chain.
    bool reached_body = false;
    for (vsl::u32 i = 0; i < v.root_entry_count() && !reached_body; ++i) {
        const vsl::u32 e = v.root_entry_id(i);
        if (v.tail_body_container(v.entry_tail(e)) != vsl::kNullId) reached_body = true;
    }
    check(reached_body, std::string(name) + ": a root reaches a body container");
}

// Out-of-range ids must degrade, never read outside the mapping.
void verify_bounds() {
    auto r = vsl::text::parse_text("package /p\nS { A : int32 = 1 }\n");
    vsl::wire::EncodeOptions opts;
    const auto bytes = vsl::wire::encode(r.model, opts);
    const auto v = vsl::wire::VslbView::open(bytes);
    check(v.entry_tail(0) == vsl::kNullId, "entry_tail(0) is null");
    check(v.entry_tail(1u << 20) == vsl::kNullId, "entry_tail past the table is null");
    check(v.tail_kind(1u << 20) == 0, "tail_kind past the table is zero");
    check(v.container_entry_at(1u << 20, 0) == vsl::kNullId, "container past the table is null");
    check(v.container_entry_at(1, 1u << 20) == vsl::kNullId, "child index past count is null");
    check(v.value_kind(1u << 20) == 0, "value_kind past the table is zero");
    check(v.tail_body_container(1u << 20) == vsl::kNullId, "no body for an absent tail");
}

}  // namespace

int main() {
    verify("flat", "package /p\nS {\n    A : int32 = 1\n}\n");
    verify("nested",
           "package /p\nS {\n    A : int32 = 1\n    B {\n        C : int32 = 2\n"
           "        D {\n            E : int32 = 3\n        }\n    }\n}\n");
    verify("list", "package /p\nS {\n    L = [1, 2, 3]\n}\n");
    verify("params", "package /p\nS(a, b) : T {\n    A : int32 = 1\n}\n");
    verify("headless", "package /p\nItems = [S {\n    A : int32 = 1\n}, {\n    H : int32 = 2\n}]\n");
    verify_bounds();
    std::printf("View traversal tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
