#include "vsl/ext/ue_asset/event_graph.hpp"
#include "binary_string.hpp"
#include "vsl/ext/ue_asset/asset_index.hpp"
#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include "vsl/ext/ue_asset/codec_runtime.hpp"
#include "vsl/ext/ue_asset/data_block.hpp"
#include "vsl/ext/ue_asset/export_text.hpp"
#include "vsl_string.hpp"
#include "graph_pin_model.hpp"
#include <algorithm>
#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <ostream>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset {
namespace {
ExportTextType pin_terminal(const GraphPinTerminal& t, const PackageData* pkg, const BootstrapRegistry* index) {
    using K = ExportTextKind;
    ExportTextType result;
    if (t.category == "string") result.kind = K::String;
    else if (t.category == "bool") result.kind = K::Bool;
    else if (t.category == "byte" && !t.subcategory_object) result.kind = K::Byte;
    else if (t.category == "int") result.kind = K::Int32;
    else if (t.category == "int64") result.kind = K::Int64;
    else if (t.category == "float" || (t.category == "real" && t.subcategory == "float")) result.kind = K::Float32;
    else if (t.category == "double" || (t.category == "real" && t.subcategory == "double")) result.kind = K::Float64;
    else if ((t.category == "struct" || t.category == "Struct") && pkg && index && t.subcategory_object) {
        BootstrapProperty prop;
        prop.kind = "StructProperty";
        prop.target = asset_object_path(*pkg, t.subcategory_object);
        return export_text_property_type(prop, *index);
    }
    return result;
}

ExportTextType pin_schema(const GraphPinType& t, const PackageData* pkg, const BootstrapRegistry* index) {
    using K = ExportTextKind;
    auto terminal = pin_terminal(t, pkg, index);
    if (!t.container) return terminal;
    ExportTextType result;
    result.kind = t.container == 3 ? K::Map : t.container == 2 ? K::Set : K::Array;
    result.children.push_back(std::move(terminal));
    if (t.container == 3) result.children.push_back(pin_terminal(t.value_type, pkg, index));
    return result;
}

std::optional<ExportTextShape> shape(const GraphPinType& t) {
    if (t.container == 3) return ExportTextShape::Map;
    if (t.container == 2) return ExportTextShape::Set;
    if (t.container) return ExportTextShape::Collection;
    if (t.category == "struct" || t.category == "Struct") return ExportTextShape::Struct;
    if (t.category == "text") return ExportTextShape::Text;
    if (t.category == "object" || t.category == "class" || t.category == "softobject" ||
        t.category == "softclass" || t.category == "interface") return ExportTextShape::Object;
    return std::nullopt;
}

std::string pin_value(const GraphPinType& t, std::string_view raw, const ExportTextType& schema) {
    std::string result;
    const auto type = shape(t);
    if (type && decode_export_text(raw, *type, result, &schema)) return result;
    return escape_vsl_str(raw);
}

template<class Pin, auto decode>
bool rewrite_defaults(const Model& m, u32 id, const CodecVersionContext& ctx,
                      std::span<const u8> raw, std::vector<u8>& out, const BootstrapRegistry* index_types, PinDefaults defaults) {
    std::vector<Pin> pins;
    size_t used = 0, cursor = 0, index = 0;
    std::string err;
    if (!ctx.package || !decode(*ctx.package, raw, pins, used, err) || used != raw.size() ||
        id == kNullId || id >= m.values.size() || m.values[id].kind != ValueKind::Container) return false;
    const u32 cid = static_cast<u32>(m.values[id].payload);
    if (cid == kNullId || cid >= m.containers.size()) return false;
    const auto rows = m.container_entries(cid);
    if (rows.size() != pins.size()) return false;
    for (auto row : rows) {
        const auto& pin = pins[index++];
        const auto [begin, end] = pin.default_range;
        if (!end) continue;
        if (begin < cursor || begin > end || end > raw.size()) return false;
        const auto body = m.body_container_of(row);
        if (!body) return false;
        for (auto field : m.container_entries(body)) {
            const auto& entry = m.entries[field];
            if (!entry.head || m.format_ref(entry.head) != "Default") continue;
            if (!entry.tail || entry.tail >= m.tails.size() || m.tails[entry.tail].kind != TailKind::Bind) return false;
            const u32 vid = m.tails[entry.tail].a;
            if (vid == kNullId || vid >= m.values.size()) return false;
            const auto& value = m.values[vid];
            std::string text;
            const auto type = shape(pin.type);
            const auto schema = pin_schema(pin.type, ctx.package, index_types);
            if (value.kind == ValueKind::String) {
                text = m.str(static_cast<u32>(value.payload));
                std::string decoded;
                if (defaults == PinDefaults::Structured && text != pin.default_value && type &&
                    decode_export_text(pin.default_value, *type, decoded, &schema)) return false;
            } else {
                if (!type || !rewrite_export_text(pin.default_value, *type, m, vid, text, &schema)) return false;
            }
            if (text != pin.default_value) {
                out.insert(out.end(), raw.begin() + cursor, raw.begin() + begin);
                if (!append_binary_string(out, text)) return false;
                cursor = end;
            }
            break;
        }
    }
    out.insert(out.end(), raw.begin() + cursor, raw.end());
    return true;
}

void write_ref(std::ostream& out, const GraphPinRef& ref) {
    out << "{ Owner = " << ref.owner << ", Id = " << escape_vsl_str(ref.pin_id) << " }";
}

void write_pin(std::ostream& out, const GraphPin& pin, const PackageData* pkg = nullptr,
               const BootstrapRegistry* index = nullptr, bool links = false, PinDefaults defaults = PinDefaults::Structured) {
    if (pin.is_null) { out << "\n            { Null = true }"; return; }
    const auto& t = pin.type;
    const auto schema = pin_schema(t, pkg, index);
    out << "\n            { Name = " << escape_vsl_str(pin.name) << ", Id = " << escape_vsl_str(pin.pin_id)
        << ", Direction = " << (pin.direction ? ".Out" : ".In") << ", Category = " << escape_vsl_str(t.category)
        << ", Subcategory = " << escape_vsl_str(t.subcategory) << ", TypeObject = " << t.subcategory_object
        << ", Container = " << unsigned(t.container) << ", Reference = " << t.is_reference << ", Const = " << t.is_const
        << ", Default = " << (defaults == PinDefaults::Verbatim ? escape_vsl_str(pin.default_value) : pin_value(t, pin.default_value, schema))
        << ", Autogenerated = " << (defaults == PinDefaults::Verbatim ? escape_vsl_str(pin.autogenerated_default) : pin_value(t, pin.autogenerated_default, schema))
        << ", DefaultObject = " << pin.default_object << ", DefaultText = " << escape_vsl_str(pin.default_text)
        << ", PersistentGuid = " << escape_vsl_str(pin.persistent_guid) << ", Flags = " << pin.flags;
    if (!pin.friendly_name.empty()) out << ", Label = " << escape_vsl_str(pin.friendly_name);
    if (t.is_weak_pointer) out << ", Weak = true";
    if (t.is_uobject_wrapper) out << ", ObjectWrapper = true";
    if (!t.member_name.empty()) out << ", Member = " << escape_vsl_str(t.member_name) << ", MemberParent = " << t.member_parent;
    if (t.container == 3) {
        out << ", ValueType = { Category = " << escape_vsl_str(t.value_type.category)
            << ", Subcategory = " << escape_vsl_str(t.value_type.subcategory) << ", TypeObject = " << t.value_type.subcategory_object
            << ", Const = " << t.value_type.is_const << ", Weak = " << t.value_type.is_weak_pointer
            << ", ObjectWrapper = " << t.value_type.is_uobject_wrapper << " }";
    }
    if (links) {
        out << ", Owner = " << pin.owner << ", SourceIndex = " << pin.source_index << ", Tooltip = " << escape_vsl_str(pin.tooltip)
            << ", SinglePrecision = " << t.single_precision << ", MemberGuid = " << escape_vsl_str(t.member_guid);
        if (pin.header.owner != pin.owner || pin.header.pin_id != pin.pin_id) {
            out << ", Header = "; write_ref(out, pin.header);
        }
        pin_model::write_text(out, "LabelInfo", pin.friendly_info);
        pin_model::write_text(out, "DefaultTextInfo", pin.default_info);
        pin_model::write_hints(out, pin.wire, defaults);
    }
    if (links && !pin.linked_to.empty()) {
        out << ", LinkedTo = [";
        for (const auto& ref : pin.linked_to) { out << '\n'; write_ref(out, ref); }
        out << "\n            ]";
    }
    if (!pin.parent_pin.pin_id.empty()) { out << ", Parent = "; write_ref(out, pin.parent_pin); }
    if (!pin.reference_pass_through.pin_id.empty()) { out << ", PassThrough = "; write_ref(out, pin.reference_pass_through); }
    if (!pin.sub_pins.empty()) {
        out << ", Children = [";
        for (const auto& child : pin.sub_pins) { out << '\n'; write_ref(out, child); }
        out << "\n            ]";
    }
    out << " }";
}

void mark_reachable(const std::vector<std::vector<size_t>>& next, std::vector<size_t>& pending,
                    std::vector<bool>& marked) {
    for (size_t i = 0; i < pending.size(); ++i) {
        for (auto n : next[pending[i]]) {
            if (marked[n]) continue;
            marked[n] = true;
            pending.push_back(n);
        }
    }
}
}

