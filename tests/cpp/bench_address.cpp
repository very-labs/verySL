#include "vsl/model/diff.hpp"
#include "vsl/model/hash.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/wire/vslb.hpp"

#include <algorithm>
#include <chrono>
#include <exception>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using namespace vsl;
using Clock = std::chrono::steady_clock;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

std::string source(const std::vector<int>& ids, int changed = -1) {
    std::string out = "package /bench\nRows = [\n";
    for (int id : ids) {
        out += "Item { Id = " + std::to_string(id) + ", Value = " +
               std::to_string(id * 2 + (changed == id)) + " }\n";
    }
    return out + "]\n";
}

Model parse(const std::string& text) {
    auto result = text::parse_text(text);
    check(!result.diags.has_errors(), "fixture parse failed");
    return std::move(result.model);
}

void equivalent(const Model& actual, const Model& expected) {
    check(actual.structural_equals(expected) && hash_model(actual) == hash_model(expected),
          "model round trip mismatch");
}

struct Bench {
    int size, repeats;

    template<class Fn, class Verify>
    auto run(std::string_view test, std::string_view op, Fn fn, Verify verify, int units = 1) const {
        std::vector<double> samples;
        auto result = fn();
        const auto [bytes, ops] = verify(result);
        for (int i = 0; i < repeats; ++i) {
            const auto start = Clock::now();
            auto measured = fn();
            const auto stop = Clock::now();
            samples.push_back(std::chrono::duration<double, std::micro>(stop - start).count() / units);
            verify(measured);
        }
        std::sort(samples.begin(), samples.end());
        std::cout << size << ',' << repeats << ',' << test << ',' << op << ','
                  << std::fixed << std::setprecision(4) << samples[samples.size()/2] << ','
                  << bytes << ',' << ops << '\n';
        return result;
    }

    void index(const Model& model, bool legacy) const {
        wire::EncodeOptions opts;
        opts.include_index = true;
        opts.index_kind = wire::IndexKind::Hash;
        const auto indexed = run("base", "encode_idx", [&] { return wire::encode(model, opts); },
            [&](const auto& data) {
                check(wire::VslbView::open_verified(data).has_index(), "missing index");
                return std::pair{data.size(), 0};
            });
        const auto view = wire::VslbView::open_verified(indexed);
        const auto root = view.find_entry("/bench/Rows");
        check(root && root == view.root_entry_id(0), "missing Rows");
        const auto cid = view.tail_body_container(view.entry_tail(root));
        check(view.container_entry_count(cid) == static_cast<u32>(size), "list size");
        std::vector<std::string> keys;
        u64 expected = 0;
        for (int i = 0; i < size; ++i) {
            const auto row = view.container_entry_at(cid, i);
            const auto key = "/bench/Rows/" + (legacy ? std::string("Item") : std::string()) +
                             (legacy && i == 0 ? "" : "#" + std::to_string(i));
            check(view.find_entry(key) == row, "row address mismatch");
            const auto child = view.container_entry_at(view.tail_body_container(view.entry_tail(row)), 1);
            keys.push_back(key + "/Value");
            check(child && view.find_entry(keys.back()) == child &&
                  view.value_payload(view.entry_value_id(child)) == static_cast<u64>(2 * i), "leaf address mismatch");
            expected += child;
        }
        run("base", "lookup_one", [&] {
            u64 sum = 0;
            for (const auto& key : keys) sum += view.find_entry(key);
            return sum;
        }, [&](u64 sum) { check(sum == expected, "lookup checksum"); return std::pair{0, 1}; }, size);
    }

    void delta(const Model& base, const Model& target) const {
        const auto data = run("leaf", "dlt3_diff_encode", [&] {
            auto d = try_diff_values(base, target);
            check(d.has_value(), "DLT3 unavailable");
            return wire::encode_value_delta(*d);
        }, [&](const auto& bytes) {
            check(wire::is_value_delta(bytes) && wire::decode_value_delta(bytes).changes.size() == 1,
                  "expected one DLT3 slot");
            return std::pair{bytes.size(), 1};
        });
        const auto applied = run("leaf", "dlt3_decode_apply", [&] {
            return apply_value_delta(base, wire::decode_value_delta(data));
        }, [&](const Model& out) { equivalent(out, target); return std::pair{data.size(), 1}; });
        equivalent(apply_value_delta(applied, invert_value_delta(base, wire::decode_value_delta(data))), base);
    }

