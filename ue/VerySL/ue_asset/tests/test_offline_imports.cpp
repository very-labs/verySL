#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include "vsl/ext/ue_asset/local_export.hpp"
#include "vsl/ext/ue_asset/package.hpp"
#include "vsl/ext/ue_asset/package_edit.hpp"
#include "vsl/ext/ue_asset/tagged_props.hpp"
#include "vsl/text/parser.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <iostream>
#include <limits>
#include <memory>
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

template<class T = i32> T read(const Bytes& b, size_t pos) {
    T value;
    check(pos <= b.size() && sizeof(T) <= b.size() - pos, "read past fixture end");
    std::memcpy(&value, b.data() + pos, sizeof(T));
    return value;
}

void patch(Bytes& b, size_t pos, i32 value) {
    check(pos + 4 <= b.size(), "patch past fixture end");
    std::memcpy(b.data() + pos, &value, 4);
}

RealPackageLayout inspect(const Bytes& b) {
    RealPackageLayout layout;
    std::string error;
    check(inspect_writable_package_layout(b, layout, error), error);
    return layout;
}

enum class Directory { WithHierarchy, NoHierarchy, BeforePackageOwner, BeforeLocalization, CurveTarget };

Bytes fixture(bool material, Directory directory = Directory::WithHierarchy, bool table = false, bool editor_data = false,
              bool session = false, int soft_count = 0) {
    const bool early = directory == Directory::BeforeLocalization;
    const bool curve = directory == Directory::CurveTarget;
    const bool old = directory == Directory::BeforePackageOwner || early || curve;
    Bytes b;
    auto zeros = [&](size_t n) { b.resize(b.size() + n); };
    auto word = [&](i32 value = 0) {
        const size_t pos = b.size();
        zeros(4);
        patch(b, pos, value);
        return pos;
    };
    auto wide = [&](u64 v = 0) { word(i32(v)); word(i32(v >> 32)); };
    auto here = [&](size_t slot) { patch(b, slot, i32(b.size())); };
    auto text = [&](std::string_view s) {
        word(i32(s.size() + 1));
        b.insert(b.end(), s.begin(), s.end());
        b.push_back(0);
    };
    std::vector<std::string> names{"None", "Package", "Class", "/Script/CoreUObject", "/Script/Engine",
        "Material", "/Script/PhysicsCore", "PhysicalMaterial", "/Game/Example/PM_A", "PM_A", "M_Example",
        "PhysMaterial", "ObjectProperty"};
    if (!material) names.push_back("PM_B");
    if (curve) {
        names[6] = "/Script/Engine";
        names[7] = "CurveFloat";
        names[8] = "/Game/Example/CF_Height";
        names[13] = "CF_Height";
    }
    const i32 import_count = material ? 32 : 2;
    if (material) for (int i = 4; i < import_count; ++i) names.push_back("/Game/Example/Other" + std::to_string(i));
    if (soft_count) {
        names[11] = "PreviewSurface";
        names[12] = "SoftObjectProperty";
        while (names.size() < size_t(12 + soft_count)) names.push_back("/Game/Extra/Entry" + std::to_string(names.size()));
    }
    const i32 export_count = editor_data ? 2 : 1;
    if (editor_data) {
        names[11] = "EditorOnlyData";
        names[13] = "MaterialEditorOnlyData";
        names.push_back("M_ExampleEditorOnlyData");
    }
    if (session) {
        names[4] = "/Script/PerformanceCaptureWorkflow";
        names[5] = "PCapSessionTemplate";
        names[10] = "Session";
        names[11] = "NamingTokensContext";
    }
    if (table) {
        names[5] = "DataTable";
        names[6] = "ScriptStruct";
        names[8] = "/Script/Example";
        names[9] = "StoredRow";
        names[10] = "DT_Example";
        names[11] = "RowStruct";
        names.insert(names.end(), {"RowStructPathName", "StructProperty", "TopLevelAssetPath", "NameProperty", "PackageName", "AssetName"});
    }
    word(i32(kUePackageMagic)); word(old ? -7 : -9); word(864); word(early ? 513 : curve ? 517 : old ? 516 : 522);
    if (old) { word(); word(); }
    else { word(1018); word(); zeros(20); }
    const auto total = word();
    if (!old) word();
    text(old ? "None" : table ? "/Game/Example/DT_Example" : session ? "/Game/Example/Session" :
         material ? "/Game/Example/M_Example" : "/Game/Example/PM_B"); word();
    word(i32(names.size())); const auto names_pos = word();
    size_t paths = 0, cell1 = 0, cell2 = 0, hierarchy = 0, toc = 0, script = 0;
    if (!old) { word(soft_count ? 1 : 0); paths = word(); }
    if (!early) word();
    word(); const auto gather = word();
    word(export_count); const auto exports = word(); word(import_count); const auto imports = word();
    if (!old) { word(); cell1 = word(); word(); cell2 = word(); word(); }
    const auto depends = word(); word(early || curve ? 0 : soft_count ? soft_count : 1); const auto soft = word();
    const auto searchable = word(), thumbnail = word();
    if (!old) { word(); hierarchy = word(); }
    zeros(16); word(1); word(export_count); word(i32(names.size()));
    for (int i = 0; i < 2; ++i) { word(old ? 4 + (20 << 16) : 5 + (8 << 16)); word(4); zeros(2); word(); }
    zeros(16); const auto registry = word(), bulk = word(); word(); word(); word(); word(-1);
    const auto preload = word();
    if (!old) { word(table ? i32(names.size()) : 13); toc = word(); word(); word(); }
    here(names_pos);
    for (const auto& name : names) { text(name); word(); }
    if (!old) here(paths);
    if (soft_count) { wide(8); wide(9); word(); }
    here(gather); here(imports);
    auto entry = [&](i32 module, i32 type, i32 outer, i32 object) {
        wide(module); wide(type); word(outer); wide(object);
        if (!old) { wide(); word(); }
    };
    entry(3, 1, 0, material ? 4 : 6);
    entry(3, 2, -1, material ? 5 : 7);
    if (material) {
        entry(3, 1, 0, 8);
        if (table) entry(3, 6, -3, 9);
        else entry(6, 7, -3, 9);
        if (editor_data) entry(3, 2, -1, 13);
        for (i32 i = editor_data ? 5 : 4; i < import_count; ++i) entry(3, 1, 0, i + 9);
    }
    here(exports); word(-2); zeros(12); wide(material ? 10 : 13); word(11);
    const auto size = word(); word(); const auto offset = word(); word();
    zeros(old ? 36 : 24); word(1);
    if (!old) word();
    word(-1); zeros(16);
    size_t editor_offset = 0;
    if (!old) {
        wide(); script = word(); word();
        if (editor_data) {
            word(-5); word(); word(); word(1); wide(names.size() - 1); word(9); wide(17);
            editor_offset = word(); word(); zeros(20); word(1); word(); word(); word(-1); zeros(16); wide(); wide(9);
        }
        here(cell1); here(cell2);
    }
    here(depends); word(1); word(material ? -4 : -2);
    if (editor_data) word();
    here(soft);
    if (!early && !curve) wide(8);
    for (int i = 1; i < soft_count; ++i) wide(12 + i);
    here(searchable); word();
    if (directory == Directory::WithHierarchy) { here(hierarchy); word(); }
    const i32 image = i32(b.size()); zeros(12);
    here(thumbnail); word(1); text(material ? names[5] : names[7]); text(material ? names[10] : names[13]); word(image);
    here(registry);
    if (old) { word(1); text(material ? names[10] : names[13]); text(material ? names[5] : names[7]); word(); }
    else {
        const auto bits = word(); word(); word(table ? 1 : 0);
        if (table) {
            text(names[10]); text("/Script/Engine.DataTable"); word(2);
            text("RowStructure"); text("/Script/Example.StoredRow"); text("Other"); text("Unchanged");
        }
        here(bits);
        word(import_count); word(material ? 15 : 3); word(soft_count ? soft_count : 1); word(soft_count == 1 ? -2 : 1); word(1); wide(8); word(3);
    }
    here(total); here(preload); here(offset);
    const auto start = b.size();
    if (!old) {
        b.push_back(0);
        if (material) { wide(11); wide(12); word(); word(4); b.push_back(0); word(session || soft_count ? 0 : editor_data ? 2 : -4); }
        if (table) {
            PackageData pkg;
            pkg.summary.ue4_version = 522;
            pkg.summary.ue5_version = 1018;
            pkg.names = names;
            PropertyWriteSpec fields[2], path;
            std::string error;
            for (size_t i = 0; i < 2; ++i) {
                fields[i].name = i ? "AssetName" : "PackageName";
                fields[i].type_nodes = {{"NameProperty", 0}};
                check(encode_fname_bytes(pkg, names[i + 8], fields[i].payload, error), error);
            }
            path.name = "RowStructPathName";
            path.type_nodes = {{"StructProperty", 1}, {"TopLevelAssetPath", 1}, {"/Script/CoreUObject", 0}};
            Bytes tag;
            check(encode_struct_property_payload(pkg, fields, path.payload, error) && encode_tagged_property(pkg, path, tag, error), error);
            b.insert(b.end(), tag.begin(), tag.end());
        }
    }
    wide();
    if (!old) patch(b, script, i32(b.size() - start));
    zeros(table ? 8 : material && !session ? 16 : 4); patch(b, size, i32(b.size() - start));
    if (editor_data) { here(editor_offset); zeros(17); }
    here(bulk); word(i32(kUePackageMagic));
    if (old) return b;
    here(toc);
    wide(0xD1C43B2E80A5F697ull); word(2); word(28); wide(); word();
    wide(0x29BFCA045138DE76ull); wide(48); word(i32(kUePackageMagic));
    RealPackageLayout layout;
    std::string error;
    check(inspect_real_package_layout(b, layout, error) && update_package_saved_hash(b, layout), error);
    return b;
}

