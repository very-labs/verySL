#include "asset_links.hpp"
#include "asset_view.hpp"
#include "vsl/sema/resolve.hpp"
#include "vsl/sema/uid.hpp"

#include <cstddef>
#include <map>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset::detail::asset {
namespace {

std::string object_type(const Model& m, u32 id) {
    const auto& t = m.tails[m.entries[id].tail];
    if (t.kind != TailKind::Typed || !t.b || m.tails[t.b].kind != TailKind::Bare ||
        m.types[t.a].kind != TypeKind::Named || !m.body_container_of(id)) return {};
    return m.format_ref(m.types[t.a].a);
}

struct Links {
    const Model& m;
    std::vector<std::string>& diagnostics;
    sema::LocalResolver resolver{m};
    std::vector<std::string_view> paths = std::vector<std::string_view>(m.entries.size());
    std::vector<std::pair<u32, u32>> sources{};

    std::span<const u32> items(u32 id) const {
        return m.container_entries(m.body_container_of(id));
    }

    std::string type(u32 id) const { return object_type(m, id); }

    void warn(u32 id, std::string_view reason) {
        diagnostics.push_back(std::string(paths[id]) + ": " + std::string(reason));
    }

    void check_cycles(std::map<u32, u32>& parents, std::string_view reason) {
        while (!parents.empty()) {
            auto node = parents.begin()->first;
            std::set<u32> path;
            while (auto edge = parents.extract(node)) {
                path.insert(node);
                node = edge.mapped();
            }
            if (path.contains(node)) warn(node, reason);
        }
    }

    bool empty_reference(u32 field) const {
        const auto& value = m.values[m.value_of_entry(field)];
        return value.kind == ValueKind::Ref && m.ref_simple_name(static_cast<u32>(value.payload)) == "null";
    }

    u32 target(u32 field) {
        const auto& value = m.values[m.value_of_entry(field)];
        if (value.kind != ValueKind::Ref || paths[field].empty() || empty_reference(field)) return 0;
        const auto ref = static_cast<u32>(value.payload);
        std::string path;
        if (resolver.resolve(paths[field], ref, path)) {
            const auto id = resolver.by_path().at(path);
            if (!paths[id].empty() && !type(id).empty()) return id;
        }
        if (m.refs[ref].scope != RefScope::Abs) warn(field, "unresolved object " + m.format_ref(ref));
        return 0;
    }

    void construction(u32 script) {
        std::set<u32> nodes;
        for (auto id : items(script)) if (type(id) == "/Script/Engine.SCS_Node") nodes.insert(id);
        std::map<u32, u32> attached;
        std::set<u32> templates;
        auto children = [&](u32 owner, std::string_view key) {
            for (auto entry : items(member(m, owner, key))) {
                const auto child = target(entry);
                if (!child) continue;
                if (!nodes.contains(child)) warn(entry, "outside SimpleConstructionScript");
                else if (owner == child || !attached.emplace(child, owner).second) warn(entry, "conflicting SCS attachment");
            }
        };
        children(script, "RootNodes");
        const auto owner = paths[script].substr(0, paths[script].rfind('/'));
        u32 blueprint = 0;
        if (const auto it = resolver.by_path().find(std::string(owner)); it != resolver.by_path().end()) {
            const auto asset = target(member(m, it->second, "ClassGeneratedBy"));
            if (asset && target(member(m, asset, "GeneratedClass")) == it->second &&
                target(member(m, asset, "SimpleConstructionScript")) == script) blueprint = asset;
        }
        for (auto node : nodes) {
            if (const auto component = target(member(m, node, "ComponentTemplate"))) {
                const auto parent = paths[component].substr(0, paths[component].rfind('/'));
                if (parent != owner && parent != paths[node] && parent != paths[script] && (!blueprint || parent != paths[blueprint]))
                    warn(node, "ComponentTemplate outside owner");
                if (!templates.insert(component).second) warn(node, "duplicate ComponentTemplate");
            }
            children(node, "ChildNodes");
        }
        check_cycles(attached, "cyclic SCS attachment");
    }

    void widgets(u32 tree) {
        std::set<u32> widgets, slots;
        for (auto id : items(tree)) {
            if (type(id).empty()) continue;
            widgets.insert(id);
            for (auto nested : items(id)) if (!type(nested).empty()) slots.insert(nested);
        }
        std::map<u32, u32> assigned;
        for (auto panel : widgets) {
            for (auto entry : items(member(m, panel, "Slots"))) {
                const auto slot = target(entry);
                if (!slot) continue;
                if (!slots.contains(slot) && !widgets.contains(slot)) {
                    warn(entry, "slot outside WidgetTree");
                    continue;
                }
                const auto parent = member(m, slot, "Parent"), content = member(m, slot, "Content");
                if (target(parent) != panel) warn(slot, "Parent does not match panel");
                if (empty_reference(content)) continue;
                const auto child = target(content);
                if (!widgets.contains(child) || child == panel) {
                    warn(slot, "invalid Content in WidgetTree");
                    continue;
                }
                const auto back = member(m, child, "Slot");
                if (!assigned.emplace(child, panel).second || (back && target(back) != slot))
                    warn(slot, "Content.Slot does not match slot");
            }
        }
        check_cycles(assigned, "cyclic WidgetTree");
    }

