#include "vsl/json/json.hpp"

#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace vsl::json {

const Value* Value::get(std::string_view key) const {
    if (kind != Kind::Object) return nullptr;
    for (const auto& [k, v] : o) {
        if (k == key) return &v;
    }
    return nullptr;
}

void Value::set(std::string key, Value v) {
    if (kind != Kind::Object) {
        kind = Kind::Object;
        o.clear();
    }
    for (auto& [k, existing] : o) {
        if (k == key) {
            existing = std::move(v);
            return;
        }
    }
    o.emplace_back(std::move(key), std::move(v));
}

namespace {

void escape_into(std::string_view s, std::string& out) {
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    out.push_back('"');
}

void dump_into(const Value& v, int indent, int depth, std::string& out) {
    const bool pretty = indent >= 0;
    const std::string pad = pretty ? std::string(static_cast<size_t>(indent) * (depth + 1), ' ') : "";
    const std::string pad_end = pretty ? std::string(static_cast<size_t>(indent) * depth, ' ') : "";
    const char* nl = pretty ? "\n" : "";
    const char* sp = pretty ? " " : "";

    switch (v.kind) {
        case Value::Kind::Null: out += "null"; break;
        case Value::Kind::Bool: out += v.b ? "true" : "false"; break;
        case Value::Kind::Int: out += std::to_string(v.i); break;
        case Value::Kind::UInt: out += std::to_string(v.u); break;
        case Value::Kind::Float: {
            if (!std::isfinite(v.f)) {
                out += "null";
                break;
            }
            // %.17g round-trips an IEEE double exactly.
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%.17g", v.f);
            out += buf;
            break;
        }
        case Value::Kind::String: escape_into(v.s, out); break;
        case Value::Kind::Array: {
            if (v.a.empty()) { out += "[]"; break; }
            out += "[";
            out += nl;
            for (size_t i = 0; i < v.a.size(); ++i) {
                out += pad;
                dump_into(v.a[i], indent, depth + 1, out);
                if (i + 1 < v.a.size()) out += ",";
                out += nl;
            }
            out += pad_end;
            out += "]";
            break;
        }
        case Value::Kind::Object: {
            if (v.o.empty()) { out += "{}"; break; }
            out += "{";
            out += nl;
            for (size_t i = 0; i < v.o.size(); ++i) {
                out += pad;
                escape_into(v.o[i].first, out);
                out += ":";
                out += sp;
                dump_into(v.o[i].second, indent, depth + 1, out);
                if (i + 1 < v.o.size()) out += ",";
                out += nl;
            }
            out += pad_end;
            out += "}";
            break;
        }
    }
}

struct Parser {
    std::string_view s;
    size_t p = 0;
    std::string err;

    void skip_ws() {
        while (p < s.size() && (s[p] == ' ' || s[p] == '\t' || s[p] == '\n' || s[p] == '\r')) ++p;
    }
    bool fail(const char* m) { if (err.empty()) err = m; return false; }

    bool parse_string(std::string& out) {
        if (p >= s.size() || s[p] != '"') return fail("expected string");
        ++p;
        out.clear();
        while (p < s.size() && s[p] != '"') {
            if (s[p] == '\\') {
                ++p;
                if (p >= s.size()) return fail("truncated escape");
                switch (s[p]) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'u': {
                        if (p + 4 >= s.size()) return fail("truncated \\u escape");
                        unsigned cp = 0;
                        for (int i = 1; i <= 4; ++i) {
                            const char c = s[p + static_cast<size_t>(i)];
                            unsigned d;
                            if (c >= '0' && c <= '9') d = static_cast<unsigned>(c - '0');
                            else if (c >= 'a' && c <= 'f') d = static_cast<unsigned>(c - 'a' + 10);
                            else if (c >= 'A' && c <= 'F') d = static_cast<unsigned>(c - 'A' + 10);
                            else return fail("bad \\u escape");
                            cp = cp * 16 + d;
                        }
                        p += 4;
                        // Encode as UTF-8 (surrogate pairs are not combined; enough for L0 round-trip).
                        if (cp < 0x80) out.push_back(static_cast<char>(cp));
                        else if (cp < 0x800) {
                            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                        } else {
                            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                        }
                        break;
                    }
                    default: return fail("unknown escape");
                }
                ++p;
            } else {
                out.push_back(s[p++]);
            }
        }
        if (p >= s.size()) return fail("unterminated string");
        ++p;  // closing quote
        return true;
    }