void register_graph_pin_codec(CodecRegistry& codecs, std::shared_ptr<const BootstrapRegistry> reflection, PinDefaults defaults) {
    CodecCustomHook hook;
    hook.encode_value = pin_model::encode<GraphPin, encode_graph_pins>;
    hook.rewrite = [reflection, defaults](const Model& m, u32 id, const CodecVersionContext& ctx, std::span<const u8> raw, std::vector<u8>& out) {
        return rewrite_defaults<GraphPin, decode_graph_pins>(m, id, ctx, raw, out, reflection.get(), defaults);
    };
    hook.decode_vsl = [reflection, defaults](std::span<const u8> bytes, size_t& pos, const CodecVersionContext& ctx, std::string& value) {
        std::vector<GraphPin> pins;
        std::string error;
        size_t consumed = 0;
        if (!ctx.package || pos > bytes.size() || !decode_graph_pins(*ctx.package, bytes.subspan(pos), pins, consumed, error)) return false;
        std::ostringstream out;
        out << std::boolalpha << '[';
        for (const auto& pin : pins) write_pin(out, pin, ctx.package, reflection.get(), true, defaults);
        value = out.str() + "\n    ]";
        pos += consumed;
        return true;
    };
    codecs.register_custom_hook("ue.graph.pins", std::move(hook));
    CodecCustomHook user;
    user.encode_value = pin_model::encode<UserPinInfo, encode_user_pins>;
    user.rewrite = [reflection, defaults](const Model& m, u32 id, const CodecVersionContext& ctx, std::span<const u8> raw, std::vector<u8>& out) {
        return rewrite_defaults<UserPinInfo, decode_user_pins>(m, id, ctx, raw, out, reflection.get(), defaults);
    };
    user.decode_vsl = [reflection, defaults](std::span<const u8> bytes, size_t& pos, const CodecVersionContext& ctx, std::string& value) {
        std::vector<UserPinInfo> pins;
        std::string error;
        size_t consumed = 0;
        if (!ctx.package || pos > bytes.size() || !decode_user_pins(*ctx.package, bytes.subspan(pos), pins, consumed, error)) return false;
        std::ostringstream out;
        out << std::boolalpha << '[';
        for (const auto& pin : pins) {
            const auto& t = pin.type;
            const auto schema = pin_schema(t, ctx.package, reflection.get());
            out << "\n        { Name = " << escape_vsl_str(pin.name) << ", Default = "
                << (defaults == PinDefaults::Verbatim ? escape_vsl_str(pin.default_value) : pin_value(t, pin.default_value, schema));
            pin_model::write_hints(out, pin.wire, defaults);
            if (pin.has_direction) out << ", DesiredDirection = " << (pin.direction == 2 ? ".Unspecified" : pin.direction ? ".Out" : ".In");
            out << ", Category = " << escape_vsl_str(t.category) << ", Subcategory = " << escape_vsl_str(t.subcategory)
                << ", TypeObject = " << t.subcategory_object << ", Container = " << unsigned(t.container)
                << ", Reference = " << t.is_reference << ", Const = " << t.is_const << ", Weak = " << t.is_weak_pointer
                << ", ObjectWrapper = " << t.is_uobject_wrapper << ", SinglePrecision = " << t.single_precision
                << ", Member = " << escape_vsl_str(t.member_name) << ", MemberParent = " << t.member_parent
                << ", MemberGuid = " << escape_vsl_str(t.member_guid);
            if (t.container == 3) out << ", ValueType = { Category = " << escape_vsl_str(t.value_type.category)
                << ", Subcategory = " << escape_vsl_str(t.value_type.subcategory) << ", TypeObject = " << t.value_type.subcategory_object
                << ", Const = " << t.value_type.is_const << ", Weak = " << t.value_type.is_weak_pointer
                << ", ObjectWrapper = " << t.value_type.is_uobject_wrapper << " }";
            out << " }";
        }
        value = out.str() + "\n    ]";
        pos += consumed;
        return true;
    };
    codecs.register_custom_hook("ue.graph.userPins", std::move(user));
    CodecCustomHook suffix;
    suffix.encode = [](std::string_view hex, const CodecVersionContext&, std::vector<u8>& out) {
        std::vector<u8> bytes;
        if (!hex_to_bytes(hex, bytes)) return false;
        out.insert(out.end(), bytes.begin(), bytes.end());
        return true;
    };
    suffix.rewrite = [](const Model& m, u32 id, const CodecVersionContext&, std::span<const u8> original, std::vector<u8>& out) {
        const auto& value = m.values[id];
        if (value.kind != ValueKind::String || value.payload >= m.strings.size() ||
            m.str(static_cast<u32>(value.payload)) != bytes_to_hex(original)) return false;
        out.insert(out.end(), original.begin(), original.end());
        return true;
    };
    suffix.decode = [](std::span<const u8> bytes, size_t& pos, const CodecVersionContext&, std::string& value) {
        if (pos > bytes.size()) return false;
        value = bytes_to_hex(bytes.subspan(pos));
        pos = bytes.size();
        return true;
    };
    codecs.register_custom_hook("ue.graph.suffix", std::move(suffix));
}

