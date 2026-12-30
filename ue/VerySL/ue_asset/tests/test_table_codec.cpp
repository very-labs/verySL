#include "vsl/ext/ue_asset/table_codec.hpp"
#include "vsl/ext/ue_asset/apply_plan.hpp"
#include "vsl/ext/ue_asset/data_block.hpp"
#include "vsl/text/parser.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <span>
#include <string>
#include <utility>
#include <vector>

using namespace vsl;
using namespace vsl::ext::ue_asset;

namespace {
std::string error;

void check(bool ok, const char* label) {
    if (!ok) {
        std::cerr << label << ": " << error << '\n';
        std::exit(1);
    }
    error.clear();
}

Model value(const std::string& vsl) {
    auto parsed = text::parse_text("Value = " + vsl + "\n");
    check(!parsed.diags.has_errors(), "parse projected value");
    return std::move(parsed.model);
}

u32 root(const Model& m) { return m.value_of_entry(m.root_entries.at(0)); }

void test_table(const CodecRegistry& registry, i32 version) {
    PackageData pkg;
    pkg.summary.ue5_version = version;
    pkg.names = {"None", "RowStruct", "ObjectProperty", "First", "Second", "Label", "StrProperty", "Third"};
    pkg.imports.resize(3);
    pkg.imports[0].object_name = "/Script/Engine";
    pkg.imports[1].object_name = "DataTable";
    pkg.imports[1].outer_index = -1;
    pkg.imports[2].object_name = "SampleRow";
    pkg.imports[2].class_name = "ScriptStruct";
    ExportEntry e;
    e.class_index = -2;
    PropertyWriteSpec spec;
    spec.name = "RowStruct";
    spec.type_nodes = {{"ObjectProperty", 0}};
    spec.payload = encode_object_property_bytes(-3);
    check(encode_struct_property_payload(pkg, {&spec, 1}, e.raw_tail, error), "encode table tags");
    if (version >= 1011) e.raw_tail.insert(e.raw_tail.begin(), 0);
    e.script_end_offset = e.raw_tail.size();
    e.raw_tail.insert(e.raw_tail.end(), {0,0,0,0, 2,0,0,0});
    spec.name = "Label";
    spec.type_nodes = {{"StrProperty", 0}};
    spec.payload = encode_fstring_bytes("before");
    std::vector<u8> row;
    check(encode_struct_property_payload(pkg, {&spec, 1}, row, error), "encode table cells");
    for (u8 idx : {3, 4}) {
        e.raw_tail.insert(e.raw_tail.end(), {idx,0,0,0, 0,0,0,0});
        e.raw_tail.insert(e.raw_tail.end(), row.begin(), row.end());
    }
    DataTablePage page;
    check(read_data_table_page(pkg, e, 1, 1, page, error) && page.total_rows == 2 && page.rows.size() == 1 &&
          page.rows[0].name == "Second" && page.row_struct_name == "SampleRow", "bounded page");
    auto replacement = value("\"a longer label\"");
    DataTableEdit edit{1, 4, 0, "Label", 0, root(replacement)};
    auto changed = e;
    check(rewrite_data_table_row(pkg, e, edit, replacement, changed.raw_tail, error), "replace table cell");
    check(read_data_table_page(pkg, changed, 0, 2, page, error) && page.rows.size() == 2 &&
          page.rows[0].cells.props[0].raw_value == spec.payload &&
          page.rows[1].cells.props[0].vsl_value == "\"a longer label\"", "re-read changed row");
    const auto a = std::span<const u8>(e.raw_tail).subspan(e.script_end_offset + 4);
    const auto b = std::span<const u8>(changed.raw_tail).subspan(e.script_end_offset + 4);
    const CodecVersionContext ctx{522, version, 0, -8, nullptr, &pkg};
    Model target;
    std::vector<u8> bytes;
    const auto type = "/Script/Engine.DataTable";
    check(registry.decode_tail(type, b, ctx, target, error) && registry.rewrite_tail(type, a, target, ctx, bytes, error) &&
          std::ranges::equal(bytes, b), "table hook rewrites changed cell only");
    check(!registry.decode_tail(type, a.first(a.size() - 1), ctx, target, error), "reject truncated row");
    edit.column.clear();
    auto rename = value("\"Third\"");
    edit.value_id = root(rename);
    check(rewrite_data_table_row(pkg, e, edit, rename, changed.raw_tail, error) &&
          read_data_table_page(pkg, changed, 1, 1, page, error) && page.rows[0].name == "Third", "rename existing row");
    auto duplicate = value("\"First\"");
    edit.value_id = root(duplicate);
    bytes = {42};
    check(!rewrite_data_table_row(pkg, e, edit, duplicate, bytes, error) && bytes == std::vector<u8>{42}, "reject duplicate name");
    edit.expected_name_index = 7;
    check(!rewrite_data_table_row(pkg, e, edit, rename, bytes, error), "reject stale row identity");
    if (version == 1012) {
        auto large = value("\"" + std::string(1024 * 1024, 'x') + "\"");
        edit = {0, 3, 0, "Label", 0, root(large)};
        check(rewrite_data_table_row(pkg, e, edit, large, changed.raw_tail, error), "grow table above summary threshold");
        check(read_data_table_page(pkg, changed, 1, 1, page, error) && page.rows.size() == 1 &&
              page.rows[0].cells.props[0].raw_value == spec.payload, "read second row beyond large first row");
        const auto tail = std::span<const u8>(changed.raw_tail).subspan(e.script_end_offset);
        auto summary = registry.read_export_tail(pkg, changed, tail);
        check(summary.status == TailReadResult::Status::Decoded && summary.fields_vsl.find("ReadOnlySummary = true") != std::string::npos &&
              !registry.rewrite_tail(type, tail.subspan(4), target, ctx, bytes, error), "large table summary is read-only");
    }
}

std::vector<u8> table_fixture() {
    PackageData pkg;
    pkg.summary.ue5_version = 1018;
    pkg.names = {"None", "RowStruct", "ObjectProperty", "Pair", "Other", "Name", "NameProperty", "MirroredName",
                 "MirrorEntryType", "ByteProperty", "EMirrorRowType", "EMirrorRowType::Bone", "bEnabled", "BoolProperty",
                 "Left", "Right", "/Script/CoreUObject", "Package", "/Script/Engine", "Class", "DataTable", "ScriptStruct",
                 "MirrorTableRow", "Sample"};
    PropertyWriteSpec row_struct;
    row_struct.name = "RowStruct";
    row_struct.type_nodes = {{"ObjectProperty", 0}};
    row_struct.payload = encode_object_property_bytes(-3);
    std::vector<u8> body;
    check(encode_struct_property_payload(pkg, {&row_struct, 1}, body, error), "table fixture tags");
    body.insert(body.begin(), 0);
    const auto script_end = body.size();
    body.insert(body.end(), {0,0,0,0, 2,0,0,0});
    std::array<PropertyWriteSpec, 4> cells;
    cells[0].name = "Name";
    cells[0].type_nodes = {{"NameProperty", 0}};
    cells[1].name = "MirroredName";
    cells[1].type_nodes = cells[0].type_nodes;
    cells[2].name = "MirrorEntryType";
    cells[2].type_nodes = {{"ByteProperty", 1}, {"EMirrorRowType", 1}, {"/Script/Engine", 0}};
    cells[3].name = "bEnabled";
    cells[3].type_nodes = {{"BoolProperty", 0}};
    cells[3].bool_val = true;
    check(encode_fname_bytes(pkg, "Left", cells[0].payload, error) && encode_fname_bytes(pkg, "Right", cells[1].payload, error) &&
          encode_fname_bytes(pkg, "EMirrorRowType::Bone", cells[2].payload, error), "table fixture names");
    for (u8 idx : {3, 4}) {
        body.insert(body.end(), {idx,0,0,0, 0,0,0,0});
        std::vector<u8> row;
        check(encode_struct_property_payload(pkg, std::span(cells).first(idx == 3 ? 3 : 4), row, error), "table fixture cells");
        body.insert(body.end(), row.begin(), row.end());
    }

    std::vector<u8> b;
    auto patch = [&](size_t at, u32 v) {
        for (unsigned j = 0; j < 4; ++j) b.at(at + j) = static_cast<u8>(v >> (8 * j));
    };
    auto word = [&](u32 v) { const auto pos = b.size(); b.resize(pos + 4); patch(pos, v); return pos; };
    auto zero = [&](size_t n) { b.resize(b.size() + n); };
    auto str = [&](const std::string& s) { auto raw = encode_fstring_bytes(s); b.insert(b.end(), raw.begin(), raw.end()); };
    auto name = [&](u32 idx) { word(idx); word(0); };
    word(kUePackageMagic); word(-8); word(864); word(522); word(1018); word(0);
    zero(20);
    const auto header = word(0);
    word(0); str("/Game/Sample"); word(0); word(pkg.names.size());
    const auto names = word(0);
    zero(20); word(1);
    const auto exports = word(0);
    word(3);
    const auto imports = word(0);
    zero(16 + 8 + 8 + 8 + 8 + 16 + 4);
    zero(28 + 20);
    const auto bulk = word(0);
    word(0); zero(16); word(pkg.names.size());
    word(-1); word(-1); word(-1); word(-1);
    patch(names, b.size());
    for (const auto& n : pkg.names) { str(n); word(0); }
    patch(imports, b.size());
    auto imported = [&](u32 cls, i32 outer, u32 obj) { name(16); name(cls); word(outer); name(obj); name(0); word(0); };
    imported(17, 0, 18); imported(19, -1, 20); imported(21, -1, 22);
    patch(exports, b.size());
    word(-2); zero(12); name(23); word(0); word(body.size()); word(0);
    const auto serial = word(0);
    word(0); zero(12 + 20 + 20 + 8); word(script_end); word(0);
    patch(header, b.size()); patch(serial, b.size());
    b.insert(b.end(), body.begin(), body.end());
    patch(bulk, b.size());
    RealPackageLayout layout;
    check(inspect_real_package_layout(b, layout, error) && update_package_saved_hash(b, layout), "table fixture saved hash");
    return b;
}

void test_offline(const std::vector<u8>& bytes) {
    PackageData pkg;
    check(read_ue_uasset(bytes, pkg, error), "read baseline");
    const auto asset = pkg.summary.folder_name.substr(pkg.summary.folder_name.rfind('/') + 1);
    const auto index = std::ranges::find(pkg.exports, asset, &ExportEntry::object_name) - pkg.exports.begin();
    auto compile = [&](const std::string& steps, const std::string& body) {
        const auto text = "package " + pkg.summary.folder_name + "\n"
            "Edit : UEApply { Class = /Script/Engine.DataTable, RowStruct = /Script/Engine.MirrorTableRow, Steps = [" + steps + "] }\n" + body + "\n";
        auto parsed = text::parse_text(text);
        ApplyPlan plan;
        check(!parsed.diags.has_errors() && compile_apply_plan(parsed.model, bytes, false, plan, error), "compile row plan");
        return plan;
    };
    auto plan = compile("Update, Drop, Add", R"(
Update : Row { Name = "Pair", Value = { MirroredName = "None", bEnabled = false } }
Drop : RemoveRow { Name = "Other" }
Label = "Fresh_3"
Add : Row { Name = "Added_0", Value = { Name = ${Label}, MirroredName = "NewSide", MirrorEntryType = "EMirrorRowType::Bone", bEnabled = true } }
)");
    std::vector<u8> out;
    check(rewrite_data_table_rows(bytes, plan, out, error), "offline replace, remove and insert");
    PackageData after;
    DataTablePage page;
    check(read_ue_uasset(out, after, error) && read_data_table_page(after, after.exports.at(index), 0, 3, page, error) &&
          page.total_rows == 2 && page.rows[0].name == "Pair" && page.rows[1].name == "Added_0" &&
          page.rows[1].name_number == 1, "verify row identity and order");
    auto cell = [&](size_t index, const char* key) {
        for (const auto& p : page.rows.at(index).cells.props) if (p.name == key) return p.vsl_value;
        return std::string{};
    };
    check(cell(0, "Name") == "\"Left\"" && cell(0, "MirroredName") == "\"None\"" && cell(0, "bEnabled") == "false" &&
          cell(1, "Name") == "\"Fresh_3\"" && cell(1, "MirroredName") == "\"NewSide\"" && cell(1, "bEnabled") == "true" &&
          cell(0, "MirrorEntryType") == cell(1, "MirrorEntryType"), "verify changed and retained cells");
    const auto good = out;
    auto reject = [&](const ApplyPlan& invalid) {
        check(!rewrite_data_table_rows(bytes, invalid, out, error) && !error.empty() && out == good, "atomic rejection");
    };
    reject(compile("One, Two", "One : RemoveRow { Name = \"Pair\" }\nTwo : RemoveRow { Name = \"pair\" }"));
    for (const auto body : {"RemoveRow { Name = \"Missing\" }", "Row { Name = \"None\", Value = { Name = \"X\" } }",
             "Row { Name = \"New\", Value = { Name = \"X\" } }", "Row { Name = \"Pair\", Value = { Name = 1 } }",
             "Row { Name = \"Pair\", Value = { bEnabled = 1 } }", "Row { Name = \"Pair\", Value = { Missing = true } }",
             "Row { Name = \"Pair\", Value = { MirrorEntryType = \"Invalid\" } }", "Row { Name = \"Pair\", Value = [1] }"})
        reject(compile("One", std::string("One : ") + body));
    plan.row_struct = "/Script/Engine.Unknown";
    reject(plan);
    plan.row_struct.clear();
    plan.source_blake3 = "stale";
    reject(plan);
    auto remove = compile("One, Two", "One : RemoveRow { Name = \"Pair\" }\nTwo : RemoveRow { Name = \"Other\" }");
    check(rewrite_data_table_rows(bytes, remove, out, error) && read_ue_uasset(out, after, error) &&
          read_data_table_page(after, after.exports.at(index), 0, 1, page, error) && !page.total_rows, "remove all rows");
}

void test_curve(i32 version) {
    PackageData pkg;
    pkg.summary.ue5_version = version;
    pkg.names = {"None", "Keys", "StructProperty", "RichCurveKey"};
    TaggedProperty keys;
    keys.name = "Keys";
    keys.type_nodes = {{"ArrayProperty", 1}, {"StructProperty", 1}, {"RichCurveKey", 0}};
    keys.raw_value = {1,0,0,0};
    std::vector<u8> body(27);
    body[0] = 2;
    body.back() = 0x80;
    if (version < 1012) {
        keys.type_nodes.resize(2);
        PropertyWriteSpec inner;
        inner.name = "Keys";
        inner.type_nodes = {{"StructProperty", 1}, {"RichCurveKey", 0}};
        inner.payload = body;
        check(encode_tagged_property(pkg, inner, body, error), "legacy key array header");
    }
    keys.raw_value.insert(keys.raw_value.end(), body.begin(), body.end());
    std::string projected;
    std::vector<u8> bytes;
    check(decode_curve_keys(pkg, keys, projected), "decode curve");
    auto before = value(projected);
    check(encode_curve_keys(pkg, keys, before, root(before), bytes) && bytes == keys.raw_value, "lossless curve");
    auto changed = projected;
    const auto zero = changed.find("\"-0.0\"");
    check(zero != changed.npos, "signed curve key");
    auto tangent = value(changed.replace(zero, 6, "1.5"));
    auto edited = keys;
    check(encode_curve_keys(pkg, keys, tangent, root(tangent), edited.raw_value) && edited.raw_value != keys.raw_value &&
          encode_curve_keys(pkg, edited, before, root(before), bytes) && bytes == keys.raw_value, "restore negative tangent weight");
    projected.replace(projected.find("Value = 0.0"), 11, "Value = 2.5");
    auto after = value(projected);
    check(encode_curve_keys(pkg, keys, after, root(after), bytes) && bytes != keys.raw_value && bytes.back() == 0x80,
          "modify key value without normalizing signed zero on another field");
    keys.raw_value = bytes;
    check(decode_curve_keys(pkg, keys, projected) && projected.find("Value = 2.5") != std::string::npos, "read new key");
    auto empty = value("[]");
    check(!encode_curve_keys(pkg, keys, empty, root(empty), bytes), "reject key deletion");
    projected.replace(projected.find("InterpMode = 2"), 14, "InterpMode = 9");
    auto invalid = value(projected);
    check(!encode_curve_keys(pkg, keys, invalid, root(invalid), bytes), "reject invalid interpolation mode");
    keys.raw_value.pop_back();
    check(!decode_curve_keys(pkg, keys, projected), "reject truncated curve");
}

void test_enum(const CodecRegistry& registry, i32 branch) {
    PackageData pkg;
    pkg.names = {"None", "Choice::Option"};
    pkg.summary.custom_versions = {{resolve_custom_version_key("CoreObject"), 2, {}},
                                   {resolve_custom_version_key("FortniteMainBranch"), branch, {}}};
    CodecVersionContext ctx{522, 1018, 0, -8, &pkg.summary.custom_versions, &pkg};
    std::vector<u8> raw{1,0,0,0, 1,0,0,0, 3,0,0,0, 1,0,0,0,0,0,0,0, 2};
    if (branch >= 255) raw.push_back(1);
    const auto type = "/Script/Engine.UserDefinedEnum";
    Model m;
    std::vector<u8> bytes;
    check(registry.decode_tail(type, raw, ctx, m, error) && registry.encode_tail(type, m, ctx, bytes, error) &&
          bytes == raw, "enum name, number and underlying type");
    auto changed = raw;
    changed[12] = 7;
    check(registry.decode_tail(type, changed, ctx, m, error) && registry.rewrite_tail(type, raw, m, ctx, bytes, error) &&
          bytes == changed, "change enum value");
    raw.pop_back();
    check(!registry.decode_tail(type, raw, ctx, m, error), "reject missing enum byte");
}
}  // namespace

int main(int argc, char** argv) {
    test_offline(table_fixture());
    if (argc == 2) {
        std::ifstream file(argv[1], std::ios::binary);
        test_offline({std::istreambuf_iterator<char>(file), {}});
    }
    CodecRegistry registry;
    register_table_codecs(registry);
    for (auto file : {"data_table.vsl", "user_defined_enum.vsl"}) {
        std::ifstream input(std::string(VSL_UE_EXT_DIR) + "/profiles/built-in/serialization/codecs/" + file);
        std::string source{std::istreambuf_iterator<char>(input), {}};
        check(registry.load_schema_text(source, error), file);
    }
    for (auto version : {0, 1011, 1012}) {
        test_table(registry, version);
        test_curve(version);
    }
    test_enum(registry, 254);
    test_enum(registry, 255);
}
