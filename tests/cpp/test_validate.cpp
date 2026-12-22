// Public model validation: in-range ids, bounded depth, bounded node count, cycles.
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

vsl::Model parse_ok(const std::string& src) {
    auto r = vsl::text::parse_text(src);
    if (r.diags.has_errors()) {
        std::printf("[FAIL] fixture does not parse\n");
        ++g_fail;
    }
    return r.model;
}

// Every well-formed model the parser can build must validate, and the report must
// describe what was walked rather than being a stub that always says yes.
void test_valid_models() {
    struct Case { const char* name; const char* src; };
    const Case cases[] = {
        {"flat", "package /p\nS {\n    A : int32 = 1\n}\n"},
        {"nested",
         "package /p\nS {\n    B {\n        C {\n            D : int32 = 1\n        }\n    }\n}\n"},
        {"list", "package /p\nS {\n    L = [1, 2, 3]\n}\n"},
        {"params", "package /p\nS(a, b) : T {\n    A : int32 = 1\n}\n"},
        {"map", "package /p\nS {\n    M = {\n        k = 1\n    }\n}\n"},

    };
    for (const Case& c : cases) {
        const vsl::Model m = parse_ok(c.src);
        const auto r = vsl::validate(m);
        check(r.ok, std::string(c.name) + ": validates");
        check(r.visited > 0, std::string(c.name) + ": visited at least the root");
    }
}

// A round-tripped model must validate exactly like the original.
void test_wire_roundtrip_validates() {
    const vsl::Model m = parse_ok("package /p\nS {\n    A : int32 = 1\n    B {\n        C : int32 = 2\n"
                                 "    }\n}\n");
    vsl::wire::EncodeOptions opts;
    const auto bytes = vsl::wire::encode(m, opts);
    const vsl::Model back = vsl::wire::decode(bytes);
    check(vsl::validate(back).ok, "decoded model validates");
    check(vsl::validate(m).ok, "source model validates");
}

// An out-of-range id must be reported, with a message naming the field.
void test_out_of_range_id() {
    vsl::Model m = parse_ok("package /p\nS {\n    A : int32 = 1\n}\n");
    check(vsl::validate(m).ok, "baseline is valid");
    m.entries[1].tail = 0xFFFFu;  // no such tail
    std::string err;
    check(!vsl::validate(m, &err), "an out-of-range tail id is rejected");
    check(!err.empty(), "the rejection carries a message");
    m.entries[1].tail = vsl::kNullId;
    check(vsl::validate(m).ok, "clearing the field makes it valid again");
}

// The depth ceiling must actually be enforced — this is the property a plain index
// check cannot provide, and the reason the limits exist.
void test_depth_limit() {
    // 40 nested containers.
    std::string src = "package /p\nS {\n";
    for (int i = 0; i < 40; ++i) src += std::string(i + 2, ' ') + "N {\n";
    src += std::string(42, ' ') + "X : int32 = 1\n";
    for (int i = 0; i < 40; ++i) src += "}\n";
    src += "}\n";
    const vsl::Model m = parse_ok(src);
    check(vsl::validate(m).ok, "a deeply nested model is valid by default");

    vsl::ValidateLimits tight;
    tight.max_depth = 5;
    const auto r = vsl::validate(m, tight);
    check(!r.ok, "a depth limit below the nesting is rejected");
    check(r.error.find("depth") != std::string::npos, "the message says it was the depth");
}

// The node budget must be enforced too.
void test_node_budget() {
    std::string src = "package /p\nS {\n";
    for (int i = 0; i < 20; ++i) src += "    A" + std::to_string(i) + " : int32 = 1\n";
    src += "}\n";
    const vsl::Model m = parse_ok(src);
    check(vsl::validate(m).ok, "a wide model is valid by default");

    vsl::ValidateLimits tight;
    tight.max_nodes = 3;
    const auto r = vsl::validate(m, tight);
    check(!r.ok, "a node budget below the entry count is rejected");
    check(r.error.find("budget") != std::string::npos, "the message says it was the budget");
}

// A cycle must be reported rather than hanging or overflowing the stack.
void test_cycle_is_rejected() {
    vsl::Model m = parse_ok("package /p\nS {\n    A : int32 = 1\n}\n");
    if (!vsl::validate(m).ok) {
        check(false, "baseline before the cycle test");
        return;
    }
    // Give the root a Body tail whose container holds the root entry itself.
    const vsl::u32 root = m.root_entries.front();
    const auto [off, cnt] = m.push_chld({root});
    vsl::ContainerRec c;
    c.kind = vsl::ContainerKind::Brace;
    c.role = vsl::ContainerRole::Block;
    c.entries_off = off;
    c.entries_cnt = cnt;
    const vsl::u32 cid = m.add_container(c);
    vsl::TailRec body;
    body.kind = vsl::TailKind::Body;
    body.a = cid;
    m.entries[root].tail = m.add_tail(body);
    const auto r = vsl::validate(m);
    check(!r.ok, "a body that contains its own entry is rejected");
    check(r.error.find("cycle") != std::string::npos, "the message mentions the cycle");
}

