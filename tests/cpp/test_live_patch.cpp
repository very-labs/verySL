#include "vsl/live/live_patch.hpp"
#include "vsl/model/hash.hpp"
#include "vsl/text/parser.hpp"

#include <iostream>
#include <string>

namespace {

int g_pass = 0;
int g_fail = 0;

void check(bool cond, const std::string& what) {
    if (cond) {
        ++g_pass;
    } else {
        ++g_fail;
        std::cerr << "[FAIL] " << what << "\n";
    }
}

void test_live_dlt3_and_dlt6_and_rollback() {
    auto v0 = vsl::text::parse_text("package /live\nHero: Actor {\n  hp = 100\n  speed = 4.5\n}\n");
    auto v1 = vsl::text::parse_text("package /live\nHero: Actor {\n  hp = 150\n  speed = 4.5\n}\n");
    auto v2 = vsl::text::parse_text(
        "package /live\nHero: Actor {\n  hp = 150\n  speed = 4.5\n  armor = 25\n}\n");
    check(!v0.diags.has_errors() && !v1.diags.has_errors() && !v2.diags.has_errors(), "inputs parse");

    vsl::live::LivePatchSession sender(v0.model);
    vsl::live::LivePatchSession receiver(v0.model);

    // Value-only edit -> minimal DLT3 frame
    auto f1 = sender.diff_and_commit(v1.model);
    check(f1.is_value_only && f1.seq == 1 && !f1.wire_bytes.empty(), "value-only edit emits DLT3");
    check(!f1.dirty_paths.empty(), "dirty paths populated");

    std::string err;
    check(receiver.apply_frame(f1, err), "receiver applies DLT3 frame: " + err);
    check(receiver.current_hash() == vsl::hash_model(v1.model), "receiver matches v1 hash");

    // Structural edit -> DLT6 frame
    auto f2 = sender.diff_and_commit(v2.model);
    check(!f2.is_value_only && f2.seq == 2 && !f2.wire_bytes.empty(),
          "structural edit emits DLT6");
    check(receiver.apply_frame(f2, err), "receiver applies DLT6 frame: " + err);
    check(receiver.current_hash() == vsl::hash_model(v2.model), "receiver matches v2 hash");

    // Stale frame rejected atomically
    check(!receiver.apply_frame(f1, err), "stale base_hash rejected");
    check(receiver.current_hash() == vsl::hash_model(v2.model), "state unchanged after rejection");

    // Rollback v2 -> v1 -> v0
    check(receiver.rollback(err) && receiver.current_hash() == vsl::hash_model(v1.model),
          "rollback v2 -> v1");
    check(receiver.rollback(err) && receiver.current_hash() == vsl::hash_model(v0.model),
          "rollback v1 -> v0");
    check(!receiver.rollback(err), "empty rollback stack returns false");
}

}  // namespace

int main() {
    test_live_dlt3_and_dlt6_and_rollback();
    std::cout << "LivePatch tests: " << g_pass << " passed, " << g_fail << " failed\n";
    return g_fail == 0 ? 0 : 1;
}
