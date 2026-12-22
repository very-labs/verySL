#include "vsl/ext/ue_asset/blueprint_analysis.hpp"
#include <algorithm>
#include <compare>
#include <cstddef>
#include <map>
#include <queue>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset {
BlueprintAnalysis BlueprintAnalysis::scan(const std::vector<AssetMount>& mounts, const BootstrapRegistry* native,
                                           const std::string& source_package) {
    BlueprintAnalysis result;
    AssetIndex index;
    std::map<std::string, std::vector<BlueprintGraph>> pending;
    index.scan(mounts, true, nullptr, [&](const std::string& package, const PackageData& data) {
        if (!source_package.empty() && package != source_package) return;
        std::vector<std::string> errors;
        auto graphs = extract_blueprint_graphs(data, errors, true);
        for (const auto& error : errors) result.diagnostics_.push_back(package + ": " + error);
        if (graphs.empty()) return;
        for (auto& graph : graphs) {
            result.add_page(package, graph);
            graph.links = std::vector<BlueprintLink>{};
            for (auto& node : graph.nodes) {
                node.properties = std::vector<TaggedProperty>{};
                node.pins = std::vector<GraphPin>{};
            }
        }
        pending.emplace(package, std::move(graphs));
    });
    for (auto& [package, graphs] : pending) {
        bind_blueprint_members(graphs, index, package, native);
        for (std::size_t i = 0; i < graphs.size(); ++i)
            result.add_uses(package, graphs[i], result.pages_.at(package).at(i));
    }
    return result;
}

void BlueprintAnalysis::add(const std::string& package, const BlueprintGraph& graph) {
    add_page(package, graph);
    add_uses(package, graph, pages_.at(package).back());
}

void BlueprintAnalysis::add_page(const std::string& package, const BlueprintGraph& graph) {
    Page page;
    page.package = package;
    std::set<const GraphPin*> connected;
    for (const auto& link : graph.links) if (link.is_exec)
        connected.insert(&graph.nodes.at(link.from_node).pins.at(link.from_pin));
    for (const auto& n : graph.nodes) {
        auto [it, added] = page.nodes.try_emplace(n.export_index);
        if (n.export_index <= 0 || !added)
            throw std::invalid_argument(package + ": invalid or repeated node index");
        auto& node = it->second;
        node.type = n.class_path;
        node.self = n.class_path == "/Script/BlueprintGraph.K2Node_CallFunction" ||
                    n.class_path == "/Script/BlueprintGraph.K2Node_CallParentFunction" ? n.function_self : n.variable_self;
        for (const auto& pin : n.pins) {
            if (pin.is_null || pin.direction > 1) continue;
            if (pin.type.category == "exec") {
                node.executable = true;
                if (pin.direction && !connected.contains(&pin)) node.open_exit = true;
            }
            else ++(pin.direction ? node.outputs : node.inputs)[pin.name];
            if (!pin.direction && pin.name == "self" && pin.default_object) node.self = false;
        }
    }
    for (const auto& link : graph.links) {
        const auto& from = graph.nodes.at(link.from_node);
        const auto& to = graph.nodes.at(link.to_node);
        if (link.is_exec) {
            page.nodes.at(from.export_index).executable = true;
            page.nodes.at(to.export_index).executable = true;
        } else if (to.pins.at(link.to_pin).name == "self") page.nodes.at(to.export_index).self = false;
        page.wires.push_back({from.export_index, to.export_index, from.pins.at(link.from_pin).name,
                              to.pins.at(link.to_pin).name, link.is_exec});
    }
    pages_[package].push_back(std::move(page));
}

void BlueprintAnalysis::add_uses(const std::string& package, const BlueprintGraph& graph, Page& page) {
    if (graph.is_function && !graph.generated_class.empty() && !graph.name.empty())
        page.function = {graph.generated_class, graph.name};
    for (const auto& n : graph.nodes) {
        const auto& cls = n.class_path;
        BlueprintUseKind kind;
        if (cls == "/Script/BlueprintGraph.K2Node_CallFunction" ||
            cls == "/Script/BlueprintGraph.K2Node_CallParentFunction") kind = BlueprintUseKind::Call;
        else if (cls == "/Script/BlueprintGraph.K2Node_VariableGet") kind = BlueprintUseKind::Read;
        else if (cls == "/Script/BlueprintGraph.K2Node_VariableSet") kind = BlueprintUseKind::Write;
        else continue;
        const bool call = kind == BlueprintUseKind::Call;
        if (call) page.calls.emplace(n.export_index, uses_.size());
        else page.variables.emplace(n.export_index, uses_.size());
        uses_.push_back({package, graph.name, n.name, call ? n.function_owner : n.variable_owner,
                         call ? n.function_name : n.variable_name, graph.export_index, n.export_index, kind,
                         call ? n.function_binding : n.variable_binding});
    }
}

