#include "document_internal.hpp"
#include "metadata_projection.hpp"
#include "provider_internal.hpp"
#include "vsl/model/hash.hpp"
#include "vsl/sema/uid.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using namespace vsl;
using namespace vsl::abi;
using View = std::string_view;
using Names = std::set<std::string, std::less<>>;
using Document = std::shared_ptr<const vsl_document>;

View text(vsl_string value) { return {value.data, value.size}; }
View key(const vsl_bytes* value) {
    if (!value || !value->data || !value->size || value->size > PTRDIFF_MAX) return {};
    return {reinterpret_cast<const char*>(value->data), value->size};
}

struct Entity {
    std::string document, address;
    u64 hash;
};
struct Summary {
    Document original, projected;
    std::string package;
    std::map<std::string, Entity, std::less<>> entities;

    bool same(const Document& input, const Document& expanded, View name) const {
        if (name != package || !original->model->structural_equals(*input->model)) return false;
        return (!expanded && !projected) || (expanded && projected && projected->model->structural_equals(*expanded->model));
    }
    vsl_status build(const std::string& path) {
        const auto& model = *(projected ? projected : original)->model;
        HashTable hashes;
        for (const auto& item : sema::walk_entries(model)) {
            const auto& entry = model.entries.at(item.entry_id);
            bool tagged = false;
            for (u32 i = 0; i < entry.mounts_cnt; ++i) {
                const auto& mount = model.mounts.at(model.chld.at(entry.mounts_off + i));
                if (mount.is_ref || model.format_ref(mount.path) != "Uid") continue;
                if (tagged) return VSL_STATUS_CONFLICT;
                tagged = true;
            }
            if (!tagged) continue;
            auto uid = model.find_mount_string_field(item.entry_id, "Uid", "id");
            if (!uid || !valid_text(slice(*uid))) return VSL_STATUS_INVALID_DATA;
            if (hashes.entry_hashes.empty()) hashes = compute_hashes(model);
            auto address = model.package_ref ? item.canonical_path : package + item.canonical_path;
            Entity entity{path, std::move(address), hashes.entry_hashes.at(item.entry_id)};
            if (!entities.emplace(*uid, std::move(entity)).second) return VSL_STATUS_CONFLICT;
        }
        return VSL_STATUS_OK;
    }
};

struct File {
    std::shared_ptr<const Summary> summary;
    std::vector<std::pair<vsl_status, std::string>> bindings;
    Names metadata;
    std::vector<View> incoming, outgoing;
};
struct Revision {
    std::string id;
    std::vector<Revision*> parents, children;
    std::map<std::string, File, std::less<>> files;
    std::map<View, const Entity*, std::less<>> uids;
    vsl_history_stats stats{};

    vsl_status add_file(vsl_package* pkg, size_t i, const MetadataProjection& projection,
                        std::string& path, vsl_history_stats& stats) {
        vsl_package_source src{};
        vsl_document* raw{};
        if (auto s = package_api().at(pkg, i, &src, &raw)) return s;
        Document doc(raw, document_api().release);
        path = text(src.entry.path);
        auto& file = files[path];
        for (auto parent : parents) {
            auto old = parent->files.find(path);
            if (old == parent->files.end()) continue;
            const auto& previous = old->second.summary;
            if (!previous->same(doc, projection.expanded, text(src.package_name))) continue;
            file.summary = previous;
            ++stats.reused;
            break;
        }
        if (!file.summary) {
            auto summary = std::make_shared<Summary>();
            summary->original = std::move(doc);
            summary->projected = projection.expanded;
            summary->package = text(src.package_name);
            if (auto s = summary->build(path)) return s;
            file.summary = std::move(summary);
        }
        for (const auto& [uid, entity] : file.summary->entities)
            if (!uids.emplace(uid, &entity).second) return VSL_STATUS_CONFLICT;
        return VSL_STATUS_OK;
    }

    vsl_status build(vsl_package* pkg) {
        if (auto s = package_api().count(pkg, &stats.documents)) return s;
        std::vector<MetadataProjection> metadata(stats.documents);
        if (auto s = project_metadata(pkg, metadata)) return s;
        std::vector<std::string> paths(stats.documents);
        for (size_t i = 0; i < paths.size(); ++i)
            if (auto s = add_file(pkg, i, metadata[i], paths[i], stats)) return s;
        for (size_t i = 0; i < paths.size(); ++i) {
            for (auto j : metadata[i].dependencies) if (j != i) {
                files.at(paths[i]).metadata.insert(paths.at(j));
            }
        }
        const auto& api = link_api();
        vsl_links* raw{};
        if (auto s = api.scan(pkg, VSL_LINK_DEFAULT, &raw)) return s;
        std::unique_ptr<vsl_links, decltype(vsl_link_api::release)> links(raw, api.release);
        size_t n{};
        if (auto s = api.count(raw, &n, &stats.unresolved)) return s;
        for (size_t i = 0; i < n; ++i) {
            vsl_binding binding{};
            if (auto s = api.at(raw, i, &binding)) return s;
            const auto& from = paths.at(binding.source.input_index);
            std::string to;
            if (binding.target.entry) {
                to = paths.at(binding.target.input_index);
            }
            files.at(from).bindings.emplace_back(binding.status, std::move(to));
        }
        for (auto& [path, file] : files) {
            auto& edges = file.outgoing;
            for (const auto& name : file.metadata) edges.push_back(name);
            for (const auto& [status, to] : file.bindings)
                if (!status && !to.empty() && to != path) edges.push_back(to);
            std::sort(edges.begin(), edges.end());
            edges.erase(std::unique(edges.begin(), edges.end()), edges.end());
            for (auto to : edges) files.find(to)->second.incoming.push_back(path);
        }
        return VSL_STATUS_OK;
    }
};
}