void reference_imports(const Bytes& base, const Bytes& target, const Bytes& expected, const std::string& path) {
    PackageImportReceipt receipt;
    PackageReadOptions opts;
    auto reflection = std::make_shared<BootstrapRegistry>();
    std::string error;
    check(reflection->load_text(R"(package /ue/reflection
        Snapshot : /ue/bootstrap/reflection/UEReflection {
            Version = 3
            Types = [
                { Path = "/Script/PhysicsCore.PhysicalMaterial", Kind = "Class" }
                { Path = "/Script/Engine.CurveFloat", Kind = "Class" }
                { Path = "/Script/Engine.Actor", Kind = "Class" }
                { Path = "/Script/Engine.PrimitiveComponent", Kind = "Class" }
                { Path = "/Script/Engine.TestShape", Kind = "Class", Super = "/Script/Engine.PrimitiveComponent" }
                { Path = "/Script/Engine.TestActor", Kind = "Class", Super = "/Script/Engine.Actor", Fields = [
                    { Name = "Shape", Kind = "ObjectProperty", Target = "/Script/Engine.TestShape" }] }
                { Path = "/Script/Example.Mode", Kind = "Enum", Values = [{ Name = "Mode::Default", Value = "0" }] }
            ]
            Defaults = [
                { Class = "/Script/Engine.TestActor", Object = "/Script/Engine.Default__TestActor", Values = [
                    { Name = "Shape", Value = "\"/Script/Engine.TestShape'/Script/Engine.Default__TestActor:Primary'\"" }] }
                { Class = "/Script/Engine.TestShape", Object = "/Script/Engine.Default__TestActor:Primary", Values = [] }
                { Class = "/Script/Engine.TestShape", Object = "/Script/Engine.Default__TestActor:Other", Values = [] }
            ]
        })", error), error);
    Bytes prepared, restored;
    i32 index = 0;
    auto reject = [&](const Bytes& original, std::string_view name, const Bytes& asset, size_t owner = 0) {
        i32 n = 11;
        Bytes sentinel{42};
        error.clear();
        check(!prepare_ue_reference_import(original, owner, name, asset, sentinel, n, receipt, error, opts) &&
              !error.empty() && n == 11 && sentinel == Bytes{42}, "non-atomic import refusal: " + std::string(name));
    };
    reject(base, path, target);
    opts.reflection = reflection;
    check(prepare_ue_reference_import(base, 0, path, target, prepared, index, receipt, error, opts), error);
    check(prepared == expected && index == -34, "import dependency bytes differ from the direct material editor");
    reject(base, "/Script/Example.Missing", {});
    reject(base, "/Script/Example.Mode", target);
    reject(base, "/Script/Engine.Material", {});
    reject(base, "/Game/Example/PM_B.Other", target);
    reject(prepared, path, target);
    reject(base, path, target, 1);
    auto invalid = target;
    patch(invalid, inspect(target).export_offset + 24, 10);
    reject(base, path, invalid);
    invalid = base;
    patch(invalid, read<u64>(base, inspect(base).asset_registry_offset), 31);
    reject(invalid, path, target);
    invalid = prepared;
    invalid[inspect(invalid).total_header_size + 1] ^= 1;
    restored = {42};
    check(!receipt.restore(invalid, restored, error) && restored == Bytes{42}, "foreign import receipt");
    check(receipt.restore(prepared, restored, error) && restored == base, "public asset import inverse: " + error);
    const auto curve = fixture(false, Directory::CurveTarget);
    const auto curve_layout = inspect(curve);
    const auto curve_path = "/Game/Example/CF_Height.CF_Height";
    check(prepare_ue_reference_import(base, 0, curve_path, curve, prepared, index, receipt, error, opts), error);
    check(index == -34 && receipt.restore(prepared, restored, error) && restored == base, "standalone curve import inverse");
    reject(base, "/Game/Other/CF_Height.CF_Height", curve);
    for (const auto pos : {curve_layout.asset_registry_offset, curve_layout.asset_registry_offset + 8,
                           curve_layout.asset_registry_offset + 22, curve_layout.export_offset + 24}) {
        invalid = curve;
        invalid[pos] ^= 2;
        reject(base, curve_path, invalid);
    }
    invalid = curve;
    patch(invalid, curve_layout.import_offset + 20, 8);
    reject(base, curve_path, invalid);
    invalid = curve;
    patch(invalid, 12, 516);
    reject(base, curve_path, invalid);
    for (auto format : {Directory::NoHierarchy, Directory::BeforePackageOwner, Directory::BeforeLocalization}) {
        auto sample = fixture(true, format);
        check(prepare_ue_reference_import(sample, 0, path, target, prepared, index, receipt, error, opts), error);
        check(index == -34 && receipt.restore(prepared, restored, error) && restored == sample, "optional directory inverse");
        const auto dir = inspect(sample);
        if (format == Directory::NoHierarchy) patch(sample, dir.searchable_names_offset, 1);
        else if (format == Directory::BeforeLocalization) sample.back() ^= 1;
        else patch(sample, dir.asset_registry_offset, 2);
        reject(sample, path, target);
    }
    std::vector<i32> slots;
    Bytes variant;
    const std::array<std::string, 2> variants{"none", "pm_b"};
    check(append_ue_uasset_names(base, std::span(variants).first(1), variant, slots, error), error);
    check(prepare_ue_reference_import(variant, 0, path, target, prepared, index, receipt, error, opts) &&
          receipt.restore(prepared, restored, error) && restored == variant, "exact existing name wins over case variants");
    check(append_ue_uasset_names(base, variants, variant, slots, error), error);
    reject(variant, path, target);
    check(prepare_ue_reference_import(expected, 0, "/Script/Engine.Actor", {}, prepared, index, receipt, error, opts) &&
          index == -35 && receipt.restore(prepared, restored, error) && restored == expected, "partial dependency word inverse");
    for (const std::string name : {"/Script/Engine.Actor", "/Script/Example.Mode"}) {
        check(prepare_ue_reference_import(base, 0, name, {}, prepared, index, receipt, error, opts), error);
        PackageData pkg;
        check(read_ue_uasset(prepared, pkg, error) && index == (name.ends_with("Actor") ? -33 : -34) &&
              pkg.imports.back().class_name == (name.ends_with("Actor") ? "Class" : "Enum"), "native class or enum import");
        check(receipt.restore(prepared, prepared, error) && prepared == base, "native import inverse: " + error);
    }
    constexpr auto component = "/Script/Engine.Default__TestActor:Primary";
    reject(base, "/Script/Engine.Default__TestActor:Other", {});
    reject(base, "/Script/Engine.Default__TestActor:Missing", {});
    reject(base, "/Script/Engine.Default__TestActor", {});
    reject(base, component, target);
    reject(base, component, {});
}

void soft_paths(int count) {
    const auto base = fixture(true, Directory::WithHierarchy, false, false, false, count), target = fixture(false);
    const auto initial = inspect(base);
    const std::string old = "/Game/Example/PM_A.PM_A", next = "/Game/Example/PM_B.PM_B";
    const SoftAssetPath path{0, 0, old, next, target};
    PackageReadOptions opts;
    PackageSoftPathReceipt receipt;
    std::string error;
    Bytes prepared, restored;
    auto reject = [&](const Bytes& data, SoftAssetPath request) {
        Bytes sentinel{42};
        error.clear();
        check(!prepare_ue_soft_asset_path(data, request, sentinel, receipt, error, opts) && !error.empty() && sentinel == Bytes{42},
              "non-atomic soft path rejection");
    };
    reject(base, path);
    auto reflection = std::make_shared<BootstrapRegistry>();
    opts.reflection = reflection;
    auto configure = [&](const std::string& field) {
        check(reflection->load_text(R"(S : UEReflection { Types = [
        { Path = "/Script/Engine.Material", Kind = "Class", Fields = [
            { Name = "PreviewSurface", Kind = "SoftObjectProperty", )" + field + R"( }] }
        { Path = "/Script/CoreUObject.Object", Kind = "Class" }
        { Path = "/Script/Example.Surface", Kind = "Class", Super = "/Script/CoreUObject.Object" }
        { Path = "/Script/Example.Preview", Kind = "Class", Super = "/Script/CoreUObject.Interface" }
        { Path = "/Script/PhysicsCore.PhysicalMaterial", Kind = "Class", Super = "/Script/Example.Surface", Interfaces = ["/Script/Example.Preview"] }
        { Path = "/Script/PhysicsCore.Material", Kind = "Class" }
    ] })", error), error);
    };
    const std::string generic = "Target = \"/Script/CoreUObject.Object\"";
    const std::string type = "Target = \"/Script/PhysicsCore.PhysicalMaterial\"";
    for (const auto& constraint : {generic, generic + ", AllowedClasses = \"/Script/Example.Surface\", ExactClass = \"true\"",
            type + ", DisallowedClasses = \"/Script/Example.Surface\"", type + ", AllowedClasses = \"/Script/Missing.Target\"",
            type + ", Flags = \"0x2000\"", type + ", GetAllowedClasses = \"Filter\""}) {
        configure(constraint);
        reject(base, path);
    }
    configure(count == 1 ? generic + ", AllowedClasses = \"/Script/Example.Preview\"" : type);
    reject(base, {0, 0, old, next, {}});
    reject(base, {0, 1, old, next, target});
    reject(base, {0, 0, next, next, target});
    reject(base, {0, 0, old, "/Game/Other/PM_B.PM_B", target});
    reject(base, {0, 0, old, next + ":Part", target});
    auto wrong = target;
    const auto tl = inspect(target);
    patch(wrong, tl.import_offset + 60, 5);
    check(update_package_saved_hash(wrong, tl), "soft target class hash");
    reject(base, {0, 0, old, next, wrong});
    auto damaged = base;
    patch(damaged, initial.soft_package_offset, 13);
    check(update_package_saved_hash(damaged, initial), "soft package hash");
    reject(damaged, path);
    damaged = base;
    patch(damaged, read<u64>(base, initial.asset_registry_offset) + 8, 0);
    check(update_package_saved_hash(damaged, initial), "soft bits hash");
    reject(damaged, path);
    check(prepare_ue_soft_asset_path(base, path, prepared, receipt, error, opts), error);
    reject(prepared, path);
    const auto moved = inspect(prepared);
    const auto bits = read<u64>(prepared, moved.asset_registry_offset);
    check(moved.soft_package_count == count + 1 && moved.soft_path_count == 2 &&
          moved.names_ref_count == initial.name_count + 2 && read(prepared, moved.searchable_names_offset - 8) == initial.name_count &&
          read(prepared, bits) == 32 && read(prepared, bits + 4) == 15 && read(prepared, bits + 8) == count + 1 &&
          read(prepared, bits + 12) == (count == 1 ? -4 : 1) && read(prepared, bits + 16) == 1 &&
          read(prepared, bits + (count == 1 ? 20 : 24)) == 8, "soft package table or dependency flags");
    auto write = [&](const Bytes& data, const std::string& value) {
        PackageData pkg;
        check(read_ue_uasset(data, pkg, error, opts) && pkg.soft_object_paths == std::vector<std::string>{old, next} &&
              pkg.imports.size() == 32, "soft path indices");
        const auto parsed = text::parse_text("V = \"" + value + "\"");
        const auto& m = parsed.model;
        ExportRewrite edit;
        Bytes changed;
        check(!parsed.diags.has_errors() && prepare_field_edit(pkg, 0, {"PreviewSurface", 0, "SoftObjectProperty", m,
              m.value_of_entry(m.root_entries.front())}, edit, error) &&
              rewrite_ue_uasset_exports(data, std::span(&edit, 1), changed, error, opts), error);
        return changed;
    };
    const auto changed = write(prepared, next);
    restored = {42};
    check(changed != prepared && !receipt.restore(changed, restored, error) && restored == Bytes{42}, "receipt accepted a live soft path");
    const auto reversed = write(changed, old);
    check(reversed == prepared && receipt.restore(reversed, restored, error) && restored == base, "soft asset inverse: " + error);
}

