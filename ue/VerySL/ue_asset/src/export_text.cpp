#include "vsl/ext/ue_asset/export_text.hpp"
#include "vsl/ext/ue_asset/bootstrap_registry.hpp"
#include "vsl_string.hpp"
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <locale>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <utility>

namespace vsl::ext::ue_asset {
namespace {
using View = std::string_view;
using Kind = ExportTextKind;

Kind kind_of(const ExportTextType* type) { return type ? type->kind : Kind::Unknown; }
const ExportTextType* child_type(const ExportTextType* type, size_t index) {
    return type && index < type->children.size() ? &type->children[index] : nullptr;
}
const ExportTextType* field_type(const ExportTextType* type, View field) {
    if (kind_of(type) == Kind::Struct) {
        if (field.starts_with('`')) field.remove_prefix(1);
        if (field.ends_with('`')) field.remove_suffix(1);
        const auto base = field.substr(0, field.find('['));
        for (const auto& child : type->children) if (child.name == base) return &child;
    }
    return nullptr;
}
bool collection(Kind kind) { return kind == Kind::Array || kind == Kind::Set || kind == Kind::Map; }

bool parse_double(View token, double& out) {
    if (token.empty() || token.front() == ' ' || token.front() == '\t' || token.front() == '\r' || token.front() == '\n')
        return false;
    std::istringstream iss{std::string(token)};
    iss.imbue(std::locale::classic());
    return (iss >> out) && iss.eof() && std::isfinite(out);
}

ExportTextType reflected_type(const BootstrapProperty& prop, const BootstrapRegistry& index, unsigned depth, unsigned& budget) {
    ExportTextType result;
    result.name = prop.name;
    result.array_dim = prop.array_dim;
    if (depth >= 12 || !budget) return result;
    --budget;
    const auto& kind = prop.kind;
    if (kind == "StrProperty") result.kind = Kind::String;
    else if (kind == "BoolProperty") result.kind = Kind::Bool;
    else if (kind == "ByteProperty" && prop.target.empty()) result.kind = Kind::Byte;
    else if (kind == "IntProperty") result.kind = Kind::Int32;
    else if (kind == "Int64Property") result.kind = Kind::Int64;
    else if (kind == "FloatProperty") result.kind = Kind::Float32;
    else if (kind == "DoubleProperty") result.kind = Kind::Float64;
    else if ((kind == "ArrayProperty" || kind == "SetProperty") && prop.element) {
        result.kind = kind == "SetProperty" ? Kind::Set : Kind::Array;
        result.children.push_back(reflected_type(*prop.element, index, depth + 1, budget));
    } else if (kind == "MapProperty" && prop.key && prop.value) {
        result.kind = Kind::Map;
        result.children.push_back(reflected_type(*prop.key, index, depth + 1, budget));
        result.children.push_back(reflected_type(*prop.value, index, depth + 1, budget));
    } else if (kind == "StructProperty" && !prop.target.empty()) {
        const auto* current = index.find_type(prop.target);
        if (!current || current->kind != "Struct") return result;
        result.kind = Kind::Struct;
        std::unordered_set<std::string> seen;
        for (unsigned parent = 0; current && parent < 32; ++parent, current = index.find_type(current->super)) {
            for (const auto& field : current->fields)
                if (budget && seen.insert(field.name).second) result.children.push_back(reflected_type(field, index, depth + 1, budget));
        }
    }
    return result;
}

bool letter(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
}

bool path_char(char c) {
    return letter(c) || (c >= '0' && c <= '9') || c == '/' || c == '.' || c == ':' || c == '-' ||
           static_cast<unsigned char>(c) >= 128;
}

bool object_path(View path) {
    if (!path.starts_with('/') || path.size() < 2) return false;
    for (char c : path) if (!path_char(c)) return false;
    return true;
}

enum class TextArg { String, Text, Number, Integer, DateStyle, Ordered, Named, Options };
struct ArgSpec { View name; TextArg type = TextArg::String; };
struct TextForm { View kind; std::array<ArgSpec, 5> args; };
constexpr ArgSpec culture{"Culture"}, zone{"TimeZone"}, pattern{"Pattern"};
constexpr ArgSpec number{"Number", TextArg::Number}, timestamp{"Timestamp", TextArg::Integer},
                  date_style{"DateStyle", TextArg::DateStyle}, time_style{"TimeStyle", TextArg::DateStyle},
                  source{"Source", TextArg::Text}, options{"Options", TextArg::Options};
constexpr TextForm text_forms[] = {
    {"NSLOCTEXT", {{{"Namespace"}, {"Key"}, {"Source"}}}},
    {"NSNOTELOCTEXT", {{{"Namespace"}, {"Key"}, {"Source"}, {"DevNote"}}}},
    {"LOCTEXT", {{{"Key"}, {"Source"}}}},
    {"NOTELOCTEXT", {{{"Key"}, {"Source"}, {"DevNote"}}}},
    {"INVTEXT", {{{"Source"}}}},
    {"LOCTABLE", {{{"Table"}, {"Key"}}}},
    {"LOCGEN_TOLOWER", {source}}, {"LOCGEN_TOUPPER", {source}},
    {"LOCGEN_NUMBER", {number, culture}}, {"LOCGEN_NUMBER_GROUPED", {number, culture}},
    {"LOCGEN_NUMBER_UNGROUPED", {number, culture}}, {"LOCGEN_PERCENT", {number, culture}},
    {"LOCGEN_PERCENT_GROUPED", {number, culture}}, {"LOCGEN_PERCENT_UNGROUPED", {number, culture}},
    {"LOCGEN_NUMBER_CUSTOM", {number, options, culture}}, {"LOCGEN_PERCENT_CUSTOM", {number, options, culture}},
    {"LOCGEN_CURRENCY", {{{"MinorUnits", TextArg::Integer}, {"Currency"}, culture}}},
    {"LOCGEN_DATE_LOCAL", {timestamp, date_style, culture}},
    {"LOCGEN_DATE_UTC", {timestamp, date_style, zone, culture}},
    {"LOCGEN_TIME_LOCAL", {timestamp, time_style, culture}},
    {"LOCGEN_TIME_UTC", {timestamp, time_style, zone, culture}},
    {"LOCGEN_DATETIME_LOCAL", {timestamp, date_style, time_style, culture}},
    {"LOCGEN_DATETIME_UTC", {timestamp, date_style, time_style, zone, culture}},
    {"LOCGEN_DATETIME_CUSTOM_LOCAL", {timestamp, pattern, culture}},
    {"LOCGEN_DATETIME_CUSTOM_UTC", {timestamp, pattern, zone, culture}},
    {"LOCGEN_FORMAT_ORDERED", {{{"Pattern", TextArg::Text}, {"Arguments", TextArg::Ordered}}}},
    {"LOCGEN_FORMAT_NAMED", {{{"Pattern", TextArg::Text}, {"Arguments", TextArg::Named}}}},
};

const TextForm* text_form(View kind) {
    for (const auto& form : text_forms) if (form.kind == kind) return &form;
    return nullptr;
}

constexpr View styles[]{"Default", "Short", "Medium", "Long", "Full"};
constexpr View genders[]{"Masculine", "Feminine", "Neuter"};
constexpr View rounding[]{"HalfToEven", "HalfFromZero", "HalfToZero", "FromZero", "ToZero", "ToNegativeInfinity", "ToPositiveInfinity"};
constexpr View booleans[]{"true", "false"};
constexpr View option_names[]{"AlwaysSign", "UseGrouping", "RoundingMode", "MinimumIntegralDigits",
                              "MaximumIntegralDigits", "MinimumFractionalDigits", "MaximumFractionalDigits"};
constexpr View override_ops[]{"Modified", "Replace", "Add", "Remove", "SubObjectsShadowing", "Externalized"};

bool has(std::span<const View> options, View value) {
    for (auto option : options) if (option == value) return true;
    return false;
}

enum class ArrayScalar { Unsupported, String, Bool, Int, Float };

int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool append_utf8(std::string& value, u32 cp) {
    if (!cp || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) return false;
    if (cp < 0x80) value += static_cast<char>(cp);
    else {
        const unsigned tails = cp < 0x800 ? 1 : cp < 0x10000 ? 2 : 3;
        value += static_cast<char>((tails == 1 ? 0xc0 : tails == 2 ? 0xe0 : 0xf0) | (cp >> (6 * tails)));
        for (unsigned i = tails; i > 0; --i) value += static_cast<char>(0x80 | ((cp >> (6 * (i - 1))) & 63));
    }
    return true;
}

std::string ue_quoted(View value) {
    std::string out = "\"";
    constexpr char hex[] = "0123456789abcdef";
    for (unsigned char c : value) {
        if (c == '\\' || c == '"' || c == '\'') { out += '\\'; out += static_cast<char>(c); }
        else if (c < 0x20) { out += "\\u00"; out += hex[c >> 4]; out += hex[c & 15]; }
        else out += static_cast<char>(c);
    }
    return out + '"';
}

struct Reader {
    View source;
    ExportTextShape shape;
    const Model* model;
    std::string out;
    size_t pos = 0, copied = 0;

