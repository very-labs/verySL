#include "vsl/ext/ue_asset/graph_node_registry.hpp"
#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include "vsl/profile/profile.hpp"
#include "vsl/rules/pipeline.hpp"
#include "vsl/rules/expand_arena.hpp"
#include "vsl/sema/sema.hpp"
#include "vsl/text/parser.hpp"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <fstream>
#include <initializer_list>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset {
namespace {

struct Fields {
    const Model& m;
    std::unordered_map<std::string, u32> entries;

    explicit Fields(const Model& model) : m(model) {}
    bool read(u32 body, std::initializer_list<std::string_view> keys) {
        if (!body || m.containers[body].kind != ContainerKind::Brace) return false;
        for (auto id : m.container_entries(body)) {
            const auto& e = m.entries[id];
            if (!e.head || !e.tail || m.tails[e.tail].kind != TailKind::Bind) return false;
            const auto key = m.format_ref(e.head);
            if (std::find(keys.begin(), keys.end(), key) == keys.end() || !entries.emplace(key, id).second) return false;
        }
        return true;
    }
    u32 id(const char* key) const {
        auto it = entries.find(key);
        return it == entries.end() ? 0 : it->second;
    }
    u32 body(const char* key) const { return id(key) ? m.body_container_of(id(key)) : 0; }
    const ValueRec& value(const char* key) const { return m.values[id(key) ? m.value_of_entry(id(key)) : 0]; }
    bool text(const char* key, std::string& result) const {
        const auto& v = value(key);
        if (v.kind != ValueKind::String) return false;
        result = m.str(static_cast<u32>(v.payload));
        return true;
    }
    bool ref(const char* key, std::string& result, RefScope scope = RefScope::None) const {
        const auto& v = value(key);
        if (v.kind != ValueKind::Ref) return false;
        const auto rid = static_cast<u32>(v.payload);
        const auto& r = m.refs[rid];
        if (r.scope != scope || !r.parts_cnt) return false;
        if (scope == RefScope::Abs) {
            result = m.format_ref(rid);
            return true;
        }
        const auto& part = m.parts[m.chld[r.parts_off]];
        if (r.parts_cnt != 1 || part.quoted || part.ordinal != kNoOrdinal) return false;
        result = m.str(part.name);
        return !result.empty();
    }
    bool row(const char* key, const char* member = nullptr) const {
        const auto& v = value(key);
        if (v.kind != ValueKind::Ref) return false;
        const auto& r = m.refs[static_cast<u32>(v.payload)];
        if (r.scope != RefScope::None || r.parts_cnt != 2) return false;
        const auto& a = m.parts[m.chld[r.parts_off]];
        const auto& b = m.parts[m.chld[r.parts_off + 1]];
        return !a.quoted && !b.quoted && a.ordinal == kNoOrdinal && b.ordinal == kNoOrdinal &&
               b.sep == PartSep::Dot && m.str(a.name) == "Row" && m.str(b.name) == (member ? member : key);
    }
    bool number(const char* key, std::size_t& result) const {
        const auto& v = value(key);
        if (v.kind != ValueKind::Int || v.payload > 4096) return false;
        result = static_cast<std::size_t>(v.payload);
        return true;
    }
    bool default_value(std::string_view type, std::string& result) const {
        if (!id("Default")) return true;
        const auto& v = value("Default");
        if (type == "bool") return ref("Default", result) && (result == "true" || result == "false");
        if (type == "int" && v.kind != ValueKind::Int) return false;
        if (text("Default", result)) return true;
        if (v.kind == ValueKind::Int) {
            result = std::to_string(static_cast<i64>(v.payload));
            return true;
        }
        return ref("Default", result) && (result == "true" || result == "false");
    }
};

bool read_name(const Fields& f, Fields& name, std::string& prefix, std::string& suffix) {
    return name.read(f.body("Name"), {"Value", "Prefix", "Suffix"}) &&
           (!name.id("Prefix") || name.text("Prefix", prefix)) && (!name.id("Suffix") || name.text("Suffix", suffix));
}

bool read_pin(const Fields& f, GraphPin& pin) {
    std::string direction;
    if (!f.ref("Direction", direction, RefScope::Self) || (direction != "In" && direction != "Out") ||
        !f.ref("Type", pin.type.category) || !f.default_value(pin.type.category, pin.default_value)) return false;
    pin.direction = direction == "Out";
    std::string container, passing;
    if (f.id("Container")) {
        if (!f.ref("Container", container, RefScope::Self)) return false;
        if (container == "Array") pin.type.container = 1;
        else if (container == "Set") pin.type.container = 2;
        else if (container == "Map") pin.type.container = 3;
        else return false;
    }
    if (pin.type.container == 3) {
        if (!f.ref("ValueType", pin.type.value_type.category)) return false;
    } else if (f.id("ValueType")) return false;
    if (f.id("Passing")) {
        if (!f.ref("Passing", passing, RefScope::Self) || (passing != "Ref" && passing != "ConstRef")) return false;
        pin.type.is_reference = true;
        pin.type.is_const = passing == "ConstRef";
    }
    pin.autogenerated_default = pin.default_value;
    return true;
}

std::string pin_name(const GraphPinRepeat::Item& item, std::size_t index) {
    return item.prefix + (item.letter ? std::string(1, static_cast<char>('A' + index)) : std::to_string(index)) + item.suffix;
}

bool read_repeat(const Model& m, u32 body, GraphPinRepeat& repeat) {
    Fields f(m);
    std::string count;
    if (!f.read(body, {"Repeat", "First", "Min", "Max", "Pins"}) || !f.ref("Repeat", count, RefScope::Self) ||
        !f.number("Min", repeat.minimum) || !f.number("Max", repeat.maximum) ||
        (f.id("First") && !f.number("First", repeat.first)) || repeat.first > repeat.minimum ||
        repeat.minimum > repeat.maximum || repeat.first == repeat.maximum) return false;
    if (count == "InputCount") repeat.count = GraphPinRepeat::Count::Inputs;
    else if (count == "OutputCount") repeat.count = GraphPinRepeat::Count::Outputs;
    else return false;
    auto list = f.body("Pins");
    if (!list || m.containers[list].kind != ContainerKind::Bracket) return false;
    for (auto id : m.container_entries(list)) {
        auto& item = repeat.group.emplace_back();
        Fields p(m), name(m);
        std::string value;
        if (m.entries[id].head || !p.read(m.body_container_of(id), {"Name", "Direction", "Type", "Default", "Container", "ValueType", "Passing"}) ||
            !read_pin(p, item.pin) || !read_name(p, name, item.prefix, item.suffix) || !name.ref("Value", value)) return false;
        item.letter = value == "Letter";
        if (item.letter ? repeat.maximum > 26 : value != "Index") return false;
    }
    return !repeat.group.empty() && repeat.group.size() <= 8192 / (repeat.maximum - repeat.first);
}

bool read_pins(const Model& m, u32 list, GraphNodeRule& rule) {
    if (m.containers[list].kind != ContainerKind::Bracket) return false;
    std::set<std::pair<std::string, u8>> seen;
    for (auto id : m.container_entries(list)) {
        if (m.entries[id].head) return false;
        auto body = m.body_container_of(id);
        GraphPin pin;
        Fields f(m);
        if (f.read(body, {"Name", "Direction", "Type", "Default", "Container", "ValueType", "Passing"}) && read_pin(f, pin) &&
            f.text("Name", pin.name) && !pin.name.empty()) {
            if (!seen.emplace(pin.name, pin.direction).second) return false;
            rule.pins.push_back(std::move(pin));
            continue;
        }
        if (rule.repeat || !rule.handler.empty()) return false;
        auto& repeat = rule.repeat.emplace();
        repeat.position = rule.pins.size();
        if (!read_repeat(m, body, repeat)) return false;
        for (auto i = repeat.first; i < repeat.maximum; ++i)
            for (const auto& item : repeat.group)
                if (!seen.emplace(pin_name(item, i), item.pin.direction).second) return false;
    }
    return true;
}

bool read_overrides(const Model& m, u32 list, GraphNodeRule& rule) {
    if (!list || m.containers[list].kind != ContainerKind::Bracket) return false;
    std::set<std::pair<std::string, bool>> seen;
    for (auto id : m.container_entries(list)) {
        Fields f(m);
        auto& patch = rule.overrides.emplace_back();
        std::string direction;
        if (m.entries[id].head || !f.read(m.body_container_of(id), {"Name", "Direction", "Type", "Default"}) ||
            !f.text("Name", patch.name) || patch.name.empty() || !f.ref("Direction", direction, RefScope::Self) ||
            (direction != "In" && direction != "Out") || (!f.id("Type") && !f.id("Default")) ||
            (f.id("Type") && !f.ref("Type", patch.type)) || !f.default_value(patch.type, patch.default_value)) return false;
        patch.output = direction == "Out";
        if (!seen.emplace(patch.name, patch.output).second) return false;
        if (f.id("Default")) {
            using Kind = GraphPinOverride::DefaultKind;
            const auto kind = f.value("Default").kind;
            patch.kind = kind == ValueKind::Int ? Kind::Integer : kind == ValueKind::Ref ? Kind::Boolean : Kind::Text;
        }
    }
    return !rule.overrides.empty();
}

bool apply_overrides(const GraphNodeRule& rule, std::vector<GraphPin>& pins, std::string& error) {
    using Kind = GraphPinOverride::DefaultKind;
    for (const auto& patch : rule.overrides) {
        auto pin = std::find_if(pins.begin(), pins.end(), [&](const GraphPin& p) {
            return p.name == patch.name && p.direction == patch.output;
        });
        if (pin == pins.end()) {
            error = rule.source + " missing override pin " + patch.name;
            return false;
        }
        if (!patch.type.empty() && patch.type != pin->type.category) {
            pin->type = {};
            pin->type.category = patch.type;
            pin->default_value.clear();
            pin->autogenerated_default.clear();
        }
        if (patch.kind == Kind::Keep) continue;
        if ((pin->type.category == "int" && patch.kind != Kind::Integer) ||
            (pin->type.category == "bool" && patch.kind != Kind::Boolean)) {
            error = rule.source + " invalid override default for " + patch.name;
            return false;
        }
        pin->default_value = pin->autogenerated_default = patch.default_value;
    }
    return true;
}

bool read_title(const Fields& f, GraphNodeRule& rule) {
    if (f.text("Title", rule.title)) return true;
    const auto list = f.body("Title");
    if (!list || f.m.containers[list].kind != ContainerKind::Bracket) return false;
    for (auto id : f.m.container_entries(list)) {
        Fields item(f.m);
        if (f.m.entries[id].head || !item.read(f.m.body_container_of(id),
            {"Member", "Field", "PinDefault", "When", "Then", "Prefix", "Suffix", "Fallback"})) return false;
        auto& part = rule.title_parts.emplace_back();
        if (!!item.id("Member") + !!item.id("PinDefault") + !!item.id("When") != 1 ||
            (item.id("Prefix") && !item.text("Prefix", part.prefix)) ||
            (item.id("Suffix") && !item.text("Suffix", part.suffix)) ||
            (item.id("Fallback") && !item.text("Fallback", part.fallback)) ||
            (item.id("Field") && (!item.id("Member") || !item.ref("Field", part.field))) ||
            (item.id("Then") && !item.id("When"))) return false;
        if (item.id("When")) {
            part.kind = GraphTitlePart::Kind::Condition;
            if (!item.ref("When", part.key) || !item.text("Then", part.then_text) || !item.id("Fallback")) return false;
        } else if (item.id("PinDefault")) {
            part.kind = GraphTitlePart::Kind::PinDefault;
            if (!item.ref("PinDefault", part.key)) return false;
        } else if (!item.ref("Member", part.key)) return false;
    }
    return !rule.title_parts.empty();
}

std::string title_value(const GraphTitlePart& part, const BlueprintNode& node) {
    if (part.kind == GraphTitlePart::Kind::PinDefault) {
        for (const auto& p : node.pins) if (!p.is_null && !p.direction && p.name == part.key) return p.default_value;
    } else if (part.kind == GraphTitlePart::Kind::Condition) {
        for (const auto& p : node.properties)
            if (p.name == part.key && !p.type_nodes.empty() && p.type_nodes.front().name == "BoolProperty" && p.bool_val)
                return part.then_text;
    } else if (part.field.empty()) {
        if (auto it = node.display_values.find(part.key); it != node.display_values.end()) return it->second;
    } else if (auto fields = node.display_fields.find(part.key); fields != node.display_fields.end()) {
        if (auto it = fields->second.find(part.field); it != fields->second.end()) return it->second;
    }
    return {};
}

bool read_rule(const Model& m, const EntryRec& e, GraphNodeRule& rule) {
    if (!e.tail || !e.head) return false;
    const auto& tail = m.tails[e.tail];
    if (tail.kind != TailKind::Typed || !tail.a || !tail.b) return false;
    const auto& type = m.types[tail.a];
    if (type.kind != TypeKind::Named || m.format_ref(type.a) != "UEGraphNodeSchema") return false;
    Fields f(m);
    if (!f.read(m.body_container_of(e), {"Class", "Base", "TailBase", "Title", "ExecPattern", "Handler", "Expand", "Pins", "OverridePins", "Macros"}) ||
        (f.id("TailBase") && !f.ref("TailBase", rule.tail_base, RefScope::Abs)) ||
        !f.ref("Class", rule.class_path, RefScope::Abs) || (f.id("Base") && !f.ref("Base", rule.base, RefScope::Abs)) ||
        ((rule.base.empty() || f.id("ExecPattern")) && !f.ref("ExecPattern", rule.pattern, RefScope::Self)) ||
        (f.id("Handler") && !f.ref("Handler", rule.handler)) || (f.id("Expand") && !f.ref("Expand", rule.expansion)) ||
        (f.id("Title") && !read_title(f, rule))) return false;
    if (rule.base.empty() && rule.title.empty()) rule.title = m.format_ref(e.head);
    if (f.id("Macros")) {
        const auto list = f.body("Macros");
        if (!list || m.containers[list].kind != ContainerKind::Bracket || !rule.base.empty() ||
            f.id("Pins") || f.id("Expand") || f.id("Handler")) return false;
        for (auto id : m.container_entries(list)) {
            Fields item(m);
            GraphNodeRule layout;
            GraphNodeRule::Macro macro;
            if (m.entries[id].head || !item.read(m.body_container_of(id), {"Blueprint", "Graph", "Title", "Pins"}) ||
                !item.ref("Blueprint", macro.blueprint, RefScope::Abs) || !item.ref("Graph", macro.graph) ||
                !item.text("Title", macro.title) || !item.body("Pins") || !read_pins(m, item.body("Pins"), layout) || layout.repeat) return false;
            for (const auto& other : rule.macros)
                if (macro.blueprint == other.blueprint && macro.graph == other.graph) return false;
            macro.pins = std::move(layout.pins);
            rule.macros.push_back(std::move(macro));
        }
        if (rule.macros.empty()) return false;
    }
    rule.override_title = !rule.base.empty() && f.id("Title");
    rule.override_pattern = !rule.base.empty() && f.id("ExecPattern");
    rule.replace_pins = f.id("Pins") || f.id("Expand") || f.id("Handler");
    if (f.id("OverridePins") && (rule.base.empty() || rule.replace_pins ||
        !read_overrides(m, f.body("OverridePins"), rule))) return false;
    auto pins = f.body("Pins");
    if (f.id("Pins") && !pins) return false;
    if (!rule.expansion.empty() && (pins || !rule.handler.empty())) return false;
    return !pins || read_pins(m, pins, rule);
}

u64 flags(std::string_view s) {
    if (s.starts_with("0x")) s.remove_prefix(2);
    u64 bits = 0;
    auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), bits, 16);
    return ec == std::errc{} && end == s.data() + s.size() ? bits : 0;
}

