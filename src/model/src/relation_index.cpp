#include "vsl/model/relation_index.hpp"

#include <algorithm>
#include <queue>
#include <set>
#include <unordered_set>

namespace vsl {

namespace {

bool is_dependency_role(RefRole role) {
    return role == RefRole::Type || role == RefRole::Value || role == RefRole::Eval ||
           role == RefRole::Target;
}

std::string build_path(const std::unordered_map<u32, std::string>& by_id,
                       const Model::ScopeEntry& se, const Model& m) {
    std::string seg = m.scope_name(se);
    if (se.parent_id == kNullId) return seg;
    auto it = by_id.find(se.parent_id);
    if (it == by_id.end() || it->second.empty()) return seg;
    return it->second + "." + seg;
}

std::string resolve_target(const Model& m, u32 ref_id, std::string_view from_path,
                           const std::unordered_map<std::string, u32>& path_to_id,
                           std::string_view pkg_prefix) {
    std::string raw = m.format_ref(ref_id);
    if (raw.empty()) return {};
    if (path_to_id.contains(raw)) return raw;

    std::string normalized = raw;
    if (!pkg_prefix.empty() && normalized.starts_with(pkg_prefix)) {
        std::string_view rest(normalized);
        rest.remove_prefix(pkg_prefix.size());
        if (!rest.empty() && (rest.front() == '.' || rest.front() == '/')) rest.remove_prefix(1);
        std::string stripped(rest);
        if (path_to_id.contains(stripped)) return stripped;
    }

    std::string_view scope = from_path;
    while (!scope.empty()) {
        std::string candidate(scope);
        candidate.push_back('.');
        candidate.append(normalized);
        if (path_to_id.contains(candidate)) return candidate;
        auto pos = scope.rfind('.');
        if (pos == std::string_view::npos) break;
        scope = scope.substr(0, pos);
    }
    return normalized;
}

void add_unique(std::vector<std::string>& vec, const std::string& val) {
    if (std::find(vec.begin(), vec.end(), val) == vec.end()) vec.push_back(val);
}

}  // namespace

RelationIndex RelationIndex::build(const Model& m) {
    RelationIndex idx;
    const auto scopes = m.scope_entries();
    std::unordered_map<u32, std::string> by_id;
    std::string pkg_prefix;
    if (m.package_ref != kNullId) pkg_prefix = m.format_ref(m.package_ref);

    for (const auto& se : scopes) {
        std::string path = build_path(by_id, se, m);
        by_id.emplace(se.entry_id, path);
        if (path.empty()) continue;
        if (!idx.path_to_id_.contains(path)) {
            u32 id = static_cast<u32>(idx.paths_.size());
            idx.paths_.push_back(path);
            idx.path_to_id_.emplace(path, id);
            idx.out_.emplace_back();
            idx.in_.emplace_back();
        }
    }

    for (const auto& se : scopes) {
        auto from_it = by_id.find(se.entry_id);
        if (from_it == by_id.end() || from_it->second.empty()) continue;
        const std::string& from = from_it->second;
        auto id_it = idx.path_to_id_.find(from);
        if (id_it == idx.path_to_id_.end()) continue;
        const u32 from_id = id_it->second;

        const auto& e = m.entries[se.entry_id];
        for (u32 mid : m.expanded_mounts(e.mounts_off, e.mounts_cnt)) {
            const auto& mt = m.mounts[mid];
            std::string tag = mt.path == kNullId ? "" : m.format_ref(mt.path);
            if (!tag.empty()) add_unique(idx.meta_index_[tag], from);
        }

        for (const auto& ref : m.entry_references(se.entry_id)) {
            if (!is_dependency_role(ref.role)) continue;
            std::string to = resolve_target(m, ref.ref_id, from, idx.path_to_id_, pkg_prefix);
            if (to.empty() || to == from) continue;
            RelationEdge edge{from, to, ref.role};
            idx.out_[from_id].push_back(edge);
            auto to_it = idx.path_to_id_.find(to);
            if (to_it != idx.path_to_id_.end()) {
                idx.in_[to_it->second].push_back(edge);
            }
        }
    }

    return idx;
}

bool RelationIndex::has_path(std::string_view path) const {
    return path_to_id_.contains(std::string(path));
}

std::vector<std::string> RelationIndex::all_paths() const {
    return paths_;
}

std::vector<RelationEdge> RelationIndex::outgoing(std::string_view path) const {
    auto it = path_to_id_.find(std::string(path));
    return it == path_to_id_.end() ? std::vector<RelationEdge>{} : out_[it->second];
}

std::vector<RelationEdge> RelationIndex::incoming(std::string_view path) const {
    auto it = path_to_id_.find(std::string(path));
    return it == path_to_id_.end() ? std::vector<RelationEdge>{} : in_[it->second];
}

std::vector<std::string> RelationIndex::find_by_meta(std::string_view tag) const {
    auto it = meta_index_.find(std::string(tag));
    return it == meta_index_.end() ? std::vector<std::string>{} : it->second;
}

std::vector<std::string> RelationIndex::closure(std::string_view path, bool reverse) const {
    auto start_it = path_to_id_.find(std::string(path));
    if (start_it == path_to_id_.end()) return {};

    std::unordered_set<std::string> visited;
    std::queue<std::string> q;
    visited.insert(std::string(path));
    q.push(std::string(path));

    std::vector<std::string> result;
    while (!q.empty()) {
        std::string cur = std::move(q.front());
        q.pop();
        auto cur_it = path_to_id_.find(cur);
        if (cur_it == path_to_id_.end()) continue;
        const auto& edges = reverse ? in_[cur_it->second] : out_[cur_it->second];
        for (const auto& edge : edges) {
            const std::string& next = reverse ? edge.from : edge.to;
            if (visited.insert(next).second) {
                result.push_back(next);
                if (path_to_id_.contains(next)) q.push(next);
            }
        }
    }
    return result;
}

std::vector<std::string> RelationIndex::dependency_closure(std::string_view path) const {
    return closure(path, false);
}

std::vector<std::string> RelationIndex::reverse_closure(std::string_view path) const {
    return closure(path, true);
}

std::vector<std::vector<std::string>> RelationIndex::find_cycles() const {
    const u32 n = static_cast<u32>(paths_.size());
    std::vector<u8> state(n, 0);
    std::vector<u32> stack;
    std::set<std::vector<std::string>> unique_cycles;

    auto dfs = [&](auto&& self, u32 u) -> void {
        state[u] = 1;
        stack.push_back(u);
        for (const auto& edge : out_[u]) {
            auto it = path_to_id_.find(edge.to);
            if (it == path_to_id_.end()) continue;
            u32 v = it->second;
            if (state[v] == 0) {
                self(self, v);
            } else if (state[v] == 1) {
                auto pos = std::find(stack.begin(), stack.end(), v);
                if (pos != stack.end()) {
                    std::vector<std::string> cycle;
                    for (auto i = pos; i != stack.end(); ++i) cycle.push_back(paths_[*i]);
                    auto min_it = std::min_element(cycle.begin(), cycle.end());
                    std::rotate(cycle.begin(), min_it, cycle.end());
                    unique_cycles.insert(std::move(cycle));
                }
            }
        }
        stack.pop_back();
        state[u] = 2;
    };

    for (u32 i = 0; i < n; ++i) {
        if (state[i] == 0) dfs(dfs, i);
    }
    return {unique_cycles.begin(), unique_cycles.end()};
}

}  // namespace vsl
