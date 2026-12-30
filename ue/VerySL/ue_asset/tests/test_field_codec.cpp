#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include "vsl/ext/ue_asset/data_block.hpp"
#include "vsl/ext/ue_asset/package.hpp"
#include "vsl/ext/ue_asset/package_edit.hpp"
#include "vsl/ext/ue_asset/tagged_props.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"
#include "../src/package/field_codec.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <limits>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using namespace vsl;
using namespace vsl::ext::ue_asset;
using Buffer = std::vector<u8>;
using Types = std::vector<PropertyTypeNode>;

void check(bool ok, const std::string& message) {
    if (!ok) throw std::runtime_error(message);
}

template<class T> void put(Buffer& bytes, T v) {
    bytes.resize(bytes.size() + sizeof(T));
    std::memcpy(bytes.data() + bytes.size() - sizeof(T), &v, sizeof(T));
}
void append(Buffer& a, const Buffer& b) { a.insert(a.end(), b.begin(), b.end()); }

struct Fixture {
    PackageData pkg;
    std::string error;
    Fixture() {
        pkg.names = {"None", "Header", "Flag", "Body", "One", "Two", "StructProperty", "Record", "BoolProperty",
                     "StrProperty", "TextProperty", "MapProperty", "NameProperty", "OpaqueProperty"};
        pkg.soft_object_paths = {"", "/Game/Demo.First", "/Game/Demo.Second"};
        pkg.exports.resize(1);
        pkg.exports[0].object_name = "Widget";
    }
    TaggedProperty decode(Types types, Buffer data, u8 flags = 0) {
        PropertyWriteSpec spec;
        spec.name = "Body";
        spec.type_nodes = std::move(types);
        spec.payload = std::move(data);
        spec.flags = flags;
        std::vector<std::string> required;
        collect_required_names(spec, required);
        for (const auto& s : required) if (std::find(pkg.names.begin(), pkg.names.end(), s) == pkg.names.end()) pkg.names.push_back(s);
        Buffer bytes;
        check(encode_struct_property_payload(pkg, std::span(&spec, 1), bytes, error), "fixture tag: " + error);
        auto size = bytes.size();
        bytes.insert(bytes.end(), {4, 5, 6});
        TaggedPropertyBlock block;
        check(decode_struct_fields(pkg, bytes, block, error) && block.props.size() == 1 && block.remaining_tail.empty() &&
              block.bytes_consumed == size, "struct boundary: " + error);
        return std::move(block.props.front());
    }
    Buffer encode(const TaggedProperty& p, std::string value, bool success = true, bool structural = false,
                  field_detail::EditContext context = {}) {
        auto parsed = text::parse_text("Value = " + value + "\n");
        auto& m = parsed.model;
        check(!parsed.diags.has_errors() && m.root_entries.size() == 1, "invalid projection: " + value);
        Buffer result = {42};
        const auto id = m.value_of_entry(m.root_entries.front());
        const bool ok = structural || context.owner ? field_detail::encode_edit_value(pkg, p, m, id, result, error, structural, nullptr, context)
                                                    : encode_field_value(pkg, p, m, id, result, error);
        check(ok == success && (ok || (!error.empty() && result == Buffer{42})), "unexpected edit result: " + value + " / " + error);
        return result;
    }
    void roundtrip(const TaggedProperty& p) {
        check(!p.vsl_value.starts_with("\"hex:") && encode(p, p.vsl_value) == p.raw_value, "not reversible: " + p.type_display);
    }
};

void text_and_map() {
    Fixture f;
    f.pkg.summary.custom_versions.push_back({resolve_custom_version_key("FortniteMainBranch"), 260, "FortniteMainBranch"});
    Buffer b;
    put(b, 8u); put(b, u8(0));
    append(b, encode_fstring_bytes("Scope"));
    append(b, encode_fstring_bytes("Id"));
    append(b, encode_fstring_bytes("Old"));
    append(b, encode_fstring_bytes("Note"));
    auto p = f.decode({{"TextProperty", 0}}, b);
    f.roundtrip(p);
    check(p.vsl_value.find("DevNotes = \"Note\"") != std::string::npos, "versioned text notes");
    Buffer ordered;
    put(ordered, 0u); put(ordered, u8(2)); append(ordered, b); put(ordered, 1u); put(ordered, u8(4));
    put(ordered, 0u); put(ordered, u8(255)); put(ordered, 1u); append(ordered, encode_fstring_bytes("sample"));
    const auto format = f.decode({{"TextProperty", 0}}, ordered);
    f.roundtrip(format);
    const field_detail::EditContext ctx{&f.pkg.exports.front()};
    const auto none = f.encode(p, "{ History = \"None\", Invariant = \"English\" }", true, false, ctx);
    check(none[0] == 8 && none[4] == 255 && f.encode(f.decode(p.type_nodes, none), p.vsl_value, true, false, ctx) == b,
          "text record conversion keeps flags and reverses");
    f.encode(p, "{ History = \"None\", Source = \"English\" }", false, false, ctx);
    auto named_text = format.vsl_value;
    named_text.replace(named_text.find("OrderedFormat"), 13, "NamedFormat");
    named_text.insert(named_text.find("Text = {"), "Name = \"0\", ");
    const auto named = f.encode(format, named_text, true, false, ctx);
    check(f.encode(f.decode(format.type_nodes, named), format.vsl_value, true, false, ctx) == ordered, "positional arguments round trip");
    named_text.replace(named_text.find("\"0\""), 3, "\"Title\"");
    f.encode(format, named_text, false, false, ctx);
    auto alternate = named;
    const auto name_pos = 5 + b.size() + 4;
    alternate.erase(alternate.begin() + name_pos, alternate.begin() + name_pos + 6);
    alternate.insert(alternate.begin() + name_pos, {254,255,255,255,48,0,0,0});
    f.roundtrip(f.decode(format.type_nodes, alternate));
    Buffer pattern;
    put(pattern, 0u); put(pattern, u8(1)); put(pattern, 0u); put(pattern, u8(255)); put(pattern, 1u);
    append(pattern, encode_fstring_bytes("{A} - {B} - {A}"));
    put(pattern, 2u);
    for (auto key : {"A", "B"}) { append(pattern, encode_fstring_bytes(key)); put(pattern, u8(0)); put(pattern, i64(3)); }
    const auto label = f.decode(format.type_nodes, pattern);
    f.roundtrip(label);
    auto renamed = label.vsl_value;
    renamed.replace(renamed.find("\"A\""), 3, "\"Count\"");
    const field_detail::EditContext structural{&f.pkg.exports.front(), nullptr, true};
    f.encode(label, renamed, false, true, structural);
    renamed.replace(renamed.find("{A}"), 3, "{Count}");
    f.encode(label, renamed, false, true, structural);
    renamed.replace(renamed.find("{A}"), 3, "{Count}");
    f.encode(label, renamed, false, false, ctx);
    const auto paired = f.encode(label, renamed, true, true, structural);
    check(f.encode(f.decode(format.type_nodes, paired), label.vsl_value, true, true, structural) == pattern, "rename every placeholder");
    renamed.replace(renamed.find("\"B\""), 3, "\"count\"");
    renamed.replace(renamed.find("{B}"), 3, "{count}");
    f.encode(label, renamed, false, true, structural);
    auto orphan = label.vsl_value;
    orphan.replace(orphan.find("{A}"), 3, "{X}");
    f.encode(label, orphan, false, true, structural);
    const std::string positional = "{ History = \"OrderedFormat\", Format = { History = \"None\", Invariant = \"{0} - {1} - {0}\" }, "
                                   "Arguments = [{ Int = 3 }, { Int = 3 }] }";
    f.encode(label, positional, false, false, ctx);
    const auto converted = f.encode(label, positional, true, true, structural);
    const auto ordered_label = f.decode(format.type_nodes, converted);
    check(f.encode(ordered_label, label.vsl_value, true, true, structural) == pattern, "preserve named argument bindings across histories");
    f.encode(ordered_label, label.vsl_value, false, false, ctx);
    for (const auto& invalid : {"{A} - {B} - {A}", "{0} - {0} - {0}", "{0} - {1}", "{0} - {1} - `{0}", "{0} - {1} - {0}|plural"}) {
        auto bad = positional;
        bad.replace(bad.find("{0}"), 15, invalid);
        f.encode(label, bad, false, true, structural);
    }
    auto empty = p.vsl_value;
    empty.replace(empty.find("Scope"), 5, "");
    for (int version : {516, 520}) {
        auto pkg = f.pkg;
        pkg.summary.ue4_version = version;
        pkg.summary.ue5_version = 0;
        const auto model = text::parse_text("Value = " + empty).model;
        Buffer encoded;
        check(encode_field_value(pkg, p, model, model.value_of_entry(model.root_entries.front()), encoded, f.error) &&
              encoded.at(5) == (version >= 520) && encoded.size() == b.size() - (version >= 520 ? 5 : 6), "versioned empty text key");
    }
    b[4] = 9;
    auto unsupported = f.decode(p.type_nodes, b);
    check(unsupported.opaque_value && unsupported.vsl_value.starts_with("\"hex:"), "unhandled history not interpreted");
    check(!f.decode({{"StrProperty", 0}}, encode_fstring_bytes("hex:aa")).opaque_value, "literal hex string");
    f.encode(unsupported, p.vsl_value, false);
    Buffer map;
    put(map, 1u); put(map, 5u); put(map, 0u); put(map, 1u); put(map, 4u); put(map, 2u); append(map, p.raw_value);
    auto m = f.decode({{"MapProperty", 2}, {"NameProperty", 0}, {"TextProperty", 0}}, map, 8);
    f.roundtrip(m);
    auto edited = m.vsl_value;
    edited.replace(edited.find("Old"), 3, "New 😀");
    auto changed = f.encode(m, edited);
    check(changed.size() > map.size() && f.decode(m.type_nodes, changed, 8).vsl_value == edited, "map text resize");
    edited.replace(edited.find("One_1"), 5, "Two_1");
    f.encode(m, edited, false);
    map.pop_back();
    f.encode(f.decode(m.type_nodes, map), m.vsl_value, false);
    Buffer guid(40, 0);
    guid[4] = 1;
    auto g = f.decode({{"MapProperty", 2}, {"StructProperty", 1}, {"Guid", 0}, {"StructProperty", 1}, {"Guid", 0}}, guid);
    f.roundtrip(g);
    auto next = g.vsl_value;
    next[next.rfind('0')] = '1';
    check(f.decode(g.type_nodes, f.encode(g, next)).vsl_value == next, "GUID map edit");
}