void terminal(const BootstrapProperty& p, GraphPinTerminal& t) {
    static const std::unordered_map<std::string_view, std::string_view> categories{
        {"Bool", "bool"}, {"Byte", "byte"}, {"Enum", "byte"}, {"Int", "int"}, {"Int64", "int64"},
        {"Str", "string"}, {"Text", "text"}, {"Name", "name"}, {"Class", "class"}, {"SoftClass", "softclass"},
        {"Object", "object"}, {"WeakObject", "object"}, {"SoftObject", "softobject"}, {"Interface", "interface"},
        {"Struct", "struct"}, {"Delegate", "delegate"}, {"MulticastDelegate", "mcdelegate"},
        {"Float", "real"}, {"Double", "real"}};
    std::string_view k = p.kind;
    if (k.ends_with("Property")) k.remove_suffix(8);
    const auto it = categories.find(k);
    t.category = it == categories.end() ? "wildcard" : it->second;
    if (k == "Float" || k == "Double") t.subcategory = k == "Float" ? "float" : "double";
    t.is_weak_pointer = k == "WeakObject";
    t.is_const = (flags(p.flags) & 0x2) != 0;
}

GraphSourceRow property_row(const BootstrapProperty& p) {
    GraphSourceRow row;
    row.name = p.name;
    row.output = p.direction == "Out" || p.direction == "Return";
    auto& type = row.type;
    type.category = "wildcard";
    if (p.element) {
        type.container = p.kind == "SetProperty" ? 2 : 1;
        terminal(*p.element, type);
    } else if (p.key && p.value) {
        type.container = 3;
        terminal(*p.key, type);
        terminal(*p.value, type.value_type);
    } else terminal(p, type);
    type.is_reference = p.direction == "Ref" || (flags(p.flags) & 0x08000000) != 0;
    type.is_const = (flags(p.flags) & 0x2) != 0;
    if (p.default_value) row.default_value = *p.default_value;
    return row;
}

