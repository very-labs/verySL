#include "vsl/ext/ue_asset/graph_pin_codec.hpp"
#include "vsl/ext/ue_asset/tagged_props.hpp"
#include "vsl/ext/ue_asset/asset_index.hpp"
#include "vsl/ext/ue_asset/ue_extension.hpp"
#include "vsl/ext/ue_asset/data_block.hpp"
#include "vsl/ext/ue_asset/event_graph.hpp"
#include "vsl/ext/ue_asset/export_text.hpp"
#include "vsl/text/parser.hpp"
#include "vsl/text/printer.hpp"

#include <algorithm>
#include <bit>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using namespace vsl;
using namespace vsl::ext::ue_asset;

namespace {

void require(bool ok, const std::string& why) {
    if (!ok) throw std::runtime_error(why);
}

struct Fixture {
    PackageData pkg;
    std::vector<u8> bytes;
    void word(u32 v) { for (unsigned i = 0; i < 4; ++i) bytes.push_back(u8(v >> (8 * i))); }
    void guid(u32 v) { word(v); word(0); word(0); word(0); }
    void name(u32 v, u32 number = 0) { word(v); word(number); }
    void ref(u32 owner, u32 id) { word(0); word(owner); guid(id); }
    void str(std::string_view s) {
        word(u32(s.size() + 1));
        bytes.insert(bytes.end(), s.begin(), s.end());
        bytes.push_back(0);
    }
    void version(std::string_view key, i32 value) {
        pkg.summary.custom_versions.push_back({resolve_custom_version_key(key), value, {}});
    }