    char peek() const { return pos < source.size() ? source[pos] : '\0'; }
    void space() { while (peek() == ' ' || peek() == '\t' || peek() == '\r' || peek() == '\n') ++pos; }
    std::string field(View& operation) {
        operation = {};
        const auto start = pos;
        if (!letter(peek())) return {};
        while (letter(peek()) || (peek() >= '0' && peek() <= '9')) ++pos;
        std::string name(source.substr(start, pos - start));
        if (peek() == '[') {
            const char* first = source.data() + ++pos;
            u32 index;
            const auto r = std::from_chars(first, source.data() + source.size(), index);
            if (r.ec != std::errc{} || index == kNoOrdinal || r.ptr == source.data() + source.size() || *r.ptr != ']') {
                pos = start;
                return {};
            }
            pos = static_cast<size_t>(r.ptr - source.data()) + 1;
            name = '`' + name + '[' + std::to_string(index) + "]`";
        }
        space();
        if (peek() == '<') {
            const auto first = ++pos;
            while (letter(peek())) ++pos;
            const auto op = source.substr(first, pos - first);
            if (peek() != '>' || !has(override_ops, op)) { pos = start; return {}; }
            ++pos;
            space();
            operation = op;
        }
        if (peek() != '=') { pos = start; return {}; }
        ++pos;
        space();
        return name;
    }

