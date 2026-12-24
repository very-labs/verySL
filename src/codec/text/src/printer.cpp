#include "vsl/text/printer.hpp"
#include "vsl/text/lexer.hpp"
#include "vsl/text/parser.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <optional>
#include <sstream>
#include <vector>

namespace vsl::text {

namespace {

bool is_bare_ident(std::string_view s) {
    if (s.empty()) return false;
    auto is_a = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; };
    auto is_an = [&](char c) { return is_a(c) || (c >= '0' && c <= '9'); };
    if (!is_a(s[0])) return false;
    for (size_t i = 1; i < s.size(); ++i) {
        if (!is_an(s[i])) return false;
    }
    return true;
}

std::string print_name(std::string_view name, bool quoted = false) {
    if (!quoted && is_bare_ident(name)) return std::string(name);
    std::string out = "`";
    for (char c : name) {
        if (c == '`') out.push_back('`');
        out.push_back(c);
    }
    out.push_back('`');
    return out;
}

std::string print_string(std::string_view value, u32 indent) {
    // The multiline form writes the content VERBATIM between fences, so it can
    // only carry bytes the lexer reproduces exactly. A carriage return is not
    // one of them: `\r\n` inside a triple-quoted block is normalised to `\n`
    // on re-parse, silently losing the `\r`. Any string holding a CR (or a
    // control character other than newline and tab) therefore has to take the
    // escaped single-line path, which emits `\n`, `\r`, `\t` and `\xNN`.
    bool raw_safe = true;
    for (char c : value) {
        const auto u = static_cast<unsigned char>(c);
        if (c == '\n' || c == '\t') continue;
        if (u < 0x20u || u == 0x7Fu) {
            raw_safe = false;
            break;
        }
    }
    // Fenced strings normalize whitespace-only lines to empty lines.
    if (raw_safe && value.find('\n') != std::string_view::npos) {
        auto rest = value;
        while (!rest.empty()) {
            const auto end = rest.find('\n');
            const auto line = rest.substr(0, end);
            if (!line.empty() && line.find_first_not_of(" \t") == std::string_view::npos) {
                raw_safe = false;
                break;
            }
            if (end == std::string_view::npos) break;
            rest.remove_prefix(end + 1);
        }
    }
    if (raw_safe && value.find('\n') != std::string_view::npos) {
        auto max_run = [&](char q) {
            size_t best = 0, cur = 0;
            for (char c : value) {
                if (c == q) {
                    ++cur;
                    best = std::max(best, cur);
                } else {
                    cur = 0;
                }
            }
            return best;
        };
        size_t need_d = std::max<size_t>(3, max_run('"') + 1);
        size_t need_s = std::max<size_t>(3, max_run('\'') + 1);
        char q = (need_d <= need_s) ? '"' : '\'';
        std::string fence(q == '"' ? need_d : need_s, q);
        std::string pad(indent, ' ');
        std::string out = fence + "\n";
        size_t start = 0;
        while (true) {
            size_t nl = value.find('\n', start);
            std::string_view ln = (nl == std::string_view::npos)
                                      ? value.substr(start)
                                      : value.substr(start, nl - start);
            if (!ln.empty()) {
                out += pad;
                out += ln;
            }
            out.push_back('\n');
            if (nl == std::string_view::npos) break;
            start = nl + 1;
        }
        out += pad + fence;
        return out;
    }

    size_t d = 0, s = 0;
    for (char c : value) {
        if (c == '"') ++d;
        else if (c == '\'') ++s;
    }
    char q = (s < d) ? '\'' : '"';
    std::string out;
    out.reserve(value.size() + 2);
    out.push_back(q);
    for (char c : value) {
        if (c == '\\') out += "\\\\";
        else if (c == q) { out.push_back('\\'); out.push_back(q); }
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (static_cast<u8>(c) < 0x20u || static_cast<u8>(c) == 0x7Fu) {
            char buf[8];
            std::snprintf(buf, sizeof(buf), "\\x%02x", static_cast<unsigned>(static_cast<u8>(c)));
            out += buf;
        }
        else out.push_back(c);
    }
    out.push_back(q);
    return out;
}

std::string print_float(double v) {
    if (v == 0.0) return "0.0";
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.17g", v);
    std::string s(buf);
    if (s.find('.') == std::string::npos && s.find('e') == std::string::npos &&
        s.find('E') == std::string::npos) {
        s += ".0";
    }
    return s;
}

const char* open_tok(ContainerKind k) {
    switch (k) {
        case ContainerKind::Brace: return "{";
        case ContainerKind::Bracket: return "[";
        case ContainerKind::Paren: return "(";
    }
    return "{";
}

const char* close_tok(ContainerKind k) {
    switch (k) {
        case ContainerKind::Brace: return "}";
        case ContainerKind::Bracket: return "]";
        case ContainerKind::Paren: return ")";
    }
    return "}";
}

class Printer {
public:
    explicit Printer(const Model& m) : m_(m) {}

