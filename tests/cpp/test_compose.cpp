#include "vsl/compose/composer.hpp"
#include "vsl/model/hash.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"
#include "vsl/wire/vslb.hpp"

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

void test_sublayer_merge_and_reset() {
    vsl::compose::MemoryLayerResolver resolver;
    resolver.add_text_layer("base.vsl", R"(
package /scene/level1
Hero: Actor {
  hp: Int = 100
  speed: Float = 5.0
  weapon: Str = "Sword"
}
Enemy: Actor {
  hp: Int = 50
}
)");

    // Stronger layer overrides Hero.hp, adds Hero.shield, and deactivates Enemy
    resolver.add_text_layer("override.vsl", R"(
package /scene/level1
Hero: Actor {
  hp: Int = 250
  shield: Int = 40
}
#[Inactive]
Enemy: Actor
)");

    vsl::compose::ComposeOptions opts;
    opts.sublayers = {"base.vsl", "override.vsl"};
    auto res = vsl::compose::compose_layers(resolver, opts);
    check(res.ok && res.errors.empty(), "compose_layers succeeded");
    check(res.applied_layers.size() == 2, "2 layers applied");
    check(res.model.root_entries.size() == 1, "Enemy pruned by #[Inactive]");

    const std::string printed = vsl::text::print_model(res.model);
    check(printed.find("250") != std::string::npos, "Hero.hp overridden to 250");
    check(printed.find("Sword") != std::string::npos, "untouched Hero.weapon preserved");
    check(printed.find("shield") != std::string::npos, "Hero.shield added");
    check(printed.find("Enemy") == std::string::npos, "Enemy absent after prune");
    const auto first = vsl::text::parse_text("Actor { Old = 1 }\nOther = 2\n");
    const auto hidden = vsl::text::parse_text("#[Inactive] Actor { Hidden = 3 }\n");
    const auto restored = vsl::text::parse_text("Actor { New = 4 }\n");
    const auto expected = vsl::text::parse_text("Actor { New = 4 }\nOther = 2\n");
    auto result = vsl::compose::compose_models({first.model, hidden.model, restored.model});
    check(result.ok && result.model.structural_equals(expected.model),
          "stronger object replaces an inactive object without inheriting its children or marker");
}

void test_variant_selection_and_vslb_layer() {
    auto parsed = vsl::text::parse_text(R"(
package /ui/theme
#[Variant{ set = "theme", value = "light" }]
BgLight: Color { hex = "#ffffff" }
#[Variant{ set = "theme", value = "dark" }]
BgDark: Color { hex = "#111111" }
Shared: Label { text = "OK" }
)");
    check(!parsed.diags.has_errors(), "variant layer parses");

    vsl::compose::MemoryLayerResolver resolver;
    resolver.add_vslb_layer("theme.vslb", vsl::wire::encode(parsed.model, true));

    vsl::compose::ComposeOptions opts;
    opts.sublayers = {"theme.vslb"};
    opts.variants = {{"theme", "dark"}};
    auto res = vsl::compose::compose_layers(resolver, opts);
    check(res.ok, "VSLB layer compose succeeded");
    const std::string printed = vsl::text::print_model(res.model);
    check(printed.find("BgDark") != std::string::npos, "dark variant kept");
    check(printed.find("BgLight") == std::string::npos, "light variant pruned");
    check(printed.find("Shared") != std::string::npos, "non-variant entry kept");

    auto same_name = vsl::text::parse_text(R"(
package /ui/lod
Meshes = [
#[Variant{ set = "lod", value = "low" }]
Mesh: Asset { tris = 500 }
#[Variant{ set = "lod", value = "high" }]
Mesh: Asset { tris = 50000 }
]
)");
    check(!same_name.diags.has_errors(), "same-name variant layer parses");
    auto res_hi = vsl::compose::compose_models({same_name.model}, {{"lod", "high"}});
    const std::string hi_txt = vsl::text::print_model(res_hi.model);
    check(res_hi.ok && res_hi.model.root_entries.size() == 1 &&
          res_hi.model.container_entries(res_hi.model.body_container_of(res_hi.model.root_entries[0])).size() == 1 &&
          hi_txt.find("50000") != std::string::npos,
          "same-name #[Variant] selects high without collision");
}

