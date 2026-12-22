#include "vsl/model/diff.hpp"
#include "vsl/model/hash.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"
#include "vsl/wire/vslb.hpp"

#include <chrono>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>

using Clock = std::chrono::steady_clock;

namespace {

double ms_since(Clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

std::string generate_large_doc(int panels, int fields_per_panel, bool mutate_one) {
    std::ostringstream oss;
    oss << "package /bench/large\n\n";
    if (mutate_one) {
        oss << "InsertedHeader : string = \"top\"\n";
    }
    for (int i = 0; i < panels; ++i) {
        oss << "Panel_" << i << " : Widget {\n";
        for (int j = 0; j < fields_per_panel; ++j) {
            int val = (mutate_one && i == panels / 2 && j == 0) ? 999999 : (i * 100 + j);
            oss << "    F_" << j << " : int32 = " << val << "\n";
        }
        oss << "}\n";
    }
    return oss.str();
}

}  // namespace

int main() {
    // 10,000 panels * (1 panel + 9 fields) = 100,000 Entry nodes
    constexpr int kPanels = 10000;
    constexpr int kFields = 9;
    std::string src_a = generate_large_doc(kPanels, kFields, false);
    std::string src_b = generate_large_doc(kPanels, kFields, true);
    double src_mb = static_cast<double>(src_a.size()) / (1024.0 * 1024.0);

    std::cout << "=== verySL C++20 Benchmark (" << (kPanels * (kFields + 1)) << " Entry nodes, "
              << std::fixed << std::setprecision(2) << src_mb << " MiB text) ===\n";

    // 1. Text Parse
    auto t0 = Clock::now();
    auto res_a = vsl::text::parse_text(src_a);
    double parse_ms = ms_since(t0);
    if (res_a.diags.has_errors()) {
        std::cerr << "parse failed!\n";
        return 1;
    }
    std::cout << "  Text Parse:           " << std::setw(8) << parse_ms << " ms  ("
              << (src_mb / (parse_ms / 1000.0)) << " MB/s, "
              << (res_a.model.entries.size() - 1) << " entries)\n";

    // 2. Canonical Print
    t0 = Clock::now();
    std::string printed = vsl::text::print_model(res_a.model);
    double print_ms = ms_since(t0);
    std::cout << "  Canonical Print:      " << std::setw(8) << print_ms << " ms  ("
              << ((static_cast<double>(printed.size()) / (1024.0 * 1024.0)) / (print_ms / 1000.0))
              << " MB/s)\n";

    // 3. VSLB Encode (deterministic + HASH section)
    t0 = Clock::now();
    auto bin_a = vsl::wire::encode(res_a.model, true);
    double enc_ms = ms_since(t0);
    double bin_mb = static_cast<double>(bin_a.size()) / (1024.0 * 1024.0);
    std::cout << "  VSLB Encode (+HASH):  " << std::setw(8) << enc_ms << " ms  ("
              << bin_mb << " MiB, " << (bin_mb / (enc_ms / 1000.0)) << " MB/s)\n";

    // 4. VslbView Zero-Copy Open + 10k random hash lookups
    t0 = Clock::now();
    auto view = vsl::wire::VslbView::open(bin_a);
    volatile vsl::u64 sink = 0;
    for (vsl::u32 i = 0; i < view.root_entry_count(); ++i) {
        sink ^= view.entry_hash_at(view.root_entry_id(i));
    }
    double view_ms = ms_since(t0);
    std::cout << "  VslbView Open+10k:    " << std::setw(8) << view_ms << " ms  (zero-copy, hash="
              << std::hex << view.model_hash() << std::dec << ")\n";

    // 5. VSLB Full Decode
    t0 = Clock::now();
    auto decoded = vsl::wire::decode(bin_a);
    double dec_ms = ms_since(t0);
    std::cout << "  VSLB Full Decode:     " << std::setw(8) << dec_ms << " ms  ("
              << (bin_mb / (dec_ms / 1000.0)) << " MB/s)\n";

    // 6. Merkle Diff (head insert + 1 deep field mutation across 100,000 nodes)
    auto res_b = vsl::text::parse_text(src_b);
    t0 = Clock::now();
    auto patch = vsl::diff_models(res_a.model, res_b.model);
    double diff_ms = ms_since(t0);
    auto dlt_bytes = vsl::wire::encode_patch(patch);
    std::cout << "  Merkle Diff (100k):   " << std::setw(8) << diff_ms << " ms  ("
              << patch.ops.size() << " ops, pruned " << patch.stats.skipped_subtrees
              << " subtrees, DELT=" << dlt_bytes.size() << " bytes vs "
              << bin_a.size() << " bytes full VSLB)\n";

    // 7. Decode DELT + Apply Patch
    t0 = Clock::now();
    auto patched = vsl::apply_patch(res_a.model, vsl::wire::decode_patch(dlt_bytes));
    double patch_ms = ms_since(t0);
    std::cout << "  DELT Decode + Apply:  " << std::setw(8) << patch_ms << " ms  (hash match="
              << (vsl::hash_model(patched) == vsl::hash_model(res_b.model) ? "YES" : "NO") << ")\n";

    // 8. INDX Lookup Benchmark: IDX1 (sorted binary search) vs IDX2 (open-addressed hash)
    vsl::wire::EncodeOptions i1_opts;
    i1_opts.include_index = true;
    i1_opts.index_kind = vsl::wire::IndexKind::Sorted;
    auto bin_idx1 = vsl::wire::encode(res_a.model, i1_opts);
    auto v1 = vsl::wire::VslbView::open(bin_idx1);

    vsl::wire::EncodeOptions i2_opts;
    i2_opts.include_index = true;
    i2_opts.index_kind = vsl::wire::IndexKind::Hash;
    auto bin_idx2 = vsl::wire::encode(res_a.model, i2_opts);
    auto v2 = vsl::wire::VslbView::open(bin_idx2);

    std::vector<std::string> queries;
    queries.reserve(kPanels);
    for (int i = 0; i < kPanels; ++i) {
        queries.push_back("/bench/large/Panel_" + std::to_string(i) + "/F_4");
    }

    t0 = Clock::now();
    vsl::u64 sum1 = 0;
    for (const auto& q : queries) sum1 += v1.find_entry(q);
    double idx1_ms = ms_since(t0);

    t0 = Clock::now();
    vsl::u64 sum2 = 0;
    for (const auto& q : queries) sum2 += v2.find_entry(q);
    double idx2_ms = ms_since(t0);

    std::cout << "  IDX1 10k lookups:     " << std::setw(8) << idx1_ms << " ms  (sorted, "
              << (bin_idx1.size() - bin_a.size()) / 1024 << " KiB overhead, sum=" << sum1 << ")\n";
    std::cout << "  IDX2 10k lookups:     " << std::setw(8) << idx2_ms << " ms  (hash,   "
              << (bin_idx2.size() - bin_a.size()) / 1024 << " KiB overhead, sum=" << sum2 << ")\n";

    (void)sink;
    return (sum1 == sum2 && sum1 > 0) ? 0 : 1;
}