    bool quoted(std::string& value) {
        ++pos;
        while (pos < source.size()) {
            char c = source[pos++];
            if (c == '"') return true;
            if (!c || c == '\r' || c == '\n') return false;
            if (c == '\\') {
                if (pos == source.size()) return false;
                c = source[pos++];
                if (c == 'n') c = '\n';
                else if (c == 'r') c = '\r';
                else if (c == 't') c = '\t';
                else if ((c >= '0' && c <= '7') || ((c == 'x' || c == 'u' || c == 'U') && hex_digit(peek()) >= 0)) {
                    const bool octal = c >= '0' && c <= '7';
                    if (octal) --pos;
                    const size_t limit = octal ? 3 : c == 'u' ? 4 : c == 'U' ? 8 : source.size() - pos;
                    const unsigned base = octal ? 8 : 16;
                    u32 cp = 0;
                    for (size_t i = 0; i < limit; ++i) {
                        const auto digit = hex_digit(peek());
                        if (digit < 0 || static_cast<unsigned>(digit) >= base) break;
                        if (cp > (0x10ffffu - digit) / base) return false;
                        cp = cp * base + digit;
                        ++pos;
                    }
                    if (!append_utf8(value, cp)) return false;
                    continue;
                } else if (c != '\\' && c != '"' && c != '\'') value += '\\';
            }
            value += c;
        }
        return false;
    }

    bool replace(size_t start, View text) {
        out += source.substr(copied, start - copied);
        out += text;
        copied = pos;
        return true;
    }

    std::span<const u32> children(u32 id) const {
        if (!id || id >= model->values.size() || model->values[id].kind != ValueKind::Container ||
            model->values[id].payload >= model->containers.size()) return {};
        return model->container_entries(static_cast<u32>(model->values[id].payload));
    }

    const ValueRec* member(std::span<const u32> entries, size_t index, View name) const {
        if (index >= entries.size()) return nullptr;
        const auto& e = model->entries[entries[index]];
        if (!e.head || model->format_ref(e.head) != name) return nullptr;
        auto id = model->value_of_entry(e);
        return id && id < model->values.size() ? &model->values[id] : nullptr;
    }

    bool tag(std::span<const u32> entries, View kind) {
        if (!model) { out += "{Kind = ."; out += kind; return true; }
        const auto* value = member(entries, 0, "Kind");
        return value && value->kind == ValueKind::Ref && model->format_ref(static_cast<u32>(value->payload)) == "." + std::string(kind);
    }

    u32 argument(std::span<const u32> entries, size_t index) const {
        return index < entries.size() ? model->value_of_entry(entries[index]) : 0;
    }

    bool consume(char expected) {
        space();
        if (peek() != expected) return false;
        ++pos;
        space();
        return true;
    }

    bool string_arg(const ValueRec* v) {
        const bool wrapped = source.substr(pos).starts_with("TEXT(");
        if (wrapped) { pos += 5; space(); }
        const size_t start = pos;
        std::string value;
        if (peek() != '"' || !quoted(value)) return false;
        if (model) {
            if (!v || v->kind != ValueKind::String) return false;
            const auto next = model->str(static_cast<u32>(v->payload));
            if (next != value) replace(start, ue_quoted(next));
        } else out += escape_vsl_str(value);
        return !wrapped || consume(')');
    }

    bool enum_arg(const ValueRec* v, View scope, std::span<const View> options) {
        if (!source.substr(pos).starts_with(scope)) return false;
        pos += scope.size();
        const auto start = pos;
        while (letter(peek())) ++pos;
        auto value = source.substr(start, pos - start);
        if (!has(options, value)) return false;
        if (!model) { out += '.'; out += value; return true; }
        if (!v || v->kind != ValueKind::Ref) return false;
        auto text = model->format_ref(static_cast<u32>(v->payload));
        return text.starts_with('.') && has(options, View(text).substr(1)) &&
               (View(text).substr(1) == value || replace(start, View(text).substr(1)));
    }

    bool number_arg(const ValueRec* v, bool integer_only = false, bool int32_only = false) {
        const size_t start = pos;
        if (peek() == '+' || peek() == '-') ++pos;
        while (peek() == '.' || (peek() >= '0' && peek() <= '9')) ++pos;
        const size_t end = pos;
        const bool single = peek() == 'f', is_unsigned = peek() == 'u';
        if (single || is_unsigned) ++pos;
        auto token = source.substr(start, end - start);
        if (token.starts_with('+')) token.remove_prefix(1);
        if (token.empty()) return false;
        const bool real = token.find('.') != View::npos || single;
        if ((integer_only && (real || is_unsigned)) || (is_unsigned && (real || token.starts_with('-')))) return false;
        const char* last = token.data() + token.size();
        if (!real) {
            i64 num;
            auto r = std::from_chars(token.data(), last, num);
            if (r.ec != std::errc{} || r.ptr != last) return false;
            auto fits = [=](i64 n) { return !int32_only || (n >= std::numeric_limits<std::int32_t>::min() &&
                                                            n <= std::numeric_limits<std::int32_t>::max()); };
            if (!fits(num)) return false;
            if (!model) { out += std::to_string(num); return true; }
            if (!v || v->kind != ValueKind::Int) return false;
            const auto next = std::bit_cast<i64>(v->payload);
            if (!fits(next) || (is_unsigned && next < 0)) return false;
            return next == num || replace(start, std::to_string(next) + (is_unsigned ? "u" : ""));
        }
        double num = 0.0;
        if (!parse_double(token, num)) return false;
        if (model && (!v || v->kind != ValueKind::Float)) return false;
        const double next = model ? std::bit_cast<double>(v->payload) : num;
        if (!std::isfinite(next) || (single && !std::isfinite(static_cast<float>(next)))) return false;
        if (model && v->payload == std::bit_cast<u64>(num)) return true;
        char buffer[384];
        auto written = std::to_chars(buffer, buffer + sizeof(buffer), next, std::chars_format::fixed);
        if (written.ec != std::errc{}) return false;
        std::string rendered(buffer, written.ptr);
        if (rendered.find('.') == std::string::npos) rendered += ".0";
        if (model) return replace(start, rendered + (single ? "f" : ""));
        out += rendered;
        return true;
    }