void null_slots() {
    Fixture f;
    f.pkg.summary.ue5_version = 1017;
    f.pkg.imports = {{"/Script/CoreUObject", "Package", 0, "/Script/Engine", "", false},
                     {"/Script/CoreUObject", "Class", -1, "WorldSettings", "", false}};
    f.pkg.exports[0].class_index = -2;
    auto types = std::make_shared<BootstrapRegistry>();
    check(types->load_text(R"(package /ue/reflection
        Snapshot : /ue/bootstrap/reflection/UEReflection {
            Version = 3
            Types = [{ Path = "/Script/Engine.WorldSettings", Kind = "Class", Fields = [
                { Name = "BookmarkArray", Kind = "ArrayProperty", Element = { Name = "Entry", Kind = "ObjectProperty", Target = "/Script/Engine.BookmarkBase" } }] }]
        })", f.error), "slot reflection");
    f.pkg.reflection = types;
    const auto* decl = types->find_property("/Script/Engine.WorldSettings", "BookmarkArray");
    field_detail::EditContext ctx{&f.pkg.exports[0], decl, true};
    auto list = f.decode({{"ArrayProperty", 1}, {"ObjectProperty", 0}}, {2,0,0,0,0,0,0,0,0,0,0,0});
    f.encode(list, "[]", false, true, ctx);
    list.name = "BookmarkArray";
    f.encode(list, "[]", false, true);
    f.encode(list, "[null]", false, true, ctx);
    auto empty = f.decode(list.type_nodes, f.encode(list, "[]", true, true, ctx));
    empty.name = list.name;
    check(empty.raw_value == Buffer(4), "null list clear");
    f.encode(empty, list.vsl_value, false, true, ctx);
    ctx.restoring = true;
    check(f.encode(empty, list.vsl_value, true, true, ctx) == list.raw_value, "restore all nulls");
    f.encode(empty, "[\"Export:1:Widget\"]", false, true, ctx);
    ctx.restoring = false;
    list.raw_value[8] = 1;
    f.encode(list, "[]", false, true, ctx);
}

void container_edits() {
    Fixture f;
    f.pkg.summary.ue5_version = 1012;
    auto edit = [&](const TaggedProperty& p, const std::string& value, bool ok = true) {
        return f.encode(p, value, ok, true);
    };
    auto change = [&](const TaggedProperty& p, const std::string& value) {
        f.roundtrip(p);
        check(edit(p, p.vsl_value) == p.raw_value, "opt-in no-op must preserve original payload");
        f.encode(p, value, false);
        auto changed = f.decode(p.type_nodes, edit(p, value), p.flags);
        check(f.error.empty() && changed.vsl_value == value && edit(changed, p.vsl_value) == p.raw_value,
              "container edit and restore: " + value);
        return changed;
    };
    auto array = [&](const std::string& type) { return f.decode({{"ArrayProperty", 1}, {type, 0}}, Buffer(4)); };
    auto set = [&](const std::string& type) { return f.decode({{"SetProperty", 1}, {type, 0}}, Buffer(8)); };
    auto tags = change(array("NameProperty"), "[\"One\", \"Two\"]");
    check(tags.raw_value == Buffer{2,0,0,0,4,0,0,0,0,0,0,0,5,0,0,0,0,0,0,0}, "FName array wire layout");
    change(tags, "[\"Two\"]");
    edit(tags, "[\"Unknown\"]", false);
    auto numbered = f.decode(tags.type_nodes, {1,0,0,0,4,0,0,0,3,0,0,0}, 8);
    change(numbered, "[\"Two\", \"One_2\"]");
    change(array("BoolProperty"), "[true, false]");
    change(array("FloatProperty"), "[1.25, -0.5]");
    change(array("StrProperty"), "[\"例\", \"\"]");
    edit(array("Int8Property"), "[128]", false);
    edit(array("FloatProperty"), "[1.0e80]", false);
    edit(array("BoolProperty"), "[1]", false);
    edit(array("ObjectProperty"), "[null]", false);
    edit(array("StructProperty"), "[{}]", false);
    edit(set("FloatProperty"), "[0.0]", false);
    auto ints = change(set("IntProperty"), "[3, -1]");
    change(ints, "[2, 4]");
    edit(ints, "[3, 3]", false);
    auto strings = change(set("StrProperty"), "[\"猫\", \"A\"]");
    edit(strings, "[\"猫\", \"猫\"]", false);
    edit(strings, "[\"猫A\", \"猫a\"]", false);
    f.pkg.names.insert(f.pkg.names.end(), {"ONE", "例"});
    auto names = change(set("NameProperty"), "[\"One\", \"Two\"]");
    edit(names, "[\"One\", \"ONE\"]", false);
    edit(names, "[\"例\"]", false);
    const Types type{{"MapProperty", 2}, {"IntProperty", 0}, {"StrProperty", 0}};
    auto map = change(f.decode(type, Buffer(8)), "[{ key = 2, val = \"初\" }]");
    change(map, "[{ key = 3, val = \"changed\" }]");
    change(map, "[{ key = 2, val = \"初\" }, { key = 4, val = \"x\" }]");
    edit(map, "[{ key = 4, val = \"x\" }, { key = 4, val = \"y\" }]", false);
    edit(map, "[{ val = \"x\", key = 4 }]", false);
    edit(map, "[{ key = 4, val = 0 }]", false);
    auto removed = f.decode(type, {1,0,0,0,1,0,0,0,0,0,0,0});
    f.roundtrip(removed);
    edit(removed, "{ Removed = [1], Entries = [{ key = 2, val = \"x\" }] }", false);
    edit(removed, "[]", false);
    auto invalid = tags;
    invalid.raw_value.pop_back();
    edit(invalid, "[]", false);
    invalid = tags;
    invalid.raw_value.push_back(0);
    edit(invalid, "[]", false);
    invalid = tags;
    invalid.name = "SourceModels";
    edit(invalid, "[]", false);
    invalid = tags;
    invalid.is_legacy_tag = true;
    edit(invalid, "[]", false);
}

void edit_export_tags() {
    Fixture f;
    f.pkg.summary.ue5_version = 1012;
    f.pkg.names.insert(f.pkg.names.end(), {"Tags", "ArrayProperty"});
    PropertyWriteSpec field;
    field.name = "Tags";
    field.type_nodes = {{"ArrayProperty", 1}, {"NameProperty", 0}};
    auto wire = [&](Buffer data) {
        field.payload = std::move(data);
        Buffer bytes;
        check(encode_struct_property_payload(f.pkg, std::span(&field, 1), bytes, f.error), "encode Tags");
        bytes.insert(bytes.begin(), 0);
        bytes.insert(bytes.end(), {0xab, 0xcd});
        return bytes;
    };
    auto& exp = f.pkg.exports.front();
    const auto original = wire({1,0,0,0,4,0,0,0,0,0,0,0});
    exp.raw_tail = original;
    exp.script_end_offset = original.size() - 2;
    const auto parsed = text::parse_text("Value = [\"One\", \"Two\"]");
    const auto& m = parsed.model;
    FieldEdit edit{"Tags", -1, "ArrayProperty", m, m.value_of_entry(m.root_entries.front())};
    ExportRewrite out{7, {42}};
    check(!prepare_field_edit(f.pkg, 0, edit, out, f.error) && out.bytes == Buffer{42}, "default rejects Tags resize");
    edit.allow_container_changes = true;
    const bool ok = prepare_field_edit(f.pkg, 0, edit, out, f.error);
    check(ok && exp.raw_tail == original && out.update_script_offsets && out.script_end_offset == exp.script_end_offset + 8 &&
          out.bytes == wire({2,0,0,0,4,0,0,0,0,0,0,0,5,0,0,0,0,0,0,0}), "resize Tags through FieldEdit: " + f.error);
    auto twice = [&](const Buffer& second) {
        Buffer combined(original.begin(), original.end() - 10);
        combined.insert(combined.end(), second.begin() + 1, second.end());
        return combined;
    };
    const auto expected = twice(out.bytes);
    exp.raw_tail = twice(original);
    exp.script_end_offset = exp.raw_tail.size() - 2;
    check(!prepare_field_edit(f.pkg, 0, edit, out, f.error), "reject ambiguous duplicate tag");
    edit.ordinal = 1;
    check(prepare_field_edit(f.pkg, 0, edit, out, f.error) && out.bytes == expected, "exact ordinal selects only second tag: " + f.error);
    edit.array_index = 1;
    check(!prepare_field_edit(f.pkg, 0, edit, out, f.error), "ordinal cannot bypass array index");
    edit.array_index = -1;
    edit.path = "Other";
    check(!prepare_field_edit(f.pkg, 0, edit, out, f.error), "ordinal cannot bypass name");
    edit.path = "Tags";
    edit.ordinal = 2;
    check(!prepare_field_edit(f.pkg, 0, edit, out, f.error), "out of range ordinal");
}

void nested_fields() {
    Fixture f;
    std::vector<PropertyWriteSpec> fields(3);
    fields[0].name = "Flag"; fields[0].type_nodes = {{"BoolProperty", 0}}; fields[0].bool_val = true;
    fields[1].name = "Header"; fields[1].type_nodes = {{"OpaqueProperty", 0}}; fields[1].payload = {1, 2};
    fields[2].name = "Body"; fields[2].type_nodes = {{"StrProperty", 0}}; fields[2].payload = encode_fstring_bytes("A");
    Buffer inner;
    check(encode_struct_property_payload(f.pkg, fields, inner, f.error), "nested fixture");
    Buffer data;
    put(data, 1u); put(data, 1u); append(data, inner);
    auto p = f.decode({{"OptionalProperty", 1}, {"ArrayProperty", 1}, {"StructProperty", 1}, {"Record", 0}}, data, 8);
    f.roundtrip(p);
    check(!p.opaque_value && p.has_opaque_children, "explicit nested raw fallback");
    const auto parsed = text::parse_text("Value = " + p.vsl_value);
    const auto& model = parsed.model;
    std::vector<std::string> seen;
    const field_detail::TagVisitor visit{[&](u32 id, const TaggedProperty& child, bool decoded) {
        check(id && id < model.values.size() && decoded == (child.name != "Header"), "nested raw tag identity");
        seen.push_back(child.name);
    }, {}};
    Buffer copy;
    check(!parsed.diags.has_errors() && field_detail::encode_edit_value(f.pkg, p, model, model.value_of_entry(model.root_entries.at(0)),
          copy, f.error, false, &visit) && copy == data && seen == std::vector<std::string>{"Flag", "Header", "Body"},
          "raw child remains distinct from the following string");
    std::string edit = "{ Value = [{ Flag = false, Header = \"hex:0102\", Body = \"Extended\" }] }";
    auto changed = f.encode(p, edit);
    check(f.decode(p.type_nodes, changed, 8).vsl_value == edit, "nested bool and FString edit");
    edit.replace(edit.find("0102"), 4, "0103");
    f.encode(p, edit, false);
    f.encode(p, "{ Value = [] }", false);
    f.encode(p, "{ }", false);
    data[0] = 2;
    check(f.decode(p.type_nodes, data).vsl_value.starts_with("\"hex:"), "invalid present flag");
    auto none = f.decode({{"OptionalProperty", 1}, {"FloatProperty", 0}}, Buffer(4));
    f.roundtrip(none);
    f.encode(none, "{ Value = 1.0 }", false);
    Buffer present;
    put(present, 1u); put(present, 55.0f);
    auto optional = f.decode(none.type_nodes, present);
    auto modified = f.decode(none.type_nodes, f.encode(optional, "{ Value = 17.0 }"));
    check(modified.vsl_value == "{ Value = 17.0 }" && f.encode(modified, optional.vsl_value) == present,
          "existing optional value can be changed and restored");
    f.encode(optional, "{}", false);
    check(f.encode(none, optional.vsl_value, true, true) == present &&
          f.encode(optional, "{}", true, true) == none.raw_value, "explicit scalar optional insert and clear");
    f.encode(none, "[1.0]", false, true);
    f.encode(none, "{ Other = 1.0 }", false, true);
    f.encode(none, "{ Value = 1.0, Extra = 1.0 }", false, true);
    f.encode(none, "{ Value = 1e80 }", false, true);
    f.encode(p, "{}", false, true);
    auto malformed = none;
    malformed.raw_value[0] = 2;
    f.encode(malformed, "{}", false, true);
    auto native = f.decode({{"StructProperty", 1}, {"Record", 0}}, inner, 8);
    check(native.vsl_value.starts_with("\"hex:"), "native flag prevents tagged guess");
    f.encode(native, "{}", false);
    f.pkg.names.push_back("bHasStaticPermutationResource");
    fields[0].name = "bHasStaticPermutationResource";
    fields.erase(fields.begin() + 1);
    check(encode_struct_property_payload(f.pkg, fields, inner, f.error), "selector fixture");
    auto guarded = f.decode({{"StructProperty", 1}, {"Record", 0}}, inner);
    f.roundtrip(guarded);
    f.encode(guarded, "{ bHasStaticPermutationResource = false, Body = \"B\" }", false);
    f.encode(guarded, "{ bHasStaticPermutationResource = .true, Body = \"B\" }", false);
    check(f.encode(guarded, "{ bHasStaticPermutationResource = true, Body = \"B\" }") != inner,
          "unchanged layout selector permits a sibling edit");
}

void pin_types() {
    Fixture f;
    for (auto key : {"FrameworkObject", "ReleaseObject", "UE5ReleaseStream"})
        f.pkg.summary.custom_versions.push_back({resolve_custom_version_key(key), 37, key});
    const Types type{{"StructProperty", 1}, {"EdGraphPinType", 1}, {"/Script/Engine", 0}};
    Buffer bytes(69);
    bytes[0] = 4;
    auto pin = f.decode(type, bytes, 8);
    f.roundtrip(pin);
    check(pin.is_layout_selector() && !pin.can_remove(), "pin type is protected");
    auto changed = pin.vsl_value;
    changed.replace(changed.find("One"), 3, "Two");
    f.encode(pin, changed, false);
    const field_detail::EditContext ctx{&f.pkg.exports.front()};
    f.encode(pin, changed, false, false, ctx);
    f.pkg.names.insert(f.pkg.names.end(), {"bool", "int", "object"});
    changed = pin.vsl_value;
    changed.replace(changed.find("One"), 3, "bool");
    const auto valid = f.decode(type, f.encode(pin, changed, true, false, ctx), 8);
    check(valid.vsl_value == changed, "editable pin category");
    auto swap = [&](std::string from, std::string to, bool ok) {
        auto value = valid.vsl_value;
        value.replace(value.find(from), from.size(), to);
        const auto data = f.encode(valid, value, ok, false, ctx);
        if (ok) check(f.encode(f.decode(type, data, 8), valid.vsl_value, true, false, ctx) == valid.raw_value, "inverse pin edit");
    };
    swap("bool", "int", true);
    swap("Const = false", "Const = true", true);
    swap("Weak = false", "Weak = true", false);
    swap("bool", "object", false);
    swap("Container = 0", "Container = 3", false);
    swap("MemberParent = 0", "MemberParent = 1", false);
    auto registry = std::make_shared<BootstrapRegistry>();
    check(registry->load_text(R"(package /ue/reflection
        Snapshot : /ue/bootstrap/reflection/UEReflection {
            Version = 3
            Types = [{ Path = "/Script/Engine.ActorBeginOverlapSignature__DelegateSignature", Kind = "Delegate", Flags = "0x00130000" }]
        })", f.error), "delegate type: " + f.error);
    f.pkg.reflection = registry;
    f.pkg.imports.push_back({"/Script/CoreUObject", "Package", 0, "/Script/Engine", "", false});
    auto bind = [&](std::string category, std::string name, bool guid, bool ok) {
        std::vector<std::string> names;
        const field_detail::EditContext extend{&f.pkg.exports.front(), nullptr, false, &names};
        std::string text = valid.vsl_value;
        auto set = [&](std::string a, std::string b) { text.replace(text.find(a), a.size(), b); };
        set("\"bool\"", field_detail::quote(category));
        set("MemberParent = 0", "MemberParent = -1");
        set("Member = \"None\"", "Member = " + field_detail::quote(name));
        if (guid) set("MemberGuid = \"0", "MemberGuid = \"1");
        const auto data = f.encode(valid, text, ok, false, extend);
        if (!ok) { check(names.empty(), "invalid delegate extended names"); return; }
        check(names == std::vector<std::string>{category, name}, "pin names missing");
        f.pkg.names.insert(f.pkg.names.end(), names.begin(), names.end());
        const auto rebound = f.decode(type, data, 8);
        check(rebound.vsl_value == text && f.encode(rebound, valid.vsl_value, true, false, ctx) == valid.raw_value,
              "delegate readback and inverse");
    };
    const std::string signature = "ActorBeginOverlapSignature__DelegateSignature";
    bind("mcdelegate", signature, true, false);
    bind("mcdelegate", "Unknown__DelegateSignature", false, false);
    bind("delegate", signature, false, false);
    bind("mcdelegate", signature, false, true);
    check(f.decode(type, bytes).opaque_value, "pin requires native origin");
    auto wrong = type;
    wrong.back().name = "/Script/Test";
    check(f.decode(wrong, bytes, 8).opaque_value, "pin requires engine module");
    bytes[20] = 4;
    check(f.decode(type, bytes, 8).opaque_value, "invalid pin container");
    bytes[20] = 3;
    bytes.insert(bytes.begin() + 21, 32, 0);
    bytes[21] = 5;
    auto map = f.decode(type, bytes, 8);
    f.roundtrip(map);
    std::string projected;
    std::vector<i32> indices;
    check(field_detail::project_references(f.pkg, map, [&](i32 index) {
        indices.push_back(index);
        return "null";
    }, projected) && indices == std::vector<i32>{0, 0, 0} && projected.find("Container = 3") != std::string::npos &&
          projected.find("MemberParent = null") != std::string::npos, "pin object slots only");
    check(map.vsl_value.find("ValueType = { Category = \"Two\"") != std::string::npos, "map value type");
    Buffer array;
    put(array, 2u); append(array, pin.raw_value); append(array, bytes);
    auto types = type;
    types.insert(types.begin(), {"ArrayProperty", 1});
    f.roundtrip(f.decode(types, array));
    bytes.push_back(0);
    check(f.decode(type, bytes, 8).opaque_value, "trailing pin data");
    for (size_t n = 0; n < map.raw_value.size(); ++n)
        check(f.decode(type, Buffer(bytes.begin(), bytes.begin() + n), 8).opaque_value, "truncated map pin");
    Fixture old;
    old.pkg.summary.custom_versions.push_back({resolve_custom_version_key("BlueprintsObject"), 6, "BlueprintsObject"});
    Buffer conflict(64);
    conflict[16] = 1;
    const auto legacy = old.decode(type, conflict, 8);
    check(!legacy.opaque_value && legacy.vsl_value.find("SinglePrecision") == std::string::npos &&
          legacy.vsl_value.find("ObjectWrapper") == std::string::npos, "legacy set pin has no virtual fields");
    old.roundtrip(legacy);
    auto extra = legacy.vsl_value;
    extra.insert(extra.find("Container ="), "ObjectWrapper = false, ");
    old.encode(legacy, extra, false);
    extra = legacy.vsl_value;
    extra.insert(extra.find("MemberParent ="), "SinglePrecision = false, ");
    old.encode(legacy, extra, false);
    conflict[20] = 1;
    check(old.decode(type, conflict, 8).opaque_value, "conflicting legacy pin containers");
    old.pkg.summary.ue4_version = 354;
    const auto early = old.decode(type, Buffer(32), 8);
    check(!early.opaque_value && early.vsl_value.find("Const") == std::string::npos &&
          early.vsl_value.find("Member") == std::string::npos, "pin predates member and const fields");
    old.roundtrip(early);
    old.pkg.summary.ue4_version = 522;
    Buffer old_map(84);
    old_map[12] = 1;
    const auto mapped = old.decode(type, old_map, 8);
    check(!mapped.opaque_value && mapped.vsl_value.find("ValueType") != std::string::npos &&
          mapped.vsl_value.find("ObjectWrapper") == std::string::npos, "legacy map value layout");
    old.roundtrip(mapped);
}

void terminal_types() {
    Fixture f;
    auto& pkg = f.pkg;
    auto registry = std::make_shared<BootstrapRegistry>();
    check(registry->load_text(R"(package /ue/reflection
        Snapshot : /ue/bootstrap/reflection/UEReflection {
            Version = 3
            Types = [
                { Path = "/Script/CoreUObject.Object", Kind = "Class" }
                { Path = "/Script/CoreUObject.Class", Kind = "Class", Super = "/Script/CoreUObject.Object" }
                { Path = "/Script/Engine.Actor", Kind = "Class", Super = "/Script/CoreUObject.Object" }
                { Path = "/Script/Engine.EdGraphTerminalType", Kind = "Struct", Fields = [
                    { Name = "TerminalCategory", Kind = "NameProperty" }
                    { Name = "TerminalSubCategory", Kind = "NameProperty" }
                    { Name = "TerminalSubCategoryObject", Kind = "WeakObjectProperty", Target = "/Script/CoreUObject.Object" }
                ] }
            ]
        })", f.error), "terminal reflection: " + f.error);
    pkg.reflection = registry;
    pkg.imports = {{"/Script/CoreUObject", "Package", 0, "/Script/Engine", "", false},
                   {"/Script/CoreUObject", "Class", -1, "Actor", "", false}};
    std::vector<PropertyWriteSpec> specs(3);
    specs[0].name = "TerminalCategory";
    specs[1].name = "TerminalSubCategory";
    specs[2].name = "TerminalSubCategoryObject";
    for (auto& s : specs) {
        const bool object = &s == &specs[2];
        s.type_nodes = {{object ? "ObjectProperty" : "NameProperty", 0}};
        s.payload.resize(object ? 4 : 8);
        pkg.names.push_back(s.name);
    }
    pkg.names.push_back("ObjectProperty");
    Buffer original;
    check(encode_struct_property_payload(pkg, specs, original, f.error), f.error);
    const Types type{{"StructProperty", 1}, {"EdGraphTerminalType", 1}, {"/Script/Engine", 0}};
    const auto p = f.decode(type, original);
    f.roundtrip(p);
    std::vector<std::string> names;
    const field_detail::EditContext ctx{&pkg.exports.front(), nullptr, false, &names};
    const std::string suffix = "\", TerminalSubCategory = \"None\", TerminalSubCategoryObject = \"Import:-2:Actor\" }";
    const auto changed = f.encode(p, "{ TerminalCategory = \"object" + suffix, true, false, ctx);
    check(names == std::vector<std::string>{"object"}, "terminal FName expansion");
    pkg.names.push_back(names.front());
    check(f.encode(f.decode(type, changed), p.vsl_value, true, false, ctx) == original, "terminal inverse");
    f.encode(p, "{ TerminalCategory = \"struct" + suffix, false, false, ctx);
    f.encode(p, "{ TerminalCategory = \"None" + suffix, false, false, ctx);
    f.encode(p, "{ TerminalCategory = \"object\", TerminalSubCategory = \"None\", TerminalSubCategoryObject = null }", false, false, ctx);
}

void niagara_variables() {
    Fixture f;
    auto& pkg = f.pkg;
    auto registry = std::make_shared<BootstrapRegistry>();
    check(registry->load_text(R"(package /ue/reflection
        Snapshot : /ue/bootstrap/reflection/UEReflection {
            Version = 3
            Types = [
                { Path = "/Script/CoreUObject.Object", Kind = "Class" }
                { Path = "/Script/CoreUObject.ScriptStruct", Kind = "Class", Super = "/Script/CoreUObject.Object" }
                { Path = "/Script/CoreUObject.Enum", Kind = "Class", Super = "/Script/CoreUObject.Object" }
                { Path = "/Script/CoreUObject.Class", Kind = "Class", Super = "/Script/CoreUObject.Object" }
                { Path = "/Script/Engine.MaterialInterface", Kind = "Class", Super = "/Script/CoreUObject.Object" }
                { Path = "/Script/Engine.Material", Kind = "Class", Super = "/Script/Engine.MaterialInterface" }
                { Path = "/Script/Niagara.NiagaraUserRedirectionParameterStore", Kind = "Struct", Fields = [
                    { Name = "UserParameterRedirects", Kind = "MapProperty",
                      Key = { Name = "Key", Kind = "StructProperty", Target = "/Script/Niagara.NiagaraVariable" },
                      Value = { Name = "Value", Kind = "StructProperty", Target = "/Script/Niagara.NiagaraVariable" } }
                    { Name = "UObjects", Kind = "ArrayProperty",
                      Element = { Name = "UObjects", Kind = "ObjectProperty", Target = "/Script/CoreUObject.Object" } }
                ] }
                { Path = "/Script/Niagara.NiagaraTypeDefinition", Kind = "Struct", Fields = [
                    { Name = "ClassStructOrEnum", Kind = "ObjectProperty", Target = "/Script/CoreUObject.Object" }
                ] }
                { Path = "/Script/Niagara.ENiagaraExecutionState", Kind = "Enum", Values = [
                    { Name = "ENiagaraExecutionState::Active", Value = "0" }
                    { Name = "ENiagaraExecutionState::MAX", Value = "1" }
                ] }
            ]
        })", f.error), "Niagara types: " + f.error);
    pkg.reflection = registry;
    pkg.imports = {{"/Script/CoreUObject", "Package", 0, "/Script/Niagara", "", false}};
    for (auto name : {"NiagaraFloat", "NiagaraInt32", "NiagaraBool"})
        pkg.imports.push_back({"/Script/CoreUObject", "ScriptStruct", -1, name, "", false});
    pkg.imports.push_back({"/Script/CoreUObject", "Enum", -1, "ENiagaraExecutionState", "", false});
    pkg.summary.custom_versions.push_back({resolve_custom_version_key("Niagara"), 64, "Niagara"});
    const field_detail::EditContext ctx{&pkg.exports.front()};
    auto spec = [](std::string name, Types type, Buffer bytes) {
        PropertyWriteSpec p;
        p.name = std::move(name);
        p.type_nodes = std::move(type);
        p.payload = std::move(bytes);
        return p;
    };
    auto tags = [&](std::vector<PropertyWriteSpec> fields) {
        std::vector<std::string> names;
        for (const auto& p : fields) collect_required_names(p, names);
        for (const auto& s : names) if (std::ranges::find(pkg.names, s) == pkg.names.end()) pkg.names.push_back(s);
        Buffer result;
        check(encode_struct_property_payload(pkg, fields, result, f.error), "variable tag: " + f.error);
        return result;
    };
    Buffer ref;
    put(ref, i32(-2));
    const auto def = tags({spec("ClassStructOrEnum", {{"ObjectProperty", 0}}, ref),
                           spec("UnderlyingType", {{"UInt16Property", 0}}, {2,0}),
                           spec("Flags", {{"ByteProperty", 0}}, {0})});
    Buffer data;
    put(data, 4u); put(data, 0u); append(data, def); put(data, 4u); put(data, 0u);
    const Types type{{"StructProperty",1}, {"NiagaraVariable",1}, {"/Script/Niagara",0}};
    const auto variable = f.decode(type, data, 8);
    f.roundtrip(variable);
    auto change = [&](std::string name, int kind, int flags, std::string hex, bool ok) {
        const auto text = "{ Name = \"One\", Type = { ClassStructOrEnum = \"Import:" + name + "\", UnderlyingType = " +
            std::to_string(kind) + ", Flags = " + std::to_string(flags) + " }, VarData = \"hex:" + hex + "\" }";
        auto encoded = f.encode(variable, text, ok, false, ctx);
        if (ok) {
            const auto p = f.decode(type, encoded, 8);
            check(p.vsl_value == text && f.encode(p, variable.vsl_value, true, false, ctx) == data, "inverse Niagara variable");
        }
    };
    change("-2:NiagaraFloat", 2, 1, "0000803f", true);
    change("-2:NiagaraFloat", 2, 0, "0000c07f", false);
    change("-2:NiagaraFloat", 2, 0, "00", false);
    change("-2:NiagaraFloat", 2, 2, "", false);
    change("-3:NiagaraInt32", 2, 0, "", true);
    change("-4:NiagaraBool", 2, 0, "01000000", false);
    change("-4:NiagaraBool", 2, 0, "ffffffff", true);
    change("-5:ENiagaraExecutionState", 2, 0, "00000000", false);
    change("-5:ENiagaraExecutionState", 3, 0, "01000000", false);
    change("-5:ENiagaraExecutionState", 3, 0, "00000000", true);
    pkg.summary.ue5_version = 1009;
    pkg.summary.custom_versions.front().version = 51;
    const auto legacy = tags({spec("Struct", {{"ObjectProperty",0}}, ref), spec("Enum", {{"ObjectProperty",0}}, Buffer(4))});
    const auto old = tags({spec("TypeDef", {{"StructProperty",1},{"NiagaraTypeDefinition",0}}, legacy),
                           spec("VarData", {{"ArrayProperty",1},{"ByteProperty",0}}, {4,0,0,0,0,0,0,0})});
    const Types old_type{{"StructProperty",1},{"NiagaraVariable",0}};
    const auto tagged = f.decode(old_type, old);
    f.roundtrip(tagged);
    const auto set = [&](std::string structure, bool ok) {
        const auto text = "{ TypeDef = { Struct = \"Import:" + structure + "\", Enum = \"Import:-5:ENiagaraExecutionState\" }, VarData = [0, 0, 0, 0] }";
        auto result = f.encode(tagged, text, ok, false, ctx);
        if (ok) check(f.encode(f.decode(old_type, result), tagged.vsl_value, true, false, ctx) == old, "inverse tagged Niagara variable");
    };
    set("-2:NiagaraFloat", false);
    set("-3:NiagaraInt32", true);
    pkg.summary.custom_versions.front().version = 63;
    const auto slot_type = tags({spec("ClassStructOrEnum", {{"ObjectProperty",0}}, ref),
                                 spec("UnderlyingType", {{"UInt16Property",0}}, {2,0})});
    const auto slot = tags({spec("Offset", {{"IntProperty",0}}, Buffer(4)),
                            spec("TypeDef", {{"StructProperty",1},{"NiagaraTypeDefinition",0}}, slot_type)});
    pkg.names.push_back("SortedParameterOffsets");
    pkg.names.push_back("NiagaraVariableWithOffset");
    Buffer list, element;
    const auto inner = spec("SortedParameterOffsets", {{"StructProperty",1},{"NiagaraVariableWithOffset",0}}, slot);
    check(encode_tagged_property(pkg, inner, element, f.error), "parameter store element: " + f.error);
    put(list, 1u); append(list, element);
    const auto store = tags({spec("SortedParameterOffsets", {{"ArrayProperty",1},{"StructProperty",0}}, list),
                             spec("ParameterData", {{"ArrayProperty",1},{"ByteProperty",0}}, {4,0,0,0,0,0,128,63})});
    const Types store_type{{"StructProperty",1},{"NiagaraParameterStore",0}};
    const auto param = f.decode(store_type, store);
    f.roundtrip(param);
    const auto update = [&](int offset, std::string bytes, bool ok) {
        const auto text = "{ SortedParameterOffsets = [{ Offset = " + std::to_string(offset) +
            ", TypeDef = { ClassStructOrEnum = \"Import:-5:ENiagaraExecutionState\", UnderlyingType = 3 } }], ParameterData = [" + bytes + "] }";
        const auto encoded = f.encode(param, text, ok, false, ctx);
        if (ok) check(f.encode(f.decode(store_type, encoded), param.vsl_value, true, false, ctx) == store, "inverse parameter slot");
    };
    update(0, "0, 0, 128, 63", false);
    update(0, "1, 0, 0, 0", false);
    update(1, "0, 0, 0, 0", false);
    update(0, "0, 0, 0, 0", true);

    pkg.summary.ue4_version = 522;
    pkg.summary.custom_versions.front().version = 51;
    pkg.imports.push_back({"/Script/CoreUObject", "Package", 0, "/Script/Engine", "", false});
    pkg.imports.push_back({"/Script/CoreUObject", "Class", -6, "MaterialInterface", "", false});
    pkg.imports.push_back({"/Script/CoreUObject", "Class", -6, "Material", "", false});
    pkg.imports.push_back({"/Script/Engine", "Material", 0, "Example", "", false});
    const auto user = u32(pkg.names.size());
    pkg.names.insert(pkg.names.end(), {"User.One", "User.Two"});
    auto variable_tags = [&](u32 id, bool has_offset) {
        Buffer name, cls;
        put(name, id); put(name, 0u); put(cls, i32(-7));
        const auto t = tags({spec("Struct", {{"ObjectProperty",0}}, cls), spec("Enum", {{"ObjectProperty",0}}, Buffer(4))});
        std::vector<PropertyWriteSpec> fields;
        if (has_offset) fields.push_back(spec("Offset", {{"IntProperty",0}}, Buffer(4)));
        fields.push_back(spec("Name", {{"NameProperty",0}}, name));
        fields.push_back(spec("TypeDef", {{"StructProperty",1},{"NiagaraTypeDefinition",0}}, t));
        fields.push_back(spec("VarData", {{"ArrayProperty",1},{"ByteProperty",0}}, Buffer(4)));
        return tags(fields);
    };
    Buffer aliases{0,0,0,0,1,0,0,0}, offsets{1,0,0,0};
    append(aliases, variable_tags(4, false));
    append(aliases, variable_tags(user, false));
    auto offset_tag = inner;
    offset_tag.payload = variable_tags(user, true);
    check(encode_tagged_property(pkg, offset_tag, element, f.error), "offset wrapper");
    append(offsets, element);
    const auto raw = tags({spec("UserParameterRedirects", {{"MapProperty",2},{"StructProperty",0},{"StructProperty",0}}, aliases),
                           spec("SortedParameterOffsets", {{"ArrayProperty",1},{"StructProperty",0}}, offsets),
                           spec("UObjects", {{"ArrayProperty",1},{"ObjectProperty",0}}, {1,0,0,0,0,0,0,0})});
    const Types user_store{{"StructProperty",1},{"NiagaraUserRedirectionParameterStore",0}};
    const auto exposed = f.decode(user_store, raw);
    check(exposed.vsl_value.starts_with("{ UserParameterRedirects = [{ key = { Name = \"One\""), "decoded user alias");
    const auto replace = [](std::string s, std::string_view a, std::string_view b, bool all) {
        size_t i = s.find(a);
        check(i != std::string::npos, "expected parameter token " + std::string(a));
        do { s.replace(i, a.size(), b); i = s.find(a, i + b.size()); } while (all && i != std::string::npos);
        return s;
    };
    auto edit = ctx;
    edit.allow_keys = true;
    auto write = [&](const std::string& value, bool ok) {
        return f.encode(exposed, value, ok, true, edit);
    };
    write(replace(exposed.vsl_value, "User.One", "User.Two", false), false);
    write(replace(exposed.vsl_value, "One", "Two", true), true);
    write(replace(exposed.vsl_value, "-7:MaterialInterface", "-8:Material", false), false);
    const auto linked = replace(exposed.vsl_value, "-7:MaterialInterface", "-8:Material", true);
    f.encode(exposed, linked, false, false, ctx);
    const auto alternate = f.decode(user_store, write(linked, true));
    check(alternate.vsl_value == linked && f.encode(alternate, exposed.vsl_value, true, true, edit) == raw, "inverse user aliases");
    write(replace(exposed.vsl_value, "[null]", "[\"Import:-7:MaterialInterface\"]", false), false);
    write(replace(exposed.vsl_value, "[null]", "[\"Import:-9:Example\"]", false), true);
    const auto enumerated = replace(exposed.vsl_value, "-7:MaterialInterface\", Enum = null",
                                    "-3:NiagaraInt32\", Enum = \"Import:-5:ENiagaraExecutionState\"", true);
    write(enumerated, false);
    const auto converted = replace(enumerated, "UObjects = [null]", "ParameterData = [0, 0, 0, 0]", false);
    write(replace(converted, "[0, 0, 0, 0]", "[1, 0, 0, 0]", false), false);
    write(replace(converted, "Offset = 0", "Offset = 1", false), false);
    const auto changed = f.decode(user_store, write(converted, true));
    check(changed.vsl_value == converted, "replaced empty object storage with typed parameter data");
    f.encode(changed, exposed.vsl_value, false, true, edit);
    edit.restoring = true;
    check(f.encode(changed, exposed.vsl_value, true, true, edit) == raw, "inverse parameter storage change");
}

void enums_and_ticks() {
    Fixture f;
    const Types type{{"EnumProperty", 2}, {"Mode", 1}, {"/Script/Test", 0}, {"ByteProperty", 0}};
    auto p = f.decode(type, {4,0,0,0,0,0,0,0});
    f.roundtrip(p);
    f.encode(p, "\"Two\"", false);
    auto index = std::make_shared<BootstrapRegistry>();
    check(index->load_text(R"(package /ue/reflection
        Snapshot : /ue/bootstrap/reflection/UEReflection {
            Version = 3
            Types = [{ Path = "/Script/Test.Mode", Kind = "Enum", Values = [
                { Name = "One", Value = "1" }
                { Name = "Two", Value = "2" }
                { Name = "Header", Value = "0", Hidden = true }
                { Name = "Mode_MAX", Value = "3" }
                { Name = "Mode::MAX", Value = "4" }
                { Name = "Three", Value = "5" }
            ] }]
        })", f.error), "enum snapshot: " + f.error);
    f.pkg.reflection = index;
    check(f.encode(p, "\"Two\"") == Buffer{5,0,0,0,0,0,0,0}, "reflected enum member");
    f.encode(p, "\"Header\"", false);
    f.encode(p, "\"Body\"", false);
    std::vector<std::string> names{"AlreadyPlanned"};
    const field_detail::EditContext ctx{&f.pkg.exports.front(), nullptr, false, &names};
    f.encode(p, "\"Mode_MAX\"", false, false, ctx);
    f.encode(p, "\"Mode::MAX\"", false, false, ctx);
    f.encode(p, "\"Unknown\"", false, false, ctx);
    check(names == std::vector<std::string>{"AlreadyPlanned"}, "refused enum leaves name plan intact");
    const auto third = f.encode(p, "\"Three\"", true, false, ctx);
    check(third[0] == f.pkg.names.size() + 1 && f.encode(p, "\"Three\"", true, false, ctx) == third && names.size() == 2,
          "new enum member has one stable index");
    auto other = type;
    other[2].name = "/Script/Other";
    f.encode(f.decode(other, p.raw_value), "\"Two\"", false);
    for (auto name : {"DateTime", "Timespan"}) {
        const Types t{{"StructProperty", 1}, {name, 1}, {"/Script/CoreUObject", 0}};
        auto time = f.decode(t, Buffer(8), 8);
        f.roundtrip(time);
        auto ticks = f.encode(time, "{ Ticks = 100 }");
        check(ticks.size() == 8 && ticks[0] == 100 && f.encode(f.decode(t, ticks, 8), time.vsl_value) == Buffer(8), "ticks edit and restore");
        if (std::string_view(name) == "DateTime") f.encode(time, "{ Ticks = -1 }", false);
        check(f.decode(t, Buffer(8, 255), 8).opaque_value == (std::string_view(name) == "DateTime"), "negative date");
    }
}

void legacy_enum_edits() {
    Fixture f;
    auto& pkg = f.pkg;
    auto snapshot = std::make_shared<BootstrapRegistry>();
    check(snapshot->load_text(R"(package /ue/reflection
        Snapshot : /ue/bootstrap/reflection/UEReflection {
            Version = 3
            Types = [
                { Path = "/Script/Test.Record", Kind = "Class", Fields = [
                    { Name = "Body", Kind = "EnumProperty", Target = "/Script/Values.Mode" }
                    { Name = "Flag", Kind = "ByteProperty", Target = "/Script/Values.Mode" }
                ] }
                { Path = "/Script/Values.Mode", Kind = "Enum", Values = [
                    { Name = "One", Value = "1" }
                    { Name = "Two", Value = "2" }
                    { Name = "Header", Value = "3", Hidden = true }
                    { Name = "Absent", Value = "4" }
                ] }
            ]
        })", f.error), "legacy enum declaration: " + f.error);
    pkg.summary.ue5_version = 1009;
    pkg.names.insert(pkg.names.end(), {"Mode", "Other", "EnumProperty", "ByteProperty"});
    pkg.imports = {{"/Script/CoreUObject", "Package", 0, "/Script/Test", "", false},
                   {"/Script/CoreUObject", "Class", -1, "Record", "", false}};
    auto& exp = pkg.exports.front();
    exp.class_index = -2;
    PropertyWriteSpec field;
    auto write = [&](std::string value, bool allowed) {
        const auto parsed = text::parse_text("V = \"" + value + "\"");
        const auto& m = parsed.model;
        FieldEdit edit{field.name, field.array_index, field.type_nodes.front().name, m, m.value_of_entry(m.root_entries.at(0))};
        ExportRewrite out{77, {42}};
        f.error.clear();
        const auto ok = prepare_field_edit(pkg, 0, edit, out, f.error);
        check(ok == allowed, "legacy enum edit " + value + ": " + f.error);
        if (!ok) {
            check(!f.error.empty() && out.export_index == 77 && out.bytes == Buffer{42}, "legacy enum rejection is atomic");
            return;
        }
        TaggedPropertyBlock block;
        std::span<const u8> tail;
        auto updated = pkg;
        updated.names.insert(updated.names.end(), out.new_names.begin(), out.new_names.end());
        check(read_export_properties(updated, exp, out.bytes, block, tail, f.error) && block.props.size() == 1 &&
              block.props[0].type_nodes.size() == 2 && block.props[0].vsl_value == "\"" + value + "\"", "legacy enum readback");
        if (value == "Absent") {
            check(out.new_names == std::vector<std::string>{"Absent"}, "only a declared missing enumerator may extend the NameMap");
            return;
        }
        exp.raw_tail = std::move(out.bytes);
    };
    const auto reset = [&] {
        check(encode_struct_property_payload(pkg, std::span(&field, 1), exp.raw_tail, f.error), "legacy enum tag");
    };
    for (const bool byte : {false, true}) {
        field.name = byte ? "Flag" : "Body";
        field.type_nodes = {{byte ? "ByteProperty" : "EnumProperty", 1}, {"Mode", 0}};
        field.payload = {4,0,0,0,0,0,0,0};
        pkg.reflection.reset();
        reset();
        const auto before = exp.raw_tail;
        write("Two", false);
        pkg.reflection = snapshot;
        write("Two", true);
        write("One", true);
        check(exp.raw_tail == before, "legacy enum preserves original tag and index");
        for (auto name : {"Header", "Body", "Unknown"}) write(name, false);
        write("Absent", true);
        pkg.imports[0].object_name = "/Script/Other";
        write("Two", false);
        pkg.imports[0].object_name = "/Script/Test";
        field.array_index = 1; reset(); write("Two", false);
        field.array_index = 0;
        field.type_nodes[1].name = "Other"; reset(); write("Two", false);
        field.type_nodes[1].name = "Mode";
        field.payload[0] = 1; reset(); write("Two", false);
        field.payload[0] = 4; field.payload[4] = 1; reset(); write("Two", false);
        field.payload[4] = 0;
        field.name = byte ? "Body" : "Flag"; reset(); write("Two", false);
    }
    pkg.summary.ue4_version = 517;
    pkg.summary.ue5_version = 0;
    pkg.imports[0].object_name = "/Script/Engine";
    pkg.imports[1].object_name = "Material";
    field.name = "D3D11TessellationMode";
    field.type_nodes = {{"ByteProperty", 1}, {"EMaterialTessellationMode", 0}};
    pkg.names.insert(pkg.names.end(), {field.name, "EMaterialTessellationMode", "MTM_NoTessellation", "MTM_FlatTessellation"});
    check(encode_fname_bytes(pkg, "MTM_NoTessellation", field.payload, f.error), "stored tessellation mode");
    reset();
    const auto original = exp.raw_tail;
    write("MTM_FlatTessellation", true);
    write("MTM_NoTessellation", true);
    check(exp.raw_tail == original && !snapshot->find_type("EMaterialTessellationMode"), "archive spelling is not a reflected type");
    write("MTM_MAX", false);
    write("MTM_NotAValue", false);
    pkg.imports[1].object_name = "Other";
    write("MTM_FlatTessellation", false);
    pkg.imports[1].object_name = "Material";
    pkg.summary.ue5_version = 1009;
    write("MTM_FlatTessellation", false);
    pkg.summary.ue5_version = 0;
    field.payload[0] = 4;
    reset();
    write("MTM_FlatTessellation", false);
}

void native_structs() {
    Fixture f;
    for (const auto& name : {"Box", "Box3d", "Box3f"}) {
        const Types types{{"StructProperty", 1}, {name, 1}, {"/Script/CoreUObject", 0}};
        Buffer bytes(std::string_view(name) == "Box3f" ? 25 : 49);
        bytes.back() = 1;
        const auto p = f.decode(types, bytes, 8);
        f.roundtrip(p);
        auto changed = f.encode(p, "{ Min = { X = 0, Y = 0, Z = 0 }, Max = { X = 2, Y = 3, Z = 4 }, IsValid = false }");
        check(changed.back() == 0 && f.encode(f.decode(types, changed, 8), p.vsl_value) == bytes, "box edit and restore");
        bytes.back() = 2;
        check(f.decode(types, bytes, 8).opaque_value, "invalid box flag");
    }
    f.pkg.summary.custom_versions.push_back({resolve_custom_version_key("CoreObject"), 4, "CoreObject"});
    f.pkg.summary.custom_versions.push_back({resolve_custom_version_key("FrameworkObject"), 37, "FrameworkObject"});
    Types inputs{{"StructProperty", 1}, {"ExpressionInput", 1}, {"/Script/Engine", 0}};
    f.roundtrip(f.decode(inputs, Buffer(36), 8));
    Buffer linked(36);
    linked[0] = 1;
    const auto input = f.decode(inputs, linked, 8);
    std::string projected;
    check(field_detail::project_references(f.pkg, input, [](i32 i) { return i == 1 ? "Widget" : ""; }, projected) &&
          projected.starts_with("{ Expression = Widget, OutputIndex = 0,"), "material expression reference");
    f.roundtrip(input);
    check(f.decode(inputs, Buffer(36)).opaque_value, "native input with a tagged header is rejected");
    inputs[2].name = "/Script/Unrelated";
    check(f.decode(inputs, Buffer(36), 8).opaque_value, "unrelated input type");
    inputs[2].name = "/Script/Engine";
    inputs.insert(inputs.begin(), {"ArrayProperty", 1});
    Buffer array(76);
    array.front() = 2;
    f.roundtrip(f.decode(inputs, array));
    PropertyWriteSpec inner;
    inner.name = "Flag"; inner.type_nodes = {{"BoolProperty", 0}}; inner.bool_val = true;
    Buffer bytes;
    check(encode_struct_property_payload(f.pkg, std::span(&inner, 1), bytes, f.error), "tagged input fixture");
    auto t = f.decode({{"StructProperty", 1}, {"SubstrateMaterialInput", 1}, {"/Script/Engine", 0}}, bytes);
    f.roundtrip(t);
    f.encode(t, "{ Flag = false }", false);
}

void material_input_arrays() {
    Fixture f;
    auto& pkg = f.pkg;
    pkg.summary.custom_versions.push_back({resolve_custom_version_key("CoreObject"), 4, "CoreObject"});
    pkg.summary.custom_versions.push_back({resolve_custom_version_key("FrameworkObject"), 37, "FrameworkObject"});
    auto registry = std::make_shared<BootstrapRegistry>();
    check(registry->load_text(R"(R : UEReflection { Types = [
        { Path = "/Script/Engine.MaterialExpression", Kind = "Class" }
        { Path = "/Script/Engine.MaterialExpressionSetMaterialAttributes", Kind = "Class", Super = "/Script/Engine.MaterialExpression",
          Fields = [{ Name = "Inputs", Kind = "ArrayProperty", Element = { Name = "Inputs", Kind = "StructProperty", Target = "/Script/Engine.ExpressionInput" } }] }
        { Path = "/Script/Engine.MaterialExpressionCustom", Kind = "Class", Super = "/Script/Engine.MaterialExpression",
          Fields = [{ Name = "Inputs", Kind = "ArrayProperty", Element = { Name = "Inputs", Kind = "StructProperty", Target = "/Script/Engine.CustomInput" } }] }
        { Path = "/Script/Engine.CustomInput", Kind = "Struct", Fields = [
          { Name = "Input", Kind = "StructProperty", Target = "/Script/Engine.ExpressionInput" }] }
    ] })", f.error), "input array declarations: " + f.error);
    pkg.reflection = registry;
    pkg.names.insert(pkg.names.end(), {"ArrayProperty", "Inputs", "Input", "ExpressionInput", "CustomInput"});
    pkg.imports = {{"/Script/CoreUObject", "Package", 0, "/Script/Engine", {}, false},
                   {"/Script/CoreUObject", "Class", -1, "MaterialExpressionCustom", {}, false}};
    auto& owner = pkg.exports.front();
    owner.class_index = -2;
    PropertyWriteSpec list, input, element;
    list.name = element.name = "Inputs";
    list.type_nodes = {{"ArrayProperty", 1}, {"StructProperty", 0}};
    input.name = "Input";
    input.type_nodes = {{"StructProperty", 1}, {"ExpressionInput", 0}};
    input.payload.resize(36);
    auto read = [&](const Buffer& payload, bool resolved) {
        list.payload = payload;
        check(encode_struct_property_payload(pkg, std::span(&list, 1), owner.raw_tail, f.error), f.error);
        if (pkg.summary.ue5_version >= 1011) owner.raw_tail.insert(owner.raw_tail.begin(), 0);
        TaggedPropertyBlock block;
        std::span<const u8> tail;
        check(read_export_properties(pkg, owner, owner.raw_tail, block, tail, f.error) && block.props.size() == 1, f.error);
        auto p = std::move(block.props.front());
        check(resolved == (!p.opaque_value && !p.has_opaque_children && p.reflected_type.size() == 4) &&
              resolved == (p.vsl_value.find("Expression = null") != p.vsl_value.npos), "array header, element and owner must agree");
        const auto view = text::print_model(export_package_tables(pkg, "/test/inputs"));
        check(view.find("Inputs = ") != view.npos && (view.find("typeFromReflection = true") != view.npos) == resolved,
              "mark only inputs resolved through a matching declaration");
        return p;
    };
    for (const bool nested : {true, false}) {
        pkg.summary.ue5_version = nested ? 1004 : 1011;
        auto& cls = pkg.imports.back().object_name;
        cls = nested ? "MaterialExpressionCustom" : "MaterialExpressionSetMaterialAttributes";
        element.type_nodes = {{"StructProperty", 1}, {nested ? "CustomInput" : "ExpressionInput", 0}};
        auto value = input.payload;
        if (nested) check(encode_struct_property_payload(pkg, std::span(&input, 1), value, f.error), f.error);
        Buffer bytes;
        check(encode_array_property_payload(pkg, {value, value}, bytes, f.error, &element), f.error);
        const auto p = read(bytes, true);
        f.roundtrip(p);
        auto text = p.vsl_value;
        text.replace(text.rfind("MaskR = 0"), 9, "MaskR = 1");
        f.encode(p, text, false);
        const field_detail::EditContext context{&owner, field_detail::property_declaration(pkg, owner, "Inputs", 0)};
        const auto changed = f.encode(p, text, true, false, context);
        const auto q = read(changed, true);
        check(q.vsl_value == text && f.encode(q, p.vsl_value, true, false, context) == bytes, "second array element reversal");
        auto wrong = bytes;
        wrong[4] = 1;
        read(wrong, false);
        wrong = bytes;
        wrong[24] = 1;
        read(wrong, false);
        wrong = bytes;
        wrong.pop_back();
        read(wrong, false);
        cls = nested ? "MaterialExpressionSetMaterialAttributes" : "MaterialExpressionCustom";
        read(bytes, false);
        pkg.reflection.reset();
        read(bytes, false);
        pkg.reflection = registry;
    }
}

void string_pin_description() {
    Fixture f;
    auto& pkg = f.pkg;
    pkg.summary.ue4_version = 513;
    pkg.summary.ue5_version = 0;
    pkg.summary.custom_versions.push_back({resolve_custom_version_key("FrameworkObject"), 28, "FrameworkObject"});
    auto registry = std::make_shared<BootstrapRegistry>();
    check(registry->load_text(R"(package /ue/reflection
        Snapshot : /ue/bootstrap/reflection/UEReflection {
            Version = 3
            Types = [{ Path = "/Script/Engine.BPVariableDescription", Kind = "Struct", Fields = [
                { Name = "VarType", Kind = "StructProperty", Target = "/Script/Engine.EdGraphPinType" }
            ] }]
        })", f.error), "pin description declaration");
    pkg.reflection = registry;
    pkg.names.insert(pkg.names.end(), {"VarType", "EdGraphPinType", "BPVariableDescription"});
    PropertyWriteSpec var;
    var.name = "VarType";
    var.type_nodes = {{"StructProperty", 1}, {"EdGraphPinType", 0}};
    var.payload = encode_fstring_bytes("bool");
    append(var.payload, encode_fstring_bytes(""));
    var.payload.resize(var.payload.size() + 45);
    Buffer bytes;
    check(encode_struct_property_payload(pkg, std::span(&var, 1), bytes, f.error), "string pin payload");
    const Types type{{"StructProperty", 1}, {"BPVariableDescription", 0}};
    auto p = f.decode(type, bytes);
    f.roundtrip(p);
    auto value = p.vsl_value;
    check(value.find("Category = \"bool\"") != value.npos && value.find("Const = false") != value.npos &&
          value.find("SinglePrecision") == value.npos && value.find("ObjectWrapper") == value.npos, "versioned string pin flags");
    value.replace(value.find("Const = false"), 13, "Const = true");
    const field_detail::EditContext ctx{&pkg.exports.front()};
    const auto changed = f.decode(type, f.encode(p, value, true, false, ctx));
    check(changed.vsl_value == value && f.encode(changed, p.vsl_value, true, false, ctx) == bytes, "string pin inverse");
    pkg.summary.custom_versions.front().version = 31;
    check(f.decode(type, bytes).vsl_value.find("Category =") == value.npos, "FName version rejects string layout");
}

void legacy_hints() {
    Fixture f;
    auto& pkg = f.pkg;
    pkg.summary.ue5_version = 1009;
    pkg.names.push_back("Guid");
    PropertyWriteSpec element;
    element.name = "Body";
    element.type_nodes = {{"StructProperty", 1}, {"Guid", 0}};
    element.payload.resize(16);
    Buffer entry, list;
    check(encode_tagged_property(pkg, element, entry, f.error), "legacy struct element tag");
    put(list, 1u);
    append(list, entry);
    const auto array = f.decode({{"ArrayProperty", 1}, {"StructProperty", 0}}, list);
    const auto parsed = text::parse_text("Value = " + array.vsl_value);
    const auto& model = parsed.model;
    const auto root = model.value_of_entry(model.root_entries.at(0));
    unsigned calls = 0;
    const field_detail::TagVisitor visit{{}, [&](u32 id, std::string_view name) {
        check(id == root && name == "Guid", "actual type of legacy array");
        ++calls;
    }};
    Buffer copy;
    check(!parsed.diags.has_errors() && field_detail::encode_edit_value(pkg, array, model, root, copy, f.error, false, &visit) &&
          copy == list && calls == 1, "legacy element type survives lossless re-encoding");
    pkg.summary.custom_versions.push_back({resolve_custom_version_key("CoreObject"), 4, "CoreObject"});
    pkg.summary.custom_versions.push_back({resolve_custom_version_key("FrameworkObject"), 37, "FrameworkObject"});
    auto index = std::make_shared<BootstrapRegistry>();
    check(index->load_text(R"(package /ue/reflection
        Snapshot : /ue/bootstrap/reflection/UEReflection {
            Version = 3
            Types = [{ Path = "/Script/Test.Record", Kind = "Class", Fields = [
                { Name = "Body", Kind = "StructProperty", Target = "/Script/Engine.ScalarMaterialInput" }
                { Name = "Flag", Kind = "StructProperty", Target = "/Script/Engine.EdGraphPinType" }
                { Name = "Header", Kind = "MapProperty", Key = { Name = "Key", Kind = "StructProperty", Target = "/Script/CoreUObject.Guid" },
                    Value = { Name = "Value", Kind = "NameProperty" } }
            ] }]
        })", f.error), "reflection fixture: " + f.error);
    pkg.imports = {{"", "Package", 0, "/Script/Test", "", false}, {"", "Class", -1, "Record", "", false}};
    auto& exp = pkg.exports[0];
    exp.class_index = -2;
    pkg.names.push_back("ScalarMaterialInput");
    pkg.names.push_back("EdGraphPinType");
    std::vector<PropertyWriteSpec> fields(3);
    fields[2].name = "Flag";
    fields[2].type_nodes = {{"StructProperty", 1}, {"EdGraphPinType", 0}};
    fields[2].payload.resize(61);
    fields[0].name = "Body";
    fields[0].type_nodes = {{"StructProperty", 1}, {"ScalarMaterialInput", 0}};
    fields[0].payload.resize(44);
    fields[1].name = "Header";
    fields[1].type_nodes = {{"MapProperty", 2}, {"StructProperty", 0}, {"NameProperty", 0}};
    fields[1].payload.resize(32);
    fields[1].payload[4] = 1;
    check(encode_struct_property_payload(pkg, fields, exp.raw_tail, f.error), "legacy package");
    auto read = [&](bool resolved) {
        TaggedPropertyBlock block;
        std::span<const u8> tail;
        check(read_export_properties(pkg, exp, exp.raw_tail, block, tail, f.error) && block.props.size() == 3, "legacy input");
        for (auto& p : block.props) {
            check(p.opaque_value != resolved && p.reflected_type.empty() != resolved, "requires exact owner and declared target");
            if (resolved) f.roundtrip(p);
        }
        if (resolved) {
            auto value = block.props[0].vsl_value;
            value.replace(value.find("Constant = 0.0"), 14, "Constant = 1.0");
            f.encode(block.props[0], value, false);
        }
    };
    read(false);
    pkg.reflection = index;
    read(true);
    pkg.imports[0].object_name = "/Script/Other";
    read(false);
}

void object_assignments() {
    Fixture f;
    auto& pkg = f.pkg;
    auto registry = std::make_shared<BootstrapRegistry>();
    check(registry->load_text(R"(package /ue/reflection
        Snapshot : /ue/bootstrap/reflection/UEReflection {
            Version = 3
            Types = [
                { Path = "/Script/Test.Record", Kind = "Class", Fields = [
                    { Name = "Body", Kind = "ObjectProperty", Target = "/Script/Test.Base", Flags = "0x1000" }
                ] }
                { Path = "/Script/Test.Base", Kind = "Class" }
                { Path = "/Script/Test.Child", Kind = "Class", Super = "/Script/Test.Base" }
                { Path = "/Script/Other.Child", Kind = "Class" }
            ]
        })", f.error), "object reflection: " + f.error);
    pkg.summary.ue5_version = 1009;
    pkg.names.push_back("ObjectProperty");
    pkg.imports = {{"/Script/CoreUObject", "Package", 0, "/Script/Test", "", false}, {"/Script/CoreUObject", "Class", -1, "Record", "", false},
                   {"/Script/CoreUObject", "Class", -1, "Child", "", false}, {"/Script/Test", "Base", 0, "Imported", "", false},
                   {"/Script/Other", "Child", 0, "Unrelated", "", false}};
    pkg.exports.resize(2);
    pkg.exports[1].object_name = "Instance";
    pkg.exports[1].class_index = -3;
    auto& exp = pkg.exports[0];
    exp.class_index = -2;
    PropertyWriteSpec field;
    field.name = "Body";
    field.type_nodes = {{"ObjectProperty", 0}};
    field.payload.resize(4);
    auto assign = [&](std::string value, i32 expected, bool success) {
        check(encode_struct_property_payload(pkg, std::span(&field, 1), exp.raw_tail, f.error), "object tag");
        const auto parsed = text::parse_text("Value = " + value);
        const auto& m = parsed.model;
        check(!parsed.diags.has_errors() && m.root_entries.size() == 1, "object literal");
        ExportRewrite out{7, {42}};
        FieldEdit edit{"Body", -1, "ObjectProperty", m, m.value_of_entry(m.root_entries.front())};
        f.error.clear();
        const bool ok = prepare_field_edit(pkg, 0, edit, out, f.error);
        check(ok == success, "object assignment: " + value + " / " + f.error);
        if (!ok) {
            check(!f.error.empty() && out.export_index == 7 && out.bytes == Buffer{42}, "failed edit changed output");
            return;
        }
        Buffer bytes;
        put(bytes, expected);
        TaggedPropertyBlock block;
        std::span<const u8> tail;
        check(read_export_properties(pkg, exp, out.bytes, block, tail, f.error) && block.props.size() == 1 &&
              block.props[0].raw_value == bytes, "wrong reference on readback");
    };
    assign("\"Export:2:Instance\"", 2, false);
    pkg.reflection = registry;
    assign("\"Export:2:Instance\"", 2, true);
    BootstrapProperty weak;
    weak.kind = "WeakObjectProperty";
    weak.target = "/Script/Test.Base";
    check(field_detail::compatible_reference(pkg, &weak, "ObjectProperty", 2) &&
          !field_detail::compatible_reference(pkg, &weak, "ObjectProperty", -5) &&
          !field_detail::compatible_reference(pkg, &weak, "InterfaceProperty", 2), "weak object wire declaration");
    weak.flags = "0x2000";
    check(!field_detail::compatible_reference(pkg, &weak, "ObjectProperty", 2), "nonpersistent weak reference");
    weak.flags = "0x1000";
    check(!field_detail::compatible_reference(pkg, &weak, "ObjectProperty", 0), "non-nullable weak reference");
    weak.flags = "0x2000000";
    check(field_detail::compatible_reference(pkg, &weak, "ObjectProperty", 0), "editor clear button is not nullability");
    weak.flags = "0x1000?";
    check(!field_detail::compatible_reference(pkg, &weak, "ObjectProperty", 0) &&
          !field_detail::compatible_reference(pkg, &weak, "ObjectProperty", 2), "malformed reference flags");
    assign("\"Import:-4:Imported\"", -4, true);
    assign("\"Import:-5:Unrelated\"", -5, false);
    assign("\"Export:1:Widget\"", 1, false);
    field.array_index = 1;
    assign("\"Export:2:Instance\"", 2, false);
    field.array_index = 0;
    field.payload[0] = 2;
    assign("null", 0, false);
    pkg.reflection.reset();
    assign("null", 0, true);
    assign("\"Export:2:Instance\"", 2, true);
    pkg.summary.ue5_version = 1012;
    auto array = f.decode({{"ArrayProperty", 1}, {"ObjectProperty", 0}}, {1,0,0,0,2,0,0,0});
    f.roundtrip(array);
    f.encode(array, "[null]", false);
    f.encode(array, "[\"Export:1:Widget\"]", false);
}

void archived_inputs() {
    Fixture f;
    auto& pkg = f.pkg;
    auto registry = std::make_shared<BootstrapRegistry>();
    check(registry->load_text(R"(package /ue/reflection
        Snapshot : /ue/bootstrap/reflection/UEReflection {
            Version = 3
            Types = [
                { Path = "/Script/CoreUObject.Object", Kind = "Class" }
                { Path = "/Script/Engine.Texture2D", Kind = "Class", Super = "/Script/CoreUObject.Object" }
                { Path = "/Script/Engine.Material", Kind = "Class", Super = "/Script/CoreUObject.Object" }
                { Path = "/Script/ChaosModularVehicleEngine.ModularVehicleBaseComponent", Kind = "Class", Fields = [
                    { Name = "InputConfig", Kind = "ArrayProperty", Element = { Name = "Entry", Kind = "StructProperty", Target = "/Script/ChaosVehiclesCore.ModuleInputSetup" } }] }
                { Path = "/Script/ChaosVehiclesCore.ModuleInputSetup", Kind = "Struct" }
                { Path = "/Script/ChaosVehiclesCore.DefaultModularVehicleInputModifier", Kind = "Class" }
                { Path = "/Script/ChaosVehiclesCore.CustomModifier", Kind = "Class", Super = "/Script/ChaosVehiclesCore.DefaultModularVehicleInputModifier" }
                { Path = "/Script/EnhancedInput.InputMappingContext", Kind = "Class", Fields = [
                    { Name = "Mappings", Kind = "ArrayProperty", Element = { Name = "Entry", Kind = "StructProperty", Target = "/Script/EnhancedInput.EnhancedActionKeyMapping" } }] }
                { Path = "/Script/EnhancedInput.EnhancedActionKeyMapping", Kind = "Struct" }
                { Path = "/Script/EnhancedInput.PlayerMappableKeySettings", Kind = "Class", Fields = [
                    { Name = "Metadata", Kind = "ObjectProperty", Target = "/Script/CoreUObject.Object" }] }
            ]
        })", f.error), "archived input reflection: " + f.error);
    pkg.reflection = registry;
    pkg.imports = {{"/Script/CoreUObject", "Package", 0, "/Script/ChaosModularVehicleEngine", "", false},
                   {"/Script/CoreUObject", "Class", -1, "ModularVehicleBaseComponent", "", false},
                   {"/Script/CoreUObject", "Package", 0, "/Script/ChaosVehiclesCore", "", false},
                   {"/Script/CoreUObject", "Class", -3, "DefaultModularVehicleInputModifier", "", false},
                   {"/Script/CoreUObject", "Class", -3, "CustomModifier", "", false},
                   {"/Script/CoreUObject", "Package", 0, "/Script/EnhancedInput", "", false},
                   {"/Script/CoreUObject", "Class", -6, "InputMappingContext", "", false},
                   {"/Script/CoreUObject", "Package", 0, "/Game/Icons/Key", "", false},
                   {"/Script/Engine", "Texture2D", -8, "Key", "", false},
                   {"/Script/Engine", "Material", -8, "Wrong", "", false}};
    pkg.summary.ue4_version = 522;
    pkg.names.insert(pkg.names.end(), {"Mappings", "EnhancedActionKeyMapping", "Metadata", "PlayerMappableOptions", "OtherOptions",
                                      "PlayerMappableKeyOptions", "ObjectProperty", "InputModifierClass", "/Script/EnhancedInput"});
    const auto tagged = [&](const PropertyWriteSpec& spec) {
        Buffer data;
        check(encode_struct_property_payload(pkg, std::span(&spec, 1), data, f.error), "input tag: " + f.error);
        return data;
    };
    auto& owner = pkg.exports.front();
    for (int version : {1011, 1013, 1017}) {
        const bool vehicle = version == 1017, legacy = version == 1011;
        pkg.summary.ue5_version = version;
        owner.class_index = vehicle ? -2 : -7;
        const auto field_name = vehicle ? "InputConfig" : "Mappings";
        const field_detail::EditContext context{&owner, field_detail::property_declaration(pkg, owner, field_name, 0)};
        auto array = [&](i32 value, bool wrong = false) {
            PropertyWriteSpec entry;
            entry.name = vehicle ? "InputModifierClass" : "Metadata";
            entry.type_nodes = {{"ObjectProperty", 0}};
            entry.payload = encode_object_property_bytes(value);
            auto bytes = tagged(entry);
            if (!vehicle) {
                entry.name = wrong ? "OtherOptions" : "PlayerMappableOptions";
                entry.type_nodes = {{"StructProperty", 1}, {"PlayerMappableKeyOptions", 1}, {"/Script/EnhancedInput", 0}};
                entry.payload = std::move(bytes);
                bytes = tagged(entry);
            }
            PropertyWriteSpec inner;
            inner.name = field_name;
            inner.type_nodes = {{"StructProperty", 1}, {"EnhancedActionKeyMapping", 0}};
            Buffer result;
            check(encode_array_property_payload(pkg, {bytes}, result, f.error, legacy ? &inner : nullptr), "mapping array");
            if (legacy) {
                i32 size;
                check(result.size() == bytes.size() + 54, "legacy struct element header");
                std::memcpy(&size, result.data() + 20, 4);
                check(size == i32(bytes.size()), "legacy array tag covers every element");
                const auto before = result;
                inner.payload.push_back(0);
                check(!encode_array_property_payload(pkg, {bytes}, result, f.error, &inner) && result == before, "invalid array header accepted");
            }
            auto p = f.decode({{"ArrayProperty", 1}, {"StructProperty", 1}, {vehicle ? "ModuleInputSetup" : "EnhancedActionKeyMapping", 1},
                               {vehicle ? "/Script/ChaosVehiclesCore" : "/Script/EnhancedInput", 0}}, std::move(result));
            p.name = field_name;
            return p;
        };
        const auto empty = array(0), edited = array(vehicle ? -4 : -9), other = array(vehicle ? -5 : -10);
        check(!empty.opaque_value && !empty.has_opaque_children && edited.raw_value != empty.raw_value &&
              f.encode(empty, edited.vsl_value, true, false, context) == edited.raw_value &&
              f.encode(edited, empty.vsl_value, true, false, context) == empty.raw_value, "archived input roundtrip");
        f.encode(empty, other.vsl_value, false, false, context);
        if (!vehicle) f.encode(array(0, true), array(-9, true).vsl_value, false, false, context);
        owner.class_index = vehicle ? -7 : -2;
        f.encode(empty, edited.vsl_value, false, false, context);
        owner.class_index = vehicle ? -2 : -7;
        ++pkg.summary.ue5_version;
        f.encode(empty, edited.vsl_value, false, false, context);
    }
}

void spawn_classes() {
    Fixture f;
    auto reg = std::make_shared<BootstrapRegistry>();
    check(reg->load_text(R"(S : UEReflection { Types = [
        { Path = "/Script/Engine.GameModeBase", Kind = "Class", Fields = [
            { Name = "DefaultPawnClass", Kind = "ClassProperty", Target = "/Script/Engine.Pawn" }] }
        { Path = "/Script/Engine.Pawn", Kind = "Class", Flags = "0x80" }
        { Path = "/Script/Engine.DefaultPawn", Kind = "Class", Flags = "0x80", Super = "/Script/Engine.Pawn" }
        { Path = "/Script/Engine.BlueprintGeneratedClass", Kind = "Class" }
        { Path = "/Script/Test.AbstractPawn", Kind = "Class", Flags = "0x81", Super = "/Script/Engine.Pawn" }
        { Path = "/Script/Test.OldPawn", Kind = "Class", Flags = "0x2000080", Super = "/Script/Engine.Pawn" }
        { Path = "/Script/Test.MissingFlags", Kind = "Class", Super = "/Script/Engine.Pawn" }
        { Path = "/Script/Test.SupersededPawn", Kind = "Class", Flags = "0x80000080", Super = "/Script/Engine.Pawn" }
        { Path = "/Script/Test.MixedPawn", Kind = "Class", Flags = "0x40080", Super = "/Script/Engine.Pawn" }
        { Path = "/Game/Example/Character.Character_C", Kind = "Class", Flags = "0x40000", Super = "/Script/Engine.Pawn" }
    ] })", f.error), f.error);
    auto& pkg = f.pkg;
    pkg.reflection = reg;
    pkg.imports = {{"/Script/CoreUObject", "Package", 0, "/Script/Engine", "", false},
                   {"/Script/CoreUObject", "Class", -1, "GameModeBase", "", false},
                   {"/Script/CoreUObject", "Class", -1, "DefaultPawn", "", false},
                   {"/Script/CoreUObject", "Package", 0, "/Script/Test", "", false},
                   {"/Script/CoreUObject", "Class", -4, "AbstractPawn", "", false},
                   {"/Script/CoreUObject", "Class", -4, "OldPawn", "", false},
                   {"/Script/CoreUObject", "Class", -4, "MissingFlags", "", false},
                   {"/Script/CoreUObject", "Package", 0, "/Game/Example/Character", "", false},
                   {"/Script/Engine", "BlueprintGeneratedClass", -8, "Character_C", "None", false},
                   {"/Script/CoreUObject", "Class", -4, "SupersededPawn", "", false},
                   {"/Script/CoreUObject", "Class", -4, "MixedPawn", "", false}};
    pkg.exports.front().class_index = -2;
    auto accepts = [&](i32 index) {
        return validate_object_assignment(pkg, pkg.exports.front(), "DefaultPawnClass", 0, index, f.error);
    };
    check(accepts(-3) && accepts(-9), "concrete native or generated pawn");
    for (i32 index : {-2, -5, -6, -7, -10, -11}) check(!accepts(index), "non-constructible pawn class");
    pkg.imports[0].is_optional = true;
    check(!accepts(-3), "optional class package");
    pkg.imports[0].is_optional = false;
    pkg.imports[2].package_name = "/Game/Other";
    check(!accepts(-3), "aliased class package");
    BootstrapProperty filter;
    filter.name = "ActorSelectionClass";
    filter.kind = "ClassProperty";
    filter.target = "/Script/Engine.Pawn";
    check(field_detail::compatible_reference(pkg, &filter, "ClassProperty", -5), "class filter can select abstract bases");
}

void navigation_area() {
    Fixture f;
    auto& pkg = f.pkg;
    auto reg = std::make_shared<BootstrapRegistry>();
    check(reg->load_text(R"(S : UEReflection { Types = [
        { Path = "/Script/NavigationSystem.NavCollision", Kind = "Class", Fields = [
            { Name = "AreaClass", Kind = "ClassProperty", Target = "/Script/NavigationSystem.NavArea" }] }
        { Path = "/Script/NavigationSystem.NavArea", Kind = "Class", Flags = "0x81" }
        { Path = "/Script/NavigationSystem.NavArea_Null", Kind = "Class", Flags = "0x80", Super = "/Script/NavigationSystem.NavArea" }
        { Path = "/Script/NavigationSystem.NavArea_Obstacle", Kind = "Class", Flags = "0x80", Super = "/Script/NavigationSystem.NavArea" }
    ] })", f.error), f.error);
    pkg.reflection = reg;
    pkg.summary.ue4_version = 522;
    pkg.summary.ue5_version = 1004;
    pkg.names.insert(pkg.names.end(), {"AreaClass", "ObjectProperty"});
    pkg.imports = {{"/Script/CoreUObject", "Package", 0, "/Script/NavigationSystem", "", false},
                   {"/Script/CoreUObject", "Class", -1, "NavCollision", "", false},
                   {"/Script/CoreUObject", "Class", -1, "NavArea_Null", "", false},
                   {"/Script/CoreUObject", "Class", -1, "NavArea_Obstacle", "", false},
                   {"/Script/CoreUObject", "Class", -1, "NavArea", "", false}};
    auto& owner = pkg.exports.front();
    owner.class_index = -2;
    auto payload = [&](i32 area) {
        PropertyWriteSpec p;
        p.name = "AreaClass";
        p.type_nodes = {{"ObjectProperty", 0}};
        p.payload = encode_object_property_bytes(area);
        Buffer bytes;
        check(encode_struct_property_payload(pkg, std::span(&p, 1), bytes, f.error), f.error);
        put(bytes, 0u);
        put(bytes, 0xA237F237u);
        put(bytes, 4u);
        bytes.resize(bytes.size() + 20);
        put(bytes, area);
        return bytes;
    };
    auto change = [&](i32 target, bool allowed, bool structural = true, size_t ordinal = 0) {
        const auto parsed = text::parse_text("Value = " + field_detail::object_ref(pkg, target));
        check(!parsed.diags.has_errors(), "invalid area class reference");
        const auto& m = parsed.model;
        ExportRewrite out{77, {42}};
        f.error.clear();
        const auto ok = prepare_field_edit(pkg, 0, {"AreaClass", 0, "ObjectProperty", m, m.value_of_entry(m.root_entries.at(0)),
                                           nullptr, structural, ordinal}, out, f.error);
        check(ok == allowed, "navigation edit: " + f.error);
        if (allowed) {
            check(!out.export_index && out.bytes == payload(target), "area tag and native copy diverged");
            owner.raw_tail = out.bytes;
        } else check(!f.error.empty() && out.export_index == 77 && out.bytes == Buffer{42}, "navigation rejection not atomic");
    };
    owner.raw_tail = payload(-3);
    change(-4, true);
    change(0, true);
    change(-3, true);
    change(-4, false, false);
    change(-4, false, true, 1);
    change(-2, false);
    change(-5, false);
    pkg.imports[3].is_optional = true;
    change(-4, false);
    pkg.imports[3].is_optional = false;
    pkg.reflection.reset();
    change(0, false);
    pkg.reflection = reg;
    for (const auto distance : {32, 28, 24, 8, 4}) {
        owner.raw_tail = payload(-3);
        owner.raw_tail[owner.raw_tail.size() - distance] ^= 1;
        change(-4, false);
    }
    owner.raw_tail = payload(-3);
    owner.raw_tail.push_back(0);
    change(0, false);
}

void notify_swap() {
    Fixture f;
    auto& pkg = f.pkg;
    auto reg = std::make_shared<BootstrapRegistry>();
    check(reg->load_text(R"(S : UEReflection { Types = [
        { Path = "/Script/Engine.AnimSequence", Kind = "Class", Fields = [
            { Name = "Notifies", Kind = "ArrayProperty", Element = { Name = "Entry", Kind = "StructProperty", Target = "/Script/Engine.AnimNotifyEvent" } }] }
        { Path = "/Script/Engine.AnimNotifyEvent", Kind = "Struct", Fields = [
            { Name = "Notify", Kind = "ObjectProperty", Target = "/Script/Engine.AnimNotify" }
            { Name = "NotifyStateClass", Kind = "ObjectProperty", Target = "/Script/Engine.AnimNotifyState" }] }
        { Path = "/Script/Engine.AnimNotify", Kind = "Class" }
        { Path = "/Script/Engine.AnimNotifyState", Kind = "Class" }
        { Path = "/Script/Engine.AnimNotify_PlaySound", Kind = "Class", Super = "/Script/Engine.AnimNotify" }
    ] })", f.error), f.error);
    pkg.reflection = reg;
    pkg.summary.ue4_version = 522;
    pkg.summary.ue5_version = 1010;
    pkg.names.insert(pkg.names.end(), {"Notifies", "ArrayProperty", "AnimNotifyEvent", "Notify", "NotifyStateClass", "ObjectProperty",
                                      "Duration", "FloatProperty", "LinkedSequence", "PlaySound", "NotifyName"});
    pkg.imports = {{"/Script/CoreUObject", "Package", 0, "/Script/Engine", "", false},
                   {"/Script/CoreUObject", "Class", -1, "AnimSequence", "", false},
                   {"/Script/CoreUObject", "Class", -1, "AnimNotify_PlaySound", "", false}};
    pkg.exports.resize(4);
    auto& owner = pkg.exports.front();
    owner.class_index = -2;
    owner.object_flags = 11;
    for (i32 i = 1; i <= 3; ++i) {
        auto& obj = pkg.exports[i];
        obj.class_index = -3;
        obj.outer_index = 1;
        obj.object_flags = 8;
        obj.object_name = "Sound_" + std::to_string(i);
        obj.raw_tail.resize(12);
    }
    auto event = [&](i32 index, float duration = 0) {
        PropertyWriteSpec props[5];
        props[0].name = "NotifyName";
        props[0].type_nodes = {{"NameProperty", 0}};
        check(encode_fname_bytes(pkg, "PlaySound", props[0].payload, f.error), "notify name");
        props[1].name = "Notify";
        props[2].name = "NotifyStateClass";
        props[3].name = "LinkedSequence";
        for (int i = 1; i <= 3; ++i) {
            props[i].type_nodes = {{"ObjectProperty", 0}};
            props[i].payload = encode_object_property_bytes(i == 1 ? index : i == 2 ? 0 : 1);
        }
        props[4].name = "Duration";
        props[4].type_nodes = {{"FloatProperty", 0}};
        put(props[4].payload, duration);
        Buffer result;
        check(encode_struct_property_payload(pkg, props, result, f.error), f.error);
        return result;
    };
    auto list = [&](i32 a, i32 b, i32 c, float duration = 0) {
        PropertyWriteSpec p, inner;
        p.name = inner.name = "Notifies";
        inner.type_nodes = {{"StructProperty", 1}, {"AnimNotifyEvent", 0}};
        p.type_nodes = {{"ArrayProperty", 1}, {"StructProperty", 0}};
        check(encode_array_property_payload(pkg, {event(a, duration), event(b), event(c)}, p.payload, f.error, &inner), f.error);
        Buffer result;
        check(encode_struct_property_payload(pkg, std::span(&p, 1), result, f.error), f.error);
        return result;
    };
    const auto original = list(2, 3, 4), swapped = list(3, 2, 4);
    owner.raw_tail = original;
    auto write = [&](const Buffer& target, bool allowed, bool structural = true) {
        TaggedPropertyBlock tags;
        std::span<const u8> tail;
        check(read_export_properties(pkg, owner, target, tags, tail, f.error) && tags.props.size() == 1, f.error);
        const auto parsed = text::parse_text("Value = " + tags.props.front().vsl_value);
        check(!parsed.diags.has_errors(), "invalid notification list");
        const auto& m = parsed.model;
        ExportRewrite out{77, {42}};
        const auto ok = prepare_field_edit(pkg, 0, {"Notifies", 0, "ArrayProperty", m, m.value_of_entry(m.root_entries.at(0)),
                                                     nullptr, structural}, out, f.error);
        check(ok == allowed && !out.notify_object && (ok ? out.bytes == target : out.export_index == 77 && out.bytes == Buffer{42} &&
              !f.error.empty()), "notification exchange: " + f.error);
        if (ok) owner.raw_tail = out.bytes;
    };
    write(swapped, false, false);
    write(list(3, 3, 4), false);
    write(list(3, 4, 2), false);
    write(list(3, 2, 4, 0.25f), false);
    pkg.exports[1].outer_index = 0;
    write(swapped, false);
    pkg.exports[1].outer_index = 1;
    pkg.exports[1].class_index = -2;
    write(swapped, false);
    pkg.exports[1].class_index = -3;
    write(swapped, true);
    write(original, true);
}

void empty_event_field() {
    Fixture f;
    auto& pkg = f.pkg;
    auto reg = std::make_shared<BootstrapRegistry>();
    check(reg->load_text(R"(S : UEReflection { Types = [
        { Path = "/Script/MovieSceneTracks.MovieSceneEventPtrs", Kind = "Struct", Fields = [
            { Name = "Function", Kind = "ObjectProperty", Target = "/Script/CoreUObject.Function" }
            { Name = "BoundObjectProperty", Kind = "FieldPathProperty" }] }
    ] })", f.error), f.error);
    pkg.reflection = reg;
    pkg.summary.ue4_version = 522;
    pkg.summary.ue5_version = 1017;
    pkg.summary.custom_versions.push_back({resolve_custom_version_key("ReleaseObject"), 30, "ReleaseObject"});
    pkg.names.insert(pkg.names.end(), {"KeyValues", "ArrayProperty", "MovieSceneEvent", "Ptrs", "MovieSceneEventPtrs",
        "/Script/MovieSceneTracks", "Function", "ObjectProperty", "BoundObjectProperty", "FieldPathProperty"});
    pkg.imports = {{"/Script/CoreUObject", "Package", 0, "/Script/MovieSceneTracks", "", false},
                   {"/Script/CoreUObject", "Class", -1, "MovieSceneEventTriggerSection", "", false}};
    auto& exp = pkg.exports.front();
    exp.class_index = -2;
    auto event = [&](bool present, i32 owner) {
        PropertyWriteSpec ptr, tags[2], keys;
        tags[0].name = "Function";
        tags[0].type_nodes = {{"ObjectProperty", 0}};
        tags[0].payload.resize(4);
        tags[1].name = "BoundObjectProperty";
        tags[1].type_nodes = {{"FieldPathProperty", 0}};
        put(tags[1].payload, i32(owner != 0));
        if (owner) { put(tags[1].payload, i32(4)); put(tags[1].payload, i32(0)); }
        put(tags[1].payload, owner);
        ptr.name = "Ptrs";
        ptr.type_nodes = {{"StructProperty", 1}, {"MovieSceneEventPtrs", 1}, {"/Script/MovieSceneTracks", 0}};
        check(encode_struct_property_payload(pkg, std::span(tags, present ? 2 : 1), ptr.payload, f.error), f.error);
        keys.name = "KeyValues";
        keys.type_nodes = {{"ArrayProperty", 1}, {"StructProperty", 1}, {"MovieSceneEvent", 1}, {"/Script/MovieSceneTracks", 0}};
        Buffer item, payload;
        check(encode_struct_property_payload(pkg, std::span(&ptr, 1), item, f.error), f.error);
        put(keys.payload, i32(1));
        append(keys.payload, item);
        check(encode_struct_property_payload(pkg, std::span(&keys, 1), payload, f.error), f.error);
        auto field = f.decode({{"StructProperty", 1}, {"MovieSceneEventChannel", 1}, {"/Script/MovieSceneTracks", 0}}, payload);
        field.name = "EventChannel";
        return field;
    };
    const auto full = event(true, 0), empty = event(false, 0), bound = event(true, 1);
    field_detail::EditContext edit{&exp, nullptr, true};
    check(f.encode(full, empty.vsl_value, true, true, edit) == empty.raw_value, "remove only the unbound field path");
    f.encode(bound, empty.vsl_value, false, true, edit);
    f.encode(full, R"({ KeyValues = [{ Ptrs = { Function = "Export:1:Widget" } }] })", false, true, edit);
    f.encode(empty, full.vsl_value, false, true, edit);
    pkg.summary.ue5_version = 1018;
    f.encode(full, empty.vsl_value, false, true, edit);
    pkg.summary.ue5_version = 1017;
    pkg.imports[1].object_name = "MovieSceneSection";
    f.encode(full, empty.vsl_value, false, true, edit);
    pkg.imports[1].object_name = "MovieSceneEventTriggerSection";
    edit.restoring = true;
    check(f.encode(empty, full.vsl_value, true, true, edit) == full.raw_value, "rebuild empty event field path");
    f.encode(empty, bound.vsl_value, false, true, edit);
}

void movie_event_bindings() {
    Fixture f;
    auto& pkg = f.pkg;
    auto reg = std::make_shared<BootstrapRegistry>();
    check(reg->load_text(R"(S : UEReflection { Types = [
        { Path = "/Script/MovieSceneTracks.MovieSceneEvent", Kind = "Struct", Fields = [
            { Name = "Ptrs", Kind = "StructProperty", Target = "/Script/MovieSceneTracks.MovieSceneEventPtrs" }
            { Name = "BoundObjectPinName", Kind = "NameProperty" }
            { Name = "WeakEndpoint", Kind = "WeakObjectProperty", Target = "/Script/CoreUObject.Object" }] }
        { Path = "/Script/MovieSceneTracks.MovieSceneEventPtrs", Kind = "Struct", Fields = [
            { Name = "Function", Kind = "ObjectProperty", Target = "/Script/CoreUObject.Function" }
            { Name = "BoundObjectProperty", Kind = "FieldPathProperty" }] }
    ] })", f.error), f.error);
    pkg.reflection = reg;
    pkg.summary.ue4_version = 522;
    pkg.summary.ue5_version = 1017;
    pkg.summary.custom_versions.push_back({resolve_custom_version_key("ReleaseObject"), 30, "ReleaseObject"});
    pkg.names.insert(pkg.names.end(), {"GeneratedClass", "KeyValues", "ArrayProperty", "MovieSceneEvent", "Ptrs", "MovieSceneEventPtrs",
        "/Script/MovieSceneTracks", "Function", "ObjectProperty", "BoundObjectProperty", "FieldPathProperty", "BoundObjectPinName",
        "WeakEndpoint", "PayloadVariables", "MovieSceneEventPayloadVariable"});
    pkg.exports.resize(9);
    auto add = [&](i32 id, std::string module, std::string cls, std::string name, i32 outer) {
        pkg.imports.push_back({"/Script/CoreUObject", "Package", 0, "/Script/" + module, "", false});
        pkg.imports.push_back({"/Script/CoreUObject", "Class", -i32(pkg.imports.size()), cls, "", false});
        auto& e = pkg.exports.at(id - 1);
        e.object_name = name;
        e.outer_index = outer;
        e.class_index = -i32(pkg.imports.size());
    };
    add(1, "MovieSceneTracks", "MovieSceneEventTriggerSection", "Section", 2);
    add(2, "MovieSceneTracks", "MovieSceneEventTrack", "Track", 3);
    add(3, "MovieScene", "MovieScene", "Sequence", 4);
    add(4, "UMG", "WidgetAnimation", "Enter", 5);
    add(5, "UMGEditor", "WidgetBlueprint", "Widget", 0);
    add(6, "UMG", "WidgetBlueprintGeneratedClass", "Widget_C", 0);
    add(7, "Engine", "EdGraph", "Events", 5);
    add(8, "BlueprintGraph", "K2Node_CustomEvent", "Started", 7);
    add(9, "CoreUObject", "Function", "SequenceEvent__ENTRYPOINTWidget", 6);
    auto payload = [&](std::span<const PropertyWriteSpec> fields) {
        Buffer result;
        check(encode_struct_property_payload(pkg, fields, result, f.error), "event payload: " + f.error);
        return result;
    };
    auto object = [](std::string name, i32 id) {
        PropertyWriteSpec field;
        field.name = name;
        field.type_nodes = {{"ObjectProperty", 0}};
        field.payload = encode_object_property_bytes(id);
        return field;
    };
    const auto cls = object("GeneratedClass", 6);
    auto& bp = pkg.exports[4];
    bp.raw_tail = payload(std::span(&cls, 1));
    bp.raw_tail.insert(bp.raw_tail.begin(), 0);
    bp.script_end_offset = bp.raw_tail.size();
    bp.raw_tail.resize(bp.raw_tail.size() + 4);
    auto event = [&](i32 fn, i32 weak, i32 owner, const char* pin, bool repeat = false) {
        auto fun = object("Function", fn);
        PropertyWriteSpec path, ptr, args, name, keys;
        path.name = "BoundObjectProperty";
        path.type_nodes = {{"FieldPathProperty", 0}};
        put(path.payload, i32(owner != 0));
        if (owner) { put(path.payload, i32(4)); put(path.payload, i32(0)); }
        put(path.payload, owner);
        ptr.name = "Ptrs";
        ptr.type_nodes = {{"StructProperty", 1}, {"MovieSceneEventPtrs", 1}, {"/Script/MovieSceneTracks", 0}};
        const PropertyWriteSpec pointers[] = {fun, path};
        ptr.payload = payload(std::span(pointers, repeat ? 1 : 2));
        std::vector<PropertyWriteSpec> fields{ptr};
        if (!repeat) {
            args.name = "PayloadVariables";
            args.type_nodes = {{"MapProperty", 2}, {"NameProperty", 0}, {"StructProperty", 1}, {"MovieSceneEventPayloadVariable", 1},
                               {"/Script/MovieSceneTracks", 0}};
            args.payload.resize(8);
            fields.push_back(args);
            if (pin) {
                name.name = "BoundObjectPinName";
                name.type_nodes = {{"NameProperty", 0}};
                check(encode_fname_bytes(pkg, pin, name.payload, f.error), "event name");
                fields.push_back(name);
            }
        }
        fields.push_back(object("WeakEndpoint", weak));
        auto bytes = payload(fields);
        if (!repeat) {
            keys.name = "KeyValues";
            keys.type_nodes = {{"ArrayProperty", 1}, {"StructProperty", 1}, {"MovieSceneEvent", 1}, {"/Script/MovieSceneTracks", 0}};
            put(keys.payload, i32(1));
            append(keys.payload, bytes);
            bytes = payload(std::span(&keys, 1));
        }
        auto field = f.decode({{"StructProperty", 1}, {repeat ? "MovieSceneEvent" : "MovieSceneEventChannel", 1},
                               {"/Script/MovieSceneTracks", 0}}, bytes);
        field.name = repeat ? "Event" : "EventChannel";
        return field;
    };
    auto& section = pkg.exports.front();
    const auto empty = event(0, 0, 0, "None"), stale = event(0, 0, 0, "One"), hidden = event(0, 0, 0, nullptr);
    const auto plain = event(9, 8, 0, "None"), bound = event(9, 8, 9, "One");
    field_detail::EditContext edit{&section, nullptr, true};
    check(f.encode(plain, empty.vsl_value, true, true, edit) == empty.raw_value, "clear both event references");
    check(f.encode(bound, empty.vsl_value, true, true, edit) == empty.raw_value, "clear event and owner");
    check(f.encode(stale, empty.vsl_value, true, false, {&section}) == empty.raw_value, "reset unused pin");
    check(f.encode(empty, hidden.vsl_value, true, true, edit) == hidden.raw_value, "remove only a default pin");
    f.encode(stale, hidden.vsl_value, false, true, edit);
    f.encode(plain, empty.vsl_value, false, false, {&section});
    f.encode(plain, event(0, 8, 0, "None").vsl_value, false, true, edit);
    f.encode(plain, event(9, 0, 0, "None").vsl_value, false, true, edit);
    f.encode(bound, stale.vsl_value, false, true, edit);
    f.encode(event(9, 8, 8, "One"), empty.vsl_value, false, true, edit);
    f.encode(event(9, 8, 9, "Two"), empty.vsl_value, false, true, edit);
    pkg.exports[7].outer_index = 0;
    f.encode(plain, empty.vsl_value, false, true, edit);
    pkg.exports[7].outer_index = 7;
    edit.restoring = true;
    check(f.encode(hidden, empty.vsl_value, true, true, edit) == empty.raw_value, "restore pin tag");
    check(f.encode(empty, bound.vsl_value, true, true, edit) == bound.raw_value, "restore event argument");
    edit.restoring = false;
    const auto repeat = event(9, 8, 0, nullptr, true), off = event(0, 0, 0, nullptr, true);
    f.encode(repeat, off.vsl_value, false, true, edit);
    pkg.imports[1].object_name = "MovieSceneEventRepeaterSection";
    check(f.encode(repeat, off.vsl_value, true, true, edit) == off.raw_value, "clear repeating event");
    pkg.reflection.reset();
    f.encode(repeat, off.vsl_value, false, true, edit);
}

void transient_tags() {
    Fixture f;
    auto& pkg = f.pkg;
    auto registry = std::make_shared<BootstrapRegistry>();
    check(registry->load_text(R"(package /ue/reflection
        Snapshot : /ue/bootstrap/reflection/UEReflection {
            Version = 4
            Types = [
                { Path = "/Script/Test.Object", Kind = "Class", Fields = [
                    { Name = "Cache", Kind = "ObjectProperty", Flags = "0x2000", Target = "/Script/Test.Object" }
                ] }
                { Path = "/Script/Test.Record", Kind = "Struct", Fields = [
                    { Name = "Cache", Kind = "WeakObjectProperty", Flags = "0x2000", Target = "/Script/Test.Object" }
                    { Name = "Saved", Kind = "ObjectProperty", Target = "/Script/Test.Object" }
                ] }
            ]
        })", f.error), "transient declaration: " + f.error);
    pkg.reflection = registry;
    pkg.imports = {{"/Script/CoreUObject", "Package", 0, "/Script/Test", "", false},
                   {"/Script/CoreUObject", "Class", -1, "Object", "", false}};
    pkg.names.insert(pkg.names.end(), {"ObjectProperty", "Cache", "Saved", "/Script/Test"});
    pkg.summary.ue4_version = 522;
    auto& exp = pkg.exports.front();
    exp.class_index = -2;
    std::vector<PropertyWriteSpec> fields(2);
    fields[0].name = "Cache";
    fields[1].name = "Saved";
    for (auto& item : fields) { item.type_nodes = {{"ObjectProperty", 0}}; item.payload.resize(4); }
    auto payload = [&](std::span<const PropertyWriteSpec> list) {
        Buffer data;
        check(encode_struct_property_payload(pkg, list, data, f.error), "cache tags: " + f.error);
        return data;
    };
    for (const auto version : {1009, 1012}) {
        pkg.summary.ue5_version = version;
        const auto both = payload(fields), kept = payload(std::span(fields).subspan(1));
        const auto type = version == 1009 ? Types{{"StructProperty", 1}, {"Record", 0}} :
            Types{{"StructProperty", 1}, {"Record", 1}, {"/Script/Test", 0}};
        const auto old = f.decode(type, both), next = f.decode(type, kept);
        field_detail::EditContext edit{&exp, nullptr, true};
        f.encode(old, next.vsl_value, false, false, {&exp});
        f.encode(old, "{ Cache = null }", false, true, edit);
        f.encode(old, "{ }", false, true, edit);
        f.encode(old, "{ Saved = \"Export:1:Widget\" }", false, true, edit);
        check(f.encode(old, next.vsl_value, true, true, edit) == kept, "remove exactly one empty transient tag");
        f.encode(next, old.vsl_value, false, true, edit);
        fields[0].payload[0] = 1;
        f.encode(f.decode(type, payload(fields)), next.vsl_value, false, true, edit);
        fields[0].payload[0] = 0;
        fields.push_back(fields.front());
        f.encode(f.decode(type, payload(fields)), old.vsl_value, false, true, edit);
        fields.pop_back();
        edit.restoring = true;
        check(f.encode(next, old.vsl_value, true, true, edit) == both, "rebuild cache tag from declaration");
        f.encode(next, "{ Cache = \"Export:1:Widget\", Saved = null }", false, true, edit);
        if (version < 1012) continue;
        auto block = [](Buffer bytes) {
            bytes.insert(bytes.begin(), 0);
            bytes.push_back(77);
            return bytes;
        };
        exp.raw_tail = block(both);
        exp.script_end_offset = exp.raw_tail.size() - 1;
        const auto parsed = text::parse_text("Value = null");
        const auto& m = parsed.model;
        FieldEdit prune{"Cache", 0, "ObjectProperty", m, m.value_of_entry(m.root_entries.front()), nullptr, true, 0, nullptr, true};
        ExportRewrite out;
        check(prepare_field_edit(pkg, 0, prune, out, f.error) && out.bytes == block(kept) && out.removed_ordinal == 0 &&
              out.update_script_offsets && out.script_end_offset == kept.size() + 1, "cache export edit: " + f.error);
        prune.ordinal = 1;
        check(!prepare_field_edit(pkg, 0, prune, out, f.error) && out.bytes == block(kept), "cache ordinal mismatch");
        prune.ordinal = 0;
        prune.allow_container_changes = false;
        check(!prepare_field_edit(pkg, 0, prune, out, f.error), "cache requires explicit deletion");
        prune.allow_container_changes = true;
        exp.raw_tail = out.bytes;
        PackageEditReceipt empty;
        prune.undo = &empty;
        check(!prepare_field_edit(pkg, 0, prune, out, f.error), "empty receipt cannot restore an absent field");
    }
}

void generated_declarations() {
    Fixture f;
    auto& pkg = f.pkg;
    auto registry = std::make_shared<BootstrapRegistry>();
    check(registry->load_text(R"(package /ue/reflection
        Snapshot : /ue/bootstrap/reflection/UEReflection {
            Version = 4
            Types = [
                { Path = "/Script/CoreUObject.Class", Kind = "Class" }
                { Path = "/Script/Engine.BlueprintGeneratedClass", Kind = "Class", Super = "/Script/CoreUObject.Class" }
                { Path = "/Script/Engine.Actor", Kind = "Class", Fields = [
                    { Name = "Owner", Kind = "ObjectProperty", Target = "/Script/Engine.Actor" }
                ] }
                { Path = "/Game/Objects/Example.Example_C", Kind = "Class", Super = "/Script/Engine.Actor", Flags = "0x40000", Fields = [
                    { Name = "Peer", Kind = "ObjectProperty", Target = "/Game/Objects/Example.Example_C" }
                    { Name = "Changed", Kind = "MulticastInlineDelegateProperty", Target = "/Game/Objects/Example.Example_C:Changed__DelegateSignature" }
                ], Functions = [
                    { Name = "Changed__DelegateSignature", Flags = "0x120000", MemberGuid = "11112222333344445555666677778888" }
                ] }
                { Path = "/Game/Other/Example.Example_C", Kind = "Class", Super = "/Script/Engine.Actor", Flags = "0x40000" }
                { Path = "/Game/Test/Example.Example_C", Kind = "Class", Super = "/Script/Engine.Actor", Flags = "0x0" }
            ]
        })", f.error), "blueprint reflection: " + f.error);
    pkg.reflection = registry;
    pkg.imports = {{"/Script/CoreUObject", "Package", 0, "/Script/Engine", "", false},
                   {"/Script/CoreUObject", "Class", -1, "BlueprintGeneratedClass", "", false},
                   {"/Script/CoreUObject", "Class", -1, "Actor", "", false},
                   {"/Script/CoreUObject", "Package", 0, "/Game/Objects/Example", "", false},
                   {"/Script/Engine", "BlueprintGeneratedClass", -4, "Example_C", "", false}};
    pkg.summary.folder_name = "/Game/Objects/Example";
    pkg.exports.resize(3);
    auto& cls = pkg.exports[0];
    cls.class_index = -2;
    cls.super_index = -3;
    cls.object_name = "Example_C";
    cls.object_flags = 1;
    pkg.exports[1].class_index = 1;
    pkg.exports[2].class_index = -5;
    const auto* peer = field_detail::property_declaration(pkg, pkg.exports[1], "Peer", 0);
    check(peer && peer == field_detail::property_declaration(pkg, pkg.exports[2], "Peer", 0) &&
        field_detail::property_declaration(pkg, pkg.exports[2], "Owner", 0) &&
        field_detail::compatible_reference(pkg, peer, "ObjectProperty", 3), "blueprint class identity and native inheritance");
    constexpr std::string_view signature = "Changed__DelegateSignature", guid = "11112222333344445555666677778888";
    for (i32 parent : {1, -5}) {
        check(field_detail::blueprint_delegate(pkg, parent, signature, guid, true) &&
            !field_detail::blueprint_delegate(pkg, parent, signature, guid, false) &&
            !field_detail::blueprint_delegate(pkg, parent, signature, "11112222333344445555666677778889", true) &&
            !field_detail::blueprint_delegate(pkg, parent, "Unknown__DelegateSignature", guid, true), "dispatcher signature identity");
    }
    auto reject = [&] { check(!field_detail::property_declaration(pkg, pkg.exports[2], "Peer", 0) &&
                           !field_detail::blueprint_delegate(pkg, -5, signature, guid, true) &&
                           !field_detail::compatible_reference(pkg, peer, "ObjectProperty", 3), "invalid generated target"); };
    pkg.imports[3].object_name = "/Game/Other/Example";
    reject();
    pkg.imports[3].object_name = "/Game/Test/Example";
    reject();
    pkg.imports[3].object_name = pkg.summary.folder_name;
    pkg.imports[3].is_optional = true;
    reject();
    pkg.imports[3].is_optional = false;
    pkg.imports[4].is_optional = true;
    reject();
    pkg.imports[4].is_optional = false;
    pkg.imports[4].class_name = "Actor";
    reject();
    cls.super_index = -2;
    check(!field_detail::property_declaration(pkg, pkg.exports[1], "Peer", 0), "wrong generated superclass");
}

void references() {
    Fixture f;
    auto n = f.decode({{"NameProperty", 0}}, {4,0,0,0,3,0,0,0});
    f.roundtrip(n);
    check(f.encode(n, "\"Two_2\"") == Buffer{5,0,0,0,3,0,0,0}, "numbered FName");
    f.encode(n, "\"Missing_2\"", false);
    auto s = f.decode({{"SoftObjectProperty", 0}}, {1,0,0,0});
    f.roundtrip(s);
    check(f.encode(s, "\"/Game/Demo.Second\"") == Buffer{2,0,0,0}, "soft path lookup");
    f.encode(s, "\"/Game/Demo.Unknown\"", false);
    f.encode(f.decode(s.type_nodes, {9,0,0,0}), s.vsl_value, false);
    auto i = f.decode({{"InterfaceProperty", 0}}, {1,0,0,0});
    f.roundtrip(i);
    check(f.encode(i, "null") == Buffer(4), "null interface");
    f.encode(i, "\"Export:2:Widget\"", false);
    f.encode(i, "\"Export:1:Wrong\"", false);
    Buffer d;
    put(d, 1u); put(d, 1u); put(d, 4u); put(d, 0u);
    f.roundtrip(f.decode({{"MulticastSparseDelegateProperty", 0}}, d));
    f.roundtrip(f.decode({{"LazyObjectProperty", 0}}, Buffer(16)));
    f.pkg.summary.custom_versions.push_back({resolve_custom_version_key("ReleaseObject"), 30, "ReleaseObject"});
    Buffer path;
    put(path, 1u); put(path, 4u); put(path, 0u); put(path, 1u);
    auto fp = f.decode({{"FieldPathProperty", 0}}, path);
    f.roundtrip(fp);
    f.encode(fp, "{ Path = [\"One\"], Owner = null }", false);
}

void named_references() {
    Fixture f;
    f.pkg.imports.resize(2);
    f.pkg.imports[0].object_name = "StaticMeshTransformer";
    f.pkg.imports[0].class_name = "ScriptStruct";
    f.pkg.imports[0].outer_index = -2;
    f.pkg.imports[1].object_name = "/Script/MeshPartitionEditor";
    f.pkg.imports[1].class_name = "Package";
    for (auto& entry : f.pkg.imports) entry.class_package = "/Script/CoreUObject";
    const auto reference = [](i32 i) { return i == -1 ? "Transformer" : i == 1 ? "Widget" : i == 0 ? "null" : ""; };
    Buffer array;
    put(array, 3u); put(array, i32(-1)); put(array, 0u); put(array, 1u);
    const auto refs = f.decode({{"ArrayProperty", 1}, {"ObjectProperty", 0}}, array);
    std::string text;
    check(field_detail::project_references(f.pkg, refs, reference, text) && text == "[Transformer, null, Widget]",
          "signed package references");
    f.roundtrip(refs);
    f.encode(refs, text, false);
    std::vector<PropertyWriteSpec> fields(2);
    fields[0].name = "Header"; fields[0].type_nodes = refs.type_nodes; fields[0].payload = array;
    fields[1].name = "Body"; fields[1].type_nodes = {{"StrProperty", 0}};
    fields[1].payload = encode_fstring_bytes("Export:1:Widget");
    Buffer payload;
    check(encode_struct_property_payload(f.pkg, fields, payload, f.error), "reference fixture");
    const auto nested = f.decode({{"StructProperty", 1}, {"Record", 0}}, payload);
    const std::string expected = "{ Header = [Transformer, null, Widget], Body = \"Export:1:Widget\" }";
    check(field_detail::project_references(f.pkg, nested, reference, text) && text == expected, "typed nested reference");
    check(!field_detail::project_references(f.pkg, nested, [](i32 i) { return i ? "Item" : ""; }, text) &&
          text == expected, "nested callback failure is atomic");
    f.pkg.summary.ue4_version = 522;
    f.pkg.summary.ue5_version = 1018;
    f.pkg.summary.custom_versions.push_back({"E21E1CAAAF47425E89BF6AD44C44A8BB", 0, "InstancedStructCustomVersion"});
    Buffer instance;
    put(instance, i32(-1)); put(instance, i32(payload.size())); append(instance, payload);
    const auto value = f.decode({{"StructProperty", 1}, {"InstancedStruct", 1}, {"/Script/CoreUObject", 0}}, instance, 8);
    check(field_detail::project_references(f.pkg, value, reference, text) &&
          text.starts_with("{ ScriptStruct = Transformer, ") && text.ends_with("Fields = " + expected + " }"),
          "instanced type and nested references");
    f.roundtrip(value);
    const auto parsed = text::parse_text("Value = " + value.vsl_value);
    const auto& m = parsed.model;
    std::vector<std::string> tags;
    const field_detail::TagVisitor visit{[&](u32 id, const TaggedProperty& p, bool decoded) {
        check(decoded && id && id < m.values.size(), "nested tag value id");
        tags.push_back(p.name + ":" + p.type_display);
    }, {}};
    Buffer copy;
    check(!parsed.diags.has_errors() && field_detail::encode_edit_value(f.pkg, value, m, m.value_of_entry(m.root_entries.at(0)),
          copy, f.error, false, &visit) && copy == instance &&
          tags == std::vector<std::string>{"Header:ArrayProperty(ObjectProperty)", "Body:StrProperty"}, "nested tag identities");
}

void callback_signatures() {
    Fixture f;
    auto registry = std::make_shared<BootstrapRegistry>();
    check(registry->load_text(R"(S : UEReflection { Types = [
        { Path = "/Script/Example.Sample__DelegateSignature", Kind = "Delegate", Flags = "0x120000", Parameters = [
            { Name = "Amount", Kind = "FloatProperty", Direction = "In", Flags = "0x80" }] }
        { Path = "/Script/Example.Widget", Kind = "Class", Fields = [
            { Name = "Body", Kind = "DelegateProperty", Target = "/Script/Example.Sample__DelegateSignature" } ], Functions = [
            { Name = "Apply", Flags = "0x4020403", Parameters = [
                { Name = "Value", Kind = "FloatProperty", Direction = "In", Flags = "0x80" }] }
            { Name = "Wrong", Flags = "0x4020403", Parameters = [
                { Name = "Value", Kind = "IntProperty", Direction = "In", Flags = "0x80" }] }
            { Name = "Private", Flags = "0x4040403", Parameters = [
                { Name = "Value", Kind = "FloatProperty", Direction = "In", Flags = "0x80" }] }
        ] }
    ] })", f.error), f.error);
    auto& pkg = f.pkg;
    pkg.reflection = registry;
    pkg.imports = {{"/Script/CoreUObject", "Package", 0, "/Script/Example", "", false},
                   {"/Script/CoreUObject", "Class", -1, "Widget", "", false}};
    pkg.exports.front().class_index = -2;
    pkg.exports.emplace_back().object_name = "Other";
    const auto single = f.decode({{"DelegateProperty", 0}}, Buffer(12));
    std::vector<std::string> names;
    field_detail::EditContext ctx{&pkg.exports[0], registry->find_property("/Script/Example.Widget", "Body"), false, &names};
    const std::string self = R"({ Object = "Export:1:Widget", Function = "Apply" })";
    f.encode(single, self, false, false, ctx);
    ctx.allow_keys = true;
    f.encode(single, R"({ Object = "Export:1:Widget", Function = "Wrong" })", false, true, ctx);
    f.encode(single, R"({ Object = "Export:1:Widget", Function = "Private" })", false, true, ctx);
    f.encode(single, R"({ Object = "Export:2:Other", Function = "Apply" })", false, true, ctx);
    f.encode(single, R"({ Object = null, Function = "Apply" })", false, true, ctx);
    check(names.empty(), "invalid callbacks extended names");
    const auto bound = f.encode(single, self, true, true, ctx);
    check(names == std::vector<std::string>{"Apply"}, "callback name extension");
    pkg.names.push_back(names.front());
    check(f.encode(f.decode(single.type_nodes, bound), single.vsl_value, true, true, ctx) == single.raw_value, "unbind callback");
    Buffer records;
    put(records, i32(2)); append(records, single.raw_value); append(records, bound);
    const auto multi = f.decode({{"MulticastSparseDelegateProperty", 0}}, records);
    const auto swapped = "[" + self + ", " + single.vsl_value + "]";
    ctx.declaration = nullptr;
    ctx.allow_keys = false;
    f.encode(multi, swapped, false, false, ctx);
    ctx.allow_keys = true;
    f.encode(multi, "[" + self + ", " + self + "]", false, true, ctx);
    const auto moved = f.encode(multi, swapped, true, true, ctx);
    check(moved != records && f.encode(f.decode(multi.type_nodes, moved), multi.vsl_value, true, true, ctx) == records,
          "complete delegate permutation");
}

void synthetic_tags() {
    Fixture f;
    auto exercise = [&](const std::string& kind, Buffer bytes, const std::string& edit, const std::string& invalid) {
        const auto original = f.decode({{kind, 0}}, bytes);
        f.roundtrip(original);
        auto updated = f.encode(original, edit);
        check(updated != bytes && f.encode(f.decode(original.type_nodes, updated), original.vsl_value) == bytes,
              "edit and restore " + kind);
        f.encode(original, invalid, false);
        bytes.pop_back();
        check(f.decode(original.type_nodes, bytes).opaque_value, "truncation " + kind);
    };
    exercise("Int16Property", Buffer(2), "-32768", "32768");
    exercise("UInt16Property", Buffer(2), "65535", "-1");
    exercise("Int64Property", Buffer(8), "-9223372036854775807", "1.5");
    exercise("ClassProperty", Buffer(4), "\"Export:1:Widget\"", "\"Export:1:Missing\"");
    exercise("WeakObjectProperty", Buffer(4), "\"Export:1:Widget\"", "\"Export:2:Widget\"");
    exercise("SoftClassProperty", Buffer(4), "\"/Game/Demo.First\"", "\"/Game/Demo.Missing\"");
    exercise("DelegateProperty", Buffer(12), "{ Object = \"Export:1:Widget\", Function = \"One\" }",
             "{ Object = null, Function = \"Missing\" }");
    exercise("FieldPathProperty", {1,0,0,0,4,0,0,0,0,0,0,0}, "{ Path = [\"Body\"] }", "{ Path = [\"Missing\"] }");
    exercise("AnsiStrProperty", Buffer(4), "\"Plain\"", "\"中\"");
    exercise("Utf8StrProperty", Buffer(4), "\"中\"", "true");
}

void scalar_limits() {
    Fixture f;
    check(!f.decode({{"IntProperty", 0}}, Buffer(3)).is_in_place_patchable, "truncated int");
    check(!f.decode({{"FloatProperty", 0}}, Buffer(8)).is_in_place_patchable, "wrong float width");
    check(!f.decode({{"StructProperty", 1}, {"Vector3f", 0}}, Buffer(24)).is_in_place_patchable, "wrong vector width");
    check(!f.decode({{"StructProperty", 1}, {"Vector", 1}, {"/Script/Demo", 0}}, Buffer(24)).is_in_place_patchable,
          "unrelated struct with the same short name");
    check(f.decode({{"StructProperty", 1}, {"Vector", 1}, {"/Script/CoreUObject", 0}}, Buffer(24)).is_in_place_patchable,
          "core vector width");
    auto u = f.decode({{"UInt64Property", 0}}, Buffer(8, 0xff));
    f.roundtrip(u);
    check(u.vsl_value == "\"18446744073709551615\"", "uint64 string");
    f.encode(u, "\"18446744073709551616\"", false);
    f.encode(u, "-1", false);
    auto single = f.decode({{"FloatProperty", 0}}, Buffer(4));
    for (const auto& kind : {"FloatProperty", "DoubleProperty"}) {
        Buffer bytes(std::string_view(kind) == "FloatProperty" ? 4 : 8);
        bytes.back() = 0x80;
        const auto zero = f.decode({{kind, 0}}, bytes);
        f.roundtrip(zero);
        const auto changed = f.decode(zero.type_nodes, f.encode(zero, "1.5"));
        check(zero.vsl_value == "\"-0.0\"" && f.encode(changed, zero.vsl_value) == bytes &&
              f.encode(zero, "0.0") == bytes && f.encode(changed, "0.0") == Buffer(bytes.size()),
              "signed zero survives reverse field edit and legacy numeric no-op");
        f.encode(zero, "\"0.0\"", false);
    }
    for (const auto n : {std::numeric_limits<float>::max(), std::numeric_limits<float>::lowest()}) {
        Buffer data;
        put(data, n);
        f.roundtrip(f.decode(single.type_nodes, data));
    }
    f.encode(single, "1.0e-80", false);
    f.encode(single, "1.0e80", false);
    auto b = f.decode({{"BoolProperty", 0}}, {});
    check(f.encode(b, "true") == Buffer{1}, "single bool");
    f.encode(b, "1", false);
    auto narrow = f.decode({{"AnsiStrProperty", 0}}, {1,0,0,0,'A'});
    f.roundtrip(narrow);
    f.encode(narrow, "\"中\"", false);
    auto utf = f.decode({{"Utf8StrProperty", 0}}, {3,0,0,0,0xe4,0xb8,0xad});
    f.roundtrip(utf);
    check(f.encode(utf, "\"AB\"") == Buffer{2,0,0,0,'A','B'}, "no terminator");
    f.encode(f.decode(utf.type_nodes, {1,0,0,0,0xff}), "\"AB\"", false);
    auto bad = f.decode({{"StrProperty", 0}}, {0,0,0,128});
    f.encode(bad, "\"ignored\"", false);
}
}

int main() {
    try {
        text_and_map();
        null_slots();
        container_edits();
        edit_export_tags();
        nested_fields();
        pin_types();
        terminal_types();
        niagara_variables();
        enums_and_ticks();
        legacy_enum_edits();
        native_structs();
        string_pin_description();
        legacy_hints();
        material_input_arrays();
        object_assignments();
        archived_inputs();
        spawn_classes();
        navigation_area();
        notify_swap();
        empty_event_field();
        movie_event_bindings();
        transient_tags();
        generated_declarations();
        references();
        named_references();
        callback_signatures();
        synthetic_tags();
        scalar_limits();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
    return 0;
}