    bool parse_value(Value& out, int depth) {
        if (depth > 200) return fail("nesting too deep");
        skip_ws();
        if (p >= s.size()) return fail("unexpected end of input");
        const char c = s[p];
        if (c == '{') {
            ++p;
            out = Value::object();
            skip_ws();
            if (p < s.size() && s[p] == '}') { ++p; return true; }
            while (true) {
                skip_ws();
                std::string key;
                if (!parse_string(key)) return false;
                skip_ws();
                if (p >= s.size() || s[p] != ':') return fail("expected ':'");
                ++p;
                Value v;
                if (!parse_value(v, depth + 1)) return false;
                out.o.emplace_back(std::move(key), std::move(v));
                skip_ws();
                if (p < s.size() && s[p] == ',') { ++p; continue; }
                if (p < s.size() && s[p] == '}') { ++p; return true; }
                return fail("expected ',' or '}'");
            }
        }
        if (c == '[') {
            ++p;
            out = Value::array();
            skip_ws();
            if (p < s.size() && s[p] == ']') { ++p; return true; }
            while (true) {
                Value v;
                if (!parse_value(v, depth + 1)) return false;
                out.a.push_back(std::move(v));
                skip_ws();
                if (p < s.size() && s[p] == ',') { ++p; continue; }
                if (p < s.size() && s[p] == ']') { ++p; return true; }
                return fail("expected ',' or ']'");
            }
        }
        if (c == '"') {
            std::string str;
            if (!parse_string(str)) return false;
            out = Value::string(std::move(str));
            return true;
        }
        if (s.compare(p, 4, "true") == 0) { p += 4; out = Value::boolean(true); return true; }
        if (s.compare(p, 5, "false") == 0) { p += 5; out = Value::boolean(false); return true; }
        if (s.compare(p, 4, "null") == 0) { p += 4; out = Value::null(); return true; }

        // Number: integer if it has no '.', 'e' or 'E'.
        const size_t start = p;
        if (p < s.size() && s[p] == '-') ++p;
        bool is_float = false;
        while (p < s.size()) {
            const char d = s[p];
            if (d >= '0' && d <= '9') { ++p; continue; }
            if (d == '.' || d == 'e' || d == 'E' || d == '+' || d == '-') { is_float = true; ++p; continue; }
            break;
        }
        if (p == start) return fail("unexpected character");
        const std::string num(s.substr(start, p - start));
        char* endp = nullptr;
        errno = 0;
        if (is_float) {
            double v = std::strtod(num.c_str(), &endp);
            if (endp != num.c_str() + num.size() || errno == ERANGE) {
                return fail("invalid number");
            }
            out = Value::number(v);
        } else {
            long long v = std::strtoll(num.c_str(), &endp, 10);
            if (endp == num.c_str() + num.size() && errno != ERANGE) {
                out = Value::integer(v);
            } else if (!num.empty() && num[0] != '-') {
                errno = 0;
                endp = nullptr;
                unsigned long long uv = std::strtoull(num.c_str(), &endp, 10);
                if (endp != num.c_str() + num.size() || errno == ERANGE) {
                    return fail("invalid integer");
                }
                out = Value::uinteger(static_cast<u64>(uv));
            } else {
                return fail("invalid integer");
            }
        }
        return true;
    }
};

}  // namespace

std::string dump(const Value& v, int indent) {
    std::string out;
    dump_into(v, indent, 0, out);
    return out;
}

bool parse(std::string_view text, Value& out, std::string& err) {
    Parser ps;
    ps.s = text;
    if (!ps.parse_value(out, 0)) {
        err = ps.err.empty() ? "parse error" : ps.err;
        return false;
    }
    ps.skip_ws();
    if (ps.p != text.size()) {
        err = "trailing content after JSON value";
        return false;
    }
    return true;
}

}  // namespace vsl::json
