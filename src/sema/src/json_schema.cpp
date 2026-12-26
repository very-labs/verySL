#include "vsl/sema/json_schema.hpp"

#include "vsl/json/json.hpp"

#include <cstring>
#include <optional>
#include <string_view>

namespace vsl::sema {

namespace {

std::optional<double> number_of_value(const Model& m, u32 val_id) {
    if (val_id == kNullId) return std::nullopt;
    const auto& v = m.values[val_id];
    if (v.kind == ValueKind::Int) return static_cast<double>(static_cast<i64>(v.payload));
    if (v.kind == ValueKind::Float) {
        double d = 0.0;
        std::memcpy(&d, &v.payload, sizeof(d));
        return d;
    }
    return std::nullopt;
}

bool has_mount(const Model& m, const EntryRec& e, std::string_view tag) {
    for (u32 mid : m.expanded_mounts(e.mounts_off, e.mounts_cnt)) {
        const auto& mt = m.mounts[mid];
        if (mt.path != kNullId && m.format_ref(mt.path) == tag) return true;
    }
    return false;
}

void apply_mount_constraints(const Model& m, const EntryRec& e, json::Value& schema) {
    for (u32 mid : m.expanded_mounts(e.mounts_off, e.mounts_cnt)) {
        const auto& mt = m.mounts[mid];
        if (mt.path == kNullId || mt.payload_kind != MountPayloadKind::Container) continue;
        const std::string tag = m.format_ref(mt.path);
        const bool is_range = (tag == "Range");
        const bool is_length = (tag == "Length");
        if (!is_range && !is_length) continue;
        for (u32 cid : m.container_entries(mt.payload)) {
            const auto& ce = m.entries[cid];
            if (ce.head == kNullId) continue;
            const std::string key = m.format_ref(ce.head);
            auto num = number_of_value(m, m.value_of_entry(ce));
            if (!num) continue;
            if (is_range && key == "min") schema.set("minimum", json::Value::number(*num));
            if (is_range && key == "max") schema.set("maximum", json::Value::number(*num));
            if (is_length && key == "min") schema.set("minLength", json::Value::integer(static_cast<i64>(*num)));
            if (is_length && key == "max") schema.set("maxLength", json::Value::integer(static_cast<i64>(*num)));
        }
    }
}

json::Value schema_for_type(const Model& m, u32 type_id) {
    json::Value s = json::Value::object();
    if (type_id == kNullId) return s;
    const auto& t = m.types[type_id];
    if (t.kind == TypeKind::Seq) {
        s.set("type", json::Value::string("array"));
        s.set("items", schema_for_type(m, t.a));
        return s;
    }
    if (t.kind == TypeKind::Named) {
        const std::string name = m.format_ref(t.a);
        if (name == "Int" || name == "int" || name == "int32" || name == "int64" ||
            name == "uint32" || name == "uint64") {
            s.set("type", json::Value::string("integer"));
        } else if (name == "Float" || name == "float" || name == "float32" || name == "float64") {
            s.set("type", json::Value::string("number"));
        } else if (name == "Bool" || name == "bool") {
            s.set("type", json::Value::string("boolean"));
        } else if (name == "Text" || name == "String" || name == "string") {
            s.set("type", json::Value::string("string"));
        } else if (!name.empty()) {
            s.set("$ref", json::Value::string("#/$defs/" + name));
        }
    }
    return s;
}

json::Value schema_for_entry(const Model& m, u32 entry_id) {
    const auto& e = m.entries[entry_id];
    json::Value s = json::Value::object();
    if (e.tail != kNullId) {
        const auto& tail = m.tails[e.tail];
        if (tail.kind == TailKind::Typed) {
            s = schema_for_type(m, tail.a);
        }
    }
    u32 body = m.body_container_of(e);
    if (body != kNullId) {
        const auto& cont = m.containers[body];
        if (cont.kind == ContainerKind::Brace) {
            s.set("type", json::Value::string("object"));
            json::Value props = json::Value::object();
            json::Array req;
            for (u32 cid : m.container_entries(body)) {
                const auto& ce = m.entries[cid];
                if (ce.head == kNullId) continue;
                std::string name = m.format_ref(ce.head);
                props.set(name, schema_for_entry(m, cid));
                if (!has_mount(m, ce, "Optional")) {
                    req.push_back(json::Value::string(std::move(name)));
                }
            }
            s.set("properties", std::move(props));
            if (!req.empty()) s.set("required", json::Value::array(std::move(req)));
        } else if (cont.kind == ContainerKind::Bracket && s.get("type") == nullptr) {
            s.set("type", json::Value::string("array"));
        }
    }
    if (s.get("type") == nullptr && s.get("$ref") == nullptr && e.tail != kNullId) {
        const auto& val = m.values[m.value_of_entry(e)];
        if (val.kind == ValueKind::Int) s.set("type", json::Value::string("integer"));
        else if (val.kind == ValueKind::Float) s.set("type", json::Value::string("number"));
        else if (val.kind == ValueKind::String) s.set("type", json::Value::string("string"));
    }
    apply_mount_constraints(m, e, s);
    return s;
}

}  // namespace

std::string export_json_schema(const Model& m, const std::string& title, int indent) {
    json::Value root = json::Value::object();
    root.set("$schema", json::Value::string("https://json-schema.org/draft/2020-12/schema"));
    if (!title.empty()) root.set("title", json::Value::string(title));

    json::Value defs = json::Value::object();
    for (u32 rid : m.root_entries) {
        const auto& e = m.entries[rid];
        if (e.head == kNullId) continue;
        std::string name = m.format_ref(e.head);
        if (name.empty()) continue;
        defs.set(std::move(name), schema_for_entry(m, rid));
    }
    root.set("$defs", std::move(defs));
    return json::dump(root, indent);
}

}  // namespace vsl::sema
