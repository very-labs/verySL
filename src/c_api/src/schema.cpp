#include "document_internal.hpp"
#include "artifact_format.hpp"
#include "provider_internal.hpp"
#include "vsl/compose/schema.hpp"
#include "vsl/model/hash.hpp"
#include "vsl/model/validate.hpp"
#include "vsl/model/xxh3.hpp"
#include "vsl/text/parser.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

struct vsl_schema {
    std::atomic<uint32_t> refs{1};
    struct Policy {
        uint32_t flags = 0;
        bool quoted = false;
        std::optional<uint64_t> min_bits, max_bits;
        int64_t integer = 0;
        double number = 0;
        std::string text;
    };
    struct Node {
        std::unique_ptr<Policy> policy;
        uint32_t kind = VSL_VALUE_CONTAINER, body = VSL_BODY_OBJECT;
        std::map<std::string, Node, std::less<>> fields;
        std::unique_ptr<Node> element;
        const Node* reference = nullptr;
        const Node& resolved() const { return reference ? *reference : *this; }
        size_t height = 0;
        uint64_t digest = 0;
    };
    Node types;
    std::map<std::pair<size_t, uint32_t>, Node> definitions;
    std::map<std::string, uint32_t, std::less<>> dictionary;
    uint64_t layout = 0, defaults = 0;
    size_t report_budget = SIZE_MAX;
    bool structured = false;
    bool policies = false;
};

struct vsl_schema_report {
    struct Issue {
        uint32_t code;
        vsl_entry_id entry;
        std::string field;
        uint32_t expected, actual;
    };
    std::vector<Issue> issues;
    size_t remaining = SIZE_MAX;
    void add(uint32_t code, vsl_entry_id entry, std::string_view field, uint32_t expected, uint32_t actual) {
        if (remaining < sizeof(Issue) || field.size() > remaining - sizeof(Issue))
            throw std::length_error("schema diagnostic budget");
        remaining -= sizeof(Issue) + field.size();
        issues.push_back({code, entry, std::string(field), expected, actual});
    }
};

