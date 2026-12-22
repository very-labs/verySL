#include "vsl/json/model_json.hpp"
#include "vsl/model/diff.hpp"
#include "vsl/model/hash.hpp"
#include "vsl/model/validate.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"
#include "vsl/wire/vslb.hpp"

#include <algorithm>
#include <exception>
#include <iostream>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace vsl;
void check(bool ok, const std::string& message) {
    if (!ok) throw std::runtime_error(message);
}
Model parse(const std::string& text) {
    auto r = text::parse_text(text);
    check(!r.diags.has_errors() && validate(r.model).ok, "invalid fixture: " + text);
    return std::move(r.model);
}
void roundtrip(const Model& a, const Model& b) {
    const auto bytes = wire::encode_patch(diff_models(a,b));
    const auto p = wire::decode_patch(bytes);
    const auto result = apply_patch(a,p);
    check(result.structural_equals(b), "forward diff");
    auto inv = wire::decode_patch(wire::encode_patch(invert_patch(a,p)));
    check(apply_patch(result,inv).structural_equals(a), "reverse diff");
}
Model rows(const std::vector<unsigned>& numbers) {
    std::string s = "Rows = [";
    for (auto n : numbers) s += "Item { `A#1/``B` = { x = " + std::to_string(n) + " } },";
    return parse(s + "]\n");
}
void lists() {
    roundtrip(rows({1,2,3}),rows({0,1,2,4}));
    roundtrip(rows({1,2,3}),rows({3,4,2}));
    std::mt19937 random(237);
    std::vector<unsigned> v{1,2,3,4};
    for (int i = 0; i < 300; ++i) {
        auto a = rows(v);
        if (v.size() > 24 || (!v.empty() && random()%2)) v.erase(v.begin() + random()%v.size());
        else v.insert(v.begin() + random()%(v.size()+1),random()%6);
        if (i%2) std::shuffle(v.begin(),v.end(),random);
        if (!v.empty()) v[random()%v.size()] = random()%8;
        auto b = rows(v);
        try { roundtrip(a,b); roundtrip(b,a); }
        catch (...) { std::cerr << text::print_model(a) << text::print_model(b); throw; }
    }
}
void canonical_records() {
    auto m = parse("package /p\n!0 = [Doc{ name = \"/p/A\" }]\n#[!0] A = [\"/p/A\", \"\", \"/p/A/#0\"]\n");
    const auto clean = m;
    m.intern_string("unused");
    m.clone_entry_from(clean, clean.root_entries.front());
    for (auto kind : {wire::IndexKind::Sorted, wire::IndexKind::Hash}) {
        for (unsigned mask = 0; mask < 8; ++mask) {
            wire::EncodeOptions opts;
            opts.index_kind = kind;
            opts.include_index = mask & 1;
            opts.include_hashes = mask & 2;
            opts.include_spans = opts.include_source = mask & 4;
            auto bytes = wire::encode(m, opts);
            if (!opts.include_spans) check(bytes == wire::encode(clean, opts), "unreachable record leaked");
            auto decoded = wire::decode(bytes);
            check(decoded.structural_equals(m), "canonical string remap");
            const auto view = wire::VslbView::open_verified(bytes);
            if (opts.include_index) check(view.find_entry("/p/A/#0") != 0, "index string aliases value");
            if (opts.include_hashes) {
                auto expected = compute_hashes(decoded);
                auto actual = wire::read_hashes(bytes);
                check(expected.entry_hashes == actual.entry_hashes && expected.container_hashes == actual.container_hashes,
                      "preorder hash remap");
            }
        }
    }
    m.metadata_decls.push_back(m.metadata_decls.front());
    check(!validate(m).ok, "duplicate metadata id");
}
void wide_edits() {
    std::string a = "Fields {\n", b = a;
    for (int i = 0; i < 128; ++i) {
        const auto n = std::to_string(i);
        a += "F" + n + "(Prev) = " + n + "\n";
        if (i%4) b += "F" + n + "(Next) = " + n + "\n";
    }
    auto base = parse(a + "}\n"), target = parse(b + "}\n");
    roundtrip(base, target);
    roundtrip(target, base);
    auto corrupt = diff_models(base, target);
    corrupt.ops.back().entry_id = kNoOrdinal;
    try { (void)apply_patch(base, corrupt); } catch (const std::runtime_error&) { return; }
    throw std::runtime_error("out-of-range replacement id accepted");
}
void indexes() {
    const auto m = parse("package /p\n#[!0] Rows = [Item { x = 0 }, 5, Item { x = 2 }, [7]]\nUse = Rows.#2.x\n!0 = [Doc{ x = 3 }]\n");
    Model j;
    std::string error;
    check(json::from_json(json::to_json(m), j, error) && m.structural_equals(j), "JSON: " + error);
    for (auto kind : {wire::IndexKind::Sorted,wire::IndexKind::Hash}) {
        wire::EncodeOptions opts;
        opts.include_index = true;
        opts.index_kind = kind;
        auto bytes = wire::encode(m,opts);
        const auto view = wire::VslbView::open_verified(bytes);
        auto decoded = wire::decode(bytes);
        check(m.structural_equals(decoded), "VSLB tree");
        std::vector<std::string> paths(decoded.entries.size(),"/p");
        for (auto site : decoded.scope_entries()) {
            auto& path = paths[site.entry_id];
            path = paths[site.parent_id] + "/" + decoded.scope_name(site);
            check(view.find_entry(path) == site.entry_id, path);
        }
        check(view.find_entry("/p/Rows/#2/x") && view.find_entry("/p/Rows/#3/#0") &&
              !view.find_entry("/p/Rows/Item") && !view.find_entry("/p/Rows/x"), "list identity");
        bytes[8] &= ~wire::kFlagPositionIndex;
        bool rejected = false;
        try { (void)wire::VslbView::open(bytes); } catch (const std::runtime_error&) { rejected = true; }
        check(rejected && wire::decode(bytes).structural_equals(m), "legacy index isolation");
    }
    auto patch = wire::encode_patch(diff_models(m,m));
    patch[3] = '8';
    check(!wire::is_vsld(patch), "legacy patch isolation");
    auto duplicate = m;
    duplicate.root_entries.push_back(m.root_entries.front());
    check(!validate(duplicate).ok && !json::from_json(json::to_json(duplicate), j, error), "duplicate roots");
    auto changed = m;
    for (auto& part : changed.parts) if (part.ordinal != kNoOrdinal) part.name = changed.intern_string("Item");
    check(!validate(changed).ok && !json::from_json(json::to_json(changed), j, error), "named index");
    auto base = parse("Use = Rows.#0\n");
    auto d = try_diff_values(base, parse("Use = Rows.#1\n"));
    check(d && d->changes.size() == 1 && d->changes.front().ref_parts.size() == 2, "index value delta");
    d->changes.front().ref_parts.back().text = "Item";
    d->target_hash = 0;
    try { (void)apply_value_delta(base, *d); } catch (const std::runtime_error&) { return; }
    throw std::runtime_error("DLT3 accepted a named ordinal");
}
}
int main() try {
    canonical_records();
    wide_edits();
    indexes();
    lists();
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