    explicit Fixture(bool modern, std::string_view initial = "42", u8 container = 3, bool int_value = false) {
        pkg.names = {"None", "Value", "int", "object", "OnChanged"};
        pkg.exports.resize(2);
        pkg.imports.resize(1);
        version("BlueprintsObject", modern ? 10 : 4);
        version("FrameworkObject", modern ? 31 : 25);
        if (modern) {
            version("UE5ReleaseStream", 36);
            version("UE5MainStream", 50);
            version("EditorObject", 32);
            version("ReleaseObject", 32);
            version("FortniteMainBranch", 260);
        }
        word(2); word(1);
        ref(1, 42); word(1); guid(42);
        if (modern) {
            name(1, 2);
            word(0); bytes.push_back(1);
            word(0); bytes.push_back(0); str("Example"); str("Key"); str("Get {X}"); str("Notes");
            word(1); str("X"); bytes.push_back(4);
            word(0); bytes.push_back(255); word(1); str("Value");
            word(3);
        } else {
            str("Value_1"); word(0); bytes.push_back(255);
        }
        str("Tooltip"); bytes.push_back(1);
        if (modern) {
            name(2); name(0); word(0); bytes.push_back(container);
            if (container == 3) { name(int_value ? 2 : 3); name(0); word(int_value ? 0 : -1); word(1); word(0); word(1); }
        } else {
            str("int"); str("None"); word(0); word(1);
        }
        word(1); word(0); word(-1); name(4); guid(10); word(1);
        if (modern) { word(0); word(1); }
        str(initial); str("0"); word(-1);
        word(8); bytes.push_back(0); str("Test"); str("Id");
        word(-4); bytes.insert(bytes.end(), {0x2d, 0x4e, 0x3d, 0xd8, 0, 0xde, 0, 0});
        if (modern) str("Editor");
        word(1); ref(2, 43); word(1); ref(1, 44); ref(1, 45); word(1);
        guid(9); word(0x21);
    }
};

void test_independent_model(const PackageData& pkg, std::span<const u8> input, bool user = false) {
    CodecRegistry registry;
    register_graph_pin_codec(registry, {}, PinDefaults::Verbatim);
    std::string error;
    require(registry.load_schema_text(R"(package /test
GraphPins : CodecSchema {
    TargetClass = /Script/Test.Node
    Pins : CodecField { Wire = .Custom, CustomOp = ue.graph.pins }
}
UserPins : CodecSchema {
    TargetClass = /Script/Test.User
    Pins : CodecField { Wire = .Custom, CustomOp = ue.graph.userPins }
}
)", error), error);
    CodecVersionContext ctx;
    ctx.package = &pkg;
    const auto target = user ? "/Script/Test.User" : "/Script/Test.Node";
    Model model;
    require(registry.decode_tail(target, input, ctx, model, error), error);
    auto detached = text::parse_text(text::print_model(model));
    std::vector<u8> bytes;
    require(!detached.diags.has_errors() && registry.encode_tail(target, detached.model, ctx, bytes, error), error);
    require(std::ranges::equal(bytes, input), "detached model changed pin bytes");
}

void test_fixture(bool modern) {
    Fixture f(modern);
    std::vector<GraphPin> pins;
    size_t consumed = 0;
    std::string err;
    const auto size = f.bytes.size();
    CodecRegistry registry;
    register_graph_pin_codec(registry);
    require(registry.load_schema_text(R"(package /test
PinsRecord : CodecSchema {
    TargetClass = /Script/Test.Node
    Pins : CodecField { Wire = .Custom, CustomOp = ue.graph.pins }
    DerivedTailHex : CodecField { Wire = .Custom, CustomOp = ue.graph.suffix }
}
)", err), err);
    CodecVersionContext ctx;
    ctx.package = &f.pkg;
    Model decoded;
    const auto target = "/Script/Test.Node";
    if (modern) {
        Fixture nested(true, R"ue(((1,(X=1.000000,Label=NSLOCTEXT("UI","Hello","a,()\"b"),Flags[2]=True)), (2,(X=2.50,Ref=Texture2D'/Game/Art/T.T',Flags=))))ue");
        ctx.package = &nested.pkg;
        require(registry.decode_tail(target, nested.bytes, ctx, decoded, err), err);
        unsigned changes = 0;
        for (const auto& e : decoded.entries) {
            if (!e.head) continue;
            const auto key = decoded.format_ref(e.head);
            if (key != "X" && key != "Source" && key != "Path") continue;
            auto& x = decoded.values[decoded.value_of_entry(e)];
            if (key == "X") {
                require(x.kind == ValueKind::Float, "typed float");
                if (std::bit_cast<double>(x.payload) == 1.0) x.payload = std::bit_cast<u64>(3.75);
            } else {
                require(x.kind == ValueKind::String, "typed literal member");
                x.payload = decoded.intern_string(key == "Source" ? "\u65B0\u5185\u5BB9, (\"ok\")" : "/Game/Art/T2.T2");
            }
            ++changes;
        }
        require(changes == 4, "nested struct fields");
        std::vector<u8> bytes;
        require(registry.rewrite_tail(target, nested.bytes, decoded, ctx, bytes, err), err);
        require(decode_graph_pins(nested.pkg, bytes, pins, consumed, err) && pins.back().default_value ==
                "((1,(X=3.75,Label=NSLOCTEXT(\"UI\",\"Hello\",\"\u65B0\u5185\u5BB9, (\\\"ok\\\")\"),Flags[2]=True)), (2,(X=2.50,Ref=Texture2D'/Game/Art/T2.T2',Flags=)))", "preserve adjacent text");
        Fixture array(true, "(01, 2)", 1);
        test_independent_model(array.pkg, array.bytes);
        ctx.package = &array.pkg;
        require(registry.decode_tail(target, array.bytes, ctx, decoded, err), err);
        auto vsl = text::print_model(decoded);
        const auto start = vsl.find("Default = [");
        require(start != vsl.npos, "missing typed array default");
        vsl.replace(start, vsl.find(']', start) - start + 1, "Default = [1, 2, 3]");
        auto added = text::parse_text(vsl);
        require(!added.diags.has_errors() && registry.rewrite_tail(target, array.bytes, added.model, ctx, bytes, err), err);
        require(decode_graph_pins(array.pkg, bytes, pins, consumed, err) && pins.back().default_value == "(01, 2,3)",
                "binary array append preserves old tokens");
        auto edit_container = [&](u8 kind, std::string_view initial, std::string_view edited, std::string_view expected) {
            Fixture sample(true, initial, kind, true);
            ctx.package = &sample.pkg;
            require(registry.decode_tail(target, sample.bytes, ctx, decoded, err), err);
            auto source = text::print_model(decoded);
            const auto first = source.find("Default = [");
            require(first != source.npos, "missing container default");
            source.replace(first, source.find(']', first) - first + 1, "Default = " + std::string(edited));
            auto desired = text::parse_text(source);
            require(!desired.diags.has_errors() && registry.rewrite_tail(target, sample.bytes, desired.model, ctx, bytes, err), err);
            require(decode_graph_pins(sample.pkg, bytes, pins, consumed, err) && pins.back().default_value == expected, "binary container round trip");
        };
        edit_container(1, "", "[7]", "(7)");
        edit_container(2, "()", "[2, 3]", "(2,3)");
        edit_container(2, "(02,3)", "[2]", "(02)");
        edit_container(3, "()", "[{key=1,val=2}]", "((1,2))");
        edit_container(3, "((01,2),(3,4))", "[{key=1,val=2}]", "((01,2))");
        ctx.package = &f.pkg;
    }
    require(registry.decode_tail(target, f.bytes, ctx, decoded, err), err);
    std::vector<u8> detached;
    require(registry.encode_tail(target, decoded, ctx, detached, err) && detached == f.bytes, err);
    auto relocated = decoded;
    for (const auto& e : relocated.entries) {
        if (e.head && relocated.format_ref(e.head) == "Tooltip")
            relocated.values[relocated.value_of_entry(e)].payload = relocated.intern_string("longer tooltip");
    }
    require(registry.encode_tail(target, relocated, ctx, detached, err) && detached != f.bytes &&
            decode_graph_pins(f.pkg, detached, pins, consumed, err) && pins.back().tooltip == "longer tooltip",
            "model edit not encoded");
    auto source = text::print_model(decoded);
    source.replace(source.find("\"42\""), 4, "\"\u4E2D\u6587😀\"");
    auto edited = text::parse_text(source);
    std::vector<u8> generated;
    require(registry.rewrite_tail(target, f.bytes, edited.model, ctx, generated, err), err);
    require(decode_graph_pins(f.pkg, generated, pins, consumed, err) && pins.back().default_value == "\u4E2D\u6587😀", "edited default");
    source.replace(source.find("Value_1"), 7, "Changed");
    auto unsupported = text::parse_text(source);
    auto saved = generated;
    require(!registry.rewrite_tail(target, f.bytes, unsupported.model, ctx, generated, err) && saved == generated, "unsupported pin edit");
    f.word(123);
    Model with_suffix;
    require(registry.decode_tail(target, f.bytes, ctx, with_suffix, err), err);
    auto mixed = text::print_model(with_suffix);
    mixed.replace(mixed.find("\"42\""), 4, "\"1234\"");
    auto valid = text::parse_text(mixed);
    require(!valid.diags.has_errors() && registry.rewrite_tail(target, f.bytes, valid.model, ctx, generated, err) &&
            generated.size() > size + 4 && std::ranges::equal(std::span(generated).last(4), std::span(f.bytes).last(4)),
            "pin edit preserves derived bytes");
    saved = generated;
    const auto suffix = mixed.find("DerivedTailHex = \"");
    require(suffix != mixed.npos, "missing derived suffix");
    mixed.replace(mixed.find('"', suffix) + 1, 8, "00000000");
    auto invalid = text::parse_text(mixed);
    require(!invalid.diags.has_errors() && !registry.rewrite_tail(target, f.bytes, invalid.model, ctx, generated, err) &&
            saved == generated, "derived bytes changed alongside a valid default");
    require(decode_graph_pins(f.pkg, f.bytes, pins, consumed, err), err);
    require(consumed == size && pins.size() == 2 && pins.front().is_null, "pin boundary");
    const auto& p = pins.back();
    require(p.owner == 1 && p.pin_id == "0000002A000000000000000000000000" && p.header.pin_id == p.pin_id &&
            p.name == "Value_1" && p.direction == 1 && p.source_index == (modern ? 3 : -1), "pin identity");
    require(p.type.container == (modern ? 3 : 1) && p.type.category == "int" && p.type.is_reference &&
            p.type.is_const && p.type.member_name == "OnChanged" && p.type.single_precision == modern, "pin type");
    require(!modern || (p.type.value_type.is_uobject_wrapper && p.type.value_type.subcategory_object == -1 &&
            p.friendly_name == "Get Value" && p.default_info.dev_notes == "Editor"), "modern fields");
    require(p.default_value == "42" && p.autogenerated_default == "0" && p.default_object == -1 &&
            p.default_text == "\u4E2D😀" && p.default_info.key == "Id" && p.flags == 0x21, "defaults");
    require(p.linked_to.size() == 1 && p.linked_to[0].owner == 2 && p.sub_pins.size() == 1 &&
            p.parent_pin.owner == 1 && !p.reference_pass_through.owner, "pin links");
    f.pkg.names.push_back("Value_1");
    test_independent_model(f.pkg, std::span(f.bytes).first(size));
    require(encode_graph_pins(f.pkg, pins, generated, err) && std::ranges::equal(generated, std::span(f.bytes).first(size)),
            "independent pin encoding " + err);
    auto modified = pins;
    modified.back().tooltip = "new tooltip";
    modified.back().default_info.key = "NewId";
    modified.back().linked_to.clear();
    modified.back().reference_pass_through = p.header;
    modified.back().flags ^= 1;
    modified.erase(modified.begin());
    require(encode_graph_pins(f.pkg, modified, generated, err), err);
    std::vector<GraphPin> verified;
    require(decode_graph_pins(f.pkg, generated, verified, consumed, err) && consumed == generated.size() && verified.size() == 1 &&
            verified.front().tooltip == "new tooltip" && verified.front().default_info.key == "NewId" &&
            verified.front().linked_to.empty() && verified.front().reference_pass_through == p.header &&
            verified.front().flags == 0x20, "independent graph pin edits");
    saved = generated;
    modified.front().direction = 2;
    require(!encode_graph_pins(f.pkg, modified, generated, err) && saved == generated, "invalid graph direction published");
    modified.front().direction = 1;
    if (modern) modified.front().friendly_info.format_payload.push_back(0);
    else modified.front().type.single_precision = true;
    require(!encode_graph_pins(f.pkg, modified, generated, err) && saved == generated, "lossy pin published");
    for (size_t i = 0; i < size; ++i) {
        require(!decode_graph_pins(f.pkg, std::span(f.bytes).first(i), pins, consumed, err) && !err.empty() &&
                !consumed && pins.size() == 2, "truncation changed output");
    }
    f.pkg.summary.custom_versions[0].version = 3;
    require(!decode_graph_pins(f.pkg, f.bytes, pins, consumed, err), "old blueprint layout accepted");
    f.pkg.summary.custom_versions[0].version = 4;
    f.bytes[0] = 255;
    require(!decode_graph_pins(f.pkg, f.bytes, pins, consumed, err), "invalid count accepted");
    f.bytes[0] = 2;
    f.bytes[4] = 2;
    require(!decode_graph_pins(f.pkg, f.bytes, pins, consumed, err), "invalid null flag accepted");
    f.bytes[4] = 1;
    f.bytes[12] = 3;
    require(!decode_graph_pins(f.pkg, f.bytes, pins, consumed, err), "missing export accepted");
    f.bytes[0] = 0;
    require(decode_graph_pins(f.pkg, f.bytes, pins, consumed, err) && consumed == 4 && pins.empty() && err.empty(),
            "empty array retained stale pins");
}

