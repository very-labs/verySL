#include "vsl/lsp/session.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/wire/vslb.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace {

int g_passed = 0;
int g_failed = 0;

void check(bool cond, const std::string& msg) {
    if (cond) ++g_passed;
    else {
        ++g_failed;
        std::cerr << "[FAIL] " << msg << "\n";
    }
}

bool has_diag(const std::vector<vsl::lsp::DiagnosticItem>& ds, std::string_view code) {
    for (const auto& d : ds) {
        if (d.code == code) return true;
    }
    return false;
}

// Custom C++ L3 IValidationRule plugin
class NoNegativeHpRule final : public vsl::sema::IValidationRule {
public:
    std::string id() const override { return "game.no_negative_hp"; }
    void validate(vsl::sema::ValidationContext& ctx) const override {
        for (const auto& [path, fields] : ctx.result.materialized_fields) {
            auto it = fields.find("Hp");
            if (it != fields.end() && !it->second.empty() && it->second[0] == '-') {
                ctx.result.diags.push_back({"E9001", path, "Hp cannot be negative"});
            }
        }
    }
};

void test_workspace_overlay_declarative_rules_and_lsp() {
    vsl::lsp::DocumentSession sess;
    std::vector<vsl::profile::ProfileDiag> pdiags;

    // Pure .vsl Profile with Record, Decorator merge/target, Overlay, and declarative R2/R3 rules!
    bool ok = sess.load_profile_text(R"VSL(
package /game/schema

HitPayload : Type {
    kind = .record
    fields = [
        { name = "Damage", type = float, required = true }
        { name = "Crit",   type = bool }
    ]
}

Enemy : Type {
    kind = .record
    fields = [
        { name = "Hp",   type = int32, required = true }
        { name = "Name", type = string }
    ]
}

EnemyOverlay : Overlay {
    base_field = "base"
    merge = .deep
}

FrameOnly : Type {
    kind = .decorator
    target = [.frame]
    merge = .conflict
}

StrictTag : Type {
    kind = .decorator
    target = [.entry, .member]
    merge = .conflict
}

ListenMsg : Type {
    kind = .node
    fields = [
        { name = "Payload", type = ref, dir = .in, required = true }
    ]
}

// Declarative R2 rule written purely in .vsl (zero C++ needed!)
DerivePayloadPorts : Rule {
    stage = .R2
    match = "ListenMsg"
    guard = "has_field(Payload)"
    emit = [
        { kind = .derive_fields_from, source = "Payload", dir = .out }
    ]
}

// Declarative R3 expansion written purely in .vsl!
ExpandListen : Rule {
    stage = .R3
    match = "ListenMsg"
    emit = [
        { kind = .emit_node, name = "Reg",  type = "LowReg" }
        { kind = .emit_node, name = "Disp", type = "LowDisp" }
        { kind = .emit_edge, from = "Reg",  to = "Disp", edge_kind = .out }
    ]
}
)VSL", pdiags);
    check(ok && pdiags.empty(), "pure .vsl profile with declarative R2/R3 rules loads cleanly");

    // Register C++ L3 IValidationRule plugin
    sess.validators().register_rule(std::make_shared<NoNegativeHpRule>());

    // Doc 1: shared theme & constant
    sess.open_document("shared.vsl", R"(
package /game/shared
DefaultTheme : Enemy { Hp = 100, Name = "Grunt" }
SharedPort : uint16 = 7777
!DefaultTheme = [{ Color = "red" }]
)");

    // Doc 2: cross-file `using /game/shared`, Overlay inheritance, R2 Preview dynamic ports
    sess.open_document("level.vsl", R"(
package /game/level
using /game/shared

BaseEnemy : Enemy {
    Hp = 100
    Name = "Orc"
}

#[!/game/shared/DefaultTheme]
BossEnemy : Enemy {
    base = BaseEnemy
    Hp = 500
}

Port : uint16 = ${SharedPort}

OnHit : ListenMsg {
    Payload = HitPayload
}
)");

    auto diags = sess.diagnostics("level.vsl");
    check(diags.empty(), "valid cross-file + overlay + declarative rule doc has zero diagnostics");

    // Cross-file go-to-definition
    auto def = sess.definition("level.vsl", "/game/level/BossEnemy@!/game/shared/DefaultTheme");
    check(def.has_value() && *def == "!/game/shared/DefaultTheme",
          "qualified metadata references resolve outside the object namespace");

    // Hover: Overlay materialized fields + cross-file eval
    auto boss_hover = sess.hover("level.vsl", "/game/level/BossEnemy");
    check(boss_hover.has_value(), "BossEnemy hover available");
    check(boss_hover->materialized_fields["Hp"] == "500", "BossEnemy overrides Hp=500");
    check(boss_hover->materialized_fields["Name"] == "Orc", "BossEnemy inherits Name=Orc via Overlay");

    auto port_hover = sess.hover("level.vsl", "/game/level/Port");
    check(port_hover.has_value() && port_hover->evaluated_value == "7777",
          "cross-file ${SharedPort} evaluates to 7777");

    // LSP Completions on OnHit include static `Payload` + declarative R2 Preview ports (`Damage`, `Crit`)!
    auto comps = sess.completions("level.vsl", "/game/level/OnHit");
    check(comps.size() == 3, "OnHit completions = 1 static field + 2 declarative R2 preview ports");

    // Run full R3 declarative expansion and verify derived nodes + edge + provenance!
    const auto* doc = sess.find_document("level.vsl");
    auto r3 = sess.rules().run(doc->model, sess.profile(), doc->sema_res, vsl::rules::Stage::R3_Expand);
    const auto* reg_n = r3.graph.find_node("/game/level/OnHit/$Reg");
    const auto* disp_n = r3.graph.find_node("/game/level/OnHit/$Disp");
    check(reg_n != nullptr && disp_n != nullptr, "declarative .vsl R3 rule emitted Reg & Disp nodes");
    check(r3.edge_provenance.size() == 1, "declarative .vsl R3 rule emitted edge with provenance");

    // Error checks: target mismatch E0310, conflict E0306, missing required E0311, unknown field E0312,
    // fixed seq length E0313, and custom C++ IValidationRule E9001!
    sess.open_document("bad.vsl", R"(
package /game/bad

#[FrameOnly, StrictTag, StrictTag]
BadEnemy : Enemy {
    Hp = -10
    UnknownField = 1
}

MissingReq : Enemy {
    Name = "NoHp"
}

BadSeq : [int32][3] = [1, 2]
)");
    auto bdiags = sess.diagnostics("bad.vsl");
    check(has_diag(bdiags, "E0310"), "FrameOnly on entry -> E0310");
    check(has_diag(bdiags, "E0306"), "duplicate StrictTag -> E0306");
    check(has_diag(bdiags, "E0312"), "unknown field on closed Enemy -> E0312");
    check(has_diag(bdiags, "E0311"), "missing required Hp -> E0311");
    check(has_diag(bdiags, "E0313"), "[int32][3] with 2 items -> E0313");

    // Overlay negative Hp triggers C++ IValidationRule plugin E9001
    sess.open_document("neg.vsl", R"(
package /game/neg
Base : Enemy { Hp = 10 }
Sub : Enemy { base = Base, Hp = -5 }
)");
    check(has_diag(sess.diagnostics("neg.vsl"), "E9001"), "custom C++ IValidationRule fires E9001");

    // MmapFile roundtrip test
    std::filesystem::path tmp = std::filesystem::temp_directory_path() / "verysl_mmap_test.vslb";
    {
        auto bin = vsl::wire::encode(doc->model, true);
        std::ofstream ofs(tmp, std::ios::binary);
        ofs.write(reinterpret_cast<const char*>(bin.data()), static_cast<std::streamsize>(bin.size()));
    }
    auto mm = vsl::wire::MmapFile::open(tmp.string());
    check(mm.valid(), "MmapFile opens temporary .vslb");
    auto view = vsl::wire::VslbView::open(mm.bytes());
    check(view.model_hash() == vsl::hash_model(doc->model), "MmapFile + VslbView hash matches");
    mm.close();
    std::filesystem::remove(tmp);
}

}  // namespace

int main() {
    test_workspace_overlay_declarative_rules_and_lsp();
    std::cout << "L3+L4+L5 (Workspace/Overlay/DeclarativeRules/LSP/Mmap): "
              << g_passed << " passed, " << g_failed << " failed\n";
    return g_failed == 0 ? 0 : 1;
}
