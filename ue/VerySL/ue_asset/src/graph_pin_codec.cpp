#include "vsl/ext/ue_asset/graph_pin_codec.hpp"
#include "binary_string.hpp"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <locale>
#include <span>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset {
namespace {

struct PinReader {
    const PackageData& pkg;
    std::span<const u8> bytes;
    std::string& error;
    size_t pos = 0;
    const i32 blueprint = pkg.summary.find_custom_version("BlueprintsObject");
    const i32 framework = pkg.summary.find_custom_version("FrameworkObject");
    const bool wrapper = pkg.summary.find_custom_version("ReleaseObject") >= 32;
    const bool invariant_text = pkg.summary.find_custom_version("EditorObject") >= 32;
    const bool dev_notes = pkg.summary.find_custom_version("FortniteMainBranch") >= 260;
    const bool source_index = pkg.summary.find_custom_version("UE5MainStream") >= 50;
    const bool precision = pkg.summary.find_custom_version("UE5ReleaseStream") >= 36;
    const bool editor = !(pkg.summary.package_flags & 0x80000000u);

    bool fail(std::string why) {
        if (error.empty()) error = std::move(why) + " at pin byte " + std::to_string(pos);
        return false;
    }

    bool byte(u8& v) {
        if (pos == bytes.size()) return fail("truncated byte");
        v = bytes[pos++];
        return true;
    }

    template<class T> bool word(T& v) {
        if (bytes.size() - pos < 4) return fail("truncated word");
        v = static_cast<T>(bytes[pos] | u32(bytes[pos + 1]) << 8 | u32(bytes[pos + 2]) << 16 |
                           u32(bytes[pos + 3]) << 24);
        pos += 4;
        return true;
    }

    bool boolean(bool& v) {
        u32 value;
        if (!word(value) || value > 1) return fail("invalid boolean");
        v = value != 0;
        return true;
    }

    bool object(i32& index) {
        if (!word(index)) return false;
        if ((index > 0 && size_t(index) > pkg.exports.size()) ||
            (index < 0 && size_t(-std::int64_t(index)) > pkg.imports.size())) return fail("invalid package index");
        return true;
    }

    bool guid(std::string& out) {
        if (bytes.size() - pos < 16) return fail("truncated GUID");
        out = format_ue_guid_from_disk(bytes.subspan(pos, 16));
        pos += 16;
        return true;
    }

    bool name(std::string& out) {
        u32 index;
        i32 number;
        if (!word(index) || !word(number) || index >= pkg.names.size() || number < 0) return fail("invalid FName");
        out = pkg.names[index];
        if (number) out += '_' + std::to_string(number - 1);
        return true;
    }

    bool string(std::string& out) {
        return read_binary_string(bytes, pos, out, [this](const char* why) { return fail(why); });
    }

    bool format(std::string& out, bool named, unsigned depth) {
        std::string pattern;
        GraphPinText format_info;
        u32 n;
        if (!text(pattern, format_info, depth) || !count(n)) return false;
        std::unordered_map<std::string, std::string> args;
        for (u32 i = 0; i < n; ++i) {
            std::string key, value;
            if (named) { if (!string(key)) return false; }
            else key = std::to_string(i);
            u8 kind;
            if (!byte(kind)) return false;
            if (kind == 4) {
                GraphPinText nested;
                if (!text(value, nested, depth)) return false;
            } else {
                u32 lo, hi = 0;
                if (kind > 5) return fail("unknown format argument type");
                if (!word(lo) || (kind != 2 && !word(hi))) return false;
                const u64 bits = (u64(hi) << 32) | lo;
                auto fmt_real = [](double d) {
                    std::ostringstream oss;
                    oss.imbue(std::locale::classic());
                    oss << d;
                    return oss.str();
                };
                if (kind == 0) value = std::to_string(std::int64_t(bits));
                else if (kind == 2) value = fmt_real(std::bit_cast<float>(lo));
                else if (kind == 3) value = fmt_real(std::bit_cast<double>(bits));
                else value = std::to_string(bits);
            }
            args.emplace(std::move(key), std::move(value));
        }
        for (size_t i = 0; i < pattern.size();) {
            const auto start = pattern.find('{', i);
            out.append(pattern, i, start - i);
            if (start == std::string::npos) break;
            const auto end = pattern.find('}', start);
            if (end == std::string::npos) { out.append(pattern, start); break; }
            const auto it = args.find(pattern.substr(start + 1, end - start - 1));
            if (it == args.end()) out.append(pattern, start, end - start + 1);
            else out += it->second;
            if (out.size() > 1024 * 1024) return fail("oversized formatted text");
            i = end + 1;
        }
        return true;
    }

    bool text(std::string& out, GraphPinText& info, unsigned depth = 0) {
        if (depth > 16) return fail("excessive FText nesting");
        if (!word(info.flags) || !byte(info.history)) return false;
        switch (info.history) {
        case 255: {
            bool present;
            return !invariant_text || (boolean(present) && (!present || string(out)));
        }
        case 0: return string(info.namespace_name) && string(info.key) && string(out) &&
                       (!editor || !dev_notes || string(info.dev_notes));
        case 1: case 2: return format(out, info.history == 1, depth + 1);
        case 11: return name(info.table) && string(info.key);
        default: return fail("unsupported FText history " + std::to_string(info.history));
        }
    }

