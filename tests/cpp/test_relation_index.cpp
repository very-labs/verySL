#include "vsl/model/relation_index.hpp"
#include "vsl/text/parser.hpp"

#include <algorithm>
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
        "package /demo/graph\n"
        "#[Core]\n"
        "A { Next -> B }\n"
        "#[Core]\n"
        "B { Next -> C }\n"
        "C { Next -> A }\n"
        "Standalone { Ref <- Missing }\n";

    auto parsed = vsl::text::parse_text(src);
    check(!parsed.diags.has_errors(), "parse graph");

    const auto idx = vsl::RelationIndex::build(parsed.model);
    check(idx.has_path("A"), "has A");
    check(idx.has_path("B"), "has B");
    check(idx.has_path("C"), "has C");
    check(!idx.has_path("Missing"), "no Missing");

    const auto tagged = idx.find_by_meta("Core");
    check(tagged.size() == 2, "Core count");
    check(std::find(tagged.begin(), tagged.end(), "A") != tagged.end(), "Core has A");
    check(std::find(tagged.begin(), tagged.end(), "B") != tagged.end(), "Core has B");

    const auto out_a = idx.outgoing("A.Next");
    check(!out_a.empty() && out_a[0].to == "B", "A.Next -> B");

    const auto in_b = idx.incoming("B");
    check(!in_b.empty() && in_b[0].from == "A.Next", "incoming B from A.Next");

    const auto cycle_src =
        "package /demo/cyc\n"
        "A : B {}\n"
        "B : A {}\n";
    auto cp = vsl::text::parse_text(cycle_src);
    check(!cp.diags.has_errors(), "parse cycle");
    const auto cidx = vsl::RelationIndex::build(cp.model);
    const auto c = cidx.find_cycles();
    check(c.size() == 1 && c[0].size() == 2, "detect 2-cycle");
    check(cidx.dependency_closure("A").size() == 1, "dep closure");
    check(cidx.reverse_closure("B").size() == 1, "rev closure");

    std::cout << "test_relation_index: ok\n";
    return 0;
}