    bool text_value(u32 id, unsigned depth, bool allow_string) {
        if (allow_string && (peek() == '"' || source.substr(pos).starts_with("TEXT(")))
            return string_arg(model ? &model->values[id] : nullptr);
        const auto start = pos;
        if (!letter(peek())) return false;
        while (letter(peek()) || (peek() >= '0' && peek() <= '9')) ++pos;
        const auto* form = text_form(source.substr(start, pos - start));
        space();
        return form ? text_call(*form, id, depth) : opaque_call(start, id, depth);
    }

    bool opaque_call(size_t start, u32 id, unsigned depth) {
        if (depth >= 48 || peek() != '(') return false;
        std::array<char, 48> closers{};
        size_t n = 0;
        do {
            if (pos == source.size() || !peek()) return false;
            const char c = source[pos++];
            if (c == '"' || c == '\'') {
                while (pos < source.size() && peek() != c) {
                    if (peek() == '\\') ++pos;
                    if (pos == source.size() || !peek() || peek() == '\r' || peek() == '\n') return false;
                    ++pos;
                }
                if (peek() != c) return false;
                ++pos;
            } else if (c == '(' || c == '[' || c == '{') {
                if (n + depth >= closers.size()) return false;
                closers[n++] = c == '(' ? ')' : c == '[' ? ']' : '}';
            } else if (c == ')' || c == ']' || c == '}') {
                if (!n || closers[--n] != c) return false;
            }
        } while (n);
        const auto raw = source.substr(start, pos - start);
        const auto entries = model ? children(id) : std::span<const u32>{};
        if (!tag(entries, "OpaqueCall")) return false;
        if (!model) { out += ", Raw = " + escape_vsl_str(raw) + '}'; return true; }
        const auto* v = member(entries, 1, "Raw");
        return entries.size() == 2 && v && v->kind == ValueKind::String && model->str(static_cast<u32>(v->payload)) == raw;
    }

    bool format_arguments(u32 id, unsigned depth, bool named) {
        auto entries = model ? children(id) : std::span<const u32>{};
        if (model && model->values[id].kind != ValueKind::Container) return false;
        if (!model) out += '[';
        size_t index = 0;
        while (consume(',')) {
            if (!model && index) out += ", ";
            const u32 item = model ? argument(entries, index) : 0;
            if (model && (!item || item >= model->values.size())) return false;
            u32 value = item;
            if (named) {
                auto pair = model ? children(item) : std::span<const u32>{};
                if (model && (pair.size() != 2 || !member(pair, 1, "Value"))) return false;
                if (!model) out += "{Name = ";
                if (!string_arg(model ? member(pair, 0, "Name") : nullptr) || !consume(',')) return false;
                if (!model) out += ", Value = ";
                if (model) value = argument(pair, 1);
            }
            const auto* v = model ? &model->values[value] : nullptr;
            if (source.substr(pos).starts_with("ETextGender::")) {
                if (!enum_arg(v, "ETextGender::", genders)) return false;
            } else if (peek() == '+' || peek() == '-' || (peek() >= '0' && peek() <= '9') || peek() == '.') {
                if (!number_arg(v)) return false;
            } else if (!text_value(value, depth, true)) return false;
            if (!model && named) out += '}';
            ++index;
        }
        if (!model) out += ']';
        return !model || entries.size() == index;
    }

    bool formatting_options(u32 id) {
        const auto entries = model ? children(id) : std::span<const u32>{};
        if (model && model->values[id].kind != ValueKind::Container) return false;
        if (!model) out += '{';
        unsigned seen = 0;
        size_t index = 0;
        do {
            if (!source.substr(pos).starts_with("Set")) return false;
            pos += 3;
            const auto start = pos;
            while (letter(peek())) ++pos;
            const auto name = source.substr(start, pos - start);
            size_t field = 0;
            while (field < std::size(option_names) && name != option_names[field]) ++field;
            if (field == std::size(option_names) || (seen & (1u << field)) || !consume('(')) return false;
            seen |= 1u << field;
            const auto* value = model ? member(entries, index, name) : nullptr;
            if (!model) { if (index) out += ", "; out += name; out += " = "; }
            if (field == 2) {
                if (!enum_arg(value, "ERoundingMode::", rounding)) return false;
            } else if (field < 2) {
                const auto first = pos;
                while (letter(peek())) ++pos;
                const auto token = source.substr(first, pos - first);
                if (!has(booleans, token)) return false;
                if (!model) out += token;
                else {
                    if (!value || value->kind != ValueKind::Ref) return false;
                    const auto next = model->format_ref(static_cast<u32>(value->payload));
                    if (!has(booleans, next)) return false;
                    if (next != token) replace(first, next);
                }
            } else if (!number_arg(value, true, true)) return false;
            if (!consume(')')) return false;
            ++index;
        } while (consume('.'));
        if (!model) out += '}';
        return !model || entries.size() == index;
    }

