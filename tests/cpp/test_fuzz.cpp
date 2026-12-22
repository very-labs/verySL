#include "vsl/model/diff.hpp"
#include "vsl/model/hash.hpp"
#include "vsl/text/lexer.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"
#include "vsl/wire/vslb.hpp"

#include <iostream>
#include <random>
#include <sstream>
#include <string>
#include <vector>

namespace {

int g_passed = 0;
int g_failed = 0;

void check(bool cond, const std::string& msg) {
    if (cond) ++g_passed;
    else {
        ++g_failed;
        if (g_failed <= 10) std::cerr << "[FAIL] " << msg << "\n";
    }
}

std::string gen_random_doc(std::mt19937_64& rng, int idx) {
    std::ostringstream oss;
    oss << "package /fuzz/p" << (idx % 17) << "\n";
    if (rng() % 3 == 0) oss << "using /std/meta\n";
    oss << "\n";

    int n = 1 + static_cast<int>(rng() % 6);
    for (int i = 0; i < n; ++i) {
        if (rng() % 3 == 0) {
            oss << "#[Doc{ text = \"d" << (rng() % 100) << "\" }]\n";
        }
        int kind = static_cast<int>(rng() % 6);
        std::string name = "N" + std::to_string(i);
        if (kind == 0) {
            oss << name << " : int32 = " << static_cast<int>(rng() % 1000) - 500 << "\n";
        } else if (kind == 1) {
            oss << name << " : string = \"val_" << (rng() % 100) << "\"\n";
        } else if (kind == 2) {
            oss << name << " : Node {\n";
            int m = 1 + static_cast<int>(rng() % 3);
            for (int j = 0; j < m; ++j) {
                oss << "    f" << j << " = " << (rng() % 50) << "\n";
            }
            oss << "}\n";
        } else if (kind == 3) {
            oss << name << " <- Add { A <- " << (rng() % 10) << ", B = " << (rng() % 10) << " }\n";
        } else if (kind == 4) {
            oss << name << " : uint16 = ${/cfg/v" << (rng() % 10) << "}\n";
        } else {
            oss << name << " = [" << (rng() % 10) << ", " << (rng() % 10) << "]\n";
        }
    }
    return oss.str();
}

void test_10k_fixedpoint_vslb_and_diff() {
    std::mt19937_64 rng(0x20261209ull);
    constexpr int kCount = 10000;
    int ok_count = 0;

    for (int i = 0; i < kCount; ++i) {
        std::string src = gen_random_doc(rng, i);
        auto r1 = vsl::text::parse_text(src);
        if (r1.diags.has_errors()) {
            check(false, "fuzz parse failed on #" + std::to_string(i));
            continue;
        }
        // 1. Canonical fixed point
        std::string p1 = vsl::text::print_model(r1.model);
        auto r2 = vsl::text::parse_text(p1);
        if (r2.diags.has_errors() || !r1.model.structural_equals(r2.model) ||
            p1 != vsl::text::print_model(r2.model)) {
            check(false, "fuzz fixed point failed on #" + std::to_string(i));
            continue;
        }

        // 2. VSLB roundtrip + deterministic bytes (every 5th doc for speed)
        if (i % 5 == 0) {
            auto bin1 = vsl::wire::encode(r1.model, true);
            auto dec = vsl::wire::decode(bin1);
            if (!r1.model.structural_equals(dec) || vsl::wire::encode(dec, true) != bin1) {
                check(false, "fuzz VSLB roundtrip failed on #" + std::to_string(i));
                continue;
            }
        }

        // 3. Diff + DELT binary Patch roundtrip (every 10th pair)
        if (i % 10 == 0) {
            std::string src2 = gen_random_doc(rng, i + 1);
            auto rb = vsl::text::parse_text(src2);
            auto patch = vsl::diff_models(r1.model, rb.model);
            auto dlt = vsl::wire::encode_patch(patch);
            auto patched = vsl::apply_patch(r1.model, vsl::wire::decode_patch(dlt));
            if (!patched.structural_equals(rb.model)) {
                check(false, "fuzz diff/DELT apply failed on #" + std::to_string(i));
                continue;
            }
        }
        ++ok_count;
    }
    check(ok_count == kCount, "all 10,000 random models passed fixedpoint + VSLB + DELT");
}

void test_comment_trivia_and_incremental_lexer() {
    std::string src =
        "// Header comment\n"
        "package /demo/trivia\n"
        "// Middle note\n"
        "A : int32 = 1\n"
        "B : int32 = 2 // inline comment\n";
    auto lex = vsl::text::tokenize(src);
    check(lex.comments.size() == 3, "lexer captures all 3 comments in Trivia table");
    check(lex.comments[0].standalone, "header comment is standalone");
    check(!lex.comments[2].standalone, "inline comment is not standalone");

    std::string formatted = vsl::text::format_preserving_comments(src);
    check(formatted.find("// Header comment") != std::string::npos,
          "format_preserving_comments retains header comment");
    auto m_orig = vsl::text::parse_text(src).model;
    auto m_fmt = vsl::text::parse_text(formatted).model;
    check(vsl::hash_model(m_orig) == vsl::hash_model(m_fmt),
          "comment-preserving format preserves exact L0 Merkle hash");

    // Incremental rescan from line 5 must match full tokenize
    std::string edited =
        "// Header comment\n"
        "package /demo/trivia\n"
        "// Middle note\n"
        "A : int32 = 1\n"
        "B : int32 = 999 // updated\n";
    auto inc = vsl::text::rescan_from_line(lex, edited, 5);
    auto full = vsl::text::tokenize(edited);
    check(inc.tokens.size() == full.tokens.size(), "incremental rescan token count matches full");
    bool same_toks = (inc.tokens.size() == full.tokens.size());
    for (size_t i = 0; same_toks && i < inc.tokens.size(); ++i) {
        if (inc.tokens[i].kind != full.tokens[i].kind || inc.tokens[i].text != full.tokens[i].text) {
            same_toks = false;
        }
    }
    check(same_toks, "incremental rescan token stream identical to full lex");
}

}  // namespace

int main() {
    test_10k_fixedpoint_vslb_and_diff();
    test_comment_trivia_and_incremental_lexer();
    std::cout << "Fuzz (10k) + Trivia + IncrementalLexer: " << g_passed << " passed, " << g_failed << " failed\n";
    return g_failed == 0 ? 0 : 1;
}
