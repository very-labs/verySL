#include "offline_steps.hpp"

#include "vsl/ext/ue_asset/data_block.hpp"
#include "vsl/text/parser.hpp"

#include <algorithm>
#include <cstddef>
#include <map>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset::offline {
namespace {

constexpr std::string_view string_table = "/Script/Engine.StringTable";

u32 field(const Model& m, u32 parent, std::string_view key) {
    if (!parent) return 0;
    u32 result = 0;
    for (auto id : m.container_entries(m.body_container_of(parent))) {
        const auto& e = m.entries[id];
        if (!e.head || m.format_ref(e.head) != key) continue;
        if (result || !e.tail || m.tails[e.tail].kind != TailKind::Bind) return 0;
        result = id;
    }
    return result;
}

bool is_string(const Model& m, u32 entry) {
    return entry && m.values[m.value_of_entry(entry)].kind == ValueKind::String;
}

std::string_view string_at(const Model& m, u32 entry) {
    return m.str(static_cast<u32>(m.values[m.value_of_entry(entry)].payload));
}

bool protected_field(const CodecWireSpec& wire) {
    return wire.kind == "Bytes" || wire.kind == "Custom" || std::ranges::any_of(wire.children, protected_field);
}

bool writable_value(const CodecWireSpec& wire) {
    return wire.kind != "PackageIndex" && wire.kind != "Guid" && wire.kind != "NameProperty" &&
           std::ranges::all_of(wire.children, writable_value);
}

Model isolated(const Model& src, u32 id) {
    Model m;
    const auto value = m.clone_value_from(src, id);
    m.root_entries.push_back(m.add_entry({.tail = m.add_tail({TailKind::Bare, value})}));
    return m;
}

struct Tail {
    State& state;
    size_t index;
    Model m;
    const CodecSchemaSpec* schema = nullptr;
    u32 root = 0;

    bool read(std::string_view name) {
        if (!state.options.codecs) return state.fail("native editing requires a codec registry");
        const auto& e = state.pkg.exports[index];
        TaggedPropertyBlock props;
        std::span<const u8> tail;
        if (!read_export_properties(state.pkg, e, e.raw_tail, props, tail, state.error)) return false;
        const auto result = state.options.codecs->read_export_tail(state.pkg, e, tail, &m);
        if (result.status != TailReadResult::Status::Decoded || result.target != state.class_path(index) ||
            result.schema != name || m.root_entries.size() != 1)
            return state.fail("expected an exact native class and schema: " + std::string(name) + " " + result.error);
        root = m.root_entries.front();
        schema = state.options.codecs->find_for_class(result.target);
        return schema || state.fail("missing native schema");
    }

    bool write() {
        std::vector<u8> next;
        return rewrite_ue_uasset_export_tail(state.bytes, index, *state.options.codecs, m, next, state.error, state.options.read) &&
               state.commit(std::move(next));
    }
};

struct StringMap {
    u32 body = 0;
    std::vector<u32> order;
    std::map<std::string, u32, std::less<>> entries;

    bool read(const Model& m, u32 entry) {
        if (!entry || !(body = m.body_container_of(entry)) || m.containers[body].kind != ContainerKind::Bracket) return false;
        for (auto id : m.container_entries(body)) {
            const auto key = field(m, id, "key");
            if (!is_string(m, key) || string_at(m, key).empty() || !field(m, id, "val") ||
                !entries.emplace(string_at(m, key), id).second) return false;
            order.push_back(id);
        }
        return true;
    }

    void finish(Model& m) {
        std::erase_if(order, [&](auto id) { return !entries.contains(string_at(m, field(m, id, "key"))); });
        const auto [offset, count] = m.push_chld(order);
        m.containers[body].entries_off = offset;
        m.containers[body].entries_cnt = count;
    }
};

struct Strings {
    StringMap rows, metadata;
    bool notes = false;
    u32 entries = 0;

