#include "vsl/model/hash.hpp"
#include "vsl/refactor/codemod.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"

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

void test_nested_references() {
    using namespace vsl::refactor;
    const auto parsed = vsl::text::parse_text(R"(
#[Meta { source = /game/P/hp }]
package /game
P: Config = {
  hp = 1
  #[hp { hp = hp, nested = [hp] }]
  Call(hp = hp) = 0
  Object = { link <- hp }
  typed: hp = hp
  dynamic = ${hp}
}
)");
    check(!parsed.diags.has_errors(), "typed object, params and decorator payloads parse");
    if (parsed.diags.has_errors()) return;
    const auto& m = parsed.model;
    auto malformed = m;
    const auto root = malformed.root_entries.front();
    malformed.values[malformed.value_of_entry(root)].payload = malformed.containers.size();
    check(!malformed.body_container_of(root), "reject out-of-range value container");
    auto& tail = malformed.tails[malformed.entries[root].tail];
    tail.kind = vsl::TailKind::Body;
    tail.a = static_cast<vsl::u32>(malformed.containers.size());
    check(!malformed.body_container_of(root), "reject out-of-range body");
    tail.kind = vsl::TailKind::Out;
    tail.c = tail.a;
    check(!malformed.body_container_of(root), "reject out-of-range out block");
    const auto scopes = m.scope_entries();
    check(scopes.size() == 7 && m.scope_name(scopes[4]) == "link",
          "bind and typed bodies are scopes, argument and decorator labels are not");
    RefactorWorkspace ws;
    ws.add_document("a", m);
    const auto report = run_codemod(ws, {{"field", CodemodOpKind::RenameField, "Config", "hp", "health"}});
    const auto& edited = *ws.find_document("a");
    const auto printed = vsl::text::print_model(edited);
    const auto edited_scopes = edited.scope_entries();
    check(report.ok && report.total_replacements == 1 &&
          printed.find("/game/P/health") != std::string::npos &&
          printed.find("Call(hp = health)") != std::string::npos &&
          printed.find("hp = health") != std::string::npos &&
          printed.find("[health]") != std::string::npos &&
          printed.find("link <- health") != std::string::npos &&
          edited_scopes.size() == scopes.size() && edited.scope_name(edited_scopes[2]) == "Call" &&
          edited.find_entry_mount(edited_scopes[2].entry_id, "hp") != 0 &&
          printed.find("typed : hp = health") != std::string::npos &&
          printed.find("${health}") != std::string::npos,
          "rewrite nested references and preserve labels: " + printed +
          (report.errors.empty() ? "" : report.errors.front()));
    check(!edited.frame_equals(m), "frame equality compares package payloads");
    std::string error;
    check(undo_codemod(ws, report, error) && ws.find_document("a")->structural_equals(m),
          "undo restores frame and nested payloads");
}