void table_registry(const std::string& type) {
    auto registry = std::make_shared<BootstrapRegistry>();
    std::string error;
    check(registry->load_text(R"(S : UEReflection { Types = [
        { Path = "/Script/Engine.DataTable", Kind = "Class", Fields = [
            { Name = "RowStruct", Kind = "ObjectProperty", Target = "/Script/CoreUObject.ScriptStruct" }
            { Name = "RowStructPathName", Kind = "StructProperty", Target = "/Script/CoreUObject.TopLevelAssetPath" }] }
        { Path = "/Script/Engine.TableRowBase", Kind = "Struct" }
        { Path = "/Script/Example.StoredRow", Kind = "Struct", Super = "/Script/Engine.TableRowBase" }
        { Path = "/Script/Test.NewRow", Kind = "Struct", Super = "/Script/Engine.TableRowBase" }
        { Path = "/Script/Test.LongerReplacementRow", Kind = "Struct", Super = "/Script/Engine.TableRowBase" }
        { Path = "/Script/Test.Other", Kind = "Struct" }
    ] })", error), error);
    PackageReadOptions opts;
    opts.reflection = registry;
    const auto source = fixture(true, Directory::WithHierarchy, true);
    Bytes prepared, output, restored, result;
    PackageImportReceipt dependency;
    i32 index = 0;
    check(prepare_ue_reference_import(source, 0, "/Script/Test." + type, {}, prepared, index, dependency, error, opts), error);
    PackageData pkg;
    check(read_ue_uasset(prepared, pkg, error, opts), error);
    auto plan = [&](const std::string& ref, bool valid) {
        auto parsed = text::parse_text("R = \"Import:" + ref + "\"");
        const auto& m = parsed.model;
        ExportRewrite edit{37, {17}};
        check(prepare_field_edit(pkg, 0, {"RowStruct", 0, "ObjectProperty", m, m.value_of_entry(m.root_entries.front()), nullptr,
            true, 0, opts.undo}, edit, error) == valid, "row type assignment: " + error);
        if (!valid) check(!error.empty() && edit.export_index == 37 && edit.bytes == Bytes{17}, "rejected row changed plan");
        return edit;
    };
    const auto ref = std::to_string(index) + ':' + type;
    if (type == "Other") { plan(ref, false); return; }
    auto& tail = pkg.exports.front().raw_tail;
    const auto empty = tail;
    patch(tail, tail.size() - 4, 1);
    tail.insert(tail.end(), 16, 0);
    patch(tail, tail.size() - 16, 10);
    plan(ref, false);
    tail = empty;
    pkg.imports.back().is_optional = true;
    plan(ref, false);
    pkg.imports.back().is_optional = false;
    plan(std::to_string(index) + ":Unknown", false);
    auto edit = plan(ref, true);
    PackageEditReceipt receipt;
    opts.receipt = &receipt;
    auto before = inspect(prepared);
    Bytes wrong = prepared, sentinel{42};
    const auto key = encode_fstring_bytes("/Script/Example.StoredRow");
    const auto pos = std::search(wrong.begin(), wrong.end(), key.begin(), key.end());
    check(pos != wrong.end(), "registry fixture");
    pos[5] ^= 1;
    check(update_package_saved_hash(wrong, before) && !rewrite_ue_uasset_exports(wrong, {&edit, 1}, sentinel, error, opts) &&
          sentinel == Bytes{42}, "reject wrong registry identity");
    check(rewrite_ue_uasset_exports(prepared, {&edit, 1}, output, error, opts), error);
    const auto after = inspect(output);
    const auto value = encode_fstring_bytes("/Script/Test." + type);
    check(after.names_ref_count > before.names_ref_count && after.names_ref_count == after.name_count &&
          after.total_header_size + key.size() == before.total_header_size + value.size() &&
          std::search(output.begin(), output.end(), value.begin(), value.end()) != output.end() &&
          std::search(output.begin(), output.end(), key.begin(), key.end()) == output.end(), "relocate RowStructure and export names");
    opts.receipt = nullptr;
    opts.undo = &receipt;
    check(read_ue_uasset(output, pkg, error, opts), error);
    const auto undo = plan("-4:StoredRow", true);
    check(rewrite_ue_uasset_exports(output, {&undo, 1}, restored, error, opts) && restored == prepared &&
          dependency.restore(restored, result, error) && result == source, "DataTable reversal: " + error);
}

