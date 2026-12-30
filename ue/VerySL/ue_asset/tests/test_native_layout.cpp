#include "vsl/ext/ue_asset/native_layout.hpp"
#include "vsl/ext/ue_asset/package.hpp"
#include "vsl/ext/ue_asset/ue_extension.hpp"
#include "vsl/text/parser.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

using namespace vsl;
using namespace vsl::ext::ue_asset;

static void check(bool ok, const std::string& why) {
    if (!ok) throw std::runtime_error(why);
}

namespace fs = std::filesystem;

struct LayoutFixtures {
    fs::path dir = fs::temp_directory_path() / ("vsl-layout-" + std::to_string(std::random_device{}()));
    LayoutFixtures() { check(fs::create_directory(dir), "create layout fixture directory"); }
    ~LayoutFixtures() { std::error_code ec; fs::remove_all(dir, ec); }
    std::string write(const char* name, const std::string& source) const {
        const auto path = dir / name;
        std::ofstream stream(path);
        check(bool(stream << source), "write layout fixture");
        return path.string();
    }
};

static void test_layers() {
    LayoutFixtures fixtures;
    const auto base = fixtures.write("base.vsl", R"(S : UEReflection {
        Version = 3, Engine = "5.8", Types = [
            { Path = "/Script/Test.Base", Kind = "Class" }
            { Path = "/Script/Test.Child", Kind = "Class" }
        ]
    })");
    const auto engine = fixtures.write("layout.vsl", R"(S : UEReflection {
        Version = 4, Engine = "5.8", NativeLayouts = [
            { Struct = "A", Size = 4, Fields = [{ Name = "Old", Wire = "i32", Offset = 0, Width = 4 }] }
            { Struct = "B", Size = 1, Fields = [{ Name = "Base", Wire = "u8", Offset = 0, Width = 1 }] }
        ]
    })");
    const auto fork = fixtures.write("fork.vsl", R"(S : UEReflection {
        NativeLayouts = [{ Struct = "A", Size = 1, Fields = [{ Name = "Fork", Wire = "u8", Offset = 0, Width = 1 }] }]
    })");
    const auto project = fixtures.write("project.vsl", R"(S : UEReflection {
        Types = [{ Path = "/Script/Test.Child", Kind = "Class", Super = "/Script/Test.Base" }]
        NativeLayouts = [{ Struct = "A", Size = 1, Fields = [{ Name = "Project", Wire = "u8", Offset = 0, Width = 1 }] }]
    })");
    const auto mismatch = fixtures.write("wrong.vsl", R"(S : UEReflection { Engine = "5.7", Types = [] })");
    const auto bad = fixtures.write("bad.vsl", R"(S : UEReflection { NativeLayouts = [{ Struct = "A" }] })");
    const BootstrapLayers files{{base, engine}, {fork}, {project}};
    const BootstrapLayers duplicate{{base, engine, fork}, {}, {}};
    const BootstrapLayers incompatible{{base, engine}, {mismatch}, {}};
    std::string error, out;
    const std::vector<u8> byte{7};
    auto expect = [&](const NativeLayoutRegistry& registry, const std::string& field) {
        check(registry.size() == 2, "missing inherited layout");
        check(registry.decode("B", byte, out, error) && out == "{ Base = 7 }", "inherited layout");
        check(registry.decode("A", byte, out, error) && out == "{ " + field + " = 7 }", "layout override");
    };
    NativeLayoutRegistry layouts;
    check(layouts.load_files({{base, engine}, {fork}, {}}, error), error);
    check(!layouts.load_files(duplicate, error) && !error.empty(), "duplicate layout accepted");
    check(!layouts.load_files(incompatible, error) && !error.empty(), "different engines accepted");
    expect(layouts, "Fork");
    UeAssetExtension extension("");
    check(extension.codecs().load_schema_text(R"(Base : CodecSchema {
        TargetClass = "/Script/Test.Base"
        Value : CodecField { Wire = .IntProperty }
    })", error), error);
    check(extension.load_files(files, error), error);
    check(!extension.load_files({{base}, {}, {bad}}, error), "malformed layout accepted");
    check(!extension.load_files(duplicate, error), "duplicate accepted by extension");
    check(!extension.load_files(incompatible, error), "engine mismatch accepted by extension");
    expect(extension.layouts(), "Project");
    check(extension.reflection().is_a("Child", "Base") && extension.codecs().find_for_class("/Script/Test.Child"),
          "failed load replaced reflection or codec resolver");
    check(extension.load_files({{base}, {}, {}}, error), error);
    check(!extension.layouts().size() && !extension.codecs().find_for_class("/Script/Test.Child"), "stale layout or resolver");
}