std::vector<BlueprintUse> BlueprintAnalysis::references(BlueprintUseKind kind, const std::string& owner,
                                                       const std::string& name) const {
    std::vector<BlueprintUse> result;
    for (const auto& use : uses_) {
        const auto& b = use.binding;
        if (kind == use.kind && (b.status == "Blueprint" || b.status == "Native") &&
            b.owner == owner && b.name == name) result.push_back(use);
    }
    return result;
}

const BlueprintAnalysis::Page& BlueprintAnalysis::locate(const std::string& package, i32 start) const {
    const Page* page = nullptr;
    auto it = pages_.find(package);
    if (it != pages_.end()) for (const auto& candidate : it->second) {
        if (!candidate.nodes.contains(start)) continue;
        if (page) throw std::invalid_argument("ambiguous start node");
        page = &candidate;
    }
    if (!page) throw std::invalid_argument("unknown start node");
    return *page;
}

std::vector<BlueprintStep> BlueprintAnalysis::trace(const std::string& package, i32 start, bool exec,
                                                    bool reverse, i32 destination) const {
    const auto* page = &locate(package, start);
    if (destination && !page->nodes.contains(destination)) throw std::invalid_argument("destination outside graph");
    std::map<i32, std::vector<const BlueprintStep*>> edges;
    for (const auto& wire : page->wires)
        if (wire.exec == exec) edges[reverse ? wire.to : wire.from].push_back(&wire);
    std::map<i32, const BlueprintStep*> previous{{start, nullptr}};
    std::queue<i32> todo;
    todo.push(start);
    std::vector<BlueprintStep> result;
    while (!todo.empty() && !previous.contains(destination)) {
        auto node = todo.front();
        todo.pop();
        for (auto wire : edges[node]) {
            if (!destination) result.push_back(*wire);
            auto next = reverse ? wire->from : wire->to;
            if (previous.emplace(next, wire).second) todo.push(next);
        }
    }
    if (destination) {
        if (!previous.contains(destination)) throw std::runtime_error("no path");
        for (auto wire = previous.at(destination); wire; wire = previous.at(reverse ? wire->to : wire->from))
            result.push_back(*wire);
        std::reverse(result.begin(), result.end());
    }
    return result;
}
std::vector<BlueprintCall> BlueprintAnalysis::chain(const std::string& owner, const std::string& name,
                                                     bool reverse) const {
    std::map<Function, std::vector<std::pair<const Page*, std::size_t>>> edges;
    std::map<Function, std::size_t> bodies;
    for (const auto& [package, pages] : pages_) for (const auto& page : pages) {
        if (!page.function.first.empty()) ++bodies[page.function];
        for (auto [node, index] : page.calls) {
            const auto& b = uses_[index].binding;
            if (reverse && b.status != "Blueprint" && b.status != "Native") continue;
            edges[reverse ? Function{b.owner, b.name} : page.function].emplace_back(&page, index);
        }
    }
    Function root{owner, name};
    if (owner.empty() || name.empty() || (!reverse && !bodies.contains(root)))
        throw std::invalid_argument("unknown function body");
    std::queue<std::pair<Function, std::size_t>> pending;
    pending.emplace(root, 1);
    std::set<Function> seen{root};
    std::vector<BlueprintCall> result;
    while (!pending.empty()) {
        auto [key, depth] = pending.front();
        pending.pop();
        if (bodies.contains(key) && bodies.at(key) > 1)
            throw std::runtime_error("ambiguous function body: " + key.first + "." + key.second);
        for (auto [page, index] : edges[key]) {
            const auto& use = uses_[index];
            result.push_back({depth, page->function.first, use});
            const auto& b = use.binding;
            if (!reverse && b.status != "Blueprint") continue;
            auto next = reverse ? page->function : Function{b.owner, b.name};
            if (bodies.contains(next) && seen.insert(next).second) pending.emplace(next, depth + 1);
        }
    }
    return result;
}