GraphSourceData function_data(const BlueprintNode& node, const BootstrapRegistry* index, const GraphNodeContext&) {
    GraphSourceData data;
    data.label = node.function_name;
    const auto* fn = index ? index->find_function(node.function_owner, node.function_name) : nullptr;
    if (!fn) return data;
    if (fn->metadata.contains("DisplayName")) data.label = fn->metadata.at("DisplayName");
    data.flags.insert("Resolved");
    if (fn->metadata.contains("ExpandEnumAsExecs")) data.flags.insert("ExpandEnumAsExecs");
    if (flags(fn->flags) & 0x10000000) data.flags.insert("Pure");
    if (node.pins.empty()) for (const auto& p : fn->parameters) data.rows.push_back(property_row(p));
    return data;
}

using Each = GraphPinBinding::Each;
using Direction = GraphPinBinding::Direction;

bool read_binding(const Model& m, u32 body, GraphPinBinding& b) {
    Fields f(m);
    if (!f.read(body, {"ForEach", "When", "Name", "Direction", "Type", "Default"})) return false;
    std::string value;
    if (f.id("ForEach")) {
        if (!f.ref("ForEach", value, RefScope::Self)) return false;
        if (value == "Rows") b.each = Each::Rows;
        else if (value == "Inputs") b.each = Each::Inputs;
        else if (value == "Outputs") b.each = Each::Outputs;
        else return false;
    }
    if (f.id("When") && !f.ref("When", b.when)) {
        Fields condition(m);
        if (!condition.read(f.body("When"), {"Not"}) || !condition.ref("Not", b.when)) return false;
        b.negate = true;
    }
    if (f.body("Name")) {
        Fields name(m);
        if (!read_name(f, name, b.name, b.suffix) || !name.row("Value", "Name")) return false;
        b.row_name = true;
    } else {
        b.row_name = f.row("Name");
        if (!b.row_name && (!f.text("Name", b.name) || b.name.empty())) return false;
    }
    if (f.row("Direction")) b.direction = Direction::Row;
    else if (!f.ref("Direction", value, RefScope::Self)) return false;
    else if (value == "Out") b.direction = Direction::Out;
    else if (value != "In") return false;
    b.row_type = f.row("Type");
    b.row_default = f.row("Default");
    if ((!b.row_type && !f.ref("Type", b.type)) || (!b.row_default && !f.default_value(b.type, b.default_value))) return false;
    return b.each != Each::None || !(b.row_name || b.row_type || b.row_default || b.direction == Direction::Row);
}