    std::string print_document() {
        std::vector<std::string> lines;
        if (m_.package_ref != kNullId) {
            append_frame(lines, "package", m_.package_ref,
                         m_.package_mounts_off, m_.package_mounts_cnt);
        }
        for (const auto& u : m_.usings) {
            append_frame(lines, "using", u.ref, u.mounts_off, u.mounts_cnt);
        }
        if (!lines.empty() && !m_.root_entries.empty()) {
            lines.emplace_back("");
        }
        for (u32 eid : m_.root_entries) {
            lines.push_back(render_entry(eid, 0, false));
        }
        if (!lines.empty() && !m_.metadata_decls.empty()) lines.emplace_back("");
        for (u32 eid : m_.metadata_decls) {
            const auto& decl = m_.entries[eid];
            lines.push_back("!" + m_.format_ref(decl.head) + " = " + render_mount_list(decl.mounts_off, decl.mounts_cnt, 0));
        }
        std::string out;
        for (size_t i = 0; i < lines.size(); ++i) {
            if (i > 0) out.push_back('\n');
            out += lines[i];
        }
        out.push_back('\n');
        return out;
    }

private:
    void append_frame(std::vector<std::string>& lines, const char* kw,
                      u32 ref_id, u32 moff, u32 mcnt) {
        if (mcnt) lines.push_back(render_annotation(moff, mcnt, 0));
        lines.push_back(std::string(kw) + " " + m_.format_ref(ref_id));
    }

    std::string print_type(u32 tid) const {
        const auto& t = m_.types[tid];
        switch (t.kind) {
            case TypeKind::Named:
                return m_.format_ref(t.a);
            case TypeKind::Seq: {
                std::string s = "[" + print_type(t.a) + "]";
                if (t.b != 0) s += "[" + std::to_string(t.b) + "]";
                return s;
            }
            case TypeKind::Apply: {
                std::string s = print_type(t.a) + "<";
                for (u32 i = 0; i < t.c; ++i) {
                    if (i > 0) s += ", ";
                    s += print_type(m_.chld[t.b + i]);
                }
                s += ">";
                return s;
            }
            case TypeKind::Columns: {
                std::string s = print_type(t.a) + "{";
                for (u32 i = 0; i < t.c; ++i) {
                    if (i > 0) s += ", ";
                    s += print_name(m_.str(m_.chld[t.b + i]));
                }
                s += "}";
                return s;
            }
            case TypeKind::Function: {
                std::string s = "(";
                for (u32 i = 0; i < t.b; ++i) {
                    if (i > 0) s += ", ";
                    s += print_type(m_.chld[t.a + i]);
                }
                s += ")";
                if (t.c != kNullId) s += " -> " + print_type(t.c);
                return s;
            }
        }
        return {};
    }

