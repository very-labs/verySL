#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include "vsl/ext/ue_asset/export_text.hpp"
#include "vsl/ext/ue_asset/asset_index.hpp"
#include <exception>
#include <vector>
#include "vsl/ext/ue_asset/event_graph.hpp"
#include "vsl/ext/ue_asset/graph_node_registry.hpp"
#include "vsl/text/parser.hpp"

#include <charconv>
#include <cstddef>
#include <optional>
#include <algorithm>
#include <string>
#include <string_view>
#include <tuple>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <system_error>
#include <unordered_map>

namespace {
using namespace vsl::ext::ue_asset;
namespace fs = std::filesystem;

int fail(std::string_view error) {
    std::cerr << "error: " << error << '\n';
    return 1;
}

std::string escaped(std::string_view value) {
    std::string out;
    for (char c : value) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '\t': out += "\\t"; break;
            case '\r': out += "\\r"; break;
            case '\n': out += "\\n"; break;
            default: out += c;
        }
    }
    return out;
}

int report_templates(const BootstrapRegistry& index, std::string_view module) {
    auto actions = index.k2_actions();
    std::sort(actions.begin(), actions.end(), [](const auto* a, const auto* b) {
        return std::tie(a->class_path, a->graph, a->action) < std::tie(b->class_path, b->graph, b->action);
    });
    size_t fixed = 0, initial = 0, pins = 0;
    std::cout << "Class\tGraph\tAction\tShape\tIndex\tName\tDirection\tCategory\tSubcategory\tTypeObject\tContainer\tDefault\tHidden\tReference\tConst\n";
    for (const auto* a : actions) {
        const auto* node = index.k2_node(a->class_path);
        if (!module.empty() && module != (a->module.empty() && node ? node->module : a->module)) continue;
        if (a->is_static) ++fixed;
        else ++initial;
        size_t i = 0;
        for (const auto& p : a->pins) {
            std::cout << escaped(a->class_path) << '\t' << escaped(a->graph) << '\t' << escaped(a->action)
                      << '\t' << (a->is_static ? "Fixed" : "Initial") << '\t' << i++ << '\t' << escaped(p.name)
                      << '\t' << escaped(p.direction) << '\t' << escaped(p.category) << '\t' << escaped(p.subcategory)
                      << '\t' << escaped(p.type_object) << '\t' << unsigned(p.container) << '\t' << escaped(p.default_value)
                      << '\t' << p.hidden << '\t' << p.is_reference << '\t' << p.is_const << '\n';
        }
        pins += i;
    }
    std::cerr << "fixed=" << fixed << " initial=" << initial << " pins=" << pins << '\n';
    return 0;
}

int report_nodes(const BootstrapRegistry& index, const GraphNodeRegistry& rules, std::string_view module) {
    size_t exact = 0, inherited = 0, missing = 0, abstract = 0;
    std::unordered_map<std::string, size_t> actions;
    for (auto* a : index.k2_actions()) ++actions[a->class_path];
    std::cout << "Class\tRule\tProbe\tActions\tReason\n";
    for (auto* n : index.k2_nodes()) {
        if (!module.empty() && module != n->module) continue;
        if (n->is_abstract) { ++abstract; continue; }
        auto rule = rules.find(n->class_path);
        if (rule) ++exact;
        else {
            for (auto parent = n->super; !parent.empty(); parent = index.super_of(parent)) {
                rule = rules.find(parent);
                if (rule) break;
            }
            if (rule) ++inherited;
            else ++missing;
        }
        std::cout << n->class_path << '\t' << (rule ? rule->class_path : "-") << '\t' << n->status
                  << '\t' << actions[n->class_path] << '\t' << n->reason << '\n';
    }
    std::cerr << "modules=" << index.build_modules().size() << " types=" << index.type_count() << " exact=" << exact << " inherited=" << inherited
              << " missing=" << missing << " abstract=" << abstract << '\n';
    return 0;
}

