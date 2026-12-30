#pragma once

#include "vsl/ext/ue_asset/codec_runtime.hpp"
#include "vsl/ext/ue_asset/event_graph.hpp"
#include "vsl_string.hpp"
#include <bit>
#include <cstddef>
#include <ostream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset::pin_model {

inline void write_text(std::ostream& out, const char* field, const GraphPinText& text) {
    if (text == GraphPinText{}) return;
    out << ", " << field << " = { Flags = " << text.flags << ", History = " << unsigned(text.history);
    if (text.history == 255) out << ", InvariantString = " << text.has_invariant_string;
    if (text.history == 0) out << ", Namespace = " << escape_vsl_str(text.namespace_name)
                               << ", DevNotes = " << escape_vsl_str(text.dev_notes);
    if (text.history == 11) out << ", Table = " << escape_vsl_str(text.table);
    if (text.history == 0 || text.history == 11) out << ", Key = " << escape_vsl_str(text.key);
    if (!text.format_payload.empty()) out << ", FormatHex = " << escape_vsl_str(bytes_to_hex(text.format_payload));
    out << " }";
}

inline void write_hints(std::ostream& out, const PinWireHints& wire, PinDefaults defaults) {
    if (defaults != PinDefaults::Verbatim) return;
    if (!wire.names.empty()) {
        out << ", NameEntries = [";
        for (const auto& n : wire.names) out << "\n{ Index = " << n.index << ", Number = " << n.number << " }";
        out << "\n]";
    }
    if (!wire.noncanonical_strings.empty()) {
        out << ", StringEncodings = [";
        for (const auto& s : wire.noncanonical_strings)
            out << "\n{ Ordinal = " << s.ordinal << ", FStringHex = " << escape_vsl_str(bytes_to_hex(s.bytes)) << " }";
        out << "\n]";
    }
}

struct Record {
    const Model& model;
    std::unordered_map<std::string, u32> fields;
    bool valid;

    Record(const Model& m, u32 body) : model(m), valid(body && body < m.containers.size() && m.containers[body].kind == ContainerKind::Brace) {
        if (!valid) return;
        for (auto entry : m.container_entries(body)) {
            const auto& e = m.entries[entry];
            const auto id = m.value_of_entry(e);
            if (!e.head || !id || id >= m.values.size() || !fields.emplace(m.format_ref(e.head), id).second) {
                valid = false; return;
            }
        }
    }