static void test_write(const NativeLayoutRegistry& layouts, const std::vector<u8>& data, const std::string& value) {
    constexpr auto path = "/Script/Test.Sample";
    std::string error, decoded;
    std::vector<u8> result;
    check(layouts.byte_size(path) == data.size() && !layouts.byte_size("Sample"), "layout size lookup");
    check(layouts.encode(path, value, result, error) && result == data, "roundtrip: " + error);
    check(!layouts.encode("Sample", value, result, error), "accepted short path");
    check(!layouts.encode(path, "{ A = 0 }", result, error), "partial independent encoding");
    check(!layouts.rewrite(path, {}, value, result, error), "accepted missing original");
    check(!layouts.rewrite(path, std::vector<u8>(38), value, result, error), "accepted longer original");
    for (const auto* bad : {
        "{}", "[]", "{ Point = {} }", "{ Point = 1 }", "{ Point = { Z = 0.0 } }", "{ Point.X = 1.0 }",
        "{ A = 1, A = 2 }", "{ A = 1, Unknown = 2 }", "{ A = 1 }\nExtra = 2", "{ A = 1.0 }",
        "{ A = 2147483648 }", "{ A = -2147483649 }", "{ B = -1 }", "{ B = 4294967296 }",
        "{ C = 9223372036854775808 }", "{ D = -1 }", "{ D = 256 }", "{ E = 1 }",
        R"({ E = "18446744073709551616" })", R"({ E = "-1" })", R"({ E = "1x" })",
        "{ Point = { Y = 3.5e38 } }", "{ Point = { Y = 1e-60 } }", "{ Point = { X = 1e400 } }",
        "{ Point = { X = nan } }", "{ Point = { Y = 42 } }", "{ Point = { X = 1e-500 } }",
        "{ D = -0xffffffffffffffff }"}) {
        check(!layouts.rewrite(path, data, bad, result, error) && result == data && !error.empty(), bad);
    }
    check(layouts.rewrite(path, result, R"({ Point = { Y = "-0.0" }, D = 3 })", result, error), error);
    auto expected = data;
    expected[11] = 0x80;
    expected[28] = 3;
    check(result == expected, "rewrite changed unrelated bytes");
    check(layouts.decode(path, expected, decoded, error) && layouts.encode(path, decoded, result, error) &&
          result == expected, "negative zero roundtrip");
    check(layouts.rewrite(path, result, "{ Point = { Y = 0.0 } }", result, error) && result[11] == 0,
          "positive zero did not clear the sign bit");
    check(layouts.rewrite(path, result, "{ Point = { Y = -0.0 } }", result, error) && result == expected,
          "negative zero literal lost its sign bit");
    expected[8] = expected[9] = 0xff;
    expected[10] = expected[11] = 0x7f;
    check(layouts.decode(path, expected, decoded, error) && layouts.encode(path, decoded, result, error) &&
          result == expected, "maximum finite f32 roundtrip");
    check(layouts.rewrite(path, data, "{ A = -2147483648, C = -9223372036854775808 }", result, error) &&
          result[12] == 0 && result[15] == 128 && result[20] == 0 && result[27] == 128, "signed minima");
}

static void test_gap() {
    auto parsed = text::parse_text(R"(S : UEReflection { NativeLayouts = [ { Struct = "Sparse", Size = 4, Fields = [
        { Name = "A", Wire = "u8", Offset = 0, Width = 1 }
        { Name = "B", Wire = "u8", Offset = 3, Width = 1 }
    ] } ] })");
    NativeLayoutRegistry layouts;
    std::string error;
    check(!parsed.diags.has_errors() && layouts.load_snapshot(parsed.model, error), error);
    std::vector<u8> bytes{0, 10, 20, 30};
    check(!layouts.encode("Sparse", "{ A = 1, B = 2 }", bytes, error) && !layouts.make_hook("Sparse").encode_value,
          "independent encoding invented missing bytes");
    check(layouts.rewrite("Sparse", bytes, "{ B = 9 }", bytes, error) && bytes == std::vector<u8>{0, 10, 20, 9},
          "rewrite lost padding");
    parsed = text::parse_text(R"(S : UEReflection { NativeLayouts = [ { Struct = "Huge", Size = 4294967295,
        Fields = [{ Name = "A", Wire = "u8", Offset = 0, Width = 1 }] } ] })");
    check(!parsed.diags.has_errors() && layouts.load_snapshot(parsed.model, error) &&
          !layouts.encode("Huge", "{ A = 1 }", bytes, error), "allocated sparse untrusted layout");
}

