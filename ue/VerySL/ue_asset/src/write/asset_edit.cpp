#include "package/asset_view.hpp"
#include "package/asset_imports.hpp"
#include "package/field_codec.hpp"
#include "package/projection.hpp"
#include "vsl/ext/ue_asset/asset_index.hpp"
#include "vsl/ext/ue_asset/package_edit.hpp"
#include "vsl/model/hash.hpp"
#include "vsl/text/parser.hpp"

#include <algorithm>
#include <cstddef>
#include <exception>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace vsl::ext::ue_asset::detail {
namespace {

u32 destination(const Model& fields, std::size_t imports, const AssetBinding& binding) {
    auto id = fields.root_entries.at(1 + imports + binding.object);
    for (const auto& step : binding.field) {
        if (auto* name = std::get_if<std::string>(&step)) id = asset::member(fields, id, *name);
        else {
            auto items = fields.container_entries(fields.body_container_of(id));
            const auto index = std::get<std::size_t>(step);
            id = index < items.size() ? items[index] : 0;
        }
        if (!id) break;
    }
    return id;
}

struct References {
    const PackageData& pkg;
    std::map<std::string, i32, std::less<>> ids{};

    bool lookup(std::string_view path, i32& result) {
        if (path == "null") { result = 0; return true; }
        if (ids.empty()) {
            asset::Writer writer{pkg, nullptr, nullptr, nullptr, false};
            writer.collect();
            auto add = [&](i32 id) {
                const auto [it, unique] = ids.emplace(writer.ref(id), id);
                if (!unique) it->second = 0;
            };
            for (std::size_t i = 0; i < pkg.exports.size(); ++i) add(i32(i + 1));
            for (std::size_t i = 0; i < pkg.imports.size(); ++i) {
                const auto id = -i32(i + 1);
                if (!asset_object_path(pkg, id).empty()) add(id);
            }
        }
        if (path.starts_with("./")) path.remove_prefix(2);
        const auto it = ids.find(path);
        if (it == ids.end() || !it->second) return false;
        result = it->second;
        return true;
    }