namespace {
using namespace vsl::abi;
using namespace vsl;

using Node = vsl_schema::Node;
using View = std::string_view;
constexpr size_t max_depth = 64;
View view(vsl_string s) { return s.size ? View(s.data, s.size) : View{}; }

bool local_name(const vsl_document& doc, u32 entry) {
    return has_local_head(doc, entry) && (doc.view || !wire::ModelView(*doc.model).name(entry).empty());
}

struct NamedContext {
    size_t input;
    vsl_named_diagnostic& diag;
    std::function<vsl_status(u32, u32, Node&, size_t)> resolve;
};

template<class T> bool within(const vsl_schema::Policy& p, T value) {
    return (!p.min_bits || value >= std::bit_cast<T>(*p.min_bits)) &&
           (!p.max_bits || value <= std::bit_cast<T>(*p.max_bits));
}

u32 violation(const vsl_schema::Policy& p, const vsl_entry_info& info) {
    if (p.flags & VSL_FIELD_RANGE) {
        const bool valid = info.value_kind == VSL_VALUE_INT ? within(p, info.int_value) : within(p, info.float_value);
        if (!valid) return VSL_SCHEMA_OUT_OF_RANGE;
    }
    if (p.flags & VSL_FIELD_LENGTH) {
        const auto count = info.body_kind == VSL_BODY_LIST ? info.child_count : info.string_value.size;
        if (!within(p, static_cast<u64>(count))) return VSL_SCHEMA_LENGTH;
    }
    return 0;
}

vsl_status limits(const Model& m, const MountRec& mount, Node& node, bool length) {
    auto& p = *node.policy;
    if ((p.flags & (VSL_FIELD_RANGE | VSL_FIELD_LENGTH)) || mount.payload_kind != MountPayloadKind::Container ||
        m.containers.at(mount.payload).kind != ContainerKind::Brace) return VSL_STATUS_INVALID_DATA;
    if (length ? (node.kind != VSL_VALUE_STRING && node.body != VSL_BODY_LIST)
               : (node.kind != VSL_VALUE_INT && node.kind != VSL_VALUE_FLOAT)) return VSL_STATUS_INVALID_DATA;
    p.flags |= length ? VSL_FIELD_LENGTH : VSL_FIELD_RANGE;
    for (auto child : m.container_entries(mount.payload)) {
        const auto& entry = m.entries.at(child);
        auto key = m.ref_simple_name(entry.head);
        if ((key != "min" && key != "max") || !entry.tail || m.tails.at(entry.tail).kind != TailKind::Bind)
            return VSL_STATUS_INVALID_DATA;
        auto& bound = key == "min" ? p.min_bits : p.max_bits;
        if (bound) return VSL_STATUS_INVALID_DATA;
        const auto& v = m.values.at(m.value_of_entry(child));
        if (node.kind == VSL_VALUE_FLOAT) {
            if (v.kind != ValueKind::Float || !std::isfinite(std::bit_cast<double>(v.payload)))
                return VSL_STATUS_INVALID_DATA;
        } else if (v.kind != ValueKind::Int || (length && std::bit_cast<int64_t>(v.payload) < 0)) {
            return VSL_STATUS_INVALID_DATA;
        }
        bound = v.payload;
    }
    if (!p.min_bits && !p.max_bits) return VSL_STATUS_INVALID_DATA;
    if (p.min_bits && p.max_bits) {
        const bool ordered = node.kind == VSL_VALUE_FLOAT ? within(p, std::bit_cast<double>(*p.min_bits))
                                                         : within(p, std::bit_cast<int64_t>(*p.min_bits));
        if (!ordered) return VSL_STATUS_INVALID_DATA;
    }
    return VSL_STATUS_OK;
}

vsl_status read_policy(const vsl_document& doc, u32 id, Node& node, size_t depth) {
    const auto& m = *doc.model;
    const auto& e = m.entries.at(id);
    for (u32 i = 0; i < e.mounts_cnt; ++i) {
        const auto& mount = m.mounts.at(m.chld.at(e.mounts_off + i));
        if (!mount.path || mount.is_ref) continue;
        const auto name = m.ref_simple_name(mount.path);
        if (name != "Optional" && name != "Default" && name != "Range" && name != "Length") continue;
        if (!depth) return VSL_STATUS_INVALID_DATA;
        if (!node.policy) node.policy = std::make_unique<vsl_schema::Policy>();
        if (name == "Range" || name == "Length") {
            if (auto s = limits(m, mount, node, name == "Length")) return s;
            continue;
        }
        auto& p = *node.policy;
        if (!e.head || (p.flags & VSL_FIELD_OPTIONAL) || mount.payload_kind != MountPayloadKind::None)
            return VSL_STATUS_INVALID_DATA;
        p.flags |= VSL_FIELD_OPTIONAL;
        if (name == "Default") {
            if (node.body != VSL_BODY_NONE) return VSL_STATUS_INVALID_DATA;
            p.flags |= VSL_FIELD_DEFAULT;
            p.quoted = m.parts.at(m.chld.at(m.refs.at(e.head).parts_off)).quoted;
        }
    }
    if (node.policy && (node.policy->flags & VSL_FIELD_DEFAULT)) {
        vsl_entry_info info{};
        if (auto s = document_api().read(&doc, id, &info)) return s;
        if (violation(*node.policy, info)) return VSL_STATUS_INVALID_DATA;
        node.policy->integer = info.int_value;
        node.policy->number = info.float_value;
        node.policy->text = view(info.string_value);
    }
    return VSL_STATUS_OK;
}

vsl_status build_node(const vsl_document&, u32, Node&, size_t, const vsl_schema&, const NamedContext* = nullptr);

vsl_status build_body(const vsl_document& doc, u32 id, Node& node, size_t depth, const vsl_schema& schema,
                      const NamedContext* named) {
    if (depth > max_depth) return VSL_STATUS_RANGE;
    const auto& m = *doc.model;
    if (named && depth) {
        named->diag = {{named->input, id}, {SIZE_MAX, 0}, 0, 0};
        const auto& e = m.entries.at(id);
        if (e.tail && m.tails.at(e.tail).kind == TailKind::Typed) {
            const auto& tail = m.tails.at(e.tail);
            if (tail.b) return VSL_STATUS_UNSUPPORTED;
            return named->resolve(id, tail.a, node, depth);
        }
    }
    vsl_entry_info info{};
    if (auto s = document_api().read(&doc, id, &info)) return s;
    node.kind = info.value_kind;
    node.body = info.body_kind;
    if (!depth && node.body != VSL_BODY_OBJECT) return VSL_STATUS_INVALID_DATA;
    if (node.body == VSL_BODY_NONE) {
        if (node.kind == VSL_VALUE_INT || node.kind == VSL_VALUE_FLOAT || node.kind == VSL_VALUE_STRING)
            return VSL_STATUS_OK;
        return VSL_STATUS_INVALID_DATA;
    }
    if (depth && !schema.structured) return VSL_STATUS_INVALID_DATA;
    const auto ids = m.container_entries(m.body_container_of(id));
    if (node.body == VSL_BODY_LIST) {
        if (ids.size() != 1 || m.entries.at(ids.front()).head) return VSL_STATUS_INVALID_DATA;
        node.element = std::make_unique<Node>();
        if (auto s = build_node(doc, ids.front(), *node.element, depth + 1, schema, named)) return s;
        node.height = 1 + node.element->height;
        return VSL_STATUS_OK;
    }
    if (node.body != VSL_BODY_OBJECT) return VSL_STATUS_INVALID_DATA;
    for (auto child : ids) {
        if (!local_name(doc, child)) return VSL_STATUS_INVALID_DATA;
        auto name = wire::ModelView(m).name(child);
        auto [it, added] = node.fields.try_emplace(std::string(name));
        if (!added) return VSL_STATUS_INVALID_DATA;
        if (auto s = build_node(doc, child, it->second, depth + 1, schema, named)) return s;
        node.height = std::max(node.height, 1 + it->second.height);
    }
    return VSL_STATUS_OK;
}

vsl_status build_node(const vsl_document& doc, u32 id, Node& node, size_t depth, const vsl_schema& schema,
                      const NamedContext* named) {
    if (auto s = build_body(doc, id, node, depth, schema, named)) return s;
    if (!schema.policies) return VSL_STATUS_OK;
    if (named) named->diag = {{named->input, id}, {SIZE_MAX, 0}, 0, 0};
    return read_policy(doc, id, node, depth);
}

void signature(const Node& node, std::string& data) {
    data.push_back(static_cast<char>(node.kind));
    data.push_back(static_cast<char>(node.body));
    if (node.policy) {
        data += '!';
        data.push_back(static_cast<char>(node.policy->flags));
        if (node.policy->min_bits) data += "L" + std::to_string(*node.policy->min_bits) + ';';
        if (node.policy->max_bits) data += "H" + std::to_string(*node.policy->max_bits) + ';';
    }
    if (node.reference) {
        data += '@';
        data += std::to_string(node.reference->digest);
    }
    if (node.element) signature(*node.element, data);
    for (const auto& [name, child] : node.fields) {
        data += std::to_string(name.size());
        data += ':';
        data += name;
        signature(child, data);
    }
    data += ';';
}

constexpr vsl_package_hit no_hit{SIZE_MAX, 0};
constexpr vsl_named_diagnostic empty_diag{no_hit, no_hit, 0, 0};

struct NamedLayout {
    std::map<std::string, u64> defaults;