    bool pin_name(std::string& out) { return framework >= 31 ? name(out) : string(out); }

    bool category(GraphPinTerminal& t) {
        return pin_name(t.category) && pin_name(t.subcategory) && object(t.subcategory_object);
    }

    bool map_value(GraphPinTerminal& t) {
        return category(t) && boolean(t.is_const) && boolean(t.is_weak_pointer) &&
               (!wrapper || boolean(t.is_uobject_wrapper));
    }

    bool type(GraphPinType& t) {
        if (!category(t)) return false;
        if (framework >= 26) {
            if (!byte(t.container) || t.container > 3) return fail("invalid container");
            if (t.container == 3 && !map_value(t.value_type)) return false;
        } else {
            bool map = false, set = false, array;
            if (blueprint >= 6 && (!boolean(map) || (map && !map_value(t.value_type)) || !boolean(set))) return false;
            if (!boolean(array)) return false;
            t.container = map ? 3 : set ? 2 : array ? 1 : 0;
        }
        return boolean(t.is_reference) && boolean(t.is_weak_pointer) &&
               (pkg.summary.ue4_version < 355 || (object(t.member_parent) && name(t.member_name) && guid(t.member_guid))) &&
               (pkg.summary.ue4_version < 456 || boolean(t.is_const)) &&
               (!wrapper || boolean(t.is_uobject_wrapper)) && (!precision || boolean(t.single_precision));
    }

    bool ref(GraphPinRef& r) {
        bool empty;
        return boolean(empty) && (empty || (object(r.owner) && guid(r.pin_id)));
    }

    bool count(u32& n) {
        if (!word(n) || n > (bytes.size() - pos) / 4 || n > 65536) return fail("invalid pin count");
        return true;
    }

    bool refs(std::vector<GraphPinRef>& out) {
        u32 n;
        if (!count(n)) return false;
        for (u32 i = 0; i < n; ++i) if (!ref(out.emplace_back())) return false;
        return true;
    }

    bool pin_default(std::string& value, PinStringRange& range) {
        range.begin = pos;
        if (!string(value)) return false;
        range.end = pos;
        return true;
    }

    bool pin(GraphPin& p) {
        if (!ref(p.header)) return false;
        p.is_null = p.header.pin_id.empty();
        if (p.is_null) return true;
        if (!object(p.owner) || !guid(p.pin_id) || !pin_name(p.name)) return false;
        if (editor && !text(p.friendly_name, p.friendly_info)) return false;
        if (source_index && !word(p.source_index)) return false;
        if (!string(p.tooltip) || !byte(p.direction) || p.direction > 1) return fail("invalid direction");
        return type(p.type) && pin_default(p.default_value, p.default_range) && string(p.autogenerated_default) &&
               object(p.default_object) && text(p.default_text, p.default_info) &&
               refs(p.linked_to) && refs(p.sub_pins) && ref(p.parent_pin) && ref(p.reference_pass_through) &&
               (!editor || (guid(p.persistent_guid) && word(p.flags)));
    }
};

}  // namespace

bool decode_graph_string(const PackageData& pkg, std::span<const u8> bytes, std::string& value) {
    std::string error, result;
    PinReader reader{pkg, bytes, error};
    if (!reader.string(result) || reader.pos != bytes.size()) return false;
    value = std::move(result);
    return true;
}

bool decode_user_pins(const PackageData& pkg, std::span<const u8> bytes, std::vector<UserPinInfo>& pins,
                      size_t& consumed, std::string& error) {
    consumed = 0;
    error.clear();
    PinReader reader{pkg, bytes, error};
    u32 count;
    if (!reader.count(count)) return false;
    std::vector<UserPinInfo> result;
    for (u32 i = 0; i < count; ++i) {
        auto& p = result.emplace_back();
        if (!reader.pin_name(p.name)) return false;
        p.has_direction = pkg.summary.ue4_version >= 456;
        if (p.has_direction) {
            if (!reader.type(p.type) || !reader.byte(p.direction) || p.direction > 2)
                return reader.fail("invalid user pin type or direction");
        } else {
            bool array;
            if (!reader.boolean(array) || !reader.boolean(p.type.is_reference) || !reader.string(p.type.category) ||
                !reader.string(p.type.subcategory) || !reader.object(p.type.subcategory_object)) return false;
            p.type.container = array;
        }
        if (!reader.pin_default(p.default_value, p.default_range)) return false;
    }
    pins = std::move(result);
    consumed = reader.pos;
    return true;
}

bool decode_graph_pins(const PackageData& pkg, std::span<const u8> bytes, std::vector<GraphPin>& pins,
                       size_t& consumed, std::string& error) {
    consumed = 0;
    error.clear();
    PinReader reader{pkg, bytes, error};
    if (reader.blueprint < 4 || pkg.summary.ue4_version < 324) return reader.fail("missing optimized graph pin version");
    u32 count;
    if (!reader.count(count)) return false;
    std::vector<GraphPin> result;
    for (u32 i = 0; i < count; ++i) if (!reader.pin(result.emplace_back())) return false;
    pins = std::move(result);
    consumed = reader.pos;
    return true;
}

}  // namespace vsl::ext::ue_asset