bool read_expansion(const Model& m, const EntryRec& entry, GraphExpansion& plan) {
    Fields f(m);
    if (!entry.head || !f.read(m.body_container_of(entry), {"Source", "Title", "Require", "Reject", "PatternIf", "Pattern", "Pins"}) ||
        !f.ref("Source", plan.source) || (f.id("Require") && !f.ref("Require", plan.require)) ||
        (f.id("Reject") && !f.ref("Reject", plan.reject)) || (!plan.require.empty() && plan.require == plan.reject)) return false;
    if ((f.id("PatternIf") || f.id("Pattern")) &&
        (!f.ref("PatternIf", plan.pattern_if) || !f.ref("Pattern", plan.pattern, RefScope::Self))) return false;
    if (f.id("Title")) {
        std::string field;
        if (f.ref("Title", field)) plan.title = GraphExpansion::Title::Label;
        else {
            Fields title(m);
            if (!title.read(f.body("Title"), {"Append", "Separator"}) || !title.ref("Append", field) ||
                !title.text("Separator", plan.separator)) return false;
            plan.title = GraphExpansion::Title::Append;
        }
        if (field != "Label") return false;
    }
    if (!f.id("Pins")) return plan.title != GraphExpansion::Title::Keep || !plan.pattern.empty();
    auto pins = f.body("Pins");
    if (!pins || m.containers[pins].kind != ContainerKind::Bracket) return false;
    for (auto id : m.container_entries(pins)) {
        if (m.entries[id].head || !read_binding(m, m.body_container_of(id), plan.pins.emplace_back())) return false;
    }
    return !plan.pins.empty();
}