void test_compute_sparse_over_roundtrip() {
    auto base = vsl::text::parse_text(R"(
package /cfg/game
Player: Config {
  hp = 100
  mana = 50
  name = "Alpha"
}
TempProp: Config {
  x = 1
}
)");
    auto edited = vsl::text::parse_text(R"(
package /cfg/game
Player: Config {
  hp = 180
  mana = 50
  name = "Alpha"
  stamina = 75
}
)");
    check(!base.diags.has_errors() && !edited.diags.has_errors(), "base & edited parse");

    const vsl::Model empty;
    check(vsl::compose::compute_sparse_over(base.model, base.model).structural_equals(empty),
          "self-comparison produces an empty overlay including the frame");
    auto copy = base.model;
    check(vsl::compose::compute_sparse_over(base.model, copy).structural_equals(empty),
          "equal independent models produce an empty overlay");
    std::swap(copy.root_entries.front(), copy.root_entries.back());
    const auto reordered = vsl::compose::compute_sparse_over(base.model, copy);
    const auto restored = vsl::compose::compose_models({base.model, reordered});
    check(restored.ok && restored.model.structural_equals(copy),
          "a subsequent mutation of the same two objects is detected");

    vsl::Model sparse = vsl::compose::compute_sparse_over(base.model, edited.model);
    const std::string sparse_txt = vsl::text::print_model(sparse);
    check(sparse_txt.find("mana") == std::string::npos, "sparse over omits unchanged mana");
    check(sparse_txt.find("180") != std::string::npos, "sparse over includes changed hp");
    check(sparse_txt.find("stamina") != std::string::npos, "sparse over includes added stamina");
    check(sparse_txt.find("Inactive") != std::string::npos, "sparse over emits #[Inactive] tombstone");

    auto recomposed = vsl::compose::compose_models({base.model, sparse});
    check(recomposed.ok, "compose(base, sparse) succeeded");
    check(vsl::hash_model(recomposed.model) == vsl::hash_model(edited.model),
          "compose(base, sparse_over) hash matches edited model exactly");
}