std::vector<BlueprintOrigin> BlueprintAnalysis::origins(const std::string& package, i32 node,
                                                         const std::string& input) const {
    const auto& root = locate(package, node);
    const auto& inputs = root.nodes.at(node).inputs;
    if (!inputs.contains(input) || inputs.at(input) != 1) throw std::invalid_argument("unknown or ambiguous data input");
    std::map<Function, const Page*> bodies;
    for (const auto& [pkg, pages] : pages_) for (const auto& page : pages)
        if (!page.function.first.empty() && !bodies.emplace(page.function, &page).second) bodies[page.function] = nullptr;

    struct Frame {
        const Page* caller;
        i32 site;
        std::size_t context;
    };
    struct Work {
        const Page* page;
        i32 node;
        std::string input;
        std::vector<Frame> stack;
        std::size_t parent;
    };
    std::vector<BlueprintOrigin> result;
    std::map<std::size_t, std::size_t> contexts;
    std::queue<Work> pending;
    auto check_limit = [&] {
        if (result.size() + pending.size() >= 16384) throw std::runtime_error("origin traversal limit exceeded");
    };
    pending.push({&root, node, input, {}, 0});
    while (!pending.empty()) {
        auto w = std::move(pending.front());
        pending.pop();
        check_limit();
        const auto& page = *w.page;
        const auto& pins = page.nodes.at(w.node).inputs;
        if (!pins.contains(w.input) || pins.at(w.input) != 1) {
            result.push_back({w.parent, page.package, w.node, w.input, "unmatched-input"});
            continue;
        }
        const auto context = w.stack.empty() ? 0 : w.stack.back().context;
        bool cycle = false;
        for (auto id = w.parent; id; id = result[id - 1].parent) {
            const auto& prev = result[id - 1];
            if (prev.kind == "input" && contexts.at(id) == context && prev.package == page.package &&
                prev.node == w.node && prev.pin == w.input) {
                cycle = true;
                break;
            }
        }
        result.push_back({w.parent, page.package, w.node, w.input, cycle ? "cycle" : "input"});
        if (cycle) continue;
        const auto parent = result.size();
        contexts.emplace(parent, context);
        for (const auto& wire : page.wires) {
            if (wire.exec || wire.to != w.node || wire.input != w.input) continue;
            check_limit();
            const auto& source = page.nodes.at(wire.from);
            result.push_back({parent, page.package, wire.from, wire.output, "source"});
            auto& kind = result.back().kind;
            if (!source.outputs.contains(wire.output) || source.outputs.at(wire.output) != 1) {
                kind = "ambiguous-output";
            } else if (source.type == "/Script/BlueprintGraph.K2Node_FunctionEntry") {
                kind = "parameter";
                if (w.stack.empty()) continue;
                auto stack = w.stack;
                auto frame = stack.back();
                stack.pop_back();
                pending.push({frame.caller, frame.site, wire.output, std::move(stack), result.size()});
            } else if (source.type == "/Script/BlueprintGraph.K2Node_Knot" && source.inputs.size() == 1) {
                kind = "reroute";
                pending.push({&page, wire.from, source.inputs.begin()->first, w.stack, result.size()});
            } else if (page.calls.contains(wire.from)) {
                const auto& b = uses_.at(page.calls.at(wire.from)).binding;
                auto body = bodies.find({b.owner, b.name});
                kind = "opaque-call";
                if (b.status != "Blueprint" || body == bodies.end() || !body->second) continue;
                if (body->second == &page || std::any_of(w.stack.begin(), w.stack.end(), [&](const Frame& frame) {
                        return frame.caller == body->second;
                    })) {
                    kind = "recursive-call";
                    continue;
                }
                auto stack = w.stack;
                stack.push_back({&page, wire.from, result.size()});
                for (const auto& [id, target] : body->second->nodes) {
                    if (target.type != "/Script/BlueprintGraph.K2Node_FunctionResult" || !target.inputs.contains(wire.output)) continue;
                    kind = "return";
                    check_limit();
                    pending.push({body->second, id, wire.output, stack, result.size()});
                }
            } else if (source.type == "/Script/BlueprintGraph.K2Node_VariableGet") kind = "variable";
        }
        if (result.size() == parent) result.back().kind = "unconnected";
    }
    return result;
}
namespace {
bool is_entry(const std::string& type) {
    return type == "/Script/BlueprintGraph.K2Node_FunctionEntry" || type == "/Script/BlueprintGraph.K2Node_Event" ||
           type == "/Script/BlueprintGraph.K2Node_CustomEvent";
}
bool resolved(const MemberBinding& b) {
    return (b.status == "Blueprint" || b.status == "Native") && !b.owner.empty() && !b.name.empty();
}
}