void evaluate(const GraphNodeRule& rule, const GraphExpansion& plan, const GraphSourceData& data,
              bool instance, ResolvedGraphNode& out) {
    if (!data.label.empty() && plan.title != GraphExpansion::Title::Keep) {
        if (plan.title == GraphExpansion::Title::Label) out.title = data.label;
        else out.title += plan.separator + data.label;
    }
    if (!plan.pattern_if.empty() && data.flags.contains(plan.pattern_if)) out.pattern = plan.pattern;
    if (instance || plan.pins.empty()) return;
    if (!plan.require.empty() && !data.flags.contains(plan.require)) {
        out.diagnostic = plan.origin + " requires " + plan.source + "." + plan.require;
        return;
    }
    if (!plan.reject.empty() && data.flags.contains(plan.reject)) {
        out.diagnostic = plan.origin + " does not support " + plan.source + "." + plan.reject;
        return;
    }
    profile::ProfileIndex profile_index;
    auto& type = profile_index.types[rule.class_path];
    type.name = type.qname = rule.class_path;
    type.kind = profile::TypeKind::Node;
    rules::CompiledRuleSet program;
    auto& compiled = program.r2.rules.emplace_back();
    std::unordered_map<std::string, const GraphSourceRow*> rows;
    for (const auto& row : data.rows) {
        if (row.name.empty() || !rows.emplace(row.name, &row).second || rows.size() > 8192) {
            out.diagnostic = plan.origin + " invalid, duplicate or excessive field " + row.name;
            return;
        }
        compiled.pin_rows.push_back({row.name, row.type.category,
                                     row.output ? profile::FieldDir::Out : profile::FieldDir::In});
    }
    auto& preview = profile_index.rules[plan.origin];
    preview.id = preview.name = preview.qname = plan.origin;
    preview.stage = profile::RuleStage::R2;
    preview.match = rule.class_path;
    compiled.def = &preview;
    std::vector<const GraphPinBinding*> bindings;
    std::size_t budget = 8192;
    for (const auto& b : plan.pins) {
        if (!b.when.empty() && data.flags.contains(b.when) == b.negate) continue;
        const auto count = b.each == Each::None ? std::size_t{1} : data.rows.size();
        if (count > budget) {
            out.diagnostic = plan.origin + " exceeds preview budget";
            return;
        }
        budget -= count;
        bindings.push_back(&b);
        auto& emit = compiled.ops.emplace_back();
        emit.kind = rules::ExpandOpKind::DerivePort;
        using Part = rules::TplPartKind;
        if (!b.name.empty()) emit.name.parts.push_back({Part::Literal, b.name});
        if (b.row_name) {
            emit.name.has_dynamic = true;
            emit.name.parts.push_back({Part::ItemName, {}});
            if (!b.suffix.empty()) emit.name.parts.push_back({Part::Literal, b.suffix});
        }
        emit.type.has_dynamic = b.row_type;
        emit.type.parts.push_back({b.row_type ? Part::ItemType : Part::Literal, b.type});
        emit.dir = b.direction == Direction::Out ? profile::FieldDir::Out : profile::FieldDir::In;
        switch (b.each) {
            case Each::None: break;
            case Each::Rows: emit.each = rules::ExpandEachKind::PinRows; break;
            case Each::Inputs: emit.each = rules::ExpandEachKind::InputRows; break;
            case Each::Outputs: emit.each = rules::ExpandEachKind::OutputRows; break;
        }
    }
    Model model;
    sema::SemaResult sema;
    auto& host = sema.graph.nodes.emplace_back();
    host.id = 1;
    host.canonical_path = host.type_name = rule.class_path;
    auto ctx = rules::RuleRegistry{}.run_with_compiled(model, profile_index, sema, program, rules::Stage::R2_Preview);
    std::set<std::pair<std::string, u8>> seen;
    for (const auto& port : ctx.preview_ports[host.id]) {
        const auto& b = *bindings.at(port.emit_index);
        const auto* row = b.each == Each::None ? nullptr : rows.at(port.source_item);
        auto& pin = out.pins.emplace_back();
        pin.name = port.name;
        pin.direction = b.direction == Direction::Row ? row->output : port.dir == profile::FieldDir::Out;
        if (b.row_type) pin.type = row->type;
        else pin.type.category = port.type;
        if (!b.row_default) pin.default_value = b.default_value;
        else if (!pin.direction) pin.default_value = row->default_value;
        pin.autogenerated_default = pin.default_value;
        if (pin.name.empty() || pin.type.category.empty() || !seen.emplace(pin.name, pin.direction).second) {
            out.diagnostic = plan.origin + " invalid or duplicate pin " + pin.name;
            return;
        }
    }
    out.pin_source = GraphPinSource::Profile;
}