    // -- inline rendering --------------------------------------------------
    std::optional<std::string> render_inline_value(u32 vid) const {
        const auto& v = m_.values[vid];
        switch (v.kind) {
            case ValueKind::Null: return std::nullopt;
            case ValueKind::Int: return std::to_string(static_cast<i64>(v.payload));
            case ValueKind::Float: return print_float(std::bit_cast<double>(v.payload));
            case ValueKind::String: {
                auto sv = m_.str(static_cast<u32>(v.payload));
                if (sv.find('\n') != std::string_view::npos) return std::nullopt;
                return print_string(sv, 0);
            }
            case ValueKind::NaN: return std::string("nan");
            case ValueKind::Inf: return std::string("inf");
            case ValueKind::NegInf: return std::string("-inf");
            case ValueKind::Ref: return m_.format_ref(static_cast<u32>(v.payload));
            case ValueKind::Eval: return "${" + m_.format_ref(static_cast<u32>(v.payload)) + "}";
            case ValueKind::DataRef: {
                const u32 dr_id = static_cast<u32>(v.payload);
                if (dr_id == kNullId || dr_id >= m_.data_refs.size()) return std::string("@");
                const auto& d = m_.data_refs[dr_id];
                auto loc = m_.str(d.locator);
                bool bare = !loc.empty();
                for (unsigned char c : loc) {
                    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                                    (c >= '0' && c <= '9') || c == '_' || c == '.' ||
                                    c == ':' || c == '/' || c == '#' || c == '-' ||
                                    c == '[' || c == ']';
                    if (!ok) { bare = false; break; }
                }
                std::string out = "@" + (bare ? std::string(loc) : print_string(loc, 0));
                if (d.params) {
                    if (auto inl = render_inline_container(d.params)) out += *inl;
                    else return std::nullopt;
                }
                if (d.digest_hex) {
                    out += "#";
                    if (d.digest_algo) out += std::string(m_.str(d.digest_algo)) + ":";
                    out += std::string(m_.str(d.digest_hex));
                }
                return out;
            }
            case ValueKind::Container: return render_inline_container(static_cast<u32>(v.payload));
            case ValueKind::Mount: return std::nullopt;
            case ValueKind::Entry: return render_inline_entry(static_cast<u32>(v.payload), true);
        }
        return std::nullopt;
    }

    std::optional<std::string> render_inline_container(u32 cid) const {
        const auto& c = m_.containers[cid];
        if (c.role == ContainerRole::Block && c.entries_cnt > 0) return std::nullopt;
        if (c.entries_cnt > 8) return std::nullopt;
        std::vector<std::string> parts;
        parts.reserve(c.entries_cnt);
        for (u32 i = 0; i < c.entries_cnt; ++i) {
            auto s = render_inline_entry(m_.chld[c.entries_off + i], false);
            if (!s) return std::nullopt;
            parts.push_back(std::move(*s));
        }
        if (c.role == ContainerRole::Bag) {
            if (c.entries_cnt > 2) return std::nullopt;
            for (u32 i = 0; i < c.entries_cnt; ++i) {
                const auto& e = m_.entries[m_.chld[c.entries_off + i]];
                if (e.tail != kNullId) {
                    const auto& tr = m_.tails[e.tail];
                    if ((tr.kind == TailKind::Bind || tr.kind == TailKind::Bare) &&
                        tr.a != kNullId && m_.values[tr.a].kind == ValueKind::Container) {
                        return std::nullopt;
                    }
                }
            }
        }
        if (c.kind == ContainerKind::Bracket) {
            for (u32 i = 0; i < c.entries_cnt; ++i) {
                const auto& e = m_.entries[m_.chld[c.entries_off + i]];
                if (e.tail != kNullId && m_.tails[e.tail].kind == TailKind::Bare) {
                    u32 vid = m_.tails[e.tail].a;
                    if (vid != kNullId && m_.values[vid].kind == ValueKind::Container) {
                        return std::nullopt;
                    }
                }
            }
        }
        std::string body;
        for (size_t i = 0; i < parts.size(); ++i) {
            if (i > 0) body += ", ";
            body += parts[i];
        }
        if (body.size() > 100) return std::nullopt;
        if (parts.empty()) {
            return std::string(open_tok(c.kind)) + " " + close_tok(c.kind);
        }
        if (c.kind == ContainerKind::Brace) {
            return std::string(open_tok(c.kind)) + " " + body + " " + close_tok(c.kind);
        }
        return std::string(open_tok(c.kind)) + body + close_tok(c.kind);
    }