    vsl_status record(Node& node, View space, View name, const Model& m, u32 id) {
        auto identity = std::to_string(space.size()) + ':' + std::string(space) +
                        std::to_string(name.size()) + ':' + std::string(name);
        if (!defaults.emplace(identity, hash_entry(m, id)).second) return VSL_STATUS_INVALID_DATA;
        signature(node, identity);
        node.digest = xxh3_64(identity);
        return VSL_STATUS_OK;
    }

    vsl_status finish(vsl_schema& schema, const Node& root) const {
        std::set<u64> ids;
        for (const auto& [name, child] : root.fields) {
            if (!ids.insert(compose::field_id(name)).second) return VSL_STATUS_INVALID_DATA;
            schema.dictionary.emplace(name, static_cast<u32>(schema.dictionary.size()));
        }
        schema.layout = root.digest;
        std::string data = "VSL named 1";
        for (const auto& [name, hash] : defaults) data += name + std::to_string(hash) + ';';
        schema.defaults = xxh3_64(data);
        return VSL_STATUS_OK;
    }
};

template<class Resolve>
vsl_status bind_type(const Model& model, u32 type, Node& node, size_t depth, const Resolve& resolve) {
    if (depth > max_depth) return VSL_STATUS_RANGE;
    const auto& t = model.types.at(type);
    if (t.kind == TypeKind::Seq && !t.b) {
        node.body = VSL_BODY_LIST;
        node.element = std::make_unique<Node>();
        if (auto s = bind_type(model, t.a, *node.element, depth + 1, resolve)) return s;
        node.height = 1 + node.element->height;
        return VSL_STATUS_OK;
    }
    if (t.kind != TypeKind::Named) return VSL_STATUS_UNSUPPORTED;
    if (auto s = resolve(node.reference, depth)) return s;
    node.height = node.reference->height;
    return node.height > max_depth - depth ? VSL_STATUS_RANGE : VSL_STATUS_OK;
}

#ifndef VSL_OFFLINE_ONLY
struct Archive {
    artifact::Writer& writer;
    std::map<const Node*, u32> ids;

    void append(const Node& node, View space, const Model& model, u32 id, const std::vector<u32>& edges) {
        if (ids.size() >= UINT32_MAX || edges.size() > UINT32_MAX) throw std::length_error("type count");
        ids.emplace(&node, static_cast<u32>(ids.size()));
        Model single;
        const auto root = single.clone_entry_from(model, id);
        single.root_entries.push_back(root);
        wire::EncodeOptions options;
        options.include_index = options.include_hashes = options.include_source = options.include_spans = false;
        const auto bytes = wire::encode(single, options);
        writer.field(space);
        writer.field({reinterpret_cast<const char*>(bytes.data()), bytes.size()});
        writer.number(static_cast<u32>(edges.size()));
        for (auto edge : edges) writer.number(edge);
    }
};

struct NamedCompiler {
    using Key = std::pair<size_t, u32>;
    vsl_package* package;
    vsl_schema& schema;
    vsl_named_diagnostic& diag;
    std::map<Key, vsl_binding> bindings;
    std::set<Key> active;
    NamedLayout layout;
    Archive* archive;

