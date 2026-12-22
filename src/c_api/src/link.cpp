#include "document_internal.hpp"
#include "provider_internal.hpp"
#include "vsl/text/parser.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using namespace vsl;
using namespace vsl::abi;
constexpr vsl_package_hit none{SIZE_MAX, 0};
struct Binding {
    vsl_binding row{};
    std::string name;
};
struct Node {
    size_t parent = SIZE_MAX;
    vsl_package_hit hit = none;
    bool list = false;
    bool scalar = false;
    bool declared = false;
    std::map<std::string, size_t, std::less<>> children;
};
struct Input {
    const Model* model{};
    size_t space{};
    std::vector<size_t> nodes;
    std::vector<Model::ScopeEntry> entries;
};
uint32_t role_of(RefRole role) {
    switch (role) {
        case RefRole::Value: return VSL_LINK_VALUE;
        case RefRole::Eval: return VSL_LINK_EVAL;
        case RefRole::Target: return VSL_LINK_TARGET;
        case RefRole::Type: return VSL_LINK_TYPE;
        default: return 0;
    }
}
}

struct vsl_links {
    vsl_package* package{};
    size_t errors{};
    std::vector<Binding> rows;
    ~vsl_links() { package_api().release(package); }
};

namespace {
struct Index {
    std::vector<Node> tree{Node{}};
    std::map<std::string, size_t, std::less<>> spaces;
    std::vector<Input> inputs;

    size_t insert(size_t parent, std::string name) {
        const auto next = tree.size();
        auto [it, added] = tree[parent].children.emplace(std::move(name), next);
        if (!added) return it->second;
        tree.emplace_back().parent = parent;
        return next;
    }

    vsl_status add(vsl_package* pkg, size_t i) {
        vsl_document* document{};
        vsl_package_source src{};
        if (auto s = package_api().at(pkg, i, &src, &document)) return s;
        std::unique_ptr<vsl_document, decltype(vsl_document_api::release)> lease(document, document_api().release);
        if (!document->model) return VSL_STATUS_UNSUPPORTED;
        auto& input = inputs[i];
        input.model = &*document->model;
        lease.reset();
        const auto& m = *input.model;
        auto [it, added] = spaces.try_emplace(std::string(src.package_name.data, src.package_name.size), 0);
        if (added) {
            auto parsed = text::parse_text("package " + it->first + "\n");
            const auto& p = parsed.model;
            if (!p.package_ref || parsed.diags.has_errors()) return VSL_STATUS_INVALID_DATA;
            const auto& ref = p.refs.at(p.package_ref);
            for (u32 k = 0; k < ref.parts_cnt; ++k) {
                auto node = insert(it->second, p.format_part(p.parts.at(p.chld.at(ref.parts_off + k))));
                if (tree[node].hit.entry) return VSL_STATUS_CONFLICT;
                it->second = node;
            }
            if (tree[it->second].declared) return VSL_STATUS_CONFLICT;
            tree[it->second].declared = true;
        }
        input.space = it->second;
        input.nodes.resize(m.entries.size(), SIZE_MAX);
        input.nodes[0] = input.space;
        input.entries = m.scope_entries();
        for (auto item : input.entries) {
            auto parent = input.nodes.at(item.parent_id);
            auto name = m.scope_name(item);
            auto next = tree.size();
            auto id = insert(parent, std::move(name));
            if (id != next) return VSL_STATUS_CONFLICT;
            input.nodes.at(item.entry_id) = id;
            auto& node = tree[id];
            node.hit = {i, item.entry_id};
            auto body = m.body_container_of(item.entry_id);
            node.scalar = !body;
            node.list = body && m.containers.at(body).kind == ContainerKind::Bracket;
        }
        return VSL_STATUS_OK;
    }