    bool assign(Model& fields, u32 dest, i32 index) const {
        const auto wire = fields.value_of_entry(dest);
        if (!wire) return false;
        const auto& old = fields.values[wire];
        if (old.kind == ValueKind::Int) {
            fields.tails[fields.initializer_of(fields.entries[dest])].a = fields.add_value({u64(i64(index)), 0, ValueKind::Int});
            return true;
        }
        if (old.kind == ValueKind::String) {
            const auto s = fields.str(u32(old.payload));
            if (!s.starts_with("Export:") && !s.starts_with("Import:")) return false;
        } else if (old.kind != ValueKind::Null && (old.kind != ValueKind::Ref || fields.format_ref(u32(old.payload)) != "null")) return false;
        const auto value = text::parse_text("Value = " + field_detail::object_ref(pkg, index));
        if (value.diags.has_errors() || value.model.root_entries.size() != 1) return false;
        const auto replacement = fields.clone_value_from(value.model, value.model.value_of_entry(value.model.root_entries.front()));
        fields.tails[fields.initializer_of(fields.entries[dest])].a = replacement;
        return true;
    }
};

bool null_entry(const Model& m, u32 entry) {
    const auto id = m.value_of_entry(entry);
    if (!id || !m.entries[entry].head) return false;
    const auto& v = m.values[id];
    return v.kind == ValueKind::Null || (v.kind == ValueKind::Ref && m.format_ref(u32(v.payload)) == "null");
}

bool empty_reference(const Model& m, u32 entry) {
    if (null_entry(m, entry)) return true;
    if (!m.entries[entry].head) return false;
    const auto name = m.format_ref(m.entries[entry].head);
    if (name == "BoundObjectPinName") {
        const auto value = m.value_of_entry(entry);
        return value && m.values[value].kind == ValueKind::String && m.str(u32(m.values[value].payload)) == "None";
    }
    if (name != "ResolveParamsProperty" && name != "BoundObjectProperty") return false;
    const auto path = asset::member(m, entry, "Path"), owner = asset::member(m, entry, "Owner");
    const auto cid = path ? m.body_container_of(path) : 0;
    return cid && owner && m.containers[cid].kind == ContainerKind::Bracket && m.container_entries(cid).empty() &&
           m.container_entries(m.body_container_of(entry)).size() == 2 && null_entry(m, owner);
}

bool transfer_cache(const Model& base, std::span<const u32> a, const Model& edited, std::span<const u32> b,
                    Model& fields, u32 container) {
    const auto wire = fields.container_entries(container);
    if (wire.size() != a.size() || (a.size() + 1 != b.size() && b.size() + 1 != a.size())) return false;
    const bool removed = a.size() > b.size();
    const auto count = removed ? b.size() : a.size();
    size_t n = 0;
    while (n < count && hash_entry(base, a[n]) == hash_entry(edited, b[n])) ++n;
    for (size_t i = n; i < count; ++i)
        if (hash_entry(base, a[i + removed]) != hash_entry(edited, b[i + !removed])) return false;
    std::vector<u32> items(wire.begin(), wire.end());
    if (removed) {
        if (!empty_reference(base, a[n]) || !empty_reference(fields, wire[n])) return false;
        items.erase(items.begin() + n);
    } else {
        if (!empty_reference(edited, b[n])) return false;
        items.insert(items.begin() + n, fields.clone_entry_from(edited, b[n]));
    }
    const auto [offset, size] = fields.push_chld(items);
    fields.containers[container].entries_off = offset;
    fields.containers[container].entries_cnt = size;
    return true;
}

bool transfer_object_keys(const Model& source, std::span<const u32> items, bool restoring,
                          Model& fields, u32 dest, References& references) {
    std::string text = "Value = [";
    for (auto item : items) {
        const auto key = asset::member(source, item, "key"), val = asset::member(source, item, "val");
        if (!key || !val || !null_entry(source, val)) return false;
        const auto id = source.value_of_entry(key);
        i32 index;
        if (!id || source.values[id].kind != ValueKind::Ref || !references.lookup(source.format_ref(u32(source.values[id].payload)), index) || !index)
            return false;
        if (restoring) {
            if (item != items.front()) text += ", ";
            text += "{ key = " + field_detail::object_ref(references.pkg, index) + ", val = null }";
        }
    }
    const auto parsed = text::parse_text(text + "]");
    if (parsed.diags.has_errors() || parsed.model.root_entries.size() != 1) return false;
    const auto replacement = fields.clone_value_from(parsed.model, parsed.model.value_of_entry(parsed.model.root_entries.front()));
    fields.tails[fields.initializer_of(fields.entries[dest])].a = replacement;
    return true;
}

bool transfer(const Model& base, u32 from, const Model& edited, u32 to, Model& fields, u32 dest, References& references) {
    if (hash_entry(base, from) == hash_entry(edited, to)) return true;
    const auto old = base.value_of_entry(from), next = edited.value_of_entry(to), wire = fields.value_of_entry(dest);
    if (!old || !next || !wire) return false;
    const auto original = hash_value(base, old);
    if (original == hash_value(edited, next)) return false;
    const bool direct = original == hash_value(fields, wire);
    const auto& value = edited.values[next];
    if (value.kind == ValueKind::Ref || value.kind == ValueKind::Null) {
        const auto path = value.kind == ValueKind::Null ? std::string("null") : edited.format_ref(u32(value.payload));
        if (path != "true" && path != "false") {
            i32 index;
            return references.lookup(path, index) && references.assign(fields, dest, index);
        }
    }
    if (value.kind == ValueKind::Container) {
        if (base.values[old].kind != ValueKind::Container) return false;
        const auto a = base.container_entries(base.body_container_of(from));
        const auto b = edited.container_entries(edited.body_container_of(to));
        if (a.empty() != b.empty() && edited.containers[value.payload].kind == ContainerKind::Bracket) {
            const auto& model = a.empty() ? edited : base;
            const auto items = a.empty() ? b : a;
            const auto key = asset::member(model, items.front(), "key");
            const auto first = key ? model.value_of_entry(key) : 0;
            if (first && model.values[first].kind == ValueKind::Ref)
                return transfer_object_keys(model, items, a.empty(), fields, dest, references);
            if (items.size() == 1 && base.entries[from].head && edited.entries[to].head &&
                base.format_ref(base.entries[from].head) == "Paths" && edited.format_ref(edited.entries[to].head) == "Paths" &&
                asset::member(model, items.front(), "BindingReference")) {
                const auto replacement = fields.clone_value_from(edited, next);
                if (!b.empty()) {
                    const auto entry = fields.container_entries(u32(fields.values[replacement].payload)).front();
                    const auto ref = asset::member(fields, entry, "BindingReference");
                    const auto parent = ref ? asset::member(fields, ref, "MemberParent") : 0;
                    const auto id = parent ? fields.value_of_entry(parent) : 0;
                    if (!id) return false;
                    if (fields.values[id].kind == ValueKind::Ref) {
                        i32 index;
                        if (!references.lookup(fields.format_ref(u32(fields.values[id].payload)), index) || index > 0) return false;
                        if (index) {
                            fields.values[id] = {0, 0, ValueKind::Null};
                            if (!references.assign(fields, parent, index)) return false;
                        }
                    } else if (fields.values[id].kind != ValueKind::Null) return false;
                }
                fields.tails[fields.initializer_of(fields.entries[dest])].a = replacement;
                return true;
            }
        }
        if (((a.size() == 1 && b.size() == 2) || (a.size() == 2 && b.size() == 1)) &&
            references.pkg.summary.ue4_version == 518 && !references.pkg.summary.ue5_version &&
            references.pkg.summary.find_custom_version("Niagara") == 51 &&
            base.entries[from].head && edited.entries[to].head && edited.containers[value.payload].kind == ContainerKind::Bracket) {
            const auto name = base.format_ref(base.entries[from].head);
            if ((name == "UserParameterRedirects" || name == "SortedParameterOffsets" || name == "UObjects") &&
                name == edited.format_ref(edited.entries[to].head)) {
                const auto cid = fields.body_container_of(dest);
                if (!cid || fields.container_entries(cid).size() != a.size() || base.entries[a.front()].head) return false;
                Model prototype;
                const auto first = prototype.clone_entry_from(fields, fields.container_entries(cid).front());
                std::vector<u32> rows;
                for (auto item : b) {
                    const auto row = fields.clone_entry_from(prototype, first);
                    if (edited.entries[item].head || !transfer(base, a.front(), edited, item, fields, row, references)) return false;
                    rows.push_back(row);
                }
                const auto [offset, count] = fields.push_chld(rows);
                fields.containers[cid].entries_off = offset;
                fields.containers[cid].entries_cnt = count;
                return true;
            }
        }
        if (a.size() != b.size() && base.entries[from].head && edited.entries[to].head &&
            base.format_ref(base.entries[from].head) == "SkeletalBodySetups" && edited.format_ref(edited.entries[to].head) == "SkeletalBodySetups" &&
            ((a.size() == 1 && b.empty()) || (a.empty() && b.size() == 1))) {
            const auto& m = b.empty() ? base : edited;
            const auto id = m.value_of_entry(b.empty() ? a.front() : b.front());
            i32 index;
            if (!id || m.values[id].kind != ValueKind::Ref || !references.lookup(m.format_ref(u32(m.values[id].payload)), index) || index <= 0)
                return false;
            const auto parsed = text::parse_text(b.empty() ? "Value = []" : "Value = [" + field_detail::object_ref(references.pkg, index) + "]");
            if (parsed.diags.has_errors() || parsed.model.root_entries.size() != 1) return false;
            const auto replacement = fields.clone_value_from(parsed.model, parsed.model.value_of_entry(parsed.model.root_entries.front()));
            fields.tails[fields.initializer_of(fields.entries[dest])].a = replacement;
            return true;
        }
        if (a.size() != b.size() && base.entries[from].head && edited.entries[to].head &&
            base.format_ref(base.entries[from].head) == "Fields" && edited.format_ref(edited.entries[to].head) == "Fields" &&
            ((a.size() == 1 && b.empty()) || (a.empty() && b.size() == 1))) {
            const auto& m = b.empty() ? base : edited;
            const auto field = b.empty() ? a.front() : b.front();
            const auto ref = m.value_of_entry(field);
            if (m.entries[field].head && m.format_ref(m.entries[field].head) == "Section" && ref && m.values[ref].kind == ValueKind::Ref) {
                i32 index;
                if (!references.lookup(m.format_ref(u32(m.values[ref].payload)), index) || index <= 0) return false;
                const auto literal = b.empty() ? std::string("{}") : "{ Section = " + field_detail::object_ref(references.pkg, index) + " }";
                const auto parsed = text::parse_text("Value = " + literal);
                if (parsed.diags.has_errors() || parsed.model.root_entries.size() != 1) return false;
                const auto replacement = fields.clone_value_from(parsed.model, parsed.model.value_of_entry(parsed.model.root_entries.front()));
                fields.tails[fields.initializer_of(fields.entries[dest])].a = replacement;
                return true;
            }
        }
        if (a.size() != b.size() && !direct && edited.containers[value.payload].kind == ContainerKind::Brace)
            return transfer_cache(base, a, edited, b, fields, fields.body_container_of(dest));
        if (a.size() == 1 && b.size() == 1 && base.format_ref(base.entries[from].head) == "HitObjectHandle" &&
            edited.format_ref(edited.entries[to].head) == "HitObjectHandle" &&
            ((asset::member(base, from, "Actor") == a.front() && asset::member(edited, to, "ReferenceObject") == b.front()) ||
             (asset::member(base, from, "ReferenceObject") == a.front() && asset::member(edited, to, "Actor") == b.front()))) {
            const auto inner = fields.container_entries(fields.body_container_of(dest));
            if (inner.size() != 1) return false;
            const auto entry = inner.front();
            if (!transfer(base, a.front(), edited, b.front(), fields, entry, references)) return false;
            const auto renamed = fields.clone_entry_from(edited, b.front());
            fields.entries[entry].head = fields.entries[renamed].head;
            return true;
        }
        if (a.size() == 3 && b.size() == 3 && asset::member(base, from, "UserParameterRedirects") == a[0] &&
            asset::member(edited, to, "UserParameterRedirects") == b[0] && asset::member(base, from, "SortedParameterOffsets") == a[1] &&
            asset::member(edited, to, "SortedParameterOffsets") == b[1] &&
            ((asset::member(base, from, "UObjects") == a[2] && asset::member(edited, to, "ParameterData") == b[2]) ||
             (asset::member(base, from, "ParameterData") == a[2] && asset::member(edited, to, "UObjects") == b[2]))) {
            const auto cid = fields.body_container_of(dest);
            if (fields.container_entries(cid).size() != 3) return false;
            for (size_t i = 0; i < 2; ++i)
                if (!transfer(base, a[i], edited, b[i], fields, fields.container_entries(cid)[i], references)) return false;
            const auto last = fields.clone_entry_from(edited, b[2]);
            fields.chld[fields.containers[cid].entries_off + 2] = last;
            return true;
        }
        if (a.size() == b.size() && std::ranges::equal(a, b, [&](u32 x, u32 y) {
                if (!base.entries[x].head || !edited.entries[y].head) return base.entries[x].head == edited.entries[y].head;
                return base.format_ref(base.entries[x].head) == edited.format_ref(edited.entries[y].head);
            })) {
            const auto container = fields.body_container_of(dest);
            if (fields.container_entries(container).size() != a.size()) return false;
            if (!direct && a.size() > 1 && a.size() <= 256 && !base.entries[a.front()].head &&
                asset::member(base, a.front(), "ScriptStruct") && asset::member(base, a.front(), "Fields")) {
                std::map<u64, u32> records;
                for (std::size_t i = 0; i < a.size(); ++i) records.emplace(hash_entry(base, a[i]), fields.container_entries(container)[i]);
                std::vector<u32> order;
                for (auto entry : b) {
                    const auto it = records.find(hash_entry(edited, entry));
                    if (it == records.end()) break;
                    order.push_back(it->second);
                    records.erase(it);
                }
                if (order.size() == a.size()) {
                    std::ranges::copy(order, fields.chld.begin() + fields.containers[container].entries_off);
                    return true;
                }
            }
            for (std::size_t i = 0; i < a.size(); ++i)
                if (!transfer(base, a[i], edited, b[i], fields, fields.container_entries(container)[i], references)) return false;
            return true;
        }
    }
    if (!direct) return false;
    const auto replacement = fields.clone_value_from(edited, next);
    fields.tails[fields.initializer_of(fields.entries[dest])].a = replacement;
    return true;
}

struct Change { const AssetBinding* binding; u32 before, after; };

std::string prototype(const Model& m, u32 id) {
    const auto& tail = m.tails[m.entries[id].tail];
    if (tail.kind != TailKind::Typed || m.types[tail.a].kind != TypeKind::Named) return {};
    return m.format_ref(m.types[tail.a].a);
}

void scope_paths(const Model& model, auto&& visit) {
    std::vector<std::string> paths(model.entries.size());
    for (const auto& entry : model.scope_entries()) {
        auto& key = paths[entry.entry_id];
        if (entry.parent_id) key = paths[entry.parent_id] + '.';
        key += model.scope_name(entry);
        visit(key, entry.entry_id);
    }
}

bool cache_change(const PackageData& pkg, const Model& base, const Model& edited, const AssetBindings& bindings,
                  const PackageEditReceipt* undo, ExportRewrite& edit, std::string& error) {
    const auto& full = undo ? edited : base;
    struct Occurrences { u32 id = 0, remaining = 0; };
    std::map<std::string, Occurrences> extra;
    bool matched = true;
    scope_paths(full, [&](const auto& path, u32 id) {
        auto& item = extra[path];
        item.id = ++item.remaining == 1 ? id : 0;
    });
    scope_paths(undo ? base : edited, [&](const auto& path, u32) {
        auto it = extra.find(path);
        if (it == extra.end()) matched = false;
        else if (!--it->second.remaining) extra.erase(it);
    });
    if (!matched || extra.size() != 1) return false;
    const auto& [path, item] = *extra.begin();
    const auto id = item.id;
    if (!id || !null_entry(full, id)) return false;
    size_t index, ordinal;
    if (undo) {
        if (!undo->removed_property(index, ordinal)) return false;
    } else {
        const auto it = bindings.find(path);
        if (it == bindings.end() || it->second.parent) return false;
        const auto& steps = it->second.field;
        if (steps.size() != 2 || !std::holds_alternative<std::string>(steps[0]) ||
            std::get<std::string>(steps[0]) != "Properties" || !std::holds_alternative<size_t>(steps[1])) return false;
        index = it->second.object;
        ordinal = std::get<size_t>(steps[1]);
    }
    const auto name = full.format_ref(full.entries[id].head);
    return prepare_field_edit(pkg, index, {name, 0, "ObjectProperty", full, full.value_of_entry(id), nullptr,
                                          true, ordinal, undo, true}, edit, error);
}

bool collect(const Model& base, const Model& edited, const AssetBindings& bindings, std::vector<Change>& changes) {
    auto index = [&](const Model& model) {
        std::map<const AssetBinding*, u32> result;
        scope_paths(model, [&](const auto& key, u32 id) {
            const auto it = bindings.find(key);
            if (it != bindings.end()) result.emplace(&it->second, id);
        });
        return result;
    };
    const auto before = index(base), after = index(edited);
    for (const auto& [binding, a] : before) {
        const auto it = after.find(binding);
        if (it == after.end() && base.format_ref(base.entries[a].head) == "SpriteCollisionDomain") continue;
        if (it == after.end()) return false;
        const auto b = it->second;
        if (binding->parent ? prototype(base, a) != prototype(edited, b) : hash_entry(base, a) != hash_entry(edited, b))
            changes.push_back({binding, a, b});
    }
    return !changes.empty();
}
}