std::vector<BlueprintDefinition> BlueprintAnalysis::reaching(const std::string& package, i32 read) const {
    const auto& page = locate(package, read);
    if (!page.variables.contains(read) || uses_.at(page.variables.at(read)).kind != BlueprintUseKind::Read)
        throw std::invalid_argument("expected a variable read node");
    const auto& target = uses_.at(page.variables.at(read)).binding;
    if (!page.nodes.at(read).self || !resolved(target)) throw std::invalid_argument("expected a resolved self member");

    using Edge = const BlueprintStep*;
    std::map<i32, std::vector<Edge>> incoming, outgoing, data, values;
    for (const auto& w : page.wires) {
        if (w.exec) {
            outgoing[w.from].push_back(&w);
            incoming[w.to].push_back(&w);
        } else {
            data[w.from].push_back(&w);
            values[w.to].push_back(&w);
        }
    }
    std::queue<i32> todo;
    std::map<i32, Edge> prefix;
    for (const auto& [id, n] : page.nodes) {
        if (is_entry(n.type)) {
            prefix.emplace(id, nullptr);
            todo.push(id);
        }
    }
    while (!todo.empty()) {
        auto id = todo.front();
        todo.pop();
        for (auto w : outgoing[id]) if (prefix.emplace(w->to, w).second) todo.push(w->to);
    }

    // Pure reads are evaluated at each first executable consumer.
    std::set<i32> visited{read}, consumers;
    todo.push(read);
    while (!todo.empty()) {
        auto id = todo.front();
        todo.pop();
        if (page.nodes.at(id).executable) consumers.insert(id);
        else for (auto w : data[id]) if (visited.insert(w->to).second) todo.push(w->to);
    }
    if (consumers.empty()) throw std::runtime_error("no executable consumer");
    std::vector<BlueprintDefinition> result;
    for (auto consumer : consumers) {
        if (!prefix.contains(consumer)) {
            result.push_back({consumer, 0, "unreachable", {}, {}, {}});
            continue;
        }
        std::map<i32, Edge> suffix{{consumer, nullptr}};
        std::set<i32> emitted;
        auto emit = [&](i32 source, Edge first, std::string kind, std::string input) {
            if (!emitted.insert(source).second) return;
            BlueprintDefinition row{consumer, source, std::move(kind), std::move(input), {}, {}};
            if (!row.input.empty()) for (auto w : values[source])
                if (w->input == row.input) row.values.push_back(*w);
            for (auto w = prefix.at(source); w; w = prefix.at(w->from)) row.path.push_back(*w);
            std::reverse(row.path.begin(), row.path.end());
            for (auto w = first; w; w = suffix.at(w->to)) row.path.push_back(*w);
            result.push_back(std::move(row));
        };
        todo.push(consumer);
        while (!todo.empty()) {
            auto id = todo.front();
            todo.pop();
            if (!prefix.at(id)) emit(id, suffix.at(id), "entry", {});
            for (auto w : incoming[id]) {
                auto prev = w->from;
                if (!prefix.contains(prev)) continue;
                if (page.variables.contains(prev)) {
                    const auto& use = uses_.at(page.variables.at(prev));
                    const auto& b = use.binding;
                    if (use.kind == BlueprintUseKind::Write && b.status == target.status && b.owner == target.owner &&
                        b.name == target.name) {
                        const auto& node = page.nodes.at(prev);
                        auto pin = node.inputs.find(use.raw_name);
                        emit(prev, w, node.self ? "write" : "possible-alias",
                             pin != node.inputs.end() && pin->second == 1 ? pin->first : std::string{});
                        if (node.self) continue;
                    }
                }
                if (suffix.emplace(prev, w).second) todo.push(prev);
            }
        }
    }
    return result;
}
std::vector<BlueprintEffect> BlueprintAnalysis::effects(const BlueprintSite& entry) const {
    return effects(entry, nullptr);
}