    vsl_status bind(const vsl_package* pkg, const Model& m, const RefRec& r, size_t scope, vsl_binding& row) const {
        if (!r.parts_cnt) return VSL_STATUS_INVALID_DATA;
        const auto& input = inputs[row.source.input_index];
        const bool bare = r.scope == RefScope::None;
        const bool search = bare || r.scope == RefScope::Outer;
        switch (r.scope) {
            case RefScope::Abs: scope = 0; break;
            case RefScope::RelSelf: scope = input.space; break;
            case RefScope::Outer: scope = tree[scope].parent; break;
            case RefScope::RelParent:
                for (u32 n = 0; n < r.up_levels && scope != SIZE_MAX; ++n) scope = tree[scope].parent;
                break;
            default: break;
        }
        if (scope == SIZE_MAX) return VSL_STATUS_RANGE;
        for (u32 k = 0; k < r.parts_cnt; ++k) {
            const auto& part = m.parts.at(m.chld.at(r.parts_off + k));
            auto name = m.format_part(part);
            const bool ordinal = part.ordinal != kNoOrdinal;
            for (;;) {
                const auto& node = tree[scope];
                auto pos = node.children.find(name);
                if (!k && bare && !ordinal && scope == input.space &&
                    (pos == node.children.end() || !tree[pos->second].hit.entry)) {
                    auto key = slice(name);
                    vsl_package_hit hit{};
                    auto s = package_api().resolve(pkg, row.source.input_index, VSL_PACKAGE_ROOT,
                                                   &key, nullptr, 0, &hit);
                    if (!s) {
                        scope = inputs.at(hit.input_index).nodes.at(hit.entry);
                        break;
                    }
                    if (s != VSL_STATUS_NOT_FOUND || r.parts_cnt == 1) return s;
                }
                if (pos != node.children.end()) {
                    scope = pos->second;
                    break;
                }
                if (!k && search && !ordinal && node.parent != SIZE_MAX &&
                    (node.hit.entry || r.scope == RefScope::Outer)) {
                    scope = node.parent;
                    continue;
                }
                if (node.scalar || ordinal != node.list) return VSL_STATUS_TYPE;
                return ordinal ? VSL_STATUS_RANGE : VSL_STATUS_NOT_FOUND;
            }
        }
        row.target = tree.at(scope).hit;
        return row.target.entry ? VSL_STATUS_OK : VSL_STATUS_TYPE;
    }

    void visit(vsl_links& result, size_t i, uint32_t roles) const {
        const auto& input = inputs[i];
        const auto& m = *input.model;
        auto emit = [&](u32 owner, size_t scope, u32 id, uint32_t role) {
            if (!(roles & role)) return;
            const auto& ref = m.refs.at(id);
            auto& b = result.rows.emplace_back();
            b.name = m.format_ref(id);
            b.row.source = {i, owner};
            b.row.role = role;
            b.row.target = none;
            if (ref.span && ref.span < m.spans.size()) {
                auto span = m.spans[ref.span];
                b.row.offset = span.offset;
                b.row.length = span.length;
            }
            if (role == VSL_LINK_USING)
                b.row.status = spaces.contains(b.name) ? VSL_STATUS_OK : VSL_STATUS_NOT_FOUND;
            else b.row.status = bind(result.package, m, ref, scope, b.row);
            if (b.row.status) ++result.errors;
        };
        for (auto u : m.usings) if (u.ref) emit(0, input.space, u.ref, VSL_LINK_USING);
        for (auto ref : m.entry_references(0)) emit(0, input.space, ref.ref_id, role_of(ref.role));
        for (auto item : input.entries)
            for (auto ref : m.entry_references(item.entry_id))
                emit(item.entry_id, input.nodes[item.parent_id], ref.ref_id, role_of(ref.role));
    }
};

vsl_status VSL_CALL scan(vsl_package* pkg, uint32_t roles, vsl_links** out) noexcept {
    return output(out, [&]() -> vsl_status {
        if (!pkg || !roles) return VSL_STATUS_ARGUMENT;
        if (roles & ~(VSL_LINK_DEFAULT | VSL_LINK_TYPE)) return VSL_STATUS_UNSUPPORTED;
        auto result = std::make_unique<vsl_links>();
        if (auto s = package_api().retain(pkg)) return s;
        result->package = pkg;
        size_t size{};
        if (auto s = package_api().count(pkg, &size)) return s;
        Index index;
        index.inputs.resize(size);
        for (size_t i = 0; i < size; ++i) if (auto s = index.add(pkg, i)) return s;
        for (size_t i = 0; i < size; ++i) index.visit(*result, i, roles);
        *out = result.release();
        return VSL_STATUS_OK;
    });
}
void VSL_CALL drop(vsl_links* links) noexcept { delete links; }
vsl_status VSL_CALL count(const vsl_links* links, size_t* total, size_t* errors) noexcept {
    if (!total || !errors || total == errors) return VSL_STATUS_ARGUMENT;
    *total = links ? links->rows.size() : 0;
    *errors = links ? links->errors : 0;
    return links ? VSL_STATUS_OK : VSL_STATUS_ARGUMENT;
}
vsl_status VSL_CALL at(const vsl_links* links, size_t index, vsl_binding* out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = {};
    if (!links) return VSL_STATUS_ARGUMENT;
    if (index >= links->rows.size()) return VSL_STATUS_RANGE;
    const auto& binding = links->rows[index];
    *out = binding.row;
    out->reference = slice(binding.name);
    return VSL_STATUS_OK;
}
vsl_status VSL_CALL document(const vsl_links* links, size_t i, vsl_package_source* source, vsl_document** out) noexcept {
    return package_api().at(links ? links->package : nullptr, i, source, out);
}
}

const vsl_link_api& vsl::abi::link_api() noexcept {
    static constexpr vsl_link_api table = {
        {sizeof(table), VSL_API_MAJOR, VSL_API_MINOR, VSL_MODULE_LINK}, scan, drop, count, at, document
    };
    return table;
}