    bool text_call(const TextForm& form, u32 id, unsigned depth) {
        if (depth >= 48 || !consume('(')) return false;
        const auto entries = model ? children(id) : std::span<const u32>{};
        if (!tag(entries, form.kind)) return false;
        size_t index = 1;
        for (auto arg : form.args) {
            if (arg.name.empty()) break;
            const bool variadic = arg.type == TextArg::Ordered || arg.type == TextArg::Named;
            if (index > 1 && !variadic && !consume(',')) return false;
            const auto* v = model ? member(entries, index, arg.name) : nullptr;
            if (model && !v) return false;
            const auto child = model ? argument(entries, index) : 0;
            if (!model) { out += ", "; out += arg.name; out += " = "; }
            bool ok = false;
            switch (arg.type) {
            case TextArg::String: ok = string_arg(v); break;
            case TextArg::Text: ok = text_value(child, depth + 1, true); break;
            case TextArg::Number: ok = number_arg(v); break;
            case TextArg::Integer: ok = number_arg(v, true); break;
            case TextArg::DateStyle: ok = enum_arg(v, "EDateTimeStyle::", styles); break;
            case TextArg::Ordered: case TextArg::Named: ok = format_arguments(child, depth + 1, arg.type == TextArg::Named); break;
            case TextArg::Options: ok = formatting_options(child); break;
            }
            if (!ok) return false;
            ++index;
        }
        if (!consume(')') || (model && entries.size() != index)) return false;
        if (!model) out += '}';
        return true;
    }

    bool object_ref(View type, u32 id) {
        if (!type.empty()) ++pos;
        const auto start = pos;
        while (path_char(peek())) ++pos;
        const auto path = source.substr(start, pos - start);
        if (!object_path(path) || (!type.empty() && peek() != '\'')) return false;
        const auto entries = model ? children(id) : std::span<const u32>{};
        if (!tag(entries, "ObjectRef")) return false;
        if (model) {
            const auto* target = member(entries, type.empty() ? 1 : 2, "Path");
            if (entries.size() != (type.empty() ? 2 : 3) || !target || target->kind != ValueKind::String) return false;
            if (!type.empty()) {
                const auto* cls = member(entries, 1, "Class");
                if (!cls || cls->kind != ValueKind::String || model->str(static_cast<u32>(cls->payload)) != type) return false;
            }
            const auto next = model->str(static_cast<u32>(target->payload));
            if (!object_path(next)) return false;
            if (next != path) replace(start, next);
        } else {
            if (!type.empty()) out += ", Class = " + escape_vsl_str(type);
            out += ", Path = " + escape_vsl_str(path) + '}';
        }
        if (!type.empty()) ++pos;
        return true;
    }

    bool atom(u32 id, unsigned depth) {
        const auto start = pos;
        const auto* v = model ? &model->values[id] : nullptr;
        auto edit = [&](View text) { return replace(start, text); };
        if (peek() == '"') {
            std::string s;
            if (!quoted(s)) return false;
            if (!v) { out += escape_vsl_str(s); return true; }
            if (v->kind != ValueKind::String) return false;
            auto next = model->str(static_cast<u32>(v->payload));
            return next == s || edit(ue_quoted(next));
        }
        while (path_char(peek())) ++pos;
        auto prefix = source.substr(start, pos - start);
        if (!prefix.empty() && peek() == '\'' && (letter(prefix.front()) || prefix.starts_with("/Script/")))
            return object_ref(prefix, id);
        space();
        if (peek() == '(') {
            if (const auto* form = text_form(prefix)) return text_call(*form, id, depth);
            if (!prefix.empty() && letter(prefix.front())) {
                bool identifier = true;
                for (char c : prefix) if (!letter(c) && !(c >= '0' && c <= '9')) identifier = false;
                if (identifier) return opaque_call(start, id, depth);
            }
        }
        pos = start;
        while (pos < source.size() && peek() != ',' && peek() != ')') {
            if (peek() == '(' || peek() == '"' || peek() == '=' || !peek()) return false;
            ++pos;
        }
        while (pos > start && View(" \r\t\n").find(source[pos-1]) != View::npos) --pos;
        auto token = source.substr(start, pos - start);
        if (token.empty()) return false;
        if (token == "True" || token == "False" || token == "true" || token == "false") {
            const bool b = token == "True" || token == "true";
            if (!v) { out += b ? "true" : "false"; return true; }
            if (v->kind != ValueKind::Ref) return false;
            auto next = model->format_ref(static_cast<u32>(v->payload));
            if (next != "true" && next != "false") return false;
            return (next == "true") == b || edit(b ? "False" : "True");
        }
        auto number = token;
        if (number.starts_with('+')) number.remove_prefix(1);
        const auto end = number.data() + number.size();
        i64 integer;
        auto i = std::from_chars(number.data(), end, integer);
        if (i.ec == std::errc{} && i.ptr == end) {
            if (!v) { out += std::to_string(integer); return true; }
            return v->kind == ValueKind::Int && (std::bit_cast<i64>(v->payload) == integer ||
                edit(std::to_string(std::bit_cast<i64>(v->payload))));
        }
        double real = 0.0;
        if (number.find_first_of(".eE") != View::npos && parse_double(number, real)) {
            auto next = v ? std::bit_cast<double>(v->payload) : real;
            if (v && (v->kind != ValueKind::Float || !std::isfinite(next))) return false;
            if (v && v->payload == std::bit_cast<u64>(real)) return true;
            char buf[64];
            auto r = std::to_chars(buf, buf + sizeof(buf), next);
            if (r.ec != std::errc{}) return false;
            std::string text(buf, r.ptr);
            if (text.find_first_of(".eE") == View::npos) text += ".0";
            if (v) return edit(text);
            out += text;
            return true;
        }
        if (!v) { out += escape_vsl_str(token); return true; }
        return v->kind == ValueKind::String && model->str(static_cast<u32>(v->payload)) == token;
    }