    vsl_status index() {
        const auto& api = link_api();
        vsl_links* raw{};
        if (auto s = api.scan(package, VSL_LINK_TYPE, &raw)) return s;
        std::unique_ptr<vsl_links, decltype(api.release)> links(raw, api.release);
        size_t n{}, errors{};
        if (auto s = api.count(raw, &n, &errors)) return s;
        for (size_t i = 0; i < n; ++i) {
            vsl_binding b{};
            if (auto s = api.at(raw, i, &b)) return s;
            b.reference = {};
            auto [it, added] = bindings.try_emplace(Key{b.source.input_index, b.source.entry}, b);
            if (!added) it->second.status = VSL_STATUS_UNSUPPORTED;
        }
        return VSL_STATUS_OK;
    }

    vsl_status bind(Key source, const Node*& target, size_t depth) {
        diag = {{source.first, source.second}, no_hit, 0, 0};
        auto it = bindings.find(source);
        if (it == bindings.end()) return VSL_STATUS_NOT_FOUND;
        const auto& b = it->second;
        diag = {b.source, b.target, b.offset, b.length};
        if (b.status) return b.status;
        Key key{b.target.input_index, b.target.entry};
        if (active.contains(key)) return VSL_STATUS_CONFLICT;
        auto [def, added] = schema.definitions.try_emplace(key);
        if (added) {
            if (auto s = build(b.target, def->second, depth)) return s;
        }
        target = &def->second;
        return VSL_STATUS_OK;
    }