void expand_profile(const GraphNodeRule& rule, const GraphNodeContext& context, ResolvedGraphNode& out) {
    const auto& repeat = *rule.repeat;
    const bool inputs = repeat.count == GraphPinRepeat::Count::Inputs;
    const auto count = inputs ? context.input_count : context.output_count;
    if (!count || *count < repeat.minimum || *count > repeat.maximum) {
        out.diagnostic = rule.source + " requires " + (inputs ? "input_count" : "output_count") +
                         " in [" + std::to_string(repeat.minimum) + ", " + std::to_string(repeat.maximum) + "]";
        return;
    }
    out.pins.reserve(rule.pins.size() + (*count - repeat.first) * repeat.group.size());
    const auto split = rule.pins.begin() + repeat.position;
    out.pins.insert(out.pins.end(), rule.pins.begin(), split);
    for (auto i = repeat.first; i < *count; ++i) {
        for (const auto& item : repeat.group) out.pins.emplace_back(item.pin).name = pin_name(item, i);
    }
    out.pins.insert(out.pins.end(), split, rule.pins.end());
    out.pin_source = GraphPinSource::Profile;
}

} // namespace

GraphNodeRegistry::GraphNodeRegistry() {
    sources_.emplace("Function", function_data);
    sources_.emplace("Variable", [](const BlueprintNode& node, const BootstrapRegistry* index, const GraphNodeContext&) {
        GraphSourceData data;
        data.label = node.variable_name;
        if (index && !node.variable_name.empty()) {
            if (auto* p = index->find_property(node.variable_owner, node.variable_name)) {
                data.flags.insert("Resolved");
                data.rows.push_back(property_row(*p));
            }
        }
        return data;
    });
    sources_.emplace("InputAction", [](const BlueprintNode& node, const BootstrapRegistry*, const GraphNodeContext&) {
        GraphSourceData data;
        const auto dot = node.input_action.rfind('.');
        data.label = dot == std::string::npos ? node.input_action : node.input_action.substr(dot + 1);
        return data;
    });
    sources_.emplace("Arguments", [](const BlueprintNode&, const BootstrapRegistry*, const GraphNodeContext& ctx) {
        GraphSourceData data;
        if (ctx.arguments && ctx.arguments->size() <= 8192) {
            data.flags.insert("Resolved");
            for (const auto& name : *ctx.arguments) data.rows.emplace_back().name = name;
        }
        return data;
    });
}

bool GraphNodeRegistry::register_source(std::string name, GraphNodeSource source, std::string& error) {
    error.clear();
    if (name.empty() || !source || !sources_.try_emplace(name, std::move(source)).second)
        error = "invalid or duplicate graph source " + name;
    return error.empty();
}

bool GraphNodeRegistry::register_handler(std::string name, GraphNodeHandler handler) {
    if (!handler) return false;
    std::string error;
    return register_expander(std::move(name), [fn = std::move(handler)](const BlueprintNode& node,
        const BootstrapRegistry* index, const GraphNodeContext&, ResolvedGraphNode& out) { fn(node, index, out); }, error);
}