void local_expressions() {
    const auto base = fixture(true, Directory::WithHierarchy, false, true);
    PackageReadOptions opts;
    auto types = std::make_shared<BootstrapRegistry>();
    std::string error;
    check(types->load_text(R"(S : UEReflection {
        Types = [
            { Path = "/Script/Engine.Material", Kind = "Class" }
            { Path = "/Script/Engine.MaterialEditorOnlyData", Kind = "Class", Fields = [
                { Name = "ExpressionCollection", Kind = "StructProperty", Target = "/Script/Engine.MaterialExpressionCollection" }] }
            { Path = "/Script/Engine.MaterialExpressionCollection", Kind = "Struct", Fields = [
                { Name = "Expressions", Kind = "ArrayProperty", Element = { Name = "Expressions", Kind = "ObjectProperty", Target = "/Script/Engine.MaterialExpression" } }] }
            { Path = "/Script/Engine.MaterialExpression", Kind = "Class", Fields = [
                { Name = "MaterialExpressionEditorX", Kind = "IntProperty" }
                { Name = "MaterialExpressionEditorY", Kind = "IntProperty" }
                { Name = "MaterialExpressionGuid", Kind = "StructProperty", Target = "/Script/CoreUObject.Guid" }
                { Name = "Material", Kind = "ObjectProperty", Target = "/Script/Engine.Material" }] }
            { Path = "/Script/Engine.MaterialExpressionConstant", Kind = "Class", Super = "/Script/Engine.MaterialExpression", Fields = [
                { Name = "R", Kind = "FloatProperty" }] }
            { Path = "/Script/Engine.MaterialExpressionConstant3Vector", Kind = "Class", Super = "/Script/Engine.MaterialExpression", Fields = [
                { Name = "Constant", Kind = "StructProperty", Target = "/Script/CoreUObject.LinearColor" }] }
        ]
        MaterialPins = [
            { Class = "/Script/Engine.MaterialExpressionConstant", Inputs = [], Outputs = [{ Name = "" }] }
            { Class = "/Script/Engine.MaterialExpressionConstant3Vector", Inputs = [], Outputs = [{ Name = "", Mask = 7 }] }
        ]
    })", error), error);
    opts.reflection = types;
    MaterialConstant value;
    LocalExportReceipt receipt;
    Bytes prepared, restored, sentinel{42};
    i32 child = 0;
    auto reject = [&](const Bytes& input, size_t editor) {
        i32 untouched = 7;
        error.clear();
        check(!prepare_ue_material_constant(input, editor, value, sentinel, untouched, receipt, error, opts) &&
              sentinel == Bytes{42} && untouched == 7 && !error.empty(), "invalid local export accepted");
    };
    reject(base, 1);
    value.guid = {1, 2, 3, 4};
    reject(base, 0);
    value.value = std::numeric_limits<float>::infinity();
    reject(base, 1);
    for (bool vector : {false, true}) {
        if (vector) value.value = std::array<float, 3>{1.f, 2.f, 3.f};
        else value.value = 0.375f;
        error.clear();
        check(prepare_ue_material_constant(base, 1, value, prepared, child, receipt, error, opts), error);
        const auto layout = inspect(prepared);
        const auto usage = read<i64>(prepared, layout.asset_registry_offset);
        check(usage > 0 && read(prepared, usage) == 33 && read(prepared, usage + 4) == 15 && read(prepared, usage + 8) == 0,
              "editor-only expression must not add game dependencies");
        check(child == 3 && layout.exports.size() == 3 && read(prepared, layout.generation_name_count_pos - 4) == 3 &&
              layout.names_ref_count == layout.name_count && layout.exports[2].script_end + 4 == layout.exports[2].serial_size,
              "local export counts and script range");
        const auto row = layout.export_offset + 3 * 112;
        check(read(prepared, row + 8) == 1 && read(prepared, row + 12) == 3 && read(prepared, row + 16) == 1 &&
              read(prepared, row + 20) == 1 && layout.soft_package_offset == row + 24, "material dependencies");
        reject(prepared, 1);
        auto damaged = prepared;
        patch(damaged, row + 12, 2);
        check(update_package_saved_hash(damaged, layout) && !receipt.restore(damaged, sentinel, error) && sentinel == Bytes{42},
              "wrong local export receipt");
        check(receipt.restore(prepared, restored, error) && restored == base, "local export reversal");
    }
}

