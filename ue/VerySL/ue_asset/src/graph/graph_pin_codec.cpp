#include "vsl/ext/ue_asset/graph_pin_codec.hpp"
#include "binary_string.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <locale>
#include <limits>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset {
namespace {

struct PinLayout {
    const PackageData& pkg;
    const i32 blueprint = pkg.summary.find_custom_version("BlueprintsObject");
    const i32 framework = pkg.summary.find_custom_version("FrameworkObject");
    const GraphPinTypeLayout layout{pkg.summary};
    const bool invariant_text = pkg.summary.find_custom_version("EditorObject") >= 32;
    const bool dev_notes = pkg.summary.find_custom_version("FortniteMainBranch") >= 260;
    const bool source_index = pkg.summary.find_custom_version("UE5MainStream") >= 50;
    const bool editor = !(pkg.summary.package_flags & 0x80000000u);
    std::span<const std::string> new_names{};
};

struct PinReader : PinLayout {
    std::span<const u8> bytes;
    std::string& error;
    size_t pos = 0;
    PinWireHints* hints = nullptr;
    size_t ordinal = 0;

    PinReader(const PackageData& p, std::span<const u8> data, std::string& err)
        : PinLayout{p}, bytes(data), error(err) {}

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
        if (!word(index) || !word(number) || number < 0 ||
            (index >= pkg.names.size() && index - pkg.names.size() >= new_names.size())) return fail("invalid FName");
        if (hints) hints->names.push_back({index, u32(number)});
        out = index < pkg.names.size() ? pkg.names[index] : new_names[index - pkg.names.size()];
        if (number) out += '_' + std::to_string(number - 1);
        return true;
    }

    bool string(std::string& out) {
        const auto start = pos;
        if (!read_binary_string(bytes, pos, out, [this](const char* why) { return fail(why); })) return false;
        if (hints) {
            const bool wide = bytes[start + 3] >= 128;
            const bool ascii = std::all_of(out.begin(), out.end(), [](unsigned char c) { return c < 128; });
            if (wide == ascii || (out.empty() && pos != start + 4) || out.find('\0') != out.npos)
                hints->noncanonical_strings.push_back({ordinal, {bytes.begin() + start, bytes.begin() + pos}});
            ++ordinal;
        }
        return true;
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
            return !invariant_text || (boolean(info.has_invariant_string) && (!info.has_invariant_string || string(out)));
        }
        case 0: return string(info.namespace_name) && string(info.key) && string(out) &&
                       (!editor || !dev_notes || string(info.dev_notes));
        case 1: case 2: {
            const auto start = pos;
            auto* saved = std::exchange(hints, nullptr);
            const bool ok = format(out, info.history == 1, depth + 1);
            hints = saved;
            if (ok && !depth) info.format_payload.assign(bytes.begin() + start, bytes.begin() + pos);
            return ok;
        }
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
               (!layout.wrapper || boolean(t.is_uobject_wrapper));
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
            if (unsigned(map) + unsigned(set) + unsigned(array) > 1) return fail("conflicting pin containers");
            t.container = map ? 3 : set ? 2 : array ? 1 : 0;
        }
        return boolean(t.is_reference) && boolean(t.is_weak_pointer) &&
               (!layout.member || (object(t.member_parent) && name(t.member_name) && guid(t.member_guid))) &&
               (!layout.constant || boolean(t.is_const)) &&
               (!layout.wrapper || boolean(t.is_uobject_wrapper)) && (!layout.precision || boolean(t.single_precision));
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
        hints = &p.wire;
        ordinal = 0;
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

struct PinWriter : PinLayout {
    std::vector<u8> bytes;
    const PinWireHints* hints = nullptr;
    size_t name_index = 0, ordinal = 0;

    void word(u32 value) {
        for (unsigned shift = 0; shift < 32; shift += 8) bytes.push_back(u8(value >> shift));
    }

    bool guid(const std::string& value) {
        std::array<u8, 16> data;
        if (value.size() != 32 || !parse_ue_guid_to_disk(value, data) || format_ue_guid_from_disk(data) != value) return false;
        bytes.insert(bytes.end(), data.begin(), data.end());
        return true;
    }

    bool string(const std::string& value) {
        const auto index = ordinal++;
        for (const auto& hint : hints->noncanonical_strings) {
            if (hint.ordinal != index) continue;
            std::string decoded;
            if (!decode_graph_string(pkg, hint.bytes, decoded)) return false;
            if (decoded != value) break;
            bytes.insert(bytes.end(), hint.bytes.begin(), hint.bytes.end());
            return true;
        }
        return append_binary_string(bytes, value);
    }