void test_sparse_formats() {
    const auto verify = [](const char* before, const char* after) {
        auto a = vsl::text::parse_text(before);
        auto b = vsl::text::parse_text(after);
        check(!a.diags.has_errors() && !b.diags.has_errors(), after);
        auto patch = vsl::compose::compute_sparse_over(a.model, b.model);
        const auto text = vsl::text::print_model(patch);
        auto parsed = vsl::text::parse_text(text);
        check(!parsed.diags.has_errors() && parsed.model.structural_equals(patch), "parse overlay " + text);
        for (const auto& layer : {patch, parsed.model, vsl::wire::decode(vsl::wire::encode(patch, true))}) {
            const auto r = vsl::compose::compose_models({a.model, layer});
            check(r.ok && r.model.structural_equals(b.model) && vsl::hash_model(r.model) == vsl::hash_model(b.model),
                  "overlay roundtrip " + text + " -> " + vsl::text::print_model(r.model));
        }
    };
    verify("A = [1, 2]", "A = [1, 3]");
    verify("A = [1, 2]", "A = []");
    verify("A = 1\nB = 2", "B = 2\nA = 1");
    verify("A: T { x = 1 }", "#[Tag]\nA: U { x = 1 }");
    verify("A = { x = 1, y = 2 }", "A = { y = 2, x = 1 }");
    verify("A: T = { x = 1, y = 2 }", "A: T = { x = 3, y = 2 }");
    verify("Items = [A = 1, A = 2]", "Items = [A = 3, A = 2]");
    verify("package /a\nusing /b\nA = 1", "package /c\nusing /d\nA = 1");
    verify("package /a\nA = 1", "");
    verify("#[Pkg]\npackage /a\nusing /b", "#[Pkg]\npackage /a\n#[Import]\nusing /b");
    verify("A = 1", "A = 1\n#[ResetLayer]\n__VslLayer");
    verify("A = 1", "A = 1\n#[!ResetLayer]\n__VslLayer\n!ResetLayer = [Tag]");
    verify("#[!0] A = 1\n!0 = [Tag]", "#[!0] A = 1\n!0 = [Other]");
    const auto left = vsl::text::parse_text("#[!0] A = 1\n!0 = [First]");
    const auto right = vsl::text::parse_text("#[!0] B = 2\n!0 = [Second]");
    const auto merged = vsl::compose::compose_models({left.model, right.model});
    const auto& m = merged.model;
    check(merged.ok && m.root_entries.size() == 2 && m.metadata_decls.size() == 2 &&
          m.find_entry_mount(m.root_entries[0], "First") && m.find_entry_mount(m.root_entries[1], "Second") &&
          vsl::text::parse_text(vsl::text::print_model(m)).model.structural_equals(m), "file-local metadata survives composition");
    const auto reset = vsl::text::parse_text("#[!0] A = 2\n!0 = [Reset, Keep]");
    const auto applied = vsl::compose::compose_models({left.model, reset.model});
    check(applied.ok && applied.model.root_entries.size() == 1 &&
          applied.model.find_entry_mount(applied.model.root_entries[0], "Keep") &&
          !applied.model.find_entry_mount(applied.model.root_entries[0], "Reset"), "consume referenced reset once");
    verify("A = 1", "A = 1\n#[ResetLayer{ x = 1 }]\n__VslLayer");
    verify("A = 1\nB = 2\nC = 3", "B = 2\nD = 4\nC = 3");
    verify("A = { x = 1, y = 2 }", "A = { y = 3, z = 4 }");
    verify("A: T { x = 1 }", "A: T = { x = 1 }");
    verify("A = 1\nB = 2", "A = 1\nB = 2");
    // Exercise every ordered subset of three keys, including empty and
    // non-prefix deletions. Each pair must survive all three representations.
    std::vector<std::string> bodies;
    auto enumerate = [&](auto& self, std::string prefix, std::string remaining) -> void {
        bodies.push_back("A = { " + prefix + " }");
        for (size_t i = 0; i < remaining.size(); ++i)
            self(self, prefix + (prefix.empty() ? "" : ", ") + remaining[i] + " = 1",
                 remaining.substr(0, i) + remaining.substr(i + 1));
    };
    enumerate(enumerate, "", "xyz");
    for (const auto& before : bodies)
        for (const auto& after : bodies) verify(before.c_str(), after.c_str());
}

}  // namespace

int main() {
    test_sparse_formats();
    auto single = vsl::text::parse_text("#[Pkg]\npackage /a\n#[Import]\nusing /b\n"
        "Run [PrintString { text = \"a\" }, PrintString { text = \"b\" }]\n");
    auto unchanged = vsl::compose::compose_models({single.model});
    check(!single.diags.has_errors() && unchanged.ok && single.model.structural_equals(unchanged.model),
          "single layer preserves decorated frames and repeated calls");
    auto strong = vsl::text::parse_text("using /c\nRun [PrintString { text = \"c\" }]\n");
    auto combined = vsl::compose::compose_models({single.model, strong.model});
    const auto txt = vsl::text::print_model(combined.model);
    check(!strong.diags.has_errors() && combined.ok && combined.model.usings.size() == 2 &&
          txt.find("\"a\"") == std::string::npos && txt.find("\"b\"") == std::string::npos &&
          txt.find("\"c\"") != std::string::npos,
          "stronger layer replaces repeated calls as a list and adds imports");
    test_sublayer_merge_and_reset();
    test_variant_selection_and_vslb_layer();
    test_compute_sparse_over_roundtrip();
    std::cout << "Compose tests: " << g_pass << " passed, " << g_fail << " failed\n";
    return g_fail == 0 ? 0 : 1;
}