void test_new_pin() {
    Fixture f(true);
    f.pkg.summary.package_flags |= 0x80000000u;
    GraphPin p;
    p.owner = 1;
    p.pin_id = "12345678000000000000000000000000";
    p.header = {p.owner, p.pin_id};
    p.name = "Value_2";
    p.type.category = "int";
    p.type.subcategory = p.type.member_name = "None";
    p.type.member_guid.assign(32, '0');
    p.default_info.history = 11;
    p.default_info.table = "OnChanged";
    p.default_info.key = "Title";
    p.tooltip = "A";
    p.wire.noncanonical_strings.push_back({0, {254, 255, 255, 255, 'A', 0, 0, 0}});
    std::vector<u8> bytes;
    std::string error;
    require(encode_graph_pins(f.pkg, {&p, 1}, bytes, error), error);
    test_independent_model(f.pkg, bytes);
    auto original = bytes;
    p.flags = 1;
    require(!encode_graph_pins(f.pkg, {&p, 1}, bytes, error) && bytes == original, "filtered editor flag silently lost");
    p.flags = 0;
    p.name = "Missing";
    require(!encode_graph_pins(f.pkg, {&p, 1}, bytes, error) && bytes == original, "unknown name published");
}

void test_user_pins(bool modern) {
    Fixture f(modern);
    f.pkg.summary.ue4_version = modern ? 522 : 455;
    f.bytes.clear();
    f.word(1);
    if (modern) {
        f.name(1); f.name(2); f.name(0); f.word(0); f.bytes.push_back(0);
        f.word(1); f.word(0); f.word(0); f.name(0); f.guid(0); f.word(0); f.word(0); f.word(1);
        f.bytes.push_back(1);
    } else {
        f.str("Value"); f.word(1); f.word(1); f.str("int"); f.str("None"); f.word(0);
    }
    f.str("42");
    std::vector<UserPinInfo> pins;
    std::string err;
    size_t used;
    require(decode_user_pins(f.pkg, f.bytes, pins, used, err), err);
    test_independent_model(f.pkg, f.bytes, true);
    require(used == f.bytes.size() && pins.size() == 1 && pins[0].name == "Value" && pins[0].type.is_reference &&
            pins[0].type.category == "int" && pins[0].has_direction == modern && pins[0].direction == modern &&
            pins[0].default_value == "42", "user pin layout");
    std::vector<u8> encoded;
    require(encode_user_pins(f.pkg, pins, encoded, err) && encoded == f.bytes, "independent user pins " + err);
    auto added = pins;
    added.emplace_back(pins[0]).default_value = "123";
    require(encode_user_pins(f.pkg, added, encoded, err) && decode_user_pins(f.pkg, encoded, added, used, err) &&
            added.size() == 2 && added.back().default_value == "123", "add user pin");
    for (size_t i = 0; i < f.bytes.size(); ++i)
        require(!decode_user_pins(f.pkg, std::span(f.bytes).first(i), pins, used, err) && !used && pins.size() == 1,
                "truncated user pins");
    if (modern) {
        f.bytes[f.bytes.size() - 8] = 2;
        require(decode_user_pins(f.pkg, f.bytes, pins, used, err) && pins[0].direction == 2, "unspecified direction");
        f.bytes[f.bytes.size() - 8] = 3;
        require(!decode_user_pins(f.pkg, f.bytes, pins, used, err), "invalid direction");
        f.bytes[f.bytes.size() - 8] = 1;
    }
    f.bytes[3] = 127;
    require(!decode_user_pins(f.pkg, f.bytes, pins, used, err), "oversized pin count");
}

