#include "vsl/model/xxh3.hpp"
#include "vsl/text/lexer.hpp"
#include "vsl/text/parser.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

void expect(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        ++g_failures;
    }
}

std::uint64_t xxh3_64_scalar_ref(const std::uint8_t* input, std::size_t len, std::uint64_t seed) {
    using namespace vsl::xxh3_detail;
    if (len <= 16) return len_0to16(input, len, kSecret, seed);
    if (len <= 128) return len_17to128(input, len, kSecret, seed);
    if (len <= 240) return len_129to240(input, len, kSecret, seed);

    std::uint8_t custom[192];
    const std::uint8_t* secret = kSecret;
    if (seed != 0) {
        init_custom_secret(custom, seed);
        secret = custom;
    }

    std::uint64_t acc[8] = {
        kPrime32_3, kPrime64_1, kPrime64_2, kPrime64_3,
        kPrime64_4, kPrime32_2, kPrime64_5, kPrime32_1,
    };
    constexpr std::size_t kSecretSize = 192;
    constexpr std::size_t kStripeLen = 64;
    constexpr std::size_t kSecretConsumeRate = 8;
    constexpr std::size_t kStripesPerBlock = (kSecretSize - kStripeLen) / kSecretConsumeRate;
    constexpr std::size_t kBlockLen = kStripeLen * kStripesPerBlock;

    const std::size_t nb_blocks = (len - 1) / kBlockLen;
    for (std::size_t n = 0; n < nb_blocks; ++n) {
        for (std::size_t s = 0; s < kStripesPerBlock; ++s) {
            accumulate_512(acc, input + n * kBlockLen + s * kStripeLen,
                           secret + s * kSecretConsumeRate);
        }
        scramble_acc(acc, secret + kSecretSize - kStripeLen);
    }

    const std::size_t nb_stripes = ((len - 1) - (kBlockLen * nb_blocks)) / kStripeLen;
    for (std::size_t s = 0; s < nb_stripes; ++s) {
        accumulate_512(acc, input + nb_blocks * kBlockLen + s * kStripeLen,
                       secret + s * kSecretConsumeRate);
    }
    accumulate_512(acc, input + len - kStripeLen, secret + kSecretSize - kStripeLen - 7);
    return merge_accs(acc, secret + 11, static_cast<std::uint64_t>(len) * kPrime64_1);
}

void test_xxh3_parity() {
    std::vector<std::uint8_t> buf(70000);
    for (std::size_t i = 0; i < buf.size(); ++i) {
        buf[i] = static_cast<std::uint8_t>((i * 2654435761u) >> 24);
    }

    const std::size_t lengths[] = {
        0, 1, 3, 4, 8, 9, 16, 17, 128, 129, 240, 241, 242, 255, 256, 257,
        304, 511, 512, 513, 1023, 1024, 1025, 2047, 2048, 2049, 4097, 65536
    };
    const std::uint64_t seeds[] = {0ull, 1ull, 0x123456789ABCDEF0ull, UINT64_MAX};

    for (std::uint64_t seed : seeds) {
        for (std::size_t len : lengths) {
            for (std::size_t off = 0; off < 16; off += 5) {
                const std::uint64_t got = vsl::xxh3_64(buf.data() + off, len, seed);
                const std::uint64_t want = xxh3_64_scalar_ref(buf.data() + off, len, seed);
                if (got != want) {
                    std::fprintf(stderr, "FAIL: xxh3 mismatch len=%zu off=%zu seed=%llu\n",
                                 len, off, static_cast<unsigned long long>(seed));
                    ++g_failures;
                    return;
                }
            }
        }
    }
}