    vsl_status build(vsl_package_hit hit, Node& node, size_t depth) {
        vsl_package_source src{};
        vsl_document* raw{};
        if (auto s = package_api().at(package, hit.input_index, &src, &raw)) return s;
        std::unique_ptr<vsl_document, decltype(vsl_document_api::release)> doc(raw, document_api().release);
        const auto& m = *doc->model;
        if (!local_name(*doc, hit.entry) || !m.body_container_of(hit.entry)) return VSL_STATUS_INVALID_DATA;
        const auto name = wire::ModelView(m).name(hit.entry);
        const auto key = slice(name);
        vsl_package_hit root{};
        if (package_api().find(package, &src.package_name, VSL_PACKAGE_ROOT, &key, nullptr, 0, &root) ||
            root.entry != hit.entry || root.input_index != hit.input_index) return VSL_STATUS_INVALID_DATA;
        const Key current{hit.input_index, hit.entry};
        active.insert(current);
        std::vector<u32> edges;
        auto resolve = [&](u32 field, u32 type, Node& child, size_t local) -> vsl_status {
            return bind_type(m, type, child, depth + local, [&](const Node*& target, size_t at) -> vsl_status {
                if (auto s = bind({hit.input_index, field}, target, at)) return s;
                if (archive) edges.push_back(archive->ids.at(target));
                return VSL_STATUS_OK;
            });
        };
        const NamedContext context{hit.input_index, diag, resolve};
        if (auto s = build_node(*doc, hit.entry, node, 0, schema, &context)) return s;
        if (node.height > max_depth - depth) return VSL_STATUS_RANGE;
        active.erase(current);
        if (archive) archive->append(node, view(src.package_name), m, hit.entry, edges);
        return layout.record(node, view(src.package_name), name, m, hit.entry);
    }
};

vsl_status compile_root(const vsl_context* ctx, vsl_package* package, const vsl_string* space,
                        const vsl_string* type, vsl_schema** out, vsl_named_diagnostic* diagnostic,
                        bool policies, Archive* archive) noexcept {
    auto diag = empty_diag;
    auto status = output(out, [&]() -> vsl_status {
        if (!ctx || !package || !space || !type || !valid_text(*space) || !valid_text(*type)) return VSL_STATUS_ARGUMENT;
        vsl_package_hit hit{};
        if (auto s = package_api().find(package, space, VSL_PACKAGE_ROOT, type, nullptr, 0, &hit)) return s;
        diag.source = hit;
        auto handle = std::make_unique<vsl_schema>();
        handle->structured = true;
        handle->policies = policies;
        handle->report_budget = ctx->max_index;
        NamedCompiler compiler{package, *handle, diag, {}, {}, {}, archive};
        if (auto s = compiler.index()) return s;
        auto& root = handle->types.fields[std::string(view(*type))];
        if (auto s = compiler.build(hit, root, 0)) return s;
        if (auto s = compiler.layout.finish(*handle, root)) return s;
        *out = handle.release();
        return VSL_STATUS_OK;
    });
    if (diagnostic) *diagnostic = status ? diag : empty_diag;
    return status;
}
template<bool policies>
vsl_status VSL_CALL compile_named(const vsl_context* ctx, vsl_package* package, const vsl_string* space,
                                   const vsl_string* type, vsl_schema** out, vsl_named_diagnostic* diagnostic) noexcept {
    return compile_root(ctx, package, space, type, out, diagnostic, policies, nullptr);
}
#else
template<bool>
vsl_status VSL_CALL compile_named(const vsl_context*, vsl_package*, const vsl_string*, const vsl_string*,
                                   vsl_schema** out, vsl_named_diagnostic* diagnostic) noexcept {
    if (diagnostic) *diagnostic = {{SIZE_MAX, 0}, {SIZE_MAX, 0}, 0, 0};
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = nullptr;
    return VSL_STATUS_UNSUPPORTED;
}
#endif

vsl_status compile_impl(const vsl_context* ctx, const vsl_document* prototypes, bool structured, vsl_schema** out,
                        bool policies = false) noexcept {
    return output(out, [&]() -> vsl_status {
        if (!ctx || !prototypes) return VSL_STATUS_ARGUMENT;
        auto handle = std::make_unique<vsl_schema>();
        vsl_document* owner{};
        if (auto s = copy_document(ctx, prototypes, &owner)) return s;
        std::unique_ptr<vsl_document, decltype(vsl_document_api::release)> lease(owner, document_api().release);
        const auto& m = *owner->model;
        if (m.root_entries.empty()) return VSL_STATUS_INVALID_DATA;
        handle->structured = structured;
        handle->policies = policies;
        std::map<u64, View> ids;
        for (auto root : m.root_entries) {
            if (!local_name(*owner, root)) return VSL_STATUS_INVALID_DATA;
            auto [it, added] = handle->types.fields.try_emplace(std::string(wire::ModelView(m).name(root)));
            if (!added) return VSL_STATUS_INVALID_DATA;
            if (auto s = build_node(*owner, root, it->second, 0, *handle)) return s;
            for (const auto& [name, child] : it->second.fields) {
                if (ids.try_emplace(compose::field_id(name), name).first->second != name) return VSL_STATUS_INVALID_DATA;
                handle->dictionary.try_emplace(name);
            }
        }
        u32 index = 0;
        for (auto& [name, value] : handle->dictionary) value = index++;
        handle->report_budget = ctx->max_index;
        if (structured) {
            std::string data = "VSL shape 1";
            signature(handle->types, data);
            handle->layout = xxh3_64(data);
            handle->defaults = hash_model(m);
        } else {
            const compose::Schema scalar{wire::ModelView(m)};
            handle->layout = scalar.hash();
            handle->defaults = scalar.base_hash();
        }
        *out = handle.release();
        return VSL_STATUS_OK;
    });
}
vsl_status VSL_CALL compile(const vsl_context* ctx, const vsl_document* doc, vsl_schema** out) noexcept {
    return compile_impl(ctx, doc, false, out);
}
vsl_status VSL_CALL compile_shape(const vsl_context* ctx, const vsl_document* doc, vsl_schema** out) noexcept {
    return compile_impl(ctx, doc, true, out);
}
void VSL_CALL drop(vsl_schema* handle) noexcept { vsl::abi::release(handle); }
vsl_status VSL_CALL compile_policy(const vsl_context* ctx, const vsl_document* doc, vsl_schema** out) noexcept {
    return compile_impl(ctx, doc, true, out, true);
}
void VSL_CALL report_drop(vsl_schema_report* report) noexcept { delete report; }

vsl_status VSL_CALL hashes(const vsl_schema* handle, uint64_t* layout, uint64_t* defaults) noexcept {
    if (!handle || !layout || !defaults || layout == defaults) return VSL_STATUS_ARGUMENT;
    *layout = handle->layout;
    *defaults = handle->defaults;
    return VSL_STATUS_OK;
}

vsl_status locate(const vsl_schema* handle, const vsl_string* type, const vsl_string* segments,
                  size_t count, const Node*& node) noexcept {
    if (!handle || !type || !valid_text(*type) || (count && !segments)) return VSL_STATUS_ARGUMENT;
    if (count > max_depth) return VSL_STATUS_RANGE;
    auto root = handle->types.fields.find(view(*type));
    if (root == handle->types.fields.end()) return VSL_STATUS_NOT_FOUND;
    node = &root->second;
    for (size_t i = 0; i < count; ++i) {
        if (!valid_text(segments[i])) return VSL_STATUS_ARGUMENT;
        node = &node->resolved();
        auto name = view(segments[i]);
        if (node->element && name == "*") node = node->element.get();
        else {
            auto it = node->fields.find(name);
            if (it == node->fields.end()) return VSL_STATUS_NOT_FOUND;
            node = &it->second;
        }
    }
    return VSL_STATUS_OK;
}

vsl_status VSL_CALL describe(const vsl_schema* handle, const vsl_string* type, const vsl_string* segments,
                             size_t count, vsl_shape_info* out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = {};
    const Node* node{};
    if (auto s = locate(handle, type, segments, count, node)) return s;
    *out = {node->kind, node->body, node->resolved().fields.size()};
    return VSL_STATUS_OK;
}

vsl_status VSL_CALL policy_field(const vsl_schema* handle, const vsl_string* type, const vsl_string* segments,
                                 size_t count, vsl_field_policy* out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = {};
    const Node* node{};
    if (auto s = locate(handle, type, segments, count, node)) return s;
    if (!handle->policies) return VSL_STATUS_UNSUPPORTED;
    if (node->policy) {
        const auto& p = *node->policy;
        out->flags = p.flags;
        if (p.flags & VSL_FIELD_DEFAULT) out->fallback = {node->kind, p.integer, p.number, slice(p.text)};
    }
    return VSL_STATUS_OK;
}

vsl_status VSL_CALL field(const vsl_schema* handle, const vsl_string* type, const vsl_string* name,
                          vsl_schema_field* out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = {};
    if (!handle || !type || !valid_text(*type) || !name || !valid_text(*name)) return VSL_STATUS_ARGUMENT;
    const auto& types = handle->types.fields;
    auto it = types.find(view(*type));
    if (it == types.end()) return VSL_STATUS_NOT_FOUND;
    const auto& fields = it->second.fields;
    auto f = fields.find(view(*name));
    if (f == fields.end()) return VSL_STATUS_NOT_FOUND;
    *out = {compose::field_id(f->first), handle->dictionary.find(f->first)->second, f->second.kind};
    return VSL_STATUS_OK;
}

struct Validator {
    const vsl_document& doc;
    vsl_schema_report& report;
    u32 flags;
    bool structured;
    std::string path;
    Model* filled = nullptr;
    size_t budget = 0;