int preview_pins(const BootstrapRegistry& index, const GraphNodeRegistry& rules,
                 const BlueprintNode& node, const GraphNodeContext& context) {
    const auto result = rules.resolve(node, &index, context);
    if (!result.diagnostic.empty()) return fail(result.diagnostic);
    if (result.pins.empty()) return fail("no pin preview for " + node.class_path);
    std::cerr << "class=" << node.class_path << " rule=" << result.rule_source;
    if (!result.expansion_source.empty())
        std::cerr << " expand=" << result.expansion_source << " source=" << result.data_source;
    if (!result.handler.empty()) std::cerr << " handler=" << result.handler;
    std::cerr << " pins=" << result.pins.size() << '\n';
    std::cout << "Index\tName\tDirection\tCategory\tDefault\n";
    std::size_t i = 0;
    for (const auto& p : result.pins)
        std::cout << i++ << '\t' << escaped(p.name) << '\t' << (p.direction ? "Out" : "In") << '\t'
                  << escaped(p.type.category) << '\t' << escaped(p.default_value) << '\n';
    return 0;
}

int print_default(const BootstrapRegistry& index, std::string_view path, std::string_view field,
                  vsl::u32 element, const std::string& subobject) {
    const auto* type = index.find_type(path);
    if (!type) return fail("unknown reflected type");
    if (type->kind == "Struct" && !subobject.empty()) return fail("struct has no default subobjects");
    const auto* value = type->kind == "Struct" ? index.struct_default(path, field, element)
                                                : index.cdo_default(path, field, element, subobject);
    if (!value) return fail("no recorded default");
    if (value->unstable) return fail("unstable default");
    if (value->config) std::cerr << "warning: configuration-dependent default\n";
    std::string decoded;
    const auto* prop = subobject.empty() ? index.find_property(path, field) : nullptr;
    std::optional<ExportTextShape> shape;
    if (prop) {
        if (prop->key) shape = ExportTextShape::Map;
        else if (prop->kind == "SetProperty") shape = ExportTextShape::Set;
        else if (prop->element) shape = ExportTextShape::Collection;
        else if (prop->kind == "StructProperty") shape = ExportTextShape::Struct;
        else if (prop->kind == "TextProperty") shape = ExportTextShape::Text;
        else if (prop->kind == "ObjectProperty" || prop->kind == "ClassProperty" ||
                 prop->kind == "SoftObjectProperty" || prop->kind == "SoftClassProperty") shape = ExportTextShape::Object;
    }
    if (shape && prop && [&] {
        const auto schema = export_text_property_type(*prop, index);
        return decode_export_text(value->value, *shape, decoded, &schema);
    }())
        std::cout << decoded << '\n';
    else std::cout << value->value << '\n';
    return 0;
}
}