void test_links(std::span<const u8> original, const PackageData& pkg) {
    std::vector<std::string> errors;
    auto graphs = extract_blueprint_graphs(pkg, errors, true);
    if (!errors.empty()) throw std::runtime_error(errors.front());
    for (const auto& graph : graphs) for (const auto& link : graph.links) {
        const auto& a = graph.nodes[link.from_node].pins[link.from_pin];
        const auto& b = graph.nodes[link.to_node].pins[link.to_pin];
        if (link.from_node == link.to_node || a.type != b.type || a.linked_to.size() != 1 || b.linked_to.size() != 1 ||
            ((a.flags | b.flags) & 0x22u) || a.type.category == "wildcard") continue;
        std::vector<u8> removed, restored{42};
        std::string err;
        require(!rewrite_graph_link(original, b.header, a.header, false, restored, err) && restored == std::vector<u8>{42},
                "reversed link published");
        require(!rewrite_graph_link(original, a.header, b.header, true, restored, err), "duplicate link published");
        require(rewrite_graph_link(original, a.header, b.header, false, removed, err), err);
        require(original.size() == removed.size() + 48, "expected two serialized references removed");
        require(!rewrite_graph_link(removed, a.header, b.header, false, restored, err), "absent link removed");
        require(rewrite_graph_link(removed, a.header, b.header, true, restored, err), err);
        PackageData checked;
        require(read_ue_uasset(restored, checked, err) && checked.exports.size() == pkg.exports.size(), err);
        for (size_t i = 0; i < pkg.exports.size(); ++i)
            require(pkg.exports[i].raw_tail == checked.exports[i].raw_tail, "restored export differs");
        std::cout << "link restored; all " << checked.exports.size() << " exports matched\n";
        return;
    }
    throw std::runtime_error("no eligible link");
}

