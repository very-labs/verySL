#include "closure.hpp"

#include "vsl/refactor/workspace_resolve.hpp"
#include "vsl/sema/uid.hpp"

#include <set>
#include <stdexcept>
#include <utility>

namespace vsl::bake {
namespace {

using Dependencies = std::map<std::string, std::set<std::string>>;
using Target = refactor::WorkspaceResolver::Target;
using Evaluations = std::map<u32, Target>;  // Eval ref id -> resolved declaration

std::vector<std::string> order_documents(const Dependencies& dependencies) {
    std::map<std::string, size_t> pending;
    std::map<std::string, std::vector<std::string>> users;
    std::set<std::string> ready;
    for (const auto& [name, deps] : dependencies) {
        pending[name] = deps.size();
        if (deps.empty()) ready.insert(name);
        for (const auto& dep : deps) users[dep].push_back(name);
    }
    std::vector<std::string> order;
    while (!ready.empty()) {
        const auto& name = order.emplace_back(*ready.begin());
        ready.erase(ready.begin());
        for (const auto& user : users[name])
            if (--pending.at(user) == 0) ready.insert(user);
    }
    if (order.size() != dependencies.size()) {
        // Follow only pending edges to report an actual cycle, not a blocked user.
        for (const auto& [name, count] : pending) {
            if (!count) continue;
            std::map<std::string, size_t> seen;
            std::string chain, next = name;
            while (seen.emplace(next, chain.size()).second) {
                chain += next + " -> ";
                for (const auto& dep : dependencies.at(next)) {
                    if (pending.at(dep)) { next = dep; break; }
                }
            }
            throw std::runtime_error("dependency cycle: " + chain.substr(seen.at(next)) + next);
        }
    }
    return order;
}

// Preserve graph links and rule templates. Never transplant an arena id from
// another model, or a relative reference into a different lexical scope.
void fold_scalar(Model& m, u32 dst, const Model& source, u32 src) {
    if (!src) return;
    auto value = source.values[src];
    switch (value.kind) {
        case ValueKind::Int: case ValueKind::Float: case ValueKind::NaN:
        case ValueKind::Inf: case ValueKind::NegInf: break;
        case ValueKind::String: {
            const auto text = source.str(static_cast<u32>(value.payload));
            if (text.find("${") != std::string_view::npos) return;
            if (&source != &m) value.payload = m.intern_string(text);
            break;
        }
        case ValueKind::Ref: {
            const auto id = static_cast<u32>(value.payload);
            const auto name = source.format_ref(id);
            if (name != "true" && name != "false") return;
            if (&source != &m) value.payload = m.clone_ref_from(source, id);
            break;
        }
        default: return;
    }
    value.span = m.values[dst].span;
    m.values[dst] = value;
}

void fold_document(const std::string& name, refactor::RefactorWorkspace& ws,
                   const refactor::WorkspaceResolver& index, const Evaluations& evals) {
    auto& m = *ws.mutable_document(name);
    // Other documents are already folded. Within a file a forward chain can be
    // arbitrarily long, so unwind it iteratively and memoize finished sites.
    enum State { New, Visiting, Done };
    std::vector<State> state(m.values.size(), New);
    std::vector<u32> chain;
    for (u32 start = 1; start < m.values.size(); ++start) {
        u32 id = start;
        while (id && m.values[id].kind == ValueKind::Eval && state[id] != Done) {
            const auto ref = static_cast<u32>(m.values[id].payload);
            const auto& target = evals.at(ref);
            if (state[id] == Visiting)
                throw std::runtime_error(name + ": evaluation cycle at " + target.path);
            state[id] = Visiting;
            chain.push_back(id);
            const auto& source = *ws.find_document(target.doc);
            const u32 entry = index.resolver_for(target.doc)->by_path().at(target.path);
            id = source.value_of_entry(entry);
            if (target.doc != name) {
                fold_scalar(m, chain.back(), source, id);
                id = chain.back();
                state[id] = Done;
                chain.pop_back();
                break;
            }
        }
        while (!chain.empty()) {
            fold_scalar(m, chain.back(), m, id);
            id = chain.back();
            state[id] = Done;
            chain.pop_back();
        }
    }
}

}  // namespace

std::vector<std::string> resolve_project(Documents& docs) {
    refactor::RefactorWorkspace ws;
    std::map<std::string, std::string> packages;
    for (const auto& [name, doc] : docs) {
        if (doc.model.package_ref) {
            const auto package = doc.model.format_ref(doc.model.package_ref);
            const auto [it, inserted] = packages.emplace(package, name);
            if (!inserted) throw std::runtime_error("duplicate package " + package + ": " +
                                                    it->second + ", " + name);
        }
        // Expand shared values so the same Eval can resolve differently in two scopes.
        ws.add_document(name, doc.model.compact());
    }
    const refactor::WorkspaceResolver index(ws);
    Dependencies dependencies;
    std::map<std::string, Evaluations> evaluations;
    for (const auto& name : index.documents()) {
        const auto& m = *ws.find_document(name);
        auto& deps = dependencies[name];
        for (const auto& provider : docs.at(name).dependencies) deps.insert(provider);
        for (const auto& u : m.usings) {
            const auto package = m.format_ref(u.ref);
            const auto it = packages.find(package);
            if (it == packages.end()) throw std::runtime_error(name + ": missing package " + package);
            deps.insert(it->second);
        }
        auto collect = [&](u32 id, const std::string& path) {
            for (const auto& site : m.entry_references(id)) {
                const bool eval = site.role == RefRole::Eval;
                if (!eval && m.refs[site.ref_id].scope != RefScope::Abs) continue;
                Target target;
                if (!index.resolve(name, path, site.ref_id, target) ||
                    (eval && !index.has(target.doc, target.path))) {
                    throw std::runtime_error(name + ": unresolved reference " +
                                             m.format_ref(site.ref_id) + " at " + path);
                }
                if (target.doc != name) deps.insert(target.doc);
                if (eval) evaluations[name].emplace(site.ref_id, std::move(target));
            }
        };
        collect(kNullId, index.package_of(name) + "/");
        for (const auto& entry : sema::walk_entries(m)) collect(entry.entry_id, entry.canonical_path);
    }
    auto order = order_documents(dependencies);
    for (const auto& name : order)
        if (auto it = evaluations.find(name); it != evaluations.end())
            fold_document(name, ws, index, it->second);
    for (auto& [name, doc] : docs) {
        auto& deps = dependencies.at(name);
        doc.dependencies.assign(deps.begin(), deps.end());
        doc.model = std::move(*ws.mutable_document(name));
    }
    return order;
}

}  // namespace vsl::bake