static void test_snapshot_values(const NativeLayoutRegistry& layouts, const Model& m) {
    auto member = [&](u32 row, std::string_view key) {
        for (auto id : m.container_entries(m.body_container_of(row))) {
            if (m.ref_simple_name(m.entries[id].head) == key) return id;
        }
        throw std::runtime_error("missing snapshot member");
    };
    auto text = [&](u32 row, std::string_view key) {
        return m.str(static_cast<u32>(m.values[m.value_of_entry(member(row, key))].payload));
    };
    std::string value, error;
    std::vector<u8> result;
    const auto table = member(m.root_entries.front(), "NativeLayouts");
    const auto rows = m.container_entries(m.body_container_of(table));
    check(rows.size() == layouts.size(), "not all layouts exercised");
    size_t checked = 0;
    for (auto row : rows) {
        const auto path = std::string(text(row, "Struct"));
        std::vector<u8> data(layouts.byte_size(path));
        for (size_t i = 0; i < data.size(); ++i) data[i] = static_cast<u8>((i * 37) % 124 + 1);
        check(layouts.decode(path, data, value, error), path + " decode");
        check(layouts.encode(path, value, result, error) && result == data, path + " encode");
        check(layouts.rewrite(path, data, value, result, error) && result == data, path + " rewrite");
        for (auto field : m.container_entries(m.body_container_of(member(row, "Fields")))) {
            auto name = text(field, "Name");
            const auto wire = text(field, "Wire");
            std::string patch = wire == "u64" ? "\"0\"" : wire.starts_with('f') ? "0.0" : "0";
            for (;;) {
                const auto dot = name.rfind('.');
                patch = "{ " + std::string(dot == name.npos ? name : name.substr(dot + 1)) + " = " + patch + " }";
                if (dot == name.npos) break;
                name = name.substr(0, dot);
            }
            const auto offset = m.values[m.value_of_entry(member(field, "Offset"))].payload;
            const auto width = m.values[m.value_of_entry(member(field, "Width"))].payload;
            auto expected = data;
            std::fill_n(expected.begin() + offset, width, 0);
            check(layouts.rewrite(path, data, patch, result, error) && result == expected, path + " " + patch);
            ++checked;
        }
    }
    std::cout << checked << " single-field rewrites verified\n";
}