    std::optional<std::string> render_inline_tail(u32 tid, bool has_head) const {
        const auto& t = m_.tails[tid];
        switch (t.kind) {
            case TailKind::Typed: {
                std::string s = " : " + print_type(t.a);
                if (t.b != kNullId) {
                    const auto& it = m_.tails[t.b];
                    if (it.kind == TailKind::Bind) {
                        auto v = render_inline_value(it.a);
                        if (!v) return std::nullopt;
                        s += " = " + *v;
                    } else if (it.kind == TailKind::Bare && it.a != kNullId &&
                               m_.values[it.a].kind == ValueKind::Container) {
                        auto c = render_inline_container(static_cast<u32>(m_.values[it.a].payload));
                        if (!c) return std::nullopt;
                        s += " " + *c;
                    } else if (it.kind == TailKind::Body) {
                        auto c = render_inline_container(it.a);
                        if (!c) return std::nullopt;
                        s += " => " + *c;
                    } else {
                        return std::nullopt;
                    }
                }
                return s;
            }
            case TailKind::Bind: {
                auto v = render_inline_value(t.a);
                if (!v) return std::nullopt;
                return (has_head ? " = " : "= ") + *v;
            }
            case TailKind::In: {
                auto v = render_inline_value(t.a);
                if (!v) return std::nullopt;
                return (has_head ? " <- " : "<- ") + *v;
            }
            case TailKind::Out: {
                std::string s = has_head ? " ->" : "->";
                if (t.b == 1) {
                    s += " " + m_.format_ref(m_.chld[t.a]);
                } else if (t.b > 1) {
                    s += " [";
                    for (u32 i = 0; i < t.b; ++i) {
                        if (i > 0) s += ", ";
                        s += m_.format_ref(m_.chld[t.a + i]);
                    }
                    s += "]";
                }
                if (t.c != kNullId) {
                    auto c = render_inline_container(t.c);
                    if (!c) return std::nullopt;
                    s += " " + *c;
                }
                return s;
            }
            case TailKind::InOut:
                return (has_head ? " <-> " : "<-> ") + m_.format_ref(t.a);
            case TailKind::Body: {
                auto c = render_inline_container(t.a);
                if (!c) return std::nullopt;
                return (has_head ? " => " : "=> ") + *c;
            }
            case TailKind::Bare: {
                auto v = render_inline_value(t.a);
                if (!v) return std::nullopt;
                if (has_head && m_.values[t.a].kind == ValueKind::Container &&
                    m_.containers[static_cast<u32>(m_.values[t.a].payload)].kind == ContainerKind::Brace) {
                    return " " + *v;
                }
                return *v;
            }
        }
        return std::nullopt;
    }

    std::optional<std::string> render_inline_entry(u32 eid, bool is_value_entry) const {
        const auto& e = m_.entries[eid];
        if (!is_value_entry && e.mounts_cnt) return std::nullopt;
        std::string s;
        if (e.mounts_cnt) {
            s = render_annotation(e.mounts_off, e.mounts_cnt, 0) + " ";
            if (s.find('\n') != std::string::npos) return std::nullopt;
        }
        if (e.head != kNullId) {
            s += m_.format_ref(e.head);
            if (e.typeargs_cnt > 0) {
                s += "<";
                for (u32 i = 0; i < e.typeargs_cnt; ++i) {
                    if (i > 0) s += ", ";
                    s += print_type(m_.chld[e.typeargs_off + i]);
                }
                s += ">";
            }
        }
        if (e.params != kNullId) {
            auto ps = render_inline_container(e.params);
            if (!ps) return std::nullopt;
            s += *ps;
        }
        if (e.tail != kNullId) {
            auto ts = render_inline_tail(e.tail, e.head != kNullId);
            if (!ts) return std::nullopt;
            s += *ts;
        }
        if (s.size() > 100) return std::nullopt;
        return s;
    }