std::vector<BlueprintEffect> BlueprintAnalysis::effects(const BlueprintSite& entry, std::vector<Context>* contexts) const {
    const auto& root = locate(entry.package, entry.node);
    if (!is_entry(root.nodes.at(entry.node).type)) throw std::invalid_argument("expected a function or event entry");
    std::map<Function, const Page*> bodies;
    for (const auto& [pkg, pages] : pages_) for (const auto& page : pages)
        if (!page.function.first.empty() && !bodies.emplace(page.function, &page).second) bodies[page.function] = nullptr;

    using Edge = const BlueprintStep*;
    struct Flow {
        std::map<i32, std::vector<Edge>> exec;
        std::map<i32, std::map<i32, std::vector<BlueprintStep>>> reads;
        std::vector<i32> entries;
    };
    std::map<const Page*, Flow> flows;
    auto prepare = [&](const Page& page) -> Flow& {
        auto [it, fresh] = flows.try_emplace(&page);
        auto& flow = it->second;
        if (!fresh) return flow;
        std::map<i32, std::vector<Edge>> data;
        for (const auto& w : page.wires) (w.exec ? flow.exec : data)[w.from].push_back(&w);
        for (const auto& [id, node] : page.nodes)
            if (node.type == "/Script/BlueprintGraph.K2Node_FunctionEntry") flow.entries.push_back(id);
        for (auto [read, index] : page.variables) {
            const auto& use = uses_[index];
            if (use.kind != BlueprintUseKind::Read || !resolved(use.binding) || !page.nodes.at(read).self) continue;
            std::map<i32, Edge> prev{{read, nullptr}};
            std::queue<i32> todo;
            todo.push(read);
            while (!todo.empty()) {
                auto id = todo.front();
                todo.pop();
                if (!page.nodes.at(id).executable) {
                    for (auto w : data[id]) if (prev.emplace(w->to, w).second) todo.push(w->to);
                    continue;
                }
                auto& path = flow.reads[id][read];
                for (auto w = prev.at(id); w; w = prev.at(w->from)) path.push_back(*w);
                std::reverse(path.begin(), path.end());
            }
        }
        return flow;
    };

    struct Point {
        std::size_t frame;
        i32 node;
        auto operator<=>(const Point&) const = default;
    };
    struct Frame { const Page* page; Point caller; };
    std::vector<Frame> frames{{&root, {0, 0}}};
    std::map<Point, std::size_t> children;
    using Facts = std::map<std::pair<std::string, std::string>, std::set<Point>>;
    std::map<Point, Facts> before;
    std::queue<Point> todo;
    std::set<Point> queued, recursive;
    // A missing member means the incoming value is still possible on that path.
    const Point initial{0, 0};
    std::size_t budget = 1000000;
    auto consume = [&](std::size_t count) {
        if (count > budget) throw std::runtime_error("effect traversal limit exceeded");
        budget -= count;
    };
    auto send = [&](Point dst, const Facts& facts) {
        consume(1);
        for (const auto& [key, sources] : facts) consume(sources.size());
        auto [it, fresh] = before.try_emplace(dst, facts);
        if (before.size() > 65536) throw std::runtime_error("effect traversal limit exceeded");
        bool changed = fresh;
        if (!fresh) {
            auto& merged = it->second;
            for (auto& [key, sources] : merged)
                if (!facts.contains(key) && sources.insert(initial).second) changed = true;
            for (const auto& [key, sources] : facts) {
                auto& dest = merged[key];
                auto size = dest.size();
                if (dest.empty()) dest.insert(initial);
                dest.insert(sources.begin(), sources.end());
                if (dest.size() != size) changed = true;
            }
        }
        if (changed && queued.insert(dst).second) todo.push(dst);
    };
    send({0, entry.node}, {});
    while (!todo.empty()) {
        auto pos = todo.front();
        todo.pop();
        queued.erase(pos);
        const auto& page = *frames[pos.frame].page;
        prepare(page);
        const auto& node = page.nodes.at(pos.node);
        auto facts = before.at(pos);
        if (page.variables.contains(pos.node)) {
            const auto& use = uses_[page.variables.at(pos.node)];
            const auto& b = use.binding;
            if (use.kind == BlueprintUseKind::Write && resolved(b)) {
                auto& sources = facts[{b.owner, b.name}];
                if (node.self) sources.clear();
                else if (sources.empty()) sources.insert(initial);
                sources.insert(pos);
            }
        }
        if (page.calls.contains(pos.node) && node.self) {
            const auto& b = uses_[page.calls.at(pos.node)].binding;
            auto it = bodies.find({b.owner, b.name});
            if (b.status == "Blueprint" && it != bodies.end() && it->second && prepare(*it->second).entries.size() == 1) {
                auto body = it->second;
                for (auto f = pos.frame;; f = frames[f].caller.frame) {
                    if (frames[f].page == body) recursive.insert(pos);
                    if (!f) break;
                }
                if (!recursive.contains(pos)) {
                    auto [child, fresh] = children.emplace(pos, frames.size());
                    if (fresh) frames.push_back({body, pos});
                    send({child->second, flows.at(body).entries.front()}, facts);
                    continue;
                }
            }
        }
        // Return only to the invoking site, including implicit exits of void functions.
        for (auto p = pos;; p = frames[p.frame].caller) {
            const auto* body = frames[p.frame].page;
            const auto& edges = flows.at(body).exec[p.node];
            for (auto w : edges) send({p.frame, w->to}, facts);
            if (!p.frame || (!edges.empty() && !body->nodes.at(p.node).open_exit)) break;
        }
    }
    auto site = [&](Point p) { return BlueprintSite{frames[p.frame].page->package, p.node}; };
    auto stack = [&](Point p) {
        std::vector<BlueprintSite> calls;
        while (p.frame) {
            consume(1);
            p = frames[p.frame].caller;
            calls.push_back(site(p));
        }
        std::reverse(calls.begin(), calls.end());
        return calls;
    };
    std::vector<BlueprintEffect> result;
    if (contexts) {
        for (std::size_t i = 0; i < frames.size(); ++i)
            contexts->push_back({frames[i].page, stack({i, 0}), {}});
    }
    for (const auto& [pos, facts] : before) {
        if (contexts) contexts->at(pos.frame).reachable.push_back(pos.node);
        const auto& page = *frames[pos.frame].page;
        for (const auto& [read, path] : flows.at(&page).reads[pos.node]) {
            const auto& b = uses_[page.variables.at(read)].binding;
            auto found = facts.find({b.owner, b.name});
            auto emit = [&](Point src) {
                consume(1 + path.size());
                auto kind = !src.node ? "entry" : frames[src.frame].page->nodes.at(src.node).self ? "read" : "alias-read";
                result.push_back({kind, b, {page.package, read}, src.node ? site(src) : entry, pos.node,
                                  stack(pos), stack(src), path, entry});
            };
            if (found == facts.end()) emit(initial);
            else for (auto src : found->second) emit(src);
        }
        if (page.variables.contains(pos.node)) {
            const auto& use = uses_[page.variables.at(pos.node)];
            if (use.kind == BlueprintUseKind::Write && resolved(use.binding))
                result.push_back({page.nodes.at(pos.node).self ? "write" : "possible-alias", use.binding,
                                  site(pos), site(pos), 0, stack(pos), stack(pos), {}, entry});
        }
        if (page.calls.contains(pos.node) && !children.contains(pos))
            result.push_back({recursive.contains(pos) ? "recursive-call" : "opaque-call",
                              uses_[page.calls.at(pos.node)].binding, site(pos), {}, 0, stack(pos), {}, {}, entry});
    }
    return result;
}