int run_graph_cli(int argc, char** argv) {
    const bool query = std::string_view(argv[1]) == "defaults";
    const bool report = std::string_view(argv[1]) == "bootstrap";
    if (argc < (query ? 5 : 3)) return fail("expected defaults <snapshot> <type-path> <field>");
    BootstrapLayers layers;
    if (query || report) layers.engine.emplace_back(argv[2]);
    std::string subobject, output, error, module;
    fs::path nodes = fs::path(VSL_UE_PROFILES) / "built-in/nodes/blueprint";
    vsl::u32 element = 0;
    std::vector<AssetMount> mounts;
    bool functions = false, templates = false;
    BlueprintNode preview{};
    GraphNodeContext context;
    for (int i = query ? 5 : 3; i < argc;) {
        const std::string_view key = argv[i++];
        if (report && key == "--templates") { templates = true; continue; }
        if (!query && !report && key == "--functions") { functions = true; continue; }
        if (i == argc) return fail("missing option value");
        const std::string value = argv[i++];
        if (!query && !report && key == "--mount") {
            auto split = value.find('=');
            if (split == value.npos || !split || split+1 == value.size()) return fail("expected /Root=Content");
            mounts.push_back({value.substr(0, split), value.substr(split+1)});
        } else if (!query && key == "--bootstrap") layers.engine.push_back(value);
        else if (key == "--fork-bootstrap") layers.fork_overrides.push_back(value);
        else if (key == "--override-bootstrap") layers.project_overrides.push_back(value);
        else if (!query && key == "--nodes") nodes = value;
        else if (report && key == "--module") module = value;
        else if (report && key == "--pins") {
            if (value.empty() || !preview.class_path.empty()) return fail("expected one node class");
            preview.class_path = value;
        } else if (report && key == "--arg") {
            if (value.empty()) return fail("empty argument name");
            if (!context.arguments) context.arguments.emplace();
            context.arguments->push_back(value);
        } else if (report && key == "--macro") {
            const auto split = value.rfind(':');
            if (split == value.npos || !split || split + 1 == value.size() || !preview.macro_graph.empty())
                return fail("expected one blueprint:graph");
            preview.macro_blueprint = value.substr(0, split);
            preview.macro_graph = value.substr(split + 1);
        } else if (report && (key == "--function" || key == "--variable")) {
            const auto split = value.rfind(':');
            if (split == value.npos || !split || split + 1 == value.size() ||
                !preview.function_name.empty() || !preview.variable_name.empty()) return fail("expected one owner:member");
            auto& owner = key == "--function" ? preview.function_owner : preview.variable_owner;
            auto& name = key == "--function" ? preview.function_name : preview.variable_name;
            owner = value.substr(0, split);
            name = value.substr(split + 1);
        } else if (report && (key == "--outputs" || key == "--inputs")) {
            auto& count = key == "--outputs" ? context.output_count : context.input_count;
            std::size_t number = 0;
            const auto end = value.data() + value.size();
            auto [pos, ec] = std::from_chars(value.data(), end, number);
            if (count || ec != std::errc{} || pos != end) return fail("invalid or duplicate pin count");
            count = number;
        } else if (!query && !report && key == "--out") output = value;
        else if (query && key == "--subobject") subobject = value;
        else if (query && key == "--index") {
            const auto end = value.data() + value.size();
            auto [pos, ec] = std::from_chars(value.data(), end, element);
            if (ec != std::errc{} || pos != end) return fail("invalid index");
        } else return fail("unexpected option " + std::string(key));
    }
    const int selectors = context.input_count.has_value() + context.output_count.has_value() +
                          context.arguments.has_value() + !preview.function_name.empty() + !preview.variable_name.empty() +
                          !preview.macro_graph.empty();
    if (preview.class_path.empty() && selectors) return fail("preview context requires --pins");
    if (selectors > 1) return fail("choose one preview context");
    if (!preview.class_path.empty() && (templates || !module.empty())) return fail("--pins requires a separate query");
    BootstrapRegistry index;
    if (layers.engine.empty() && (!layers.fork_overrides.empty() || !layers.project_overrides.empty()))
        return fail("bootstrap overrides require --bootstrap");
    if (!layers.engine.empty() && !index.load_files(layers, error)) return fail(error);
    if (query) return print_default(index, argv[3], argv[4], element, subobject);
    if (templates) return report_templates(index, module);

    GraphNodeRegistry rules;
    if (!rules.load_directory(nodes, error)) return fail(error);
    if (!preview.class_path.empty()) return preview_pins(index, rules, preview, context);
    if (report) return report_nodes(index, rules, module);
    PackageData pkg;
    AssetIndex assets;
    std::string package;
    if (mounts.empty()) {
        std::ifstream file(argv[2], std::ios::binary);
        if (!file) return fail("cannot open asset");
        std::vector<vsl::u8> bytes(std::istreambuf_iterator<char>(file), {});
        if (!read_package(bytes, pkg, error)) return fail(error);
    } else {
        try {
            package = assets.refresh_for_graph(mounts, argv[2], pkg);
        } catch (const std::exception& e) { return fail(e.what()); }
    }
    std::vector<std::string> errors;
    auto graphs = extract_blueprint_graphs(pkg, errors, functions);
    if (!errors.empty()) {
        for (const auto& e : errors) std::cerr << "error: " << e << '\n';
        return 1;
    }
    if (graphs.empty()) return fail("no selected Blueprint graphs in package");
    if (!mounts.empty()) bind_blueprint_members(graphs, assets, package, layers.engine.empty() ? nullptr : &index);
    std::string text;
    if (!project_event_graphs(graphs, rules, layers.engine.empty() ? nullptr : &index, text, error, &pkg)) return fail(error);
    auto parsed = vsl::text::parse_text(text);
    if (parsed.diags.has_errors()) return fail(parsed.diags.items.front().message);
    if (output.empty()) std::cout << text;
    else {
        std::error_code ec;
        if (fs::path(output).extension() != ".vsl" || fs::equivalent(output, argv[2], ec)) return fail("expected separate .vsl output");
        std::ofstream out(output, std::ios::binary);
        if (!(out << text).flush()) return fail("cannot write " + output);
    }
    return 0;
}