    bool name(const std::string& value) {
        const auto index = name_index++;
        if (index < hints->names.size()) {
            const auto [base, number] = hints->names[index];
            if (base < pkg.names.size() && number <= u32(std::numeric_limits<i32>::max()) &&
                pkg.names[base] + (number ? '_' + std::to_string(number - 1) : "") == value) {
                word(base); word(number); return true;
            }
        }
        auto found = std::find(pkg.names.begin(), pkg.names.end(), value);
        u32 number = 0;
        if (found == pkg.names.end()) {
            const auto added = std::ranges::find(new_names, value);
            if (added != new_names.end()) {
                const auto slot = pkg.names.size() + size_t(added - new_names.begin());
                if (slot >= size_t(std::numeric_limits<i32>::max())) return false;
                word(u32(slot)); word(u32(0)); return true;
            }
            const size_t split = value.rfind('_');
            if (split == value.npos || split + 1 == value.size()) return false;
            const char* begin = value.data() + split + 1;
            const char* end = value.data() + value.size();
            const auto result = std::from_chars(begin, end, number);
            if (result.ec != std::errc{} || result.ptr != end || number >= u32(std::numeric_limits<i32>::max()) ||
                (*begin == '0' && end - begin != 1)) return false;
            ++number;
            found = std::find(pkg.names.begin(), pkg.names.end(), std::string_view(value).substr(0, split));
            if (found == pkg.names.end()) return false;
        }
        word(u32(found - pkg.names.begin())); word(number);
        return true;
    }

    bool pin_name(const std::string& value) { return framework >= 31 ? name(value) : string(value); }

    bool text(const std::string& value, const GraphPinText& info) {
        const auto start = bytes.size();
        word(info.flags);
        bytes.push_back(info.history);
        switch (info.history) {
        case 255:
            if (invariant_text) {
                word(info.has_invariant_string);
                if (info.has_invariant_string && !string(value)) return false;
            }
            break;
        case 0:
            if (!string(info.namespace_name) || !string(info.key) || !string(value) ||
                (editor && dev_notes && !string(info.dev_notes))) return false;
            break;
        case 1: case 2:
            bytes.insert(bytes.end(), info.format_payload.begin(), info.format_payload.end());
            break;
        case 11:
            if (!name(info.table) || !string(info.key)) return false;
            break;
        default: return false;
        }
        std::string error, rendered;
        GraphPinText decoded;
        PinReader reader(pkg, std::span(bytes).subspan(start), error);
        return reader.text(rendered, decoded) && reader.pos == reader.bytes.size() && rendered == value && decoded == info;
    }

    bool category(const GraphPinTerminal& t) {
        if (!pin_name(t.category) || !pin_name(t.subcategory)) return false;
        word(t.subcategory_object);
        return true;
    }

    bool map_value(const GraphPinTerminal& t) {
        if (!category(t)) return false;
        word(t.is_const); word(t.is_weak_pointer);
        if (layout.wrapper) word(t.is_uobject_wrapper);
        return true;
    }

    bool type(const GraphPinType& t) {
        if (!category(t) || t.container > 3) return false;
        if (framework >= 26) {
            bytes.push_back(t.container);
            if (t.container == 3 && !map_value(t.value_type)) return false;
        } else {
            if (blueprint >= 6) {
                word(t.container == 3);
                if (t.container == 3 && !map_value(t.value_type)) return false;
                word(t.container == 2);
            }
            word(t.container == 1);
        }
        word(t.is_reference); word(t.is_weak_pointer);
        if (layout.member) {
            word(t.member_parent);
            if (!name(t.member_name) || !guid(t.member_guid)) return false;
        }
        if (layout.constant) word(t.is_const);
        if (layout.wrapper) word(t.is_uobject_wrapper);
        if (layout.precision) word(t.single_precision);
        return true;
    }

    bool ref(const GraphPinRef& r) {
        word(r.pin_id.empty());
        if (r.pin_id.empty()) return !r.owner;
        word(r.owner);
        return guid(r.pin_id);
    }

    bool refs(const std::vector<GraphPinRef>& list) {
        if (list.size() > 65536) return false;
        word(u32(list.size()));
        for (const auto& r : list) if (!ref(r)) return false;
        return true;
    }

    bool pin(const GraphPin& p) {
        if (!ref(p.header)) return false;
        if (p.is_null) return p.header.pin_id.empty();
        if (p.header.owner != p.owner || p.header.pin_id != p.pin_id || p.owner <= 0) return false;
        word(p.owner);
        if (!guid(p.pin_id) || !pin_name(p.name) || (editor && !text(p.friendly_name, p.friendly_info))) return false;
        if (source_index) word(p.source_index);
        if (!string(p.tooltip)) return false;
        bytes.push_back(p.direction);
        if (!type(p.type) || !string(p.default_value) || !string(p.autogenerated_default)) return false;
        word(p.default_object);
        if (!text(p.default_text, p.default_info) || !refs(p.linked_to) || !refs(p.sub_pins) ||
            !ref(p.parent_pin) || !ref(p.reference_pass_through)) return false;
        if (editor) {
            if (!guid(p.persistent_guid)) return false;
            word(p.flags);
        }
        return true;
    }