    bool done() const { return valid && fields.empty(); }
    const ValueRec* take(const char* key, ValueKind kind, bool optional = false) {
        auto item = fields.extract(key);
        if (item.empty()) { if (!optional) valid = false; return nullptr; }
        const auto& value = model.values[item.mapped()];
        if (value.kind != kind) { valid = false; return nullptr; }
        return &value;
    }
    template<class T> void integer(const char* key, T& target, bool optional = false) {
        if (auto v = take(key, ValueKind::Int, optional)) {
            auto n = std::bit_cast<i64>(v->payload);
            if (!std::in_range<T>(n)) valid = false;
            else target = static_cast<T>(n);
        }
    }
    void string(const char* key, std::string& value, bool optional = false) {
        if (auto v = take(key, ValueKind::String, optional)) value = model.str(u32(v->payload));
    }
    void boolean(const char* key, bool& value, bool optional = false) {
        if (auto v = take(key, ValueKind::Ref, optional)) {
            const auto literal = model.format_ref(u32(v->payload));
            if (literal != "true" && literal != "false") valid = false;
            value = literal == "true";
        }
    }
    void direction(const char* key, u8& value) {
        if (auto v = take(key, ValueKind::Ref)) {
            const auto literal = model.format_ref(u32(v->payload));
            if (literal == ".Out") value = 1;
            else if (literal == ".In") value = 0;
            else if (literal == ".Unspecified") value = 2;
            else valid = false;
        }
    }
    void nested(const char* key, auto read, bool optional = true) {
        if (auto v = take(key, ValueKind::Container, optional)) {
            Record child(model, u32(v->payload));
            read(child);
            if (!child.done()) valid = false;
        }
    }
    void list(const char* key, auto read) {
        if (auto v = take(key, ValueKind::Container, true)) {
            const auto id = u32(v->payload);
            if (!id || id >= model.containers.size() || model.containers[id].kind != ContainerKind::Bracket ||
                model.container_entries(id).size() > 65536) { valid = false; return; }
            for (auto entry : model.container_entries(id)) {
                Record child(model, model.body_container_of(entry));
                read(child);
                if (!child.done()) { valid = false; return; }
            }
        }
    }
    void hex(const char* key, std::vector<u8>& bytes) {
        std::string value;
        string(key, value);
        if (!hex_to_bytes(value, bytes)) valid = false;
    }
    void hints(PinWireHints& wire) {
        list("NameEntries", [&](Record& r) {
            auto& name = wire.names.emplace_back();
            r.integer("Index", name.index); r.integer("Number", name.number);
        });
        list("StringEncodings", [&](Record& r) {
            auto& s = wire.noncanonical_strings.emplace_back();
            r.integer("Ordinal", s.ordinal); r.hex("FStringHex", s.bytes);
        });
    }
    void text(const char* key, GraphPinText& t) {
        nested(key, [&](Record& r) {
            r.integer("Flags", t.flags); r.integer("History", t.history);
            if (t.history == 255) r.boolean("InvariantString", t.has_invariant_string);
            if (t.history == 0) { r.string("Namespace", t.namespace_name); r.string("DevNotes", t.dev_notes); }
            if (t.history == 11) r.string("Table", t.table);
            if (t.history == 0 || t.history == 11) r.string("Key", t.key);
            if (t.history == 1 || t.history == 2) r.hex("FormatHex", t.format_payload);
        });
    }
    void ref(GraphPinRef& value) { integer("Owner", value.owner); string("Id", value.pin_id); }
    void terminal(GraphPinTerminal& t) {
        string("Category", t.category); string("Subcategory", t.subcategory); integer("TypeObject", t.subcategory_object);
        boolean("Const", t.is_const); boolean("Weak", t.is_weak_pointer, true); boolean("ObjectWrapper", t.is_uobject_wrapper, true);
    }
    void common(auto& p) {
        string("Name", p.name); string("Default", p.default_value);
        auto& t = p.type;
        terminal(t); integer("Container", t.container); boolean("Reference", t.is_reference);
        boolean("SinglePrecision", t.single_precision); string("MemberGuid", t.member_guid);
        string("Member", t.member_name, true); integer("MemberParent", t.member_parent, true);
        if (t.container == 3) nested("ValueType", [&](Record& r) { r.terminal(t.value_type); }, false);
        hints(p.wire);
    }
    void pin(UserPinInfo& p) {
        common(p);
        p.has_direction = fields.contains("DesiredDirection");
        if (p.has_direction) direction("DesiredDirection", p.direction);
    }
    void pin(GraphPin& p) {
        if (fields.contains("Null")) { boolean("Null", p.is_null); if (!p.is_null) valid = false; return; }
        common(p);
        integer("Owner", p.owner); string("Id", p.pin_id);
        p.header = {p.owner, p.pin_id};
        nested("Header", [&](Record& r) { r.ref(p.header); });
        direction("Direction", p.direction); string("Label", p.friendly_name, true); text("LabelInfo", p.friendly_info);
        string("Tooltip", p.tooltip); integer("SourceIndex", p.source_index);
        string("Autogenerated", p.autogenerated_default); integer("DefaultObject", p.default_object);
        string("DefaultText", p.default_text); text("DefaultTextInfo", p.default_info);
        string("PersistentGuid", p.persistent_guid); integer("Flags", p.flags);
        list("LinkedTo", [&](Record& r) { r.ref(p.linked_to.emplace_back()); });
        list("Children", [&](Record& r) { r.ref(p.sub_pins.emplace_back()); });
        nested("Parent", [&](Record& r) { r.ref(p.parent_pin); });
        nested("PassThrough", [&](Record& r) { r.ref(p.reference_pass_through); });
    }
};

template<class Pin, auto write>
bool encode(const Model& m, u32 id, const CodecVersionContext& ctx, std::vector<u8>& out) {
    if (!ctx.package || !id || id >= m.values.size() || m.values[id].kind != ValueKind::Container) return false;
    const auto cid = u32(m.values[id].payload);
    if (!cid || cid >= m.containers.size() || m.containers[cid].kind != ContainerKind::Bracket) return false;
    const auto rows = m.container_entries(cid);
    if (rows.size() > 65536) return false;
    std::vector<Pin> pins;
    pins.reserve(rows.size());
    for (auto row : rows) {
        Record record(m, m.body_container_of(row));
        record.pin(pins.emplace_back());
        if (!record.done()) return false;
    }
    std::string error;
    std::vector<u8> bytes;
    if (!write(*ctx.package, pins, bytes, error)) return false;
    out.insert(out.end(), bytes.begin(), bytes.end());
    return true;
}

} // namespace vsl::ext::ue_asset::pin_model