    ArrayScalar array_scalar(u32 id, View raw) const {
        const auto& v = model->values[id];
        switch (v.kind) {
        case ValueKind::Int: return ArrayScalar::Int;
        case ValueKind::Float: return ArrayScalar::Float;
        case ValueKind::String: return raw.starts_with('"') ? ArrayScalar::String : ArrayScalar::Unsupported;
        case ValueKind::Ref: {
            auto ref = model->format_ref(static_cast<u32>(v.payload));
            return ref == "true" || ref == "false" ? ArrayScalar::Bool : ArrayScalar::Unsupported;
        }
        default: return ArrayScalar::Unsupported;
        }
    }

    bool emit_typed(std::string& dest, u32 id, const ExportTextType* type, unsigned depth, bool pair = false) const {
        if (!id || id >= model->values.size() || depth >= 48) return false;
        const auto& value = model->values[id];
        const auto kind = kind_of(type);
        if (pair || kind == Kind::Struct || collection(kind)) {
            const bool object = pair || kind == Kind::Struct;
            if (value.kind != ValueKind::Container || !value.payload || value.payload >= model->containers.size() ||
                model->containers[value.payload].kind != (object ? ContainerKind::Brace : ContainerKind::Bracket)) return false;
            const auto entries = children(id);
            if ((pair && entries.size() != 2) || (!pair && !unique_values(entries, type))) return false;
            std::unordered_set<std::string> fields;
            dest += '(';
            for (size_t i = 0; i < entries.size(); ++i) {
                if (i) dest += ',';
                const auto child = argument(entries, i);
                const ExportTextType* next = child_type(type, pair ? i : 0);
                if (object) {
                    const auto& entry = model->entries[entries[i]];
                    if (!entry.head) return false;
                    const auto name = model->format_ref(entry.head);
                    if (pair) {
                        if (name != (i == 0 ? "key" : "val")) return false;
                    } else {
                        next = field_type(type, name);
                        if (!next || next->array_dim != 1 || name != next->name || name.empty() ||
                            !letter(name.front()) || !fields.insert(name).second) return false;
                        for (char c : name) if (!letter(c) && !(c >= '0' && c <= '9')) return false;
                        dest += name + '=';
                    }
                }
                if (kind == Kind::Map && !pair) {
                    if (!emit_typed(dest, child, type, depth + 1, true)) return false;
                } else if (!emit_typed(dest, child, next, depth + 1)) return false;
            }
            dest += ')';
            return true;
        }
        switch (kind) {
        case Kind::String: {
            if (value.kind != ValueKind::String) return false;
            const auto str = model->str(static_cast<u32>(value.payload));
            if (str.find('\0') != View::npos) return false;
            dest += ue_quoted(str);
            return true;
        }
        case Kind::Bool: {
            if (value.kind != ValueKind::Ref) return false;
            const auto ref = model->format_ref(static_cast<u32>(value.payload));
            if (!has(booleans, ref)) return false;
            dest += ref == "true" ? "True" : "False";
            return true;
        }
        case Kind::Byte: case Kind::Int32: case Kind::Int64: {
            if (value.kind != ValueKind::Int) return false;
            const auto n = std::bit_cast<i64>(value.payload);
            if ((kind == Kind::Byte && (n < 0 || n > 255)) ||
                (kind == Kind::Int32 && (n < std::numeric_limits<std::int32_t>::min() ||
                                         n > std::numeric_limits<std::int32_t>::max()))) return false;
            dest += std::to_string(n);
            return true;
        }
        case Kind::Float32: case Kind::Float64: {
            if (value.kind != ValueKind::Float) return false;
            const auto n = std::bit_cast<double>(value.payload);
            if (!std::isfinite(n) || (kind == Kind::Float32 && !std::isfinite(static_cast<float>(n)))) return false;
            char buffer[64];
            const auto r = kind == Kind::Float32
                ? std::to_chars(buffer, buffer + sizeof(buffer), static_cast<float>(n))
                : std::to_chars(buffer, buffer + sizeof(buffer), n);
            if (r.ec != std::errc{}) return false;
            const View token(buffer, static_cast<size_t>(r.ptr - buffer));
            dest += token;
            if (token.find_first_of(".eE") == View::npos) dest += ".0";
            return true;
        }
        default: return false;
        }
    }

