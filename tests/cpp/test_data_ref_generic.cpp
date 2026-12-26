#include "vsl/model/arena.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace {

void check(bool ok, const char* msg) {
    if (!ok) {
        std::cerr << "FAIL: " << msg << "\n";
        std::exit(1);
    }
}

struct BlobEntry {
    std::string digest_algo;
    std::string digest_hex;
    std::vector<std::uint8_t> bytes;
};

vsl::i64 param_int(const vsl::Model& m, vsl::u32 params_id, std::string_view key) {
    if (params_id == vsl::kNullId) return -1;
    for (vsl::u32 eid : m.container_entries(params_id)) {
        const auto& e = m.entries[eid];
        if (e.head == vsl::kNullId || e.tail == vsl::kNullId) continue;
        const auto& hr = m.refs[e.head];
        if (hr.parts_cnt != 1) continue;
        const auto& part = m.parts[m.chld[hr.parts_off]];
        if (m.str(part.name) != key) continue;
        const auto& t = m.tails[e.tail];
        if (t.kind != vsl::TailKind::Bind || t.a == vsl::kNullId) continue;
        const auto& v = m.values[t.a];
        if (v.kind == vsl::ValueKind::Int) return static_cast<vsl::i64>(v.payload);
    }
    return -1;
}

bool resolve_and_check(const vsl::Model& m, const vsl::DataRefRec& dr,
                       const std::unordered_map<std::string, BlobEntry>& store,
                       std::string& error) {
    std::string key(m.str(dr.locator));
    auto it = store.find(key);
    if (it == store.end()) {
        error = "missing payload: " + key;
        return false;
    }
    const auto expected_size = param_int(m, dr.params, "size");
    if (expected_size >= 0 && static_cast<std::size_t>(expected_size) != it->second.bytes.size()) {
        error = "size mismatch: " + key;
        return false;
    }
    if (dr.digest_hex != vsl::kNullId) {
        if (m.str(dr.digest_hex) != it->second.digest_hex) {
            error = "digest mismatch: " + key;
            return false;
        }
        if (dr.digest_algo != vsl::kNullId && m.str(dr.digest_algo) != it->second.digest_algo) {
            error = "algo mismatch: " + key;
            return false;
        }
    }
    return true;
}

}  // namespace

int main() {
    const std::string_view src =
        "package /demo/assets\n"
        "Bundle {\n"
        "  Default = @#0\n"
        "  Icon = @assets/icon.png#sha256:deadbeef\n"
        "  Clip = @audio/hit.wav(size = 4)#iohash:abcd0123\n"
        "}\n";

    auto parsed = vsl::text::parse_text(src);
    check(!parsed.diags.has_errors(), "parse valid data refs");

    const std::unordered_map<std::string, BlobEntry> store = {
        {"#0", {"", "", {1, 2}}},
        {"assets/icon.png", {"sha256", "deadbeef", {9, 8, 7}}},
        {"audio/hit.wav", {"iohash", "abcd0123", {4, 5, 6, 7}}},
    };

    const auto& m = parsed.model;
    check(m.data_refs.size() >= 4, "data ref count");
    for (vsl::u32 i = 1; i < static_cast<vsl::u32>(m.data_refs.size()); ++i) {
        std::string err;
        check(resolve_and_check(m, m.data_refs[i], store, err) && err.empty(), "resolve ok");
    }

    auto bad = vsl::text::parse_text(
        "package /demo/assets\n"
        "Clip = @audio/hit.wav(size = 999)#iohash:abcd0123\n");
    check(!bad.diags.has_errors(), "parse bad size data ref");
    std::string err;
    check(!resolve_and_check(bad.model, bad.model.data_refs[1], store, err), "reject bad size");
    check(err.find("size mismatch") != std::string::npos, "size mismatch message");

    const std::string printed = vsl::text::print_model(m);
    check(printed.find("@#0") != std::string::npos, "print short ref");
    check(printed.find("@assets/icon.png#sha256:deadbeef") != std::string::npos, "print path ref");
    check(printed.find("@audio/hit.wav(size = 4)#iohash:abcd0123") != std::string::npos, "print param ref");

    std::cout << "test_data_ref_generic: ok\n";
    return 0;
}
