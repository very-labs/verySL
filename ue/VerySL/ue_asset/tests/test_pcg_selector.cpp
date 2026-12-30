#include "../src/package/pcg_selector.hpp"
#include "vsl/ext/ue_asset/tagged_props.hpp"
#include "vsl/text/parser.hpp"

#include <cstddef>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {
using namespace vsl;
using namespace vsl::ext::ue_asset;
using field_detail::pcg_selector;
using Bytes = std::vector<u8>;
constexpr std::string_view input = "PCGAttributePropertyInputSelector";

void check(bool ok, std::string_view what) {
    if (!ok) throw std::runtime_error(std::string(what));
}

PackageData fixture() {
    PackageData p;
    p.summary.ue5_version = 1018;
    p.summary.custom_versions.push_back({"2763920D0F784B39986E4BB3A88D666D", 27, "PCGBaseVer"});
    p.names = {"None", "AttributeName", "NameProperty", "From", "To", "ExtraNames", "ArrayProperty", "StrProperty",
               "Selection", "EnumProperty", "EPCGAttributePropertySelection", "/Script/PCG", "IntProperty",
               "EPCGAttributePropertySelection::Attribute", "EPCGAttributePropertySelection::Property", "/Script/Other",
               "EPCGAttributePropertySelection::PointProperty", "Other", "StructProperty", std::string(input)};
    return p;
}

void append(Bytes& dest, const Bytes& data) { dest.insert(dest.end(), data.begin(), data.end()); }

Bytes tag(const PackageData& p, std::string name, std::vector<PropertyTypeNode> type, const Bytes& value) {
    PropertyWriteSpec spec;
    spec.name = name;
    spec.type_nodes = type;
    spec.payload = value;
    Bytes bytes;
    std::string error;
    check(encode_tagged_property(p, spec, bytes, error), "encode tag");
    return bytes;
}

Bytes sample(const PackageData& p, u8 index = 3, std::string_view extra = "X", u8 selection = 13,
             std::string module = "/Script/PCG") {
    Bytes value(8);
    value[0] = selection;
    auto bytes = tag(p, "Selection", {{"EnumProperty", 2}, {"EPCGAttributePropertySelection", 1}, {module, 0},
                                      {"IntProperty", 0}}, value);
    value[0] = index;
    append(bytes, tag(p, "AttributeName", {{"NameProperty", 0}}, value));
    Bytes list{1, 0, 0, 0};
    append(list, encode_fstring_bytes(extra));
    append(bytes, tag(p, "ExtraNames", {{"ArrayProperty", 1}, {"StrProperty", 0}}, list));
    append(bytes, Bytes(8));
    return bytes;
}

std::string decode(const PackageData& p, const Bytes& bytes, bool ok = true, std::string_view name = input) {
    std::string result = "Value = ";
    size_t pos = 0;
    Bytes out;
    check(pcg_selector(p, name, bytes, pos, nullptr, 0, result, out) == ok, "decode result");
    check(pos == (ok ? bytes.size() : 0) && out.empty() && (ok || result == "Value = "), "decode boundary");
    return result;
}

Bytes encode(const PackageData& p, const Bytes& bytes, const std::string& edit, bool ok = true,
             std::string_view name = input) {
    auto parsed = text::parse_text(edit + "\n");
    const auto& m = parsed.model;
    check(!parsed.diags.has_errors() && m.root_entries.size() == 1, edit);
    const auto id = m.value_of_entry(m.root_entries.front());
    std::string text;
    size_t pos = 0;
    Bytes out{99};
    check(pcg_selector(p, name, bytes, pos, &m, id, text, out) == ok, edit);
    check(pos == (ok ? bytes.size() : 0) && out.front() == 99 && (ok || out.size() == 1) && text.empty(), "encode boundary");
    return {out.begin() + 1, out.end()};
}

void roundtrip() {
    auto p = fixture();
    const auto bytes = sample(p);
    const auto changed = sample(p, 4, "Axis\u03a9");
    const auto edit = decode(p, changed);
    check(edit.find("AttributeName = \"To\"") != edit.npos && edit.find("Axis\u03a9") != edit.npos, "editable fields");
    for (auto name : {"PCGAttributePropertyInputSelector", "PCGAttributePropertyOutputSelector",
                      "PCGAttributePropertyOutputNoSourceSelector", "PCGAttributePropertySelector"}) {
        const auto original = decode(p, bytes, true, name);
        check(encode(p, bytes, original, true, name) == bytes, "exact bytes");
        check(encode(p, bytes, edit, true, name) == changed, "resize and edit");
        check(encode(p, changed, original, true, name) == bytes, "restore");
    }
    p.summary.ue5_version = 1017;
    for (int version : {25, 26, 27}) {
        p.summary.custom_versions[0].version = version;
        check(encode(p, bytes, decode(p, bytes)) == bytes, "supported versions");
    }
    Bytes joined(8);
    append(joined, bytes);
    joined.push_back(99);
    size_t pos = 0;
    Bytes out;
    std::string text;
    check(pcg_selector(p, input, joined, pos, nullptr, 0, text, out) && pos == 8, "empty selector");
    check(pcg_selector(p, input, joined, pos, nullptr, 0, text, out) && pos == joined.size() - 1, "array stride");
}

void failures() {
    auto p = fixture();
    const auto bytes = sample(p);
    const auto text = decode(p, bytes);
    for (auto replacement : {"42", "\"Missing\"", "[1]"})
        encode(p, bytes, std::string(text).replace(text.find("\"From\""), 6, replacement), false);
    encode(p, bytes, std::string(text).replace(text.find("\"X\""), 3, "1"), false);
    encode(p, bytes, std::string(text).replace(text.find("ExtraNames"), 10, "Other"), false);
    encode(p, bytes, decode(p, sample(p, 3, "X", 14)), false);
    decode(p, bytes, false, "PCGAttributePropertyOtherSelector");
    decode(p, sample(p, 255), false);
    decode(p, sample(p, 3, "X", 16), false);
    decode(p, sample(p, 3, "X", 13, "/Script/Other"), false);
    for (size_t i = 0; i < bytes.size(); ++i) decode(p, Bytes(bytes.begin(), bytes.begin() + i), false);
    for (auto key : {"Other", "AttributeName"}) {
        auto invalid = tag(p, key, {{"StructProperty", 1}, {std::string(input), 1}, {"/Script/PCG", 0}}, bytes);
        append(invalid, Bytes(8));
        decode(p, invalid, false);
    }
    auto duplicate = tag(p, "AttributeName", {{"NameProperty", 0}}, Bytes(8));
    append(duplicate, bytes);
    decode(p, duplicate, false);
    size_t pos = std::numeric_limits<size_t>::max();
    std::string result;
    Bytes out;
    check(!pcg_selector(p, input, bytes, pos, nullptr, 0, result, out), "position overflow");
    for (auto version : {24, 28}) {
        p.summary.custom_versions[0].version = version;
        decode(p, bytes, false);
    }
    p.summary.custom_versions.clear();
    decode(p, bytes, false);
}
}

int main() {
    try {
        roundtrip();
        failures();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
    return 0;
}
