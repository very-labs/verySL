#include "vsl/ext/ue_asset/codec_runtime.hpp"
#include "vsl/ext/ue_asset/package.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"

#include <chrono>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

using namespace vsl;
using namespace vsl::ext::ue_asset;

namespace {
namespace fs = std::filesystem;
using Bytes = std::vector<u8>;
constexpr auto target = "/Script/Test.Sample";

void require(bool ok, const std::string& error) {
    if (!ok) throw std::runtime_error(error);
}

struct Profiles {
    fs::path root = fs::temp_directory_path() / ("vsl-codec-atoms-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    Profiles() { require(fs::create_directory(root), "create fixture"); }
    ~Profiles() { std::error_code ec; fs::remove_all(root, ec); }
    void add(const char* name, std::string_view source) const {
        auto path = root / name;
        fs::create_directories(path.parent_path());
        std::ofstream stream(path, std::ios::binary);
        stream << source;
        stream.close();
        require(bool(stream), "write fixture");
    }
};

Model edit(const Model& model, std::string_view before, std::string_view after) {
    auto source = text::print_model(model);
    auto pos = source.find(before);
    require(pos != source.npos, "missing " + std::string(before) + " in " + source);
    source.replace(pos, before.size(), after);
    auto parsed = text::parse_text(source);
    require(!parsed.diags.has_errors(), source);
    return std::move(parsed.model);
}

void rewrite(const CodecRegistry& reg) {
    PackageData pkg;
    pkg.summary.ue5_version = 1012;
    pkg.imports.resize(2);
    pkg.imports[0].object_name = "/Script/Test";
    pkg.imports[1].object_name = "Sample";
    pkg.imports[1].outer_index = -1;
    ExportEntry exp;
    exp.class_index = -2;
    const Bytes raw{254,255,255,255, 'A',0,0,0, 1,0,0,0, 7, 2,0,0,0, 21,0,0,0,4, 32,0,0,0,5, 2,0,0,0,0xab,0xcd};
    Model baseline;
    const auto read = reg.read_export_tail(pkg, exp, raw, &baseline);
    require(read.status == TailReadResult::Status::Decoded && read.target == target, read.error);
    require(read.asset_fields_vsl.find("Hidden") == std::string::npos && read.fields_vsl.find("Hidden") != std::string::npos,
            "opaque atom leaked");
    const auto ctx = read.context(pkg, exp);
    std::string error;
    Bytes result;
    const auto changed = edit(baseline, "Count = 32", "Count = 99");
    require(reg.rewrite_tail(target, raw, changed, ctx, result, error), error);
    auto expected = raw;
    expected[22] = 99;
    require(result == expected, "only edited array element may change, including wide ASCII FString preservation");
    Model verified;
    require(reg.read_export_tail(pkg, exp, result, &verified).status == TailReadResult::Status::Decoded &&
            verified.structural_equals(changed), "edited record did not round-trip");
    require(!reg.rewrite_tail(target, raw, edit(baseline, "Count = 32", "Other = 32"), ctx, result, error) &&
            result == expected, "bad record changed output");
    require(reg.rewrite_tail(target, raw, baseline, ctx, result, error), error);
    require(result == raw, "no-op changed original");
    require(!reg.rewrite_tail(target, raw, edit(baseline, "Hidden = \"", "Hidden = \"00"), ctx, result, error) &&
            result == raw, "opaque edit accepted");
    require(!reg.rewrite_tail(target, raw, edit(baseline, "Code = 5", "Code = 256"), ctx, result, error) &&
            result == raw, "invalid byte changed output");
    const auto longer = edit(baseline, "Code = 5", "Code = 5 }, { Count = 45, Code = 6");
    require(reg.rewrite_tail(target, raw, longer, ctx, result, error), error);
    expected = raw;
    expected[13] = 3;
    expected.insert(expected.begin() + 27, {45,0,0,0,6});
    require(result == expected, "growing array changed unrelated fields");
    pkg.summary.ue5_version = 999;
    require(reg.read_export_tail(pkg, exp, raw).status == TailReadResult::Status::Rejected, "inactive layout was read");
}

void directories() {
    Profiles files;
    files.add("primary/a.vsl", R"(package /example
        SampleTail : CodecSchema {
            TargetClass = /Script/Test.Sample
            Prefix = "None"
            Label : CodecField { Wire = .StrProperty }
            Data : CodecField { Layout = Lookup, When { MinUE5 = 1000 } }
            Hidden : CodecField { Layout = /shared/Opaque }
        })");
    files.add("primary/z.vsl", R"(package /example
        Lookup : CodecAtom { Wire = .MapProperty, Key = /shared/KeyByte, Value = Rows }
        Rows : CodecAtom { Wire = .ArrayProperty, Element = Row }
        Row : CodecAtom { Wire = .Record, Members { Count = Number, Code { Wire = .ByteProperty } } }
        Number : CodecAtom { Wire = .IntProperty })");
    files.add("other/atoms.vsl", R"(package /shared
        Number : CodecAtom { Wire = .DoubleProperty }
        KeyByte : /ue/bootstrap/codec/CodecAtom { Wire = .ByteProperty }
        Opaque : CodecAtom { Wire = .Bytes })");
    const auto primary = (files.root / "primary").string(), other = (files.root / "other").string();
    std::string error;
    CodecRegistry reg, reversed;
    require(reg.load_directories({{primary, other}, {}, {}}, error), error);
    require(reversed.load_directories({{other, primary}, {}, {}}, error), error);
    rewrite(reg);
    rewrite(reversed);
    files.add("fork/replace.vsl", R"(package /fork
        Replacement : CodecSchema { TargetClass = /Script/Test.Sample, X : CodecField { Layout = /shared/KeyByte } })");
    files.add("bad/conflict.vsl", R"(package /shared
        KeyByte : CodecAtom { Wire = .IntProperty }
        Bad : CodecSchema { TargetClass = /Script/Test.Sample, X : CodecField { Layout = KeyByte } })");
    CodecDirectories layers{{primary, other}, {(files.root / "fork").string()}, {(files.root / "bad").string()}};
    CodecRegistry staged;
    require(!staged.load_directories(layers, error) && error.find("duplicate CodecAtom") != error.npos &&
            !staged.find_for_class(target), "partial publication after atom collision");
    layers.project_overrides.clear();
    require(staged.load_directories(layers, error), error);
    require(staged.find_for_class(target)->fields.front().wire.kind == "ByteProperty", "override lost lower atom");
    require(!reg.load_directories({{}, {other}, {}}, error), "atom-only override accepted");
    require(!reg.load_schema_text("package /example\nSampleTail : CodecAtom { Wire = .ByteProperty }", error) &&
            error.find("conflicting CodecAtom") != error.npos, "directory schema shadowed by atom");
    rewrite(reg);
}

void nested_strings() {
    CodecRegistry reg;
    std::string error;
    require(reg.load_schema_text(R"(package /test
        Text : CodecAtom { Wire = .StrProperty }
        Item : CodecAtom { Wire = .Record, Members { Label = Text, Count { Wire = .ByteProperty } } }
        Rows : CodecAtom { Wire = .ArrayProperty, Element = Item }
        T : CodecSchema { TargetClass = "Rows", Table : CodecField { Wire = .MapProperty, Key = Text, Value = Rows } }
    )", error), error);
    const Bytes raw{2,0,0,0, 2,0,0,0,'B',0, 0,0,0,0,
                    254,255,255,255,'A',0,0,0, 2,0,0,0, 254,255,255,255,'X',0,0,0,7, 1,0,0,0,0,9};
    Model model;
    require(reg.decode_tail("Rows", raw, {}, model, error), error);
    Bytes changed;
    require(reg.rewrite_tail("Rows", raw, edit(model, "Count = 7", "Count = 8"), {}, changed, error), error);
    auto expected = raw;
    expected[34] = 8;
    require(changed == expected, "rewrote untouched UTF-16 key, adjacent record label or empty FString");
    auto reordered = text::parse_text(R"(package /ue/decoded/Rows
        T { Table = [{ key = "A", val = [{ Label = "X", Count = 7 }, { Label = "", Count = 9 }] },
                     { key = "C", val = [] }] }
    )");
    require(!reordered.diags.has_errors() && reg.rewrite_tail("Rows", raw, reordered.model, {}, changed, error), error);
    expected.assign({2,0,0,0});
    expected.insert(expected.end(), raw.begin() + 14, raw.end());
    expected.insert(expected.end(), {2,0,0,0,'C',0, 0,0,0,0});
    require(changed == expected, "map reuse followed positions instead of keys");
    auto wrong = edit(model, "T {", "Wrong {");
    require(!reg.encode_tail("Rows", wrong, {}, changed, error) && changed == expected, "encoded wrong schema root");
}

void invalid_keys() {
    CodecRegistry reg;
    std::string error;
    for (const std::string kind : {"ByteProperty", "NameProperty", "StrProperty", "PackageIndex", "FloatProperty"}) {
        require(reg.load_schema_text(kind + " : CodecSchema { TargetClass = \"" + kind + "\", "
            "X : CodecField { Wire = .MapProperty, Key { Wire = ." + kind + " }, Value { Wire = .ByteProperty } }, "
            "Y : CodecField { Wire = .ByteProperty } }", error), error);
    }
    auto reject = [&](std::string_view kind, const Bytes& bytes, CodecVersionContext ctx = {}) {
        Model model;
        Bytes output{42};
        require(!reg.decode_tail(kind, bytes, ctx, model, error), "decoded invalid key " + std::string(kind));
        require(!reg.rewrite_tail(kind, bytes, model, ctx, output, error) && output == Bytes{42}, "reused invalid map");
    };
    reject("ByteProperty", {2,0,0,0, 1,2, 1,3, 8});
    reject("PackageIndex", {2,0,0,0, 0,0,0,0,2, 0,0,0,0,3, 8});
    reject("StrProperty", {2,0,0,0, 2,0,0,0,'A',0,2, 254,255,255,255,'A',0,0,0,3, 8});
    reject("FloatProperty", {2,0,0,0, 0,0,0,0,2, 0,0,0,128,3, 8});
    PackageData pkg;
    pkg.names = {"None", "Key", "KEY"};
    CodecVersionContext ctx;
    ctx.package = &pkg;
    const Bytes negative{1,0,0,0, 1,0,0,0,255,255,255,255,2, 8};
    reject("NameProperty", negative);
    reject("NameProperty", negative, ctx);
    reject("NameProperty", {1,0,0,0, 0,0,0,128,0,0,0,0,2, 8});
    reject("NameProperty", {1,0,0,0, 3,0,0,0,0,0,0,0,2, 8}, ctx);
    Bytes numbered{2,0,0,0, 1,0,0,0,0,0,0,0,2, 2,0,0,0,0,0,0,0,3, 8};
    reject("NameProperty", numbered, ctx);
    numbered[17] = 1;
    Model valid;
    require(reg.decode_tail("NameProperty", numbered, ctx, valid, error), error);
    Bytes result;
    require(reg.encode_tail("NameProperty", valid, ctx, result, error) && result == numbered, error);
    auto collide = edit(valid, "num = 1", "num = 0");
    require(!reg.encode_tail("NameProperty", collide, ctx, result, error) && result == numbered, "accepted name alias");
}

void validation() {
    CodecRegistry reg;
    std::string error;
    require(reg.load_schema_text("package /p\nN : CodecAtom { Wire = .IntProperty }", error), error);
    require(reg.load_schema_text(R"(package /p
        Test : CodecSchema { TargetClass = "Local", X : CodecField { Wire = .ArrayProperty, Element = N } })", error), error);
    auto reject = [&](const std::string& source, std::string_view reason) {
        const bool loaded = reg.load_schema_text("package /p\n" + source, error);
        require(!loaded && error.find(reason) != error.npos, "expected " + std::string(reason) + ": " + error);
    };
    reject("N : CodecAtom { Wire = .Bool32 }", "duplicate CodecAtom");
    reject("Test : CodecAtom { Wire = .UInt32Property }", "conflicting CodecAtom");
    reject("B : CodecSchema { TargetClass = \"B\", X : CodecField { Layout = Test } }", "unresolved");
    reject("A : CodecAtom { Wire = .ArrayProperty, Element : Unknown { Wire = .IntProperty } }", "Element");
    reject("A : CodecAtom { Wire = .Record, Members : Unknown { Count = N } }", "Members");
    reject("A : CodecAtom { Wire = .ArrayProperty, Element = Unknown }", "unresolved");
    reject("A : CodecAtom { Wire = .ArrayProperty, Element = B }\nB : CodecAtom { Wire = .Record, Members { X = A } }", "cycle");
    reject("A : CodecAtom { Wire = .ArrayProperty, Element = N }\nB : CodecAtom { Wire = .MapProperty, Key = A, Value = N }", "scalar");
    reject("A : CodecAtom { Wire = .Record, Members {} }", "Members");
    reject("A : CodecAtom { Wire = .Custom, CustomOp = test }", "unsupported");
    reject("A : CodecAtom { Wire = .ByteProperty, When { MinUE5 = 1 } }", "unexpected");
    reject("A : CodecAtom { Wire = .ByteProperty, PlanWritable = true }", "unexpected");
    for (const std::string body : {"Layout = N, Wire = .IntProperty", "Layout = N, CustomOp = Test", "Layout = .N",
                                   "Layout = \"N\"", "Layout = /foreign/N", "Layout = N, Element = N",
                                   "Layout = N, PlanWritable = 1", "Layout = N, PlanWritable = \"true\"",
                                   "Layout = N, When : Unknown { MinUE5 = 5 }", "Layout = N, When { AnyFlags = 2, NoFlags = 3 }",
                                   "Layout = N, When { Custom = Test, MinCustom = 1, BeforeCustom = 1 }"})
        reject("Bad : CodecSchema { TargetClass = \"Bad\", X : CodecField { " + body + " } }", "Bad.X");
    std::string deep, wide, prev = "N";
    for (int i = 0; i < 9; ++i) {
        auto name = "A" + std::to_string(i);
        deep += name + " : CodecAtom { Wire = .ArrayProperty, Element = " + prev + " }\n";
        if (i < 8) wide += name + " : CodecAtom { Wire = .Record, Members { A = " + prev + ", B = " + prev +
            ", C = " + prev + ", D = " + prev + " } }\n";
        prev = name;
    }
    reject(deep, "nesting");
    reject(wide, "node limit");
    require(reg.registered_classes() == std::vector<std::string>{"Local"}, "failed batch leaked");
}
}  // namespace

int main() {
    try {
        validation();
        directories();
        nested_strings();
        invalid_keys();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
