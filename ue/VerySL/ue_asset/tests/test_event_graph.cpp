#include "vsl/ext/ue_asset/event_graph.hpp"
#include "vsl/ext/ue_asset/custom_versions.hpp"
#include "vsl/ext/ue_asset/ue_extension.hpp"
#include "vsl/text/parser.hpp"
#include <filesystem>
#include <iostream>
#include <span>
#include <string>

using namespace vsl::ext::ue_asset;

int main(int argc, char** argv) {
    std::string error, text;
    if (argc != 2) return 1;
    UeAssetExtension extension(std::filesystem::path(argv[1]).parent_path().parent_path().parent_path().string());
    vsl::host::ExtensionHost host;
    if (!extension.register_into(host, error)) { std::cerr << error; return 1; }
    const auto& rules = extension.graph_rules();
    auto snapshot = vsl::text::parse_text(R"(
        Snapshot : UEReflection {
            Version = 4
            Types = [
                { Kind = "Class", Path = "/Script/Test.Node", Super = "/Script/Engine.EdGraphNode" }
            ]
            NativeLayouts = []
        }
    )");
    if (!extension.load_snapshot(snapshot.model, error)) { std::cerr << error; return 1; }
    PackageData pkg;
    pkg.summary.ue4_version = 522;
    pkg.summary.ue5_version = 1018;
    pkg.summary.custom_versions.push_back({resolve_custom_version_key("BlueprintsObject"), 10, {}});
    pkg.summary.custom_versions.push_back({resolve_custom_version_key("FrameworkObject"), 31, {}});
    pkg.imports.resize(2);
    pkg.imports[0].object_name = "Node";
    pkg.imports[0].outer_index = -2;
    pkg.imports[1].object_name = "/Script/Test";
    ExportEntry object;
    object.class_index = -1;
    const vsl::u8 tail[] = {0,0,0,0, 0,0,0,0, 0x12,0x34};
    auto decoded = extension.codecs().read_export_tail(pkg, object, tail);
    if (decoded.status != TailReadResult::Status::Decoded || decoded.fields_vsl.find("1234") == text.npos ||
        decoded.asset_fields_vsl.find("Pins") == text.npos || decoded.asset_fields_vsl.find("DerivedTailHex") != text.npos) {
        std::cerr << decoded.error << decoded.fields_vsl; return 1;
    }
    pkg.imports[0].object_name = "K2Node_DynamicCast";
    pkg.imports[1].object_name = "/Script/BlueprintGraph";
    const vsl::u8 cast[] = {0,0,0,0, 0,0,0,0, 2};
    for (int version : {-1, 84, 85}) {
        if (version == 84) pkg.summary.custom_versions.push_back({resolve_custom_version_key("FortniteMainBranch"), 84, {}});
        if (version == 85) pkg.summary.custom_versions.back() = {resolve_custom_version_key("FortniteMainBranch"), 85, {}};
        auto result = extension.codecs().read_export_tail(pkg, object, cast);
        if (result.status != TailReadResult::Status::Decoded ||
            (result.asset_fields_vsl.find("PureState = 2") != text.npos) != (version >= 85)) return 1;
    }
    if (extension.codecs().read_export_tail(pkg, object, std::span(cast).first(8)).status != TailReadResult::Status::Rejected) return 1;
    BlueprintGraph graph;
    graph.name = "Events\n\"Main\"";
    for (const auto* name : {"K2Node_Event", "K2Node_IfThenElse", "K2Node_VariableGet", "K2Node_Example"}) {
        auto& n = graph.nodes.emplace_back();
        n.class_name = n.name = name;
        n.class_path = "/Script/BlueprintGraph." + n.name;
        n.pins.resize(2);
        n.pins[1].direction = 1;
    }
    graph.nodes[1].pins.emplace_back();
    graph.nodes[0].pins[1].type.category = "exec";
    graph.nodes[1].pins[0].type.category = "Exec";
    graph.nodes[1].pins[1].type.category = "exec";
    graph.nodes[2].pins[1].default_value = "a\tb\nc\\d";
    graph.links = {{0,1,1,0,true}, {1,1,1,0,true}, {2,1,1,2,false}};
    auto project = [&] { return project_event_graphs({&graph,1}, rules, nullptr, text, error); };
    if (!project() || vsl::text::parse_text(text).diags.has_errors() ||
        text.find("Flow = .Dependency") == text.npos || text.find("Flow = .Unreached") == text.npos ||
        text.find("Known = false") == text.npos || text.find("Kind = .Data") == text.npos ||
        text.find("Kind = .Exec") == text.npos) { std::cerr << error << text; return 1; }
    auto good = text;
    graph.links.back().is_exec = true;
    if (project() || text != good) return 1;
    graph.links.back().is_exec = false;
    graph.nodes[2].pins[1].is_null = true;
    if (project() || text != good) return 1;
    graph.nodes[2].pins[1].is_null = false;
    graph.nodes[2].pins[1].direction = 0;
    if (project() || text != good) return 1;
    graph.links.back().from_node = 99;
    if (project() || text != good || error.empty()) return 1;
    graph = {};
    if (!project() || vsl::text::parse_text(text).diags.has_errors()) return 1;
    return 0;
}
