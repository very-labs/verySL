#include "vsl/model/diff.hpp"
#include "vsl/model/hash.hpp"
#include "vsl/sema/sema.hpp"
#include "vsl/sema/uid.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/wire/vslb.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {
using namespace vsl;
using Clock = std::chrono::steady_clock;
using Bytes = std::vector<u8>;

void require(bool ok, const std::string& message) {
    if (!ok) throw std::runtime_error(message);
}

std::string deep(bool edit) {
    std::string text;
    for (int i = 0; i < 64; ++i) text += "Level" + std::to_string(i) + " {\n";
    text += edit ? "X = 1\n" : "X = 0\n";
    for (int i = 0; i < 64; ++i) text += "}\n";
    return text;
}

std::string wide(bool edit) {
    std::string text = "Fields {\n";
    for (int i = 0; i < 1024; ++i)
        text += "F" + std::to_string(i) + " = " + std::to_string(i + (edit ? 1024 : 0)) + "\n";
    return text + "}\n";
}

std::string replace(bool edit) {
    std::string text = "Calls {\n";
    for (int i = 0; i < 512; ++i)
        text += "C" + std::to_string(i) + (edit ? "(Next)" : "(Prev)") + " = " + std::to_string(i) + "\n";
    return text + "}\n";
}

std::string middle(bool edit) {
    std::string text = "Rows = [\n";
    for (int i = 0; i < 1024; ++i) {
        if (edit && i == 512) text += "Item { Id = 2000, Data { X = 10 } }\n";
        text += "Item { Id = " + std::to_string(i) + ", Data { X = " +
                std::to_string(i + (edit && i >= 512 && i % 8 == 7)) + " } }\n";
    }
    return text + "]\n";
}

std::string declarations(bool edit) {
    std::string text;
    for (int i = 0; i < 512; ++i) {
        const auto n = std::to_string(i);
        text += "!M" + n + " = [Visible, Doc{ Rank = " + std::to_string(i + edit) + " }]\n";
        text += "#[!M" + n + "] F" + n + " = " + n + "\n";
    }
    return text;
}

std::string moves(bool edit) {
    std::string list = "[";
    for (int i = 0; i < 512; ++i) list += std::to_string(i % 256) + ",";
    list += "]\n";
    return edit ? "A = []\nB = " + list : "A = " + list + "B = []\n";
}

std::string strings(bool edit) {
    std::string text = "Assets {\n";
    const std::string prefix(96, 'A'), value(512, 'x');
    for (int i = 0; i < 1024; ++i) {
        const auto n = std::to_string(i);
        text += prefix + n + " = \"" + value + n + (edit && i == 1023 ? "b" : "a") + "\"\n";
    }
    return text + "}\n";
}

Model parse(const std::string& text) {
    auto r = text::parse_text("package /arena\n" + text);
    require(!r.diags.has_errors(), "fixture parse failed");
    return std::move(r.model);
}

void equivalent(const Model& a, const Model& b) {
    require(hash_model(a) == hash_model(b) && a.structural_equals(b), "model mismatch");
}

struct Benchmark {
    int repeats;
    std::filesystem::path output;
    std::string scenario;

    void save(const std::string& suffix, const Bytes& data) const {
        if (output.empty()) return;
        std::ofstream file;
        file.exceptions(std::ios::badbit | std::ios::failbit);
        file.open(output / (scenario + suffix), std::ios::binary);
        file.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
        file.close();
    }

    template<class Run, class Verify>
    void measure(const char* label, std::size_t bytes, std::size_t ops, Run run, Verify verify) const {
        verify(run());
        std::vector<double> samples;
        for (int i = 0; i < repeats; ++i) {
            const auto start = Clock::now();
            auto result = run();
            const auto end = Clock::now();
            verify(result);
            samples.push_back(std::chrono::duration<double, std::micro>(end - start).count());
        }
        std::sort(samples.begin(), samples.end());
        std::cout << scenario << ',' << label << ',' << repeats << ',' << std::fixed << std::setprecision(3)
                  << samples[samples.size()/2] << ',' << bytes << ',' << ops << '\n';
    }