void test_lexer_simd_boundaries() {
    std::string src;
    const std::size_t sizes[] = {1, 7, 8, 11, 12, 15, 16, 17, 31, 32, 33, 64, 96};
    for (std::size_t sz : sizes) {
        src.append(sz, ' ');
        src += "// ";
        src.append(sz, 'c');
        src += " \xE4\xB8\xAD\xE6\x96\x87\n";

        std::string id = "id_";
        id.append(sz, 'a');
        id += std::to_string(sz);

        std::string val(sz, 'x');
        val += "\xE4\xB8\xAD";

        std::string qid(sz, 'q');
        qid += "/path";

        src.append(sz, ' ');
        src += id + " = \"" + val + "\"\n";
        src.append(sz, '\t');
        src += "`" + qid + "` = \"" + val + "\\n" + val + "\"\n";
    }

    auto parsed = vsl::text::parse_text(src);
    expect(!parsed.diags.has_errors(), "parse_text on SIMD boundary text should succeed");
    expect(parsed.model.root_entries.size() == sizeof(sizes) / sizeof(sizes[0]) * 2,
           "root entry count should match");

    auto lex = vsl::text::tokenize(src);
    expect(!lex.diags.has_errors(), "tokenize on SIMD boundary text should succeed");

    std::size_t idx = 0;
    for (std::size_t sz : sizes) {
        const std::string want_id = "id_" + std::string(sz, 'a') + std::to_string(sz);
        const std::string want_val = std::string(sz, 'x') + "\xE4\xB8\xAD";
        const std::string want_qid = std::string(sz, 'q') + "/path";
        const std::string want_esc = want_val + "\n" + want_val;

        const vsl::u32 e1 = parsed.model.root_entries[idx++];
        const vsl::u32 e2 = parsed.model.root_entries[idx++];

        const auto h1 = parsed.model.ref_simple_name(parsed.model.entries[e1].head);
        const auto& r2 = parsed.model.refs[parsed.model.entries[e2].head];
        const auto& p2 = parsed.model.parts[parsed.model.chld[r2.parts_off]];
        expect(h1 && *h1 == want_id, "long identifier matches");
        expect(r2.parts_cnt == 1 && p2.quoted && parsed.model.str(p2.name) == want_qid,
               "long backtick qident matches");

        const vsl::u32 v1 = parsed.model.tails[parsed.model.entries[e1].tail].a;
        const vsl::u32 v2 = parsed.model.tails[parsed.model.entries[e2].tail].a;
        expect(parsed.model.str(static_cast<vsl::u32>(parsed.model.values[v1].payload)) == want_val,
               "long plain string matches");
        expect(parsed.model.str(static_cast<vsl::u32>(parsed.model.values[v2].payload)) == want_esc,
               "long escaped string matches");
    }

    const std::string crlf_src =
        "// " + std::string(48, 'r') + "\r\n"
        "`" + std::string(40, 'q') + "``tail` = \"" + std::string(40, 's') + "\"\r\n";
    auto crlf_parsed = vsl::text::parse_text(crlf_src);
    expect(!crlf_parsed.diags.has_errors(), "CRLF comment and escaped long qident should parse");
    expect(crlf_parsed.model.root_entries.size() == 1, "CRLF case should have 1 root entry");
    if (crlf_parsed.model.root_entries.size() == 1) {
        const vsl::u32 e = crlf_parsed.model.root_entries[0];
        const auto& r = crlf_parsed.model.refs[crlf_parsed.model.entries[e].head];
        const auto& p = crlf_parsed.model.parts[crlf_parsed.model.chld[r.parts_off]];
        expect(p.quoted && crlf_parsed.model.str(p.name) == std::string(40, 'q') + "`tail",
               "escaped backtick inside long qident matches");
        const vsl::u32 v = crlf_parsed.model.tails[crlf_parsed.model.entries[e].tail].a;
        expect(crlf_parsed.model.str(static_cast<vsl::u32>(crlf_parsed.model.values[v].payload)) ==
                   std::string(40, 's'),
               "string after CRLF comment matches");
    }

    const std::string trailing_bs = "k = \"" + std::string(48, 'a') + "\\";
    auto bs_parsed = vsl::text::parse_text(trailing_bs);
    expect(bs_parsed.diags.has_errors(), "unterminated long string ending with backslash should error");

    const std::string utf8_after_ident = "id_" + std::string(40, 'z') + "\xE4\xB8\xAD = 1\n";
    auto utf8_parsed = vsl::text::parse_text(utf8_after_ident);
    expect(utf8_parsed.diags.has_errors(), "high-byte UTF-8 immediately after long ident should error");
}

void run_bench() {
    using Clock = std::chrono::steady_clock;
    constexpr std::size_t kChunk = 1024 * 1024;
    constexpr int kIters = 200;
    std::vector<std::uint8_t> data(kChunk, 0x5Au);
    for (std::size_t i = 0; i < kChunk; ++i) data[i] = static_cast<std::uint8_t>(i * 31u + 7u);

    volatile std::uint64_t sink = 0;
    auto t0 = Clock::now();
    for (int i = 0; i < kIters; ++i) sink ^= xxh3_64_scalar_ref(data.data(), kChunk, 0);
    double scalar_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();

    t0 = Clock::now();
    for (int i = 0; i < kIters; ++i) sink ^= vsl::xxh3_64(data.data(), kChunk, 0);
    double simd_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();

    const double mb = static_cast<double>(kChunk) * kIters / (1024.0 * 1024.0);
    std::cout << std::fixed << std::setprecision(2)
              << "XXH3 1MiB x " << kIters << ": scalar=" << scalar_ms << " ms ("
              << (mb / (scalar_ms / 1000.0)) << " MB/s), simd=" << simd_ms << " ms ("
              << (mb / (simd_ms / 1000.0)) << " MB/s, " << (scalar_ms / simd_ms) << "x)\n";

    std::string heavy;
    heavy.reserve(3 * 1024 * 1024);
    for (int i = 0; i < 15000; ++i) {
        heavy += "                // UE Blueprint exported metadata comment line for node execution graph\n";
        heavy += "                UEBlueprintFunctionLibraryNode_ExecuteUbergraph_";
        heavy += std::to_string(i);
        heavy += " = \"/Game/Characters/Heroes/Animations/Montage_Attack_Combo_Heavy_";
        heavy += std::to_string(i);
        heavy += ".Montage_Attack_Combo_Heavy\"\n";
    }
    t0 = Clock::now();
    auto parsed = vsl::text::parse_text(heavy);
    double parse_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    const double hmb = static_cast<double>(heavy.size()) / (1024.0 * 1024.0);
    std::cout << "Heavy text (" << hmb << " MiB, " << parsed.model.root_entries.size()
              << " entries): " << parse_ms << " ms (" << (hmb / (parse_ms / 1000.0)) << " MB/s)\n";
    (void)sink;
}

}  // namespace

int main(int argc, char** argv) {
    test_xxh3_parity();
    test_lexer_simd_boundaries();
    if (argc > 1 && std::strcmp(argv[1], "--bench") == 0) {
        run_bench();
    }
    if (g_failures == 0) {
        std::printf("ALL SIMD TESTS PASSED\n");
        return 0;
    }
    return 1;
}