    u32 make_default(View name, const Node& field) {
        const auto& p = *field.policy;
        const auto charge = sizeof(EntryRec) + sizeof(ValueRec) + sizeof(TailRec) + sizeof(RefRec) + sizeof(PartRec);
        if (charge > budget || name.size() > budget - charge || p.text.size() > budget - charge - name.size())
            throw std::length_error("default budget");
        budget -= charge + name.size() + p.text.size();
        auto& m = *filled;
        PartRec part;
        part.name = m.intern_string(name);
        part.quoted = p.quoted;
        RefRec ref;
        ref.parts_off = m.push_chld({m.add_part(part)}).first;
        ref.parts_cnt = 1;
        EntryRec entry;
        entry.head = m.add_ref(ref);
        ValueRec value;
        if (field.kind == VSL_VALUE_INT) {
            value.kind = ValueKind::Int;
            value.payload = std::bit_cast<u64>(p.integer);
        } else if (field.kind == VSL_VALUE_FLOAT) {
            value.kind = ValueKind::Float;
            value.payload = std::bit_cast<u64>(p.number);
        } else {
            value.kind = ValueKind::String;
            value.payload = m.intern_string(p.text);
        }
        entry.tail = m.add_tail({TailKind::Bind, m.add_value(value)});
        return m.add_entry(entry);
    }

    void append(View name) {
        if (!structured) { path.assign(name); return; }
        path += '/';
        for (char c : name) {
            if (c == '~') path += "~0";
            else if (c == '/') path += "~1";
            else path += c;
        }
    }