void local_context() {
    const auto base = fixture(true, Directory::WithHierarchy, false, false, true);
    const std::string reflection = R"(S : UEReflection {
        Types = [
            { Path = "/Script/CoreUObject.Object", Kind = "Class" }
            { Path = "/Script/PerformanceCaptureWorkflow.PCapSessionTemplate", Kind = "Class", Fields = [
                { Name = "NamingTokensContext", Kind = "ObjectProperty", Flags = "0x200", Target = "/Script/PerformanceCaptureWorkflow.PCapNamingTokensContext" }] }
            { Path = "/Script/PerformanceCaptureWorkflow.PCapNamingTokensContext", Kind = "Class", Flags = "0x80", Super = "/Script/CoreUObject.Object", Fields = [
                { Name = "SessionTemplate", Kind = "ObjectProperty", Flags = "0x2200", Target = "/Script/PerformanceCaptureWorkflow.PCapSessionTemplate" }] }
        ]
    })";
    PackageReadOptions opts;
    std::string error;
    auto load = [&](const std::string& text) {
        auto types = std::make_shared<BootstrapRegistry>();
        check(types->load_text(text, error), error);
        opts.reflection = types;
    };
    constexpr auto kind = LocalContext::PCapNamingTokensContext;
    Bytes prepared, out{42};
    LocalExportReceipt receipt;
    auto reject = [&](const Bytes& bytes, LocalContext what) {
        i32 id = 17;
        error.clear();
        check(!prepare_ue_local_context(bytes, 0, what, out, id, receipt, error, opts) && !error.empty() &&
              id == 17 && out == Bytes{42}, "accepted invalid session context");
    };
    reject(base, kind);
    for (const auto& bad : {std::string(reflection).replace(reflection.find("0x80"), 4, "0x81"),
                            std::string(reflection).replace(reflection.find("0x80"), 4, "0x80000080"),
                            std::string(reflection).replace(reflection.find("0x80"), 4, "0x40080"),
                            std::string(reflection).replace(reflection.find("0x2200"), 6, "0x200"),
                            std::string(reflection).replace(reflection.find("0x200"), 5, "0x2200")}) {
        load(bad);
        reject(base, kind);
    }
    load(reflection);
    reject(base, LocalContext::InterchangeResultsContainer);
    i32 index = 0;
    check(prepare_ue_local_context(base, 0, kind, prepared, index, receipt, error, opts), error);
    auto wrong_preview = [&](std::string_view variable, const std::array<u32, 4>& guid, const PackageReadOptions& options) {
        i32 id = 17;
        error.clear();
        check(!prepare_ue_preview_arrow(base, 0, variable, guid, out, id, receipt, error, options) &&
              !error.empty() && id == 17 && out == Bytes{42}, "accepted invalid actor preview");
    };
    wrong_preview("Preview", {1, 2, 3, 4}, {});
    wrong_preview("Preview", {1, 2, 3, 4}, opts);
    wrong_preview("None", {1, 2, 3, 4}, opts);
    wrong_preview("Preview_2", {1, 2, 3, 4}, opts);
    wrong_preview("Preview", {}, opts);
    reject(prepared, kind);
    PackageData pkg;
    check(index == 2 && read_ue_uasset(prepared, pkg, error, opts) && pkg.exports.size() == 2 &&
          pkg.exports[1].outer_index == 1 && pkg.exports[1].raw_tail == Bytes(13) && pkg.exports[1].script_end_offset == 9 &&
          pkg.exports[1].object_name == "PCapNamingTokensContext_0", "context must not serialize its transient backreference");
    auto value = text::parse_text(R"(Value = "Export:2:PCapNamingTokensContext_0")");
    ExportRewrite edit;
    check(!value.diags.has_errors() && prepare_field_edit(pkg, 0, {"NamingTokensContext", 0, "ObjectProperty", value.model,
          value.model.value_of_entry(value.model.root_entries.at(0))}, edit, error), error);
    Bytes bound;
    check(rewrite_ue_uasset_exports(prepared, std::span(&edit, 1), bound, error, opts) && bound != prepared &&
          !receipt.restore(bound, out, error) && out == Bytes{42}, "context still bound during reversal");
    check(receipt.restore(prepared, out, error) && out == base, error);
}