    bool pin(const UserPinInfo& p) {
        if (!pin_name(p.name) || p.has_direction != (pkg.summary.ue4_version >= 456)) return false;
        if (p.has_direction) {
            if (!type(p.type)) return false;
            bytes.push_back(p.direction);
        } else {
            word(p.type.container); word(p.type.is_reference);
            if (!string(p.type.category) || !string(p.type.subcategory)) return false;
            word(p.type.subcategory_object);
        }
        return string(p.default_value);
    }
};

template<class Pin, auto decode>
bool encode_pins(const PackageData& pkg, std::span<const Pin> pins, std::vector<u8>& bytes, std::string& error) {
    if (pins.size() > 65536) { error = "too many pins"; return false; }
    PinWriter writer{{pkg}, {}};
    writer.word(u32(pins.size()));
    for (size_t i = 0; i < pins.size(); ++i) {
        writer.hints = &pins[i].wire;
        writer.name_index = writer.ordinal = 0;
        if (!writer.pin(pins[i])) { error = "invalid or unrepresentable pin " + std::to_string(i); return false; }
    }
    std::vector<Pin> check;
    size_t used;
    if (!decode(pkg, writer.bytes, check, used, error)) return false;
    for (size_t i = 0; i < pins.size(); ++i) {
        const auto& actual = check[i];
        const auto& expected = pins[i];
        if (actual.type != expected.type || actual.direction != expected.direction || actual.name != expected.name ||
            actual.default_value != expected.default_value || used != writer.bytes.size()) {
            error = "lossy pin conversion at " + std::to_string(i); return false;
        }
        if constexpr (std::is_same_v<Pin, GraphPin>) {
            if (actual.is_null != expected.is_null || actual.owner != expected.owner || actual.pin_id != expected.pin_id ||
                actual.friendly_info != expected.friendly_info || actual.friendly_name != expected.friendly_name ||
                actual.tooltip != expected.tooltip || actual.source_index != expected.source_index ||
                actual.autogenerated_default != expected.autogenerated_default || actual.default_object != expected.default_object ||
                actual.default_info != expected.default_info || actual.default_text != expected.default_text ||
                actual.linked_to != expected.linked_to || actual.sub_pins != expected.sub_pins ||
                actual.parent_pin != expected.parent_pin || actual.reference_pass_through != expected.reference_pass_through ||
                actual.persistent_guid != expected.persistent_guid || actual.flags != expected.flags) {
                error = "pin fields not supported by target layout at " + std::to_string(i); return false;
            }
        }
    }
    bytes.swap(writer.bytes);
    return true;
}

}  // namespace

bool encode_graph_pins(const PackageData& pkg, std::span<const GraphPin> pins, std::vector<u8>& bytes, std::string& error) {
    return encode_pins<GraphPin, decode_graph_pins>(pkg, pins, bytes, error);
}

bool encode_user_pins(const PackageData& pkg, std::span<const UserPinInfo> pins, std::vector<u8>& bytes, std::string& error) {
    return encode_pins<UserPinInfo, decode_user_pins>(pkg, pins, bytes, error);
}

bool decode_graph_string(const PackageData& pkg, std::span<const u8> bytes, std::string& value) {
    std::string error, result;
    PinReader reader{pkg, bytes, error};
    if (!reader.string(result) || reader.pos != bytes.size()) return false;
    value = std::move(result);
    return true;
}

bool decode_graph_pin_type(const PackageData& pkg, std::span<const u8> bytes, GraphPinType& type,
                           size_t& consumed, std::string& error) {
    consumed = 0;
    error.clear();
    PinReader reader{pkg, bytes, error};
    if (pkg.summary.ue4_version < 324) return reader.fail("unsupported graph pin type version");
    GraphPinType result;
    if (!reader.type(result)) return false;
    type = std::move(result);
    consumed = reader.pos;
    return true;
}

bool encode_graph_pin_type(const PackageData& pkg, std::span<const u8> original, const GraphPinType& type,
                            std::vector<u8>& bytes, std::string& error, std::span<const std::string> new_names) {
    error.clear();
    PinWireHints hints;
    PinReader reader{pkg, original, error};
    reader.hints = &hints;
    GraphPinType check;
    if (pkg.summary.ue4_version < 324 || !reader.type(check) || reader.pos != original.size())
        return reader.fail("invalid source pin type");
    PinWriter writer{{pkg}, {}, &hints};
    writer.new_names = new_names;
    if (!writer.type(type)) { error = "invalid or unrepresentable pin type"; return false; }
    PinReader verify{pkg, writer.bytes, error};
    verify.new_names = new_names;
    check = {};
    if (!verify.type(check) || verify.pos != writer.bytes.size() || check != type) {
        if (error.empty()) error = "lossy pin type conversion";
        return false;
    }
    bytes.swap(writer.bytes);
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
        reader.hints = &p.wire;
        reader.ordinal = 0;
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