    vsl_status visit(const Node& field_node, u32 id, const vsl_entry_info& info) {
        const auto& expected = field_node.resolved();
        if (expected.body != info.body_kind || expected.kind != info.value_kind) {
            auto code = expected.body == VSL_BODY_OBJECT ? VSL_SCHEMA_EXPECT_OBJECT :
                        expected.body == VSL_BODY_LIST ? VSL_SCHEMA_EXPECT_LIST : VSL_SCHEMA_WRONG_KIND;
            report.add(code, id, path, expected.kind, info.value_kind);
            return VSL_STATUS_OK;
        }
        if (field_node.policy) {
            if (auto code = violation(*field_node.policy, info)) report.add(code, id, path, expected.kind, info.value_kind);
        }
        if (!expected.body) return VSL_STATUS_OK;
        const auto& api = document_api();
        const auto prefix = path.size();
        std::set<View> seen;
        for (u32 i = 0; i < info.child_count; ++i) {
            vsl_entry_id child{};
            vsl_entry_info actual{};
            if (auto s = api.child_at(&doc, id, i, &child)) return s;
            if (auto s = api.read(&doc, child, &actual)) return s;
            if (expected.element) {
                append(std::to_string(i));
                if (auto s = visit(*expected.element, child, actual)) return s;
            } else {
                auto key = view(actual.name);
                append(key);
                auto f = expected.fields.find(key);
                if (!local_name(doc, child)) {
                    report.add(VSL_SCHEMA_INVALID_NAME, child, path, VSL_VALUE_NONE, actual.value_kind);
                } else if (!seen.insert(key).second) {
                    report.add(VSL_SCHEMA_DUPLICATE_FIELD, child, path, VSL_VALUE_NONE, actual.value_kind);
                } else if (f == expected.fields.end()) {
                    if (!(flags & VSL_SCHEMA_ALLOW_EXTRA))
                        report.add(VSL_SCHEMA_UNKNOWN_FIELD, child, path, VSL_VALUE_NONE, actual.value_kind);
                } else if (auto s = visit(f->second, child, actual)) return s;
            }
            path.resize(prefix);
        }
        if (!(flags & VSL_SCHEMA_PARTIAL)) {
            std::vector<u32> added;
            for (const auto& [key, field] : expected.fields) if (!seen.contains(key)) {
                if (filled && field.policy && (field.policy->flags & VSL_FIELD_DEFAULT))
                    added.push_back(make_default(key, field));
                if (field.policy && (field.policy->flags & VSL_FIELD_OPTIONAL)) continue;
                append(key);
                report.add(VSL_SCHEMA_MISSING_FIELD, id, path, field.kind, VSL_VALUE_NONE);
                path.resize(prefix);
            }
            if (!added.empty()) {
                const auto body = filled->body_container_of(id);
                const auto entries = filled->container_entries(body);
                added.insert(added.begin(), entries.begin(), entries.end());
                const auto [off, count] = filled->push_chld(added);
                auto& container = filled->containers.at(body);
                container.entries_off = off;
                container.entries_cnt = count;
            }
        }
        return VSL_STATUS_OK;
    }
};

vsl_status VSL_CALL check(const vsl_schema* handle, const vsl_string* type, const vsl_document* doc,
                          vsl_entry_id object, uint32_t flags, vsl_schema_report** out) noexcept {
    return output(out, [&]() -> vsl_status {
        if (!handle || !type || !valid_text(*type) || !doc) return VSL_STATUS_ARGUMENT;
        if (flags & ~(VSL_SCHEMA_PARTIAL | VSL_SCHEMA_ALLOW_EXTRA)) return VSL_STATUS_UNSUPPORTED;
        const auto& types = handle->types.fields;
        auto it = types.find(view(*type));
        if (it == types.end()) return VSL_STATUS_NOT_FOUND;
        const auto& api = document_api();
        vsl_entry_info root{};
        if (auto s = api.read(doc, object, &root)) return s;
        auto report = std::make_unique<vsl_schema_report>();
        report->remaining = handle->report_budget;
        Validator validator{*doc, *report, flags, handle->structured, {}};
        if (auto s = validator.visit(it->second, object, root)) return s;
        *out = report.release();
        return VSL_STATUS_OK;
    });
}

vsl_status VSL_CALL apply_policy(const vsl_context* ctx, const vsl_schema* handle, const vsl_string* type,
                                 const vsl_document* doc, u32 object, vsl_document** out) noexcept {
    return output(out, [&]() -> vsl_status {
        if (!ctx || !doc) return VSL_STATUS_ARGUMENT;
        const Node* node{};
        if (auto s = locate(handle, type, nullptr, 0, node)) return s;
        if (!handle->policies) return VSL_STATUS_UNSUPPORTED;
        vsl_entry_info root{};
        if (auto s = document_api().read(doc, object, &root)) return s;
        vsl_document* raw{};
        if (auto s = copy_document(ctx, doc, &raw)) return s;
        std::unique_ptr<vsl_document, decltype(vsl_document_api::release)> copy(raw, document_api().release);
        auto& model = *copy->model;
        vsl_schema_report report;
        report.remaining = handle->report_budget;
        Validator validator{*doc, report, 0, true, {}, &model, ctx->max_index};
        if (auto s = validator.visit(*node, object, root)) return s;
        if (!report.issues.empty()) return VSL_STATUS_TYPE;
        if (!validate(model).ok) return VSL_STATUS_INVALID_DATA;
        auto result = model.compact();
        result.source.clear();
        return publish(*ctx, std::move(result), out);
    });
}

vsl_status VSL_CALL count(const vsl_schema_report* report, size_t* out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = report ? report->issues.size() : 0;
    return report ? VSL_STATUS_OK : VSL_STATUS_ARGUMENT;
}
vsl_status VSL_CALL at(const vsl_schema_report* report, size_t index, vsl_schema_issue* out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = {};
    if (!report) return VSL_STATUS_ARGUMENT;
    if (index >= report->issues.size()) return VSL_STATUS_RANGE;
    const auto& i = report->issues[index];
    *out = {i.code, i.entry, slice(i.field), i.expected, i.actual};
    return VSL_STATUS_OK;
}
}