int main(int argc, char** argv) try {
    test_layers();
    test_gap();
    NativeLayoutRegistry layouts;
    std::string error, out;
    auto load = [&](const std::string& source) {
        auto parsed = text::parse_text(source);
        check(!parsed.diags.has_errors(), "invalid snapshot syntax");
        return layouts.load_snapshot(parsed.model, error);
    };
    const std::string snapshot = R"(
Snapshot : UEReflection {
  NativeLayouts = [ { Struct = "/Script/Test.Sample", Size = 37, Fields = [
    { Name = "Point.X", Wire = "f64", Offset = 0, Width = 8 }
    { Name = "Point.Y", Wire = "f32", Offset = 8, Width = 4 }
    { Name = "A", Wire = "i32", Offset = 12, Width = 4 }
    { Name = "B", Wire = "u32", Offset = 16, Width = 4 }
    { Name = "C", Wire = "i64", Offset = 20, Width = 8 }
    { Name = "D", Wire = "u8", Offset = 28, Width = 1 }
    { Name = "E", Wire = "u64", Offset = 29, Width = 8 }
  ] } ]
})";
    check(load(snapshot), error);
    auto reject = [&](std::string from, std::string to) {
        auto bad = snapshot;
        bad.replace(bad.find(from), from.size(), to);
        check(!load(bad) && layouts.size() == 1, "invalid layout accepted or old layouts lost");
    };
    reject("Size = 37", "Size = 36");
    reject("Width = 8", "Width = 4");
    reject("Offset = 8", "Offset = 4");
    reject("Point.X", "Point.Y");
    reject("Point.X", "Point");
    reject("f64", "unknown");
    reject("Offset = 0", "Offset = -1");
    constexpr auto path = "/Script/Test.Sample";
    std::vector<u8> data(37, 255);
    std::fill_n(data.begin(), 10, 0);
    data[6] = 0xf8; data[7] = 0x3f;
    data[10] = 0; data[11] = 0xc0;
    check(layouts.decode(path, data, out, error), error);
    check(out == "{ A = -1, B = 4294967295, C = -1, D = 255, E = \"18446744073709551615\", Point = { X = 1.5, Y = -2.0 } }", out);
    test_write(layouts, data, out);
    check(!layouts.decode(path, {}, out, error), "truncated layout accepted");
    check(!layouts.decode("Unknown", data, out, error), "unknown layout accepted");
    CodecRegistry codecs;
    codecs.register_custom_hook("test.sample", layouts.make_hook(path));
    codecs.set_super_resolver([](std::string_view key) -> std::string {
        if (key == "/Script/Test.Child") return "/Script/Test.Base";
        if (key == "Cycle") return "Cycle";
        return {};
    });
    check(codecs.load_schema_text(R"(
Base : CodecSchema {
  TargetClass = "/Script/Test.Base"
  Prefix = "None"
  Sample : CodecField { Wire = .Custom, CustomOp = "test.sample" }
})", error), error);
    constexpr auto child = "/Script/Test.Child";
    check(!codecs.find_for_class("Cycle"), "cycle did not stop");
    Model decoded;
    check(codecs.decode_tail(child, data, {}, decoded, error), error);
    PackageData pkg;
    pkg.imports.resize(2);
    pkg.imports[0].object_name = "Child";
    pkg.imports[0].outer_index = -2;
    pkg.imports[1].object_name = "/Script/Test";
    ExportEntry exp{};
    exp.class_index = -1;
    auto tail = codecs.read_export_tail(pkg, exp, data);
    check(tail.status == TailReadResult::Status::Decoded && tail.asset_fields_vsl.find("Sample = " + out) != std::string::npos,
          "structured output not visible: " + tail.error);
    std::vector<u8> encoded;
    check(codecs.encode_tail(child, decoded, {}, encoded, error) && encoded == data, "layout hook encode");
    check(codecs.rewrite_tail(child, data, decoded, {}, encoded, error) && encoded == data, "layout hook rewrite");
    auto custom = layouts.make_hook(path);
    custom.encode_value = [](const Model& m, u32 id, const CodecVersionContext&, std::vector<u8>& bytes) {
        if (m.values[id].kind != ValueKind::Container) return false;
        bytes.push_back(static_cast<u8>(m.container_entries(static_cast<u32>(m.values[id].payload)).size()));
        return true;
    };
    codecs.register_custom_hook("test.sample", custom);
    check(codecs.encode_tail(child, decoded, {}, encoded, error) && encoded == std::vector<u8>{6},
          "structured value did not reach encoder");
    CodecCustomHook invalid;
    invalid.decode_vsl = [](auto bytes, size_t& p, const auto&, std::string& value) {
        p = bytes.size(); value = "{}\nOther = 0"; return true;
    };
    codecs.register_custom_hook("test.sample", invalid);
    check(!codecs.decode_tail(child, data, {}, decoded, error), "accepted multiple values");
    check(codecs.load_schema_text(R"(
Child : CodecSchema {
  TargetClass = "/Script/Test.Child"
  Number : CodecField { Wire = .IntProperty }
})", error), error);
    check(codecs.find_for_class(child)->name == "Child", "derived codec did not take precedence");
    for (int index = 1; index < argc; ++index) {
        std::ifstream input(argv[index]);
        check(input.good(), "snapshot unavailable");
        auto parsed = text::parse_text(std::string(std::istreambuf_iterator<char>(input), {}));
        check(!parsed.diags.has_errors() && layouts.load_snapshot(parsed.model, error), error);
        check(layouts.size() > 0, "no native layouts");
        test_snapshot_values(layouts, parsed.model);
        if (layouts.make_hook("/Script/CoreUObject.Vector").decode_vsl) {
            std::vector<u8> vector(24);
            vector[6] = 0xf0; vector[7] = 0x3f;
            check(layouts.decode("/Script/CoreUObject.Vector", vector, out, error), error);
            check(out == "{ X = 1.0, Y = 0.0, Z = 0.0 }", out);
        }
        if (layouts.make_hook("/Script/Engine.RichCurveKey").decode_vsl) {
            std::vector<u8> key(27);
            key[5] = 0xc0; key[6] = 0x3f;
            check(layouts.decode("/Script/Engine.RichCurveKey", key, out, error), error);
            check(out.find("Time = 1.5") != std::string::npos, out);
        }
        if (layouts.make_hook("/Script/CoreUObject.Box").decode_vsl) {
            std::vector<u8> box(49);
            box[6] = 0xf0; box[7] = 0xbf; box[39] = 0x40; box[48] = 1;
            check(layouts.decode("/Script/CoreUObject.Box", box, out, error), error);
            check(out == "{ IsValid = 1, Max = { X = 0.0, Y = 2.0, Z = 0.0 }, Min = { X = -1.0, Y = 0.0, Z = 0.0 } }", out);
        }
        if (layouts.make_hook("/Script/CoreUObject.Guid").decode_vsl) {
            std::vector<u8> guid(16);
            guid[3] = 0x80;
            check(layouts.decode("/Script/CoreUObject.Guid", guid, out, error), error);
            check(out == "{ A = 2147483648, B = 0, C = 0, D = 0 }", out);
        }
        std::cout << layouts.size() << " native layouts roundtripped\n";
    }
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