void blueprint_registration(bool pair) {
    const std::string package = "/Game/Example/BP_Unit_01", path = package + ".BP_Unit_01_C";
    const std::string parent = pair ? "OldActor" : "Actor";
    const std::vector<std::string> names{"None", "Package", "Class", "/Script/CoreUObject", "/Script/Engine", "Blueprint",
        "BlueprintGeneratedClass", parent, "BP_Unit_01", "BP_Unit_01_C", "Default__BP_Unit_01_C", "ParentClass",
        "GeneratedClass", "ObjectProperty", package, "UnitClass", "/Game/Example/BP_Unit_02"};
    Bytes b;
    auto zeros = [&](size_t n) { b.resize(b.size() + n); };
    auto word = [&](i32 value = 0) {
        const auto at = b.size();
        zeros(4); patch(b, at, value);
        return at;
    };
    auto wide = [&](i32 value = 0) { const auto at = word(value); word(); return at; };
    auto here = [&](size_t slot) { patch(b, slot, i32(b.size())); };
    auto text = [&](std::string_view s) {
        word(i32(s.size() + 1));
        const auto at = b.size();
        b.insert(b.end(), s.begin(), s.end()); b.push_back(0);
        return at;
    };
    word(i32(kUePackageMagic)); word(-7); word(864); word(516); word(); word();
    const auto total = word(); text("None"); word(0x40000);
    word(i32(names.size())); const auto names_pos = word(); word(); word(); const auto gather = word();
    word(3); const auto exports = word(); word(4); const auto imports = word(); const auto depends = word();
    word(); const auto soft = word(), searchable = word(); word(); zeros(16); word(1); word(3); word(i32(names.size()));
    for (int i = 0; i < 2; ++i) { word(4 + (18 << 16)); word(4); zeros(2); word(); }
    zeros(16); const auto registry = word(), bulk = wide(); word(); word(); word(-1); const auto preload = word();
    here(names_pos);
    size_t extra = 0;
    for (const auto& name : names) { extra = text(name); word(); }
    here(gather); here(imports);
    for (i32 i = 0; i < 4; ++i) { wide(3); wide(i ? 2 : 1); word(i ? -1 : 0); wide(4 + i); }
    here(exports);
    std::array<size_t, 3> size{}, offset{};
    for (i32 i = 0; i < 3; ++i) {
        word(i == 2 ? 2 : -2 - i); word(i == 1 ? -4 : 0); wide(); wide(8 + i); word(i == 2 ? 49 : i ? 9 : 11);
        size[i] = wide(); offset[i] = wide(); zeros(36); word(i == 0); word(-1); zeros(16);
    }
    here(depends); word(2); word(-4); word(2); word(1); word(-4); word(1); word(2);
    here(soft); here(searchable); word(); here(registry); word(pair ? 2 : 1);
    const auto name = text(names[8]); text(names[5]); word(6);
    const auto kind = text("BlueprintType"); text("BPTYPE_Normal");
    text("GeneratedClass"); const auto generated = text("BlueprintGeneratedClass'" + path + "'");
    text("ClassFlags"); const auto flags = text("262144");
    const auto unknown = text("Other"); word(-2); word(65);
    const auto actor = "Class'/Script/Engine." + parent + "'";
    auto parents = [&] { text("ParentClass"); text(actor); text("NativeParentClass"); return text(actor); };
    const auto native = parents();
    if (pair) { text(names[9]); text(names[6]); word(2); parents(); }
    here(total); here(preload);
    auto object = [&](i32 key, i32 ref) { wide(key); wide(13); word(4); word(); b.push_back(0); return word(ref); };
    here(offset[0]); const auto super = object(11, -4), cls = object(12, 2); wide(); word();
    patch(b, size[0], i32(b.size()) - read(b, offset[0]));
    here(offset[1]); wide(); word(); patch(b, size[1], 12);
    here(offset[2]); object(15, -4); wide(); word(); patch(b, size[2], i32(b.size()) - read(b, offset[2]));
    here(bulk); word(i32(kUePackageMagic));
    const auto source = fixture(true);
    PackageReadOptions opts;
    PackageData pkg;
    std::string error;
    check(read_ue_uasset(b, pkg, error) && pkg.summary.folder_name == "None" && pkg.class_package().empty(), "unconfirmed package");
    auto registry_types = std::make_shared<BootstrapRegistry>();
    check(registry_types->load_text(R"(package /ue/reflection
        Snapshot : /ue/bootstrap/reflection/UEReflection {
            Version = 4
            Types = [
                { Path = "/Script/Engine.Blueprint", Kind = "Class" }
                { Path = "/Script/Engine.BlueprintGeneratedClass", Kind = "Class" }
                { Path = "/Script/Engine.Actor", Kind = "Class", Flags = "0x80" }
                { Path = "/Game/Example/BP_Unit_01.BP_Unit_01_C", Kind = "Class", Flags = "0x40000", Super = "/Script/Engine.Actor", Fields = [
                    { Name = "UnitClass", Kind = "ClassProperty", Target = "/Script/Engine.Actor" }
                ] }
            ]
            Redirects = [{ Kind = "Class", Old = "/Script/Engine.OldActor", New = "/Script/Engine.Actor" }]
        })", error), error);
    opts.reflection = registry_types;
    check(read_ue_uasset(b, pkg, error, opts) && pkg.summary.folder_name == "None" && pkg.class_package() == package &&
          validate_object_assignment(pkg, pkg.exports[2], "UnitClass", 0, 2, error), "registered class and default object: " + error);
    auto change = [&](const Bytes& base, std::string_view value) {
        auto parsed = text::parse_text("Value = \"" + std::string(value) + "\"");
        ExportRewrite edit;
        Bytes out;
        check(!parsed.diags.has_errors() && read_ue_uasset(base, pkg, error, opts) &&
              prepare_field_edit(pkg, 2, {"UnitClass", 0, "ObjectProperty", parsed.model,
                 parsed.model.value_of_entry(parsed.model.root_entries.at(0))}, edit, error) &&
              rewrite_ue_uasset_exports(base, std::span(&edit, 1), out, error, opts), error);
        return out;
    };
    const auto changed = change(b, "Export:2:BP_Unit_01_C");
    check(changed != b && change(changed, "Import:-4:" + parent) == b, "default class reversal");
    PackageImportReceipt receipt;
    Bytes prepared, restored;
    i32 index = 0;
    check(prepare_ue_reference_import(source, 0, path, b, prepared, index, receipt, error, opts) && index == -34 &&
          read_ue_uasset(prepared, pkg, error, opts) && pkg.imports.back().class_name == names[6] &&
          receipt.restore(prepared, restored, error) && restored == source, error);
    auto reject = [&](Bytes bad) {
        check(read_ue_uasset(bad, pkg, error, opts) && pkg.class_package().empty() &&
              !validate_object_assignment(pkg, pkg.exports[2], "UnitClass", 0, 2, error), "invalid registered class accepted");
        Bytes sentinel{42};
        i32 n = 1;
        check(!prepare_ue_reference_import(source, 0, path, bad, sentinel, n, receipt, error, opts) &&
              sentinel == Bytes{42} && n == 1, "invalid registered class used for import");
    };
    for (auto pos : {name, kind, generated, native, flags, unknown + 12, size_t(read(b, total) - 1)}) {
        auto bad = b;
        bad[pos] ^= 0x20;
        reject(bad);
    }
    for (auto pos : {super, cls, size[2] - 28, size[1] - 24, registry, total}) {
        auto bad = b;
        patch(bad, pos, read(b, pos) + 1);
        reject(bad);
    }
    auto duplicate = b;
    std::copy(package.begin(), package.end(), duplicate.begin() + extra);
    reject(duplicate);
    duplicate[extra + 1] = 'g';
    reject(duplicate);
}

Bytes destruction_fixture() {
    Bytes b;
    auto word = [&](i32 value = 0) {
        const auto pos = b.size();
        b.resize(pos + 4);
        patch(b, pos, value);
        return pos;
    };
    auto name = [&](i32 index = 0, i32 number = 0) { word(index); word(number); };
    auto here = [&](size_t slot) { patch(b, slot, i32(b.size())); };
    auto text = [&](std::string_view s) {
        word(i32(s.size() + 1));
        b.insert(b.end(), s.begin(), s.end());
        b.push_back(0);
    };
    PackageData pkg;
    pkg.summary.ue4_version = 401;
    pkg.summary.ue5_version = 0;
    pkg.summary.legacy_file_version = -3;
    pkg.names = {"None", "Package", "Class", "/Script/CoreUObject", "/Script/Engine", "/Script/UnrealEd",
                 "DestructibleMesh", "BodySetup", "DestructibleFractureSettings", "SceneThumbnailInfo", "MetaData",
                 "Fractured", "PackageMetaData", "DefaultDestructibleParameters", "FractureEffects", "FractureSettings",
                 "SourceStaticMesh", "LODInfo", "ThumbnailInfo", "RetargetBasePose", "ObjectProperty", "StructProperty",
                 "DestructibleParameters", "ArrayProperty"};
    word(i32(kUePackageMagic)); word(-3); word(864); word(401); word(); word();
    const auto total = word();
    text("None"); word(); word(i32(pkg.names.size())); const auto names = word();
    word(5); const auto exports = word(); word(8); const auto imports = word();
    const auto depends = word(); word(); const auto soft = word(), thumb = word();
    b.resize(b.size() + 16); word(1); word(5); word(i32(pkg.names.size()));
    word(4 + (5 << 16)); b.resize(b.size() + 2); word(1); word();
    b.resize(b.size() + 20);
    const auto registry = word(), bulk = word(); word(); word(); word();
    here(names);
    for (const auto& s : pkg.names) text(s);
    here(imports);
    for (i32 i = 3; i <= 5; ++i) { name(3); name(1); word(); name(i); }
    for (i32 i = 6; i <= 10; ++i) { name(3); name(2); word(i == 10 ? -1 : i == 9 ? -3 : -2); name(i); }
    here(exports);
    std::array<size_t, 5> offsets;
    for (i32 i = 0; i < 5; ++i) {
        word(-4 - i); word(); word(i && i != 4 ? 1 : 0);
        name(!i ? 11 : i == 4 ? 12 : 6 + i, i == 1 ? 2 : 0);
        word(!i ? 11 : i == 1 ? 8 : i == 4 ? 2 : 0); word(); offsets[i] = word();
        b.resize(b.size() + 32); word(1);
    }
    here(depends); word(3); word(2); word(3); word(4); word(); word(); word(); word();
    here(soft); const auto image = i32(b.size()); word(); word(); word();
    here(thumb); word(1); text("DestructibleMesh"); text("Fractured"); word(image);
    here(registry); word(1); text("Fractured"); text("DestructibleMesh"); word();
    here(total); here(offsets[0]);
    std::vector<PropertyWriteSpec> fields;
    for (auto i : {13, 14, 7, 15, 16, 17, 18, 19}) {
        auto& p = fields.emplace_back();
        p.name = pkg.names[i];
        if (i == 13) {
            p.type_nodes = {{"StructProperty", 1}, {"DestructibleParameters", 0}};
            p.payload.resize(8);
        } else if (i == 14 || i == 17 || i == 19) {
            p.type_nodes = {{"ArrayProperty", 1}, {"StructProperty", 0}};
            p.payload.resize(4);
        } else {
            p.type_nodes = {{"ObjectProperty", 0}};
            p.payload = encode_object_property_bytes(i == 7 ? 2 : i == 15 ? 3 : i == 18 ? 4 : 0);
        }
    }
    Bytes tags;
    std::string error;
    check(encode_struct_property_payload(pkg, fields, tags, error), error);
    b.insert(b.end(), tags.begin(), tags.end());
    word(); word(1); word(3); word(12); name(); word(3); word(4); word(2); word(1);
    for (size_t i = 1; i < offsets.size(); ++i) {
        here(offsets[i]); name(); word();
        if (i == 1) { word(8); word(9); word(10); word(11); word(); }
        if (i == 2 || i == 4) word();
    }
    here(bulk);
    for (size_t i = 0; i < offsets.size(); ++i)
        patch(b, offsets[i] - 4, read(b, i == 4 ? bulk : offsets[i + 1]) - read(b, offsets[i]));
    word(4); word(2); word(1); word(i32(kUePackageMagic));
    return b;
}

void destruction_body() {
    auto types = std::make_shared<BootstrapRegistry>();
    std::string error;
    check(types->load_text(R"(S : UEReflection { Types = [
        { Path = "/Script/Engine.SkeletalMesh", Kind = "Class", Fields = [
            { Name = "BodySetup", Kind = "ObjectProperty", Target = "/Script/Engine.BodySetup" }] }
        { Path = "/Script/Engine.BodySetup", Kind = "Class" }
    ] })", error), error);
    PackageReadOptions opts;
    opts.reflection = types;
    const auto source = destruction_fixture();
    const auto before = inspect(source);
    LocalExportReceipt receipt;
    Bytes out{42}, prepared;
    std::array<u32, 4> guid{8, 9, 10, 11};
    i32 id = 0;
    auto reject = [&](const Bytes& bytes, size_t owner) {
        i32 untouched = -7;
        check(!prepare_ue_destruction_body(bytes, owner, guid, out, untouched, receipt, error, opts) &&
              !error.empty() && out == Bytes{42} && untouched == -7, "accepted invalid destruction setup");
    };
    reject(source, 0);
    ++guid[3];
    reject(source, 1);
    for (auto offset : {size_t(before.bulk_data_start_offset), size_t(before.exports[1].serial_offset) + 28,
                        size_t(before.export_offset) + 68 + 8, size_t(before.soft_package_offset) - 28}) {
        auto damaged = source;
        damaged[offset] ^= 1;
        reject(damaged, 0);
    }
    check(prepare_ue_destruction_body(source, 0, guid, prepared, id, receipt, error, opts), error);
    ++guid[3];
    reject(prepared, 0);
    const auto after = inspect(prepared);
    check(id == 6 && prepared.size() == source.size() + 108 && after.exports.size() == 6 &&
          after.bulk_data_start_offset == before.bulk_data_start_offset + 108 && after.asset_registry_offset == before.asset_registry_offset + 76 &&
          read(prepared, after.asset_registry_offset - 4) == before.soft_package_offset + 76 &&
          read(prepared, after.generation_name_count_pos - 4) == 6 && read(prepared, after.soft_package_offset - 24) == 6 &&
          std::equal(source.begin() + before.bulk_data_start_offset, source.end(), prepared.begin() + after.bulk_data_start_offset),
          "destruction setup directory or bulk data");
    PackageData pkg;
    check(read_ue_uasset(prepared, pkg, error, opts) && pkg.exports[5].object_name == "BodySetup_2" &&
          pkg.exports[5].outer_index == 1 && pkg.exports[5].raw_tail[24] == 12, "new body name, owner or GUID");
    ExportRewrite change;
    auto assign = [&](std::string literal, bool structural) {
        const auto v = text::parse_text("Value = " + literal);
        return !v.diags.has_errors() && prepare_field_edit(pkg, 0, {"BodySetup", 0, "ObjectProperty", v.model,
            v.model.value_of_entry(v.model.root_entries.at(0)), nullptr, structural, 2}, change, error);
    };
    check(!assign("null", true) && !assign("\"Export:6:BodySetup_1\"", true) && !assign("\"Export:6:BodySetup_2\"", false),
          "unverified mesh body assignment");
    check(assign("\"Export:6:BodySetup_2\"", true), error);
    Bytes bound;
    check(rewrite_ue_uasset_exports(prepared, std::span(&change, 1), bound, error, opts) && prepared != bound &&
          !receipt.restore(bound, out, error) && out == Bytes{42}, "body receipt requires releasing the reference first");
    check(receipt.restore(prepared, out, error) && out == source, "destruction setup directory reversal");
}