bool rewrite_asset(std::span<const u8> original, std::string_view path, const Model& edited, std::vector<u8>& out,
                   std::string& error, const CodecRegistry* codecs, const PackageReadOptions& opts) try {
    const auto digest = package_blake3(original);
    PackageData pkg;
    Model base;
    AssetBindings bindings;
    auto project = [&](Model& model, AssetBindings* paths = nullptr) {
        return project_asset(pkg, path, digest, codecs, model, error, paths);
    };
    if (!read_ue_uasset(original, pkg, error, opts) || !project(base, &bindings)) return false;
    if (base.structural_equals(edited)) {
        if (opts.undo) { error = "undo requires a matching inverse asset edit"; return false; }
        std::vector<u8> copy(original.begin(), original.end());
        out.swap(copy);
        return true;
    }
    Model qualified = edited;
    asset::Imports::qualify(base);
    asset::Imports::qualify(qualified);
    if (!base.frame_equals(qualified)) {
        error = "asset package path, using or SourceBlake3 mismatch"; return false;
    }
    auto publish = [&](std::vector<u8>& candidate) {
        Model check;
        if (!read_ue_uasset(candidate, pkg, error, opts) || !project(check)) return false;
        if (!check.structural_equals(edited)) {
            error = "unsupported or unconsumed asset edit after package re-read"; return false;
        }
        out.swap(candidate);
        return true;
    };
    std::vector<u8> candidate;
    std::vector<Change> changes;
    if (!collect(base, qualified, bindings, changes)) {
        ExportRewrite edit;
        if (!cache_change(pkg, base, qualified, bindings, opts.undo, edit, error)) {
            error = "unsupported asset edit: preserve object identities and bound fields"; return false;
        }
        return rewrite_ue_uasset_exports(original, std::span(&edit, 1), candidate, error, opts) && publish(candidate);
    }
    Model fields;
    constexpr std::string_view internal = "/ue/fields";
    if (!project_edit(pkg, internal, digest, PackageEditView::Fields, codecs, fields, error)) return false;
    References references{pkg};
    for (const auto& change : changes) {
        const auto dest = destination(fields, pkg.imports.size(), *change.binding);
        if (dest && change.binding->parent) {
            const auto& exp = pkg.exports[change.binding->object];
            const auto name = prototype(qualified, change.after);
            i32 target;
            if (!references.lookup(name, target)) { error = "unknown parent object: " + name; return false; }
            if (target == (exp.template_index ? exp.template_index : exp.class_index)) target = 0;
            if (!references.assign(fields, dest, target)) { error = "invalid parent reference"; return false; }
        } else if (!dest || !transfer(base, change.before, qualified, change.after, fields, dest, references)) {
            error = "unavailable or read-only asset value on " + pkg.exports[change.binding->object].object_name + "." +
                    base.format_ref(base.entries[change.before].head); return false;
        } else if (const auto name = base.format_ref(base.entries[change.before].head); name == "bHasStaticPermutationResource" ||
                   (name == "BodySetup" && asset_object_path(pkg, pkg.exports[change.binding->object].class_index) == "/Script/Paper2D.PaperSprite")) {
            const auto& steps = change.binding->field;
            if (steps.size() != 2 || !std::holds_alternative<std::string>(steps[0]) || std::get<std::string>(steps[0]) != "Properties" ||
                !std::holds_alternative<size_t>(steps[1])) { error = "invalid layout binding"; return false; }
            ExportRewrite edit;
            const auto* type = name == "BodySetup" ? "ObjectProperty" : "BoolProperty";
            if (!prepare_field_edit(pkg, change.binding->object, {name, 0, type, fields, fields.value_of_entry(dest),
                    nullptr, true, std::get<size_t>(steps[1]), opts.undo}, edit, error)) return false;
            return rewrite_ue_uasset_exports(original, std::span(&edit, 1), candidate, error, opts) && publish(candidate);
        }
    }
    base = {};
    qualified = {};
    pkg = {};
    if (!rewrite_ue_edit_model(original, internal, fields, candidate, error, codecs, opts)) return false;
    fields = {};
    return publish(candidate);
} catch (const std::exception& ex) {
    error = "invalid asset edit: " + std::string(ex.what());
    return false;
}
}
