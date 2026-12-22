#include "document_internal.hpp"
#include "metadata_projection.hpp"
#include "provider_internal.hpp"
#include "vsl/model/validate.hpp"
#include <vsl/vsl_package_metadata.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {
using namespace vsl::abi;
using vsl::Model;
using vsl::u32;
using Diagnostic = vsl_package_metadata_diagnostic;
using Key = std::pair<size_t, u32>;
using Document = std::unique_ptr<vsl_document, decltype(vsl_document_api::release)>;
constexpr Diagnostic clear{SIZE_MAX, 0, UINT32_MAX, SIZE_MAX, 0};
constexpr u32 depth_limit = 128;
constexpr u32 visit_limit = 1u << 20;

vsl_status locate(const vsl_package* pkg, size_t index, const Model& model, u32 path, vsl_package_hit& hit) {
    const auto& ref = model.refs.at(path);
    if (ref.scope == vsl::RefScope::None && ref.parts_cnt == 1) {
        const auto name = model.format_ref(path);
        const auto key = slice(name);
        return package_api().resolve(pkg, index, VSL_PACKAGE_METADATA, &key, nullptr, 0, &hit);
    }
    if (ref.scope != vsl::RefScope::Abs || ref.parts_cnt < 2) return VSL_STATUS_NOT_FOUND;
    std::string prefix, leaf;
    for (u32 i = 0; i < ref.parts_cnt; ++i) {
        const auto& part = model.parts.at(model.chld.at(ref.parts_off + i));
        if (part.ordinal != vsl::kNoOrdinal) return VSL_STATUS_INVALID_DATA;
        if (i + 1 == ref.parts_cnt) {
            if (part.sep != vsl::PartSep::Slash) return VSL_STATUS_NOT_FOUND;
            leaf = model.format_part(part);
        } else {
            prefix += !i || part.sep == vsl::PartSep::Slash ? '/' : '.';
            prefix += model.format_part(part);
        }
    }
    const auto group = slice(prefix), key = slice(leaf);
    return package_api().find(pkg, &group, VSL_PACKAGE_METADATA, &key, nullptr, 0, &hit);
}

struct Cost {
    u32 depth = 0;
    u32 visits = 0;
};

struct Graph {
    const vsl_package* package;
    Diagnostic& diag;
    std::vector<Document> docs;
    std::map<Key, Cost> declarations;
    std::map<Key, Key> targets;

    Graph(const vsl_package* p, Diagnostic& d) : package(p), diag(d) {}
    const Model& source(size_t i) const { return *docs.at(i)->model; }

    vsl_status check(size_t index, u32 entry, u32 off, u32 count, u32 depth, Cost& total) {
        const auto& m = source(index);
        for (u32 i = 0; i < count; ++i) {
            const auto id = m.chld.at(off + i);
            const auto& mount = m.mounts.at(id);
            const Diagnostic here{index, entry, i, SIZE_MAX, 0};
            diag = here;
            if (++total.visits > visit_limit) return VSL_STATUS_RANGE;
            if (!mount.is_ref) continue;
            vsl_package_hit hit{};
            if (auto s = locate(package, index, m, mount.path, hit)) return s;
            diag.target_index = hit.input_index;
            diag.declaration = hit.entry;
            const auto edge = diag;
            const Key target{hit.input_index, hit.entry};
            targets.emplace(Key{index, id}, target);
            auto [it, inserted] = declarations.try_emplace(target);
            auto& cost = it->second;
            if (!inserted && !cost.depth) return VSL_STATUS_CONFLICT;
            if (depth == depth_limit) return VSL_STATUS_RANGE;
            if (inserted) {
                const auto& decl = source(hit.input_index).entries.at(hit.entry);
                Cost nested{};
                if (auto s = check(hit.input_index, hit.entry, decl.mounts_off, decl.mounts_cnt, depth + 1, nested))
                    return s;
                cost = {nested.depth + 1, nested.visits};
                diag = edge;
            }
            if (depth + cost.depth > depth_limit || cost.visits > visit_limit - total.visits) return VSL_STATUS_RANGE;
            total.visits += cost.visits;
            total.depth = std::max(total.depth, cost.depth);
        }
        return VSL_STATUS_OK;
    }

