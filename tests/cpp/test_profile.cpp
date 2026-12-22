#include "vsl/profile/profile.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/wire/vslb.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

int g_passed = 0;
int g_failed = 0;

void check(bool cond, const std::string& msg) {
    if (cond) {
        ++g_passed;
    } else {
        ++g_failed;
        std::cerr << "[FAIL] " << msg << "\n";
    }
}

bool has_diag(const std::vector<vsl::profile::ProfileDiag>& diags, std::string_view code) {
    for (const auto& d : diags) {
        if (d.code == code) return true;
    }
    return false;
}

std::string read_file(const fs::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

void test_bootstrap_and_self_hosting() {
    auto idx = vsl::profile::ProfileIndex::with_bootstrap();
    check(idx.is_scalar("bool"), "bootstrap bool scalar");
    check(idx.is_scalar("byte"), "bootstrap byte scalar");
    check(idx.is_scalar("uint8"), "bootstrap uint8 alias scalar");
    check(idx.is_integer_scalar("int16"), "bootstrap int16 integer");
    check(idx.is_integer_scalar("uint64"), "bootstrap uint64 integer");
    check(!idx.is_integer_scalar("double"), "double is not integer");
    check(idx.find_type("Type") != nullptr, "bootstrap Type exists");
    check(idx.find_type("Rule") != nullptr, "bootstrap Rule exists");
    check(idx.find_domain("flow") != nullptr, "bootstrap flow domain exists");

    // Self-hosting: parse examples/std/meta.vsl -> load into fresh ProfileIndex
    fs::path meta_path = fs::path(VSL_EXAMPLES_DIR) / "std" / "meta.vsl";
    auto parsed = vsl::text::parse_text(read_file(meta_path));
    check(!parsed.diags.has_errors(), "meta.vsl parses cleanly");

    std::vector<vsl::profile::ProfileDiag> diags;
    vsl::profile::LoadOptions opts;
    opts.allow_bootstrap_redefine = true;
    check(idx.load_model(parsed.model, diags, opts), "meta.vsl loads cleanly");
    check(idx.validate(diags), "meta.vsl validates cleanly (no cycles)");
    check(diags.empty(), "meta.vsl zero diagnostics");

    // Also test loading from VSLB binary (zero-text path)
    auto bin = vsl::wire::encode(parsed.model, true);
    auto decoded = vsl::wire::decode(bin);
    vsl::profile::ProfileIndex from_bin;
    std::vector<vsl::profile::ProfileDiag> bin_diags;
    check(from_bin.load_model(decoded, bin_diags), "load meta.vslb directly into empty ProfileIndex");
    check(from_bin.validate(bin_diags), "meta.vslb validates cleanly");
    check(from_bin.is_scalar("int32"), "meta.vslb defines int32");
    check(from_bin.find_type("Overlay") != nullptr, "meta.vslb defines Overlay");
    check(from_bin.find_domain("call") != nullptr, "meta.vslb defines call domain");
}

void test_graph_domain_and_inheritance() {
    auto idx = vsl::profile::ProfileIndex::with_bootstrap();
    auto parsed = vsl::text::parse_text(R"(
package /test/bp

Pure : Trait {
    applies_to = [.node]
}

Latent : Trait {
    conflicts = [Pure]
    applies_to = [.node]
}

Layout : Type {
    kind = .decorator
    target = [.entry]
    merge = .conflict
    fields = [
        { name = "x", type = int32 }
        { name = "y", type = int32 }
    ]
}

BaseNode : Type {
    kind = .node
    open = true
    fields = [
        { name = "guid", type = string }
    ]
}

Add : Type {
    kind = .node
    base = [BaseNode]
    traits = [Pure]
    fields = [
        { name = "A",   type = int32, dir = .in,  required = true }
        { name = "B",   type = int32, dir = .in,  required = true }
        { name = "Out", type = int32, dir = .out }
    ]
}

CdoOverlay : Overlay {
    base_field = "base"
    merge = .deep
    preserve_delta = true
}

DeriveMessagePins : Rule {
    stage = .R2
    match = "ListenMessage"
}
)");
    check(!parsed.diags.has_errors(), "Graph profile parses cleanly");
    std::vector<vsl::profile::ProfileDiag> diags;
    check(idx.load_model(parsed.model, diags), "Graph profile loads cleanly");
    check(idx.validate(diags), "Graph profile validates cleanly");

    const auto* add = idx.find_type("Add");
    check(add != nullptr && add->kind == vsl::profile::TypeKind::Node, "Add is a Node Type");
    auto fields = idx.resolve_fields("Add");
    check(fields.size() == 4, "Add resolves inherited guid + A/B/Out = 4 fields");
    check(fields[0].name == "guid", "inherited base field comes first");
    check(fields[1].dir == vsl::profile::FieldDir::In && fields[1].required, "A pin dir=in required");
    check(fields[3].dir == vsl::profile::FieldDir::Out, "Out pin dir=out");
    check(idx.find_trait("Pure") != nullptr, "Pure trait loaded");
    check(idx.find_overlay("CdoOverlay") != nullptr, "CdoOverlay loaded");
    check(idx.find_rule("DeriveMessagePins") != nullptr &&
          idx.find_rule("DeriveMessagePins")->stage == vsl::profile::RuleStage::R2, "R2 rule loaded");

    // Open extension via #[Extend]
    auto ext_ok = vsl::text::parse_text(R"(
package /test/editor
#[Extend]
BaseNode : Type {
    fields = [
        { name = "comment", type = string }
    ]
}
)");
    check(!ext_ok.diags.has_errors(), "#[Extend] parses cleanly");
    check(idx.load_model(ext_ok.model, diags), "#[Extend] on open BaseNode succeeds");
    check(idx.resolve_fields("Add").size() == 5, "Add automatically sees extended BaseNode.comment");

    // Field conflict on #[Extend] -> E0306
    auto ext_conflict = vsl::text::parse_text(R"(
package /test/bad1
#[Extend]
BaseNode : Type {
    fields = [ { name = "guid", type = int32 } ]
}
)");
    std::vector<vsl::profile::ProfileDiag> d_conflict;
    check(!idx.load_model(ext_conflict.model, d_conflict), "#[Extend] duplicate field fails");
    check(has_diag(d_conflict, "E0306"), "#[Extend] field conflict -> E0306");

    // #[Extend] on closed Type -> E0309
    auto ext_closed = vsl::text::parse_text(R"(
package /test/bad2
#[Extend]
Layout : Type {
    fields = [ { name = "z", type = int32 } ]
}
)");
    std::vector<vsl::profile::ProfileDiag> d_closed;
    check(!idx.load_model(ext_closed.model, d_closed), "#[Extend] on closed Layout fails");
    check(has_diag(d_closed, "E0309"), "#[Extend] closed Type -> E0309");
}

void test_cycles_and_duplicates() {
    auto idx = vsl::profile::ProfileIndex::with_bootstrap();
    auto parsed = vsl::text::parse_text(R"(
package /test/err
A : Type { base = [B] }
B : Type { base = [A] }
)");
    check(!parsed.diags.has_errors(), "cycle test parses cleanly");
    std::vector<vsl::profile::ProfileDiag> diags;
    check(idx.load_model(parsed.model, diags), "load cycle before validation");
    const auto duplicate = vsl::text::parse_text("package /test/err\nB : Type { kind = .record }\n");
    check(!duplicate.diags.has_errors() && !idx.load_model(duplicate.model, diags), "duplicate Type detected");
    check(has_diag(diags, "E0308"), "duplicate Type -> E0308");
    check(!idx.validate(diags), "inheritance cycle detected");
    check(has_diag(diags, "E0307"), "inheritance cycle -> E0307");
}

}  // namespace

int main() {
    test_bootstrap_and_self_hosting();
    test_graph_domain_and_inheritance();
    test_cycles_and_duplicates();
    std::cout << "M4 Profile C++ conformance: " << g_passed << " passed, " << g_failed << " failed\n";
    return g_failed == 0 ? 0 : 1;
}