// A body that reaches itself through a container must be rejected: hash_model follows
// the same edges and would recurse forever, so certifying this model was worse than
// useless.
void test_container_cycle_is_rejected() {
    vsl::Model m = parse_ok("package /p\nS {\n    A : int32 = 1\n}\n");
    const vsl::u32 root = m.root_entries.front();
    const auto [off, cnt] = m.push_chld({root});
    vsl::ContainerRec c;
    c.kind = vsl::ContainerKind::Brace;
    c.role = vsl::ContainerRole::Block;
    c.entries_off = off;
    c.entries_cnt = cnt;
    const vsl::u32 cid = m.add_container(c);
    vsl::TailRec b;
    b.kind = vsl::TailKind::Body;
    b.a = cid;
    m.entries[root].tail = m.add_tail(b);
    check(!vsl::validate(m).ok, "a container that holds its own entry is rejected");
}

// A Typed tail chains through its init tail without passing a container, so a
// self-referential one used to recurse forever.
void test_tail_cycle_is_rejected() {
    vsl::Model m = parse_ok("package /p\nS {\n    A : int32 = 1\n}\n");
    vsl::TailRec t;
    t.kind = vsl::TailKind::Typed;
    const vsl::u32 tid = m.add_tail(t);
    m.tails[tid].b = tid;
    m.entries[m.root_entries.front()].tail = tid;
    const auto r = vsl::validate(m);
    check(!r.ok, "a self-referential Typed tail is rejected");
    check(r.error.find("tail") != std::string::npos, "the message names the tail");
}

// Mount tables live in chld, and hash_model indexes the mount arena from them.
void test_mount_tables_are_checked() {
    vsl::Model m = parse_ok("package /p\nS {\n    A : int32 = 1\n}\n");
    check(vsl::validate(m).ok, "baseline before the mount test");
    m.package_mounts_off = 999;
    m.package_mounts_cnt = 1;
    const auto r = vsl::validate(m);
    check(!r.ok, "an out-of-range package mount list is rejected");
    check(r.error.find("mount") != std::string::npos, "the message names the mounts");
}

// A shared body is legal — only a body on the current path is a cycle.
void test_shared_body_is_allowed() {
    vsl::Model m = parse_ok("package /p\nS {\n    A : int32 = 1\n}\nT {\n    B : int32 = 2\n}\n");
    // Point T's tail at S's tail so both roots share the same container (a DAG, not a cycle).
    m.entries[m.root_entries[1]].tail = m.entries[m.root_entries[0]].tail;
    check(vsl::validate(m).ok, "two roots sharing the same body container is allowed");
}

// TailKind::Out stores (targets_off, targets_cnt, container_id), not a ValueId.
void test_out_tail_and_mount_cycle() {
    // Valid Out tail with chld offset > values.size() must be accepted.
    {
        vsl::Model m = parse_ok("package /p\nS {\n    A : int32 = 1\n    B -> Target\n}\n");
        const auto r = vsl::validate(m);
        check(r.ok, "valid Out tail model is accepted");
    }
    // Self-referential Mount cycle must be rejected.
    {
        vsl::Model m = parse_ok("package /p\n#[Tag]\nS { A : int32 = 1 }\n");
        const vsl::u32 root = m.root_entries.front();
        if (m.entries[root].mounts_cnt > 0) {
            const vsl::u32 mid = m.chld[m.entries[root].mounts_off];
            m.mounts[mid].payload_kind = vsl::MountPayloadKind::Mount;
            m.mounts[mid].payload = mid;
            const auto r = vsl::validate(m);
            check(!r.ok, "a self-referential mount is rejected");
            check(r.error.find("mount") != std::string::npos, "the message names the mount");
        } else {
            check(false, "mount fixture has an attached mount");
        }
    }
    {
        vsl::Model m = parse_ok("package /p\n#[!S] S = 1\n!S = [Tag]\n");
        check(vsl::validate(m).ok, "a declaration and an object can have the same name");
        m.metadata_decls.push_back(static_cast<vsl::u32>(m.entries.size()));
        check(!vsl::validate(m).ok, "invalid metadata declaration id is rejected");
    }
    // Long acyclic Typed tail chain must hit max_depth.
    {
        vsl::Model m = parse_ok("package /p\nS { A : int32 = 1 }\n");
        vsl::u32 prev = vsl::kNullId;
        for (int i = 0; i < 30; ++i) {
            vsl::TailRec t;
            t.kind = vsl::TailKind::Typed;
            t.b = prev;
            prev = m.add_tail(t);
        }
        m.entries[m.root_entries.front()].tail = prev;
        vsl::ValidateLimits lim;
        lim.max_depth = 10;
        const auto r = vsl::validate(m, lim);
        check(!r.ok, "long Typed tail chain respects max_depth");
    }
}

}  // namespace

int main() {
    test_valid_models();
    test_wire_roundtrip_validates();
    test_out_of_range_id();
    test_depth_limit();
    test_node_budget();
    test_cycle_is_rejected();
    test_container_cycle_is_rejected();
    test_tail_cycle_is_rejected();
    test_mount_tables_are_checked();
    test_shared_body_is_allowed();
    test_out_tail_and_mount_cycle();
    std::printf("Validate tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
