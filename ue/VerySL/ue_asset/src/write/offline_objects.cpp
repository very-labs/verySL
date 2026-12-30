#include "offline_steps.hpp"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace vsl::ext::ue_asset::offline {
namespace {
using Block = TaggedPropertyBlock;
struct Invalid { std::string reason; };

void require(bool valid, std::string_view reason) {
    if (!valid) throw Invalid{std::string(reason)};
}

i32 integer(std::span<const u8> bytes, std::size_t offset = 0) {
    require(offset <= bytes.size() && bytes.size() - offset >= 4, "truncated object field");
    u32 bits = 0;
    for (unsigned i = 0; i < 4; ++i) bits |= u32(bytes[offset + i]) << (8 * i);
    return std::bit_cast<i32>(bits);
}

const TaggedProperty* field(const Block& block, std::string_view key, std::string_view type) {
    const TaggedProperty* result = nullptr;
    for (const auto& p : block.props) {
        if (p.name != key) continue;
        if (result || p.array_index || (p.flags & 0x20) || p.type_nodes.empty() || p.type_nodes.front().name != type)
            throw Invalid{"ambiguous or invalid object field: " + p.name};
        result = &p;
    }
    return result;
}

i32 ref(const Block& block, std::string_view key) {
    const auto* p = field(block, key, "ObjectProperty");
    if (!p) return 0;
    require(p->raw_value.size() == 4, "invalid object reference size");
    return integer(p->raw_value);
}

std::vector<i32> refs(const Block& block, std::string_view key) {
    const auto* p = field(block, key, "ArrayProperty");
    if (!p) return {};
    const auto& data = p->raw_value;
    const auto count = integer(data);
    require(p->type_nodes.size() >= 2 && p->type_nodes[1].name == "ObjectProperty" &&
            count >= 0 && data.size() % 4 == 0 && data.size() / 4 - 1 == std::size_t(count), "invalid object array");
    std::vector<i32> result;
    for (std::size_t pos = 4; pos < data.size(); pos += 4) result.push_back(integer(data, pos));
    return result;
}

struct Resolver {
    State& state;
    const ApplyStep& step;

    std::size_t index(i32 id) const {
        require(id > 0 && std::size_t(id) <= state.pkg.exports.size(), "expected an existing local export");
        return std::size_t(id - 1);
    }

    const ExportEntry& object(i32 id) const { return state.pkg.exports[index(id)]; }

    Block properties(i32 id) const {
        Block block;
        if (!state.properties(index(id), block)) throw Invalid{state.error};
        return block;
    }

    const Targets& binding(std::string_view key) const {
        const auto id = step.get(key);
        const auto* bound = state.find(id.empty() ? "Asset" : id);
        require(bound && !bound->empty(), "missing object binding");
        return *bound;
    }

    i32 generated(const Block& asset, std::string_view type) const {
        const auto id = ref(asset, "GeneratedClass");
        require(!object(id).outer_index && state.class_path(index(id)) == type, "invalid GeneratedClass");
        return id;
    }

    Targets subobject() const {
        Targets result;
        for (auto owner : binding("Target")) {
            const auto outer = i32(owner + 1);
            const auto id = ref(properties(outer), step.get("Field"));
            const auto& child = object(id);
            require(child.outer_index == outer && child.object_name == step.get("Name") &&
                    state.class_path(index(id)) == step.get("Class"), "Subobject field, owner, name or class mismatch");
            result.push_back(index(id));
        }
        return result;
    }

    std::string variable(const Block& node) const {
        const auto* name = field(node, "InternalVariableName", "NameProperty");
        require(name && name->raw_value.size() == 8, "missing SCS variable name");
        const auto id = integer(name->raw_value), number = integer(name->raw_value, 4);
        require(id >= 0 && std::size_t(id) < state.pkg.names.size() && number >= 0, "invalid SCS variable name");
        return state.pkg.names[id] + (number ? "_" + std::to_string(number - 1) : "");
    }