void run() {
    soft_paths(1);
    soft_paths(32);
    blueprint_registration(false);
    blueprint_registration(true);
    destruction_body();
    local_expressions();
    local_context();
    for (auto type : {"NewRow", "LongerReplacementRow", "Other"}) table_registry(type);
    const auto base = fixture(true), target = fixture(false);
    const auto initial = inspect(base);
    const std::string path = "/Game/Example/PM_B.PM_B";
    Bytes output;
    std::string error;
    i32 index = 0;
    check(ensure_ue_uasset_import(base, 0, -4, path, target, output, index, error), error);
    reference_imports(base, target, output, path);
    const auto moved = inspect(output);
    PackageData package;
    check(read_ue_uasset(output, package, error), error);
    check(index == -34 && package.imports.size() == 34 && package.imports[33].outer_index == -33 &&
          package.imports[33].object_name == "PM_B" && package.imports[32].object_name == "/Game/Example/PM_B", "new imports");
    check(!std::memcmp(base.data() + initial.import_offset, output.data() + moved.import_offset, 32 * 40), "old import identity");
    const auto row = package.summary.depends_offset;
    check(read(output, row) == 2 && read(output, row + 4) == -4 && read(output, row + 8) == -34, "additive DependsMap");
    const auto bits = read<u64>(output, moved.asset_registry_offset);
    check(read(output, bits) == 34 && read(output, bits + 4) == 15 && read(output, bits + 8) == 3, "cross-word game bits");
    check(!std::memcmp(base.data() + read<u64>(base, initial.asset_registry_offset) + 8, output.data() + bits + 12, 24), "soft and extra dependencies");
    check(read(output, moved.asset_registry_offset - 4) == moved.thumbnail_offset - 12, "thumbnail relocation");
    check(read(output, moved.generation_name_count_pos) == moved.name_count && moved.names_ref_count == 13, "header-only names");
    check(read(output, moved.import_count_pos + 12) == row && read(output, moved.import_count_pos + 20) == row, "cell offsets");
    Bytes again;
    check(ensure_ue_uasset_import(output, 0, -4, path, target, again, index, error) && again == output, "idempotent reuse");
    Bytes existing = output;
    patch(existing, bits + 8, 0);
    patch(existing, row + 8, -2);
    check(update_package_saved_hash(existing, moved), "rehash existing");
    check(ensure_ue_uasset_import(existing, 0, -4, path, target, again, index, error), error);
    check(index == -34 && again.size() == output.size() + 4 && read(again, bits + 12) == 3 &&
          read(again, row + 12) == -34, "repair existing import dependency and bits");
    Bytes sentinel{42};
    index = 17;
    auto reject = [&](const Bytes& source, const Bytes& dest) {
        check(!ensure_ue_uasset_import(source, 0, -4, path, dest, sentinel, index, error) &&
              !error.empty() && sentinel == Bytes{42} && index == 17, "refusal is transactional");
    };
    reject(base, base);
    Bytes wrong = target;
    const auto target_layout = inspect(target);
    patch(wrong, target_layout.import_offset + 60, 5);
    check(update_package_saved_hash(wrong, target_layout), "rehash wrong class");
    reject(base, wrong);
    Bytes damaged = base;
    patch(damaged, read<u64>(base, initial.asset_registry_offset), 31);
    check(update_package_saved_hash(damaged, initial), "rehash damaged bits");
    reject(damaged, target);
    damaged = base;
    patch(damaged, initial.asset_registry_offset - 4, 1);
    check(update_package_saved_hash(damaged, initial), "rehash damaged thumbnail");
    reject(damaged, target);
    std::vector<i32> ids;
    const std::array<std::string, 1> new_names{"Added"};
    check(!append_ue_uasset_names(damaged, new_names, sentinel, ids, error) && sentinel == Bytes{42}, "unsafe thumbnail refused");
    check(append_ue_uasset_names(base, new_names, again, ids, error), error);
    const auto named = inspect(again);
    check(read(again, named.generation_name_count_pos) == named.name_count &&
          read(again, named.asset_registry_offset - 4) == named.thumbnail_offset - 12 &&
          read(again, named.import_count_pos + 12) == named.export_offset + 112, "general NameMap relocation");
}
}

int main() {
    try { run(); }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
    return 0;
}