    void run(const char* name, std::string (*fixture)(bool)) {
        scenario = name;
        const auto base = parse(fixture(false));
        const auto target = parse(fixture(true));
        const auto plain = wire::encode(base);
        const auto next = wire::encode(target);
        wire::EncodeOptions options;
        options.include_index = true;
        options.index_kind = wire::IndexKind::Hash;
        const auto indexed = wire::encode(base, options);
        const auto view = wire::VslbView::open_verified(indexed);
        require(view.has_index(), "missing index");
        if (scenario == "strings")
            require(view.find_entry("/arena/Assets/" + std::string(96,'A') + "1023") != 0, "missing long key");
        equivalent(wire::decode(plain), base);
        equivalent(wire::decode(indexed), base);
        equivalent(wire::decode(next), target);
        const auto forward = wire::encode_patch(diff_models(base, target));
        const auto patch = wire::decode_patch(forward);
        const auto applied = apply_patch(base, patch);
        equivalent(applied, target);
        const auto reverse = wire::encode_patch(invert_patch(base, patch));
        const auto inverse = wire::decode_patch(reverse);
        equivalent(apply_patch(applied, inverse), base);
        const auto n = patch.ops.size();
        require(n && patch.base_hash == hash_model(base) && patch.target_hash == hash_model(target), "bad patch");
        if (scenario == "replace")
            require(n == 512 && std::all_of(patch.ops.begin(), patch.ops.end(), [](const auto& op) {
                return op.op == PatchOpKind::ReplaceEntry;
            }), "expected 512 ReplaceEntry operations");
        if (scenario == "middle") require(n == 65, "expected one insertion and 64 updates");
        if (scenario == "moves")
            require(n == 512 && std::all_of(patch.ops.begin(), patch.ops.end(), [](const auto& op) {
                return op.op == PatchOpKind::MoveEntry;
            }), "expected 512 moves");
        save(".vslb", plain);
        save(".target.vslb", next);
        save(".idx.vslb", indexed);
        save(".vsld", forward);
        save(".inverse.vsld", reverse);
        if (!output.empty()) {
            options.include_hashes = false;
            options.include_source = options.include_spans = true;
            options.index_kind = wire::IndexKind::Sorted;
            save(".full.vslb", wire::encode(base, options));
            save(".applied.vslb", wire::encode(applied));
            options = {};
            options.include_index = true;
            options.index_kind = wire::IndexKind::Hash;
        }
        measure("hash", plain.size(), 0, [&] { return hash_model(base); },
                [&](u64 h) { require(h == patch.base_hash, "hash mismatch"); });
        measure("encode", plain.size(), 0, [&] { return wire::encode(base); },
                [&](const Bytes& b) { require(b == plain, "wire mismatch"); });
        measure("encode_idx", indexed.size(), 0, [&] { return wire::encode(base, options); },
                [&](const Bytes& b) { require(b == indexed, "index mismatch"); });
        measure("decode", plain.size(), 0, [&] { return wire::decode(plain); },
                [&](const Model& m) { equivalent(m, base); });
        measure("diff", forward.size(), n, [&] { return diff_models(base, target); },
                [&](const Patch& p) { require(wire::encode_patch(p) == forward, "patch mismatch"); });
        measure("apply", forward.size(), n, [&] { return apply_patch(base, patch); },
                [&](const Model& m) { equivalent(m, target); });
        measure("invert", reverse.size(), inverse.ops.size(), [&] { return invert_patch(base, patch); },
                [&](const Patch& p) { require(wire::encode_patch(p) == reverse, "inverse mismatch"); });
        measure("undo", reverse.size(), inverse.ops.size(), [&] { return apply_patch(applied, inverse); },
                [&](const Model& m) { equivalent(m, base); });
    }
};
}

int main(int argc, char** argv) try {
    Benchmark b{argc > 1 ? std::stoi(argv[1]) : 7, argc > 2 ? argv[2] : "", {}};
    require(argc <= 3 && b.repeats > 0 && b.repeats % 2 == 1, "usage: bench_arena [odd repeats] [output_dir]");
    if (!b.output.empty()) std::filesystem::create_directories(b.output);
    std::cout << "scenario,operation,repeats,median_us,bytes,ops\n";
    b.run("deep64", deep);
    b.run("wide", wide);
    b.run("replace", replace);
    b.run("middle", middle);
    b.run("moves", moves);
    b.run("metadata", declarations);
    b.run("strings", strings);
    std::string text = middle(false);
    for (int i = 0; i < 1024; ++i)
        text += "R" + std::to_string(i) + " = Rows.#" + std::to_string(i) + ".Data.X\n";
    const auto doc = parse(text);
    b.scenario = "references";
    const profile::ProfileIndex profile;
    b.measure("uid_walk", 0, 0, [&] { return sema::walk_entries(doc); },
              [](const auto& entries) { require(entries.size() == 5121, "UID walk"); });
    b.measure("analyze", 0, 0, [&] { return sema::analyze(doc, profile); },
              [](const auto& result) { require(result.graph.nodes.size() == 5122, "scope count"); });
    return 0;
} catch (const std::exception& e) {
    std::cerr << "bench_arena: " << e.what() << '\n';
    return 1;
}