struct vsl_history {
    std::map<std::string, std::unique_ptr<Revision>, std::less<>> records;
    const Revision* find(View id) const {
        auto it = records.find(id);
        return it == records.end() ? nullptr : it->second.get();
    }
};
struct vsl_impact {
    std::vector<std::pair<std::string, uint32_t>> entries;
};

namespace {
vsl_status VSL_CALL create(vsl_history** out) noexcept {
    return output(out, [&] { *out = new vsl_history; return VSL_STATUS_OK; });
}
void VSL_CALL drop(vsl_history* history) noexcept { delete history; }

vsl_status VSL_CALL ingest(vsl_history* h, const vsl_bytes* id, const vsl_bytes* parents, size_t n,
                           vsl_package* pkg, vsl_history_stats* stats) noexcept {
    if (stats) *stats = {};
    return guarded([&]() -> vsl_status {
        if (!h || key(id).empty() || !pkg || (n && !parents)) return VSL_STATUS_ARGUMENT;
        if (n > PTRDIFF_MAX / sizeof(*parents)) return VSL_STATUS_RANGE;
        if (h->find(key(id))) return VSL_STATUS_CONFLICT;
        auto record = std::make_unique<Revision>();
        record->id = key(id);
        std::set<View> seen;
        for (size_t i = 0; i < n; ++i) {
            auto p = key(parents + i);
            if (p.empty()) return VSL_STATUS_ARGUMENT;
            if (p == record->id || !seen.insert(p).second) return VSL_STATUS_CONFLICT;
            auto parent = h->records.find(p);
            if (parent == h->records.end()) return VSL_STATUS_NOT_FOUND;
            record->parents.push_back(parent->second.get());
        }
        if (auto s = record->build(pkg)) return s;
        for (auto p : record->parents) {
            auto& children = p->children;
            if (children.size() < children.capacity()) continue;
            const auto size = children.size();
            if (size == children.max_size()) return VSL_STATUS_RANGE;
            children.reserve(size + std::min(size + 1, children.max_size() - size));
        }
        auto* saved = record.get();
        h->records.emplace(saved->id, std::move(record));
        for (auto p : saved->parents) p->children.push_back(saved);
        if (stats) *stats = saved->stats;
        return VSL_STATUS_OK;
    });
}

vsl_status VSL_CALL relative(const vsl_history* h, const vsl_bytes* id, uint32_t direction,
                             size_t i, vsl_bytes* out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = {};
    if (!h || key(id).empty() || (direction != VSL_HISTORY_PARENTS && direction != VSL_HISTORY_CHILDREN))
        return VSL_STATUS_ARGUMENT;
    auto* record = h->find(key(id));
    if (!record) return VSL_STATUS_NOT_FOUND;
    const auto& list = direction == VSL_HISTORY_PARENTS ? record->parents : record->children;
    if (i >= list.size()) return VSL_STATUS_RANGE;
    *out = bytes(list[i]->id);
    return VSL_STATUS_OK;
}

vsl_status VSL_CALL stats(const vsl_history* h, const vsl_bytes* id, vsl_history_stats* out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = {};
    if (!h || key(id).empty()) return VSL_STATUS_ARGUMENT;
    const auto* rev = h->find(key(id));
    if (!rev) return VSL_STATUS_NOT_FOUND;
    *out = rev->stats;
    return VSL_STATUS_OK;
}

vsl_status VSL_CALL neighbor(const vsl_history* h, const vsl_bytes* id, const vsl_string* document,
                            uint32_t direction, size_t index, vsl_string* out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = {};
    if (!h || key(id).empty() || !document || !valid_text(*document) ||
        (direction != VSL_HISTORY_DEPENDENCIES && direction != VSL_HISTORY_DEPENDENTS)) return VSL_STATUS_ARGUMENT;
    auto* rev = h->find(key(id));
    if (!rev) return VSL_STATUS_NOT_FOUND;
    auto it = rev->files.find(text(*document));
    if (it == rev->files.end()) return VSL_STATUS_NOT_FOUND;
    const auto& f = it->second;
    const auto& edges = direction == VSL_HISTORY_DEPENDENCIES ? f.outgoing : f.incoming;
    if (index >= edges.size()) return VSL_STATUS_RANGE;
    *out = slice(edges[index]);
    return VSL_STATUS_OK;
}

vsl_status VSL_CALL lookup(const vsl_history* h, const vsl_bytes* id, const vsl_string* uid,
                           vsl_history_entity* out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = {};
    if (!h || key(id).empty() || !uid || !valid_text(*uid)) return VSL_STATUS_ARGUMENT;
    auto* record = h->find(key(id));
    if (!record) return VSL_STATUS_NOT_FOUND;
    auto pos = record->uids.find(text(*uid));
    if (pos == record->uids.end()) return VSL_STATUS_NOT_FOUND;
    const auto& e = *pos->second;
    *out = {slice(e.document), slice(e.address), e.hash};
    return VSL_STATUS_OK;
}

vsl_status VSL_CALL change(const vsl_history* h, const vsl_bytes* before, const vsl_bytes* after,
                           const vsl_string* uid, uint32_t* flags) noexcept {
    if (!flags) return VSL_STATUS_ARGUMENT;
    *flags = 0;
    if (!h || key(before).empty() || key(after).empty() || !uid || !valid_text(*uid)) return VSL_STATUS_ARGUMENT;
    auto* a = h->find(key(before));
    auto* b = h->find(key(after));
    if (!a || !b) return VSL_STATUS_NOT_FOUND;
    auto x = a->uids.find(text(*uid)), y = b->uids.find(text(*uid));
    if (x == a->uids.end() && y == b->uids.end()) return VSL_STATUS_NOT_FOUND;
    if (x == a->uids.end()) *flags = VSL_CHANGE_ADDED;
    else if (y == b->uids.end()) *flags = VSL_CHANGE_REMOVED;
    else {
        if (x->second->document != y->second->document || x->second->address != y->second->address)
            *flags |= VSL_CHANGE_MOVED;
        if (x->second->hash != y->second->hash) *flags |= VSL_CHANGE_MODIFIED;
    }
    return VSL_STATUS_OK;
}

vsl_status VSL_CALL compare(const vsl_history* h, const vsl_bytes* before, const vsl_bytes* after,
                            vsl_impact** out) noexcept {
    return output(out, [&]() -> vsl_status {
        if (!h || key(before).empty() || key(after).empty()) return VSL_STATUS_ARGUMENT;
        auto* a = h->find(key(before));
        auto* b = h->find(key(after));
        if (!a || !b) return VSL_STATUS_NOT_FOUND;
        std::map<std::string, uint32_t> changes;
        for (const auto& [path, old] : a->files) {
            auto it = b->files.find(path);
            if (it == b->files.end()) { changes[path] = VSL_CHANGE_REMOVED; continue; }
            const auto& current = it->second;
            const auto& s = *current.summary;
            if (current.summary != old.summary && (s.package != old.summary->package ||
                !s.original->model->structural_equals(*old.summary->original->model)))
                changes[path] = VSL_CHANGE_MODIFIED;
            if (old.bindings != current.bindings || old.metadata != current.metadata)
                changes[path] |= VSL_CHANGE_REBOUND;
        }
        for (const auto& [path, file] : b->files) if (!a->files.contains(path)) changes[path] = VSL_CHANGE_ADDED;
        std::vector<View> queue;
        for (const auto& [path, flags] : changes) queue.push_back(path);
        for (size_t i = 0; i < queue.size(); ++i) {
            for (auto* rev : {a, b}) {
                auto it = rev->files.find(queue[i]);
                if (it == rev->files.end()) continue;
                for (auto dependent : it->second.incoming) {
                    auto [pos, added] = changes.emplace(dependent, VSL_CHANGE_DEPENDENT);
                    if (added) queue.push_back(pos->first);
                }
            }
        }
        auto result = std::make_unique<vsl_impact>();
        result->entries.assign(changes.begin(), changes.end());
        *out = result.release();
        return VSL_STATUS_OK;
    });
}
void VSL_CALL impact_drop(vsl_impact* impact) noexcept { delete impact; }
vsl_status VSL_CALL count(const vsl_impact* impact, size_t* out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = impact ? impact->entries.size() : 0;
    return impact ? VSL_STATUS_OK : VSL_STATUS_ARGUMENT;
}
vsl_status VSL_CALL at(const vsl_impact* impact, size_t i, vsl_impact_entry* out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = {};
    if (!impact) return VSL_STATUS_ARGUMENT;
    if (i >= impact->entries.size()) return VSL_STATUS_RANGE;
    const auto& [path, flags] = impact->entries[i];
    *out = {slice(path), flags};
    return VSL_STATUS_OK;
}
}

const vsl_temporal_api& vsl::abi::temporal_api() noexcept {
    static constexpr vsl_temporal_api table = {
        {sizeof(table), VSL_API_MAJOR, VSL_API_MINOR, VSL_MODULE_TEMPORAL},
        create, drop, ingest, relative, lookup, change, compare, impact_drop, count, at, neighbor, stats
    };
    return table;
}