std::vector<BlueprintEffect> BlueprintAnalysis::impact(const BlueprintSite& write, const BlueprintSite& entry) const {
    const auto& page = locate(write.package, write.node);
    if (!page.variables.contains(write.node) || !page.nodes.at(write.node).self)
        throw std::invalid_argument("expected a self variable write");
    const auto& use = uses_[page.variables.at(write.node)];
    if (use.kind != BlueprintUseKind::Write || !resolved(use.binding)) throw std::invalid_argument("expected a resolved write");
    std::vector<BlueprintSite> roots;
    if (entry.node) roots.push_back(entry);
    else for (const auto& [id, n] : page.nodes) if (is_entry(n.type)) roots.push_back({page.package, id});
    if (roots.empty()) throw std::invalid_argument("no recognized entry");
    std::vector<BlueprintEffect> result;
    for (const auto& root : roots) for (auto& row : effects(root))
        if (row.kind == "read" && row.source == write) result.push_back(std::move(row));
    return result;
}
std::vector<BlueprintInfluence> BlueprintAnalysis::influence(const BlueprintSite& start, const BlueprintSite& entry) const {
    const auto& page = locate(start.package, start.node);
    if (!page.variables.contains(start.node) || !page.nodes.at(start.node).self ||
        !resolved(uses_[page.variables.at(start.node)].binding))
        throw std::invalid_argument("expected a resolved self variable read or write");
    std::vector<BlueprintSite> roots;
    if (entry.node) roots.push_back(entry);
    else for (const auto& [id, n] : page.nodes) if (is_entry(n.type)) roots.push_back({page.package, id});
    if (roots.empty()) throw std::invalid_argument("no recognized entry");
    std::vector<BlueprintInfluence> result;
    std::size_t budget = 1000000;
    auto charge = [&](std::size_t n = 1) {
        if (n > budget) throw std::runtime_error("influence traversal limit exceeded");
        budget -= n;
    };
    using Edge = const BlueprintStep*;
    using Point = std::pair<std::size_t, i32>;
    struct Graph {
        std::map<i32, std::vector<Edge>> exec, data;
        std::map<i32, std::vector<i32>> reverse, inputs;
        std::map<i32, std::set<i32>> upstream;
        std::set<i32> exits, live;
        i32 entry = 0;
    };
    for (const auto& root : roots) {
        std::vector<Context> frames;
        const auto rows = effects(root, &frames);
        std::map<std::vector<BlueprintSite>, std::size_t> ids;
        std::map<Point, std::size_t> children;
        std::vector<Graph> graphs(frames.size());
        for (std::size_t i = 0; i < frames.size(); ++i) {
            auto calls = frames[i].calls;
            ids.emplace(calls, i);
            auto& g = graphs[i];
            const auto& body = *frames[i].page;
            if (i) {
                auto call = calls.back();
                calls.pop_back();
                children[{ids.at(calls), call.node}] = i;
            }
            charge(body.wires.size() + body.nodes.size());
            g.live.insert(frames[i].reachable.begin(), frames[i].reachable.end());
            for (const auto& w : body.wires) {
                if (!w.exec) {
                    g.data[w.from].push_back(&w);
                    g.inputs[w.to].push_back(w.from);
                }
                else if (g.live.contains(w.from) && g.live.contains(w.to)) {
                    g.exec[w.from].push_back(&w);
                    g.reverse[w.to].push_back(w.from);
                }
            }
            for (auto id : g.live) {
                const auto& n = body.nodes.at(id);
                if (n.type == "/Script/BlueprintGraph.K2Node_FunctionEntry" || (!g.entry && is_entry(n.type))) g.entry = id;
                if (n.open_exit || g.exec[id].empty()) g.exits.insert(id);
            }
        }
        std::map<Point, std::vector<const BlueprintEffect*>> reads;
        std::map<Point, std::set<i32>> uses;
        for (const auto& r : rows) {
            if (!r.consumer) continue;
            uses[{ids.at(r.calls), r.site.node}].insert(r.consumer);
            if (r.kind == "read") reads[{ids.at(r.source_calls), r.source.node}].push_back(&r);
        }
        struct Work {
            Point point;
            i32 consumer;
            std::string pin, mode;
            auto operator<=>(const Work&) const = default;
        };
        std::queue<std::pair<Work, std::size_t>> todo;
        std::set<Work> visited;
        auto push = [&](std::size_t parent, Point p, const std::string& kind, const std::string& output,
                        const std::string& input, i32 consumer = 0) {
            const auto& frame = frames[p.first];
            const auto& body = *frame.page;
            const auto& n = body.nodes.at(p.second);
            std::string name;
            if (body.variables.contains(p.second)) name = uses_[body.variables.at(p.second)].raw_name;
            if (body.calls.contains(p.second)) name = uses_[body.calls.at(p.second)].raw_name;
            Work work{p, consumer, input, kind};
            charge(1 + frame.calls.size());
            result.push_back({parent, kind, output, input, n.type, name, {body.package, p.second}, root, consumer, frame.calls});
            if (visited.insert(work).second) todo.emplace(work, result.size());
        };
        for (std::size_t i = 0; i < frames.size(); ++i) {
            if (frames[i].page != &page) continue;
            Point p{i, start.node};
            if (uses_[page.variables.at(start.node)].kind == BlueprintUseKind::Read) {
                for (auto consumer : uses[p]) push(0, p, "start", {}, {}, consumer);
            } else if (graphs[i].live.contains(start.node)) push(0, p, "start", {}, {});
        }
        while (!todo.empty()) {
            auto [work, parent] = todo.front();
            todo.pop();
            const auto [f, id] = work.point;
            const auto& frame = frames[f];
            const auto& body = *frame.page;
            const auto& node = body.nodes.at(id);
            auto& g = graphs[f];
            if (work.consumer && id != work.consumer) {
                auto& upstream = g.upstream[work.consumer];
                if (upstream.empty()) {
                    std::queue<i32> q;
                    upstream.insert(work.consumer);
                    q.push(work.consumer);
                    while (!q.empty()) {
                        auto x = q.front();
                        q.pop();
                        charge(1 + g.inputs[x].size());
                        for (auto prev : g.inputs[x])
                            if (!body.nodes.at(prev).executable && upstream.insert(prev).second) q.push(prev);
                    }
                }
                for (auto w : g.data[id]) {
                    if (!upstream.contains(w->to)) continue;
                    push(parent, {f, w->to}, "data", w->output, w->input, w->to == work.consumer ? 0 : work.consumer);
                }
                continue;
            }
            if (node.executable && !g.live.contains(id)) continue;
            for (auto r : reads[work.point])
                push(parent, {ids.at(r->calls), r->site.node}, "member", r->member.name, {}, r->consumer);

            if (node.type == "/Script/BlueprintGraph.K2Node_IfThenElse" && (g.exec[id].size() > 1 || node.open_exit)) {
                // A controlled node is unavoidable on one arm but avoidable from the branch.
                auto avoiding = [&](i32 skip) {
                    std::set<i32> seen;
                    std::queue<i32> q;
                    for (auto x : g.exits) if (x != skip) { seen.insert(x); q.push(x); }
                    while (!q.empty()) {
                        auto x = q.front();
                        q.pop();
                        charge(1 + g.reverse[x].size());
                        for (auto prev : g.reverse[x]) if (prev != skip && seen.insert(prev).second) q.push(prev);
                    }
                    return seen;
                };
                auto terminating = avoiding(0);
                std::set<i32> candidates;
                for (auto w : g.exec[id]) {
                    if (!terminating.contains(w->to)) continue;
                    std::queue<i32> q;
                    std::map<i32, i32> prev{{w->to, 0}};
                    q.push(w->to);
                    while (!q.empty()) {
                        auto x = q.front();
                        q.pop();
                        charge(1 + g.exec[x].size());
                        if (g.exits.contains(x)) {
                            for (; x; x = prev.at(x)) candidates.insert(x);
                            break;
                        }
                        for (auto e : g.exec[x]) if (prev.emplace(e->to, x).second) q.push(e->to);
                    }
                }
                for (auto x : candidates) {
                    if (x == id || !terminating.contains(x)) continue;
                    auto bypass = avoiding(x);
                    if (!bypass.contains(id)) continue;
                    for (auto w : g.exec[id]) if (terminating.contains(w->to) && !bypass.contains(w->to))
                        push(parent, {f, x}, "control", w->output, {});
                }
            }
            auto data = [&](std::size_t target, i32 from, const std::string& pin, const std::string& kind) {
                for (auto w : graphs[target].data[from]) {
                    if (!pin.empty() && w->output != pin) continue;
                    if (frames[target].page->nodes.at(w->to).executable && !graphs[target].live.contains(w->to)) continue;
                    push(parent, {target, w->to}, kind, w->output, w->input);
                }
            };
            if (children.contains(work.point)) {
                auto child = children.at(work.point);
                if (work.mode == "control" || work.mode == "invoke") {
                    for (auto x : graphs[child].live) if (x != graphs[child].entry)
                        push(parent, {child, x}, "invoke", {}, {});
                } else if (!work.pin.empty()) {
                    const auto& outputs = frames[child].page->nodes.at(graphs[child].entry).outputs;
                    if (node.inputs.contains(work.pin) && node.inputs.at(work.pin) == 1 &&
                        outputs.contains(work.pin) && outputs.at(work.pin) == 1)
                        data(child, graphs[child].entry, work.pin, "argument");
                }
            } else if (f && node.type == "/Script/BlueprintGraph.K2Node_FunctionResult") {
                auto calls = frame.calls;
                auto caller = calls.back();
                calls.pop_back();
                auto outer = ids.at(calls);
                const auto& outputs = frames[outer].page->nodes.at(caller.node).outputs;
                if (work.mode == "control" || work.mode == "invoke") data(outer, caller.node, {}, "return");
                else if (!work.pin.empty() && node.inputs.contains(work.pin) && node.inputs.at(work.pin) == 1 &&
                         outputs.contains(work.pin) && outputs.at(work.pin) == 1)
                    data(outer, caller.node, work.pin, "return");
            } else data(f, id, {}, "data");
        }
    }
    return result;
}
} // namespace vsl::ext::ue_asset