bool rewrite_graph_link(std::span<const u8> original, const GraphPinRef& output, const GraphPinRef& input,
                        bool connect, std::vector<u8>& result, std::string& error) {
    error.clear();
    PackageData pkg;
    if (!read_ue_uasset(original, pkg, error)) return false;
    std::vector<std::string> errors;
    auto graphs = extract_blueprint_graphs(pkg, errors, true);
    if (!errors.empty()) { error = errors.front(); return false; }
    struct Endpoint { BlueprintGraph* graph; BlueprintNode* node; GraphPin* pin; };
    auto resolve = [&](const GraphPinRef& ref) -> Endpoint {
        for (auto& graph : graphs) for (auto& node : graph.nodes) {
            if (node.export_index != ref.owner) continue;
            for (auto& pin : node.pins) if (!pin.is_null && pin.header == ref) return {&graph, &node, &pin};
        }
        return {};
    };
    auto a = resolve(output), b = resolve(input);
    if (!a.pin || !b.pin || a.graph != b.graph || a.node == b.node || a.pin->direction != 1 || b.pin->direction != 0) {
        error = "expected output and input on distinct nodes of one graph"; return false;
    }
    const bool exec = a.pin->is_exec();
    if (connect && (a.pin->type != b.pin->type || a.pin->type.category.empty() || a.pin->type.category == "wildcard" ||
                    ((a.pin->flags | b.pin->flags) & 0x22u) || !(exec ? a.pin : b.pin)->linked_to.empty())) {
        error = "incompatible or occupied graph pin"; return false;
    }
    auto change = [connect](GraphPin& pin, const GraphPinRef& other) {
        auto it = std::find(pin.linked_to.begin(), pin.linked_to.end(), other);
        if ((it != pin.linked_to.end()) == connect) return false;
        if (connect) pin.linked_to.push_back(other);
        else pin.linked_to.erase(it);
        return true;
    };
    if (!change(*a.pin, input) || !change(*b.pin, output)) { error = "unexpected graph link state"; return false; }
    std::array<ExportRewrite, 2> edits{};
    auto encode = [&](const BlueprintNode& node, ExportRewrite& edit) {
        edit.export_index = size_t(node.export_index - 1);
        const auto& exp = pkg.exports[edit.export_index];
        TaggedPropertyBlock block;
        std::span<const u8> tail;
        if (!read_export_properties(pkg, exp, exp.raw_tail, block, tail, error) || !skip_object_guid(tail)) return false;
        std::vector<GraphPin> before;
        size_t used;
        std::vector<u8> data;
        if (!decode_graph_pins(pkg, tail, before, used, error) || !encode_graph_pins(pkg, before, data, error)) return false;
        if (!std::ranges::equal(data, tail.first(used))) { error = "lossy graph pin layout"; return false; }
        if (!encode_graph_pins(pkg, node.pins, data, error)) return false;
        edit.bytes.assign(exp.raw_tail.begin(), exp.raw_tail.end() - tail.size());
        edit.bytes.insert(edit.bytes.end(), data.begin(), data.end());
        edit.bytes.insert(edit.bytes.end(), tail.begin() + used, tail.end());
        return true;
    };
    std::vector<u8> candidate;
    PackageData check;
    if (!encode(*a.node, edits[0]) || !encode(*b.node, edits[1]) ||
        !rewrite_ue_uasset_exports(original, edits, candidate, error) || !read_ue_uasset(candidate, check, error)) return false;
    for (const auto& edit : edits) {
        if (edit.export_index >= check.exports.size() || check.exports[edit.export_index].raw_tail != edit.bytes) {
            error = "graph link export verification failed"; return false;
        }
    }
    graphs = extract_blueprint_graphs(check, errors, true);
    a = resolve(output); b = resolve(input);
    if (!errors.empty() || !a.pin || !b.pin || a.graph != b.graph ||
        std::count(a.pin->linked_to.begin(), a.pin->linked_to.end(), input) != int(connect) ||
        std::count(b.pin->linked_to.begin(), b.pin->linked_to.end(), output) != int(connect)) {
        error = "graph link verification failed"; return false;
    }
    result.swap(candidate);
    return true;
}