namespace vsl::artifact {
#ifndef VSL_OFFLINE_ONLY
vsl_status pack_types(const vsl_context* ctx, vsl_package* package, const vsl_string* space, const vsl_string* type,
                      Writer& writer, vsl_delivery_info& info, vsl_named_diagnostic* diagnostic) {
    const size_t offset = writer.data.size();
    writer.number(0);
    Archive archive{writer, {}};
    vsl_schema* raw{};
    if (auto s = compile_root(ctx, package, space, type, &raw, diagnostic, true, &archive)) return s;
    std::unique_ptr<vsl_schema> owner(raw);
    info = {*space, *type, archive.ids.size(), raw->layout, raw->defaults};
    for (unsigned i = 0; i < 4; ++i) writer.data[offset+i] = static_cast<u8>(info.declaration_count >> (8*i));
    for (auto hash : {raw->layout, raw->defaults}) {
        writer.number(static_cast<u32>(hash));
        writer.number(static_cast<u32>(hash >> 32));
    }
    return VSL_STATUS_OK;
}
#endif

vsl_status retain_schema(vsl_schema* schema) noexcept { return abi::retain(schema); }

vsl_status unpack_types(const vsl_context* ctx, Cursor& cursor, size_t& budget, vsl_delivery_info& info, vsl_schema** out) {
    const auto count = cursor.number<u32>();
    if (!count || count > cursor.rest.size() / 12) return VSL_STATUS_INVALID_DATA;
    auto handle = std::make_unique<vsl_schema>();
    handle->structured = handle->policies = true;
    handle->report_budget = ctx->max_index;
    NamedLayout layout;
    struct Record { const Node* node; bool used; };
    std::vector<Record> records;
    auto charge = [&](size_t size) {
        if (size > budget) throw std::length_error("type index");
        budget -= size;
    };
    for (u32 i = 0; i < count; ++i) {
        const auto space = cursor.field(), payload = cursor.field();
        auto edges = cursor.number<u32>();
        if (!space.starts_with('/') || space.find_first_of("\r\n\0", 0, 3) != View::npos ||
            payload.empty() || edges > cursor.rest.size() / 4) return VSL_STATUS_INVALID_DATA;
        charge(space.size());
        charge(sizeof(Record));
        const auto parsed = text::parse_text("package " + std::string(space) + "\n");
        if (parsed.diags.has_errors() || !parsed.model.package_ref ||
            parsed.model.format_ref(parsed.model.package_ref) != space) return VSL_STATUS_INVALID_DATA;
        vsl_document doc;
        doc.model = wire::decode({reinterpret_cast<const u8*>(payload.data()), payload.size()}, {false, false});
        const auto& m = *doc.model;
        if (m.root_entries.size() != 1 || m.package_ref || !m.metadata_decls.empty()) return VSL_STATUS_INVALID_DATA;
        if (m.entries.size() > budget / sizeof(Node)) return VSL_STATUS_RANGE;
        charge(m.entries.size() * sizeof(Node));
        doc.info.entry_count = static_cast<u32>(m.entries.size() - 1);
        const auto id = m.root_entries.front();
        if (!local_name(doc, id)) return VSL_STATUS_INVALID_DATA;
        const auto name = wire::ModelView(m).name(id);
        charge(name.size());
        const bool root = i + 1 == count;
        auto& node = root ? handle->types.fields[std::string(name)] : handle->definitions[{i, id}];
        auto diag = empty_diag;
        auto resolve = [&](u32, u32 type, Node& child, size_t depth) -> vsl_status {
            return bind_type(m, type, child, depth, [&](const Node*& target, size_t) -> vsl_status {
                if (!edges) return VSL_STATUS_INVALID_DATA;
                --edges;
                const auto index = cursor.number<u32>();
                if (index >= i) return VSL_STATUS_INVALID_DATA;
                records[index].used = true;
                target = records[index].node;
                return VSL_STATUS_OK;
            });
        };
        const NamedContext context{i, diag, resolve};
        if (auto s = build_node(doc, id, node, 0, *handle, &context)) return s;
        if (edges) return VSL_STATUS_INVALID_DATA;
        if (auto s = layout.record(node, space, name, m, id)) return s;
        records.push_back({&node, root});
        if (root) {
            if (auto s = layout.finish(*handle, node)) return s;
            info = {slice(space), slice(handle->types.fields.begin()->first), count, handle->layout, handle->defaults};
        }
    }
    for (const auto& record : records) if (!record.used) return VSL_STATUS_INVALID_DATA;
    if (cursor.number<u64>() != handle->layout || cursor.number<u64>() != handle->defaults)
        return VSL_STATUS_INVALID_DATA;
    *out = handle.release();
    return VSL_STATUS_OK;
}
}

const vsl_schema_api& vsl::abi::schema_api() noexcept {
    static constexpr vsl_schema_api table = {
        {sizeof(table), VSL_API_MAJOR, VSL_API_MINOR, VSL_MODULE_SCHEMA},
        compile, drop, hashes, field, check, report_drop, count, at
    };
    return table;
}

const vsl_shape_api& vsl::abi::shape_api() noexcept {
    static constexpr vsl_shape_api table = {
        {sizeof(table), VSL_API_MAJOR, VSL_API_MINOR, VSL_MODULE_SHAPE}, compile_shape, describe
    };
    return table;
}

const vsl_policy_api& vsl::abi::policy_api() noexcept {
    static constexpr vsl_policy_api table = {
        {sizeof(table), VSL_API_MAJOR, VSL_API_MINOR, VSL_MODULE_POLICY},
        compile_policy, compile_named<true>, policy_field, apply_policy
    };
    return table;
}

#ifndef VSL_OFFLINE_ONLY
const vsl_named_api& vsl::abi::named_api() noexcept {
    static constexpr vsl_named_api table = {
        {sizeof(table), VSL_API_MAJOR, VSL_API_MINOR, VSL_MODULE_NAMED}, compile_named<false>
    };
    return table;
}
#endif
