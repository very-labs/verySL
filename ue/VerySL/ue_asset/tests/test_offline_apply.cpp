#include "vsl/ext/ue_asset/codec_runtime.hpp"
#include "vsl/ext/ue_asset/data_block.hpp"
#include "vsl/ext/ue_asset/offline_apply.hpp"
#include "vsl/ext/ue_asset/package_edit.hpp"
#include "vsl/text/parser.hpp"

#include <algorithm>
#include <cstddef>
#include <exception>
#include <iostream>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

using namespace vsl;
using namespace vsl::ext::ue_asset;

namespace {
using Bytes = std::vector<u8>;

void check(bool ok, const std::string& message) {
    if (!ok) throw std::runtime_error(message);
}

Bytes fixture(const std::string& type = "DataAsset", const Bytes& tail = {0,0,0,0,0xde,0xad,0,0xbe,0xef}) {
    const std::vector<std::string> names{"None", "/Script/CoreUObject", "Package", "Class", "/Script/Engine",
        type, "Sample", "Count", "IntProperty", "Tags", "ArrayProperty", "NameProperty", "Alpha", "Beta",
        "Label", "Guard", "Mystery", "UnknownProperty"};
    Bytes b;
    auto zero = [&](size_t n) { b.resize(b.size() + n); };
    auto patch = [&](size_t at, u32 v) {
        for (unsigned j = 0; j < 4; ++j) b.at(at + j) = u8(v >> (8 * j));
    };
    auto word = [&](u32 v = 0) { const auto at = b.size(); zero(4); patch(at, v); return at; };
    auto here = [&](size_t at) { patch(at, u32(b.size())); };
    auto name = [&](u32 id) { word(id); word(); };
    auto text = [&](std::string_view s) { word(u32(s.size() + 1)); b.insert(b.end(), s.begin(), s.end()); b.push_back(0); };
    word(kUePackageMagic); word(-9); word(864); word(522); word(1018); word(); zero(20);
    const auto header = word();
    word(); text("/Game/Example/Sample"); word(); word(u32(names.size())); const auto name_map = word();
    zero(20); word(1); const auto exports = word(); word(2); const auto imports = word();
    zero(16 + 8 + 8 + 8 + 8 + 16); word(1); word(1); word(u32(names.size()));
    for (int i = 0; i < 2; ++i) { word(5 + (8 << 16)); word(4); zero(2); word(); }
    zero(20); const auto bulk = word(); word(); zero(16); word(u32(names.size()));
    word(-1); word(-1); word(-1); word(-1);
    here(name_map);
    for (const auto& n : names) { text(n); word(); }
    here(imports);
    auto imported = [&](u32 cls, i32 outer, u32 obj) { name(1); name(cls); word(outer); name(obj); name(0); word(); };
    imported(2, 0, 4); imported(3, -1, 5);
    here(exports); word(-2); zero(12); name(6); word(11);
    const auto size = word(); word(); const auto offset = word(); word();
    zero(24); word(1); word(); word(-1); zero(16 + 8); const auto script = word(); word();
    here(header); here(offset);
    const auto start = b.size();
    b.push_back(0);
    auto scalar = [&](u32 field, u32 type, u32 len) { name(field); name(type); word(); word(len); b.push_back(0); };
    scalar(7, 8, 4); word(3);
    name(9); name(10); word(1); name(11); word(); word(20); b.push_back(0); word(2); name(12); name(13);
    scalar(14, 11, 8); name(12);
    scalar(15, 8, 4); word(314);
    scalar(16, 17, 3); b.insert(b.end(), {0x81, 0, 0xf1});
    name(0); patch(script, u32(b.size() - start));
    b.insert(b.end(), tail.begin(), tail.end());
    patch(size, u32(b.size() - start)); here(bulk);
    RealPackageLayout layout;
    std::string error;
    check(inspect_real_package_layout(b, layout, error) && layout.has_saved_hash && update_package_saved_hash(b, layout), error);
    return b;
}

TaggedPropertyBlock inspect(const Bytes& bytes) {
    RealPackageLayout layout;
    PackageData pkg;
    std::string error;
    check(inspect_writable_package_layout(bytes, layout, error) && read_ue_uasset(bytes, pkg, error), error);
    auto rehashed = bytes;
    check(update_package_saved_hash(rehashed, layout) && rehashed == bytes, "incorrect saved hash");
    const auto& exp = pkg.exports.at(0);
    TaggedPropertyBlock props;
    std::span<const u8> tail;
    check(read_export_properties(pkg, exp, exp.raw_tail, props, tail, error), error);
    check(props.props.size() == 5 && exp.script_end_offset + tail.size() == exp.raw_tail.size() && tail.size() == 9,
          "unexpected property or script boundaries");
    return props;
}

std::string document(const std::string& steps, const std::string& body, const std::string& extra = {}) {
    return "package /Game/Example/Sample\nEdit : UEApply { Class = /Script/Engine.DataAsset, Steps = [" + steps + "]" + extra + " }\n" + body + "\n";
}

ApplyPlan compile(const Bytes& base, const std::string& doc) {
    auto parsed = text::parse_text(doc);
    check(!parsed.diags.has_errors(), "invalid VSL: " + doc);
    ApplyPlan plan;
    std::string error;
    check(compile_apply_plan(parsed.model, base, false, plan, error), error);
    check(plan.source_blake3 == package_blake3(base), "plan not bound to baseline");
    return plan;
}

Bytes apply_document(const Bytes& base, const std::string& doc, const OfflineOptions& options = {}) {
    Bytes output;
    std::string error;
    check(apply_offline(base, compile(base, doc), output, error, options), error);
    return output;
}

void edits(const Bytes& base) {
    const auto before = inspect(base);
    check(before.props[3].name == "Guard" && before.props[4].opaque_value, "missing guard or opaque tag");
    const auto batch = document("Number, Grow, Rename", R"(
Number : Set { Target = Asset, Field = Count, Value = 21 }
Grow : Set { Field = Tags, Value = ["Alpha", "Fresh_3", "Beta"] }
Rename : Set { Field = Label, Value = "Other" }
)");
    const auto grown = apply_document(base, batch);
    const auto after = inspect(grown);
    check(after.props[0].vsl_value == "21" && after.props[1].vsl_value == R"(["Alpha", "Fresh_3", "Beta"])" &&
          after.props[2].vsl_value == "\"Other\"", "batch values");
    check(apply_document(grown, batch) == grown, "rebinding an already satisfied plan changed bytes");
    const auto indexed = apply_document(grown, document("Replace", R"(
Position = 1
Replace : Set { Field = Tags, Index = ${Position}, Value = "Next_0" }
)"));
    check(inspect(indexed).props[1].vsl_value == R"(["Alpha", "Next_0", "Beta"])", "dynamic index replaced wrong element");
    const auto empty = apply_document(indexed, document("Clear", "Clear : Set { Field = Tags, Value = [] }"));
    check(inspect(empty).props[1].raw_value == Bytes(4), "array not cleared");
    constexpr size_t protected_bytes = 25 + 4 + 25 + 3 + 8 + 9;
    for (const auto* result : {&grown, &indexed, &empty}) {
        check(std::ranges::equal(std::span(base).last(protected_bytes), std::span(*result).last(protected_bytes)),
              "guard, opaque tag, terminator or native tail changed");
    }
}

void reject(const Bytes& base, const ApplyPlan& plan, std::string_view expected = {}, const OfflineOptions& options = {}) {
    for (const auto& initial : {Bytes{}, Bytes{9, 8, 7}}) {
        Bytes output = initial;
        std::string error;
        const bool applied = apply_offline(base, plan, output, error, options);
        check(!applied && output == initial && !error.empty() && error.find(expected) != error.npos,
              "expected transactional rejection: " + std::string(expected) + ", got: " + error);
    }
}

void native_path() {
    const Bytes tail{0,0,0,0, 1,0,0,0, 9, 2,0,0,0, 33,0,0,0, 44,0,0,0, 7, 255,255,255,255,
                     12,0,0,0,0,0,0,0, 2,0,0,0,0xab,0xcd, 17};
    const auto base = fixture("DataAsset", tail);
    CodecRegistry reg;
    std::string error;
    check(reg.load_schema_text(R"(package /test
        Counts : CodecAtom { Wire = .ArrayProperty, Element { Wire = .IntProperty } }
        Row : CodecAtom { Wire = .Record, Members {
            Counts = Counts, Code { Wire = .ByteProperty }, Owner { Wire = .PackageIndex }, Name { Wire = .NameProperty }
        } }
        Data : CodecAtom { Wire = .MapProperty, Key { Wire = .ByteProperty }, Value = Row }
        Example : CodecSchema {
            TargetClass = /Script/Engine.DataAsset
            Items : CodecField { Layout = Data, PlanWritable = true, When { MinUE5 = 1018 } }
            Hidden : CodecField { Wire = .Bytes, PlanWritable = true }
            Revision : CodecField { Wire = .ByteProperty }
        }
    )", error), error);
    OfflineOptions opts;
    opts.codecs = &reg;
    auto plan = [](const std::string& path, const std::string& value, const std::string& key = "Items") {
        return document("Change", "Place = " + path + "\nNumber = " + value +
            "\nChange : NativeSet { Schema = Example, Field = " + key + ", Path = ${Place}, Value = ${Number} }");
    };
    const auto change = plan(R"([9, "Counts", 1])", "67");
    const auto bound = compile(base, change);
    reject(base, bound, "registry");
    reject(base, compile(base, document("Change", "Change : NativeSet { Schema = Example, Field = Revision, Value = 5 }")),
           "protected", opts);
    const auto modified = apply_document(base, change, opts);
    auto expected = base;
    expected.at(expected.size() - tail.size() + 17) = 67;
    RealPackageLayout layout;
    check(inspect_real_package_layout(expected, layout, error) && update_package_saved_hash(expected, layout), error);
    check(modified == expected && apply_document(modified, change, opts) == expected, "nonlocal or non-idempotent native write");
    reject(modified, bound, "source", opts);
    const auto growth = plan(R"([9, "Counts"])", "[4, 5, 6, 7]");
    const auto longer = apply_document(base, growth, opts);
    check(longer.size() == base.size() + 8 && apply_document(longer, plan(R"([9, "Counts"])", "[33, 44]"), opts) == base,
          "growing an inner array changed identity fields or opaque data");
    for (const auto& doc : {plan(R"([9, "Owner"])", "0"), plan(R"([9, "Name"])", "1"), plan("[9]", "1"),
                            plan(R"([9, "Counts", 2])", "4"), plan(R"([9, "Counts", -1])", "4"),
                            plan(R"(["9", "Code"])", "2"), plan(R"([10, "Code"])", "7"),
                            plan(R"([9, "Code"])", "256"), plan("[0]", "5", "Hidden")})
        reject(base, compile(base, doc), "Change", opts);
    for (const auto& path : {"[]", "[true]", "[[1]]", "[1,2,3,4,5,6,7,8,9]"}) {
        const auto parsed = text::parse_text(plan(path, "1"));
        ApplyPlan p;
        check(!parsed.diags.has_errors() && !compile_apply_plan(parsed.model, base, false, p, error), "invalid native path compiled");
    }
}

void legacy_strings() {
    const Bytes tail{0,0,0,0, 2,0,0,0,'N',0, 2,0,0,0,
                     2,0,0,0,'A',0,2,0,0,0,'X',0, 254,255,255,255,'B',0,0,0,2,0,0,0,'Y',0,
                     1,0,0,0, 2,0,0,0,'A',0, 1,0,0,0, 12,0,0,0,0,0,0,0, 2,0,0,0,'Z',0};
    auto base = fixture("StringTable", tail);
    CodecRegistry reg;
    std::string error;
    check(reg.load_directories({{VSL_UE_EXT_DIR "/profiles/built-in/serialization/codecs"}, {}, {}}, error), error);
    OfflineOptions opts;
    opts.codecs = &reg;
    auto doc = [](const std::string& step) {
        return "package /Game/Example/Sample\nEdit : UEApply { Class = /Script/Engine.StringTable, Steps = [Change] }\nChange : " + step;
    };
    const auto same = doc(R"(StringEntry { Key = "B", Value = "Y" })");
    check(apply_document(base, same, opts) == base, "unmodified strings should not invalidate text cache");
    const auto drop = doc(R"(RemoveString { Key = "A" })");
    const auto edited = apply_document(base, drop, opts);
    const Bytes expected{0,0,0,0, 2,0,0,0,'N',0, 1,0,0,0, 254,255,255,255,'B',0,0,0,2,0,0,0,'Y',0, 0,0,0,0};
    RealPackageLayout layout;
    PackageData pkg;
    check(inspect_writable_package_layout(edited, layout, error) && read_ue_uasset(edited, pkg, error), error);
    const auto& exp = pkg.exports.front();
    check(std::ranges::equal(std::span(exp.raw_tail).subspan(exp.script_end_offset), expected), "orphaned metadata or changed key");
    check((pkg.summary.package_flags & 0x40000) && !layout.gatherable_text_count && !layout.gatherable_text_offset,
          "localized text cache remains active");
    reject(edited, compile(edited, drop), "missing string key", opts);
    reject(base, compile(base, doc(R"(StringEntry { Key = "A", Value = "Q", Notes = "unsupported" })")), "Notes", opts);
    reject(base, compile(base, doc(R"(NativeSet { Schema = StringTableTail, Field = EntriesWithNotes, Value = [] })")), "inactive", opts);
}

void refusals(const Bytes& base) {
    const std::string first = "First : Set { Field = Count, Value = 9 }\n";
    for (const auto& fields : {"Field = Missing, Value = 2", "Field = Parent, Value = 2", "Field = Mystery, Value = 2",
             "Field = Count, Value = \"bad\"", "Field = Tags, Index = 2, Value = \"Alpha\"", "Field = Label, Value = 1",
             "Field = Count, Index = 0, Value = 4", "Field = Label, Index = 0, Value = \"Other\"",
             "Field = Tags, Index = -1, Value = \"Beta\"", "Field = \"Count.Bad\", Value = 4"}) {
        reject(base, compile(base, document("First, Bad", first + "Bad : Set { " + fields + " }")), "Bad");
    }
    reject(base, compile(base, document("First, Last", first + "Last : Set { Field = Count, Value = 12 }")), "First (Set, verify)");
    const auto bound = document("First", first, ", SourceBlake3 = \"" + package_blake3(base) + "\"");
    auto plan = compile(base, bound);
    reject(apply_document(base, bound), plan, "source");
    auto no_steps = compile(base, bound);
    no_steps.steps.clear();
    reject(base, no_steps);
    plan.package = "/Game/Example/Other";
    reject(base, plan, "package name");
    plan.package = "/Game/Example/Sample";
    plan.asset_class = "/Script/Engine.Material";
    reject(base, plan, "class");
    plan.asset_class = "/Script/Engine.DataAsset";
    plan.source_blake3.assign(64, '0');
    reject(base, plan, "source");
    auto damaged = base;
    damaged.back() ^= 1;
    plan.source_blake3 = package_blake3(damaged);
    reject(damaged, plan);
    for (const auto& doc : {document("First", first, ", SourceBlake3 = \"" + std::string(64, '0') + "\""),
                            document("First", "First : Set { Field = Count, Value = 9, Unknown = true }"),
                            document("First", "First : Unknown { Field = Count, Value = 9 }")}) {
        auto parsed = text::parse_text(doc);
        std::string error;
        check(!parsed.diags.has_errors() && !compile_apply_plan(parsed.model, base, false, plan, error) && !error.empty(),
              "compiler should reject: " + doc);
    }
}
}

int main() {
    try {
        const auto base = fixture();
        edits(base);
        refusals(base);
        native_path();
        legacy_strings();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