    bool unique_values(std::span<const u32> entries, const ExportTextType* type) const {
        const auto kind = kind_of(type);
        if (kind != Kind::Set && kind != Kind::Map) return true;
        const auto* key = child_type(type, 0);
        const auto key_kind = kind_of(key);
        if (entries.empty()) return true;
        if (key_kind != Kind::String && key_kind != Kind::Bool && key_kind != Kind::Byte &&
            key_kind != Kind::Int32 && key_kind != Kind::Int64) return false;
        std::unordered_set<std::string> seen;
        for (auto entry : entries) {
            auto id = model->value_of_entry(entry);
            if (kind == Kind::Map) {
                const auto fields = children(id);
                if (fields.size() != 2 || !member(fields, 0, "key") || !member(fields, 1, "val")) return false;
                id = argument(fields, 0);
            }
            std::string key_text;
            if (!emit_typed(key_text, id, key, 0)) return false;
            if (key_kind == Kind::String) {
                for (char& c : key_text) {
                    if (static_cast<unsigned char>(c) >= 128) return false;
                    if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
                }
            }
            if (!seen.insert(std::move(key_text)).second) return false;
        }
        return true;
    }

    bool append_array(std::span<const u32> entries, size_t start, ArrayScalar scalar) {
        std::string extra;
        for (size_t i = start; i < entries.size(); ++i) {
            const auto id = argument(entries, i);
            if (!id || id >= model->values.size() || array_scalar(id, "\"") != scalar || scalar == ArrayScalar::Unsupported)
                return false;
            const auto& v = model->values[id];
            extra += ',';
            if (scalar == ArrayScalar::String) extra += ue_quoted(model->str(static_cast<u32>(v.payload)));
            else if (scalar == ArrayScalar::Bool) extra += model->format_ref(static_cast<u32>(v.payload)) == "true" ? "True" : "False";
            else if (scalar == ArrayScalar::Int) extra += std::to_string(std::bit_cast<i64>(v.payload));
            else {
                const auto number = std::bit_cast<double>(v.payload);
                if (!std::isfinite(number)) return false;
                char buffer[64];
                const auto r = std::to_chars(buffer, buffer + sizeof(buffer), number);
                if (r.ec != std::errc{}) return false;
                View token(buffer, static_cast<size_t>(r.ptr - buffer));
                extra += token;
                if (token.find_first_of(".eE") == View::npos) extra += ".0";
            }
        }
        return replace(pos, extra);
    }

    bool remove_suffix(size_t from, unsigned depth, const ExportTextType* type, bool pair) {
        Reader discard{source, shape, nullptr, {}, pos};
        for (;;) {
            if (pair && discard.peek() != '(') return false;
            if (discard.peek() == '(' ? !discard.group(depth + 1, 0, type, pair) : !discard.atom(0, depth + 1)) return false;
            discard.space();
            if (discard.peek() == ')') break;
            if (!discard.consume(',')) return false;
            discard.out.clear();
        }
        pos = discard.pos;
        return replace(from, {});
    }