void test_asset(const char* path, const UeAssetExtension* extension = nullptr, bool links_test = false) {
    std::ifstream input(path, std::ios::binary);
    std::vector<u8> bytes{std::istreambuf_iterator<char>(input), {}};
    PackageData pkg;
    std::string err;
    require(read_package(bytes, pkg, err), err);
    if (links_test) test_links(bytes, pkg);
    CodecRegistry verbatim;
    if (extension) {
        verbatim = extension->codecs();
        register_graph_pin_codec(verbatim, {}, PinDefaults::Verbatim);
    }
    size_t nodes = 0, total = 0, links = 0, editable = 0, casts = 0, edits = 0, expanded = 0, nested_edits = 0;
    size_t literal_edits = 0, raw_groups = 0;
    for (const auto& exp : pkg.exports) {
        const auto cls = asset_object_path(pkg, exp.class_index);
        const auto name = cls.substr(cls.rfind('.') + 1);
        if (!name.starts_with("K2Node_") && !name.starts_with("EdGraphNode_") &&
            !(extension && extension->reflection().is_a(cls, "/Script/BlueprintGraph.K2Node"))) continue;
        TaggedPropertyBlock block;
        require(decode_tagged_properties(pkg, exp.raw_tail, block, err), err);
        std::span<const u8> tail = block.remaining_tail;
        require(tail.size() >= 4 && tail[0] <= 1 && (!tail[0] || tail.size() >= 20), "invalid UObject GUID");
        std::vector<GraphPin> pins;
        size_t consumed;
        if (!decode_graph_pins(pkg, tail.subspan(tail[0] ? 20 : 4), pins, consumed, err))
            throw std::runtime_error(exp.object_name + " " + err);
        std::vector<u8> encoded;
        if (!encode_graph_pins(pkg, pins, encoded, err) || !std::ranges::equal(encoded, tail.subspan(tail[0] ? 20 : 4, consumed)))
            throw std::runtime_error(exp.object_name + " independent pin encode " + err);
        ++nodes;
        if (extension) {
            const auto result = extension->codecs().read_export_tail(pkg, exp, tail);
            const auto& s = pkg.summary;
            CodecVersionContext ctx{s.ue4_version, s.ue5_version, s.package_flags, s.legacy_file_version, &s.custom_versions, &pkg};
            Model standalone;
            const auto payload = tail.subspan(tail[0] ? 20 : 4);
            require(verbatim.decode_tail(result.target, payload, ctx, standalone, err), err);
            auto parsed = text::parse_text(text::print_model(standalone));
            require(!parsed.diags.has_errors() && verbatim.encode_tail(result.target, parsed.model, ctx, encoded, err), err);
            require(std::ranges::equal(payload, encoded), cls + " detached native tail differs");
            auto data = json::Value::object({{"Digest", json::Value::string("")}});
            Model native;
            std::vector<u8> restored;
            require(write_data_block(data, exp.raw_tail, err) && decode_export_data(extension->codecs(), pkg, exp, data, native, err) &&
                    rewrite_export_data(extension->codecs(), pkg, exp, data, native, err) && read_data_block(data, restored, err) &&
                    restored == exp.raw_tail, cls + " Base64 export round trip " + err);
            bool changed = false;
            for (const auto& entry : native.entries) {
                if (!entry.head) continue;
                auto key = native.format_ref(entry.head);
                if (key != "Default" && key != "PureState") continue;
                auto& value = native.values[native.value_of_entry(entry)];
                if (key == "Default" && value.kind == ValueKind::Container) {
                    ++expanded;
                    const auto items = native.container_entries(static_cast<u32>(value.payload));
                    const bool literal = !items.empty() && native.entries[items.front()].head &&
                                         native.format_ref(native.entries[items.front()].head) == "Kind";
                    for (auto item : items) {
                        const auto& field = native.entries[item];
                        auto& leaf = native.values[native.value_of_entry(item)];
                        if (literal && field.head && leaf.kind == ValueKind::String) {
                            const auto name = native.format_ref(field.head);
                            if (name != "Source" && name != "Path") continue;
                            auto text = std::string(native.str(static_cast<u32>(leaf.payload))) + "_Audit";
                            leaf.payload = native.intern_string(text);
                            ++literal_edits;
                            changed = true;
                            break;
                        } else if (leaf.kind == ValueKind::Float) leaf.payload = std::bit_cast<u64>(std::bit_cast<double>(leaf.payload) == 2.5 ? 1.5 : 2.5);
                        else if (leaf.kind == ValueKind::Int) leaf.payload = leaf.payload == 1 ? 2 : 1;
                        else continue;
                        ++nested_edits;
                        changed = true;
                        break;
                    }
                    continue;
                }
                if (key == "Default") value.payload = native.intern_string("\u6D4B\u8BD5😀");
                else value.payload = (value.payload + 1) % 3;
                changed = true;
            }
            if (changed) {
                Model verified;
                if (!rewrite_export_data(extension->codecs(), pkg, exp, data, native, err) ||
                    !read_data_block(data, restored, err) || restored == exp.raw_tail ||
                    !decode_export_data(extension->codecs(), pkg, exp, data, verified, err) || !native.structural_equals(verified))
                    throw std::runtime_error(cls + " edited data block " + err);
                ++edits;
            }
            const auto& fields = result.asset_fields_vsl;
            require(extension->graph_rules().find(cls), "missing class rule " + cls);
            require(result.status == TailReadResult::Status::Decoded && fields.find("Pins = ") != fields.npos &&
                    result.fields_vsl.find("DerivedTailHex = \"\"") != fields.npos, cls + " incomplete tail " + result.error);
            editable += fields.find("UserDefinedPins") != fields.npos;
            casts += fields.find("PureState") != fields.npos;
        }
        total += pins.size();
        for (const auto& pin : pins) {
            links += pin.linked_to.size();
            auto raw = std::string_view(pin.default_value);
            const auto start = raw.find_first_not_of(" \t\r\n");
            if (start == raw.npos || raw[start] != '(') continue;
            const auto& t = pin.type;
            if (!t.container && t.category != "struct" && t.category != "Struct") continue;
            auto shape = t.container == 3 ? ExportTextShape::Map : t.container == 2 ? ExportTextShape::Set :
                         t.container ? ExportTextShape::Collection : ExportTextShape::Struct;
            std::string decoded;
            if (!decode_export_text(raw, shape, decoded)) ++raw_groups;
        }
    }
    require(total > 0, "no pins found");
    std::cout << path << " nodes=" << nodes << " pins=" << total << " link references=" << links
              << " editable=" << editable << " casts=" << casts << " edits=" << edits
              << " expanded=" << expanded << " nested_edits=" << nested_edits
              << " literal_edits=" << literal_edits << " raw_groups=" << raw_groups << '\n';
}

}  // namespace