    // -- multiline rendering -----------------------------------------------
    std::string render_value(u32 vid, u32 indent) const {
        const auto& v = m_.values[vid];
        switch (v.kind) {
            case ValueKind::Null: return {};
            case ValueKind::Int: return std::to_string(static_cast<i64>(v.payload));
            case ValueKind::Float: return print_float(std::bit_cast<double>(v.payload));
            case ValueKind::String: return print_string(m_.str(static_cast<u32>(v.payload)), indent);
            case ValueKind::NaN: return "nan";
            case ValueKind::Inf: return "inf";
            case ValueKind::NegInf: return "-inf";
            case ValueKind::Ref: return m_.format_ref(static_cast<u32>(v.payload));
            case ValueKind::Eval: return "${" + m_.format_ref(static_cast<u32>(v.payload)) + "}";
            case ValueKind::DataRef: {
                const u32 dr_id = static_cast<u32>(v.payload);
                if (dr_id == kNullId || dr_id >= m_.data_refs.size()) return "@";
                const auto& d = m_.data_refs[dr_id];
                auto loc = m_.str(d.locator);
                bool bare = !loc.empty();
                for (unsigned char c : loc) {
                    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                                    (c >= '0' && c <= '9') || c == '_' || c == '.' ||
                                    c == ':' || c == '/' || c == '#' || c == '-' ||
                                    c == '[' || c == ']';
                    if (!ok) { bare = false; break; }
                }
                std::string out = "@" + (bare ? std::string(loc) : print_string(loc, 0));
                if (d.params) out += render_container(d.params, indent);
                if (d.digest_hex) {
                    out += "#";
                    if (d.digest_algo) out += std::string(m_.str(d.digest_algo)) + ":";
                    out += std::string(m_.str(d.digest_hex));
                }
                return out;
            }
            case ValueKind::Container: return render_container(static_cast<u32>(v.payload), indent);
            case ValueKind::Mount: return "#[" + render_mount_item(static_cast<u32>(v.payload), indent) + "]";
            case ValueKind::Entry: return render_entry(static_cast<u32>(v.payload), indent, true);
        }
        return {};
    }

    std::string render_container(u32 cid, u32 indent) const {
        if (auto inl = render_inline_container(cid)) return *inl;
        const auto& c = m_.containers[cid];
        std::string out = open_tok(c.kind);
        std::string pad(indent + 4, ' ');
        for (u32 i = 0; i < c.entries_cnt; ++i) {
            out.push_back('\n');
            out += pad;
            out += render_entry(m_.chld[c.entries_off + i], indent + 4, false);
        }
        out.push_back('\n');
        out += std::string(indent, ' ');
        out += close_tok(c.kind);
        return out;
    }

    std::string render_annotation(u32 off, u32 cnt, u32 indent) const {
        return "#" + render_mount_list(off, cnt, indent);
    }

    std::string render_mount_list(u32 off, u32 cnt, u32 indent) const {
        std::vector<std::string> items;
        items.reserve(cnt);
        size_t width = indent + 2;
        bool multiline = false;
        for (u32 i = 0; i < cnt; ++i) {
            auto& item = items.emplace_back(render_mount_item(m_.chld[off + i], indent + 4));
            width += item.size() + (i ? 2 : 0);
            if (width > 100 || item.find('\n') != std::string::npos) multiline = true;
        }
        std::string out = "[";
        for (size_t i = 0; i < items.size(); ++i) {
            if (multiline) out += "\n" + std::string(indent + 4, ' ');
            else if (i) out += ", ";
            out += items[i];
        }
        if (multiline) out += "\n" + std::string(indent, ' ');
        return out + "]";
    }

    std::string render_mount_item(u32 mid, u32 indent) const {
        const auto& mr = m_.mounts[mid];
        if (mr.is_ref) return "!" + m_.format_ref(mr.path);
        std::string head = mr.path != kNullId ? m_.format_ref(mr.path) : std::string();
        if (mr.payload_kind == MountPayloadKind::None) return head;
        if (mr.payload_kind == MountPayloadKind::Container) {
            return head + render_container(mr.payload, indent);
        }
        if (mr.payload_kind == MountPayloadKind::Value) {
            return head + "(" + render_value(mr.payload, indent) + ")";
        }
        return head;
    }