    void change(const Model& base, std::string_view label, const Model& target) const {
        const auto patch = run(label, "diff", [&] { return diff_models(base, target); },
            [&](const Patch& p) {
                check(!p.ops.empty(), "empty structural diff");
                return std::pair{wire::encode_patch(p).size(), p.ops.size()};
            });
        const auto bytes = wire::encode_patch(patch);
        const auto decoded = wire::decode_patch(bytes);
        const auto applied = run(label, "apply", [&] { return apply_patch(base, decoded); },
            [&](const Model& out) { equivalent(out, target); return std::pair{bytes.size(), decoded.ops.size()}; });
        const auto inverse = invert_patch(base, decoded);
        equivalent(apply_patch(applied, wire::decode_patch(wire::encode_patch(inverse))), base);
    }
};
}

int main(int argc, char** argv) try {
    const Bench bench{argc > 1 ? std::stoi(argv[1]) : 2048, argc > 2 ? std::stoi(argv[2]) : 7};
    const bool legacy = argc == 4 && std::string_view(argv[3]) == "legacy";
    check(bench.size >= 4 && bench.size <= 1000000 && bench.repeats > 0 && bench.repeats % 2 == 1 &&
          (argc <= 3 || legacy), "usage: bench_address [rows>=4] [odd repeats] [legacy]");
    std::vector<int> rows(bench.size);
    std::iota(rows.begin(), rows.end(), 0);
    const auto text = source(rows);
    std::cout << "rows,repeats,scenario,operation,median_us,bytes,ops\n";
    const auto base = bench.run("base", "parse", [&] { return parse(text); }, [&](const Model& m) {
        check(m.root_entries.size() == 1 && m.container_entries(m.body_container_of(m.root_entries[0])).size() == rows.size(),
              "bad parse shape");
        return std::pair{text.size(), 0};
    });
    const auto data = bench.run("base", "encode", [&] { return wire::encode(base); }, [&](const auto& bytes) {
        equivalent(wire::decode(bytes), base);
        return std::pair{bytes.size(), 0};
    });
    bench.run("base", "decode", [&] { return wire::decode(data); }, [&](const Model& out) {
        equivalent(out, base);
        return std::pair{data.size(), 0};
    });
    int failures = 0;
    const auto attempt = [&](const char* label, auto fn) {
        try { fn(); }
        catch (const std::exception& e) { ++failures; std::cerr << label << ": " << e.what() << '\n'; }
    };
    attempt("index", [&] { bench.index(base, legacy); });
    const auto leaf = parse(source(rows, bench.size / 2));
    attempt("dlt3", [&] { bench.delta(base, leaf); });
    attempt("leaf", [&] { bench.change(base, "leaf", leaf); });
    auto ids = rows;
    ids.insert(ids.begin(), bench.size);
    attempt("front_insert", [&] { bench.change(base, "front_insert", parse(source(ids))); });
    ids = rows;
    ids.erase(ids.begin() + bench.size/2);
    attempt("mid_delete", [&] { bench.change(base, "mid_delete", parse(source(ids))); });
    attempt("cross_move", [&] {
        const auto moved = rows[bench.size/2];
        const auto from = parse(text + "Archive = []\n");
        const auto to = parse(source(ids) + "Archive = [Item { Id = " + std::to_string(moved) +
                              ", Value = " + std::to_string(2*moved) + " }]\n");
        bench.change(from, "cross_move", to);
    });
    std::rotate(rows.begin(), rows.begin() + bench.size/2, rows.end());
    attempt("rotate", [&] { bench.change(base, "rotate", parse(source(rows))); });
    return failures ? 1 : 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