    Targets component() const {
        require(state.class_path(state.asset) == "/Script/Engine.Blueprint", "expected an actor Blueprint");
        const auto asset = properties(i32(state.asset + 1));
        const auto cls = generated(asset, "/Script/Engine.BlueprintGeneratedClass");
        const auto scs = ref(asset, "SimpleConstructionScript");
        require(object(scs).outer_index == cls && state.class_path(index(scs)) == "/Script/Engine.SimpleConstructionScript" &&
                ref(properties(cls), "SimpleConstructionScript") == scs, "invalid Blueprint construction script");
        const auto script = properties(scs);
        const auto all = refs(script, "AllNodes"), roots = refs(script, "RootNodes");
        std::unordered_set<i32> remaining(all.begin(), all.end()), templates;
        require(remaining.size() == all.size(), "duplicate SCS node");
        auto root = ref(script, "DefaultSceneRootNode");
        if (std::find(roots.begin(), roots.end(), root) == roots.end()) root = roots.size() == 1 ? roots.front() : 0;
        const auto* parent = step.get("Parent").empty() ? nullptr : &binding("Parent");
        require(parent ? parent->size() == 1 : root > 0, "missing or ambiguous component parent");
        struct Node { i32 id, parent, parent_template; };
        std::vector<Node> queue;
        for (auto id : roots) queue.push_back({id, 0, 0});
        i32 match = 0;
        for (std::size_t i = 0; i < queue.size(); ++i) {
            const auto [id, outer, attached] = queue[i];
            require(remaining.erase(id) && object(id).outer_index == scs && state.class_path(index(id)) == "/Script/Engine.SCS_Node",
                    "invalid, shared or cyclic SCS node");
            const auto node = properties(id);
            const auto target = ref(node, "ComponentTemplate");
            require(object(target).outer_index == cls && templates.insert(target).second &&
                    object(target).class_index == ref(node, "ComponentClass"), "invalid SCS component template");
            if (variable(node) == step.get("Name")) {
                require(!match && state.class_path(index(target)) == step.get("Class"), "ambiguous component or class mismatch");
                require(parent ? attached && index(attached) == parent->front() : id == root || outer == root,
                        "Component attachment mismatch");
                match = target;
            }
            for (auto child : refs(node, "ChildNodes")) queue.push_back({child, id, target});
        }
        require(remaining.empty() && match, "disconnected SCS nodes or missing Component");
        return {index(match)};
    }

    std::size_t widget(i32 owner, const Block& source, std::size_t side) const {
        const auto tree = ref(source, "WidgetTree");
        require(object(tree).outer_index == owner && state.class_path(index(tree)) == "/Script/UMG.WidgetTree", "invalid WidgetTree");
        const bool slot = step.kind == "Slot";
        const auto* bound = slot ? &binding("Widget") : step.get("Parent").empty() ? nullptr : &binding("Parent");
        require(!bound || bound->size() == 2, "expected paired widget bindings");
        struct Node { i32 id, parent, slot; };
        const auto root = ref(properties(tree), "RootWidget");
        std::vector<Node> queue{{root, 0, 0}};
        std::unordered_set<i32> seen{root};
        i32 match = 0;
        for (std::size_t i = 0; i < queue.size(); ++i) {
            const auto [id, parent, placement] = queue[i];
            const auto& child = object(id);
            const auto node = properties(id);
            require(child.outer_index == tree && ref(node, "Slot") == placement, "Widget tree or Slot backlink mismatch");
            if (slot && index(id) == (*bound)[side]) {
                require(placement, "root Widget has no Slot");
                match = placement;
            } else if (!slot && child.object_name == step.get("Name")) {
                require(!match && state.class_path(index(id)) == step.get("Class"), "ambiguous Widget or class mismatch");
                require(bound ? parent && index(parent) == (*bound)[side] : !parent, "Widget parent mismatch");
                match = id;
            }
            for (auto link : refs(node, "Slots")) {
                require(seen.insert(link).second && object(link).outer_index == id, "shared or misplaced Slot");
                const auto panel = properties(link);
                const auto content = ref(panel, "Content");
                require(ref(panel, "Parent") == id && seen.insert(content).second, "invalid Slot parent, shared or cyclic Widget");
                queue.push_back({content, id, link});
            }
        }
        require(match, "missing Widget or Slot");
        return index(match);
    }

    Targets widgets() const {
        require(state.class_path(state.asset) == "/Script/UMGEditor.WidgetBlueprint", "expected a Widget Blueprint");
        const auto owner = i32(state.asset + 1);
        const auto asset = properties(owner);
        const auto cls = generated(asset, "/Script/UMG.WidgetBlueprintGeneratedClass");
        const auto design = widget(owner, asset, 0), runtime = widget(cls, properties(cls), 1);
        const auto type = state.class_path(design);
        require(design != runtime && !type.empty() && type == state.class_path(runtime), "generated Widget or Slot class mismatch");
        return {design, runtime};
    }
};
}

bool objects(State& state, const ApplyStep& step) {
    const Resolver resolve{state, step};
    try {
        if (step.kind == "Subobject") return state.bind(step, resolve.subobject());
        if (step.kind == "Component") return state.bind(step, resolve.component());
        if (step.kind == "Widget" || step.kind == "Slot") return state.bind(step, resolve.widgets());
        return state.fail("unsupported object step: " + step.kind);
    } catch (const Invalid& e) {
        return state.fail(step.id + ": " + e.reason);
    }
}
}