    std::string render_tail(u32 tid, u32 indent, bool has_head) const {
        const auto& t = m_.tails[tid];
        switch (t.kind) {
            case TailKind::Typed: {
                std::string s = " : " + print_type(t.a);
                if (t.b != kNullId) {
                    const auto& it = m_.tails[t.b];
                    if (it.kind == TailKind::Bind) {
                        s += " = " + render_value(it.a, indent);
                    } else if (it.kind == TailKind::Bare && it.a != kNullId &&
                               m_.values[it.a].kind == ValueKind::Container) {
                        s += " " + render_container(static_cast<u32>(m_.values[it.a].payload), indent);
                    } else if (it.kind == TailKind::Body) {
                        s += " => " + render_container(it.a, indent);
                    }
                }
                return s;
            }
            case TailKind::Bind:
                return (has_head ? " = " : "= ") + render_value(t.a, indent);
            case TailKind::In:
                return (has_head ? " <- " : "<- ") + render_value(t.a, indent);
            case TailKind::Out: {
                std::string s = has_head ? " ->" : "->";
                if (t.b == 1) {
                    s += " " + m_.format_ref(m_.chld[t.a]);
                } else if (t.b > 1) {
                    s += " [";
                    for (u32 i = 0; i < t.b; ++i) {
                        if (i > 0) s += ", ";
                        s += m_.format_ref(m_.chld[t.a + i]);
                    }
                    s += "]";
                }
                if (t.c != kNullId) s += " " + render_container(t.c, indent);
                return s;
            }
            case TailKind::InOut:
                return (has_head ? " <-> " : "<-> ") + m_.format_ref(t.a);
            case TailKind::Body:
                return (has_head ? " => " : "=> ") + render_container(t.a, indent);
            case TailKind::Bare: {
                std::string v = render_value(t.a, indent);
                if (has_head && m_.values[t.a].kind == ValueKind::Container &&
                    m_.containers[static_cast<u32>(m_.values[t.a].payload)].kind == ContainerKind::Brace) {
                    return " " + v;
                }
                return v;
            }
        }
        return {};
    }

    std::string render_entry(u32 eid, u32 indent, bool is_value_entry) const {
        const auto& e = m_.entries[eid];
        std::string body;
        if (e.head != kNullId) {
            body += m_.format_ref(e.head);
            if (e.typeargs_cnt > 0) {
                body += "<";
                for (u32 i = 0; i < e.typeargs_cnt; ++i) {
                    if (i > 0) body += ", ";
                    body += print_type(m_.chld[e.typeargs_off + i]);
                }
                body += ">";
            }
        }
        if (e.params != kNullId) body += render_container(e.params, indent);
        if (e.tail != kNullId) body += render_tail(e.tail, indent, e.head != kNullId);

        if (!e.mounts_cnt) return body;
        const auto prefix = render_annotation(e.mounts_off, e.mounts_cnt, indent);
        return prefix + (is_value_entry ? " " : "\n" + std::string(indent, ' ')) + body;
    }

    const Model& m_;
};

}  // namespace

std::string print_model(const Model& m) {
    return Printer(m).print_document();
}

std::string format_preserving_comments(std::string_view src) {
    auto lex = tokenize(src);
    auto parsed = parse_text(src);
    if (parsed.diags.has_errors()) return std::string(src);
    std::string canon = print_model(parsed.model);
    if (lex.comments.empty()) return canon;

    // Replay leading standalone file-header comments cleanly before canonical output,
    // and preserve any remaining standalone comments as a trailing block if not header-anchored.
    std::string header_comments;
    std::vector<std::string> body_comments;
    u32 first_code_line = 0xFFFFFFFFu;
    for (const auto& t : lex.tokens) {
        if (t.kind != TokKind::Newline && t.kind != TokKind::Eof) {
            first_code_line = t.line;
            break;
        }
    }
    for (const auto& c : lex.comments) {
        if (c.line < first_code_line) {
            header_comments += c.text + "\n";
        } else if (c.standalone) {
            body_comments.push_back(c.text);
        }
    }
    std::string out = header_comments + canon;
    if (!body_comments.empty()) {
        out += "\n";
        for (const auto& bc : body_comments) out += bc + "\n";
    }
    return out;
}

}  // namespace vsl::text