int main(int argc, char** argv) try {
    std::string value;
    auto rewrite = [&](std::string_view input, ExportTextShape shape, std::string_view edited, std::string_view expected,
                       const ExportTextType* schema = nullptr) {
        auto parsed = text::parse_text("package /test\nEntry { Root = " + std::string(edited) + " }\n");
        require(!parsed.diags.has_errors(), "bad test edit syntax");
        for (const auto& e : parsed.model.entries) {
            if (!e.head || parsed.model.format_ref(e.head) != "Root") continue;
            std::string output = "unchanged";
            const bool ok = rewrite_export_text(input, shape, parsed.model, parsed.model.value_of_entry(e), output, schema);
            if (expected.empty()) require(!ok && output == "unchanged", "invalid edit was published");
            else {
                require(ok && output == expected, "unexpected rewrite: " + output);
                std::string roundtrip;
                require(decode_export_text(output, shape, roundtrip, schema), "rewritten text cannot decode");
                auto verified = text::parse_text("package /test\nEntry { Root = " + roundtrip + " }\n");
                require(!verified.diags.has_errors() && verified.model.structural_equals(parsed.model), "rewritten value differs from edit");
            }
            return;
        }
        require(false, "missing test edit");
    };
    const auto text_shape = ExportTextShape::Text;
    const auto nested_text = R"ue(LOCGEN_FORMAT_NAMED(INVTEXT("{N} {G}"), "N", LOCGEN_NUMBER_GROUPED(01u, "en"), "G", ETextGender::Neuter))ue";
    require(decode_export_text(nested_text, text_shape, value) &&
            value == R"ue({Kind = .LOCGEN_FORMAT_NAMED, Pattern = {Kind = .INVTEXT, Source = "{N} {G}"}, Arguments = [{Name = "N", Value = {Kind = .LOCGEN_NUMBER_GROUPED, Number = 1, Culture = "en"}}, {Name = "G", Value = .Neuter}]})ue", "typed named format");
    rewrite(nested_text, text_shape, value, nested_text);
    rewrite("LOCGEN_PERCENT_CUSTOM(0.5f, SetAlwaysSign(false).SetRoundingMode(ERoundingMode::HalfToEven).SetMaximumFractionalDigits(03), \"\")", text_shape,
            R"({Kind = .LOCGEN_PERCENT_CUSTOM, Number = 0.25, Options = {AlwaysSign = true, RoundingMode = .HalfFromZero, MaximumFractionalDigits = 3}, Culture = ""})",
            "LOCGEN_PERCENT_CUSTOM(0.25f, SetAlwaysSign(true).SetRoundingMode(ERoundingMode::HalfFromZero).SetMaximumFractionalDigits(03), \"\")");
    rewrite("LOCGEN_DATETIME_UTC(123, EDateTimeStyle::Short, EDateTimeStyle::Long, \"UTC\", \"en\")", text_shape,
            R"({Kind = .LOCGEN_DATETIME_UTC, Timestamp = 124, DateStyle = .Full, TimeStyle = .Long, TimeZone = "UTC", Culture = "en"})",
            "LOCGEN_DATETIME_UTC(124, EDateTimeStyle::Full, EDateTimeStyle::Long, \"UTC\", \"en\")");
    rewrite(R"ue(LOCGEN_TOUPPER(LOCGEN_FORMAT_ORDERED("{0}", "abc")))ue", text_shape,
            "{Kind = .LOCGEN_TOUPPER, Source = {Kind = .LOCGEN_FORMAT_ORDERED, Pattern = \"{0}\", Arguments = [\"\u4E2D\u6587\"]}}",
            "LOCGEN_TOUPPER(LOCGEN_FORMAT_ORDERED(\"{0}\", \"\u4E2D\u6587\"))");
    rewrite("(Slot[2]<Replace>=01,Items<Modified>=())", ExportTextShape::Struct,
            "{`Slot[2]` = {Override = .Replace, Value = 2}, Items = {Override = .Modified, Value = []}}",
            "(Slot[2]<Replace>=2,Items<Modified>=())");
    rewrite("(Slot<Replace>=1)", ExportTextShape::Struct, "{Slot = {Override = .Add, Value = 1}}", {});
    rewrite("(01, 2, 3)", ExportTextShape::Collection, "[1, 2]", "(01, 2)");
    rewrite("(01, 2)", ExportTextShape::Collection, "[]", "()");
    rewrite("(01, 2)", ExportTextShape::Set, "[1, 2, 3]", {});
    rewrite("(01, 2)", ExportTextShape::Collection, "[1, 2, \"bad\"]", {});
    rewrite("()", ExportTextShape::Collection, "[1]", {});
    using K = ExportTextKind;
    const ExportTextType integer{K::Int32, {}, {}}, str{K::String, {}, {}}, byte{K::Byte, {}, {}};
    const ExportTextType array{K::Array, {integer}, {}}, set{K::Set, {str}, {}}, map{K::Map, {integer, array}, {}};
    const ExportTextType bytes{K::Array, {byte}, {}};
    const ExportTextType record{K::Struct, {{K::Array, {integer}, "Items"}, {K::Map, {integer, array}, "Groups"}}, {}};
    rewrite("()", ExportTextShape::Collection, "[1]", "(1)", &array);
    rewrite("", ExportTextShape::Collection, "[1, 2]", "(1,2)", &array);
    rewrite("()", ExportTextShape::Collection, "[256]", {}, &bytes);
    rewrite("(255)", ExportTextShape::Collection, "[256]", {}, &bytes);
    rewrite(R"(("A","B"))", ExportTextShape::Set, R"(["A","B","C"])", R"(("A","B","C"))", &set);
    rewrite(R"(("A","B"))", ExportTextShape::Set, R"(["B"])", R"(("B"))", &set);
    rewrite(R"(("A"))", ExportTextShape::Set, R"(["A","a"])", {}, &set);
    rewrite("((01,(2)))", ExportTextShape::Map, "[{key=1,val=[2,3]}, {key=4,val=[5]}]", "((01,(2,3)),(4,(5)))", &map);
    rewrite("((1,(2,3)),(4,(5)))", ExportTextShape::Map, "[{key=1,val=[2]}]", "((1,(2)))", &map);
    rewrite("((1,(2)))", ExportTextShape::Map, "[{key=1,val=[2]}, {key=1,val=[3]}]", {}, &map);
    rewrite("(Items=,Groups=())", ExportTextShape::Struct, "{Items=[3],Groups=[{key=1,val=[4]}]}",
            "(Items=(3),Groups=((1,(4))))", &record);
    rewrite("(Items=(3),Groups=((1,(4))))", ExportTextShape::Struct, "{Items=[],Groups=[]}", "(Items=(),Groups=())", &record);
    rewrite("(Value=NewText([1,(2)],{\"x)\"}),Count=01)", ExportTextShape::Struct,
            R"ue({Value={Kind=.OpaqueCall,Raw="NewText([1,(2)],{\"x)\"})"},Count=2})ue",
            "(Value=NewText([1,(2)],{\"x)\"}),Count=2)");
    rewrite("NewText(1)", text_shape, R"ue({Kind=.OpaqueCall,Raw="NewText(2)"})ue", {});
    require(decode_export_text("LOCGEN_UNSUPPORTED(123)", text_shape, value) &&
            value == R"ue({Kind = .OpaqueCall, Raw = "LOCGEN_UNSUPPORTED(123)"})ue", "unrecognized call stays opaque");
    require(!decode_export_text("LOCGEN_NUMBER_CUSTOM(2, SetUnknown(1), \"en\")", text_shape, value) &&
            !decode_export_text("LOCGEN_FORMAT_NAMED(\"{N}\", \"N\")", text_shape, value) &&
            !decode_export_text("(Slot<Unknown>=1)", ExportTextShape::Struct, value), "reject unknown or incomplete forms");
    require(decode_export_text(R"ue( NSNOTELOCTEXT("UI", "Confirm", "OK (yes)", "Note") )ue", ExportTextShape::Text, value) &&
            value == R"ue({Kind = .NSNOTELOCTEXT, Namespace = "UI", Key = "Confirm", Source = "OK (yes)", DevNote = "Note"})ue", "localized text");
    require(decode_export_text(R"(LOCTABLE("/Game/Strings.Strings", "Title"))", ExportTextShape::Text, value) &&
            value == R"({Kind = .LOCTABLE, Table = "/Game/Strings.Strings", Key = "Title"})", "string table");
    require(decode_export_text(R"ue(INVTEXT(TEXT("It\'s \u4e2d\U0001f600\101\x42.")))ue", ExportTextShape::Text, value) &&
            value == "{Kind = .INVTEXT, Source = \"It's \u4E2D😀AB.\"}", "UE string escapes and wrapper");
    require(decode_export_text("/Game/Test.Asset:Component", ExportTextShape::Object, value) &&
            value == R"({Kind = .ObjectRef, Path = "/Game/Test.Asset:Component"})", "bare object path");
    require(!decode_export_text("Texture2D'/Game/Art/T.T", ExportTextShape::Object, value) &&
            !decode_export_text("NSLOCTEXT(\"UI\",\"Key\")", ExportTextShape::Text, value) &&
            !decode_export_text("LOCGEN_UNSUPPORTED([123)", ExportTextShape::Text, value), "malformed literals");
    require(decode_export_text("((1,2),(3,4))", ExportTextShape::Map, value) &&
            value == "[{key = 1, val = 2}, {key = 3, val = 4}]", "map pairs");
    require(decode_export_text("(Slot[2]=True,Slot[5]=False)", ExportTextShape::Struct, value) &&
            value == "{`Slot[2]` = true, `Slot[5]` = false}", "sparse static array indices");
    require(!decode_export_text("(Slot[2]=True,Slot[2]=False)", ExportTextShape::Struct, value),
            "duplicate static fields must stay opaque");
    require(decode_export_text("(Items=,Next=(Array=))", ExportTextShape::Struct, value) &&
            value == "{Items = .EmptyExport, Next = {Array = .EmptyExport}}", "empty UE field export");
    require(!decode_export_text("((1,2,3))", ExportTextShape::Map, value), "invalid map pair");
    require(decode_export_text("(A=(X=-2,Y=True),Items=((1,2),(3,4)))", ExportTextShape::Struct, value) &&
            value == "{A = {X = -2, Y = true}, Items = [[1, 2], [3, 4]]}", "nested export text");
    for (auto bad : {"(X=1", "(X=1)tail", "(A=1,B)", "(X=\"oops)", "(X=1,)"})
        require(!decode_export_text(bad, ExportTextShape::Struct, value), "malformed export text");
    test_fixture(true);
    test_fixture(false);
    test_new_pin();
    test_user_pins(true);
    test_user_pins(false);
    if (argc > 4 && std::string_view(argv[1]) == "--audit") {
        UeAssetExtension extension(argv[2]);
        vsl::host::ExtensionHost host;
        std::string err;
        require(extension.register_into(host, err) && extension.load_files({{argv[3]}, {}, {}}, err), err);
        for (int i = 4; i < argc; ++i) test_asset(argv[i], &extension);
    } else if (argc > 2 && std::string_view(argv[1]) == "--links") {
        for (int i = 2; i < argc; ++i) test_asset(argv[i], nullptr, true);
    } else for (int i = 1; i < argc; ++i) test_asset(argv[i]);
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
