#include "document_internal.hpp"
#include "provider_internal.hpp"
#include "vsl/text/parser.hpp"
#include <vsl/vsl_package.h>

#include <algorithm>
#include <atomic>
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
using namespace vsl::abi;
using Symbols = std::map<std::string, vsl_package_hit, std::less<>>;

struct Group {
    size_t first = SIZE_MAX;
    size_t mounts = SIZE_MAX;
    Symbols roots;
    Symbols metadata;
};

struct Source {
    vsl_package_source origin{};
    std::unique_ptr<vsl_document, decltype(document_api().release)> doc{nullptr, document_api().release};
    Symbols local;
    std::vector<const Group*> imports;
};
}

struct vsl_package {
    std::atomic<uint32_t> refs{1};
    std::unique_ptr<vsl_snapshot, decltype(snapshot_api().release)> snapshot{nullptr, snapshot_api().release};
    std::map<std::string, Group, std::less<>> groups;
    std::vector<Source> sources;
};

namespace {
std::string_view view(vsl_string s) { return {s.data, s.size}; }

bool numeric(std::string_view name) {
    return !name.empty() && name.find_first_not_of("0123456789") == name.npos;
}

bool canonical_package(std::string_view name) {
    if (!name.starts_with('/') || name.find_first_of("\r\n\0", 0, 3) != name.npos) return false;
    auto parsed = vsl::text::parse_text("package " + std::string(name) + "\n");
    const auto& m = parsed.model;
    if (parsed.diags.has_errors() || !m.package_ref || m.format_ref(m.package_ref) != name) return false;
    const auto& ref = m.refs[m.package_ref];
    for (vsl::u32 i = 1; i < ref.parts_cnt; ++i) {
        if (m.parts[m.chld[ref.parts_off + i]].sep != vsl::PartSep::Slash) return false;
    }
    return true;
}

vsl_status load(const vsl_context* ctx, const vsl_snapshot* snapshot, const vsl_package_input& input,
                Source& source) {
    const auto& snapshots = snapshot_api();
    auto& origin = source.origin;
    origin.format = input.format;
    if (auto s = snapshots.lookup(snapshot, &input.path, &origin.entry)) return s;
    if (origin.entry.state != VSL_PATH_FILE) return VSL_STATUS_NOT_FOUND;
    if (auto s = snapshots.identity(snapshot, origin.entry.mount_index, &origin.identity)) return s;
    vsl_blob* raw{};
    if (auto s = snapshots.read(snapshot, &input.path, &raw)) return s;
    const auto& repo = repository_api();
    std::unique_ptr<vsl_blob, decltype(repo.blob_release)> blob(raw, repo.blob_release);
    vsl_bytes bytes{};
    if (auto s = repo.blob_view(blob.get(), &bytes)) return s;
    vsl_document* doc{};
    if (input.format == VSL_PACKAGE_TEXT) {
        const vsl_string text{reinterpret_cast<const char*>(bytes.data), bytes.size};
        if (auto s = document_api().parse(ctx, &text, &doc, nullptr)) return s;
    } else if (auto s = codec_api().decode(ctx, &bytes, &doc)) return s;
    source.doc.reset(doc);
    return VSL_STATUS_OK;
}

vsl_status conflict(vsl_package_diagnostic& diagnostic, size_t other) {
    diagnostic.other_index = other;
    return VSL_STATUS_CONFLICT;
}

vsl_status collect(vsl_package& pkg, const vsl_package_input& input, vsl_package_diagnostic& diag) {
    auto& source = pkg.sources.back();
    const auto& m = *source.doc->model;
    std::string name = m.format_ref(m.package_ref);
    if (input.package_name.size) {
        if (m.package_ref && name != view(input.package_name)) return VSL_STATUS_CONFLICT;
        name = view(input.package_name);
    }
    if (name.empty()) return VSL_STATUS_INVALID_DATA;
    auto [group_it, added] = pkg.groups.try_emplace(std::move(name));
    if (added && !canonical_package(group_it->first))
        return m.package_ref ? VSL_STATUS_INVALID_DATA : VSL_STATUS_ARGUMENT;
    source.origin.package_name = slice(group_it->first);
    auto& group = group_it->second;
    if (added) group.first = diag.input_index;
    if (m.package_mounts_cnt) {
        if (group.mounts != SIZE_MAX) return conflict(diag, group.mounts);
        group.mounts = diag.input_index;
    }
    auto insert = [&](vsl_entry_id id, bool meta) -> vsl_status {
        auto key = m.format_ref(m.entries[id].head);
        if (key.empty()) return VSL_STATUS_INVALID_DATA;
        auto& table = !meta ? group.roots : numeric(key) ? source.local : group.metadata;
        auto [it, ok] = table.emplace(std::move(key), vsl_package_hit{diag.input_index, id});
        if (!ok) return conflict(diag, it->second.input_index);
        return VSL_STATUS_OK;
    };
    for (auto id : m.root_entries) if (auto s = insert(id, false)) return s;
    for (auto id : m.metadata_decls) if (auto s = insert(id, true)) return s;
    return VSL_STATUS_OK;
}

vsl_status VSL_CALL create(const vsl_context* ctx, vsl_snapshot* snapshot, const vsl_package_input* inputs,
                           size_t count, vsl_package** out, vsl_package_diagnostic* diagnostic) noexcept {
    vsl_package_diagnostic diag{SIZE_MAX, SIZE_MAX};
    auto status = output(out, [&]() -> vsl_status {
        if (!ctx || !snapshot || !inputs || !count) return VSL_STATUS_ARGUMENT;
        if (count > PTRDIFF_MAX / sizeof(*inputs)) return VSL_STATUS_RANGE;
        auto pkg = std::make_unique<vsl_package>();
        if (auto s = snapshot_api().retain(snapshot)) return s;
        pkg->snapshot.reset(snapshot);
        pkg->sources.reserve(count);
        std::map<std::string_view, size_t> seen;
        for (size_t i = 0; i < count; ++i) {
            diag.input_index = i;
            const auto& input = inputs[i];
            if (!valid_text(input.path) || (input.package_name.size && !valid_text(input.package_name)))
                return VSL_STATUS_ARGUMENT;
            if (input.format != VSL_PACKAGE_TEXT && input.format != VSL_PACKAGE_VSLB) return VSL_STATUS_UNSUPPORTED;
            auto [it, ok] = seen.emplace(view(input.path), i);
            if (!ok) return conflict(diag, it->second);
            if (auto s = load(ctx, snapshot, input, pkg->sources.emplace_back())) return s;
            if (auto s = collect(*pkg, input, diag)) return s;
        }
        for (auto& source : pkg->sources) {
            const auto& model = *source.doc->model;
            for (auto use : model.usings) {
                if (!use.ref) continue;
                auto group = pkg->groups.find(model.format_ref(use.ref));
                if (group != pkg->groups.end()) source.imports.push_back(&group->second);
            }
        }
        for (const auto& [path, group] : pkg->groups) {
            for (const auto& [head, hit] : group.roots) {
                const auto prefix = path + "/" + head;
                auto child = pkg->groups.find(prefix);
                if (child == pkg->groups.end()) {
                    const auto sub = prefix + "/";
                    child = pkg->groups.lower_bound(sub);
                    if (child == pkg->groups.end() || !child->first.starts_with(sub)) continue;
                }
                diag.input_index = std::max(hit.input_index, child->second.first);
                return conflict(diag, std::min(hit.input_index, child->second.first));
            }
        }
        diag.input_index = SIZE_MAX;
        *out = pkg.release();
        return VSL_STATUS_OK;
    });
    if (diagnostic) *diagnostic = diag;
    return status;
}

vsl_status VSL_CALL count(const vsl_package* pkg, size_t* out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = pkg ? pkg->sources.size() : 0;
    return pkg ? VSL_STATUS_OK : VSL_STATUS_ARGUMENT;
}

vsl_status VSL_CALL at(const vsl_package* pkg, size_t index, vsl_package_source* info, vsl_document** out) noexcept {
    if (info) *info = {};
    return output(out, [&]() -> vsl_status {
        if (!pkg || !info) return VSL_STATUS_ARGUMENT;
        if (index >= pkg->sources.size()) return VSL_STATUS_RANGE;
        const auto& source = pkg->sources[index];
        if (auto s = document_api().retain(source.doc.get())) return s;
        *info = source.origin;
        *out = source.doc.get();
        return VSL_STATUS_OK;
    });
}

vsl_status descend(const vsl::Model& m, const vsl_package_step& step, vsl_entry_id& id) {
    const auto body = m.body_container_of(id);
    if (!body) return VSL_STATUS_TYPE;
    const auto children = m.container_entries(body);
    const auto kind = m.containers[body].kind;
    if (step.kind == VSL_PACKAGE_INDEX) {
        if (step.name.size) return VSL_STATUS_ARGUMENT;
        if (kind != vsl::ContainerKind::Bracket) return VSL_STATUS_TYPE;
        if (step.index >= children.size()) return VSL_STATUS_RANGE;
        id = children[step.index];
        return VSL_STATUS_OK;
    }
    if (step.kind != VSL_PACKAGE_MEMBER || step.index || !valid_text(step.name)) return VSL_STATUS_ARGUMENT;
    if (kind != vsl::ContainerKind::Brace) return VSL_STATUS_TYPE;
    for (auto child : children) {
        auto head = m.entries[child].head;
        auto simple = m.ref_simple_name(head);
        if (simple ? *simple == view(step.name) : m.format_ref(head) == view(step.name)) {
            id = child;
            return VSL_STATUS_OK;
        }
    }
    return VSL_STATUS_NOT_FOUND;
}

vsl_status follow(const vsl_package* pkg, vsl_package_hit hit, const vsl_package_step* steps, size_t n,
                  vsl_package_hit* out) {
    const auto& model = *pkg->sources[hit.input_index].doc->model;
    for (size_t i = 0; i < n; ++i) if (auto s = descend(model, steps[i], hit.entry)) return s;
    *out = hit;
    return VSL_STATUS_OK;
}

vsl_status VSL_CALL find(const vsl_package* pkg, const vsl_string* package_name, uint32_t kind,
                         const vsl_string* name, const vsl_package_step* steps, size_t n, vsl_package_hit* out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = {SIZE_MAX, 0};
    if (!pkg || !package_name || !valid_text(*package_name) || !name || !valid_text(*name) || (n && !steps))
        return VSL_STATUS_ARGUMENT;
    if (kind != VSL_PACKAGE_ROOT && kind != VSL_PACKAGE_METADATA) return VSL_STATUS_ARGUMENT;
    if (n > PTRDIFF_MAX / sizeof(*steps)) return VSL_STATUS_RANGE;
    return guarded([&]() -> vsl_status {
        auto group = pkg->groups.find(view(*package_name));
        if (group == pkg->groups.end()) return VSL_STATUS_NOT_FOUND;
        const auto& symbols = kind == VSL_PACKAGE_ROOT ? group->second.roots : group->second.metadata;
        auto pos = symbols.find(view(*name));
        if (pos == symbols.end()) return VSL_STATUS_NOT_FOUND;
        return follow(pkg, pos->second, steps, n, out);
    });
}

vsl_status VSL_CALL resolve(const vsl_package* pkg, size_t index, uint32_t kind, const vsl_string* name,
                            const vsl_package_step* steps, size_t n, vsl_package_hit* out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = {SIZE_MAX, 0};
    if (!pkg || !name || !valid_text(*name) || (n && !steps)) return VSL_STATUS_ARGUMENT;
    if (index >= pkg->sources.size() || n > PTRDIFF_MAX / sizeof(*steps)) return VSL_STATUS_RANGE;
    return guarded([&]() -> vsl_status {
        const auto& source = pkg->sources[index];
        if (kind == VSL_PACKAGE_METADATA && numeric(view(*name))) {
            auto it = source.local.find(view(*name));
            if (it == source.local.end()) return VSL_STATUS_NOT_FOUND;
            return follow(pkg, it->second, steps, n, out);
        }
        vsl_package_hit hit{};
        auto s = find(pkg, &source.origin.package_name, kind, name, nullptr, 0, &hit);
        if (!s) return follow(pkg, hit, steps, n, out);
        if (s != VSL_STATUS_NOT_FOUND || kind != VSL_PACKAGE_ROOT) return s;
        for (auto group : source.imports) {
            auto it = group->roots.find(view(*name));
            if (it == group->roots.end()) continue;
            if (hit.entry && hit.input_index != it->second.input_index) return VSL_STATUS_CONFLICT;
            hit = it->second;
        }
        if (!hit.entry) return VSL_STATUS_NOT_FOUND;
        return follow(pkg, hit, steps, n, out);
    });
}

vsl_status VSL_CALL local_metadata(const vsl_package* pkg, size_t index, const vsl_string* digits,
                                   vsl_entry_id* out) noexcept {
    if (!out) return VSL_STATUS_ARGUMENT;
    *out = 0;
    if (!pkg || !digits || !valid_text(*digits) || !numeric(view(*digits))) return VSL_STATUS_ARGUMENT;
    if (index >= pkg->sources.size()) return VSL_STATUS_RANGE;
    const auto& local = pkg->sources[index].local;
    auto it = local.find(view(*digits));
    if (it == local.end()) return VSL_STATUS_NOT_FOUND;
    *out = it->second.entry;
    return VSL_STATUS_OK;
}
}

namespace vsl::abi {
const vsl_package_api& package_api() noexcept {
    static constexpr vsl_package_api table = {
        {sizeof(table), VSL_API_MAJOR, VSL_API_MINOR, VSL_MODULE_PACKAGE},
        create, retain<vsl_package>, release<vsl_package>, count, at, find, local_metadata, resolve
    };
    return table;
}
}