bool GraphNodeRegistry::register_expander(std::string name, GraphNodeExpander handler, std::string& error) {
    error.clear();
    if (name.empty() || !handler) error = "invalid graph node handler " + name;
    else if (!handlers_.try_emplace(name, std::move(handler)).second) error = "duplicate graph node handler " + name;
    return error.empty();
}

bool GraphNodeRegistry::load_text(std::string_view source, std::string& error) {
    const GraphNodeProfile profile{"<memory>", source};
    return load_profiles(std::span{&profile, 1}, error);
}

bool GraphNodeRegistry::load_profiles(std::span<const GraphNodeProfile> profiles, std::string& error) {
    if (profiles.empty()) { error = "no graph node profiles"; return false; }
    auto staged = *this;
    for (const auto& profile : profiles) {
        if (!staged.append_profile(profile, error)) {
            error = std::string(profile.source) + ": " + error;
            return false;
        }
    }
    return commit_profiles(staged, error);
}

bool GraphNodeRegistry::commit_profiles(GraphNodeRegistry& staged, std::string& error) {
    std::unordered_set<std::string> resolved;
    for (auto& [path, rule] : staged.rules_) {
        if (rules_.contains(path) || resolved.contains(path)) continue;
        std::vector<GraphNodeRule*> chain;
        auto* current = &rule;
        while (!rules_.contains(current->class_path) && !resolved.contains(current->class_path)) {
            if (chain.size() >= staged.rules_.size()) {
                error = current->source + " cyclic graph node base " + current->class_path;
                return false;
            }
            chain.push_back(current);
            if (current->base.empty()) break;
            auto parent = staged.rules_.find(current->base);
            if (parent == staged.rules_.end()) {
                error = current->source + " unknown graph node base " + current->base;
                return false;
            }
            current = &parent->second;
        }
        while (!chain.empty()) {
            auto& child = *chain.back();
            chain.pop_back();
            if (!child.base.empty()) {
                const auto& parent = staged.rules_.at(child.base);
                if (!child.override_title) {
                    child.title = parent.title;
                    child.title_parts = parent.title_parts;
                    child.override_title = parent.override_title;
                }
                if (!child.override_pattern) {
                    child.pattern = parent.pattern;
                    child.override_pattern = parent.override_pattern;
                }
                if (!child.replace_pins) {
                    child.handler = parent.handler;
                    child.expansion = parent.expansion;
                    if (child.tail_base.empty()) child.tail_base = parent.tail_base;
                    child.pins = parent.pins;
                    child.repeat = parent.repeat;
                    child.macros = parent.macros;
                    child.overrides.insert(child.overrides.begin(), parent.overrides.begin(), parent.overrides.end());
                }
            }
            if (!child.expansion.empty() && !staged.expansions_.contains(child.expansion)) {
                error = child.source + " unknown expansion " + child.expansion;
                return false;
            }
            if (!child.macros.empty() && !child.overrides.empty()) {
                error = child.source + " cannot apply OverridePins across macro layouts";
                return false;
            }
            if (child.expansion.empty() && !child.repeat && child.handler.empty()) {
                if (!apply_overrides(child, child.pins, error)) return false;
                child.overrides.clear();
            }
            resolved.insert(child.class_path);
        }
    }
    rules_ = std::move(staged.rules_);
    expansions_ = std::move(staged.expansions_);
    return true;
}

bool GraphNodeRegistry::append_profile(const GraphNodeProfile& profile, std::string& error) {
    error.clear();
    auto parsed = text::parse_text(profile.text);
    if (parsed.diags.has_errors()) { error = parsed.diags.items.front().message; return false; }
    const auto& m = parsed.model;
    if (m.root_entries.empty()) { error = "no graph node rules"; return false; }
    for (auto id : m.root_entries) {
        const auto& entry = m.entries[id];
        const auto& tail = m.tails[entry.tail];
        if (entry.head && tail.kind == TailKind::Typed && tail.a && m.types[tail.a].kind == TypeKind::Named &&
            m.format_ref(m.types[tail.a].a) == "UEGraphExpansion") {
            const auto name = m.format_ref(entry.head);
            GraphExpansion plan;
            plan.origin = std::string(profile.source) + "#" + name;
            if (!read_expansion(m, entry, plan)) error = "invalid UEGraphExpansion " + name;
            else if (!sources_.contains(plan.source)) error = name + " unknown source " + plan.source;
            else if (auto it = expansions_.find(name); it != expansions_.end())
                error = "duplicate expansion " + plan.origin + " and " + it->second.origin;
            if (!error.empty()) return false;
            expansions_.emplace(name, std::move(plan));
            continue;
        }
        GraphNodeRule rule;
        if (!read_rule(m, m.entries[id], rule)) {
            error = "invalid UEGraphNodeSchema " + m.format_ref(m.entries[id].head);
            return false;
        }
        if (!rule.handler.empty() && !handlers_.contains(rule.handler)) {
            error = "unknown graph node handler " + rule.handler;
            return false;
        }
        rule.source = std::string(profile.source) + "#" + m.format_ref(m.entries[id].head);
        if (const auto* previous = find(rule.class_path)) {
            error = "duplicate graph node class " + rule.class_path + " in " + previous->source + " and " + rule.source;
            return false;
        }
        rules_.emplace(rule.class_path, std::move(rule));
    }
    return true;
}