    bool read(const Model& m, u32 root) {
        for (std::string_view key : {"Entries", "EntriesWithNotes", "FilteredEntries"}) {
            if (const auto id = field(m, root, key)) {
                if (entries) return false;
                entries = id;
                notes = key == "EntriesWithNotes";
            }
        }
        if (!is_string(m, field(m, root, "TableNamespace")) || !rows.read(m, entries) ||
            !metadata.read(m, field(m, root, "Metadata"))) return false;
        for (auto id : rows.order) {
            const auto val = field(m, id, "val");
            if (notes ? !is_string(m, field(m, val, "Source")) || !is_string(m, field(m, val, "DevNotes"))
                      : !is_string(m, val)) return false;
        }
        return std::ranges::all_of(metadata.entries, [&](const auto& item) { return rows.entries.contains(item.first); });
    }
};

u32 select(const Model& m, u32 entry, const CodecWireSpec*& spec, const Model& plan, u32 path) {
    if (path >= plan.values.size() || plan.values[path].kind != ValueKind::Container) return 0;
    const auto id = u32(plan.values[path].payload);
    const auto selectors = plan.container_entries(id);
    if (plan.containers[id].kind != ContainerKind::Bracket || selectors.empty() || selectors.size() > 8) return 0;
    for (auto item : selectors) {
        const auto& selector = plan.values[plan.value_of_entry(item)];
        if (spec->kind == "Record") {
            if (selector.kind != ValueKind::String) return 0;
            const auto name = plan.str(u32(selector.payload));
            const auto it = std::ranges::find(spec->member_names, name);
            if (it == spec->member_names.end()) return 0;
            entry = field(m, entry, name);
            spec = &spec->children[it - spec->member_names.begin()];
        } else if (spec->kind == "ArrayProperty") {
            const auto rows = m.container_entries(m.body_container_of(entry));
            if (selector.kind != ValueKind::Int || selector.payload >= rows.size()) return 0;
            entry = rows[selector.payload];
            spec = &spec->children.front();
        } else if (spec->kind == "MapProperty") {
            u32 match = 0;
            for (auto pair : m.container_entries(m.body_container_of(entry))) {
                const auto key = field(m, pair, "key");
                if (!key) return 0;
                const auto& v = m.values[m.value_of_entry(key)];
                if (v.kind != selector.kind) continue;
                if (v.kind == ValueKind::Int ? v.payload == selector.payload :
                    v.kind == ValueKind::String && m.str(u32(v.payload)) == plan.str(u32(selector.payload))) {
                    if (match) return 0;
                    match = field(m, pair, "val");
                }
            }
            entry = match;
            spec = &spec->children.back();
        } else return 0;
        if (!entry) return 0;
    }
    return entry;
}

bool set_native(Tail& tail, const ApplyStep& step) {
    auto& s = tail.state;
    const auto& source = s.plan.values;
    if (!tail.read(step.get("Schema"))) return false;
    const auto key = step.get("Field");
    const auto& fields = tail.schema->fields;
    const auto spec = std::ranges::find(fields, key, &CodecFieldSpec::name);
    auto entry = field(tail.m, tail.root, key);
    if (!entry || spec == fields.end() || !spec->plan_writable || protected_field(spec->wire) ||
        !step.value_id || step.value_id >= source.values.size())
        return s.fail("inactive, unknown or protected native field: " + std::string(key));
    auto& m = tail.m;
    const bool table = tail.schema->target_class == string_table;
    Strings before;
    if (table && (!before.read(m, tail.root) || (entry != before.entries && key != "TableNamespace")))
        return s.fail("invalid or protected string table field");
    const auto* selected = &spec->wire;
    if (step.fields.contains("Path")) {
        entry = select(m, entry, selected, source, step.path_id);
        if (!entry) return s.fail("native path is ambiguous, missing or incompatible with the layout");
    }
    if (!writable_value(*selected)) return s.fail("native replacement includes a protected identity or reference");
    if (isolated(m, m.value_of_entry(entry)).structural_equals(isolated(source, step.value_id))) return true;
    if (s.verify) return s.fail("native field mismatch");
    const auto value = m.clone_value_from(source, step.value_id);
    m.tails[m.entries[entry].tail].a = value;
    if (table) {
        Strings after;
        if (!after.read(m, tail.root) || !std::ranges::all_of(before.rows.entries, [&](const auto& item) {
                return after.rows.entries.contains(item.first);
            })) return s.fail("expected valid string entries; use RemoveString to delete keys");
        s.text_changed = true;
    }
    return tail.write();
}

}

bool native(State& s, const ApplyStep& step) {
    const auto* targets = s.find(step.get("Target"));
    if (!targets || targets->empty()) return s.fail("unbound native target");
    for (auto index : *targets) {
        Tail tail{s, index, {}};
        if (!set_native(tail, step)) return false;
    }
    return true;
}

bool string_entries(State& s, std::span<const ApplyStep> steps) {
    if (s.plan.asset_class != string_table) return s.fail("expected a string table");
    Tail tail{s, s.asset, {}};
    if (!tail.read("StringTableTail")) return false;
    auto& m = tail.m;
    Strings data;
    if (!data.read(m, tail.root)) return s.fail("invalid or ambiguous string table");
    auto pattern = text::parse_text(data.notes ? R"(Row = [{ key = "", val = { Source = "", DevNotes = "" } }])"
                                               : R"(Row = [{ key = "", val = "" }])");
    if (pattern.diags.has_errors()) return s.fail("invalid string entry template");
    const auto& shape = pattern.model;
    const auto row = shape.container_entries(shape.body_container_of(shape.root_entries.front())).front();
    bool dirty = false;
    const auto set = [&](u32 entry, std::string_view value) {
        if (string_at(m, entry) != value) {
            m.values[m.value_of_entry(entry)].payload = m.intern_string(value);
            dirty = true;
        }
    };
    std::set<std::string_view> seen;
    for (const auto& step : steps) {
        const auto key = step.get("Key");
        if (key.empty() || !seen.insert(key).second) return s.fail(step.id + ": empty or duplicate string key");
        const auto it = data.rows.entries.find(key);
        if (step.kind == "RemoveString") {
            if (s.verify) {
                if (it != data.rows.entries.end() || data.metadata.entries.contains(key)) return s.fail(step.id + ": key still present");
            } else {
                if (it == data.rows.entries.end()) return s.fail(step.id + ": missing string key");
                data.rows.entries.erase(it);
                data.metadata.entries.erase(std::string(key));
                dirty = true;
            }
            continue;
        }
        if (!data.notes && step.fields.contains("Notes")) return s.fail(step.id + ": this version does not serialize Notes");
        u32 id;
        if (it != data.rows.entries.end()) id = it->second;
        else {
            if (s.verify) return s.fail(step.id + ": missing string entry");
            id = m.clone_entry_from(shape, row);
            set(field(m, id, "key"), key);
            data.rows.order.push_back(id);
            data.rows.entries.emplace(key, id);
        }
        const auto value = field(m, id, "val");
        set(data.notes ? field(m, value, "Source") : value, step.get("Value"));
        if (step.fields.contains("Notes")) set(field(m, value, "DevNotes"), step.get("Notes"));
        if (s.verify && dirty) return s.fail(step.id + ": mismatched string or developer notes");
    }
    if (!dirty) return true;
    s.text_changed = true;
    data.rows.finish(m);
    data.metadata.finish(m);
    return tail.write();
}

}
