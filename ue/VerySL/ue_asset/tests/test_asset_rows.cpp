#include "../src/package/asset_rows.hpp"
#include "vsl/model/validate.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"

#include <exception>
#include <initializer_list>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace {
using namespace vsl;
using ext::ue_asset::detail::asset::resolve_rows;

const std::string table = R"(package /Game/Table
Table : /Script/Engine.DataTable {
    RowStruct = /Game/`Row Type`.Row
    Rows {
        A : /Game/`Row Type`.Row {
            Mode_2_AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA = "Choice::Item1"
            Max_3_BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB = 19
        }
        B : /Game/`Row Type`.Row { Max_3_BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB = 20 }
        C : /Else/Row.Row { Mode_2_AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA = "Choice::Item1" }
    }
    Max_3_BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB = 21
})";

const std::string structure = R"vsl(package /Game/`Row Type`
Row : /Script/CoreUObject.UserDefinedStruct {
    EditorData = Row.Data
    Data : /Script/UnrealEd.UserDefinedStructEditorData {
        VariablesDescriptions = [
            { VarName = "Mode_2_AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA", VarGuid = "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA",
              FriendlyName = "Effect", Category = "byte", DefaultValue = "Item0",
              SubCategoryObject = { AssetPath = "/Game/Choice Set.Choice", SubPath = "" } }
            { VarName = "Max_3_BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB", VarGuid = "BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB",
              FriendlyName = "RangeMax (8bit)", Category = "int", DefaultValue = "1", CurrentDefaultValue = "1" }
        ]
    }
})vsl";

const std::string choices = R"(package /Game/`Choice Set`
Choice : /Script/Engine.UserDefinedEnum {
    DisplayNameMap = [
        { key = "Item0", val = { Source = "Open" } }
        { key = "Item1", val = { Source = "Close" } }
    ]
    `Choice::Item0` = 0
    `Choice::Item1` = 1
})";

void check(bool ok, const std::string& message) {
    if (!ok) throw std::runtime_error(message);
}

std::string replace(std::string s, std::string_view before, std::string_view after) {
    s.replace(s.find(before), before.size(), after);
    return s;
}

Model parse(const std::string& source) {
    auto parsed = text::parse_text(source);
    if (parsed.diags.has_errors()) throw std::runtime_error(parsed.diags.items.front().message + ": " + source);
    return std::move(parsed.model);
}

std::string view(Model m, std::initializer_list<const Model*> deps) {
    resolve_rows(m, {deps.begin(), deps.size()});
    std::string error;
    check(validate(m, &error), error);
    const auto out = text::print_model(m);
    check(m.structural_equals(parse(out)), out);
    return out;
}

void test() {
    const auto data = parse(table), row = parse(structure), options = parse(choices);
    const auto wrong = parse(replace(choices, "/Game/", "/Else/"));
    const auto actual = view(data, {&wrong, &row, &options});
    auto expected = replace(table, "Mode_2_AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA = \"Choice::Item1\"", "Effect = Close");
    for (int i = 0; i < 2; ++i) expected = replace(expected, "Max_3_BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB", "`RangeMax (8bit)`");
    check(actual == text::print_model(parse(expected)), actual);
    const auto decl = view(row, {&options});
    check(decl.find("Effect : /Game/`Choice Set`.Choice = Open") != decl.npos &&
          decl.find("Effect :") < decl.find("`RangeMax (8bit)` : int32 = 1") &&
          decl.find("`RangeMax (8bit)` : int32 = 1") < decl.find("EditorData =") && decl.find("VariablesDescriptions") != decl.npos, decl);
    check(row.structural_equals(parse(structure)) && options.structural_equals(parse(choices)), "dependency mutated");
    const auto soft = replace(structure, "Category = \"int\", DefaultValue = \"1\", CurrentDefaultValue = \"1\"",
                              "Category = \"softobject\", DefaultValue = \"None\", SubCategoryObject = \"/Script/CoreUObject.Object\"");
    const auto object = view(parse(soft), {});
    check(object.find("SoftObject</Script/CoreUObject.Object> = null") < object.find("EditorData ="), object);
    const auto invalid = parse(replace(soft, "CoreUObject.Object", "CoreUObject..Object"));
    check(view(invalid, {}) == text::print_model(invalid), "malformed object path");

    const auto original = text::print_model(data);
    const auto other = parse(replace(structure, "/Game/", "/Else/"));
    check(view(data, {&other, &options}) == original, "short struct match");
    check(view(data, {&row, &row, &options}) == original, "ambiguous struct");
    const auto unrelated = parse(replace(table, "Engine.DataTable", "Engine.OtherTable"));
    check(view(unrelated, {&row, &options}) == text::print_model(unrelated), "unknown table layout");
    const auto conflict = parse(replace(structure, "RangeMax (8bit)", "Effect"));
    check(view(data, {&conflict, &options}) == original, "duplicate friendly name");
    const auto stale = parse(replace(structure, "Row.Data", "Other.Data"));
    check(view(data, {&stale, &options}) == original, "wrong editor data");
    const auto stale_table = parse(replace(table, "Rows {", "RowStructName = \"Other\", Rows {"));
    check(view(stale_table, {&row, &options}) == text::print_model(stale_table), "conflicting row identity");
    const auto partial = view(data, {&row});
    check(partial != actual && partial.find("`RangeMax (8bit)` = 19") != partial.npos &&
          partial.find("\"Choice::Item1\"") != partial.npos, partial);
    check(view(data, {&row, &wrong}) == partial, "short enum match");
    const auto bad_id = parse(replace(structure, "VarGuid = \"A", "VarGuid = \"C"));
    check(view(data, {&bad_id, &options}) == partial, "wrong guid");
    const auto missing = parse(replace(structure, "SubCategoryObject", "Unused"));
    check(view(data, {&missing, &options}) == partial, "unknown enum path");
    const auto wrong_value = parse(replace(table, "Choice::Item1", "Other::Item1"));
    check(view(wrong_value, {&row, &options}) == view(wrong_value, {&row}), "wrong value prefix");
    const auto ref = parse(replace(table, "\"Choice::Item1\"", "`Choice::Item1`"));
    check(view(ref, {&row, &options}) == actual, "quoted reference value");
    for (const auto& s : {replace(choices, "Open", "Close"), replace(choices, "`Choice::Item1`", "`Other::Item1`"),
                          replace(choices, "key = \"Item0\"", "key = \"Item1\"")}) {
        auto bad = parse(s);
        check(view(data, {&row, &bad}) == partial, "ambiguous or missing enum identity");
    }
    const auto collision = parse(replace(table, "A : /Game/`Row Type`.Row {", "A : /Game/`Row Type`.Row { Effect = 42,"));
    check(view(collision, {&row, &options}) == view(collision, {&row}), "existing key overwritten");
    const auto array = parse(replace(structure, "Category = \"int\"", "Category = \"int\", ContainerType = \"EPinContainerType::Array\""));
    check(view(array, {}) == text::print_model(array), "container projected as scalar");
}
}

int main() {
    try {
        test();
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