bool GraphNodeRegistry::load_directory(const std::filesystem::path& directory, std::string& error) {
    namespace fs = std::filesystem;
    std::error_code ec;
    std::vector<fs::path> paths;
    for (fs::directory_iterator it(directory, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->is_regular_file(ec) && it->path().extension() == ".vsl") paths.push_back(it->path());
        if (ec) break;
    }
    if (ec || paths.empty()) {
        error = directory.string() + (ec ? ": " + ec.message() : ": no graph node profiles");
        return false;
    }
    std::sort(paths.begin(), paths.end());
    auto staged = *this;
    for (const auto& path : paths) {
        std::ifstream file(path, std::ios::binary);
        std::ostringstream text;
        text << file.rdbuf();
        if (!file || !text) { error = "cannot read " + path.string(); return false; }
        if (!staged.append_profile({path.filename().generic_string(), text.str()}, error)) {
            error = path.string() + ": " + error;
            return false;
        }
    }
    return commit_profiles(staged, error);
}

const GraphNodeRule* GraphNodeRegistry::find(std::string_view path) const {
    auto it = rules_.find(std::string(path));
    return it == rules_.end() ? nullptr : &it->second;
}

ResolvedGraphNode GraphNodeRegistry::resolve(const BlueprintNode& node, const BootstrapRegistry* index,
                                            const GraphNodeContext& context) const {
    ResolvedGraphNode out;
    const bool instance = node.pins_loaded || !node.pins.empty();
    const auto* rule = find(node.class_path.empty() ? node.class_name : node.class_path);
    if (rule) {
        out.known = true;
        out.title = rule->title;
        out.pattern = rule->pattern;
        out.rule_source = rule->source;
        out.handler = rule->handler;
        if (!rule->macros.empty()) {
            for (const auto& macro : rule->macros) {
                if (macro.blueprint != node.macro_blueprint || macro.graph != node.macro_graph) continue;
                out.title = macro.title;
                if (!instance) {
                    out.pins = macro.pins;
                    out.pin_source = GraphPinSource::Profile;
                }
                break;
            }
        } else if (!rule->expansion.empty()) {
            const auto& plan = expansions_.at(rule->expansion);
            out.expansion_source = plan.origin;
            out.data_source = plan.source;
            evaluate(*rule, plan, sources_.at(plan.source)(node, index, context), instance, out);
        } else if (!instance && rule->repeat) {
            expand_profile(*rule, context, out);
        } else if (!instance && !rule->pins.empty()) {
            out.pins = rule->pins;
            out.pin_source = GraphPinSource::Profile;
        }
        if (!rule->handler.empty()) {
            handlers_.at(rule->handler)(node, index, context, out);
            if (!out.pins.empty()) out.pin_source = GraphPinSource::Handler;
        }
        if (rule->override_title && rule->title_parts.empty()) out.title = rule->title;
        if (!rule->title_parts.empty()) {
            std::string title;
            for (const auto& part : rule->title_parts) {
                auto value = title_value(part, node);
                if (value.empty()) value = part.fallback;
                if (!value.empty()) title += part.prefix + value + part.suffix;
            }
            if (!title.empty()) out.title = std::move(title);
        }
        if (rule->override_pattern) out.pattern = rule->pattern;
        if (!instance && out.diagnostic.empty()) apply_overrides(*rule, out.pins, out.diagnostic);
    } else out.title = node.class_name.empty() ? node.class_path : node.class_name;
    if (instance) {
        out.pins = node.pins;
        out.pin_source = GraphPinSource::Instance;
        out.diagnostic.clear();
        return out;
    }
    if (!out.diagnostic.empty()) {
        out.pins.clear();
        out.pin_source = GraphPinSource::None;
        return out;
    }
    if (index && out.pin_source == GraphPinSource::None && out.pins.empty() && !node.class_path.empty()) {
        const auto* info = index->k2_node(node.class_path);
        const auto* action = index->k2_action(node.class_path);
        if (info && !info->is_abstract && info->status == "Probed" && action && action->is_static &&
            action->class_path == node.class_path && info->class_path == node.class_path) {
            for (const auto& spec : action->pins) {
                out.pin_source = GraphPinSource::Bootstrap;
                auto& pin = out.pins.emplace_back();
                pin.name = spec.name;
                pin.direction = spec.direction == "Out";
                pin.type.category = spec.category;
                pin.type.subcategory = spec.subcategory;
                pin.type.container = spec.container;
                pin.type.is_reference = spec.is_reference;
                pin.type.is_const = spec.is_const;
                pin.flags = spec.hidden ? 1u : 0u;
                pin.default_value = spec.default_value;
            }
        }
    }
    out.inferred = !out.pins.empty();
    for (auto& pin : out.pins) pin.owner = node.export_index;
    return out;
}

} // namespace vsl::ext::ue_asset