    bool group(unsigned depth, u32 id, const ExportTextType* type = nullptr, bool pair = false, bool resize_allowed = true) {
        if (depth >= 48 || peek() != '(') return false;
        ++pos;
        space();
        std::span<const u32> entries;
        if (model) {
            if (!id || id >= model->values.size() || model->values[id].kind != ValueKind::Container ||
                !model->values[id].payload || model->values[id].payload >= model->containers.size()) return false;
            entries = children(id);
        }
        const auto kind = kind_of(type);
        const bool map = !pair && (kind == Kind::Map || (!depth && shape == ExportTextShape::Map));
        View operation;
        auto name = pair ? std::string("key") : field(operation);
        bool object = !name.empty() || (peek() == ')' && (kind == Kind::Struct || (!depth && shape == ExportTextShape::Struct)));
        if (!depth && object != (shape == ExportTextShape::Struct)) return false;
        if (collection(kind) && !pair && object) return false;
        if (model && model->containers[model->values[id].payload].kind != (object ? ContainerKind::Brace : ContainerKind::Bracket)) return false;
        if (!model) out += object ? '{' : '[';
        size_t index = 0;
        size_t separator = pos;
        ArrayScalar scalar = ArrayScalar::Unsupported;
        const bool resize = model && resize_allowed && !object &&
                            (collection(kind) || (!depth && shape == ExportTextShape::Collection));
        const auto before = copied;
        const auto* element = map ? type : child_type(type, 0);
        std::unordered_set<std::string> keys;
        while (peek() != ')' || !name.empty()) {
            if (object != !name.empty() || (pair && index >= 2)) return false;
            if (object && !keys.insert(name).second) return false;
            if (map && peek() != '(') return false;
            u32 child = 0;
            if (model) {
                if (index >= entries.size()) {
                    if (!resize || !remove_suffix(separator, depth, element, map)) return false;
                    break;
                }
                const auto& e = model->entries[entries[index]];
                if (object && (!e.head || model->format_ref(e.head) != name)) return false;
                child = model->value_of_entry(e);
                if (!child || child >= model->values.size()) return false;
            } else {
                if (index) out += ", ";
                if (object) { out += name; out += " = "; }
            }
            if (!operation.empty()) {
                if (model) {
                    const auto fields = children(child);
                    const auto* op = member(fields, 0, "Override");
                    if (fields.size() != 2 || !op || op->kind != ValueKind::Ref ||
                        model->format_ref(static_cast<u32>(op->payload)) != "." + std::string(operation) ||
                        !member(fields, 1, "Value")) return false;
                    child = argument(fields, 1);
                } else { out += "{Override = ."; out += operation; out += ", Value = "; }
            }
            const auto value_start = pos;
            const auto before_value = copied;
            const auto* next = pair ? child_type(type, index) : object ? field_type(type, name) : element;
            if (object && !pair && (peek() == ')' || peek() == ',')) {
                if (kind_of(next) == Kind::Array) {
                    if (!model) out += "[]";
                    else {
                        std::string generated;
                        if (!emit_typed(generated, child, next, depth + 1)) return false;
                        if (generated != "()" && (!resize_allowed || !operation.empty() || !replace(pos, generated))) return false;
                    }
                } else if (!model) out += ".EmptyExport";
                else {
                    const auto& v = model->values[child];
                    if (v.kind != ValueKind::Ref || model->format_ref(static_cast<u32>(v.payload)) != ".EmptyExport") return false;
                }
            } else if (peek() == '(') {
                if (!group(depth + 1, child, next, map, resize_allowed && operation.empty())) return false;
            } else {
                if (!atom(child, depth + 1)) return false;
                if (model && before_value != copied && kind_of(next) != Kind::Unknown) {
                    std::string verified;
                    if (!emit_typed(verified, child, next, depth + 1)) return false;
                }
            }
            if (!model && !operation.empty()) out += '}';
            if (model && pair && index == 0 && before_value != copied && kind_of(next) == Kind::Unknown) return false;
            if (resize && kind == Kind::Unknown) {
                const auto kind = array_scalar(child, source.substr(value_start, pos - value_start));
                scalar = index == 0 || kind == scalar ? kind : ArrayScalar::Unsupported;
            }
            ++index;
            space();
            if (peek() == ')') break;
            if (peek() != ',') return false;
            separator = pos;
            ++pos;
            space();
            if (peek() == ')') return false;
            name = pair ? std::string("val") : field(operation);
        }
        if (resize && index < entries.size()) {
            if (kind == Kind::Unknown) {
                if (!append_array(entries, index, scalar)) return false;
            } else {
                std::string extra;
                for (size_t i = index; i < entries.size(); ++i) {
                    if (i) extra += ',';
                    if (!emit_typed(extra, argument(entries, i), element, depth + 1, map)) return false;
                }
                replace(pos, extra);
            }
            index = entries.size();
        }
        if (model && !pair && copied != before &&
            ((!depth && shape == ExportTextShape::Set && kind == Kind::Unknown) || !unique_values(entries, type))) return false;
        ++pos;
        if (!model) out += object ? '}' : ']';
        return (!pair || index == 2) && (!model || index == entries.size());
    }

    bool run(u32 id, std::string& result, const ExportTextType* type) {
        const auto kind = kind_of(type);
        if ((kind == Kind::Array && shape != ExportTextShape::Collection) ||
            (kind == Kind::Set && shape != ExportTextShape::Set) ||
            (kind == Kind::Map && shape != ExportTextShape::Map)) return false;
        space();
        if (shape == ExportTextShape::Text) {
            if (!text_value(id, 0, false)) return false;
        } else if (shape == ExportTextShape::Object) {
            const auto start = pos;
            while (path_char(peek())) ++pos;
            if (peek() == '\'') {
                auto type = source.substr(start, pos - start);
                if (type.empty() || peek() != '\'' || (!letter(type.front()) && !type.starts_with("/Script/")) ||
                    !object_ref(type, id)) return false;
            } else {
                pos = start;
                if (!object_ref({}, id)) return false;
            }
        } else if (pos == source.size() && shape == ExportTextShape::Collection && kind_of(type) == Kind::Array) {
            if (!model) out += "[]";
            else {
                std::string generated;
                if (!emit_typed(generated, id, type, 0)) return false;
                if (generated != "()") replace(pos, generated);
            }
        } else if (!group(0, id, type)) return false;
        space();
        if (pos != source.size()) return false;
        if (model) out += source.substr(copied);
        result = std::move(out);
        return true;
    }
};
}

ExportTextType export_text_property_type(const BootstrapProperty& property, const BootstrapRegistry& index) {
    unsigned budget = 2048;
    return reflected_type(property, index, 0, budget);
}

bool decode_export_text(View original, ExportTextShape shape, std::string& result, const ExportTextType* type) {
    return Reader{original, shape, nullptr, {}}.run(0, result, type);
}

bool rewrite_export_text(View original, ExportTextShape shape, const Model& model, u32 id, std::string& result, const ExportTextType* type) {
    return Reader{original, shape, &model, {}}.run(id, result, type);
}
}