    vsl_status validate_all(size_t count) {
        docs.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            vsl_package_source info{};
            vsl_document* doc{};
            if (auto s = package_api().at(package, i, &info, &doc)) return s;
            docs.emplace_back(doc, document_api().release);
            if (!doc->model) return VSL_STATUS_UNSUPPORTED;
        }
        for (size_t i = 0; i < count; ++i) {
            const auto& m = source(i);
            for (auto id : m.metadata_decls) {
                auto [it, inserted] = declarations.try_emplace(Key{i, id});
                if (!inserted) continue;
                const auto& decl = m.entries.at(id);
                Cost cost{};
                if (auto s = check(i, id, decl.mounts_off, decl.mounts_cnt, 1, cost)) return s;
                it->second = {cost.depth + 1, cost.visits};
            }
            Cost total{};
            if (auto s = check(i, 0, m.package_mounts_off, m.package_mounts_cnt, 0, total)) return s;
            for (const auto& use : m.usings)
                if (auto s = check(i, 0, use.mounts_off, use.mounts_cnt, 0, total)) return s;
            for (u32 id = 1; id < m.entries.size(); ++id) {
                const auto& e = m.entries[id];
                if (!e.mounts_cnt || declarations.contains({i, id})) continue;
                if (auto s = check(i, id, e.mounts_off, e.mounts_cnt, 0, total)) return s;
            }
        }
        diag = clear;
        return VSL_STATUS_OK;
    }

    vsl_status materialize(const vsl_context& ctx, size_t index, vsl_document** out) {
        const auto& original = source(index);
        Model m = original;
        m.metadata_decls.clear();
        m.source.clear();
        std::vector<Key> pending;
        std::vector<u32> mounts;
        const auto append = [&](size_t doc, u32 off, u32 count) {
            const auto& ids = source(doc).chld;
            while (count) pending.emplace_back(doc, ids.at(off + --count));
        };
        const auto expand = [&](u32 entry, u32 off, u32 count) -> vsl_status {
            if (!count) return VSL_STATUS_OK;
            append(index, off, count);
            mounts.clear();
            while (!pending.empty()) {
                auto [doc, id] = pending.back();
                pending.pop_back();
                const auto& src = source(doc);
                if (src.mounts.at(id).is_ref) {
                    auto [next, decl] = targets.at({doc, id});
                    const auto& e = source(next).entries.at(decl);
                    append(next, e.mounts_off, e.mounts_cnt);
                } else {
                    mounts.push_back(m.clone_mount_from(src, id));
                    if (m.chld.size() - original.chld.size() > (1u << 23) ||
                        m.entries.size() - original.entries.size() > visit_limit) {
                        diag = {index, entry, UINT32_MAX, doc, 0};
                        return VSL_STATUS_RANGE;
                    }
                }
            }
            return VSL_STATUS_OK;
        };
        const auto rewrite = [&](u32 entry, u32 off, u32 count, u32& dst, u32& size) {
            if (auto s = expand(entry, off, count)) return s;
            if (count) {
                const auto [begin, n] = m.push_chld(mounts);
                dst = begin;
                size = n;
            }
            return vsl_status{VSL_STATUS_OK};
        };
        if (auto s = rewrite(0, original.package_mounts_off, original.package_mounts_cnt,
                             m.package_mounts_off, m.package_mounts_cnt)) return s;
        for (auto& use : m.usings)
            if (auto s = rewrite(0, use.mounts_off, use.mounts_cnt, use.mounts_off, use.mounts_cnt)) return s;
        for (u32 id = 1; id < original.entries.size(); ++id) {
            const auto& e = original.entries[id];
            if (!e.mounts_cnt || declarations.contains({index, id})) continue;
            if (auto s = expand(id, e.mounts_off, e.mounts_cnt)) return s;
            auto [off, count] = m.push_chld(mounts);
            m.entries[id].mounts_off = off;
            m.entries[id].mounts_cnt = count;
        }
        auto compact = m.compact();
        if (!vsl::validate(compact).ok) return VSL_STATUS_INVALID_DATA;
        for (const auto& mount : compact.mounts) if (mount.is_ref) return VSL_STATUS_INVALID_DATA;
        return publish(ctx, std::move(compact), out);
    }
};

vsl_status VSL_CALL validate_all(const vsl_package* pkg, Diagnostic* diagnostic) noexcept {
    Diagnostic diag = clear;
    auto status = guarded([&]() -> vsl_status {
        size_t count{};
        if (auto s = package_api().count(pkg, &count)) return s;
        return Graph(pkg, diag).validate_all(count);
    });
    if (diagnostic) *diagnostic = diag;
    return status;
}

vsl_status VSL_CALL expand(const vsl_context* ctx, const vsl_package* pkg, size_t index,
                           vsl_document** out, Diagnostic* diagnostic) noexcept {
    Diagnostic diag = clear;
    auto status = output(out, [&]() -> vsl_status {
        if (!ctx) return VSL_STATUS_ARGUMENT;
        size_t count{};
        if (auto s = package_api().count(pkg, &count)) return s;
        if (index >= count) return VSL_STATUS_RANGE;
        Graph graph(pkg, diag);
        if (auto s = graph.validate_all(count)) return s;
        return graph.materialize(*ctx, index, out);
    });
    if (diagnostic) *diagnostic = diag;
    return status;
}
}

namespace vsl::abi {
vsl_status project_metadata(const vsl_package* pkg, std::vector<MetadataProjection>& result) {
    Diagnostic diag = clear;
    Graph graph(pkg, diag);
    if (auto s = graph.validate_all(result.size())) return s;
    for (const auto& [from, to] : graph.targets) result.at(from.first).dependencies.insert(to.first);
    vsl_context ctx{};
    ctx.flags = 0;
    for (size_t i = 0; i < result.size(); ++i) {
        if (result[i].dependencies.empty()) continue;
        vsl_document* expanded{};
        if (auto s = graph.materialize(ctx, i, &expanded)) return s;
        result[i].expanded.reset(expanded, document_api().release);
    }
    return VSL_STATUS_OK;
}

const vsl_package_metadata_api& package_metadata_api() noexcept {
    static constexpr vsl_package_metadata_api table = {
        {sizeof(table), VSL_API_MAJOR, VSL_API_MINOR, VSL_MODULE_PACKAGE_METADATA}, validate_all, expand
    };
    return table;
}
}
