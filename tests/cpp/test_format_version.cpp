#include "vsl/model/format_version.hpp"

#include <iostream>
#include <string>

static int g_pass = 0;
static int g_fail = 0;

static void check(bool cond, const std::string& msg) {
    if (cond) ++g_pass;
    else {
        ++g_fail;
        std::cerr << "[FAIL] " << msg << "\n";
    }
}

using namespace vsl;

static void test_builtin_domains() {
    auto& reg = FormatVersionRegistry::get();
    check(reg.find(kFormatDomainCore) != nullptr, "core domain registered");
    check(reg.find(kFormatDomainText) != nullptr, "text domain registered");
    check(reg.find(kFormatDomainWire) != nullptr, "wire domain registered");
    check(reg.find("nope") == nullptr, "unknown domain not found");
    check(reg.domains().size() >= 3, "at least 3 built-in domains");

    // GUIDs are permanent and distinct.
    const auto* core = reg.find(kFormatDomainCore);
    const auto* wire = reg.find(kFormatDomainWire);
    check(core && wire && core->guid != wire->guid, "built-in GUIDs are distinct");
    check(reg.find_by_guid(core->guid) == core, "lookup by GUID resolves the same domain");
}

static void test_monotonic_bump() {
    auto& reg = FormatVersionRegistry::get();
    std::string err;
    const u32 before = reg.find(kFormatDomainWire)->version;

    check(reg.bump(kFormatDomainWire, before + 1, &err), "bump to a higher version succeeds");
    check(reg.find(kFormatDomainWire)->version == before + 1, "version updated");

    check(!reg.bump(kFormatDomainWire, before + 1, &err), "same version rejected");
    check(!reg.bump(kFormatDomainWire, 0, &err), "regression rejected");
    check(!err.empty(), "rejection reports an error");
    check(!reg.bump("nope", 99, &err), "unknown domain rejected");
    check(reg.find(kFormatDomainWire)->version == before + 1, "rejected bumps do not mutate");
}

static void test_domain_scoped_invalidation() {
    auto& reg = FormatVersionRegistry::get();

    const u64 core_before = reg.domain_signature(kFormatDomainCore);
    const u64 text_before = reg.domain_signature(kFormatDomainText);
    const u64 wire_before = reg.domain_signature(kFormatDomainWire);
    const u64 all_before = reg.signature();

    std::string err;
    const u32 wire_v = reg.find(kFormatDomainWire)->version;
    check(reg.bump(kFormatDomainWire, wire_v + 1, &err), "bump wire domain");

    // The whole point: only the bumped domain's signature may change.
    check(reg.domain_signature(kFormatDomainWire) != wire_before,
          "bumped domain signature changed");
    check(reg.domain_signature(kFormatDomainCore) == core_before,
          "core signature unchanged by a wire bump");
    check(reg.domain_signature(kFormatDomainText) == text_before,
          "text signature unchanged by a wire bump");
    check(reg.signature() != all_before, "global signature changed");

    // Signature is stable across repeated reads.
    check(reg.domain_signature(kFormatDomainCore) == reg.domain_signature(kFormatDomainCore),
          "domain signature is stable");
}

static void test_compatibility_and_guid_roundtrip() {
    FormatDomainGuid g{};
    check(FormatVersionRegistry::parse_guid("0123456789abcdef0123456789abcdef", g),
          "parse 32-hex GUID");
    check(FormatVersionRegistry::format_guid(g) == "0123456789abcdef0123456789abcdef",
          "format_guid round-trips");
    check(!FormatVersionRegistry::parse_guid("short", g), "reject short GUID");
    check(!FormatVersionRegistry::parse_guid("0123456789abcdef0123456789abcdeg", g),
          "reject non-hex GUID");

    FormatDomain writer{"core", g, 5};
    FormatDomain reader_same{"core", g, 5};
    FormatDomain reader_newer{"core", g, 7};
    FormatDomain reader_older{"core", g, 3};
    FormatDomain other_domain{"text", FormatDomainGuid{}, 9};

    check(FormatVersionRegistry::compatible(writer, reader_same), "equal versions compatible");
    check(FormatVersionRegistry::compatible(writer, reader_newer), "newer reader compatible");
    check(!FormatVersionRegistry::compatible(writer, reader_older), "older reader incompatible");
    check(!FormatVersionRegistry::compatible(writer, other_domain),
          "different GUID is incompatible even with a higher version");
}

static void test_registration_conflicts() {
    auto& reg = FormatVersionRegistry::get();
    std::string err;
    FormatDomainGuid g{};
    check(FormatVersionRegistry::parse_guid("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", g),
          "parse test GUID");

    check(reg.register_domain("test_domain", g, 1, &err), "register new domain");
    check(!reg.register_domain("test_domain", FormatDomainGuid{}, 1, &err),
          "duplicate name rejected");
    check(!reg.register_domain("another", g, 1, &err), "duplicate GUID rejected");
    check(!reg.register_domain("", g, 1, &err), "empty name rejected");
    check(!err.empty(), "conflicts report an error");
}

int main() {
    test_builtin_domains();
    test_monotonic_bump();
    test_domain_scoped_invalidation();
    test_compatibility_and_guid_roundtrip();
    test_registration_conflicts();

    std::cout << "FormatVersion registry tests: " << g_pass << " passed, " << g_fail << " failed\n";
    return g_fail == 0 ? 0 : 1;
}