    void behavior(u32 tree) {
        auto check = [&](u32 owner, std::string_view key) {
            for (auto item : items(member(m, owner, key))) target(item);
        };
        target(member(m, tree, "BlackboardAsset"));
        check(tree, "RootDecorators");
        std::vector<u32> pending{target(member(m, tree, "RootNode"))};
        std::set<u32> visited;
        for (std::size_t i = 0; i < pending.size(); ++i) {
            const auto node = pending[i];
            if (!node) continue;
            if (!visited.insert(node).second) {
                warn(node, "repeated or cyclic BehaviorTree node");
                continue;
            }
            check(node, "Services");
            for (auto child : items(member(m, node, "Children"))) {
                check(child, "Decorators");
                const auto composite = target(member(m, child, "ChildComposite"));
                const auto task = target(member(m, child, "ChildTask"));
                if (composite && task) warn(child, "both ChildComposite and ChildTask");
                if (composite) pending.push_back(composite);
                if (task) pending.push_back(task);
            }
        }
    }

    bool matches(u32 selector, u32 version) const {
        if (!version) return false;
        const auto& value = m.values[m.value_of_entry(selector)];
        const auto guid = value.kind == ValueKind::String ? m.str(static_cast<u32>(value.payload)) :
                          selector ? string_at(m, selector, "VersionGuid") : std::string_view{};
        const auto id = string_at(m, version, "VersionGuid");
        if ((selector && (value.kind == ValueKind::String || member(m, selector, "VersionGuid")) && guid.empty()) ||
            (!guid.empty() && (guid != id || guid.find_first_not_of('0') == guid.npos))) return false;
        bool complete = true;
        for (auto key : {"MajorVersion", "MinorVersion"}) {
            const auto& part = m.values[m.value_of_entry(member(m, version, key))];
            const auto expected = selector ? member(m, selector, key) : 0;
            const auto& number = m.values[m.value_of_entry(expected)];
            if (expected && (part.kind != ValueKind::Int || number.kind != ValueKind::Int ||
                             part.payload != number.payload)) return false;
            complete &= part.kind == ValueKind::Int && (!selector || expected);
        }
        return complete || !(selector ? guid : id).empty();
    }

    void niagara(u32 script, std::string_view key) {
        const auto versions = member(m, script, "VersionData");
        const auto direct = member(m, script, key);
        auto selected = direct;
        if (versions) {
            auto selector = member(m, script, "ExposedVersion");
            if (!selector) selector = member(m, script, "Version");
            if (!selector && items(versions).size() > 1) return warn(script, "ambiguous Niagara version");
            u32 match = 0;
            for (auto row : items(versions)) {
                if (!matches(selector, member(m, row, "Version"))) continue;
                if (match) return warn(script, "ambiguous Niagara version");
                match = row;
            }
            if (!match) return warn(script, "unresolved Niagara version");
            selected = member(m, match, key);
        } else if (!direct) return;
        const auto source = target(selected);
        if (type(source) != "/Script/NiagaraEditor.NiagaraScriptSource") return warn(script, "unresolved " + std::string(key));
        const auto graph = target(member(m, source, "NodeGraph"));
        if (type(graph) != "/Script/NiagaraEditor.NiagaraGraph") return warn(source, "unresolved NodeGraph");
        if (direct) {
            if (direct != selected && target(direct) != source) warn(script, "conflicting Niagara source");
            return;
        }
        std::string path;
        const auto ref = static_cast<u32>(m.values[m.value_of_entry(selected)].payload);
        if (resolver.resolve(std::string(paths[script]) + '/' + std::string(key), ref, path) && path == paths[source])
            sources.emplace_back(script, selected);
        else warn(script, "version source changes scope");
    }
};

}

void resolve_links(Model& asset, std::vector<std::string>& diagnostics) {
    std::vector<std::pair<u32, std::string>> objects;
    for (u32 id = 1; id < asset.entries.size(); ++id) {
        auto type = object_type(asset, id);
        if (type == "/Script/Engine.SimpleConstructionScript" || type == "/Script/UMG.WidgetTree" ||
            type == "/Script/AIModule.BehaviorTree" || type == "/Script/Niagara.NiagaraScript" ||
            type == "/Script/Niagara.NiagaraEmitter") objects.emplace_back(id, std::move(type));
    }
    if (objects.empty()) return;
    Links links{asset, diagnostics};
    for (const auto& [path, id] : links.resolver.by_path()) links.paths[id] = path;
    if (links.resolver.by_path().size() + 1 != asset.entries.size()) {
        for (const auto& entry : sema::walk_entries(asset)) {
            if (!links.paths[entry.entry_id].empty()) continue;
            links.paths[links.resolver.by_path().at(entry.canonical_path)] = {};
        }
    }
    for (const auto& [id, type] : objects) {
        if (links.paths[id].empty()) continue;
        if (type == "/Script/Engine.SimpleConstructionScript") links.construction(id);
        else if (type == "/Script/UMG.WidgetTree") links.widgets(id);
        else if (type == "/Script/AIModule.BehaviorTree") links.behavior(id);
        else if (type == "/Script/Niagara.NiagaraScript") links.niagara(id, "Source");
        else if (type == "/Script/Niagara.NiagaraEmitter") links.niagara(id, "GraphSource");
    }
    for (auto [owner, field] : links.sources) {
        const auto body = asset.body_container_of(owner);
        const auto entries = asset.container_entries(body);
        std::vector<u32> ids(entries.begin(), entries.end());
        ids.push_back(asset.add_entry({.head = asset.entries[field].head, .tail = asset.entries[field].tail}));
        auto [off, count] = asset.push_chld(ids);
        asset.containers[body].entries_off = off;
        asset.containers[body].entries_cnt = count;
    }
}

}