bool project_event_graphs(std::span<const BlueprintGraph> graphs, const GraphNodeRegistry& rules,
                          const BootstrapRegistry* bootstrap, std::string& text, std::string& error,
                          const PackageData* package) {
    std::ostringstream out;
    out << std::boolalpha << "package /ue/graphs\n";
    size_t ordinal = 0;
    for (const auto& graph : graphs) {
        const size_t count = graph.nodes.size();
        std::vector<std::vector<size_t>> exec(count), inputs(count);
        std::vector<ResolvedGraphNode> resolved;
        std::vector<bool> reachable(count);
        std::vector<size_t> queue;
        out << "\nGraph_" << ordinal++ << " : /ue/blueprint/EventGraph {\n    Name = " << escape_vsl_str(graph.name)
            << "\n    Export = " << graph.export_index << "\n    Blueprint = " << graph.blueprint_index;
        if (graph.is_function) out << "\n    GraphKind = .Function";
        if (!graph.generated_class.empty()) out << "\n    GeneratedClass = " << escape_vsl_str(graph.generated_class);
        out << "\n    Entries = [";
        for (size_t i = 0; i < count; ++i) {
            resolved.push_back(rules.resolve(graph.nodes[i], bootstrap));
            if (resolved.back().pattern == "Event" || resolved.back().pattern == "Entry" ||
                (graph.is_function && graph.nodes[i].class_path == "/Script/BlueprintGraph.K2Node_FunctionEntry")) {
                out << "\n        " << i;
                reachable[i] = true;
                queue.push_back(i);
            }
        }
        out << "\n    ]\n    Links = [";
        for (const auto& link : graph.links) {
            if (link.from_node >= count || link.to_node >= count ||
                link.from_pin >= graph.nodes[link.from_node].pins.size() || link.to_pin >= graph.nodes[link.to_node].pins.size()) {
                error = graph.name + ": invalid graph link endpoint";
                return false;
            }
            const auto& source = graph.nodes[link.from_node].pins[link.from_pin];
            const auto& target = graph.nodes[link.to_node].pins[link.to_pin];
            if (source.is_null || target.is_null || source.direction != 1 || target.direction != 0 ||
                source.is_exec() != link.is_exec || target.is_exec() != link.is_exec) {
                error = graph.name + ": inconsistent graph link direction or kind";
                return false;
            }
            if (link.is_exec) exec[link.from_node].push_back(link.to_node);
            else inputs[link.to_node].push_back(link.from_node);
            out << "\n        { Kind = " << (link.is_exec ? ".Exec" : ".Data") << ", FromNode = " << link.from_node
                << ", FromPin = " << link.from_pin << ", ToNode = " << link.to_node << ", ToPin = " << link.to_pin << " }";
        }
        mark_reachable(exec, queue, reachable);
        const auto executed = reachable;
        mark_reachable(inputs, queue, reachable);
        out << "\n    ]\n    Nodes = [";
        for (size_t i = 0; i < count; ++i) {
            const auto& n = graph.nodes[i];
            const auto& r = resolved[i];
            out << "\n        { Name = " << escape_vsl_str(n.name) << ", Class = " << escape_vsl_str(n.class_path.empty() ? n.class_name : n.class_path)
                << ", Export = " << n.export_index << ", Guid = " << escape_vsl_str(n.guid) << ", X = " << n.x << ", Y = " << n.y
                << ", Title = " << escape_vsl_str(r.title) << ", Pattern = " << escape_vsl_str(r.pattern)
                << ", Flow = " << (executed[i] ? ".Execution" : reachable[i] ? ".Dependency" : ".Unreached")
                << ", Known = " << r.known << ", Function = " << escape_vsl_str(n.function_name)
                << ", Owner = " << escape_vsl_str(n.function_owner) << ", Variable = " << escape_vsl_str(n.variable_name)
                << ", VariableOwner = " << escape_vsl_str(n.variable_owner);
            auto binding = [&](const char* field, const MemberBinding& b) {
                if (!b.status.empty()) out << ", " << field << " = { Status = " << escape_vsl_str(b.status)
                    << ", Owner = " << escape_vsl_str(b.owner) << ", Name = " << escape_vsl_str(b.name) << " }";
            };
            binding("FunctionBinding", n.function_binding);
            binding("VariableBinding", n.variable_binding);
            if (!n.input_action.empty()) out << ", InputAction = " << escape_vsl_str(n.input_action);
            out << ", Inferred = " << r.inferred << ", Pins = [";
            for (const auto& pin : r.pins) write_pin(out, pin, r.inferred ? nullptr : package, bootstrap);
            out << "\n        ] }";
        }
        out << "\n    ]\n}\n";
    }
    text = out.str();
    return true;
}
}
