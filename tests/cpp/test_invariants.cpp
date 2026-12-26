#include "vsl/sema/invariant.hpp"
#include "vsl/text/parser.hpp"

#include <cstdlib>
#include <iostream>

static void check(bool ok, const char* msg) {
    if (!ok) {
        std::cerr << "FAIL: " << msg << "\n";
        std::exit(1);
    }
}

int main() {
    const std::string_view src =
        "package /demo/rules\n"
        "Bounds {\n"
        "  min = 10\n"
        "  max = 5\n"
        "  enabled = 1\n"
        "  items = [1, 2, 3]\n"
        "  link <- GhostTarget\n"
        "}\n";

    auto parsed = vsl::text::parse_text(src);
    check(!parsed.diags.has_errors(), "parse invalid rules");

    vsl::sema::InvariantSet rules;
    rules.field_orders.push_back({"Bounds", "min", "max", true});
    rules.required_when.push_back({"Bounds", "enabled", "1", "target"});
    rules.cardinalities.push_back({"Bounds.items", 1, 2});
    rules.no_dangling_refs = true;

    const auto violations = vsl::sema::check_invariants(parsed.model, rules);
    bool saw_order = false, saw_req = false, saw_card = false, saw_dangling = false;
    for (const auto& v : violations) {
        if (v.rule == "field_order") saw_order = true;
        if (v.rule == "required_when") saw_req = true;
        if (v.rule == "cardinality") saw_card = true;
        if (v.rule == "no_dangling_ref" && v.message.find("GhostTarget") != std::string::npos) {
            saw_dangling = true;
        }
    }
    check(saw_order, "field_order violation");
    check(saw_req, "required_when violation");
    check(saw_card, "cardinality violation");
    check(saw_dangling, "no_dangling_ref violation");

    const std::string_view valid_src =
        "package /demo/rules\n"
        "RealTarget {}\n"
        "Bounds {\n"
        "  min = 1\n"
        "  max = 5\n"
        "  enabled = 1\n"
        "  target = \"ok\"\n"
        "  items = [1, 2]\n"
        "  link <- RealTarget\n"
        "}\n";
    auto vp = vsl::text::parse_text(valid_src);
    check(!vp.diags.has_errors(), "parse valid rules");
    check(vsl::sema::check_invariants(vp.model, rules).empty(), "no violations");

    std::cout << "test_invariants: ok\n";
    return 0;
}