void test_batch_codemod_and_undo() {
    auto d1 = vsl::text::parse_text(R"(
package /game/a
#[OldTag]
Hero: LegacyActor {
  old_hp: Int = 100
  name: Str = "A"
}
)");
    auto d2 = vsl::text::parse_text(R"(
package /game/b
Other: Prop {
  old_hp: Int = 5
}
Boss: LegacyActor {
  old_hp: Int = 500
}
)");
    check(!d1.diags.has_errors() && !d2.diags.has_errors(), "workspace docs parse");

    const vsl::u64 h1_orig = vsl::hash_model(d1.model);
    const vsl::u64 h2_orig = vsl::hash_model(d2.model);

    vsl::refactor::RefactorWorkspace ws;
    ws.add_document("a.vsl", d1.model);
    ws.add_document("b.vsl", d2.model);

    std::vector<vsl::refactor::CodemodRule> rules = {
        {"r1", vsl::refactor::CodemodOpKind::RenameField, "LegacyActor", "old_hp", "health"},
        {"r2", vsl::refactor::CodemodOpKind::RenameType, "", "LegacyActor", "ActorV2"},
        {"r3", vsl::refactor::CodemodOpKind::RenameMount, "", "OldTag", "NewTag"},
    };

    // Dry-run must not mutate workspace
    auto dry = vsl::refactor::run_codemod(ws, rules, /*dry_run=*/true);
    check(dry.ok && dry.docs_modified == 2 && dry.total_replacements == 5,
          "dry-run reports 5 replacements across 2 docs (got docs=" +
              std::to_string(dry.docs_modified) + " repl=" +
              std::to_string(dry.total_replacements) + ")");
    check(vsl::hash_model(*ws.find_document("a.vsl")) == h1_orig, "dry-run leaves a.vsl untouched");

    // Live run mutates workspace
    auto rep = vsl::refactor::run_codemod(ws, rules, /*dry_run=*/false);
    check(rep.ok && rep.docs_modified == 2 && rep.total_replacements == 5, "live codemod applied");

    const std::string a_txt = vsl::text::print_model(*ws.find_document("a.vsl"));
    const std::string b_txt = vsl::text::print_model(*ws.find_document("b.vsl"));
    check(a_txt.find("ActorV2") != std::string::npos && a_txt.find("health") != std::string::npos &&
              a_txt.find("NewTag") != std::string::npos,
          "a.vsl migrated type, field, and decorator");
    check(b_txt.find("Other") != std::string::npos && b_txt.find("old_hp") != std::string::npos &&
              b_txt.find("health") != std::string::npos,
          "b.vsl scoped field rename to LegacyActor without touching Prop.old_hp");

    // Atomic undo restores exact original hashes
    std::string err;
    check(vsl::refactor::undo_codemod(ws, rep, err), "undo_codemod succeeded: " + err);
    check(vsl::hash_model(*ws.find_document("a.vsl")) == h1_orig &&
              vsl::hash_model(*ws.find_document("b.vsl")) == h2_orig,
          "undo_codemod restores both documents to exact original Merkle hashes");
}

}  // namespace

int main() {
    using namespace vsl::refactor;
    RefactorWorkspace ws;
    const std::vector<CodemodRule> rules = {{"hp", CodemodOpKind::RenameField, "Config", "hp", "health"}};
    ws.add_document("a", vsl::text::parse_text("package /a\nPlayer: Config { hp = 1, x <- hp }\nOther: Prop { hp = 2, y <- hp }").model);
    ws.add_document("b", vsl::text::parse_text("package /b\nz <- /a/Player/hp").model);
    ws.add_document("c", vsl::text::parse_text("Bad: Config { hp = 1, health = 2 }").model);
    auto original = vsl::hash_model(*ws.find_document("a"));
    for (bool dry : {true, false}) {
        auto conflict = run_codemod(ws, rules, dry);
        check(!conflict.ok && !conflict.errors.empty() && conflict.results.empty() &&
              original == vsl::hash_model(*ws.find_document("a")), "conflict aborts entire batch");
    }
    ws.remove_document("c");
    auto result = run_codemod(ws, rules);
    auto a = vsl::text::print_model(*ws.find_document("a"));
    auto b = vsl::text::print_model(*ws.find_document("b"));
    check(result.ok && result.docs_modified == 2 && a.find("x <- health") != std::string::npos &&
          a.find("y <- hp") != std::string::npos && b.find("/a/Player/health") != std::string::npos,
          "rewrite local and cross-document references without touching another owner: " + a + b);
    std::string error;
    const bool undone = undo_codemod(ws, result, error);
    if (!undone) std::cerr << error << '\n';
    check(undone && original == vsl::hash_model(*ws.find_document("a")) &&
          vsl::text::print_model(*ws.find_document("b")).find("/a/Player/hp") != std::string::npos,
          "undo includes reference-only documents");
    ws.add_document("c", vsl::text::parse_text("z <- Missing.hp").model);
    check(!run_codemod(ws, rules).ok && original == vsl::hash_model(*ws.find_document("a")),
          "unresolved potential field references block edits");
    ws.add_document("c", vsl::text::parse_text("health = 2\nP: Config { hp = 1, z <- health }").model);
    check(!run_codemod(ws, rules).ok, "reject capture of an outer reference");
    test_nested_references();
    test_batch_codemod_and_undo();
    std::cout << "Codemod tests: " << g_pass << " passed, " << g_fail << " failed\n";
    return g_fail == 0 ? 0 : 1;
}
